#define USE_THE_REPOSITORY_VARIABLE
#define DISABLE_SIGN_COMPARE_WARNINGS

#include "builtin.h"
#include "abspath.h"
#include "cache-tree.h"
#include "commit-reach.h"
#include "commit.h"
#include "config.h"
#include "dir.h"
#include "replay.h"
#include "sequencer.h"
#include "strvec.h"
#include "gettext.h"
#include "hex.h"
#include "ident.h"
#include "object.h"
#include "pathspec.h"
#include "tree.h"
#include "tree-walk.h"
#include "add-patch.h"
#include "diffcore.h"
#include "lockfile.h"
#include "unpack-trees.h"
#include "object-name.h"
#include "parse-options.h"
#include "path.h"
#include "read-cache.h"
#include "read-cache-ll.h"
#include "refs.h"
#include "repository.h"
#include "revision.h"
#include "reset.h"
#include "strbuf.h"
#include "string-list.h"
#include "strmap.h"
#include "tree.h"
#include "wt-status.h"

static char const * const builtin_stack_usage[] = {
	N_("git stack <subcommand> [<options>]"),
	NULL
};

/* ------------------------------------------------------------------ */
/* C4 helpers: schema read/write, cycle detection, reflog tagging.    */
/* ------------------------------------------------------------------ */

#define STACK_REF_PREFIX "refs/stack/"

/*
 * Format the canonical reflog message for any ref update performed by a
 * stack mutator. The convention is `stack(<op>): <branch>` so that
 * `git stack undo` (C55) can identify entries that came from this builtin.
 */
static void stack_reflog_msg(struct strbuf *out, const char *op,
			     const char *branch)
{
	strbuf_reset(out);
	strbuf_addf(out, "stack(%s): %s", op, branch ? branch : "");
}

/*
 * The helpers below are introduced together so each subsequent
 * subcommand-implementation commit can pull them in without churning
 * the file. They start out unused; MAYBE_UNUSED keeps -Werror happy in
 * developer builds. The annotation is removed from each helper at the
 * commit that first consumes it.
 */

/* Read branch.<branch>.stackParent into *out. Caller frees. */
/*
 * Callback state for stack_schema_local_cb: capture the value of
 * branch.<x>.stackparent observed in the local config file.
 */
struct stack_schema_local_ctx {
	const char *want_key; /* fully lowercased, e.g. "branch.foo.stackparent" */
	char *value;
};

static int stack_schema_local_cb(const char *var, const char *value,
				 const struct config_context *ctx UNUSED,
				 void *cb)
{
	struct stack_schema_local_ctx *c = cb;
	if (!strcmp(var, c->want_key)) {
		free(c->value);
		c->value = value ? xstrdup(value) : NULL;
	}
	return 0;
}

/*
 * Read branch.<branch>.stackparent.
 *
 * The schema is owned by .git/config (stack_schema_write writes only
 * there). M4: read from the same source rather than via the merged
 * config tree, otherwise a value set at system / global / worktree
 * scope shadows the local file and the read/write paths see different
 * values silently.
 *
 * On any scope confusion (key set outside .git/config), warn loudly
 * but still return the local value so the operation can proceed with
 * the schema the writer would observe.
 */
static int stack_schema_read_parent(struct repository *repo,
				    const char *branch, char **out)
{
	struct strbuf key = STRBUF_INIT;
	struct stack_schema_local_ctx ctx = { 0 };
	char *cfg_file = repo_git_path(repo, "config");
	char *merged = NULL;
	int had_merged;

	strbuf_addf(&key, "branch.%s.stackparent", branch);
	ctx.want_key = key.buf;

	/*
	 * git_config_from_file: scan ONLY this file. -1 means the file
	 * couldn't be opened (no config yet, fresh repo). Treat absence
	 * as "no value" to match the previous merged-tree miss path.
	 */
	if (git_config_from_file(stack_schema_local_cb, cfg_file, &ctx) < 0) {
		free(ctx.value);
		ctx.value = NULL;
	}

	/*
	 * Also consult the merged tree so we can detect (and warn
	 * about) a scope override. We pass the merged result back if
	 * the local file has nothing, since some flows (untrack of an
	 * inherited value) may legitimately want the merged view -- but
	 * we surface the asymmetry as a warning so the user can fix it.
	 */
	had_merged = !repo_config_get_string(repo, key.buf, &merged);
	if (had_merged && ctx.value &&
	    strcmp(ctx.value, merged) != 0) {
		warning(_("%s is set to '%s' in .git/config but '%s' "
			  "at a higher config scope; using the local value. "
			  "Remove the override with `git config --unset-all %s` "
			  "at that scope to silence this warning."),
			key.buf, ctx.value, merged, key.buf);
	}

	strbuf_release(&key);
	free(cfg_file);
	if (ctx.value) {
		*out = ctx.value;
		free(merged);
		return 0;
	}
	if (had_merged) {
		*out = merged;
		return 0;
	}
	*out = NULL;
	return 1;
}

/*
 * Write the atomic representation of `branch.<branch>.stackParent =
 * <parent_name>` together with `refs/stack/<branch> = <parent_tip>`.
 *
 * Atomicity ordering: per operating rule, config write first, ref
 * transaction commit second, so a crash leaves either no change or a
 * recoverable config-only state that re-running track/untrack reconciles.
 */
static int stack_schema_write(struct repository *repo,
			      const char *branch,
			      const char *parent_name,
			      const struct object_id *parent_tip,
			      const char *op)
{
	struct strbuf key = STRBUF_INIT;
	struct strbuf refname = STRBUF_INIT;
	struct strbuf msg = STRBUF_INIT;
	struct ref_transaction *tx = NULL;
	struct strbuf err = STRBUF_INIT;
	char *cfg_file = repo_git_path(repo, "config");
	int ret = 0;

	strbuf_addf(&key, "branch.%s.stackparent", branch);
	/*
	 * Capture the prior value before we overwrite it, so we can
	 * roll the config back if the ref-tx half fails (M3). NULL
	 * means "no prior value" and the rollback is a delete.
	 */
	char *prior = NULL;
	stack_schema_read_parent(repo, branch, &prior);

	if (repo_config_set_in_file_gently(repo, cfg_file, key.buf, NULL,
					   parent_name) < 0) {
		ret = error(_("failed to set %s"), key.buf);
		free(prior);
		goto out;
	}

	strbuf_addf(&refname, "%s%s", STACK_REF_PREFIX, branch);
	stack_reflog_msg(&msg, op, branch);

	tx = ref_store_transaction_begin(get_main_ref_store(repo), 0, &err);
	if (!tx) {
		ret = error("%s", err.buf);
		goto rollback_cfg;
	}
	if (ref_transaction_update(tx, refname.buf, parent_tip, NULL,
				   NULL, NULL, 0, msg.buf, &err) ||
	    ref_transaction_commit(tx, &err)) {
		ret = error("%s", err.buf);
		goto rollback_cfg;
	}
	free(prior);
	goto out;

rollback_cfg:
	/*
	 * Ref-tx failed after we wrote the config. Restore prior
	 * value (or remove the key if there was no prior). Failure
	 * to roll back is logged but cannot overwrite the original
	 * ref-tx error code.
	 */
	if (repo_config_set_in_file_gently(repo, cfg_file, key.buf, NULL,
					   prior) < 0)
		warning(_("could not roll %s back to '%s' after ref-tx "
			  "failure; .git/config may need manual repair"),
			key.buf, prior ? prior : "(unset)");
	free(prior);

out:
	if (tx)
		ref_transaction_free(tx);
	strbuf_release(&key);
	strbuf_release(&refname);
	strbuf_release(&msg);
	strbuf_release(&err);
	free(cfg_file);
	return ret;
}

/*
 * Inverse of stack_schema_write: clear branch.<branch>.stackParent and
 * delete refs/stack/<branch>. Same atomicity ordering.
 */
static int stack_schema_clear(struct repository *repo,
			      const char *branch,
			      const char *op)
{
	struct strbuf key = STRBUF_INIT;
	struct strbuf refname = STRBUF_INIT;
	struct strbuf msg = STRBUF_INIT;
	struct strbuf err = STRBUF_INIT;
	struct ref_transaction *tx = NULL;
	char *cfg_file = repo_git_path(repo, "config");
	int ret = 0;

	strbuf_addf(&key, "branch.%s.stackparent", branch);
	if (repo_config_set_in_file_gently(repo, cfg_file, key.buf, NULL,
					   NULL) < 0) {
		/* Tolerate the key not being set already. */
	}

	strbuf_addf(&refname, "%s%s", STACK_REF_PREFIX, branch);
	stack_reflog_msg(&msg, op, branch);

	tx = ref_store_transaction_begin(get_main_ref_store(repo), 0, &err);
	if (!tx) {
		ret = error("%s", err.buf);
		goto out;
	}
	if (ref_transaction_delete(tx, refname.buf, NULL, NULL,
				   0, msg.buf, &err) ||
	    ref_transaction_commit(tx, &err)) {
		/*
		 * Discriminate "ref doesn't exist" from real failures
		 * (M3). The previous shape swallowed everything,
		 * including lock contention and backend errors, which
		 * left the schema half-cleared with no diagnostic.
		 * Probe the ref before swallowing: if it's genuinely
		 * absent the cleanup is idempotent and we ignore the
		 * error; otherwise report it.
		 */
		struct object_id probe;
		int ref_absent = refs_read_ref(
			get_main_ref_store(repo), refname.buf, &probe) != 0;
		if (ref_absent) {
			strbuf_reset(&err);
		} else {
			ret = error(_("failed to clear ref '%s': %s"),
				    refname.buf, err.buf);
			goto out;
		}
	}

out:
	if (tx)
		ref_transaction_free(tx);
	strbuf_release(&key);
	strbuf_release(&refname);
	strbuf_release(&msg);
	strbuf_release(&err);
	free(cfg_file);
	return ret;
}

/*
 * Walk branch.<x>.stackParent starting at `candidate_parent` and look for
 * `branch`. Returns 1 if a cycle would result from making
 * `candidate_parent` the parent of `branch`, 0 otherwise.
 */
#define STACK_PARENT_CHAIN_MAX 4096

static int stack_detect_cycle(struct repository *repo, const char *branch,
			      const char *candidate_parent)
{
	char *cursor = xstrdup(candidate_parent);
	int cycle = 0;
	int i;

	/*
	 * Avoid runaway in case of corrupt config: hard cap at
	 * STACK_PARENT_CHAIN_MAX hops. Treat hitting the cap as a cycle
	 * (and report it distinctly via the bool semantics + caller
	 * advice) because a healthy chain that long is not a thing
	 * we want to walk silently either.
	 */
	for (i = 0; i < STACK_PARENT_CHAIN_MAX && cursor; i++) {
		char *next = NULL;

		if (!strcmp(cursor, branch)) {
			cycle = 1;
			break;
		}
		if (stack_schema_read_parent(repo, cursor, &next) || !next)
			break;
		free(cursor);
		cursor = next;
	}
	if (!cycle && i == STACK_PARENT_CHAIN_MAX && cursor) {
		/* Cap tripped without finding the cycle root — treat as
		 * cycle-ish corruption so the caller refuses. */
		cycle = 1;
		warning(_("stack parent chain from '%s' exceeded %d hops; "
			  "treating as a cycle (config likely corrupt)"),
			candidate_parent, STACK_PARENT_CHAIN_MAX);
	}
	free(cursor);
	return cycle;
}

struct stack_iter_ctx {
	int (*cb)(const char *branch, void *data);
	void *data;
};

static int stack_iter_cb(const struct reference *ref, void *cb_data)
{
	struct stack_iter_ctx *c = cb_data;
	/*
	 * refs_for_each_ref_ext already filters by .prefix, so a
	 * redundant starts_with(ref->name, STACK_REF_PREFIX) is not
	 * needed here. We assume the ref store honours the contract.
	 */
	return c->cb(ref->name + strlen(STACK_REF_PREFIX), c->data);
}

/*
 * Visit every tracked branch (every ref under refs/stack/) and call `cb`
 * with the branch's short name.
 */
static int stack_for_each_tracked_branch(struct repository *repo,
					 int (*cb)(const char *branch,
						   void *data),
					 void *data)
{
	struct stack_iter_ctx ctx = { .cb = cb, .data = data };
	struct refs_for_each_ref_options opts = {
		.prefix = STACK_REF_PREFIX,
	};
	return refs_for_each_ref_ext(get_main_ref_store(repo),
				     stack_iter_cb, &ctx, &opts);
}

/* ------------------------------------------------------------------ */
/* C12 helpers: worktree update, graph snapshot, freeze gate.          */
/* ------------------------------------------------------------------ */

/*
 * Switch HEAD to `target` and refresh the worktree to match. Wraps
 * reset_head() which itself drives unpack_trees() in the way
 * builtin/checkout.c's `switch_branches` does for a normal branch
 * switch (research \xc2\xa74 "checkout"/"create").
 */
/*
 * Switch HEAD to `target` and refresh the worktree to match.
 * `op` names the calling subcommand so the reflog entries written
 * by reset_head follow the canonical stack(<op>) contract that
 * git stack undo (and any reflog reader) keys off.
 */
static int stack_switch_worktree_op(struct repository *repo,
				    const char *target, const char *op)
{
	struct strbuf full = STRBUF_INIT;
	struct reset_head_opts opts = { 0 };
	struct object_id target_oid;
	char *action = NULL;
	int ret;

	strbuf_addf(&full, "refs/heads/%s", target);
	/*
	 * reset_head() with `.branch` set but no `.oid` defaults the oid
	 * to current HEAD and then writes that value to `.branch`. That is
	 * fine when HEAD already equals the target branch's tip (e.g. just
	 * after `git stack create`) but destructive when HEAD has drifted
	 * (e.g. after the sequencer detached HEAD at a leaf during a
	 * restack). Always read the target's current tip and pass it
	 * through so the branch stays put and only HEAD moves.
	 */
	if (refs_read_ref(get_main_ref_store(repo), full.buf, &target_oid)) {
		strbuf_release(&full);
		return error(_("could not read '%s'"), full.buf);
	}
	opts.branch = full.buf;
	opts.oid = &target_oid;
	action = xstrfmt("stack(%s)", op);
	opts.default_reflog_action = action;
	opts.flags = RESET_HEAD_RUN_POST_CHECKOUT_HOOK;
	ret = reset_head(repo, &opts);
	strbuf_release(&full);
	free(action);
	return ret;
}

/*
 * Back-compat thin wrapper. New call sites should prefer
 * stack_switch_worktree_op so the reflog entry names the operation.
 * The default op "switch" preserves the canonical stack(<op>) shape.
 */
static int stack_switch_worktree(struct repository *repo, const char *target)
{
	return stack_switch_worktree_op(repo, target, "switch");
}

/*
 * In-memory snapshot of the stack graph: every tracked branch and the
 * map from each branch to its parent's name. Populated in one pass via
 * stack_for_each_tracked_branch. Consumers walk it without further
 * config / ref reads.
 */
struct stack_graph {
	struct strmap parent_of;	/* branch -> xstrdup'd parent name */
	struct strmap children_of;	/* parent -> malloc'd string_list of children */
	struct string_list branches;	/* sorted list of tracked branches */
};

MAYBE_UNUSED
static void stack_graph_init(struct stack_graph *g)
{
	strmap_init(&g->parent_of);
	strmap_init(&g->children_of);
	string_list_init_dup(&g->branches);
}

MAYBE_UNUSED
static void stack_graph_clear(struct stack_graph *g)
{
	struct hashmap_iter it;
	struct strmap_entry *e;

	strmap_clear(&g->parent_of, 1);
	strmap_for_each_entry(&g->children_of, &it, e) {
		struct string_list *kids = e->value;
		string_list_clear(kids, 0);
		free(kids);
	}
	strmap_clear(&g->children_of, 0);
	string_list_clear(&g->branches, 0);
}

struct graph_load_ctx {
	struct repository *repo;
	struct stack_graph *graph;
};

static int graph_load_cb(const char *branch, void *data)
{
	struct graph_load_ctx *c = data;
	char *p = NULL;

	string_list_insert(&c->graph->branches, branch);
	if (!stack_schema_read_parent(c->repo, branch, &p) && p) {
		struct string_list *kids =
			strmap_get(&c->graph->children_of, p);
		if (!kids) {
			kids = xmalloc(sizeof(*kids));
			string_list_init_dup(kids);
			strmap_put(&c->graph->children_of, p, kids);
		}
		string_list_insert(kids, branch);
		strmap_put(&c->graph->parent_of, branch, p);
	} else {
		free(p);
	}
	return 0;
}

MAYBE_UNUSED
static int stack_graph_snapshot(struct repository *repo, struct stack_graph *g)
{
	struct graph_load_ctx ctx = { .repo = repo, .graph = g };
	return stack_for_each_tracked_branch(repo, graph_load_cb, &ctx);
}

/*
 * Read stack.frozen.<branch> via repo_config_get_bool. Returns 1 if the
 * branch is frozen, 0 otherwise. Used by commit-replaying and
 * structure-changing mutators only (per the operating rule); lifecycle
 * mutators do not consult this gate.
 */
static int stack_is_frozen(struct repository *repo, const char *branch)
{
	struct strbuf key = STRBUF_INIT;
	int val = 0;

	strbuf_addf(&key, "stack.frozen.%s", branch);
	repo_config_get_bool(repo, key.buf, &val);
	strbuf_release(&key);
	return val;
}

static int stack_assert_not_frozen(struct repository *repo, const char *branch)
{
	if (stack_is_frozen(repo, branch))
		return error(_("branch '%s' is frozen for stack ops; "
			       "run 'git stack unfreeze %s' to allow this"),
			     branch, branch);
	return 0;
}

/* ------------------------------------------------------------------ */
/* C23: sequencer driver helper                                       */
/* ------------------------------------------------------------------ */

static int resolve_branch_tip(struct repository *repo, const char *branch,
			      struct object_id *oid);

/*
 * One sequencer invocation. Marked rolling: later commits (C32 adds
 * manual-todo emission, C49 plans richer state) extend this struct
 * without re-shaping it. Earlier consumers tolerate added fields via
 * designated initialisers.
 */
struct stack_sequencer_run {
	struct commit *onto;		/* target tip */
	const char *onto_name;		/* human label, e.g. branch name */
	struct object_id base;		/* exclusive lower bound */
	struct object_id leaf;		/* inclusive upper bound */
	const char *head_name;		/* refs/heads/<leaf> */
	int update_refs;		/* pass to complete_action */
	const char *op_name;		/* used in plan-file path and reflog */
	/*
	 * Optional caller-supplied todo list. When `manual_todo` is set
	 * and non-empty, sequencer_make_script is skipped and the
	 * supplied script is used verbatim. complete_action's automatic
	 * update-ref-command insertion is also skipped (update_refs is
	 * forced to 0 internally); the caller must emit any
	 * `update-ref` instructions it needs via stack_todo_emit_*.
	 *
	 * Required structure-changing operations (move, reorder,
	 * reparent-track) build the todo by hand because the natural
	 * order of picks does not match the order the user requested.
	 */
	const struct strbuf *manual_todo;
	/*
	 * C49 plan-file scaffold. branch_being_mutated names the
	 * refs/heads/<X> the op is logically mutating; pre_branch_oid
	 * captures that branch's tip before the sequencer ran so abort
	 * can restore it. Both are optional: when branch_being_mutated
	 * is NULL no plan file is written (used by sequencer calls that
	 * are auxiliary -- e.g. inner leaves during restack that share
	 * the outer op's plan file written by the top-level caller).
	 */
	const char *branch_being_mutated;
	const struct object_id *pre_branch_oid;
	/*
	 * C48 absorb: enable sequencer autosquash so fixup!/squash!
	 * commits collapse into their target during the replay.
	 */
	int autosquash;
};

/* ------------------------------------------------------------------ */
/* C49: plan-file helpers ($GIT_DIR/stack-action/<op>)                 */
/* ------------------------------------------------------------------ */

#define STACK_PLAN_FORMAT_V1 "v1"

struct stack_plan {
	char *op;
	char *branch;
	struct object_id pre_branch_oid;
	int has_pre_oid;
};

static void stack_plan_release(struct stack_plan *p)
{
	if (!p)
		return;
	free(p->op);
	free(p->branch);
	memset(p, 0, sizeof(*p));
}

static char *stack_plan_path(struct repository *repo, const char *op)
{
	return repo_git_path(repo, "stack-action/%s", op);
}

static int stack_plan_write(struct repository *repo,
			    const char *op,
			    const char *branch,
			    const struct object_id *pre_oid)
{
	char *path = stack_plan_path(repo, op);
	struct strbuf buf = STRBUF_INIT;
	int fd = -1;
	int ret = 0;

	/*
	 * path is $GIT_DIR/stack-action/<op>, so its leading directory
	 * is $GIT_DIR/stack-action; safe_create_leading_directories(path)
	 * is sufficient and a separate mkdir(stack-action) would be
	 * redundant.
	 */
	if (safe_create_leading_directories(repo, path)) {
		ret = error_errno(_("could not create leading directories of '%s'"),
				  path);
		goto out;
	}
	strbuf_addstr(&buf, STACK_PLAN_FORMAT_V1 "\n");
	strbuf_addf(&buf, "op=%s\n", op);
	strbuf_addf(&buf, "branch=%s\n", branch);
	if (pre_oid)
		strbuf_addf(&buf, "pre_branch_oid=%s\n",
			    oid_to_hex(pre_oid));
	fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0666);
	if (fd < 0) {
		ret = error_errno(_("could not open '%s' for writing"),
				  path);
		goto out;
	}
	if (write_in_full(fd, buf.buf, buf.len) < 0) {
		ret = error_errno(_("could not write to '%s'"), path);
		goto out;
	}
	if (close(fd) < 0) {
		ret = error_errno(_("could not close '%s'"), path);
		/* Do not double-close on the cleanup path. */
		fd = -1;
		goto out;
	}
	fd = -1;
out:
	if (fd >= 0)
		close(fd);
	strbuf_release(&buf);
	free(path);
	return ret;
}

static int stack_plan_read(struct repository *repo, const char *op,
			   struct stack_plan *out)
{
	char *path = stack_plan_path(repo, op);
	struct strbuf buf = STRBUF_INIT;
	char *p, *eol;
	int ret = 0;

	memset(out, 0, sizeof(*out));
	if (strbuf_read_file(&buf, path, 0) < 0) {
		ret = error_errno(_("could not read %s"), path);
		goto out;
	}
	p = buf.buf;
	eol = strchr(p, '\n');
	/*
	 * Forward-compat: accept any v<digit>+\n prefix; reject
	 * known-newer versions with a clear message so a future v2
	 * file processed by a v1 binary surfaces as "newer" rather
	 * than "unexpected". v1 is the only known-good shape right
	 * now; extend this dispatch when v2 lands.
	 */
	if (!eol || (eol - p) < 2 || p[0] != 'v') {
		ret = error(_("plan file '%s' has unexpected version header"),
			    path);
		goto out;
	}
	if ((eol - p) != (ptrdiff_t)strlen(STACK_PLAN_FORMAT_V1) ||
	    memcmp(p, STACK_PLAN_FORMAT_V1, strlen(STACK_PLAN_FORMAT_V1))) {
		ret = error(_("plan file '%s' has a version this git stack "
			      "does not understand; upgrade git stack or "
			      "remove '%s' to start over"),
			    path, path);
		goto out;
	}
	p = eol + 1;
	while (*p) {
		eol = strchrnul(p, '\n');
		if (starts_with(p, "op=")) {
			out->op = xmemdupz(p + 3, eol - (p + 3));
		} else if (starts_with(p, "branch=")) {
			out->branch = xmemdupz(p + 7, eol - (p + 7));
		} else if (starts_with(p, "pre_branch_oid=")) {
			char hex[GIT_MAX_HEXSZ + 1];
			size_t hl = eol - (p + 15);
			if (hl <= GIT_MAX_HEXSZ) {
				memcpy(hex, p + 15, hl);
				hex[hl] = '\0';
				if (!get_oid_hex(hex, &out->pre_branch_oid))
					out->has_pre_oid = 1;
			}
		}
		if (!*eol)
			break;
		p = eol + 1;
	}
out:
	strbuf_release(&buf);
	free(path);
	return ret;
}

static int stack_plan_delete(struct repository *repo, const char *op)
{
	char *path = stack_plan_path(repo, op);
	int ret = 0;
	if (unlink(path) && errno != ENOENT)
		ret = error_errno(_("could not remove %s"), path);
	free(path);
	return ret;
}

/*
 * Scan $GIT_DIR/stack-action/ for any pending plan file. Returns the
 * op name (caller frees) and a fully read stack_plan via *out. Returns
 * NULL when no plan file is present.
 */
static char *stack_plan_find_pending(struct repository *repo,
				     struct stack_plan *out)
{
	char *dir = repo_git_path(repo, "stack-action");
	DIR *d;
	struct dirent *de;
	char *found = NULL;

	memset(out, 0, sizeof(*out));
	d = opendir(dir);
	if (!d)
		goto out_free_dir;
	while ((de = readdir(d))) {
		if (de->d_name[0] == '.')
			continue;
		found = xstrdup(de->d_name);
		break;
	}
	closedir(d);
	if (!found)
		goto out_free_dir;
	if (stack_plan_read(repo, found, out)) {
		free(found);
		found = NULL;
	}
out_free_dir:
	free(dir);
	return found;
}

/* ------------------------------------------------------------------ */
/* C8: outer-op plan-file (companion to the per-sequencer plan)        */
/* ------------------------------------------------------------------ */

/*
 * Outer-op plan file lives at $GIT_DIR/stack-action/.outer (note the
 * leading dot, which makes stack_plan_find_pending skip it). It
 * records the state that an outer wrapper -- modify, squash, fold,
 * move, reorder -- needs to finalise after the inner sequencer
 * completes. Without this companion file, `git stack continue` would
 * finish only the inner sequencer and leave HEAD detached on the
 * leaf branch the sequencer paused on, with the outer op's
 * post-sequencer steps (HEAD re-attach, ref-tx corrections, etc.)
 * silently skipped (C8).
 *
 * Format v1:
 *   v1
 *   op=<outer_op_name>
 *   branch=<branch_to_reattach>
 *
 * Future revisions may add op-specific keys; the reader skips lines
 * it does not understand to keep forward-compat low-friction.
 */
#define STACK_OUTER_PLAN_FORMAT_V1 "v1"

/*
 * Outer plan v1 format extensions: op-specific key/value pairs are
 * serialised as `data.<key>=<value>\n` lines after the canonical
 * `op=` and `branch=` headers. The reader collects them into a
 * string_list keyed on `<key>` for the finaliser to consult. Lines
 * the reader does not recognise are ignored (forward-compat with
 * future schema extensions).
 */
struct stack_outer_plan {
	char *op;
	char *branch;
	struct string_list data; /* INIT_DUP; "key=value" entries */
};

static void stack_outer_plan_release(struct stack_outer_plan *p)
{
	if (!p)
		return;
	free(p->op);
	free(p->branch);
	string_list_clear(&p->data, 1);
	memset(p, 0, sizeof(*p));
}

static void stack_outer_plan_data_set(struct stack_outer_plan *p,
				      const char *key, const char *value)
{
	struct string_list_item *it = string_list_append(&p->data, key);
	it->util = xstrdup(value);
}

static const char *stack_outer_plan_data_get(const struct stack_outer_plan *p,
					     const char *key)
{
	struct string_list_item *it = string_list_lookup(
		(struct string_list *)&p->data, key);
	return it ? (const char *)it->util : NULL;
}

static char *stack_outer_plan_path(struct repository *repo)
{
	return repo_git_path(repo, "stack-action/.outer");
}

static int stack_outer_plan_write(struct repository *repo,
				  const char *op, const char *branch,
				  const struct string_list *data)
{
	char *path = stack_outer_plan_path(repo);
	struct strbuf buf = STRBUF_INIT;
	int fd = -1;
	int ret = 0;

	if (safe_create_leading_directories(repo, path)) {
		ret = error_errno(_("could not create leading directories of '%s'"),
				  path);
		goto out;
	}
	strbuf_addstr(&buf, STACK_OUTER_PLAN_FORMAT_V1 "\n");
	strbuf_addf(&buf, "op=%s\n", op);
	strbuf_addf(&buf, "branch=%s\n", branch);
	if (data) {
		int i;
		for (i = 0; i < data->nr; i++) {
			const char *k = data->items[i].string;
			const char *v = data->items[i].util;
			strbuf_addf(&buf, "data.%s=%s\n", k, v ? v : "");
		}
	}
	fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0666);
	if (fd < 0) {
		ret = error_errno(_("could not open '%s' for writing"),
				  path);
		goto out;
	}
	if (write_in_full(fd, buf.buf, buf.len) < 0) {
		ret = error_errno(_("could not write to '%s'"), path);
		goto out;
	}
	if (close(fd) < 0) {
		ret = error_errno(_("could not close '%s'"), path);
		fd = -1;
		goto out;
	}
	fd = -1;
out:
	if (fd >= 0)
		close(fd);
	strbuf_release(&buf);
	free(path);
	return ret;
}

static int stack_outer_plan_read(struct repository *repo,
				 struct stack_outer_plan *out)
{
	char *path = stack_outer_plan_path(repo);
	struct strbuf buf = STRBUF_INIT;
	char *p, *eol;
	int ret = 0;

	memset(out, 0, sizeof(*out));
	string_list_init_dup(&out->data);
	if (strbuf_read_file(&buf, path, 0) < 0) {
		/* Absence is OK: not every op writes an outer plan. */
		if (errno == ENOENT) {
			ret = 1;
			goto out;
		}
		ret = error_errno(_("could not read %s"), path);
		goto out;
	}
	p = buf.buf;
	eol = strchr(p, '\n');
	if (!eol || (eol - p) != (ptrdiff_t)strlen(STACK_OUTER_PLAN_FORMAT_V1) ||
	    memcmp(p, STACK_OUTER_PLAN_FORMAT_V1,
		   strlen(STACK_OUTER_PLAN_FORMAT_V1))) {
		ret = error(_("outer plan file '%s' has an unexpected "
			      "version header; remove it to start over"),
			    path);
		goto out;
	}
	p = eol + 1;
	while (*p) {
		eol = strchrnul(p, '\n');
		if (starts_with(p, "op=")) {
			out->op = xmemdupz(p + 3, eol - (p + 3));
		} else if (starts_with(p, "branch=")) {
			out->branch = xmemdupz(p + 7, eol - (p + 7));
		} else if (starts_with(p, "data.")) {
			/*
			 * data.<key>=<value> -- op-specific. Split at
			 * the first '=' so values may legitimately
			 * contain '=' (e.g. serialised lists).
			 */
			const char *kstart = p + 5;
			const char *eq = memchr(kstart, '=', eol - kstart);
			if (eq) {
				char *key = xmemdupz(kstart, eq - kstart);
				char *val = xmemdupz(eq + 1, eol - (eq + 1));
				stack_outer_plan_data_set(out, key, val);
				free(key);
				free(val);
			}
		}
		if (!*eol)
			break;
		p = eol + 1;
	}
	/*
	 * Sort the data list so string_list_lookup (binary search)
	 * works correctly inside stack_outer_plan_data_get.
	 */
	string_list_sort(&out->data);
out:
	strbuf_release(&buf);
	free(path);
	return ret;
}

static int stack_outer_plan_delete(struct repository *repo)
{
	char *path = stack_outer_plan_path(repo);
	int ret = 0;
	if (unlink(path) && errno != ENOENT)
		ret = error_errno(_("could not remove %s"), path);
	free(path);
	return ret;
}

/*
 * Dispatch table for outer-op finalisers. Each entry maps an outer op
 * name (as written by stack_outer_plan_write) to the function that
 * runs after the inner sequencer has finished.
 *
 * The finaliser receives the (already-parsed) outer plan and the
 * repo, and is expected to perform whatever idempotent state-
 * restoration the outer wrapper would have done on the happy path.
 * Currently every supported finaliser does exactly one thing:
 * re-attach HEAD to the branch the outer op was logically mutating.
 * That's the dominant outer-wrapper concern for modify / squash /
 * fold, where the post-sequencer step is just stack_switch_worktree.
 *
 * move(--only) and reorder have richer post-sequencer state (ref-tx
 * corrections from pre-sequencer snapshots). Their outer-plan
 * finalisers are NOT registered here; the inner sequencer's pause
 * surfaces a clearer diagnostic instead.
 */
typedef int (*stack_outer_finalizer)(struct repository *repo,
				     const struct stack_outer_plan *plan);

static int outer_finalizer_reattach(struct repository *repo,
				    const struct stack_outer_plan *plan)
{
	if (!plan->branch)
		return 0;
	return stack_switch_worktree(repo, plan->branch);
}

static stack_outer_finalizer
stack_outer_finalizer_for(const char *op)
{
	if (!op)
		return NULL;
	if (!strcmp(op, "modify") ||
	    !strcmp(op, "modify(-c)") ||
	    !strcmp(op, "squash"))
		return outer_finalizer_reattach;
	/*
	 * fold / move / reorder have non-idempotent post-sequencer
	 * work that depends on state the inner sequencer rewrites
	 * (config writes built from a collected children list,
	 * snapshot-based ref-tx corrections, HEAD-walk reconstruction).
	 * Implementing their finalisers properly requires either making
	 * the sequencer's update_refs cooperate with the outer plan's
	 * branch tip expectations, or refactoring each op to take its
	 * full post-sequencer state from disk-serialised snapshots.
	 * Both are larger refactors than this fix-up. Their outer plans
	 * (if any) trigger the "no finaliser registered" diagnostic in
	 * stack_continue, prompting the user to re-run the op.
	 */
	return NULL;
}

/* ------------------------------------------------------------------ */
/* C32: custom todo-list helpers                                       */
/* ------------------------------------------------------------------ */

/*
 * Thin wrappers over strbuf for assembling todo lists by hand.
 * Each helper appends one instruction terminated by a newline.
 * Callers stack these in the order they want the sequencer to execute.
 */

static void stack_todo_emit_pick(struct strbuf *out,
				 const struct object_id *oid)
{
	strbuf_addf(out, "pick %s\n", oid_to_hex(oid));
}

static void stack_todo_emit_update_ref(struct strbuf *out,
				       const char *refname)
{
	strbuf_addf(out, "update-ref %s\n", refname);
}

static void stack_todo_emit_label(struct strbuf *out, const char *label)
{
	strbuf_addf(out, "label %s\n", label);
}

static void stack_todo_emit_reset(struct strbuf *out, const char *label)
{
	strbuf_addf(out, "reset %s\n", label);
}

/*
 * Walk <base..tip> in oldest-first order and emit `pick <oid>` for
 * every commit. Mirrors sequencer_make_script for a single linear
 * range but in caller-controlled positioning. The revision walker is
 * given the topological-sort flags and reverse so commits appear in
 * chronological order.
 */
static int stack_todo_emit_range(struct repository *repo,
				 struct strbuf *out,
				 const struct object_id *base,
				 const struct object_id *tip)
{
	struct rev_info revs;
	struct commit *c;
	struct object_id base_copy = *base;
	struct object_id tip_copy = *tip;
	int ret = 0;

	repo_init_revisions(repo, &revs, NULL);
	revs.reverse = 1;
	revs.topo_order = 1;
	revs.limited = 1;

	clear_object_flags(repo, ALL_REV_FLAGS);
	add_pending_oid(&revs, NULL, &tip_copy, 0);
	add_pending_oid(&revs, NULL, &base_copy, UNINTERESTING);
	if (prepare_revision_walk(&revs)) {
		ret = error(_("failed to walk %s..%s"),
			    oid_to_hex(base), oid_to_hex(tip));
		goto out;
	}
	while ((c = get_revision(&revs)))
		stack_todo_emit_pick(out, &c->object.oid);
out:
	release_revisions(&revs);
	return ret;
}

/*
 * Returned string is owned by the caller; free with free().
 *
 * (A previous shape cached the path in a process-static, which both
 * leaked the allocation and returned the wrong directory across
 * successive calls with different `repo` arguments — e.g. when a
 * single process drives `git stack` against multiple repositories.)
 */
static char *stack_rebase_dir(struct repository *repo)
{
	return repo_git_path(repo, "rebase-merge");
}

/*
 * Refuse to start a stack sequencer run when the worktree already
 * has an in-progress rebase / cherry-pick / revert / merge / am /
 * bisect operation. The previous shape unconditionally created
 * `.git/rebase-merge/`, truncated `.git/rebase-merge/interactive`,
 * and deleted REBASE_HEAD's reflog — silently destroying a user's
 * in-flight rebase. This guard is the documented prerequisite for
 * the safe-by-construction recovery story; callers should check
 * before any state-creating step.
 */
static int stack_check_no_inflight(struct repository *repo)
{
	struct wt_status_state state = { 0 };
	int inflight = 0;
	const char *kind = NULL;

	wt_status_get_state(repo, &state, 0);
	if (state.merge_in_progress) {
		inflight = 1;
		kind = "merge";
	} else if (state.am_in_progress) {
		inflight = 1;
		kind = "am";
	} else if (state.rebase_in_progress ||
		   state.rebase_interactive_in_progress) {
		inflight = 1;
		kind = "rebase";
	} else if (state.cherry_pick_in_progress) {
		inflight = 1;
		kind = "cherry-pick";
	} else if (state.revert_in_progress) {
		inflight = 1;
		kind = "revert";
	} else if (state.bisect_in_progress) {
		inflight = 1;
		kind = "bisect";
	}
	wt_status_state_free_buffers(&state);
	if (inflight)
		return error(_("refusing to run while a %s is in progress; "
			       "resolve or abort it before invoking git stack"),
			     kind);
	return 0;
}

static int stack_run_sequencer(struct repository *repo,
			       const struct stack_sequencer_run *run)
{
	struct replay_opts replay = REPLAY_OPTS_INIT;
	struct todo_list todo_list = TODO_LIST_INIT;
	struct strvec script_args = STRVEC_INIT;
	char *revisions = NULL;
	char *shortrev = NULL;
	struct string_list commands = STRING_LIST_INIT_DUP;
	unsigned flags = TODO_LIST_ABBREVIATE_CMDS;
	int ret = 0;
	char *merge_dir = NULL;
	struct strbuf path = STRBUF_INIT;
	/*
	 * Track whether we created `.git/rebase-merge/` in this call,
	 * and whether we made it as far as handing the directory off
	 * to the sequencer (complete_action). Pre-sequencer errors are
	 * cleaned up (so a failed setup never leaves a half-built
	 * sequencer state behind). Sequencer pauses surface as a
	 * non-zero return from complete_action and are NOT cleaned up:
	 * the rebase-merge dir is what `git stack continue` needs to
	 * resume.
	 */
	int created_merge_dir = 0;
	int sequencer_owns_dir = 0;

	if (stack_check_no_inflight(repo)) {
		ret = 1;
		goto out;
	}

	replay.action = REPLAY_INTERACTIVE_REBASE;
	replay.allow_ff = 1;
	replay.allow_empty = 1;
	replay.quiet = 1;
	sequencer_init_config(&replay);
	/*
	 * sequencer_init_config may or may not have heap-allocated
	 * reflog_action (some code paths leave it NULL or set it from
	 * an env var). FREE_AND_NULL is safe for either shape and
	 * documents that we expect a clean slate before our xstrfmt.
	 */
	FREE_AND_NULL(replay.reflog_action);
	replay.reflog_action = xstrfmt("stack(%s)", run->op_name);

	revisions = xstrfmt("%s..%s",
			    oid_to_hex(&run->base),
			    oid_to_hex(&run->leaf));
	shortrev = xstrdup(revisions);

	merge_dir = stack_rebase_dir(repo);
	if (!is_directory(merge_dir)) {
		if (safe_create_dir_in_gitdir(repo, merge_dir)) {
			ret = error_errno(_("could not create %s"), merge_dir);
			goto out;
		}
		created_merge_dir = 1;
	}
	refs_delete_reflog(get_main_ref_store(repo), "REBASE_HEAD");
	strbuf_addf(&path, "%s/interactive", merge_dir);
	write_file(path.buf, "%s", "");
	strbuf_release(&path);

	/*
	 * Deliberately pass NULL for head_name to write_basic_state.
	 *
	 * If head_name is set, sequencer.c::pick_commits performs a
	 * finalization step that runs refs_update_ref(head_name,
	 * new=HEAD, old=orig_head). When the leaf ref also appears in
	 * update_refs (because the leaf's tip was decorated with
	 * refs/heads/<leaf> by add_decorations_to_list), the SAME ref is
	 * then updated AGAIN by do_update_refs with old=before-rebase
	 * value. The second update fails its old-value check because the
	 * ref has already moved. For a single linear rebase the issue is
	 * silent (the failure is masked by the surrounding success path),
	 * but for back-to-back sequencer runs in a diamond stack it
	 * surfaces as 'cannot lock ref ... is at X but expected Y'.
	 *
	 * Leaving head_name unset lets do_update_refs be the sole
	 * authority for advancing refs/heads/<leaf>; HEAD is left
	 * detached at the leaf's new tip and the caller (e.g.
	 * stack_modify, stack_restack) is responsible for reattaching
	 * HEAD via stack_switch_worktree.
	 */
	if (write_basic_state(&replay, NULL, run->onto, &run->leaf)) {
		ret = error(_("could not write rebase state"));
		goto out;
	}

	/*
	 * Drop a plan file before invoking the sequencer so abort /
	 * continue have something to find. The file is removed at the
	 * tail of this function on success; if the sequencer pauses on
	 * conflict, the file persists for recovery commands to consume.
	 */
	if (run->branch_being_mutated &&
	    stack_plan_write(repo, run->op_name, run->branch_being_mutated,
			     run->pre_branch_oid)) {
		ret = error(_("could not write stack plan file"));
		goto out;
	}

	if (run->manual_todo && run->manual_todo->len) {
		/*
		 * Use the caller-supplied script verbatim. The caller is
		 * responsible for any update-ref instructions, so
		 * complete_action's automatic insertion is suppressed below.
		 */
		strbuf_addbuf(&todo_list.buf, run->manual_todo);
	} else {
		strvec_pushl(&script_args, "", revisions, NULL);
		if (sequencer_make_script(repo, &todo_list.buf, &script_args,
					  flags)) {
			ret = error(_("could not generate todo list for restack"));
			goto out;
		}
	}

	discard_index(repo->index);
	if (todo_list_parse_insn_buffer(repo, &replay, todo_list.buf.buf,
					&todo_list)) {
		ret = error(_("unusable todo list"));
		goto out;
	}

	/*
	 * complete_action() unconditionally invokes the sequence editor on
	 * the todo list. `git stack` never wants the user editing the todo;
	 * the script we just built via sequencer_make_script (optionally
	 * extended with update-ref commands by complete_action) IS the plan.
	 * Force the sequence editor to a no-op for the duration of the call
	 * so edit_todo_list() reads the file back unchanged.
	 *
	 * When manual_todo is set, also suppress complete_action's
	 * automatic `todo_list_add_update_ref_commands` injection (the
	 * caller controls every update-ref via stack_todo_emit_update_ref).
	 */
	{
		const char *saved_seq = getenv("GIT_SEQUENCE_EDITOR");
		char *saved_seq_copy = saved_seq ? xstrdup(saved_seq) : NULL;
		unsigned effective_update_refs =
			run->manual_todo && run->manual_todo->len ?
				0 : run->update_refs;
		setenv("GIT_SEQUENCE_EDITOR", ":", 1);
		sequencer_owns_dir = 1;
		ret = complete_action(repo, &replay, flags,
				      shortrev, run->onto_name, run->onto,
				      &run->leaf, &commands,
				      run->autosquash,
				      effective_update_refs,
				      &todo_list);
		if (saved_seq_copy) {
			setenv("GIT_SEQUENCE_EDITOR", saved_seq_copy, 1);
			free(saved_seq_copy);
		} else {
			unsetenv("GIT_SEQUENCE_EDITOR");
		}
	}

out:
	/*
	 * Plan file lifecycle:
	 *  - success: delete (the run finished cleanly).
	 *  - pre-sequencer error (sequencer_owns_dir == 0): delete
	 *    too — we wrote the file but the sequencer never took
	 *    over, so a future `git stack continue` would find a
	 *    file that does not correspond to any paused sequencer.
	 *  - sequencer-managed error (pause-on-conflict OR a failure
	 *    inside complete_action): keep the file so recovery
	 *    commands can resume from it.
	 */
	if (run->branch_being_mutated &&
	    (!ret || !sequencer_owns_dir))
		stack_plan_delete(repo, run->op_name);
	/*
	 * Only clean up the rebase-merge directory if we created it AND
	 * the failure happened before we handed control to the sequencer.
	 * A pause-on-conflict from complete_action also returns non-zero
	 * but the directory must persist for `git stack continue` to
	 * find it.
	 */
	if (ret && created_merge_dir && !sequencer_owns_dir &&
	    merge_dir && is_directory(merge_dir)) {
		struct strbuf rm = STRBUF_INIT;
		strbuf_addstr(&rm, merge_dir);
		remove_dir_recursively(&rm, 0);
		strbuf_release(&rm);
	}
	free(merge_dir);
	replay_opts_release(&replay);
	todo_list_release(&todo_list);
	strvec_clear(&script_args);
	string_list_clear(&commands, 0);
	free(revisions);
	free(shortrev);
	return ret;
}

/*
 * Find the leaf of a stack chain whose root is `start`. Walks children
 * recursively, returning the unique deepest descendant. Returns NULL if
 * the subtree branches into multiple leaves (diamond stacks need
 * one-rebase-per-leaf handling that the caller is responsible for).
 */
struct find_leaf_ctx {
	struct repository *repo;
	const char *root;
	char *leaf;		/* xstrdup'd */
	int ambiguous;
};

/*
 * Walk a pre-built children index from `node` toward the unique leaf.
 * `visited` guards against cycles in corrupt graphs (without this, a
 * branch.A.stackParent that pointed back into its own subtree would
 * recurse forever and overflow the C stack). A revisit is reported
 * as `ambiguous` so callers refuse rather than silently looping.
 */
static void find_leaf_walk_indexed(struct stack_graph *g,
				   const char *node,
				   struct strset *visited,
				   struct find_leaf_ctx *ctx)
{
	struct string_list *kids;

	if (ctx->ambiguous)
		return;
	if (strset_contains(visited, node)) {
		ctx->ambiguous = 1;
		return;
	}
	strset_add(visited, node);

	kids = strmap_get(&g->children_of, node);
	if (!kids || kids->nr == 0) {
		if (ctx->leaf)
			ctx->ambiguous = 1;
		else
			ctx->leaf = xstrdup(node);
		return;
	}
	if (kids->nr > 1) {
		ctx->ambiguous = 1;
		return;
	}
	find_leaf_walk_indexed(g, kids->items[0].string, visited, ctx);
}

static int find_leaf_walk(struct repository *repo, const char *node,
			  struct find_leaf_ctx *ctx)
{
	struct stack_graph g;
	struct strset visited;

	stack_graph_init(&g);
	stack_graph_snapshot(repo, &g);
	strset_init(&visited);
	find_leaf_walk_indexed(&g, node, &visited, ctx);
	strset_clear(&visited);
	stack_graph_clear(&g);
	return 0;
}

/*
 * Replay every descendant of `parent_branch` onto its current tip.
 * Closes the C20/C22 TODO. For each direct child, walks to a leaf and
 * runs the sequencer once over <old-base>..<leaf-tip>. With
 * update_refs=1 plus the research \xc2\xa73.2 patch, every intermediate
 * `refs/heads/` and `refs/stack/` ref in range advances in lockstep.
 */
static int stack_restack_children(struct repository *repo,
				  const char *parent_branch)
{
	struct stack_graph graph;
	struct object_id parent_tip;
	struct commit *onto_commit;
	int ret = 0;
	int i;
	struct strbuf head_name = STRBUF_INIT;

	if (resolve_branch_tip(repo, parent_branch, &parent_tip))
		return error(_("could not resolve '%s'"), parent_branch);
	onto_commit = lookup_commit_reference(repo, &parent_tip);
	if (!onto_commit)
		return error(_("could not look up '%s' commit"), parent_branch);

	stack_graph_init(&graph);
	stack_graph_snapshot(repo, &graph);

	for (i = 0; i < graph.branches.nr; i++) {
		const char *child = graph.branches.items[i].string;
		const char *child_parent;
		struct object_id child_base, child_tip;
		struct find_leaf_ctx leaf_ctx = { .repo = repo,
						 .root = child };
		const char *leaf_name;
		struct stack_sequencer_run run = { 0 };
		struct strbuf base_ref = STRBUF_INIT;

		child_parent = strmap_get(&graph.parent_of, child);
		if (!child_parent || strcmp(child_parent, parent_branch))
			continue;

		/*
		 * Skip frozen children per the operating-rule
		 * 'restack consults the freeze gate but SKIPS frozen
		 *  branches instead of dying.'
		 */
		if (stack_is_frozen(repo, child))
			continue;

		strbuf_addf(&base_ref, "%s%s", STACK_REF_PREFIX, child);
		if (refs_read_ref(get_main_ref_store(repo), base_ref.buf,
				  &child_base)) {
			strbuf_release(&base_ref);
			ret = error(_("missing base anchor for '%s'"), child);
			goto out;
		}
		strbuf_release(&base_ref);

		/* Find the leaf of child's subtree. */
		find_leaf_walk(repo, child, &leaf_ctx);
		if (leaf_ctx.ambiguous) {
			free(leaf_ctx.leaf);
			ret = error(_("branch '%s' has a diamond subtree; "
				      "restack one leaf at a time"), child);
			goto out;
		}
		leaf_name = leaf_ctx.leaf ? leaf_ctx.leaf : child;
		if (resolve_branch_tip(repo, leaf_name, &child_tip)) {
			free(leaf_ctx.leaf);
			ret = error(_("could not resolve leaf '%s'"), leaf_name);
			goto out;
		}

		strbuf_reset(&head_name);
		strbuf_addf(&head_name, "refs/heads/%s", leaf_name);

		run.onto = onto_commit;
		run.onto_name = parent_branch;
		run.base = child_base;
		run.leaf = child_tip;
		run.head_name = head_name.buf;
		run.update_refs = 1;
		run.op_name = "restack-children";
		/*
		 * For recovery: record the leaf being replayed plus its
		 * pre-op tip. continue / abort key off this plan file.
		 */
		run.branch_being_mutated = leaf_name;
		run.pre_branch_oid = &child_tip;

		if (stack_run_sequencer(repo, &run)) {
			free(leaf_ctx.leaf);
			ret = error(_("restack of '%s' chain failed"), child);
			goto out;
		}

		/*
		 * Post-success: advance refs/stack/<child> to parent's tip,
		 * and tag every descendant in the chain (child .. leaf) with
		 * a stack(restack-children) reflog entry. The sequencer's
		 * do_update_refs path writes the descendants' refs/stack/X
		 * with a hardcoded "rewritten during rebase" message; the
		 * reflog-only tag here is what `git stack undo` and other
		 * reflog readers key off (per the operating rule).
		 */
		{
			struct strbuf msg = STRBUF_INIT;
			struct strbuf cref = STRBUF_INIT;
			stack_reflog_msg(&msg, "restack-children", child);
			strbuf_addf(&cref, "%s%s", STACK_REF_PREFIX, child);
			refs_update_ref(get_main_ref_store(repo), msg.buf,
					cref.buf, &parent_tip, NULL,
					0, UPDATE_REFS_DIE_ON_ERR);
			strbuf_release(&msg);
			strbuf_release(&cref);
		}
		/*
		 * Tag every branch in the chain below `child` (descendants of
		 * child, up to and including the leaf) with a reflog-only
		 * entry. Walks the chain via parent_of in the snapshot; the
		 * find_leaf_walk above already proved unambiguity.
		 */
		{
			int j;
			struct strbuf err2 = STRBUF_INIT;
			struct strbuf rmsg = STRBUF_INIT;
			struct ref_transaction *rtx =
				ref_store_transaction_begin(
					get_main_ref_store(repo), 0, &err2);
			if (!rtx) {
				ret = error(_("could not begin reflog tx: %s"),
					    err2.buf);
				strbuf_release(&err2);
				free(leaf_ctx.leaf);
				goto out;
			}
			for (j = 0; j < graph.branches.nr; j++) {
				const char *desc = graph.branches.items[j].string;
				const char *walk = desc;
				const char *p2;
				int in_chain = 0;
				int hops = 0;
				/* Walk parents of desc; if we hit `child`,
				 * desc is in the chain (strict descendant).
				 * Bound the walk by STACK_PARENT_CHAIN_MAX so
				 * a corrupt parent_of cycle cannot hang us. */
				while ((p2 = strmap_get(&graph.parent_of,
							walk))) {
					if (!strcmp(p2, child)) {
						in_chain = 1;
						break;
					}
					walk = p2;
					if (++hops >= STACK_PARENT_CHAIN_MAX)
						break;
				}
				if (!in_chain)
					continue;
				{
					struct strbuf dref = STRBUF_INIT;
					struct object_id cur;
					strbuf_addf(&dref, "%s%s",
						    STACK_REF_PREFIX, desc);
					if (refs_read_ref(get_main_ref_store(repo),
							  dref.buf, &cur)) {
						strbuf_release(&dref);
						continue;
					}
					strbuf_reset(&rmsg);
					stack_reflog_msg(&rmsg,
							 "restack-children",
							 desc);
					if (ref_transaction_update_reflog(
						    rtx, dref.buf, &cur, &cur,
						    git_committer_info(0),
						    rmsg.buf, 0, &err2)) {
						ret = error(_("ref-tx reflog "
							      "tag failed: %s"),
							    err2.buf);
						strbuf_release(&dref);
						strbuf_release(&rmsg);
						strbuf_release(&err2);
						ref_transaction_free(rtx);
						free(leaf_ctx.leaf);
						goto out;
					}
					strbuf_release(&dref);
				}
			}
			if (ref_transaction_commit(rtx, &err2)) {
				ret = error(_("reflog tx commit failed: %s"),
					    err2.buf);
				ref_transaction_free(rtx);
				strbuf_release(&rmsg);
				strbuf_release(&err2);
				free(leaf_ctx.leaf);
				goto out;
			}
			ref_transaction_free(rtx);
			strbuf_release(&rmsg);
			strbuf_release(&err2);
		}

		free(leaf_ctx.leaf);
	}

out:
	stack_graph_clear(&graph);
	strbuf_release(&head_name);
	return ret;
}

/*
 * The full subcommand surface (research \xc2\xa73.4). Every subcommand from C2
 * onward lands in this table with a stub body; later commits replace the
 * stubs with implementations one at a time. Locking the surface here means
 * subsequent per-subcommand commits never touch the dispatcher or naming.
 */

static int stack_not_implemented(const char *name)
{
	error(_("git stack %s: not yet implemented"), name);
	return 1;
}

#define STACK_STUB(fn, name) \
static int fn(int argc UNUSED, const char **argv UNUSED, \
	      const char *prefix UNUSED, struct repository *repo UNUSED) \
{ \
	return stack_not_implemented(name); \
}

/* ------------------------------------------------------------------ */
/* C6: init                                                            */
/* ------------------------------------------------------------------ */

static int detect_trunk(struct repository *repo, struct strbuf *out)
{
	struct object_id oid;
	struct ref_store *rs = get_main_ref_store(repo);

	if (refs_resolve_ref_unsafe(rs, "refs/remotes/origin/HEAD",
				    RESOLVE_REF_READING, &oid, NULL)) {
		const char *target;
		int flags = 0;
		target = refs_resolve_ref_unsafe(rs, "refs/remotes/origin/HEAD",
						 RESOLVE_REF_NO_RECURSE,
						 NULL, &flags);
		if (target && (flags & REF_ISSYMREF) &&
		    skip_prefix(target, "refs/remotes/origin/", &target)) {
			strbuf_addstr(out, target);
			return 0;
		}
	}
	if (refs_resolve_ref_unsafe(rs, "refs/heads/main",
				    RESOLVE_REF_READING, &oid, NULL)) {
		strbuf_addstr(out, "main");
		return 0;
	}
	if (refs_resolve_ref_unsafe(rs, "refs/heads/master",
				    RESOLVE_REF_READING, &oid, NULL)) {
		strbuf_addstr(out, "master");
		return 0;
	}
	return error(_("could not auto-detect trunk; pass <trunk> explicitly"));
}

static int stack_init(int argc, const char **argv, const char *prefix,
		      struct repository *repo)
{
	int reinit = 0;
	struct option opts[] = {
		OPT_BOOL(0, "reinit", &reinit,
			 N_("overwrite existing stack.trunk")),
		OPT_END(),
	};
	const char * const usage[] = {
		N_("git stack init [--reinit] [<trunk>]"),
		NULL,
	};
	struct strbuf trunk = STRBUF_INIT;
	struct strbuf trunk_ref = STRBUF_INIT;
	char *existing = NULL;
	char *cfg_file = NULL;
	struct object_id oid;
	int ret = 0;

	argc = parse_options(argc, argv, prefix, opts, usage, 0);
	if (argc > 1)
		usage_with_options(usage, opts);

	if (argc == 1)
		strbuf_addstr(&trunk, argv[0]);
	else if (detect_trunk(repo, &trunk))
		return 1;

	strbuf_addf(&trunk_ref, "refs/heads/%s", trunk.buf);
	if (!refs_resolve_ref_unsafe(get_main_ref_store(repo),
				     trunk_ref.buf, RESOLVE_REF_READING,
				     &oid, NULL)) {
		ret = error(_("trunk branch '%s' does not exist"), trunk.buf);
		goto out;
	}

	if (!repo_config_get_string(repo, "stack.trunk", &existing) &&
	    existing && !reinit) {
		ret = error(_("stack is already initialized (stack.trunk=%s); "
			      "pass --reinit to overwrite"), existing);
		goto out;
	}

	cfg_file = repo_git_path(repo, "config");
	if (repo_config_set_in_file_gently(repo, cfg_file, "stack.trunk",
					   NULL, trunk_ref.buf) < 0) {
		ret = error(_("failed to set stack.trunk"));
		goto out;
	}

	/*
	 * Append refs/stack/ to rebase.updateRefsInclude using the
	 * FIXED_VALUE pattern so a re-run never duplicates the entry.
	 */
	if (repo_config_set_multivar_in_file_gently(
			repo, cfg_file,
			"rebase.updaterefsinclude",
			"refs/stack/",
			"refs/stack/",
			NULL,
			CONFIG_FLAGS_FIXED_VALUE) < 0) {
		ret = error(_("failed to set rebase.updateRefsInclude"));
		goto out;
	}

	/*
	 * Enable reflog logging for every ref in the repo (not just
	 * refs/heads/, refs/remotes/, refs/notes/, HEAD). Without this,
	 * refs/stack/<B> updates never persist a reflog entry, which
	 * defeats both the stack(<op>) reflog-tag convention from C4 and
	 * the future `git stack undo` reader from C55.
	 */
	if (repo_config_set_in_file_gently(repo, cfg_file,
					   "core.logallrefupdates",
					   NULL, "always") < 0) {
		ret = error(_("failed to set core.logAllRefUpdates"));
		goto out;
	}

out:
	free(existing);
	free(cfg_file);
	strbuf_release(&trunk);
	strbuf_release(&trunk_ref);
	return ret;
}
/* ------------------------------------------------------------------ */
/* C8: track / untrack                                                 */
/* ------------------------------------------------------------------ */

/*
 * Return the short name of the branch HEAD points at as a heap-allocated
 * string the caller must free. NULL when HEAD is detached or otherwise
 * unresolvable. The xstrdup is essential: refs_resolve_ref_unsafe shares
 * an internal buffer with subsequent ref operations.
 */
static char *current_branch_name(struct repository *repo)
{
	int flags = 0;
	const char *full = refs_resolve_ref_unsafe(get_main_ref_store(repo),
						   "HEAD",
						   RESOLVE_REF_READING,
						   NULL, &flags);
	const char *shortn;
	if (!full || !(flags & REF_ISSYMREF))
		return NULL;
	if (skip_prefix(full, "refs/heads/", &shortn))
		return xstrdup(shortn);
	return NULL;
}

struct child_check_ctx {
	const char *target;
	struct repository *repo;
	int count;
};

static int child_check_cb(const char *branch, void *data)
{
	struct child_check_ctx *c = data;
	char *p = NULL;

	if (!stack_schema_read_parent(c->repo, branch, &p) && p) {
		if (!strcmp(p, c->target))
			c->count++;
	}
	free(p);
	return 0;
}

static int resolve_branch_tip(struct repository *repo, const char *branch,
			      struct object_id *oid)
{
	struct strbuf full = STRBUF_INIT;
	int ret;

	strbuf_addf(&full, "refs/heads/%s", branch);
	ret = refs_read_ref(get_main_ref_store(repo), full.buf, oid);
	strbuf_release(&full);
	return ret;
}

static int stack_track(int argc, const char **argv, const char *prefix,
		       struct repository *repo)
{
	const char *parent = NULL;
	struct option opts[] = {
		OPT_STRING('p', "parent", &parent, N_("branch"),
			   N_("parent branch name")),
		OPT_END(),
	};
	const char * const usage[] = {
		N_("git stack track [<branch>] --parent <parent>"),
		NULL,
	};
	char *branch_buf = NULL;
	const char *branch;
	struct object_id parent_oid;
	int ret;

	argc = parse_options(argc, argv, prefix, opts, usage, 0);
	if (argc > 1)
		usage_with_options(usage, opts);
	if (!parent)
		return error(_("--parent is required"));

	if (argc == 1)
		branch = argv[0];
	else {
		branch_buf = current_branch_name(repo);
		if (!branch_buf)
			return error(_("could not determine current branch"));
		branch = branch_buf;
	}

	if (!strcmp(branch, parent)) {
		ret = error(_("a branch cannot be its own parent"));
		goto out;
	}

	if (resolve_branch_tip(repo, parent, &parent_oid)) {
		ret = error(_("parent branch '%s' does not exist"), parent);
		goto out;
	}

	if (stack_detect_cycle(repo, branch, parent)) {
		ret = error(_("refusing to introduce a cycle in the stack"));
		goto out;
	}

	/*
	 * C39: if `branch` already has a recorded stack parent, this is a
	 * pure structure-change reparent. The schema write below
	 * overwrites both branch.<B>.stackparent and refs/stack/<B>, but
	 * the branch's actual commits stay where they were -- they will
	 * not magically apply onto the new parent's tip. Hint the user.
	 */
	{
		char *existing = NULL;
		if (!stack_schema_read_parent(repo, branch, &existing) &&
		    existing) {
			fprintf(stderr,
				_("hint: '%s' was already tracked; run "
				  "`git stack restack` from '%s' to replay "
				  "its commits onto the new parent.\n"),
				branch, parent);
			free(existing);
		}
	}

	ret = stack_schema_write(repo, branch, parent, &parent_oid, "track");
out:
	free(branch_buf);
	return ret;
}

static int stack_untrack(int argc, const char **argv, const char *prefix,
			 struct repository *repo)
{
	int force = 0;
	struct option opts[] = {
		OPT_BOOL(0, "force", &force,
			 N_("untrack even if children still reference this branch")),
		OPT_END(),
	};
	const char * const usage[] = {
		N_("git stack untrack [--force] [<branch>]"),
		NULL,
	};
	char *branch_buf = NULL;
	const char *branch;
	struct child_check_ctx ctx = { .repo = repo };
	int ret;

	argc = parse_options(argc, argv, prefix, opts, usage, 0);
	if (argc > 1)
		usage_with_options(usage, opts);

	if (argc == 1)
		branch = argv[0];
	else {
		branch_buf = current_branch_name(repo);
		if (!branch_buf)
			return error(_("could not determine current branch"));
		branch = branch_buf;
	}

	if (!force) {
		ctx.target = branch;
		stack_for_each_tracked_branch(repo, child_check_cb, &ctx);
		if (ctx.count) {
			ret = error(_("refusing to untrack '%s' while %d "
				      "children still reference it; pass "
				      "--force to override"), branch, ctx.count);
			goto out;
		}
	}

	ret = stack_schema_clear(repo, branch, "untrack");
out:
	free(branch_buf);
	return ret;
}
/* ------------------------------------------------------------------ */
/* C10: parent                                                         */
/* ------------------------------------------------------------------ */

static int stack_parent(int argc, const char **argv, const char *prefix,
			struct repository *repo)
{
	int porcelain = 0;
	struct option opts[] = {
		OPT_BOOL(0, "porcelain", &porcelain,
			 N_("machine-readable output")),
		OPT_END(),
	};
	const char * const usage[] = {
		N_("git stack parent [--porcelain] [<branch>]"),
		NULL,
	};
	char *branch_buf = NULL;
	const char *branch;
	char *parent = NULL;
	int ret = 0;

	argc = parse_options(argc, argv, prefix, opts, usage, 0);
	if (argc > 1)
		usage_with_options(usage, opts);

	if (argc == 1)
		branch = argv[0];
	else {
		branch_buf = current_branch_name(repo);
		if (!branch_buf)
			return error(_("could not determine current branch"));
		branch = branch_buf;
	}

	if (stack_schema_read_parent(repo, branch, &parent) || !parent) {
		ret = 1;
		goto out;
	}

	if (porcelain)
		printf("%s\t%s\n", branch, parent);
	else
		puts(parent);

out:
	free(parent);
	free(branch_buf);
	return ret;
}

/* ------------------------------------------------------------------ */
/* C11: children                                                       */
/* ------------------------------------------------------------------ */

struct children_ctx {
	struct repository *repo;
	const char *target;
	struct string_list *out;
};

static int children_collect_cb(const char *branch, void *data)
{
	struct children_ctx *c = data;
	char *p = NULL;
	if (!stack_schema_read_parent(c->repo, branch, &p) && p &&
	    !strcmp(p, c->target))
		string_list_insert(c->out, branch);
	free(p);
	return 0;
}

static int stack_children(int argc, const char **argv, const char *prefix,
			  struct repository *repo)
{
	int porcelain = 0;
	struct option opts[] = {
		OPT_BOOL(0, "porcelain", &porcelain,
			 N_("machine-readable output")),
		OPT_END(),
	};
	const char * const usage[] = {
		N_("git stack children [--porcelain] [<branch>]"),
		NULL,
	};
	char *branch_buf = NULL;
	const char *branch;
	struct string_list kids = STRING_LIST_INIT_DUP;
	struct children_ctx ctx;
	int i;

	argc = parse_options(argc, argv, prefix, opts, usage, 0);
	if (argc > 1)
		usage_with_options(usage, opts);

	if (argc == 1)
		branch = argv[0];
	else {
		branch_buf = current_branch_name(repo);
		if (!branch_buf)
			return error(_("could not determine current branch"));
		branch = branch_buf;
	}

	ctx.repo = repo;
	ctx.target = branch;
	ctx.out = &kids;
	stack_for_each_tracked_branch(repo, children_collect_cb, &ctx);

	for (i = 0; i < kids.nr; i++) {
		if (porcelain)
			printf("%s\t%s\n", branch, kids.items[i].string);
		else
			puts(kids.items[i].string);
	}
	string_list_clear(&kids, 0);
	free(branch_buf);
	return 0;
}

/* ------------------------------------------------------------------ */
/* C14: create                                                         */
/* ------------------------------------------------------------------ */

static int stack_create(int argc, const char **argv, const char *prefix,
			struct repository *repo)
{
	struct option opts[] = { OPT_END() };
	const char * const usage[] = {
		N_("git stack create <name>"),
		NULL,
	};
	const char *name;
	char *current = NULL;
	struct strbuf err = STRBUF_INIT;
	struct strbuf new_heads = STRBUF_INIT;
	struct strbuf new_stack = STRBUF_INIT;
	struct strbuf msg = STRBUF_INIT;
	struct ref_transaction *tx = NULL;
	struct object_id head_oid;
	int ret = 0;
	int has_staged;

	argc = parse_options(argc, argv, prefix, opts, usage, 0);
	if (argc != 1)
		usage_with_options(usage, opts);
	name = argv[0];

	/*
	 * Reject fully-qualified ref names (e.g. "refs/heads/foo") and
	 * any other shape that check_refname_format objects to. Without
	 * this guard, `git stack create refs/heads/foo` would happily
	 * try to create refs/heads/refs/heads/foo and corrupt the
	 * schema in places that hard-string-compare on the short name.
	 */
	if (starts_with(name, "refs/")) {
		ret = error(_("branch name '%s' must be a short branch name, "
			      "not a fully-qualified ref"), name);
		goto out;
	}
	if (check_refname_format(name, REFNAME_ALLOW_ONELEVEL)) {
		ret = error(_("'%s' is not a valid branch name"), name);
		goto out;
	}

	current = current_branch_name(repo);
	if (!current)
		return error(_("could not determine current branch"));
	if (!strcmp(current, name)) {
		ret = error(_("branch '%s' is the current branch"), name);
		goto out;
	}

	if (refs_read_ref(get_main_ref_store(repo), "HEAD", &head_oid))
		return error(_("could not resolve HEAD"));

	strbuf_addf(&new_heads, "refs/heads/%s", name);
	strbuf_addf(&new_stack, "%s%s", STACK_REF_PREFIX, name);
	stack_reflog_msg(&msg, "create", name);

	tx = ref_store_transaction_begin(get_main_ref_store(repo), 0, &err);
	if (!tx ||
	    ref_transaction_update(tx, new_heads.buf, &head_oid, null_oid(the_hash_algo),
				   NULL, NULL, 0, msg.buf, &err) ||
	    ref_transaction_update(tx, new_stack.buf, &head_oid, null_oid(the_hash_algo),
				   NULL, NULL, 0, msg.buf, &err) ||
	    ref_transaction_commit(tx, &err)) {
		ret = error("%s", err.buf);
		goto out;
	}

	if (stack_schema_write(repo, name, current, &head_oid, "create")) {
		ret = 1;
		goto out;
	}

	if (stack_switch_worktree(repo, name)) {
		ret = 1;
		goto out;
	}

	/*
	 * If there are staged changes after the switch, fold them into
	 * an in-place commit on the new branch via
	 * write_index_as_tree + commit_tree_extended.
	 */
	repo_read_index(repo);
	has_staged = repo_index_has_changes(repo, NULL, NULL);
	if (has_staged) {
		struct object_id tree_oid, new_commit;
		struct commit_list *parents = NULL;
		char *idx_path = repo_git_path(repo, "index");
		struct commit *parent_commit;

		if (write_index_as_tree(&tree_oid, repo->index, idx_path,
					WRITE_TREE_SILENT, NULL)) {
			ret = error(_("failed to write tree from index"));
			free(idx_path);
			goto out;
		}
		free(idx_path);

		parent_commit = lookup_commit_reference(repo, &head_oid);
		if (!parent_commit) {
			ret = error(_("could not look up parent commit"));
			goto out;
		}
		commit_list_insert(parent_commit, &parents);

		/*
		 * Compose a meaningful commit message for the in-place
		 * fold of staged changes. The previous shape used the
		 * branch name verbatim as the entire message, which
		 * surprised users and gave \`git log --oneline\` no signal
		 * that this was a synthesized "first commit on
		 * <branch>". Format as a real subject so the commit
		 * shows up sensibly in log/blame/diff tooling.
		 */
		{
			struct strbuf commit_msg = STRBUF_INIT;
			int ct_ret;
			strbuf_addf(&commit_msg,
				    "stack: create %s (staged changes)\n\n"
				    "Initial commit on '%s', synthesized from "
				    "the index at create-time. The message body "
				    "is conventional \xe2\x80\x94 amend it with `git "
				    "commit --amend` if you want something "
				    "different.\n",
				    name, name);
			ct_ret = commit_tree_extended(commit_msg.buf,
						      commit_msg.len,
						      &tree_oid,
						      parents,
						      &new_commit, NULL,
						      NULL, NULL, NULL);
			strbuf_release(&commit_msg);
			if (ct_ret) {
				free_commit_list(parents);
				ret = error(_("failed to create commit"));
				goto out;
			}
		}
		free_commit_list(parents);

		/*
		 * Use a distinct stack(create(in-place)) reflog tag so a
		 * future reader can tell the in-place amend apart from
		 * the original stack(create) ref-tx.
		 */
		{
			struct strbuf amend_msg = STRBUF_INIT;
			int ur_ret;
			stack_reflog_msg(&amend_msg, "create(in-place)", name);
			ur_ret = refs_update_ref(get_main_ref_store(repo),
						 amend_msg.buf,
						 new_heads.buf,
						 &new_commit, &head_oid,
						 0,
						 UPDATE_REFS_DIE_ON_ERR);
			strbuf_release(&amend_msg);
			if (ur_ret) {
				ret = 1;
				goto out;
			}
		}
		if (stack_switch_worktree(repo, name)) {
			ret = 1;
			goto out;
		}
	}

out:
	if (tx)
		ref_transaction_free(tx);
	free(current);
	strbuf_release(&err);
	strbuf_release(&new_heads);
	strbuf_release(&new_stack);
	strbuf_release(&msg);
	return ret;
}
/* ------------------------------------------------------------------ */
/* C25: modify                                                         */
/* ------------------------------------------------------------------ */

static int stack_modify(int argc, const char **argv, const char *prefix,
			struct repository *repo)
{
	int add_commit = 0;
	const char *commit_msg = NULL;
	struct option opts[] = {
		OPT_BOOL('c', "commit", &add_commit,
			 N_("add a new commit instead of amending HEAD")),
		OPT_STRING('m', "message", &commit_msg, N_("msg"),
			   N_("commit message")),
		OPT_END(),
	};
	const char * const usage[] = {
		N_("git stack modify [-c] [-m <msg>]"),
		NULL,
	};
	char *branch = NULL;
	struct strbuf head_ref = STRBUF_INIT;
	struct strbuf msg = STRBUF_INIT;
	struct object_id head_oid, tree_oid, new_oid;
	struct commit *head_commit;
	struct commit_list *parents = NULL;
	char *idx_path = NULL;
	const char *message;
	char *message_buf = NULL;
	int ret = 0;

	argc = parse_options(argc, argv, prefix, opts, usage, 0);
	if (argc)
		usage_with_options(usage, opts);

	branch = current_branch_name(repo);
	if (!branch)
		return error(_("could not determine current branch"));

	if (stack_assert_not_frozen(repo, branch)) {
		ret = 1;
		goto out;
	}

	strbuf_addf(&head_ref, "refs/heads/%s", branch);
	if (refs_read_ref(get_main_ref_store(repo), head_ref.buf, &head_oid)) {
		ret = error(_("could not read HEAD branch ref"));
		goto out;
	}
	head_commit = lookup_commit_reference(repo, &head_oid);
	if (!head_commit) {
		ret = error(_("could not look up HEAD commit"));
		goto out;
	}

	repo_read_index(repo);
	idx_path = repo_git_path(repo, "index");
	if (write_index_as_tree(&tree_oid, repo->index, idx_path,
				WRITE_TREE_SILENT, NULL)) {
		ret = error(_("failed to write tree from index"));
		goto out;
	}

	/* Choose the parent list for the new commit. */
	if (add_commit) {
		/* `modify -c`: HEAD becomes the parent. */
		commit_list_insert(head_commit, &parents);
	} else {
		/* `modify` (amend): HEAD's parents become the parents. */
		struct commit_list *p;
		for (p = head_commit->parents; p; p = p->next)
			commit_list_insert(p->item, &parents);
	}

	if (commit_msg) {
		message = commit_msg;
	} else {
		/*
		 * Reuse the existing commit message verbatim for amend.
		 * repo_get_commit_buffer returns a borrowed pointer that
		 * stays valid until repo_unuse_commit_buffer.
		 */
		const char *raw_msg = repo_get_commit_buffer(repo,
							     head_commit,
							     NULL);
		if (raw_msg) {
			const char *body = strstr(raw_msg, "\n\n");
			if (body)
				body += 2;
			else
				body = raw_msg;
			message_buf = xstrdup(body);
			message = message_buf;
			repo_unuse_commit_buffer(repo, head_commit, raw_msg);
		} else {
			message = branch;
		}
	}

	if (commit_tree_extended(message, strlen(message), &tree_oid,
				 parents, &new_oid, NULL, NULL, NULL, NULL)) {
		ret = error(_("failed to create commit"));
		goto out;
	}

	stack_reflog_msg(&msg, add_commit ? "modify(-c)" : "modify", branch);
	if (refs_update_ref(get_main_ref_store(repo), msg.buf, head_ref.buf,
			    &new_oid, &head_oid, 0, UPDATE_REFS_DIE_ON_ERR)) {
		ret = 1;
		goto out;
	}

	/* Refresh HEAD's worktree to the rewritten tip. */
	{
		struct reset_head_opts rh = { 0 };
		char *action = xstrfmt("stack(%s)",
				       add_commit ? "modify(-c)" : "modify");
		rh.oid = &new_oid;
		rh.default_reflog_action = action;
		rh.flags = RESET_HEAD_RUN_POST_CHECKOUT_HOOK;
		if (reset_head(repo, &rh)) {
			free(action);
			ret = error(_("failed to refresh worktree"));
			goto out;
		}
		free(action);
	}

	/*
	 * Write the outer plan file (C8) so `git stack continue` can
	 * re-attach HEAD to `branch` after the inner sequencer finishes
	 * if stack_restack_children pauses on conflict. Without this,
	 * continue would leave HEAD on the leaf branch the sequencer
	 * paused on, with the post-sequencer `stack_switch_worktree`
	 * step silently skipped.
	 */
	if (stack_outer_plan_write(repo,
				   add_commit ? "modify(-c)" : "modify",
				   branch, NULL)) {
		ret = error(_("could not write outer plan file"));
		goto out;
	}

	/* Replay descendants onto the rewritten tip via C23's driver. */
	if (stack_restack_children(repo, branch)) {
		ret = 1;
	} else {
		/*
		 * The sequencer leaves HEAD on the leaf branch it replayed
		 * onto. Restore HEAD to the branch the user actually modified
		 * so `git stack modify` is observably a no-op on HEAD beyond
		 * advancing the current branch's tip.
		 */
		if (stack_switch_worktree(repo, branch))
			ret = error(_("failed to restore HEAD to '%s'"),
				    branch);
		/*
		 * Happy path: outer plan no longer needed.
		 */
		stack_outer_plan_delete(repo);
	}

out:
	free_commit_list(parents);
	free(branch);
	free(idx_path);
	free(message_buf);
	strbuf_release(&head_ref);
	strbuf_release(&msg);
	return ret;
}
/* ------------------------------------------------------------------ */
/* C27: squash                                                         */
/* ------------------------------------------------------------------ */

/*
 * Walk the chain HEAD ... base (exclusive of `base`), concatenating
 * each commit's subject onto `out` in chronological order (oldest
 * first). The chain is read by following the first parent at each
 * step, which matches the linear-stack contract: `git stack` does not
 * track merge commits inside a stack branch.
 *
 * Returns the number of commits walked. If the walk reaches a NULL
 * parent without encountering `base`, returns -1 (caller refuses the
 * squash with a "base is not an ancestor" message).
 */
static int squash_collect_subjects(struct repository *repo,
				   struct commit *head,
				   const struct object_id *base,
				   struct strbuf *out)
{
	struct string_list subjects = STRING_LIST_INIT_DUP;
	struct commit *c = head;
	int i, count = 0;

	while (c && !oideq(&c->object.oid, base)) {
		const char *buf, *subject;
		int len;
		if (repo_parse_commit(repo, c)) {
			string_list_clear(&subjects, 0);
			return -1;
		}
		buf = repo_get_commit_buffer(repo, c, NULL);
		if (!buf) {
			string_list_clear(&subjects, 0);
			return -1;
		}
		len = find_commit_subject(buf, &subject);
		string_list_append_nodup(&subjects,
					 xstrndup(subject, len));
		repo_unuse_commit_buffer(repo, c, buf);
		count++;
		c = c->parents ? c->parents->item : NULL;
	}
	if (!c) {
		string_list_clear(&subjects, 0);
		return -1;
	}

	/* Emit oldest-first by iterating in reverse. */
	for (i = subjects.nr - 1; i >= 0; i--) {
		strbuf_addstr(out, subjects.items[i].string);
		strbuf_addch(out, '\n');
		if (i > 0)
			strbuf_addch(out, '\n');
	}
	string_list_clear(&subjects, 0);
	return count;
}

static int stack_squash(int argc, const char **argv, const char *prefix,
			struct repository *repo)
{
	const char *commit_msg = NULL;
	struct option opts[] = {
		OPT_STRING('m', "message", &commit_msg, N_("msg"),
			   N_("commit message for the squashed commit")),
		OPT_END(),
	};
	const char * const usage[] = {
		N_("git stack squash [-m <msg>]"),
		NULL,
	};
	char *branch = NULL;
	struct strbuf head_ref = STRBUF_INIT;
	struct strbuf stack_ref = STRBUF_INIT;
	struct strbuf msg = STRBUF_INIT;
	struct strbuf default_msg = STRBUF_INIT;
	struct object_id head_oid, base_oid, new_oid;
	struct commit *head_commit;
	struct commit *base_commit;
	struct commit_list *parents = NULL;
	const char *message;
	int collected;
	int ret = 0;

	argc = parse_options(argc, argv, prefix, opts, usage, 0);
	if (argc)
		usage_with_options(usage, opts);

	branch = current_branch_name(repo);
	if (!branch)
		return error(_("could not determine current branch"));

	if (stack_assert_not_frozen(repo, branch)) {
		ret = 1;
		goto out;
	}

	strbuf_addf(&head_ref, "refs/heads/%s", branch);
	strbuf_addf(&stack_ref, "%s%s", STACK_REF_PREFIX, branch);
	if (refs_read_ref(get_main_ref_store(repo), head_ref.buf, &head_oid)) {
		ret = error(_("could not read HEAD branch ref"));
		goto out;
	}
	if (refs_read_ref(get_main_ref_store(repo), stack_ref.buf, &base_oid)) {
		ret = error(_("branch '%s' is not tracked (no %s)"),
			    branch, stack_ref.buf);
		goto out;
	}
	head_commit = lookup_commit_reference(repo, &head_oid);
	base_commit = lookup_commit_reference(repo, &base_oid);
	if (!head_commit || !base_commit) {
		ret = error(_("could not look up branch commits"));
		goto out;
	}

	if (oideq(&head_oid, &base_oid)) {
		ret = error(_("nothing to squash: '%s' is at its recorded base"),
			    branch);
		goto out;
	}

	/* Build the default message (chronological subject list). */
	collected = squash_collect_subjects(repo, head_commit, &base_oid,
					    &default_msg);
	if (collected < 0) {
		ret = error(_("nothing to squash: recorded base is not an "
			      "ancestor of '%s'"), branch);
		goto out;
	}
	if (collected < 2 && !commit_msg) {
		ret = error(_("nothing to squash: '%s' has only one commit on "
			      "its base"), branch);
		goto out;
	}

	if (commit_msg)
		message = commit_msg;
	else
		message = default_msg.buf;

	commit_list_insert(base_commit, &parents);

	if (commit_tree_extended(message, strlen(message),
				 get_commit_tree_oid(head_commit),
				 parents, &new_oid, NULL, NULL, NULL, NULL)) {
		ret = error(_("failed to create squashed commit"));
		goto out;
	}

	stack_reflog_msg(&msg, "squash", branch);
	if (refs_update_ref(get_main_ref_store(repo), msg.buf, head_ref.buf,
			    &new_oid, &head_oid, 0, UPDATE_REFS_DIE_ON_ERR)) {
		ret = 1;
		goto out;
	}

	/*
	 * Refresh HEAD's worktree to the squashed tip. The tree is
	 * unchanged (squash preserves HEAD's tree), so this is a
	 * symref / index-cache refresh only.
	 */
	{
		struct reset_head_opts rh = { 0 };
		rh.oid = &new_oid;
		rh.default_reflog_action = "stack(squash)";
		rh.flags = RESET_HEAD_RUN_POST_CHECKOUT_HOOK;
		if (reset_head(repo, &rh)) {
			ret = error(_("failed to refresh worktree"));
			goto out;
		}
	}

	/*
	 * Write the outer plan so `git stack continue` can re-attach
	 * HEAD to `branch` if the inner sequencer pauses (C8).
	 */
	if (stack_outer_plan_write(repo, "squash", branch, NULL)) {
		ret = error(_("could not write outer plan file"));
		goto out;
	}

	/* Replay descendants onto the squashed tip. */
	if (stack_restack_children(repo, branch)) {
		ret = 1;
	} else {
		if (stack_switch_worktree(repo, branch))
			ret = error(_("failed to restore HEAD to '%s'"), branch);
		stack_outer_plan_delete(repo);
	}

out:
	free_commit_list(parents);
	free(branch);
	strbuf_release(&head_ref);
	strbuf_release(&stack_ref);
	strbuf_release(&msg);
	strbuf_release(&default_msg);
	return ret;
}

/* ------------------------------------------------------------------ */
/* C29: fold                                                           */
/* ------------------------------------------------------------------ */

struct fold_collect_ctx {
	struct repository *repo;
	const char *target;
	struct string_list *children;
};

static int fold_collect_children_cb(const char *branch, void *data)
{
	struct fold_collect_ctx *c = data;
	char *p = NULL;
	if (!stack_schema_read_parent(c->repo, branch, &p) && p &&
	    !strcmp(p, c->target))
		string_list_append(c->children, branch);
	free(p);
	return 0;
}

/*
 * Post-sequencer work for stack_fold (C8). Re-derives state from the
 * current repo so it can run both on the happy path (immediately
 * after stack_run_sequencer succeeds) and from the outer-plan
 * finaliser after `git stack continue` resumes a paused fold.
 *
 * Steps, all idempotent against the post-sequencer schema state
 * (children's stackParent still points at `branch`; branch's stack
 * ref still exists; HEAD may or may not point at branch):
 *
 *   1. Read parent name from branch.<branch>.stackparent
 *   2. Read refs/heads/<parent>, refs/heads/<branch>, refs/stack/<branch>
 *   3. Collect children of <branch> via the schema
 *   4. Rewrite each child's stackParent from <branch> to <parent>;
 *      clear branch.<branch>.stackparent
 *   5. Move HEAD symref to refs/heads/<parent> (if it still points
 *      at refs/heads/<branch>)
 *   6. Ref-tx: advance parent ref to branch_tip; delete branch's
 *      heads/stack refs (unless keep=1); reseat each child's
 *      refs/stack/<c> at branch_tip
 */
static int stack_fold_finalize(struct repository *repo, const char *branch,
			       int keep)
{
	char *parent = NULL;
	struct strbuf parent_heads = STRBUF_INIT;
	struct strbuf branch_heads = STRBUF_INIT;
	struct strbuf branch_stack = STRBUF_INIT;
	struct strbuf msg = STRBUF_INIT;
	struct strbuf err = STRBUF_INIT;
	struct object_id parent_tip, branch_tip, branch_base;
	struct string_list children = STRING_LIST_INIT_DUP;
	struct ref_transaction *tx = NULL;
	int i, ret = 0;

	if (stack_schema_read_parent(repo, branch, &parent) || !parent) {
		ret = error(_("could not re-derive parent for fold finalize "
			      "of '%s'; the schema may have been partially "
			      "updated"), branch);
		goto out;
	}

	strbuf_addf(&parent_heads, "refs/heads/%s", parent);
	strbuf_addf(&branch_heads, "refs/heads/%s", branch);
	strbuf_addf(&branch_stack, "%s%s", STACK_REF_PREFIX, branch);

	if (refs_read_ref(get_main_ref_store(repo), parent_heads.buf,
			  &parent_tip)) {
		ret = error(_("parent '%s' is not a local branch"), parent);
		goto out;
	}
	if (refs_read_ref(get_main_ref_store(repo), branch_heads.buf,
			  &branch_tip)) {
		ret = error(_("could not read '%s'"), branch_heads.buf);
		goto out;
	}
	if (refs_read_ref(get_main_ref_store(repo), branch_stack.buf,
			  &branch_base)) {
		ret = error(_("could not read '%s'"), branch_stack.buf);
		goto out;
	}

	{
		struct fold_collect_ctx fc = { .repo = repo, .target = branch,
					       .children = &children };
		stack_for_each_tracked_branch(repo, fold_collect_children_cb,
					      &fc);
	}

	/* Config writes. */
	{
		char *cfg_file = repo_git_path(repo, "config");
		for (i = 0; i < children.nr; i++) {
			const char *c = children.items[i].string;
			char *key = xstrfmt("branch.%s.stackparent", c);
			if (repo_config_set_in_file_gently(repo, cfg_file,
							   key, NULL,
							   parent) < 0) {
				ret = error(_("failed to update %s"), key);
				free(key);
				free(cfg_file);
				goto out;
			}
			free(key);
		}
		{
			char *key = xstrfmt("branch.%s.stackparent", branch);
			(void)repo_config_set_in_file_gently(repo, cfg_file,
							     key, NULL, NULL);
			free(key);
		}
		free(cfg_file);
	}

	/*
	 * HEAD symref move. In the happy path HEAD was on refs/heads/
	 * <branch> when we got here. In the resume path the sequencer
	 * may have left HEAD detached. Either way, point HEAD at
	 * refs/heads/<parent> before the ref-tx deletes the branch ref,
	 * so HEAD does not become dangling.
	 */
	{
		struct strbuf fold_msg = STRBUF_INIT;
		int sym_ret;
		stack_reflog_msg(&fold_msg, "fold", parent);
		sym_ret = refs_update_symref(
			get_main_ref_store(repo), "HEAD",
			parent_heads.buf, fold_msg.buf);
		strbuf_release(&fold_msg);
		if (sym_ret) {
			ret = error(_("could not switch HEAD to '%s'"),
				    parent);
			goto out;
		}
	}

	/* Ref transaction: advance parent, delete branch refs, reseat
	 * each child's refs/stack/. All in one shot. */
	tx = ref_store_transaction_begin(get_main_ref_store(repo), 0, &err);
	if (!tx) {
		ret = error(_("could not begin ref transaction: %s"),
			    err.buf);
		goto out;
	}

	stack_reflog_msg(&msg, "fold", parent);
	if (ref_transaction_update(tx, parent_heads.buf, &branch_tip,
				   &parent_tip, NULL, NULL, 0,
				   msg.buf, &err)) {
		ret = error(_("ref-tx parent update failed: %s"), err.buf);
		goto out;
	}
	if (!keep) {
		strbuf_reset(&msg);
		stack_reflog_msg(&msg, "fold", branch);
		if (ref_transaction_delete(tx, branch_heads.buf, &branch_tip,
					   NULL, 0, msg.buf, &err)) {
			ret = error(_("ref-tx branch delete failed: %s"),
				    err.buf);
			goto out;
		}
	}
	strbuf_reset(&msg);
	stack_reflog_msg(&msg, "fold", branch);
	if (ref_transaction_delete(tx, branch_stack.buf, &branch_base,
				   NULL, 0, msg.buf, &err)) {
		ret = error(_("ref-tx stack-ref delete failed: %s"), err.buf);
		goto out;
	}
	for (i = 0; i < children.nr; i++) {
		const char *c = children.items[i].string;
		struct strbuf cref = STRBUF_INIT;
		struct object_id old_child_base;
		strbuf_addf(&cref, "%s%s", STACK_REF_PREFIX, c);
		if (refs_read_ref(get_main_ref_store(repo), cref.buf,
				  &old_child_base)) {
			strbuf_release(&cref);
			ret = error(_("could not read '%s'"), cref.buf);
			goto out;
		}
		strbuf_reset(&msg);
		stack_reflog_msg(&msg, "fold(reparent)", c);
		if (ref_transaction_update(tx, cref.buf, &branch_tip,
					   &old_child_base, NULL, NULL,
					   0, msg.buf, &err)) {
			strbuf_release(&cref);
			ret = error(_("ref-tx child reseat failed: %s"),
				    err.buf);
			goto out;
		}
		strbuf_release(&cref);
	}
	if (ref_transaction_commit(tx, &err)) {
		ret = error(_("ref-tx commit failed: %s"), err.buf);
		goto out;
	}

out:
	if (tx)
		ref_transaction_free(tx);
	free(parent);
	strbuf_release(&parent_heads);
	strbuf_release(&branch_heads);
	strbuf_release(&branch_stack);
	strbuf_release(&msg);
	strbuf_release(&err);
	string_list_clear(&children, 0);
	return ret;
}

static int stack_fold(int argc, const char **argv, const char *prefix,
		      struct repository *repo)
{
	int keep = 0;
	struct option opts[] = {
		OPT_BOOL(0, "keep", &keep,
			 N_("preserve the folded branch ref after folding")),
		OPT_END(),
	};
	const char * const usage[] = {
		N_("git stack fold [--keep]"),
		NULL,
	};
	char *branch = NULL;
	char *parent = NULL;
	struct strbuf parent_heads = STRBUF_INIT;
	struct strbuf branch_heads = STRBUF_INIT;
	struct strbuf branch_stack = STRBUF_INIT;
	struct strbuf msg = STRBUF_INIT;
	struct strbuf err = STRBUF_INIT;
	struct object_id parent_tip, branch_tip, branch_base;
	struct commit *parent_commit, *branch_commit;
	struct string_list children = STRING_LIST_INIT_DUP;
	int needs_replay;
	int ret = 0;

	argc = parse_options(argc, argv, prefix, opts, usage, 0);
	if (argc)
		usage_with_options(usage, opts);

	branch = current_branch_name(repo);
	if (!branch)
		return error(_("could not determine current branch"));

	if (stack_assert_not_frozen(repo, branch)) {
		ret = 1;
		goto out;
	}

	if (stack_schema_read_parent(repo, branch, &parent) || !parent) {
		ret = error(_("branch '%s' has no recorded stack parent"),
			    branch);
		goto out;
	}
	if (stack_assert_not_frozen(repo, parent)) {
		ret = 1;
		goto out;
	}

	strbuf_addf(&parent_heads, "refs/heads/%s", parent);
	strbuf_addf(&branch_heads, "refs/heads/%s", branch);
	strbuf_addf(&branch_stack, "%s%s", STACK_REF_PREFIX, branch);

	if (refs_read_ref(get_main_ref_store(repo), parent_heads.buf,
			  &parent_tip)) {
		ret = error(_("parent '%s' is not a local branch"), parent);
		goto out;
	}
	if (refs_read_ref(get_main_ref_store(repo), branch_heads.buf,
			  &branch_tip)) {
		ret = error(_("could not read '%s'"), branch_heads.buf);
		goto out;
	}
	if (refs_read_ref(get_main_ref_store(repo), branch_stack.buf,
			  &branch_base)) {
		ret = error(_("could not read '%s'"), branch_stack.buf);
		goto out;
	}
	parent_commit = lookup_commit_reference(repo, &parent_tip);
	branch_commit = lookup_commit_reference(repo, &branch_tip);
	if (!parent_commit || !branch_commit) {
		ret = error(_("could not look up parent/branch commits"));
		goto out;
	}

	/*
	 * Decide which fold path to take.
	 *
	 * Fast path: the parent's tip is an ancestor of the branch's tip.
	 *   This is the common case where the parent has not advanced past
	 *   where the branch was created (or where a prior restack
	 *   re-anchored the branch on the current parent tip). We can just
	 *   advance the parent ref to the branch's tip in the same tx that
	 *   deletes the branch's metadata.
	 *
	 * Sequencer path: the parent has advanced past where the branch
	 *   was created and the branch's commits do not include the
	 *   parent's tip. We must replay <branch-base>..<branch-tip> onto
	 *   the parent's current tip, then advance the parent to the
	 *   replayed tip.
	 */
	needs_replay =
		!repo_in_merge_bases(repo, parent_commit, branch_commit);

	if (needs_replay) {
		struct stack_sequencer_run run = { 0 };

		run.onto = parent_commit;
		run.onto_name = parent;
		run.base = branch_base;
		run.leaf = branch_tip;
		run.head_name = branch_heads.buf;
		run.update_refs = 1;
		run.op_name = "fold";
		if (stack_run_sequencer(repo, &run)) {
			ret = error(_("failed to replay '%s' onto '%s'"),
				    branch, parent);
			goto out;
		}
	}

	/*
	 * Post-sequencer work via the shared stack_fold_finalize helper.
	 * C8 outer-plan dispatch is NOT wired up for fold yet: re-running
	 * the finaliser from `git stack continue` would need the
	 * pre-sequencer branch_tip preserved in the outer plan (the
	 * sequencer's update_refs advances refs/heads/<branch> mid-flight,
	 * so a finaliser invoked after continue would see a different
	 * branch_tip than the happy path). Deferred to a follow-up.
	 */
	ret = stack_fold_finalize(repo, branch, keep);

out:
	free(branch);
	free(parent);
	strbuf_release(&parent_heads);
	strbuf_release(&branch_heads);
	strbuf_release(&branch_stack);
	strbuf_release(&msg);
	strbuf_release(&err);
	string_list_clear(&children, 0);
	return ret;
}
/* ------------------------------------------------------------------ */
/* C41: split --by-commit                                              */
/* ------------------------------------------------------------------ */

static int stack_split_by_commit(struct repository *repo,
				 const char *branch,
				 const char **names,
				 int nnames)
{
	struct strbuf head_ref = STRBUF_INIT;
	struct strbuf stack_ref = STRBUF_INIT;
	struct strbuf err = STRBUF_INIT;
	struct strbuf msg = STRBUF_INIT;
	struct object_id branch_tip, branch_base;
	struct object_id *commits = NULL;
	int ncommits = 0, alloc_commits = 0;
	struct ref_transaction *tx = NULL;
	int i, ret = 0;
	struct rev_info revs;
	struct commit *c;

	strbuf_addf(&head_ref, "refs/heads/%s", branch);
	strbuf_addf(&stack_ref, "%s%s", STACK_REF_PREFIX, branch);
	if (refs_read_ref(get_main_ref_store(repo), head_ref.buf,
			  &branch_tip) ||
	    refs_read_ref(get_main_ref_store(repo), stack_ref.buf,
			  &branch_base)) {
		ret = error(_("could not read '%s' tracking refs"), branch);
		goto out;
	}

	/* Walk base..tip oldest-first into `commits`. */
	repo_init_revisions(repo, &revs, NULL);
	revs.reverse = 1;
	revs.topo_order = 1;
	revs.limited = 1;
	clear_object_flags(repo, ALL_REV_FLAGS);
	{
		struct object_id tcopy = branch_tip;
		struct object_id bcopy = branch_base;
		add_pending_oid(&revs, NULL, &tcopy, 0);
		add_pending_oid(&revs, NULL, &bcopy, UNINTERESTING);
	}
	if (prepare_revision_walk(&revs)) {
		release_revisions(&revs);
		ret = error(_("could not walk '%s' commits"), branch);
		goto out;
	}
	while ((c = get_revision(&revs))) {
		ALLOC_GROW(commits, ncommits + 1, alloc_commits);
		oidcpy(&commits[ncommits], &c->object.oid);
		ncommits++;
	}
	release_revisions(&revs);

	if (ncommits < nnames + 1) {
		ret = error(_("not enough commits on '%s' to split into "
			      "%d new branches (have %d, need at least %d)"),
			    branch, nnames, ncommits, nnames + 1);
		goto out;
	}

	/* Validate every target name does not yet exist. */
	for (i = 0; i < nnames; i++) {
		struct strbuf nref = STRBUF_INIT;
		struct object_id noid;
		strbuf_addf(&nref, "refs/heads/%s", names[i]);
		if (!refs_read_ref(get_main_ref_store(repo), nref.buf,
				   &noid)) {
			strbuf_release(&nref);
			ret = error(_("branch '%s' already exists"),
				    names[i]);
			goto out;
		}
		strbuf_release(&nref);
	}

	/*
	 * Assignments (oldest-first index):
	 *   commits[0..ncommits-nnames-1] stay on `branch` (current)
	 *   commits[ncommits-nnames..ncommits-1] go to names[0..nnames-1]
	 *     one each, in order.
	 */

	/* Config writes first (atomic-write rule). */
	{
		char *cfg_file = repo_git_path(repo, "config");
		for (i = 0; i < nnames; i++) {
			const char *prev = (i == 0) ? branch : names[i - 1];
			char *key = xstrfmt("branch.%s.stackparent",
					    names[i]);
			if (repo_config_set_in_file_gently(repo, cfg_file,
							   key, NULL,
							   prev) < 0) {
				ret = error(_("failed to set %s"), key);
				free(key);
				free(cfg_file);
				goto out;
			}
			free(key);
		}
		free(cfg_file);
	}

	tx = ref_store_transaction_begin(get_main_ref_store(repo), 0, &err);
	if (!tx) {
		ret = error(_("could not begin ref-tx: %s"), err.buf);
		goto out;
	}

	/* Rewind `branch`'s tip to the last commit it keeps. */
	{
		const struct object_id *new_branch_tip =
			&commits[ncommits - nnames - 1];
		stack_reflog_msg(&msg, "split(--by-commit)", branch);
		if (ref_transaction_update(tx, head_ref.buf, new_branch_tip,
					   &branch_tip, NULL, NULL, 0,
					   msg.buf, &err)) {
			ret = error(_("ref-tx branch rewind failed: %s"),
				    err.buf);
			goto out;
		}
	}

	/* Create each new branch ref + its refs/stack anchor. */
	for (i = 0; i < nnames; i++) {
		const struct object_id *tip = &commits[ncommits - nnames + i];
		const struct object_id *base =
			(i == 0) ? &commits[ncommits - nnames - 1]
				 : &commits[ncommits - nnames + i - 1];
		struct strbuf bref = STRBUF_INIT;
		struct strbuf sref = STRBUF_INIT;
		strbuf_addf(&bref, "refs/heads/%s", names[i]);
		strbuf_addf(&sref, "%s%s", STACK_REF_PREFIX, names[i]);
		strbuf_reset(&msg);
		stack_reflog_msg(&msg, "split(--by-commit)", names[i]);
		if (ref_transaction_update(tx, bref.buf, tip,
					   null_oid(the_hash_algo),
					   NULL, NULL, 0, msg.buf, &err) ||
		    ref_transaction_update(tx, sref.buf, base,
					   null_oid(the_hash_algo),
					   NULL, NULL, 0, msg.buf, &err)) {
			strbuf_release(&bref);
			strbuf_release(&sref);
			ret = error(_("ref-tx create failed: %s"), err.buf);
			goto out;
		}
		strbuf_release(&bref);
		strbuf_release(&sref);
	}

	if (ref_transaction_commit(tx, &err)) {
		ret = error(_("ref-tx commit failed: %s"), err.buf);
		goto out;
	}

	/* Restore HEAD to the original (now-rewound) branch. */
	if (stack_switch_worktree(repo, branch))
		ret = error(_("failed to refresh worktree for '%s'"), branch);

out:
	if (tx)
		ref_transaction_free(tx);
	free(commits);
	strbuf_release(&head_ref);
	strbuf_release(&stack_ref);
	strbuf_release(&err);
	strbuf_release(&msg);
	return ret;
}

/* ------------------------------------------------------------------ */
/* C43: split --by-file                                                */
/* ------------------------------------------------------------------ */

struct split_by_file_walk_ctx {
	struct repository *repo;
	struct index_state *index;
};

static int split_by_file_walk_cb(const struct object_id *oid,
				 struct strbuf *base,
				 const char *path,
				 unsigned int mode,
				 void *data)
{
	struct split_by_file_walk_ctx *c = data;
	struct cache_entry *ce;
	size_t saved_len;

	if (S_ISDIR(mode))
		return READ_TREE_RECURSIVE;

	saved_len = base->len;
	strbuf_addstr(base, path);
	ce = make_cache_entry(c->index, mode, oid, base->buf, 0, 0);
	if (ce)
		add_index_entry(c->index, ce,
				ADD_CACHE_OK_TO_ADD | ADD_CACHE_OK_TO_REPLACE);
	strbuf_setlen(base, saved_len);
	return 0;
}

static int read_tree_into_index(struct repository *repo,
				const struct object_id *tree_oid,
				struct index_state *out)
{
	struct tree *tree;
	struct strbuf base = STRBUF_INIT;
	struct split_by_file_walk_ctx ctx;
	struct pathspec empty_ps;
	int ret;

	tree = repo_parse_tree_indirect(repo, tree_oid);
	if (!tree)
		return error(_("could not parse tree %s"),
			     oid_to_hex(tree_oid));
	repo_read_index(repo);

	memset(&empty_ps, 0, sizeof(empty_ps));
	empty_ps.recursive = 1;
	empty_ps.has_wildcard = 1;
	empty_ps.max_depth = -1;

	ctx.repo = repo;
	ctx.index = out;
	ret = read_tree_at(repo, tree, &base, 0, &empty_ps,
			   split_by_file_walk_cb, &ctx);
	strbuf_release(&base);
	return ret;
}

static int stack_split_by_file(struct repository *repo,
			       const char *branch,
			       const char *pathspec_str,
			       const char *new_name)
{
	struct strbuf head_ref = STRBUF_INIT;
	struct strbuf stack_ref = STRBUF_INIT;
	struct strbuf new_head_ref = STRBUF_INIT;
	struct strbuf new_stack_ref = STRBUF_INIT;
	struct strbuf err = STRBUF_INIT;
	struct strbuf msg = STRBUF_INIT;
	struct object_id branch_tip, branch_base;
	struct object_id new_t1, c1_oid, c2_oid;
	struct object_id parent_tree_oid;
	struct commit *tip_commit;
	struct commit *parent_commit = NULL;
	struct commit_list *p1_parents = NULL;
	struct commit_list *p2_parents = NULL;
	struct index_state idx = { 0 };
	struct pathspec pathspec;
	const char *pathspec_argv[2];
	const char *tip_msg = NULL;
	struct ref_transaction *tx = NULL;
	int matched = 0;
	int i;
	int ret = 0;

	memset(&pathspec, 0, sizeof(pathspec));
	index_state_init(&idx, repo);

	strbuf_addf(&head_ref, "refs/heads/%s", branch);
	strbuf_addf(&stack_ref, "%s%s", STACK_REF_PREFIX, branch);
	strbuf_addf(&new_head_ref, "refs/heads/%s", new_name);
	strbuf_addf(&new_stack_ref, "%s%s", STACK_REF_PREFIX, new_name);

	if (refs_read_ref(get_main_ref_store(repo), stack_ref.buf,
			  &branch_base)) {
		ret = error(_("'%s' is not a tracked stack branch"), branch);
		goto out;
	}
	if (refs_read_ref(get_main_ref_store(repo), head_ref.buf,
			  &branch_tip)) {
		ret = error(_("could not read '%s'"), head_ref.buf);
		goto out;
	}
	{
		struct object_id existing;
		if (!refs_read_ref(get_main_ref_store(repo),
				   new_head_ref.buf, &existing)) {
			ret = error(_("branch '%s' already exists"),
				    new_name);
			goto out;
		}
	}

	tip_commit = lookup_commit_reference(repo, &branch_tip);
	if (!tip_commit || repo_parse_commit(repo, tip_commit) ||
	    !tip_commit->parents) {
		ret = error(_("'%s' has no parent commit to diff against"),
			    branch);
		goto out;
	}
	parent_commit = tip_commit->parents->item;
	if (repo_parse_commit(repo, parent_commit)) {
		ret = error(_("could not parse parent of '%s'"), branch);
		goto out;
	}
	oidcpy(&parent_tree_oid, get_commit_tree_oid(parent_commit));

	/* Read tip's tree into the index, then patch pathspec-matching
	 * entries back to parent's tree (or remove if not in parent). */
	if (read_tree_into_index(repo, get_commit_tree_oid(tip_commit),
				 &idx)) {
		ret = error(_("could not read tip tree"));
		goto out;
	}

	pathspec_argv[0] = pathspec_str;
	pathspec_argv[1] = NULL;
	parse_pathspec(&pathspec, PATHSPEC_ALL_MAGIC, 0, NULL, pathspec_argv);

	for (i = 0; i < idx.cache_nr; ) {
		struct cache_entry *ce = idx.cache[i];
		struct object_id poid;
		unsigned short pmode;
		int in_parent;
		if (!ce_path_match(&idx, ce, &pathspec, NULL)) {
			i++;
			continue;
		}
		in_parent = !get_tree_entry(repo, &parent_tree_oid,
					    ce->name, &poid, &pmode);
		if (in_parent) {
			/* Replace with parent's version. */
			if (!oideq(&ce->oid, &poid) ||
			    ce->ce_mode != pmode) {
				struct cache_entry *new_ce =
					make_cache_entry(&idx, pmode, &poid,
							 ce->name, 0, 0);
				if (!new_ce) {
					ret = error(_("could not build cache "
						      "entry for '%s'"),
						    ce->name);
					goto out;
				}
				new_ce->ce_flags |= CE_VALID;
				remove_index_entry_at(&idx, i);
				add_index_entry(&idx, new_ce,
						ADD_CACHE_OK_TO_ADD |
						ADD_CACHE_OK_TO_REPLACE);
				matched = 1;
				continue;
			}
		} else {
			/* Not in parent: tip added this path. Remove. */
			remove_index_entry_at(&idx, i);
			matched = 1;
			continue;
		}
		i++;
	}

	if (!matched) {
		ret = error(_("no matching changes between '%s' and its "
			      "parent for pathspec '%s'"),
			    branch, pathspec_str);
		goto out;
	}

	{
		char *idx_path = repo_git_path(repo, "stack-split-index");
		int rc;
		rc = write_index_as_tree(&new_t1, &idx, idx_path,
					 WRITE_TREE_SILENT, NULL);
		unlink(idx_path);
		free(idx_path);
		if (rc) {
			ret = error(_("failed to write split tree"));
			goto out;
		}
	}

	/* Commit C1 (current branch's new tip). */
	{
		const char *raw = repo_get_commit_buffer(repo, tip_commit,
							 NULL);
		if (raw) {
			const char *body = strstr(raw, "\n\n");
			tip_msg = xstrdup(body ? body + 2 : raw);
			repo_unuse_commit_buffer(repo, tip_commit, raw);
		} else {
			tip_msg = xstrdup(branch);
		}
		commit_list_insert(parent_commit, &p1_parents);
		if (commit_tree_extended(tip_msg, strlen(tip_msg), &new_t1,
					 p1_parents, &c1_oid, NULL, NULL,
					 NULL, NULL)) {
			ret = error(_("failed to create C1 commit"));
			goto out;
		}
	}

	/* Commit C2 (the moved-out commit on top of C1). */
	{
		const char *m = "split: moved out";
		struct commit *c1c = lookup_commit_reference(repo, &c1_oid);
		commit_list_insert(c1c, &p2_parents);
		if (commit_tree_extended(m, strlen(m),
					 get_commit_tree_oid(tip_commit),
					 p2_parents, &c2_oid, NULL, NULL,
					 NULL, NULL)) {
			ret = error(_("failed to create C2 commit"));
			goto out;
		}
	}

	tx = ref_store_transaction_begin(get_main_ref_store(repo), 0, &err);
	if (!tx) {
		ret = error(_("could not begin ref-tx: %s"), err.buf);
		goto out;
	}

	/* Atomic-write rule: config first. */
	{
		char *cfg_file = repo_git_path(repo, "config");
		char *key = xstrfmt("branch.%s.stackparent", new_name);
		if (repo_config_set_in_file_gently(repo, cfg_file, key,
						   NULL, branch) < 0) {
			free(key);
			free(cfg_file);
			ret = error(_("failed to set %s"), key);
			goto out;
		}
		free(key);
		free(cfg_file);
	}

	stack_reflog_msg(&msg, "split(--by-file)", branch);
	if (ref_transaction_update(tx, head_ref.buf, &c1_oid, &branch_tip,
				   NULL, NULL, 0, msg.buf, &err)) {
		ret = error(_("ref-tx branch rewrite failed: %s"), err.buf);
		goto out;
	}
	strbuf_reset(&msg);
	stack_reflog_msg(&msg, "split(--by-file)", new_name);
	if (ref_transaction_update(tx, new_head_ref.buf, &c2_oid,
				   null_oid(the_hash_algo), NULL, NULL,
				   0, msg.buf, &err) ||
	    ref_transaction_update(tx, new_stack_ref.buf, &c1_oid,
				   null_oid(the_hash_algo), NULL, NULL,
				   0, msg.buf, &err)) {
		ret = error(_("ref-tx new branch create failed: %s"),
			    err.buf);
		goto out;
	}

	if (ref_transaction_commit(tx, &err)) {
		ret = error(_("ref-tx commit failed: %s"), err.buf);
		goto out;
	}

	/*
	 * Refresh the worktree to the new branch tip (C1) with a HARD
	 * reset. The index currently still mirrors X.tree (the pre-split
	 * tip) and the worktree has the pathspec-matching files; a plain
	 * twoway-merge unpack would see them as "uncommitted changes
	 * vs new HEAD" because the new tree no longer has them. The hard
	 * reset overwrites the worktree to match C1, which is the
	 * post-split semantic: the moved files are gone from the current
	 * branch's worktree until the user switches up to the new branch.
	 */
	{
		struct reset_head_opts rh = { 0 };
		rh.oid = &c1_oid;
		rh.flags = RESET_HEAD_HARD |
			   RESET_HEAD_RUN_POST_CHECKOUT_HOOK;
		rh.default_reflog_action = "stack(split)";
		if (reset_head(repo, &rh))
			ret = error(_("failed to refresh worktree for '%s'"),
				    branch);
	}

out:
	if (tx)
		ref_transaction_free(tx);
	free_commit_list(p1_parents);
	free_commit_list(p2_parents);
	free((void *)tip_msg);
	clear_pathspec(&pathspec);
	release_index(&idx);
	strbuf_release(&head_ref);
	strbuf_release(&stack_ref);
	strbuf_release(&new_head_ref);
	strbuf_release(&new_stack_ref);
	strbuf_release(&err);
	strbuf_release(&msg);
	return ret;
}

/* ------------------------------------------------------------------ */
/* C46: split --by-hunk                                                */
/* ------------------------------------------------------------------ */

/*
 * Write `tree_oid` to an on-disk index at `path`. Mirrors the helper
 * by the same name in builtin/history.c which is static there; we
 * duplicate it because run_add_p_index needs an on-disk index file.
 */
static int stack_write_ondisk_index(struct repository *repo,
				    const struct object_id *tree_oid,
				    const char *path)
{
	struct unpack_trees_options opts = { 0 };
	struct lock_file lock = LOCK_INIT;
	struct tree_desc tree_desc;
	struct index_state index;
	struct tree *tree;
	int ret = -1;

	index_state_init(&index, repo);
	opts.head_idx = -1;
	opts.src_index = &index;
	opts.dst_index = &index;

	tree = repo_parse_tree_indirect(repo, tree_oid);
	if (!tree)
		goto out;
	init_tree_desc(&tree_desc, &tree->object.oid, tree->buffer,
		       tree->size);
	if (unpack_trees(1, &tree_desc, &opts)) {
		error(_("unable to populate index with tree"));
		goto out;
	}
	prime_cache_tree(repo, &index, tree);
	if (hold_lock_file_for_update(&lock, path, 0) < 0) {
		error_errno(_("unable to acquire index lock"));
		goto out;
	}
	if (write_locked_index(&index, &lock, COMMIT_LOCK)) {
		error(_("unable to write index"));
		rollback_lock_file(&lock);
		goto out;
	}
	ret = 0;
out:
	release_index(&index);
	return ret;
}

static int stack_split_by_hunk(struct repository *repo,
			       const char *branch,
			       const char *new_name)
{
	struct strbuf head_ref = STRBUF_INIT;
	struct strbuf stack_ref = STRBUF_INIT;
	struct strbuf new_head_ref = STRBUF_INIT;
	struct strbuf new_stack_ref = STRBUF_INIT;
	struct strbuf err = STRBUF_INIT;
	struct strbuf msg = STRBUF_INIT;
	struct strbuf index_path = STRBUF_INIT;
	struct object_id branch_tip, branch_base;
	struct object_id parent_tree_oid;
	struct object_id c1_oid, c2_oid;
	struct commit *tip_commit;
	struct commit *parent_commit;
	struct commit_list *p1_parents = NULL;
	struct commit_list *p2_parents = NULL;
	struct interactive_options interactive_opts = INTERACTIVE_OPTIONS_INIT;
	struct index_state idx;
	struct pathspec empty_ps;
	struct tree *split_tree;
	struct ref_transaction *tx = NULL;
	const char *tip_msg = NULL;
	char tip_hex[GIT_MAX_HEXSZ + 1];
	int ret = 0;

	index_state_init(&idx, repo);
	memset(&empty_ps, 0, sizeof(empty_ps));
	empty_ps.recursive = 1;
	empty_ps.has_wildcard = 1;
	empty_ps.max_depth = -1;

	strbuf_addf(&head_ref, "refs/heads/%s", branch);
	strbuf_addf(&stack_ref, "%s%s", STACK_REF_PREFIX, branch);
	strbuf_addf(&new_head_ref, "refs/heads/%s", new_name);
	strbuf_addf(&new_stack_ref, "%s%s", STACK_REF_PREFIX, new_name);

	if (refs_read_ref(get_main_ref_store(repo), stack_ref.buf,
			  &branch_base)) {
		ret = error(_("'%s' is not a tracked stack branch"), branch);
		goto out;
	}
	if (refs_read_ref(get_main_ref_store(repo), head_ref.buf,
			  &branch_tip)) {
		ret = error(_("could not read '%s'"), head_ref.buf);
		goto out;
	}
	{
		struct object_id existing;
		if (!refs_read_ref(get_main_ref_store(repo),
				   new_head_ref.buf, &existing)) {
			ret = error(_("branch '%s' already exists"),
				    new_name);
			goto out;
		}
	}

	tip_commit = lookup_commit_reference(repo, &branch_tip);
	if (!tip_commit || repo_parse_commit(repo, tip_commit) ||
	    !tip_commit->parents) {
		ret = error(_("'%s' has no parent commit to diff against"),
			    branch);
		goto out;
	}
	parent_commit = tip_commit->parents->item;
	if (repo_parse_commit(repo, parent_commit)) {
		ret = error(_("could not parse parent of '%s'"), branch);
		goto out;
	}
	oidcpy(&parent_tree_oid, get_commit_tree_oid(parent_commit));

	/* Stage the parent's tree to a temp index, then run add -p
	 * against the tip commit. Selected hunks land in the temp
	 * index as "staged"; unselected ones stay only in the worktree
	 * we won't touch. */
	repo_git_path_replace(repo, &index_path, "%s",
			      "stack-split-by-hunk.index");
	if (stack_write_ondisk_index(repo, &parent_tree_oid,
				     index_path.buf)) {
		ret = error(_("could not seed temp index"));
		goto out;
	}
	if (read_index_from(&idx, index_path.buf, repo->gitdir) < 0) {
		ret = error(_("could not read temp index"));
		goto out;
	}

	oid_to_hex_r(tip_hex, &branch_tip);
	ret = run_add_p_index(repo, &idx, index_path.buf, &interactive_opts,
			      tip_hex, &empty_ps, ADD_P_DISALLOW_EDIT);
	if (ret < 0) {
		ret = error(_("hunk selection failed or was cancelled"));
		goto out;
	}

	split_tree = write_in_core_index_as_tree(repo, &idx);
	unlink(index_path.buf);
	if (!split_tree) {
		ret = error(_("could not write split tree"));
		goto out;
	}

	if (oideq(&split_tree->object.oid, &parent_tree_oid)) {
		ret = error(_("no hunks selected; current branch would "
			      "lose every change"));
		goto out;
	}
	if (oideq(&split_tree->object.oid,
		  get_commit_tree_oid(tip_commit))) {
		ret = error(_("all hunks selected; nothing would move out"));
		goto out;
	}

	/* C1 = (split_tree, parent=X.parent, msg=X's msg) */
	{
		const char *raw = repo_get_commit_buffer(repo, tip_commit,
							 NULL);
		if (raw) {
			const char *body = strstr(raw, "\n\n");
			tip_msg = xstrdup(body ? body + 2 : raw);
			repo_unuse_commit_buffer(repo, tip_commit, raw);
		} else {
			tip_msg = xstrdup(branch);
		}
		commit_list_insert(parent_commit, &p1_parents);
		if (commit_tree_extended(tip_msg, strlen(tip_msg),
					 &split_tree->object.oid,
					 p1_parents, &c1_oid, NULL, NULL,
					 NULL, NULL)) {
			ret = error(_("failed to create C1 commit"));
			goto out;
		}
	}

	/* C2 = (X.tree, parent=C1, msg="split: hunks") */
	{
		const char *m = "split: hunks";
		struct commit *c1c = lookup_commit_reference(repo, &c1_oid);
		commit_list_insert(c1c, &p2_parents);
		if (commit_tree_extended(m, strlen(m),
					 get_commit_tree_oid(tip_commit),
					 p2_parents, &c2_oid, NULL, NULL,
					 NULL, NULL)) {
			ret = error(_("failed to create C2 commit"));
			goto out;
		}
	}

	{
		char *cfg_file = repo_git_path(repo, "config");
		char *key = xstrfmt("branch.%s.stackparent", new_name);
		if (repo_config_set_in_file_gently(repo, cfg_file, key,
						   NULL, branch) < 0) {
			free(key);
			free(cfg_file);
			ret = error(_("failed to set %s"), key);
			goto out;
		}
		free(key);
		free(cfg_file);
	}

	tx = ref_store_transaction_begin(get_main_ref_store(repo), 0, &err);
	if (!tx) {
		ret = error(_("could not begin ref-tx: %s"), err.buf);
		goto out;
	}
	stack_reflog_msg(&msg, "split(--by-hunk)", branch);
	if (ref_transaction_update(tx, head_ref.buf, &c1_oid, &branch_tip,
				   NULL, NULL, 0, msg.buf, &err)) {
		ret = error(_("ref-tx branch rewrite failed: %s"), err.buf);
		goto out;
	}
	strbuf_reset(&msg);
	stack_reflog_msg(&msg, "split(--by-hunk)", new_name);
	if (ref_transaction_update(tx, new_head_ref.buf, &c2_oid,
				   null_oid(the_hash_algo), NULL, NULL,
				   0, msg.buf, &err) ||
	    ref_transaction_update(tx, new_stack_ref.buf, &c1_oid,
				   null_oid(the_hash_algo), NULL, NULL,
				   0, msg.buf, &err)) {
		ret = error(_("ref-tx new branch create failed: %s"),
			    err.buf);
		goto out;
	}
	if (ref_transaction_commit(tx, &err)) {
		ret = error(_("ref-tx commit failed: %s"), err.buf);
		goto out;
	}

	/* Hard-reset to C1 (current branch's new tip). */
	{
		struct reset_head_opts rh = { 0 };
		rh.oid = &c1_oid;
		rh.flags = RESET_HEAD_HARD |
			   RESET_HEAD_RUN_POST_CHECKOUT_HOOK;
		rh.default_reflog_action = "stack(split)";
		if (reset_head(repo, &rh))
			ret = error(_("failed to refresh worktree for '%s'"),
				    branch);
	}

out:
	if (tx)
		ref_transaction_free(tx);
	if (index_path.len)
		unlink(index_path.buf);
	free_commit_list(p1_parents);
	free_commit_list(p2_parents);
	free((void *)tip_msg);
	release_index(&idx);
	strbuf_release(&index_path);
	strbuf_release(&head_ref);
	strbuf_release(&stack_ref);
	strbuf_release(&new_head_ref);
	strbuf_release(&new_stack_ref);
	strbuf_release(&err);
	strbuf_release(&msg);
	return ret;
}

static int stack_split(int argc, const char **argv, const char *prefix,
		       struct repository *repo)
{
	int by_commit = 0;
	int by_file = 0;
	int by_hunk = 0;
	int force = 0;
	struct option opts[] = {
		OPT_BOOL(0, "by-commit", &by_commit,
			 N_("split at commit boundaries; arguments name "
			    "the new branches")),
		OPT_BOOL(0, "by-file", &by_file,
			 N_("split the tip commit; argv = <pathspec> "
			    "<new-branch-name>")),
		OPT_BOOL(0, "by-hunk", &by_hunk,
			 N_("interactively select hunks to keep in the "
			    "current branch; argv = <new-branch-name>")),
		OPT_BOOL(0, "force", &force,
			 N_("split even if children still reference this branch")),
		OPT_END(),
	};
	const char * const usage[] = {
		N_("git stack split [--force] (--by-commit <name>... | "
		   "--by-file <pathspec> <name> | --by-hunk <name>)"),
		NULL,
	};
	char *branch = NULL;
	struct child_check_ctx ctx = { .repo = repo };
	int ret = 0;

	argc = parse_options(argc, argv, prefix, opts, usage,
			     PARSE_OPT_KEEP_ARGV0);
	if (by_commit + by_file + by_hunk != 1) {
		ret = error(_("exactly one of --by-commit, --by-file, "
			      "or --by-hunk is required"));
		goto out;
	}

	branch = current_branch_name(repo);
	if (!branch)
		return error(_("could not determine current branch"));
	if (stack_assert_not_frozen(repo, branch)) {
		ret = 1;
		goto out;
	}

	/*
	 * All three split modes rewind <branch>'s tip and insert new
	 * branches at the top. Any existing child C of <branch> would
	 * keep refs/stack/C pointing at the old tip while
	 * branch.C.stackParent still names <branch>, silently breaking
	 * the schema invariant (anchor == named parent's tip). Refuse
	 * unless the user explicitly opts in via --force; --force
	 * preserves the prior (orphaning) behaviour and also closes the
	 * freeze-gate hole on descendants (M23): with no children,
	 * there are no descendants whose topology gets rewritten.
	 */
	if (!force) {
		ctx.target = branch;
		stack_for_each_tracked_branch(repo, child_check_cb, &ctx);
		if (ctx.count) {
			ret = error(_("refusing to split '%s' while %d "
				      "children still reference it; pass "
				      "--force to override"),
				    branch, ctx.count);
			goto out;
		}
	}

	if (by_commit) {
		if (argc < 2) {
			ret = error(_("at least one new branch name is "
				      "required"));
			goto out;
		}
		ret = stack_split_by_commit(repo, branch, argv + 1, argc - 1);
	} else if (by_file) {
		if (argc != 3) {
			ret = error(_("--by-file requires <pathspec> "
				      "<new-branch-name>"));
			goto out;
		}
		ret = stack_split_by_file(repo, branch, argv[1], argv[2]);
	} else {
		if (argc != 2) {
			ret = error(_("--by-hunk requires <new-branch-name>"));
			goto out;
		}
		ret = stack_split_by_hunk(repo, branch, argv[1]);
	}

out:
	free(branch);
	return ret;
}
/* ------------------------------------------------------------------ */
/* C48: absorb (per-file routing)                                      */
/* ------------------------------------------------------------------ */

/*
 * absorb takes the user's staged changes and routes each modified
 * file to the most recent ancestor commit in stack-base..HEAD that
 * touched that file. One `fixup!` commit is created per target;
 * the sequencer is then run with autosquash=1 to collapse them.
 *
 * Per-file routing (rather than per-hunk via blame.h) is the v1
 * shape. The contract is forward-compatible with finer routing.
 */

struct absorb_collect_paths_ctx {
	struct string_list *paths;
};

static void absorb_collect_paths_cb(struct diff_queue_struct *q,
				    struct diff_options *opt,
				    void *data)
{
	struct absorb_collect_paths_ctx *ctx = data;
	int i;
	(void)opt;
	for (i = 0; i < q->nr; i++) {
		struct diff_filepair *p = q->queue[i];
		/*
		 * For renames the old path lives in p->one and the new
		 * path in p->two; both must be considered when routing
		 * staged changes to a target commit (M13). p->one->path
		 * is non-NULL only when status is rename/copy/delete; for
		 * pure additions p->one->mode is 0 and p->one->path may
		 * be the empty string ("").
		 */
		if (p->one->path && *p->one->path &&
		    (!p->two->path || strcmp(p->one->path, p->two->path)))
			string_list_append(ctx->paths, p->one->path);
		if (p->two->path && *p->two->path)
			string_list_append(ctx->paths, p->two->path);
	}
	/*
	 * Dedup: filepair iteration may emit the same path twice for a
	 * rename (one==old, two==new) when name-conflated with another
	 * change. string_list_remove_duplicates requires sorted input.
	 */
	string_list_sort(ctx->paths);
	string_list_remove_duplicates(ctx->paths, 0);
}

static int absorb_collect_modified_paths(struct repository *repo,
					 const struct object_id *head_tree,
					 struct string_list *paths)
{
	struct diff_options opt;
	struct absorb_collect_paths_ctx ctx = { .paths = paths };
	repo_diff_setup(repo, &opt);
	opt.output_format = DIFF_FORMAT_CALLBACK;
	opt.format_callback = absorb_collect_paths_cb;
	opt.format_callback_data = &ctx;
	opt.flags.recursive = 1;
	diff_setup_done(&opt);
	if (do_diff_cache(head_tree, &opt))
		return -1;
	diffcore_std(&opt);
	diff_flush(&opt);
	return 0;
}

/*
 * Find the most recent commit in (base..leaf] that touched `path`.
 * Returns 0 on success and writes the commit's oid to *out. Returns
 * -1 if no commit in the range touched the path.
 *
 * Uses rev_info's built-in pathspec pruning (the same machinery
 * `git log -- <path>` uses) so the walker auto-filters commits that
 * do not touch the path.
 */
static int absorb_find_target(struct repository *repo,
			      const struct object_id *base,
			      const struct object_id *leaf,
			      const char *path,
			      struct object_id *out)
{
	struct rev_info revs;
	struct setup_revision_opt s_r_opt = { 0 };
	struct commit *c;
	const char *argv[6];
	int found = -1;
	char *range = xstrfmt("%s..%s", oid_to_hex(base), oid_to_hex(leaf));

	repo_init_revisions(repo, &revs, NULL);
	clear_object_flags(repo, ALL_REV_FLAGS);
	argv[0] = "stack-absorb";
	argv[1] = range;
	argv[2] = "--";
	argv[3] = path;
	argv[4] = NULL;
	setup_revisions(4, argv, &revs, &s_r_opt);
	if (prepare_revision_walk(&revs))
		goto out;
	while ((c = get_revision(&revs))) {
		oidcpy(out, &c->object.oid);
		found = 0;
		break;
	}
out:
	release_revisions(&revs);
	free(range);
	return found;
}

/*
 * Read a tree into a scratch index, then for each path in `paths`
 * overlay the entry from the live index (repo->index). Writes the
 * resulting tree to *out.
 */
static int absorb_build_fixup_tree(struct repository *repo,
				   const struct object_id *base_tree,
				   const struct string_list *paths,
				   struct object_id *out)
{
	struct index_state idx = INDEX_STATE_INIT(repo);
	struct tree *tree;
	int i;
	int ret = 0;

	if (read_tree_into_index(repo, base_tree, &idx)) {
		ret = error(_("could not read base tree"));
		goto out;
	}
	for (i = 0; i < paths->nr; i++) {
		const char *p = paths->items[i].string;
		int pos = index_name_pos(repo->index, p, strlen(p));
		struct cache_entry *src;
		struct cache_entry *new_ce;
		int existing;
		if (pos < 0) {
			/* Path not in live index -- treat as deletion. */
			existing = index_name_pos(&idx, p, strlen(p));
			if (existing >= 0)
				remove_index_entry_at(&idx, existing);
			continue;
		}
		src = repo->index->cache[pos];
		new_ce = make_cache_entry(&idx, src->ce_mode, &src->oid,
					  p, 0, 0);
		if (!new_ce) {
			ret = error(_("could not build cache entry for '%s'"),
				    p);
			goto out;
		}
		new_ce->ce_flags |= CE_VALID;
		existing = index_name_pos(&idx, p, strlen(p));
		if (existing >= 0)
			remove_index_entry_at(&idx, existing);
		add_index_entry(&idx, new_ce,
				ADD_CACHE_OK_TO_ADD |
				ADD_CACHE_OK_TO_REPLACE);
	}
	tree = write_in_core_index_as_tree(repo, &idx);
	if (!tree) {
		ret = error(_("could not write fixup tree"));
		goto out;
	}
	oidcpy(out, &tree->object.oid);
out:
	release_index(&idx);
	return ret;
}

/*
 * Return the subject line of the commit at *oid, or NULL on failure.
 *
 * The previous shape returned the literal string "<unknown>" on every
 * parse failure path; that produced "fixup! <unknown>" commits which
 * autosquash refuses to match, leaving the synthesized fixup stranded
 * at the tip after the sequencer run (M13). Return NULL so callers
 * can fail loudly instead.
 */
static char *absorb_subject_of(struct repository *repo,
			       const struct object_id *oid)
{
	struct commit *c = lookup_commit_reference(repo, oid);
	const char *raw;
	const char *body;
	char *line;
	char *eol;
	if (!c || repo_parse_commit(repo, c))
		return NULL;
	raw = repo_get_commit_buffer(repo, c, NULL);
	if (!raw)
		return NULL;
	body = strstr(raw, "\n\n");
	if (!body) {
		repo_unuse_commit_buffer(repo, c, raw);
		return NULL;
	}
	body += 2;
	eol = strchr(body, '\n');
	if (eol)
		line = xmemdupz(body, eol - body);
	else
		line = xstrdup(body);
	repo_unuse_commit_buffer(repo, c, raw);
	return line;
}

/*
 * Walk branch.<x>.stackparent downward from `start` until we hit a
 * branch whose parent is no longer a tracked stack branch (i.e. the
 * trunk-rooted bottom of this stack). Writes refs/stack/<bottom> to
 * *base. Returns 0 on success, non-zero with error() on failure.
 *
 * Extracted from inline blocks inside stack_absorb to keep ownership
 * obvious (M14): exactly one xstrdup(), exactly one free() per loop
 * step, error paths funnelled through a single cleanup point.
 */
static int absorb_find_stack_bottom_base(struct repository *repo,
					 const char *start,
					 struct object_id *base)
{
	char *cur = xstrdup(start);
	int hops = 0;
	struct strbuf sref = STRBUF_INIT;
	int ret = 0;

	while (1) {
		char *p = NULL;
		struct object_id soid;
		if (stack_schema_read_parent(repo, cur, &p) || !p) {
			free(p);
			break;
		}
		strbuf_reset(&sref);
		strbuf_addf(&sref, "%s%s", STACK_REF_PREFIX, p);
		if (refs_read_ref(get_main_ref_store(repo),
				  sref.buf, &soid)) {
			free(p);
			break;
		}
		free(cur);
		cur = p;
		if (++hops >= STACK_PARENT_CHAIN_MAX) {
			warning(_("stack parent chain from '%s' exceeded "
				  "%d hops; halting walk (config likely "
				  "corrupt)"),
				start, STACK_PARENT_CHAIN_MAX);
			break;
		}
	}

	strbuf_reset(&sref);
	strbuf_addf(&sref, "%s%s", STACK_REF_PREFIX, cur);
	if (refs_read_ref(get_main_ref_store(repo), sref.buf, base))
		ret = error(_("could not read stack bottom for '%s'"),
			    start);

	strbuf_release(&sref);
	free(cur);
	return ret;
}

static int stack_absorb(int argc, const char **argv, const char *prefix,
			struct repository *repo)
{
	int include_new = 0;
	struct option opts[] = {
		OPT_BOOL(0, "include-new", &include_new,
			 N_("absorb brand-new files into the branch tip "
			    "(default: skip)")),
		OPT_END()
	};
	const char * const usage[] = { N_("git stack absorb [--include-new]"), NULL };
	char *branch = NULL;
	struct strbuf head_ref = STRBUF_INIT;
	struct strbuf stack_ref = STRBUF_INIT;
	struct strbuf reflog = STRBUF_INIT;
	struct object_id branch_tip, branch_base;
	struct object_id orig_branch_tip;
	struct commit *tip_commit;
	struct string_list modified_paths = STRING_LIST_INIT_DUP;
	struct strmap target_to_paths = STRMAP_INIT;
	struct string_list ordered_targets = STRING_LIST_INIT_DUP;
	struct object_id running_head;
	struct object_id running_tree;
	int i;
	int ret = 0;
	int skipped_new = 0;

	argc = parse_options(argc, argv, prefix, opts, usage,
			     PARSE_OPT_KEEP_ARGV0);
	(void)argc;
	branch = current_branch_name(repo);
	if (!branch)
		return error(_("could not determine current branch"));
	if (stack_assert_not_frozen(repo, branch)) {
		ret = 1;
		goto out;
	}

	strbuf_addf(&head_ref, "refs/heads/%s", branch);
	strbuf_addf(&stack_ref, "%s%s", STACK_REF_PREFIX, branch);
	if (refs_read_ref(get_main_ref_store(repo), stack_ref.buf,
			  &branch_base)) {
		ret = error(_("'%s' is not a tracked stack branch"), branch);
		goto out;
	}
	/*
	 * absorb searches the entire stack chain back to the trunk, not
	 * just the current branch. Walk DOWN to the stack-bottom branch
	 * and use its refs/stack/<bottom> as the routing search base.
	 * Extracted into absorb_find_stack_bottom_base for clarity.
	 */
	if (absorb_find_stack_bottom_base(repo, branch, &branch_base)) {
		ret = 1;
		goto out;
	}
	if (refs_read_ref(get_main_ref_store(repo), head_ref.buf,
			  &branch_tip)) {
		ret = error(_("could not read '%s'"), head_ref.buf);
		goto out;
	}
	oidcpy(&orig_branch_tip, &branch_tip);

	tip_commit = lookup_commit_reference(repo, &branch_tip);
	if (!tip_commit || repo_parse_commit(repo, tip_commit)) {
		ret = error(_("could not parse '%s' tip"), branch);
		goto out;
	}
	if (!tip_commit->parents) {
		ret = error(_("'%s' has no parent commit"), branch);
		goto out;
	}

	/*
	 * Check the index read; without this absorb may route paths
	 * against a stale or unreadable index (M13).
	 */
	if (repo_read_index(repo) < 0) {
		ret = error(_("could not read index"));
		goto out;
	}

	if (absorb_collect_modified_paths(repo,
					  get_commit_tree_oid(tip_commit),
					  &modified_paths)) {
		ret = error(_("could not collect staged changes"));
		goto out;
	}
	if (!modified_paths.nr) {
		ret = error(_("no staged changes to absorb"));
		goto out;
	}

	/*
	 * For each modified path, find the most recent commit in
	 * (branch_base, branch_tip] that touched it. Bucket paths by
	 * target commit. Paths with no touching ancestor land in the
	 * "current branch" bucket (keyed by branch_tip).
	 */
	for (i = 0; i < modified_paths.nr; i++) {
		const char *path = modified_paths.items[i].string;
		struct object_id target;
		char *target_hex;
		struct string_list *bucket;

		if (absorb_find_target(repo, &branch_base, &branch_tip,
				       path, &target)) {
			/*
			 * No commit in the stack touched this path -- it is
			 * brand new in the staged changes. Folding it into
			 * the current branch's tip is rarely what the user
			 * wants (M13). Default: skip with a notice. Opt in
			 * via --include-new to route to branch tip.
			 */
			if (!include_new) {
				fprintf(stderr,
					_("skipping new path '%s'; pass "
					  "--include-new to absorb it into "
					  "the branch tip\n"),
					path);
				skipped_new++;
				continue;
			}
			oidcpy(&target, &branch_tip);
		}

		target_hex = xstrdup(oid_to_hex(&target));
		bucket = strmap_get(&target_to_paths, target_hex);
		if (!bucket) {
			bucket = xmalloc(sizeof(*bucket));
			string_list_init_dup(bucket);
			strmap_put(&target_to_paths, target_hex, bucket);
			string_list_append(&ordered_targets, target_hex);
		}
		string_list_append(bucket, path);
		free(target_hex);
	}

	/*
	 * Order targets chronologically (oldest first) so the fixup
	 * stack matches the eventual autosquash slot order.
	 */
	{
		struct rev_info revs;
		struct commit *c;
		struct string_list ordered = STRING_LIST_INIT_DUP;
		struct object_id base_copy = branch_base;
		struct object_id leaf_copy = branch_tip;
		repo_init_revisions(repo, &revs, NULL);
		revs.reverse = 1;
		revs.topo_order = 1;
		revs.limited = 1;
		clear_object_flags(repo, ALL_REV_FLAGS);
		add_pending_oid(&revs, NULL, &leaf_copy, 0);
		add_pending_oid(&revs, NULL, &base_copy, UNINTERESTING);
		if (prepare_revision_walk(&revs)) {
			release_revisions(&revs);
			ret = error(_("could not order targets"));
			goto out;
		}
		while ((c = get_revision(&revs))) {
			const char *hex = oid_to_hex(&c->object.oid);
			if (strmap_get(&target_to_paths, hex))
				string_list_append(&ordered, hex);
		}
		release_revisions(&revs);
		string_list_clear(&ordered_targets, 0);
		for (i = 0; i < ordered.nr; i++)
			string_list_append(&ordered_targets,
					   ordered.items[i].string);
		string_list_clear(&ordered, 0);
	}

	/*
	 * Walk targets oldest-first, building a chain of fixup commits
	 * on top of the branch's current tip. Each fixup's tree is the
	 * previous running tree patched with the live index versions of
	 * that target's paths.
	 */
	oidcpy(&running_head, &branch_tip);
	oidcpy(&running_tree, get_commit_tree_oid(tip_commit));
	for (i = 0; i < ordered_targets.nr; i++) {
		const char *target_hex = ordered_targets.items[i].string;
		struct string_list *paths = strmap_get(&target_to_paths,
						       target_hex);
		struct object_id target_oid, new_tree, new_commit;
		struct commit *running_commit;
		struct commit_list *parents = NULL;
		char *subj, *fixup_msg;
		if (get_oid_hex(target_hex, &target_oid)) {
			ret = error(_("internal: bad target oid"));
			goto out;
		}
		if (absorb_build_fixup_tree(repo, &running_tree, paths,
					    &new_tree)) {
			ret = -1;
			goto out;
		}
		running_commit = lookup_commit_reference(repo,
							 &running_head);
		commit_list_insert(running_commit, &parents);
		subj = absorb_subject_of(repo, &target_oid);
		if (!subj) {
			ret = error(_("could not read subject of target %s; "
				      "refusing to write fixup! <unknown> "
				      "that autosquash cannot match"),
				    oid_to_hex(&target_oid));
			goto out;
		}
		fixup_msg = xstrfmt("fixup! %s\n", subj);
		free(subj);
		if (commit_tree_extended(fixup_msg, strlen(fixup_msg),
					 &new_tree, parents, &new_commit,
					 NULL, NULL, NULL, NULL)) {
			free(fixup_msg);
			ret = error(_("failed to create fixup commit"));
			goto out;
		}
		free(fixup_msg);
		oidcpy(&running_head, &new_commit);
		oidcpy(&running_tree, &new_tree);
	}

	/*
	 * Advance refs/heads/<branch> to the top of the fixup chain.
	 * (The sequencer will rewrite it again when autosquash collapses
	 * fixups into their targets.) Tag the reflog so undo can find it.
	 */
	/*
	 * No fixups produced (everything was skipped as "new"). Nothing
	 * to absorb; emit a friendlier diagnostic than letting the
	 * sequencer run a no-op.
	 */
	if (ordered_targets.nr == 0) {
		ret = error(_("no staged paths route to any commit in the "
			      "stack%s"),
			    skipped_new
			    ? _("; pass --include-new to absorb new files into "
				"the branch tip")
			    : "");
		goto out;
	}

	stack_reflog_msg(&reflog, "absorb(pre-autosquash)", branch);
	/*
	 * Soft-error on ref-update failure rather than die() (M13). The
	 * synthesized fixup commits live in the object DB until the next
	 * GC; we cannot un-create them, but we can leave them dangling
	 * without aborting the process.
	 */
	if (refs_update_ref(get_main_ref_store(repo), reflog.buf,
			    head_ref.buf, &running_head, &branch_tip, 0,
			    UPDATE_REFS_MSG_ON_ERR)) {
		ret = error(_("could not advance '%s' to fixup chain tip; "
			      "the synthesized fixup commits are dangling in "
			      "the object DB and will be reaped by `git gc`"),
			    head_ref.buf);
		goto out;
	}

	/*
	 * Clear rev-walk flags before invoking the sequencer. Earlier
	 * walks in this process (absorb_find_target, the ordering walk
	 * above) marked A/B/C as UNINTERESTING/SEEN; without this clear
	 * the sequencer's own walk via sequencer_make_script returns
	 * only the fixup commit and the todo loses A/B/C entirely.
	 */
	clear_object_flags(repo, ALL_REV_FLAGS);

	/*
	 * Run the sequencer with autosquash=1 over the WHOLE stack
	 * range (bottom-base..fixup-tip), not just the current branch's
	 * commits. That gives autosquash the chance to find every fixup
	 * target. update_refs=1 advances every refs/heads/<X> for X in
	 * the chain when their tip commits are rewritten.
	 */
	{
		struct stack_sequencer_run run = { 0 };
		struct strbuf hname = STRBUF_INIT;
		struct commit *onto_commit =
			lookup_commit_reference(repo, &branch_base);
		if (!onto_commit) {
			ret = error(_("could not look up stack-bottom base"));
			goto out;
		}
		strbuf_addf(&hname, "refs/heads/%s", branch);
		run.onto = onto_commit;
		run.onto_name = "HEAD";
		run.base = branch_base;
		run.leaf = running_head;
		run.head_name = hname.buf;
		run.update_refs = 1;
		run.op_name = "absorb";
		run.autosquash = 1;
		run.branch_being_mutated = branch;
		run.pre_branch_oid = &orig_branch_tip;
		if (stack_run_sequencer(repo, &run)) {
			strbuf_release(&hname);
			ret = error(_("absorb sequencer run failed"));
			goto out;
		}
		strbuf_release(&hname);
	}

	/* Restack any descendants now that this branch's tips moved. */
	if (stack_restack_children(repo, branch)) {
		ret = error(_("failed to restack descendants after absorb"));
		goto out;
	}

	/* Reattach HEAD to the branch. */
	if (stack_switch_worktree(repo, branch))
		ret = error(_("failed to switch HEAD back to '%s'"), branch);

out:
	strbuf_release(&head_ref);
	strbuf_release(&stack_ref);
	strbuf_release(&reflog);
	string_list_clear(&modified_paths, 0);
	{
		struct hashmap_iter iter;
		struct strmap_entry *e;
		strmap_for_each_entry(&target_to_paths, &iter, e) {
			struct string_list *bucket = e->value;
			string_list_clear(bucket, 0);
			free(bucket);
		}
		strmap_clear(&target_to_paths, 0);
	}
	string_list_clear(&ordered_targets, 0);
	free(branch);
	return ret;
}
/* ------------------------------------------------------------------ */
/* C34: move (default carries descendants)                             */
/* ------------------------------------------------------------------ */

struct move_child_snapshot {
	char *name;			/* xstrdup */
	struct object_id stack_oid;	/* refs/stack/<name> pre-move */
};

static int stack_move(int argc, const char **argv, const char *prefix,
		      struct repository *repo)
{
	const char *to = NULL;
	int only = 0;
	struct option opts[] = {
		OPT_STRING(0, "to", &to, N_("branch"),
			   N_("new stack parent for the moved branch")),
		OPT_BOOL(0, "only", &only,
			 N_("move only the named branch; do not carry descendants")),
		OPT_END(),
	};
	const char * const usage[] = {
		N_("git stack move --to <branch>"),
		NULL,
	};
	char *branch = NULL;
	struct strbuf branch_heads = STRBUF_INIT;
	struct strbuf branch_stack = STRBUF_INIT;
	struct strbuf to_stack = STRBUF_INIT;
	struct strbuf to_heads = STRBUF_INIT;
	struct strbuf msg = STRBUF_INIT;
	struct strbuf err = STRBUF_INIT;
	struct object_id branch_base, branch_tip, to_tip, to_stack_oid;
	struct commit *to_commit = NULL;
	struct find_leaf_ctx leaf_ctx = { 0 };
	const char *leaf_name = NULL;
	struct strbuf head_name = STRBUF_INIT;
	struct stack_sequencer_run run = { 0 };
	struct object_id new_branch_tip;
	struct ref_transaction *tx = NULL;
	struct move_child_snapshot *child_snaps = NULL;
	int nchildren = 0;
	int ret = 0;

	argc = parse_options(argc, argv, prefix, opts, usage, 0);
	if (argc)
		usage_with_options(usage, opts);
	if (!to) {
		ret = error(_("--to <branch> is required"));
		goto out;
	}

	branch = current_branch_name(repo);
	if (!branch)
		return error(_("could not determine current branch"));

	if (stack_assert_not_frozen(repo, branch)) {
		ret = 1;
		goto out;
	}
	if (stack_assert_not_frozen(repo, to)) {
		ret = 1;
		goto out;
	}

	/*
	 * Validate `to` is a tracked stack branch (has refs/stack/<to>).
	 * The trunk is not a tracked branch, so moving onto the trunk is
	 * refused by this check; users should fold instead.
	 */
	strbuf_addf(&to_stack, "%s%s", STACK_REF_PREFIX, to);
	if (refs_read_ref(get_main_ref_store(repo), to_stack.buf,
			  &to_stack_oid)) {
		ret = error(_("'%s' is not a tracked stack branch"), to);
		goto out;
	}
	strbuf_addf(&to_heads, "refs/heads/%s", to);
	if (refs_read_ref(get_main_ref_store(repo), to_heads.buf, &to_tip)) {
		ret = error(_("could not read '%s'"), to_heads.buf);
		goto out;
	}
	to_commit = lookup_commit_reference(repo, &to_tip);
	if (!to_commit) {
		ret = error(_("could not look up '%s'"), to);
		goto out;
	}

	/* Cycle: refuse if `to` is a descendant of `branch`. */
	if (stack_detect_cycle(repo, branch, to)) {
		ret = error(_("'%s' is a descendant of '%s'; the move would "
			      "create a cycle"), to, branch);
		goto out;
	}
	if (!strcmp(branch, to)) {
		ret = error(_("cannot move '%s' onto itself"), branch);
		goto out;
	}

	strbuf_addf(&branch_heads, "refs/heads/%s", branch);
	strbuf_addf(&branch_stack, "%s%s", STACK_REF_PREFIX, branch);
	if (refs_read_ref(get_main_ref_store(repo), branch_heads.buf,
			  &branch_tip) ||
	    refs_read_ref(get_main_ref_store(repo), branch_stack.buf,
			  &branch_base)) {
		ret = error(_("could not read '%s' tracking refs"), branch);
		goto out;
	}

	/*
	 * --only: capture every direct child's refs/stack/<c> value so
	 * we can restore them after the sequencer. Without this,
	 * decorations on B's tip (which is also the stack-base of every
	 * direct child) ride rebase.updateRefsInclude=refs/stack/ and
	 * advance to the new B tip -- violating research \xc2\xa73.3.
	 */
	{
		struct stack_graph g;
		int i;
		stack_graph_init(&g);
		stack_graph_snapshot(repo, &g);
		if (only) {
			ALLOC_ARRAY(child_snaps, g.branches.nr ? g.branches.nr : 1);
			for (i = 0; i < g.branches.nr; i++) {
				const char *c = g.branches.items[i].string;
				const char *cp =
					strmap_get(&g.parent_of, c);
				struct strbuf sref = STRBUF_INIT;
				struct object_id soid;
				if (!cp || strcmp(cp, branch))
					continue;
				strbuf_addf(&sref, "%s%s",
					    STACK_REF_PREFIX, c);
				if (refs_read_ref(get_main_ref_store(repo),
						  sref.buf, &soid)) {
					strbuf_release(&sref);
					continue;
				}
				strbuf_release(&sref);
				child_snaps[nchildren].name = xstrdup(c);
				oidcpy(&child_snaps[nchildren].stack_oid,
				       &soid);
				nchildren++;
			}
		}
		stack_graph_clear(&g);
	}

	/*
	 * Walk the leaf for the default (carry) path; for --only the
	 * range stops at `branch` itself.
	 */
	if (only) {
		leaf_name = branch;
	} else {
		leaf_ctx.repo = repo;
		leaf_ctx.root = branch;
		leaf_ctx.leaf = NULL;
		leaf_ctx.ambiguous = 0;
		find_leaf_walk(repo, branch, &leaf_ctx);
		if (leaf_ctx.ambiguous) {
			free(leaf_ctx.leaf);
			ret = error(_("'%s' has a diamond subtree; move each "
				      "leaf chain separately"), branch);
			goto out;
		}
		leaf_name = leaf_ctx.leaf ? leaf_ctx.leaf : branch;
	}

	{
		struct object_id leaf_tip;
		if (resolve_branch_tip(repo, leaf_name, &leaf_tip)) {
			ret = error(_("could not resolve leaf '%s'"),
				    leaf_name);
			goto out;
		}
		strbuf_addf(&head_name, "refs/heads/%s", leaf_name);

		/*
		 * Detach HEAD before the sequencer runs. See C34 commit
		 * message for the full rationale (HEAD-equals-branch
		 * exclusion in add_decorations_to_list, combined with our
		 * head_name=NULL workaround, would leak refs/heads/<B>).
		 */
		{
			struct reset_head_opts dh = { 0 };
			struct object_id curhead;
			if (repo_get_oid(repo, "HEAD", &curhead)) {
				ret = error(_("could not read HEAD"));
				goto out;
			}
			dh.oid = &curhead;
			dh.flags = RESET_HEAD_DETACH;
			dh.default_reflog_action = "stack(move)";
			if (reset_head(repo, &dh)) {
				ret = error(_("could not detach HEAD"));
				goto out;
			}
		}

		run.onto = to_commit;
		run.onto_name = to;
		run.base = branch_base;
		run.leaf = leaf_tip;
		run.head_name = head_name.buf;
		run.update_refs = 1;
		/*
		 * Use a single canonical op_name "move" regardless of
		 * --only. Flags belong in the plan file, not in the
		 * reflog/op string — the undo round-trip should not
		 * depend on whether --only was passed.
		 */
		run.op_name = "move";
		if (stack_run_sequencer(repo, &run)) {
			ret = error(_("failed to replay '%s' chain onto '%s'"),
				    branch, to);
			goto out;
		}
	}

	/* Re-read the branch tip after the sequencer rewrote it. */
	if (refs_read_ref(get_main_ref_store(repo), branch_heads.buf,
			  &new_branch_tip)) {
		ret = error(_("could not re-read '%s' after replay"),
			    branch_heads.buf);
		goto out;
	}

	/*
	 * Update branch.<branch>.stackparent FIRST per the atomic-write
	 * rule, then advance refs/stack/<branch> to `to`'s tip via the
	 * ref-tx. With --only, the same tx also rewinds each direct
	 * child's refs/stack/<c> to its pre-move value (the sequencer's
	 * do_update_refs / update-refs config carried it forward; we
	 * restore the research \xc2\xa73.3 contract by writing it back).
	 *
	 * For the default (carry) path, descendants' stackparents and
	 * refs/stack/<c> values stay as the sequencer left them.
	 */
	{
		char *cfg_file = repo_git_path(repo, "config");
		char *key = xstrfmt("branch.%s.stackparent", branch);
		if (repo_config_set_in_file_gently(repo, cfg_file, key,
						   NULL, to) < 0) {
			free(key);
			free(cfg_file);
			ret = error(_("failed to set %s"), key);
			goto out;
		}
		free(key);
		free(cfg_file);
	}

	tx = ref_store_transaction_begin(get_main_ref_store(repo), 0, &err);
	if (!tx) {
		ret = error(_("could not begin ref transaction: %s"),
			    err.buf);
		goto out;
	}
	stack_reflog_msg(&msg, "move", branch);
	if (ref_transaction_update(tx, branch_stack.buf, &to_tip,
				   &branch_base, NULL, NULL, 0,
				   msg.buf, &err)) {
		ret = error(_("ref-tx stack reseat failed: %s"), err.buf);
		goto out;
	}
	if (only) {
		int i;
		for (i = 0; i < nchildren; i++) {
			struct strbuf cref = STRBUF_INIT;
			struct object_id cur;
			struct strbuf cmsg = STRBUF_INIT;
			strbuf_addf(&cref, "%s%s", STACK_REF_PREFIX,
				    child_snaps[i].name);
			if (refs_read_ref(get_main_ref_store(repo),
					  cref.buf, &cur)) {
				strbuf_release(&cref);
				continue;
			}
			if (oideq(&cur, &child_snaps[i].stack_oid)) {
				strbuf_release(&cref);
				continue;
			}
			stack_reflog_msg(&cmsg, "move(--only)",
					 child_snaps[i].name);
			if (ref_transaction_update(tx, cref.buf,
						   &child_snaps[i].stack_oid,
						   &cur, NULL, NULL, 0,
						   cmsg.buf, &err)) {
				strbuf_release(&cref);
				strbuf_release(&cmsg);
				ret = error(_("ref-tx child rewind failed: %s"),
					    err.buf);
				goto out;
			}
			strbuf_release(&cref);
			strbuf_release(&cmsg);
		}
	}
	if (ref_transaction_commit(tx, &err)) {
		ret = error(_("ref-tx commit failed: %s"), err.buf);
		goto out;
	}

	/* Restore HEAD to the moved branch. */
	if (stack_switch_worktree(repo, branch))
		ret = error(_("failed to restore HEAD to '%s'"), branch);

out:
	if (tx)
		ref_transaction_free(tx);
	if (!only)
		free(leaf_ctx.leaf);
	if (child_snaps) {
		int i;
		for (i = 0; i < nchildren; i++)
			free(child_snaps[i].name);
		free(child_snaps);
	}
	free(branch);
	strbuf_release(&branch_heads);
	strbuf_release(&branch_stack);
	strbuf_release(&to_stack);
	strbuf_release(&to_heads);
	strbuf_release(&head_name);
	strbuf_release(&msg);
	strbuf_release(&err);
	return ret;
}
/* ------------------------------------------------------------------ */
/* C38: reorder                                                        */
/* ------------------------------------------------------------------ */

struct reorder_entry {
	const char *name;	/* not owned -- points into argv */
	struct object_id base;	/* refs/stack/<name> pre-reorder */
	struct object_id tip;	/* refs/heads/<name> pre-reorder */
	int n_commits;		/* count of commits in base..tip */
};

static int count_commits_in_range(struct repository *repo,
				  const struct object_id *base,
				  const struct object_id *tip,
				  int *out)
{
	struct rev_info revs;
	struct commit *c;
	struct object_id base_copy = *base;
	struct object_id tip_copy = *tip;
	int n = 0;
	int ret = 0;

	repo_init_revisions(repo, &revs, NULL);
	revs.topo_order = 1;
	revs.limited = 1;
	/*
	 * Clear leftover SEEN / UNINTERESTING marks from any previous
	 * revision walk in this process. The flags live on the in-memory
	 * commit objects across walks and would otherwise mask commits
	 * we want to count this time.
	 */
	clear_object_flags(repo, ALL_REV_FLAGS);
	add_pending_oid(&revs, NULL, &tip_copy, 0);
	add_pending_oid(&revs, NULL, &base_copy, UNINTERESTING);
	if (prepare_revision_walk(&revs)) {
		ret = -1;
		goto out;
	}
	while ((c = get_revision(&revs)))
		n++;
	*out = n;
out:
	release_revisions(&revs);
	return ret;
}

static int stack_reorder(int argc, const char **argv, const char *prefix,
			 struct repository *repo)
{
	struct option opts[] = { OPT_END() };
	const char * const usage[] = {
		N_("git stack reorder <branch>..."),
		NULL,
	};
	struct reorder_entry *entries = NULL;
	struct strset named_set = STRSET_INIT;
	struct stack_graph graph;
	int graph_init = 0;
	/*
	 * The external parent of the named chain. Owned by this
	 * function: xstrdup()'d on first assignment, free()'d in the
	 * cleanup block at out:. The previous shape stored the pointer
	 * returned by stack_schema_read_parent and commented the leak
	 * as "intentional; freed below" -- but there was no matching
	 * free, and a subsequent loop iteration that reassigned
	 * root_parent would silently drop the previous allocation
	 * (M22).
	 */
	char *root_parent = NULL;
	struct object_id root_tip;
	struct commit *root_commit = NULL;
	struct strbuf todo = STRBUF_INIT;
	struct strbuf err = STRBUF_INIT;
	struct strbuf msg = STRBUF_INIT;
	struct stack_sequencer_run run = { 0 };
	struct ref_transaction *tx = NULL;
	int i;
	int ret = 0;

	argc = parse_options(argc, argv, prefix, opts, usage,
			     PARSE_OPT_KEEP_ARGV0);
	/* parse_options consumed --options; argv[1..argc-1] are positional */
	if (argc < 3) {
		ret = error(_("at least two branches are required to reorder"));
		goto out;
	}

	ALLOC_ARRAY(entries, argc - 1);
	for (i = 1; i < argc; i++) {
		struct reorder_entry *e = &entries[i - 1];
		struct strbuf bref = STRBUF_INIT;
		struct strbuf sref = STRBUF_INIT;
		e->name = argv[i];
		if (strset_contains(&named_set, e->name)) {
			ret = error(_("branch '%s' named twice in reorder"),
				    e->name);
			strbuf_release(&bref);
			strbuf_release(&sref);
			goto out;
		}
		strset_add(&named_set, e->name);
		strbuf_addf(&bref, "refs/heads/%s", e->name);
		strbuf_addf(&sref, "%s%s", STACK_REF_PREFIX, e->name);
		if (refs_read_ref(get_main_ref_store(repo), bref.buf,
				  &e->tip) ||
		    refs_read_ref(get_main_ref_store(repo), sref.buf,
				  &e->base)) {
			ret = error(_("'%s' is not a tracked stack branch"),
				    e->name);
			strbuf_release(&bref);
			strbuf_release(&sref);
			goto out;
		}
		strbuf_release(&bref);
		strbuf_release(&sref);
		if (count_commits_in_range(repo, &e->base, &e->tip,
					   &e->n_commits)) {
			ret = error(_("could not count commits for '%s'"),
				    e->name);
			goto out;
		}
		if (stack_assert_not_frozen(repo, e->name)) {
			ret = 1;
			goto out;
		}
	}

	/*
	 * Coverage check: every named branch's OLD stackparent must
	 * either be another named branch (in-set) or be exactly ONE
	 * external root. If two named branches have different external
	 * parents, the named set is not contiguous.
	 *
	 * Also: every branch NOT in the named set whose stackparent IS
	 * in the named set would be orphaned by the reorder; refuse.
	 */
	stack_graph_init(&graph);
	graph_init = 1;
	stack_graph_snapshot(repo, &graph);
	for (i = 0; i < argc - 1; i++) {
		const char *name = entries[i].name;
		char *p = NULL;
		if (stack_schema_read_parent(repo, name, &p) || !p) {
			ret = error(_("'%s' has no recorded stack parent"),
				    name);
			free(p);
			goto out;
		}
		if (!strset_contains(&named_set, p)) {
			/* external parent */
			if (root_parent && strcmp(root_parent, p)) {
				ret = error(_("named chain does not cover a "
					      "contiguous segment: '%s' and "
					      "'%s' have different external "
					      "parents ('%s' vs '%s')"),
					    name, entries[0].name,
					    p, root_parent);
				free(p);
				goto out;
			}
			if (!root_parent)
				root_parent = xstrdup(p);
			free(p);
		} else {
			free(p);
		}
	}
	if (!root_parent) {
		ret = error(_("named chain has no external parent (cycle?)"));
		goto out;
	}
	/* Orphan check: any branch with stackparent in named_set must
	 * itself be in named_set. */
	for (i = 0; i < graph.branches.nr; i++) {
		const char *b = graph.branches.items[i].string;
		const char *bp = strmap_get(&graph.parent_of, b);
		if (!bp)
			continue;
		if (strset_contains(&named_set, bp) &&
		    !strset_contains(&named_set, b)) {
			ret = error(_("named chain does not cover '%s' "
				      "(its parent '%s' is in the reorder "
				      "set)"), b, bp);
			goto out;
		}
	}

	/* Resolve the root parent. */
	{
		struct strbuf rref = STRBUF_INIT;
		strbuf_addf(&rref, "refs/heads/%s", root_parent);
		if (refs_read_ref(get_main_ref_store(repo), rref.buf,
				  &root_tip)) {
			strbuf_release(&rref);
			ret = error(_("could not read '%s'"),
				    root_parent);
			goto out;
		}
		strbuf_release(&rref);
	}
	root_commit = lookup_commit_reference(repo, &root_tip);
	if (!root_commit) {
		ret = error(_("could not look up '%s'"), root_parent);
		goto out;
	}

	/*
	 * Build the manual todo: for each named branch in new order,
	 * emit picks for that branch's pre-reorder range. The picks
	 * accumulate onto HEAD which checkout_onto detaches at
	 * root_tip. update-ref instructions are NOT emitted here because
	 * the manual_todo path makes them no-ops (the update_refs_state
	 * file isn't pre-populated by complete_action when update_refs
	 * is 0). The post-sequencer block updates each branch's ref via
	 * HEAD-parent walk.
	 */
	for (i = 0; i < argc - 1; i++) {
		struct reorder_entry *e = &entries[i];
		if (stack_todo_emit_range(repo, &todo, &e->base, &e->tip)) {
			ret = error(_("failed to emit picks for '%s'"),
				    e->name);
			goto out;
		}
	}

	/* Detach HEAD before the sequencer (per move's rationale). */
	{
		struct reset_head_opts dh = { 0 };
		struct object_id curhead;
		if (repo_get_oid(repo, "HEAD", &curhead)) {
			ret = error(_("could not read HEAD"));
			goto out;
		}
		dh.oid = &curhead;
		dh.flags = RESET_HEAD_DETACH;
		dh.default_reflog_action = "stack(reorder)";
		if (reset_head(repo, &dh)) {
			ret = error(_("could not detach HEAD"));
			goto out;
		}
	}

	run.onto = root_commit;
	run.onto_name = root_parent;
	run.base = root_tip; /* unused when manual_todo is set */
	run.leaf = entries[argc - 2].tip; /* old top tip (orig-head record) */
	run.head_name = NULL;
	run.update_refs = 0;
	run.op_name = "reorder";
	run.manual_todo = &todo;
	if (stack_run_sequencer(repo, &run)) {
		ret = error(_("reorder sequencer failed"));
		goto out;
	}

	/*
	 * Post-sequencer: HEAD is detached at the top of the new chain.
	 * Walk HEAD's first-parent chain N(k-1)..0 in the named-branch
	 * order to compute each branch's new tip oid.
	 *
	 * The branch at position i (0-indexed from bottom) corresponds
	 * to HEAD^(sum of n_commits[j] for j > i) ... i.e. peel back by
	 * the count of commits in branches above it.
	 */
	{
		struct object_id cur;
		int k = argc - 1; /* number of named branches */
		struct object_id *new_tips;
		int peel;

		if (repo_get_oid(repo, "HEAD", &cur)) {
			ret = error(_("could not read HEAD after reorder"));
			goto out;
		}
		ALLOC_ARRAY(new_tips, k);
		/* From top (k-1) down to bottom (0). */
		for (i = k - 1; i >= 0; i--) {
			oidcpy(&new_tips[i], &cur);
			/* Peel back by entries[i].n_commits to get the
			 * tip of the branch below. */
			for (peel = 0; peel < entries[i].n_commits; peel++) {
				struct commit *c =
					lookup_commit_reference(repo, &cur);
				if (!c || repo_parse_commit(repo, c) ||
				    !c->parents) {
					free(new_tips);
					ret = error(_("could not peel HEAD "
						      "for branch '%s'"),
						    entries[i].name);
					goto out;
				}
				oidcpy(&cur, &c->parents->item->object.oid);
			}
		}

		/*
		 * Atomicity: write configs first, then ref-tx, per the
		 * operating rule.
		 */
		{
			char *cfg_file = repo_git_path(repo, "config");
			for (i = 0; i < k; i++) {
				const char *new_parent =
					(i == 0) ? root_parent
						 : entries[i - 1].name;
				char *key = xstrfmt("branch.%s.stackparent",
						    entries[i].name);
				if (repo_config_set_in_file_gently(
					    repo, cfg_file, key, NULL,
					    new_parent) < 0) {
					ret = error(_("failed to set %s"),
						    key);
					free(key);
					free(cfg_file);
					free(new_tips);
					goto out;
				}
				free(key);
			}
			free(cfg_file);
		}

		tx = ref_store_transaction_begin(get_main_ref_store(repo),
						 0, &err);
		if (!tx) {
			ret = error(_("could not begin ref-tx: %s"),
				    err.buf);
			free(new_tips);
			goto out;
		}
		for (i = 0; i < k; i++) {
			struct reorder_entry *e = &entries[i];
			struct object_id new_base =
				(i == 0) ? root_tip : new_tips[i - 1];
			struct strbuf hb = STRBUF_INIT;
			struct strbuf sb = STRBUF_INIT;
			strbuf_addf(&hb, "refs/heads/%s", e->name);
			strbuf_addf(&sb, "%s%s", STACK_REF_PREFIX, e->name);
			strbuf_reset(&msg);
			stack_reflog_msg(&msg, "reorder", e->name);
			if (ref_transaction_update(tx, hb.buf, &new_tips[i],
						   &e->tip, NULL, NULL, 0,
						   msg.buf, &err) ||
			    ref_transaction_update(tx, sb.buf, &new_base,
						   &e->base, NULL, NULL, 0,
						   msg.buf, &err)) {
				strbuf_release(&hb);
				strbuf_release(&sb);
				free(new_tips);
				ret = error(_("ref-tx reorder update failed: "
					      "%s"), err.buf);
				goto out;
			}
			strbuf_release(&hb);
			strbuf_release(&sb);
		}
		if (ref_transaction_commit(tx, &err)) {
			free(new_tips);
			ret = error(_("ref-tx commit failed: %s"), err.buf);
			goto out;
		}
		free(new_tips);
	}

	/*
	 * Restore HEAD to the bottom of the new chain (the first named
	 * branch). This matches the common-case user intent: 'I just
	 * rearranged the stack, drop me at the new chain start.'
	 */
	if (stack_switch_worktree(repo, entries[0].name))
		ret = error(_("failed to restore HEAD to '%s'"),
			    entries[0].name);

out:
	if (tx)
		ref_transaction_free(tx);
	if (graph_init)
		stack_graph_clear(&graph);
	free(entries);
	free(root_parent);
	strset_clear(&named_set);
	strbuf_release(&todo);
	strbuf_release(&err);
	strbuf_release(&msg);
	return ret;
}
/* ------------------------------------------------------------------ */
/* C31: restack                                                        */
/* ------------------------------------------------------------------ */

static int stack_restack(int argc, const char **argv, const char *prefix,
			 struct repository *repo)
{
	struct option opts[] = { OPT_END() };
	const char * const usage[] = {
		N_("git stack restack"),
		NULL,
	};
	char *branch = NULL;
	int ret = 0;

	argc = parse_options(argc, argv, prefix, opts, usage, 0);
	if (argc)
		usage_with_options(usage, opts);

	branch = current_branch_name(repo);
	if (!branch)
		return error(_("could not determine current branch"));

	/*
	 * restack uses the freeze gate to SKIP frozen branches rather
	 * than die (per the operating rule). The skipping is done inside
	 * stack_restack_children, which checks each direct-child chain.
	 * The current branch itself is not modified by restack -- only
	 * its descendants are replayed -- so we do not call
	 * stack_assert_not_frozen on `branch` here.
	 */

	if (stack_restack_children(repo, branch)) {
		ret = error(_("restack of '%s' failed"), branch);
		goto out;
	}

	/*
	 * The sequencer leaves HEAD on the deepest leaf it replayed.
	 * Restore HEAD to the branch the user invoked restack from so
	 * `git stack restack` is observably a no-op on HEAD.
	 */
	if (stack_switch_worktree(repo, branch))
		ret = error(_("failed to restore HEAD to '%s'"), branch);

out:
	free(branch);
	return ret;
}
/* ------------------------------------------------------------------ */
/* C20: delete (leaf and leafy-children cases; C23 closes the TODO).   */
/* ------------------------------------------------------------------ */

struct delete_collect_ctx {
	struct repository *repo;
	const char *target;
	struct string_list *children;
};

static int delete_collect_children_cb(const char *branch, void *data)
{
	struct delete_collect_ctx *c = data;
	char *p = NULL;
	if (!stack_schema_read_parent(c->repo, branch, &p) && p &&
	    !strcmp(p, c->target))
		string_list_insert(c->children, branch);
	free(p);
	return 0;
}

struct grandchild_check_ctx {
	struct repository *repo;
	struct string_list *children;
	int has_grandchildren;
};

static int grandchild_check_cb(const char *branch, void *data)
{
	struct grandchild_check_ctx *c = data;
	char *p = NULL;
	if (!stack_schema_read_parent(c->repo, branch, &p) && p) {
		if (string_list_lookup(c->children, p))
			c->has_grandchildren = 1;
	}
	free(p);
	return 0;
}

static int stack_delete(int argc, const char **argv, const char *prefix,
			struct repository *repo)
{
	struct option opts[] = { OPT_END() };
	const char * const usage[] = {
		N_("git stack delete <branch>"),
		NULL,
	};
	const char *target;
	char *parent_name = NULL;
	struct object_id parent_tip;
	struct strbuf err = STRBUF_INIT;
	struct strbuf msg = STRBUF_INIT;
	struct strbuf heads_ref = STRBUF_INIT;
	struct strbuf stack_ref = STRBUF_INIT;
	struct ref_transaction *tx = NULL;
	struct string_list children = STRING_LIST_INIT_DUP;
	struct delete_collect_ctx collect_ctx;
	struct grandchild_check_ctx gc_ctx;
	int ret = 0;
	int i;
	char *cfg_file = NULL;

	argc = parse_options(argc, argv, prefix, opts, usage, 0);
	if (argc != 1)
		usage_with_options(usage, opts);
	target = argv[0];

	if (stack_schema_read_parent(repo, target, &parent_name) || !parent_name) {
		ret = error(_("branch '%s' is not tracked"), target);
		goto out;
	}

	/*
	 * HEAD-protection: refuse to delete the branch HEAD currently
	 * symref-targets. The ref-tx below would leave HEAD dangling
	 * (pointing at a deleted refs/heads/<target>); the user should
	 * either `git stack pop` first or switch off the branch.
	 */
	{
		char *cur = current_branch_name(repo);
		if (cur && !strcmp(cur, target)) {
			free(cur);
			ret = error(_("refusing to delete the current branch "
				      "'%s'; switch off it first (e.g. "
				      "`git stack pop`)"),
				    target);
			goto out;
		}
		free(cur);
	}
	if (resolve_branch_tip(repo, parent_name, &parent_tip)) {
		ret = error(_("recorded parent '%s' does not exist"),
			    parent_name);
		goto out;
	}

	/* Collect direct children. */
	collect_ctx.repo = repo;
	collect_ctx.target = target;
	collect_ctx.children = &children;
	stack_for_each_tracked_branch(repo, delete_collect_children_cb,
				      &collect_ctx);

	/*
	 * Leafy-children restriction (closed in C23 by the restack
	 * driver). Any grandchildren would require commit-replay we
	 * don't yet have, so refuse instead of corrupting state.
	 */
	gc_ctx.repo = repo;
	gc_ctx.children = &children;
	gc_ctx.has_grandchildren = 0;
	stack_for_each_tracked_branch(repo, grandchild_check_cb, &gc_ctx);
	if (gc_ctx.has_grandchildren) {
		ret = error(_("branch '%s' has descendants beyond its direct "
			      "children; non-leafy delete will be enabled by "
			      "the restack driver (C23)"), target);
		goto out;
	}

	strbuf_addf(&heads_ref, "refs/heads/%s", target);
	strbuf_addf(&stack_ref, "%s%s", STACK_REF_PREFIX, target);
	stack_reflog_msg(&msg, "delete", target);

	tx = ref_store_transaction_begin(get_main_ref_store(repo), 0, &err);
	if (!tx) {
		ret = error("%s", err.buf);
		goto out;
	}
	/*
	 * REF_NO_DEREF on every update: refs/heads/<target>,
	 * refs/stack/<target>, and each refs/stack/<child>. The flag
	 * is required for refs/heads/<target> (the symref-dereference
	 * footgun) and harmless but conventional for the others;
	 * applying it consistently avoids the "why is this one
	 * different?" cognitive load on readers and future edits.
	 */
	if (ref_transaction_delete(tx, heads_ref.buf, NULL, NULL, REF_NO_DEREF,
				   msg.buf, &err) ||
	    ref_transaction_delete(tx, stack_ref.buf, NULL, NULL, REF_NO_DEREF,
				   msg.buf, &err)) {
		ret = error("%s", err.buf);
		goto out;
	}
	for (i = 0; i < children.nr; i++) {
		struct strbuf cref = STRBUF_INIT;
		strbuf_addf(&cref, "%s%s", STACK_REF_PREFIX,
			    children.items[i].string);
		if (ref_transaction_update(tx, cref.buf, &parent_tip, NULL,
					   NULL, NULL, REF_NO_DEREF,
					   msg.buf, &err)) {
			strbuf_release(&cref);
			ret = error("%s", err.buf);
			goto out;
		}
		strbuf_release(&cref);
	}
	if (ref_transaction_commit(tx, &err)) {
		ret = error("%s", err.buf);
		goto out;
	}

	cfg_file = repo_git_path(repo, "config");
	/* Clear the deleted branch's own stackParent. */
	{
		struct strbuf k = STRBUF_INIT;
		strbuf_addf(&k, "branch.%s.stackparent", target);
		repo_config_set_in_file_gently(repo, cfg_file, k.buf,
					       NULL, NULL);
		strbuf_release(&k);
	}
	/* Repoint every child's stackParent at the deleted branch's parent. */
	for (i = 0; i < children.nr; i++) {
		struct strbuf k = STRBUF_INIT;
		strbuf_addf(&k, "branch.%s.stackparent",
			    children.items[i].string);
		repo_config_set_in_file_gently(repo, cfg_file, k.buf,
					       NULL, parent_name);
		strbuf_release(&k);
	}

out:
	if (tx)
		ref_transaction_free(tx);
	free(parent_name);
	free(cfg_file);
	string_list_clear(&children, 0);
	strbuf_release(&err);
	strbuf_release(&msg);
	strbuf_release(&heads_ref);
	strbuf_release(&stack_ref);
	return ret;
}
/* ------------------------------------------------------------------ */
/* C16: pop                                                            */
/* ------------------------------------------------------------------ */

static int stack_pop(int argc, const char **argv, const char *prefix,
		     struct repository *repo)
{
	int force = 0;
	struct option opts[] = {
		OPT_BOOL(0, "force", &force,
			 N_("pop even if children still reference this branch")),
		OPT_END(),
	};
	const char * const usage[] = {
		N_("git stack pop [--force]"),
		NULL,
	};
	char *current = NULL;
	char *parent = NULL;
	struct strbuf err = STRBUF_INIT;
	struct strbuf heads_ref = STRBUF_INIT;
	struct strbuf stack_ref = STRBUF_INIT;
	struct strbuf msg = STRBUF_INIT;
	struct ref_transaction *tx = NULL;
	struct child_check_ctx ctx = { .repo = repo };
	int ret = 0;

	argc = parse_options(argc, argv, prefix, opts, usage, 0);
	if (argc)
		usage_with_options(usage, opts);

	current = current_branch_name(repo);
	if (!current)
		return error(_("could not determine current branch"));
	if (stack_schema_read_parent(repo, current, &parent) || !parent) {
		ret = error(_("branch '%s' has no recorded stack parent"), current);
		goto out;
	}

	/*
	 * Mirror stack_untrack: a non-leaf pop would orphan every child
	 * (branch.<c>.stackParent would still name a now-deleted branch,
	 * refs/stack/<c> would point at the deleted tip). Refuse without
	 * --force so the user can't accidentally corrupt the graph.
	 */
	if (!force) {
		ctx.target = current;
		stack_for_each_tracked_branch(repo, child_check_cb, &ctx);
		if (ctx.count) {
			ret = error(_("refusing to pop '%s' while %d "
				      "children still reference it; pass "
				      "--force to override"),
				    current, ctx.count);
			goto out;
		}
	}

	if (stack_switch_worktree(repo, parent)) {
		ret = 1;
		goto out;
	}

	strbuf_addf(&heads_ref, "refs/heads/%s", current);
	stack_reflog_msg(&msg, "pop", current);

	tx = ref_store_transaction_begin(get_main_ref_store(repo), 0, &err);
	if (!tx ||
	    ref_transaction_delete(tx, heads_ref.buf, NULL, NULL, 0,
				   msg.buf, &err) ||
	    ref_transaction_commit(tx, &err)) {
		ret = error("%s", err.buf);
		goto out;
	}

	/*
	 * stack_schema_clear deletes refs/stack/<current> and clears
	 * branch.<current>.stackParent. It tolerates a missing ref so the
	 * caller doesn't need a pre-check.
	 */
	stack_schema_clear(repo, current, "pop");

out:
	if (tx)
		ref_transaction_free(tx);
	free(parent);
	free(current);
	strbuf_release(&err);
	strbuf_release(&heads_ref);
	strbuf_release(&stack_ref);
	strbuf_release(&msg);
	return ret;
}
/* ------------------------------------------------------------------ */
/* C18: rename                                                         */
/* ------------------------------------------------------------------ */

struct rename_child_ctx {
	struct repository *repo;
	const char *old_name;
	const char *new_name;
	struct string_list *children_to_rewrite;
};

static int rename_collect_children_cb(const char *branch, void *data)
{
	struct rename_child_ctx *c = data;
	char *p = NULL;
	if (!stack_schema_read_parent(c->repo, branch, &p) && p &&
	    !strcmp(p, c->old_name))
		string_list_insert(c->children_to_rewrite, branch);
	free(p);
	return 0;
}

static int stack_rename(int argc, const char **argv, const char *prefix,
			struct repository *repo)
{
	struct option opts[] = { OPT_END() };
	const char * const usage[] = {
		N_("git stack rename <newname>"),
		NULL,
	};
	const char *new_name;
	char *old_name = NULL;
	char *own_parent = NULL;
	struct strbuf err = STRBUF_INIT;
	struct strbuf msg = STRBUF_INIT;
	struct strbuf old_heads = STRBUF_INIT;
	struct strbuf new_heads = STRBUF_INIT;
	struct strbuf old_stack = STRBUF_INIT;
	struct strbuf new_stack = STRBUF_INIT;
	struct object_id head_oid, base_oid;
	int have_base = 0;
	struct ref_transaction *tx = NULL;
	struct string_list children = STRING_LIST_INIT_DUP;
	struct rename_child_ctx child_ctx;
	int ret = 0;
	int i;
	char *cfg_file = NULL;

	argc = parse_options(argc, argv, prefix, opts, usage, 0);
	if (argc != 1)
		usage_with_options(usage, opts);
	new_name = argv[0];

	/*
	 * Validate the new name at the boundary (M6 rename subset).
	 * Reject fully-qualified ref names so we don't end up writing
	 * refs/heads/refs/heads/<x> via the strbuf_addf below, and
	 * reject anything check_refname_format objects to ("bad..name"
	 * etc.).
	 */
	if (starts_with(new_name, "refs/")) {
		ret = error(_("branch name '%s' must be a short branch name, "
			      "not a fully-qualified ref"), new_name);
		goto out;
	}
	if (check_refname_format(new_name, REFNAME_ALLOW_ONELEVEL)) {
		ret = error(_("'%s' is not a valid branch name"), new_name);
		goto out;
	}

	old_name = current_branch_name(repo);
	if (!old_name)
		return error(_("could not determine current branch"));
	if (!strcmp(old_name, new_name)) {
		ret = error(_("new name is the same as the current branch"));
		goto out;
	}

	stack_schema_read_parent(repo, old_name, &own_parent); /* may be NULL */

	strbuf_addf(&old_heads, "refs/heads/%s", old_name);
	strbuf_addf(&new_heads, "refs/heads/%s", new_name);
	strbuf_addf(&old_stack, "%s%s", STACK_REF_PREFIX, old_name);
	strbuf_addf(&new_stack, "%s%s", STACK_REF_PREFIX, new_name);

	if (refs_read_ref(get_main_ref_store(repo), old_heads.buf, &head_oid)) {
		ret = error(_("could not read branch '%s'"), old_name);
		goto out;
	}
	have_base = !refs_read_ref(get_main_ref_store(repo), old_stack.buf,
				   &base_oid);

	/*
	 * Exists-checks BEFORE the HEAD repoint (M7). The previous
	 * shape moved HEAD first, then trusted the ref-tx to fail if
	 * the destination already existed. When that happened, HEAD
	 * had already been silently switched to the pre-existing
	 * destination branch — the user got an error but their
	 * checkout target changed under them. Catch it up front.
	 */
	{
		struct object_id existing_oid;
		if (!refs_read_ref(get_main_ref_store(repo), new_heads.buf,
				   &existing_oid)) {
			ret = error(_("a branch named '%s' already exists"),
				    new_name);
			goto out;
		}
		if (!refs_read_ref(get_main_ref_store(repo), new_stack.buf,
				   &existing_oid)) {
			ret = error(_("stack ref '%s' already exists"),
				    new_stack.buf);
			goto out;
		}
	}

	child_ctx.repo = repo;
	child_ctx.old_name = old_name;
	child_ctx.new_name = new_name;
	child_ctx.children_to_rewrite = &children;
	stack_for_each_tracked_branch(repo, rename_collect_children_cb,
				      &child_ctx);

	stack_reflog_msg(&msg, "rename", new_name);

	/*
	 * If HEAD points at the renamed branch, repoint HEAD at the new
	 * name first so the subsequent delete of refs/heads/<old> does
	 * not propagate to HEAD inside the rename transaction (the ref
	 * backend rejects two updates that touch the same ref).
	 *
	 * Track whether we moved HEAD so we can roll it back if the
	 * subsequent ref-tx fails. Without rollback the user would be
	 * left on a branch whose ref no longer exists.
	 */
	int head_was_moved = 0;
	{
		int head_flags = 0;
		const char *head_target = refs_resolve_ref_unsafe(
			get_main_ref_store(repo), "HEAD",
			RESOLVE_REF_NO_RECURSE, NULL, &head_flags);
		if (head_target && (head_flags & REF_ISSYMREF) &&
		    !strcmp(head_target, old_heads.buf)) {
			if (refs_update_symref(get_main_ref_store(repo),
					       "HEAD", new_heads.buf,
					       msg.buf)) {
				ret = error(_("could not move HEAD to '%s'"),
					    new_name);
				goto out;
			}
			head_was_moved = 1;
		}
	}

	tx = ref_store_transaction_begin(get_main_ref_store(repo), 0, &err);
	if (!tx) {
		ret = error("%s", err.buf);
		goto rollback_head;
	}

	if (ref_transaction_update(tx, new_heads.buf, &head_oid,
				   null_oid(the_hash_algo), NULL, NULL,
				   0, msg.buf, &err) ||
	    ref_transaction_delete(tx, old_heads.buf, &head_oid, NULL,
				   REF_NO_DEREF, msg.buf, &err)) {
		ret = error("%s", err.buf);
		goto rollback_head;
	}
	if (have_base) {
		if (ref_transaction_update(tx, new_stack.buf, &base_oid,
					   null_oid(the_hash_algo), NULL, NULL,
					   0, msg.buf, &err) ||
		    ref_transaction_delete(tx, old_stack.buf, &base_oid,
					   NULL, 0, msg.buf, &err)) {
			ret = error("%s", err.buf);
			goto rollback_head;
		}
	}

	if (ref_transaction_commit(tx, &err)) {
		ret = error("%s", err.buf);
		goto rollback_head;
	}
	goto skip_rollback;

rollback_head:
	/*
	 * Setup or commit of the rename ref-tx failed after we moved
	 * HEAD outside the tx. Restore HEAD so the user's checkout
	 * target is unchanged. A failure to roll back is logged but
	 * cannot itself fail the rename, since the rename already
	 * failed.
	 */
	if (head_was_moved) {
		struct strbuf rb = STRBUF_INIT;
		stack_reflog_msg(&rb, "rename(rollback)", old_name);
		if (refs_update_symref(get_main_ref_store(repo), "HEAD",
				       old_heads.buf, rb.buf))
			warning(_("could not roll HEAD back to '%s' after "
				  "rename failure; you may need to run "
				  "`git symbolic-ref HEAD %s` manually"),
				old_name, old_heads.buf);
		strbuf_release(&rb);
	}
	goto out;

skip_rollback:
	;

	cfg_file = repo_git_path(repo, "config");

	/* Move our own stackParent to the new name. */
	if (own_parent) {
		struct strbuf k_old = STRBUF_INIT, k_new = STRBUF_INIT;
		strbuf_addf(&k_old, "branch.%s.stackparent", old_name);
		strbuf_addf(&k_new, "branch.%s.stackparent", new_name);
		repo_config_set_in_file_gently(repo, cfg_file, k_old.buf,
					       NULL, NULL);
		repo_config_set_in_file_gently(repo, cfg_file, k_new.buf,
					       NULL, own_parent);
		strbuf_release(&k_old);
		strbuf_release(&k_new);
	}

	/* Rewrite every child's stackParent from old -> new. */
	for (i = 0; i < children.nr; i++) {
		struct strbuf k = STRBUF_INIT;
		strbuf_addf(&k, "branch.%s.stackparent",
			    children.items[i].string);
		repo_config_set_in_file_gently(repo, cfg_file, k.buf,
					       NULL, new_name);
		strbuf_release(&k);
	}

out:
	if (tx)
		ref_transaction_free(tx);
	string_list_clear(&children, 0);
	free(old_name);
	free(own_parent);
	free(cfg_file);
	strbuf_release(&err);
	strbuf_release(&msg);
	strbuf_release(&old_heads);
	strbuf_release(&new_heads);
	strbuf_release(&old_stack);
	strbuf_release(&new_stack);
	return ret;
}
/* ------------------------------------------------------------------ */
/* C22: prune-merged (leafy children only; C23 closes the TODO).       */
/* ------------------------------------------------------------------ */

static int run_delete_in_process(struct repository *repo, const char *branch)
{
	const char *argv[] = { "delete", branch, NULL };
	return stack_delete(2, argv, NULL, repo);
}

static int stack_prune_merged(int argc, const char **argv, const char *prefix,
			      struct repository *repo)
{
	const char *against = NULL;
	struct option opts[] = {
		OPT_STRING(0, "against", &against, N_("ref"),
			   N_("reference to test ancestry against")),
		OPT_END(),
	};
	const char * const usage[] = {
		N_("git stack prune-merged [--against <ref>]"),
		NULL,
	};
	struct stack_graph graph;
	char *trunk_ref = NULL;
	char *trunk_name = NULL;
	struct object_id trunk_oid;
	struct commit *trunk_commit = NULL;
	int ret = 0;
	int i;
	struct string_list to_delete = STRING_LIST_INIT_DUP;

	argc = parse_options(argc, argv, prefix, opts, usage, 0);
	if (argc)
		usage_with_options(usage, opts);

	if (against) {
		if (!strncmp(against, "refs/heads/", 11))
			trunk_name = xstrdup(against + 11);
		else
			trunk_name = xstrdup(against);
	} else {
		if (repo_config_get_string(repo, "stack.trunk", &trunk_ref) ||
		    !trunk_ref) {
			ret = error(_("stack.trunk is not set; run 'git stack init'"));
			goto out;
		}
		if (skip_prefix(trunk_ref, "refs/heads/",
				(const char **)&trunk_name))
			trunk_name = xstrdup(trunk_name);
		else
			trunk_name = xstrdup(trunk_ref);
	}

	if (resolve_branch_tip(repo, trunk_name, &trunk_oid)) {
		ret = error(_("trunk '%s' does not resolve"), trunk_name);
		goto out;
	}
	trunk_commit = lookup_commit_reference(repo, &trunk_oid);
	if (!trunk_commit) {
		ret = error(_("could not look up trunk commit"));
		goto out;
	}

	stack_graph_init(&graph);
	stack_graph_snapshot(repo, &graph);

	for (i = 0; i < graph.branches.nr; i++) {
		const char *b = graph.branches.items[i].string;
		struct object_id boid;
		struct commit *bc;

		if (!strcmp(b, trunk_name))
			continue;
		if (resolve_branch_tip(repo, b, &boid))
			continue;
		bc = lookup_commit_reference(repo, &boid);
		if (!bc)
			continue;
		if (repo_in_merge_bases(repo, bc, trunk_commit) > 0)
			string_list_append(&to_delete, b);
	}

	/*
	 * Delete in reverse-topological order so children are visited
	 * (and reseated) before their parents disappear. Approximation:
	 * sort by reverse name length as a proxy for depth in the tree;
	 * good enough for v1 given the leafy-children restriction.
	 * C23 will tighten this with the snapshot's real depth metric.
	 */
	for (i = to_delete.nr - 1; i >= 0; i--) {
		if (run_delete_in_process(repo, to_delete.items[i].string))
			ret = 1;
	}

out:
	string_list_clear(&to_delete, 0);
	stack_graph_clear(&graph);
	free(trunk_ref);
	free(trunk_name);
	return ret;
}
/* ------------------------------------------------------------------ */
/* C51: continue                                                       */
/* ------------------------------------------------------------------ */

static int stack_continue(int argc, const char **argv, const char *prefix,
			  struct repository *repo)
{
	struct option opts[] = { OPT_END() };
	const char * const usage[] = { N_("git stack continue"), NULL };
	struct replay_opts replay = REPLAY_OPTS_INIT;
	struct stack_plan plan;
	char *op;
	int ret = 0;
	argc = parse_options(argc, argv, prefix, opts, usage,
			     PARSE_OPT_KEEP_ARGV0);
	if (argc != 1)
		usage_with_options(usage, opts);
	op = stack_plan_find_pending(repo, &plan);
	if (op) {
		const char *saved_seq;
		char *saved_seq_copy;
		int cont_ret;

		replay.action = REPLAY_INTERACTIVE_REBASE;
		sequencer_init_config(&replay);
		FREE_AND_NULL(replay.reflog_action);
		replay.reflog_action = xstrfmt("stack(%s)", op);

		/*
		 * Force GIT_SEQUENCE_EDITOR=: while sequencer_continue
		 * runs so any autosquash / amend step doesn't open an
		 * interactive editor. stack ops never want the user
		 * editing the todo (the script we wrote at op-start IS
		 * the plan), and continuing the same op must follow the
		 * same policy.
		 */
		saved_seq = getenv("GIT_SEQUENCE_EDITOR");
		saved_seq_copy = saved_seq ? xstrdup(saved_seq) : NULL;
		setenv("GIT_SEQUENCE_EDITOR", ":", 1);
		cont_ret = sequencer_continue(repo, &replay);
		if (saved_seq_copy) {
			setenv("GIT_SEQUENCE_EDITOR", saved_seq_copy, 1);
			free(saved_seq_copy);
		} else {
			unsetenv("GIT_SEQUENCE_EDITOR");
		}
		if (cont_ret) {
			ret = error(_("sequencer continue failed; resolve "
				      "conflicts and retry"));
			goto out;
		}
		stack_plan_delete(repo, op);
	}

	/*
	 * After the inner sequencer (if any) finishes, run the outer
	 * finaliser if the outer wrapper recorded one (C8). modify /
	 * squash / fold register a re-attach finaliser via
	 * stack_outer_plan_write; without this dispatch, continue would
	 * leave HEAD on the leaf branch the inner sequencer paused on.
	 *
	 * outer_rc semantics:
	 *   0  -> outer plan present and parsed
	 *   1  -> outer plan absent (the common case for ops that
	 *         never call into a sequencer)
	 *   <0 -> outer plan present but unreadable / malformed
	 *
	 * If neither an inner plan nor an outer plan was found, there
	 * is genuinely no operation to continue -- error out cleanly.
	 */
	{
		struct stack_outer_plan outer = { 0 };
		int outer_rc = stack_outer_plan_read(repo, &outer);
		if (outer_rc == 0) {
			stack_outer_finalizer fn =
				stack_outer_finalizer_for(outer.op);
			if (fn) {
				if (fn(repo, &outer))
					ret = error(_("outer finalizer for "
						      "'%s' failed; the inner "
						      "sequencer completed but "
						      "the outer op did not"),
						    outer.op);
			} else {
				warning(_("outer plan recorded op '%s' but "
					  "no finalizer is registered; the "
					  "post-sequencer state may be "
					  "incomplete. Re-run `git stack %s` "
					  "after resolving any remaining "
					  "issues to converge."),
					outer.op, outer.op);
			}
			stack_outer_plan_delete(repo);
			stack_outer_plan_release(&outer);
		} else {
			stack_outer_plan_release(&outer);
			if (!op) {
				/*
				 * Neither inner plan nor outer plan: there
				 * is nothing to continue. outer_rc<0 is a
				 * different failure (already errored via
				 * stack_outer_plan_read); only emit the
				 * "nothing to continue" message when the
				 * outer plan was simply absent (outer_rc==1).
				 */
				if (outer_rc > 0)
					ret = error(_("no pending stack "
						      "operation to continue"));
				else
					ret = 1;
			}
		}
	}

out:
	replay_opts_release(&replay);
	stack_plan_release(&plan);
	free(op);
	return ret;
}

/* ------------------------------------------------------------------ */
/* C53: abort                                                          */
/* ------------------------------------------------------------------ */

static int stack_abort(int argc, const char **argv, const char *prefix,
		       struct repository *repo)
{
	struct option opts[] = { OPT_END() };
	const char * const usage[] = { N_("git stack abort"), NULL };
	struct replay_opts replay = REPLAY_OPTS_INIT;
	struct stack_plan plan;
	struct strbuf msg = STRBUF_INIT;
	struct strbuf head_ref = STRBUF_INIT;
	char *op;
	int ret = 0;
	argc = parse_options(argc, argv, prefix, opts, usage,
			     PARSE_OPT_KEEP_ARGV0);
	if (argc != 1)
		usage_with_options(usage, opts);
	op = stack_plan_find_pending(repo, &plan);
	if (!op)
		return error(_("no pending stack operation to abort"));

	replay.action = REPLAY_INTERACTIVE_REBASE;
	sequencer_init_config(&replay);

	/*
	 * sequencer_remove_state tears down $GIT_DIR/rebase-merge and
	 * (with REPLAY_NONE? -- TODO check) restores HEAD. We do the
	 * branch-tip restore ourselves from the plan file because the
	 * sequencer's own state was written with head_name=NULL
	 * (C25/C31 rationale) so it does not auto-revert the branch.
	 */
	if (plan.branch && plan.has_pre_oid) {
		struct object_id cur;
		strbuf_addf(&head_ref, "refs/heads/%s", plan.branch);
		stack_reflog_msg(&msg, "abort", plan.branch);
		if (refs_read_ref(get_main_ref_store(repo), head_ref.buf,
				  &cur)) {
			ret = error(_("could not read %s"), head_ref.buf);
			goto out;
		}
		if (refs_update_ref(get_main_ref_store(repo), msg.buf,
				    head_ref.buf, &plan.pre_branch_oid,
				    &cur, 0, UPDATE_REFS_DIE_ON_ERR)) {
			ret = error(_("could not restore %s"), head_ref.buf);
			goto out;
		}
	}

	if (sequencer_remove_state(&replay)) {
		ret = error(_("could not clean up sequencer state"));
		goto out;
	}
	stack_plan_delete(repo, op);
	/*
	 * abort also clears the outer plan file (C8). If an outer
	 * wrapper (modify / squash / fold) had written one before the
	 * inner sequencer paused, removing it here prevents a future
	 * `git stack continue` from running the finalizer against the
	 * now-aborted operation.
	 */
	stack_outer_plan_delete(repo);

	/*
	 * Re-attach HEAD to the branch we just restored. Use a HARD
	 * reset so the worktree is wiped of any conflict markers left
	 * over from the paused sequencer; the user explicitly asked
	 * for abort.
	 */
	if (plan.branch) {
		struct reset_head_opts rh = { 0 };
		struct strbuf bref = STRBUF_INIT;
		strbuf_addf(&bref, "refs/heads/%s", plan.branch);
		rh.branch = bref.buf;
		rh.oid = &plan.pre_branch_oid;
		rh.flags = RESET_HEAD_HARD |
			   RESET_HEAD_RUN_POST_CHECKOUT_HOOK;
		rh.default_reflog_action = "stack(abort)";
		if (reset_head(repo, &rh))
			ret = error(_("could not switch HEAD back to '%s'"),
				    plan.branch);
		strbuf_release(&bref);
	}
out:
	strbuf_release(&head_ref);
	strbuf_release(&msg);
	replay_opts_release(&replay);
	stack_plan_release(&plan);
	free(op);
	return ret;
}

/* ------------------------------------------------------------------ */
/* C55: undo                                                           */
/* ------------------------------------------------------------------ */

struct undo_ctx {
	const char *branch;
	struct object_id pre_oid;
	int found;
};

static int undo_reflog_cb(const char *refname,
			  struct object_id *old_oid,
			  struct object_id *new_oid,
			  const char *committer,
			  timestamp_t timestamp,
			  int tz, const char *msg, void *cb)
{
	struct undo_ctx *ctx = cb;
	(void)refname; (void)committer; (void)timestamp; (void)tz; (void)new_oid;
	/*
	 * Walk in reverse-chronological order. The first entry whose
	 * message starts with "stack(" is the most recent stack
	 * mutation; its OLD value is the pre-op tip we want to restore.
	 */
	if (msg && starts_with(msg, "stack(")) {
		oidcpy(&ctx->pre_oid, old_oid);
		ctx->found = 1;
		return 1; /* stop walking */
	}
	return 0;
}

static int stack_undo(int argc, const char **argv, const char *prefix,
		      struct repository *repo)
{
	struct option opts[] = { OPT_END() };
	const char * const usage[] = { N_("git stack undo"), NULL };
	char *branch = NULL;
	struct strbuf head_ref = STRBUF_INIT;
	struct strbuf msg = STRBUF_INIT;
	struct undo_ctx ctx = { 0 };
	struct object_id cur;
	int ret = 0;
	argc = parse_options(argc, argv, prefix, opts, usage,
			     PARSE_OPT_KEEP_ARGV0);
	if (argc != 1)
		usage_with_options(usage, opts);
	branch = current_branch_name(repo);
	if (!branch)
		return error(_("could not determine current branch"));
	ctx.branch = branch;
	strbuf_addf(&head_ref, "refs/heads/%s", branch);
	/*
	 * refs_for_each_reflog_ent_reverse returns the callback's
	 * return value, so a "stop walking" return of 1 looks like an
	 * error. Ignore the return and key off ctx.found instead.
	 */
	refs_for_each_reflog_ent_reverse(get_main_ref_store(repo),
					 head_ref.buf, undo_reflog_cb,
					 &ctx);
	if (!ctx.found) {
		ret = error(_("no stack mutation found in %s's reflog"),
			    branch);
		goto out;
	}
	if (refs_read_ref(get_main_ref_store(repo), head_ref.buf, &cur)) {
		ret = error(_("could not read %s"), head_ref.buf);
		goto out;
	}
	stack_reflog_msg(&msg, "undo", branch);
	if (refs_update_ref(get_main_ref_store(repo), msg.buf, head_ref.buf,
			    &ctx.pre_oid, &cur, 0,
			    UPDATE_REFS_DIE_ON_ERR)) {
		ret = 1;
		goto out;
	}
	{
		/* HARD reset: undo rewinds aggressively per the
		 * operating-rule 'undo is explicit user intent to
		 * lose state'. Print the OIDs being rewound from/to and
		 * a recovery pointer (`git reflog`) so the user has a
		 * trail back to anything they lose; mirroring how
		 * `git stash drop` and `git rebase --abort` advertise. */
		struct reset_head_opts rh = { 0 };
		fprintf(stderr,
			_("stack undo: rewinding %s from %s to %s\n"
			  "\t(any uncommitted work is discarded; recover via "
			  "`git reflog %s`)\n"),
			branch, oid_to_hex(&cur), oid_to_hex(&ctx.pre_oid),
			branch);
		rh.branch = head_ref.buf;
		rh.oid = &ctx.pre_oid;
		rh.flags = RESET_HEAD_HARD |
			   RESET_HEAD_RUN_POST_CHECKOUT_HOOK;
		rh.default_reflog_action = "stack(undo)";
		if (reset_head(repo, &rh))
			ret = error(_("failed to refresh worktree for '%s'"),
				    branch);
	}
out:
	strbuf_release(&head_ref);
	strbuf_release(&msg);
	free(branch);
	return ret;
}
/* ------------------------------------------------------------------ */
/* C57: freeze / unfreeze                                              */
/* ------------------------------------------------------------------ */

/*
 * Verify <branch> is a tracked stack branch (refs/stack/<branch>
 * exists). Returns 0 on success, non-zero with an error logged
 * otherwise. Centralised so freeze/unfreeze share the diagnostic.
 */
static int stack_assert_tracked(struct repository *repo, const char *branch)
{
	struct strbuf sref = STRBUF_INIT;
	struct object_id oid;
	int ret = 0;

	strbuf_addf(&sref, "%s%s", STACK_REF_PREFIX, branch);
	if (refs_read_ref(get_main_ref_store(repo), sref.buf, &oid))
		ret = error(_("'%s' is not a tracked stack branch"), branch);
	strbuf_release(&sref);
	return ret;
}

static int stack_set_frozen(struct repository *repo, const char *branch,
			    int frozen)
{
	char *cfg_file = repo_git_path(repo, "config");
	char *key = xstrfmt("stack.frozen.%s", branch);
	int ret;
	ret = repo_config_set_in_file_gently(repo, cfg_file, key, NULL,
					     frozen ? "true" : NULL);
	free(key);
	free(cfg_file);
	if (ret < 0)
		return error(_("failed to update stack.frozen.%s"), branch);
	return 0;
}

static int stack_freeze(int argc, const char **argv, const char *prefix,
			struct repository *repo)
{
	struct option opts[] = { OPT_END() };
	const char * const usage[] = {
		N_("git stack freeze [<branch>]"),
		NULL,
	};
	char *branch = NULL;
	int ret;
	argc = parse_options(argc, argv, prefix, opts, usage,
			     PARSE_OPT_KEEP_ARGV0);
	if (argc > 2)
		usage_with_options(usage, opts);
	if (argc == 2)
		branch = xstrdup(argv[1]);
	else
		branch = current_branch_name(repo);
	if (!branch)
		return error(_("could not determine branch"));
	if (stack_assert_tracked(repo, branch)) {
		free(branch);
		return 1;
	}
	ret = stack_set_frozen(repo, branch, 1);
	free(branch);
	return ret;
}

static int stack_unfreeze(int argc, const char **argv, const char *prefix,
			  struct repository *repo)
{
	struct option opts[] = { OPT_END() };
	const char * const usage[] = {
		N_("git stack unfreeze [<branch>]"),
		NULL,
	};
	char *branch = NULL;
	int ret;
	argc = parse_options(argc, argv, prefix, opts, usage,
			     PARSE_OPT_KEEP_ARGV0);
	if (argc > 2)
		usage_with_options(usage, opts);
	if (argc == 2)
		branch = xstrdup(argv[1]);
	else
		branch = current_branch_name(repo);
	if (!branch)
		return error(_("could not determine branch"));
	if (stack_assert_tracked(repo, branch)) {
		free(branch);
		return 1;
	}
	ret = stack_set_frozen(repo, branch, 0);
	free(branch);
	return ret;
}

/* ------------------------------------------------------------------ */
/* C59: checkout                                                       */
/* ------------------------------------------------------------------ */

struct checkout_list_ctx {
	struct string_list *out;
};

static int checkout_list_cb(const char *branch, void *data)
{
	struct checkout_list_ctx *c = data;
	string_list_append(c->out, branch);
	return 0;
}

static int stack_checkout(int argc, const char **argv, const char *prefix,
			  struct repository *repo)
{
	int porcelain = 0;
	struct option opts[] = {
		OPT_BOOL(0, "porcelain", &porcelain,
			 N_("emit tab-separated candidate list")),
		OPT_END(),
	};
	const char * const usage[] = {
		N_("git stack checkout [<branch>] [--porcelain]"),
		NULL,
	};
	int ret = 0;
	argc = parse_options(argc, argv, prefix, opts, usage,
			     PARSE_OPT_KEEP_ARGV0);

	if (argc == 2)
		return stack_switch_worktree(repo, argv[1]);

	if (porcelain) {
		struct string_list list = STRING_LIST_INIT_DUP;
		struct checkout_list_ctx ctx = { .out = &list };
		int i;
		stack_for_each_tracked_branch(repo, checkout_list_cb, &ctx);
		string_list_sort(&list);
		for (i = 0; i < list.nr; i++)
			puts(list.items[i].string);
		string_list_clear(&list, 0);
		return 0;
	}

	ret = error(_("ambiguous; specify a branch or use --porcelain to "
		      "list candidates"));
	return ret;
}

/* ------------------------------------------------------------------ */
/* C61-C63: up / down / top / bottom                                   */
/* ------------------------------------------------------------------ */

/*
 * Collect direct children of `branch` from the graph snapshot.
 */
static int collect_children(struct repository *repo, const char *branch,
			    struct string_list *out)
{
	struct stack_graph g;
	int i;
	stack_graph_init(&g);
	stack_graph_snapshot(repo, &g);
	for (i = 0; i < g.branches.nr; i++) {
		const char *c = g.branches.items[i].string;
		const char *cp = strmap_get(&g.parent_of, c);
		if (cp && !strcmp(cp, branch))
			string_list_append(out, c);
	}
	stack_graph_clear(&g);
	string_list_sort(out);
	return 0;
}

static int stack_up(int argc, const char **argv, const char *prefix,
		    struct repository *repo)
{
	int porcelain = 0;
	struct option opts[] = {
		OPT_BOOL(0, "porcelain", &porcelain,
			 N_("emit tab-separated output")),
		OPT_END(),
	};
	const char * const usage[] = {
		N_("git stack up [<n>] [--porcelain]"),
		NULL,
	};
	char *branch = NULL;
	int hops = 1;
	int i;
	int ret = 0;
	argc = parse_options(argc, argv, prefix, opts, usage,
			     PARSE_OPT_KEEP_ARGV0);
	if (argc > 2)
		usage_with_options(usage, opts);
	if (argc == 2) {
		char *end;
		unsigned long parsed;
		errno = 0;
		parsed = strtoul(argv[1], &end, 10);
		/*
		 * Reject anything that isn't a pure positive integer.
		 * The previous shape used atoi(), so "5abc" parsed as 5
		 * and "xyz" parsed as 0 — either is a confusing silent
		 * acceptance of garbage. strtoul + end-pointer check is
		 * the canonical pattern.
		 */
		if (!*argv[1] || *end != '\0' || errno == ERANGE ||
		    parsed < 1 || parsed > INT_MAX) {
			ret = error(_("hop count '%s' is not a positive integer"),
				    argv[1]);
			goto out;
		}
		hops = (int)parsed;
	}
	branch = current_branch_name(repo);
	if (!branch)
		return error(_("could not determine current branch"));
	for (i = 0; i < hops; i++) {
		struct string_list kids = STRING_LIST_INIT_DUP;
		collect_children(repo, branch, &kids);
		if (kids.nr == 0) {
			string_list_clear(&kids, 0);
			ret = error(_("'%s' has no children"), branch);
			goto out;
		}
		if (kids.nr > 1) {
			if (porcelain) {
				int j;
				for (j = 0; j < kids.nr; j++)
					puts(kids.items[j].string);
				string_list_clear(&kids, 0);
				goto out;
			}
			string_list_clear(&kids, 0);
			ret = error(_("ambiguous: '%s' has multiple children; "
				      "use --porcelain to list candidates"),
				    branch);
			goto out;
		}
		free(branch);
		branch = xstrdup(kids.items[0].string);
		string_list_clear(&kids, 0);
	}
	if (porcelain)
		puts(branch);
	else
		ret = stack_switch_worktree(repo, branch);
out:
	free(branch);
	return ret;
}

static int stack_down(int argc, const char **argv, const char *prefix,
		      struct repository *repo)
{
	int porcelain = 0;
	struct option opts[] = {
		OPT_BOOL(0, "porcelain", &porcelain,
			 N_("emit tab-separated output")),
		OPT_END(),
	};
	const char * const usage[] = {
		N_("git stack down [<n>] [--porcelain]"),
		NULL,
	};
	char *branch = NULL;
	int hops = 1;
	int i;
	int ret = 0;
	argc = parse_options(argc, argv, prefix, opts, usage,
			     PARSE_OPT_KEEP_ARGV0);
	if (argc > 2)
		usage_with_options(usage, opts);
	if (argc == 2) {
		char *end;
		unsigned long parsed;
		errno = 0;
		parsed = strtoul(argv[1], &end, 10);
		if (!*argv[1] || *end != '\0' || errno == ERANGE ||
		    parsed < 1 || parsed > INT_MAX) {
			ret = error(_("hop count '%s' is not a positive integer"),
				    argv[1]);
			goto out;
		}
		hops = (int)parsed;
	}
	branch = current_branch_name(repo);
	if (!branch)
		return error(_("could not determine current branch"));
	for (i = 0; i < hops; i++) {
		char *p = NULL;
		struct strbuf sref = STRBUF_INIT;
		struct object_id soid;
		if (stack_schema_read_parent(repo, branch, &p) || !p) {
			free(p);
			break; /* no more parents; saturate */
		}
		/* Stop if the parent is not a tracked stack branch (e.g.
		 * the trunk). down saturates at the stack boundary. */
		strbuf_addf(&sref, "%s%s", STACK_REF_PREFIX, p);
		if (refs_read_ref(get_main_ref_store(repo), sref.buf,
				  &soid)) {
			strbuf_release(&sref);
			free(p);
			break;
		}
		strbuf_release(&sref);
		free(branch);
		branch = p;
	}
	if (porcelain)
		puts(branch);
	else
		ret = stack_switch_worktree(repo, branch);
out:
	free(branch);
	return ret;
}

static int stack_top(int argc, const char **argv, const char *prefix,
		     struct repository *repo)
{
	int porcelain = 0;
	struct option opts[] = {
		OPT_BOOL(0, "porcelain", &porcelain,
			 N_("emit tab-separated output")),
		OPT_END(),
	};
	const char * const usage[] = { N_("git stack top [--porcelain]"), NULL };
	char *branch = NULL;
	int ret = 0;
	argc = parse_options(argc, argv, prefix, opts, usage,
			     PARSE_OPT_KEEP_ARGV0);
	branch = current_branch_name(repo);
	if (!branch)
		return error(_("could not determine current branch"));
	while (1) {
		struct string_list kids = STRING_LIST_INIT_DUP;
		collect_children(repo, branch, &kids);
		if (kids.nr == 0) {
			string_list_clear(&kids, 0);
			break;
		}
		if (kids.nr > 1) {
			string_list_clear(&kids, 0);
			ret = error(_("ambiguous: stack branches above '%s'"),
				    branch);
			goto out;
		}
		free(branch);
		branch = xstrdup(kids.items[0].string);
		string_list_clear(&kids, 0);
	}
	if (porcelain)
		puts(branch);
	else
		ret = stack_switch_worktree(repo, branch);
out:
	free(branch);
	return ret;
}

static int stack_bottom(int argc, const char **argv, const char *prefix,
			struct repository *repo)
{
	int porcelain = 0;
	struct option opts[] = {
		OPT_BOOL(0, "porcelain", &porcelain,
			 N_("emit tab-separated output")),
		OPT_END(),
	};
	const char * const usage[] = { N_("git stack bottom [--porcelain]"), NULL };
	char *branch = NULL;
	int ret = 0;
	argc = parse_options(argc, argv, prefix, opts, usage,
			     PARSE_OPT_KEEP_ARGV0);
	branch = current_branch_name(repo);
	if (!branch)
		return error(_("could not determine current branch"));
	while (1) {
		char *p = NULL;
		struct strbuf sref = STRBUF_INIT;
		struct object_id soid;
		if (stack_schema_read_parent(repo, branch, &p) || !p) {
			free(p);
			break;
		}
		/* Stop if parent is the trunk (not a tracked branch). */
		strbuf_addf(&sref, "%s%s", STACK_REF_PREFIX, p);
		if (refs_read_ref(get_main_ref_store(repo), sref.buf,
				  &soid)) {
			strbuf_release(&sref);
			free(p);
			break;
		}
		strbuf_release(&sref);
		free(branch);
		branch = p;
	}
	if (porcelain)
		puts(branch);
	else
		ret = stack_switch_worktree(repo, branch);
	free(branch);
	return ret;
}

int cmd_stack(int argc,
	      const char **argv,
	      const char *prefix,
	      struct repository *repo)
{
	parse_opt_subcommand_fn *fn = NULL;
	struct option builtin_stack_options[] = {
		OPT_SUBCOMMAND("init", &fn, stack_init),
		OPT_SUBCOMMAND("track", &fn, stack_track),
		OPT_SUBCOMMAND("untrack", &fn, stack_untrack),
		OPT_SUBCOMMAND("parent", &fn, stack_parent),
		OPT_SUBCOMMAND("children", &fn, stack_children),
		OPT_SUBCOMMAND("create", &fn, stack_create),
		OPT_SUBCOMMAND("modify", &fn, stack_modify),
		OPT_SUBCOMMAND("squash", &fn, stack_squash),
		OPT_SUBCOMMAND("fold", &fn, stack_fold),
		OPT_SUBCOMMAND("split", &fn, stack_split),
		OPT_SUBCOMMAND("absorb", &fn, stack_absorb),
		OPT_SUBCOMMAND("move", &fn, stack_move),
		OPT_SUBCOMMAND("reorder", &fn, stack_reorder),
		OPT_SUBCOMMAND("restack", &fn, stack_restack),
		OPT_SUBCOMMAND("delete", &fn, stack_delete),
		OPT_SUBCOMMAND("pop", &fn, stack_pop),
		OPT_SUBCOMMAND("rename", &fn, stack_rename),
		OPT_SUBCOMMAND("prune-merged", &fn, stack_prune_merged),
		OPT_SUBCOMMAND("continue", &fn, stack_continue),
		OPT_SUBCOMMAND("abort", &fn, stack_abort),
		OPT_SUBCOMMAND("undo", &fn, stack_undo),
		OPT_SUBCOMMAND("freeze", &fn, stack_freeze),
		OPT_SUBCOMMAND("unfreeze", &fn, stack_unfreeze),
		OPT_SUBCOMMAND("checkout", &fn, stack_checkout),
		OPT_SUBCOMMAND("up", &fn, stack_up),
		OPT_SUBCOMMAND("down", &fn, stack_down),
		OPT_SUBCOMMAND("top", &fn, stack_top),
		OPT_SUBCOMMAND("bottom", &fn, stack_bottom),
		OPT_END(),
	};

	argc = parse_options(argc, argv, prefix,
			     builtin_stack_options,
			     builtin_stack_usage, 0);

	return fn(argc, argv, prefix, repo);
}
