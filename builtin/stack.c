#define USE_THE_REPOSITORY_VARIABLE
#define DISABLE_SIGN_COMPARE_WARNINGS

#include "builtin.h"
#include "abspath.h"
#include "cache-tree.h"
#include "commit-reach.h"
#include "read-cache-ll.h"
#include "commit.h"
#include "config.h"
#include "dir.h"
#include "gettext.h"
#include "hash.h"
#include "hex.h"
#include "object-name.h"
#include "parse-options.h"
#include "path.h"
#include "refs.h"
#include "repository.h"
#include "reset.h"
#include "sequencer.h"
#include "strbuf.h"
#include "string-list.h"
#include "strvec.h"
#include "wt-status.h"

/*
 * git stack — a topology-derived stacked-branch toolkit.
 *
 * The central design decision (see the "change-set pivot" intention) is that a
 * "stack" is a region of pure git topology, not an additive layer of metadata.
 * Every command rebuilds the entire stacked forest from any member branch using
 * only merge-base and ref containment; nothing is persisted in refs or config.
 */

static char const * const builtin_stack_usage[] = {
	N_("git stack <subcommand> [<options>]"),
	NULL
};

/* ------------------------------------------------------------------ */
/* Phase 1 — topology foundation.                                     */
/*                                                                    */
/* The four-phase change-set algorithm:                               */
/*   1. find the fork commit FORK = merge-base(branch, trunk);        */
/*   2. gather members (branches that contain FORK and whose          */
/*      merge-base with the trunk is exactly FORK);                   */
/*   3. infer each member's parent (closest in-tree ancestor branch); */
/*   4. DFS from the root change down to every leaf.                  */
/* ------------------------------------------------------------------ */

#define STACK_PARENT_TRUNK (-1)

struct stack_member {
	char *name;			/* short branch name */
	struct object_id tip;		/* branch tip OID */
	struct commit *commit;		/* parsed tip commit */
	int parent;			/* index into members[], or
					   STACK_PARENT_TRUNK */
	struct object_id branch_point;	/* merge-base(member, parent) */
	timestamp_t age;		/* creation evidence for tie-breaks */
};

struct change_set {
	struct repository *repo;
	char *trunk;			/* short trunk name (e.g. "main") */
	struct object_id trunk_tip;
	struct commit *trunk_commit;
	struct object_id fork;		/* the fork commit OID */
	struct stack_member *members;
	size_t nr, alloc;
	int root;			/* index of the root change, or -1 */
};

static void change_set_init(struct change_set *cs, struct repository *repo)
{
	memset(cs, 0, sizeof(*cs));
	cs->repo = repo;
	cs->root = -1;
}

static void change_set_clear(struct change_set *cs)
{
	size_t i;
	for (i = 0; i < cs->nr; i++)
		free(cs->members[i].name);
	free(cs->members);
	free(cs->trunk);
	memset(cs, 0, sizeof(*cs));
	cs->root = -1;
}

/*
 * Resolve the trunk: an explicit argument wins, otherwise auto-detect
 * origin/HEAD -> main -> master. Per C4 the detected trunk is NEVER written
 * back to config.
 */
static int stack_resolve_trunk(struct repository *repo, const char *arg,
			       struct strbuf *out)
{
	struct ref_store *rs = get_main_ref_store(repo);
	struct object_id oid;

	if (arg && *arg) {
		strbuf_addstr(out, arg);
		return 0;
	}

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

/* Resolve HEAD to a short branch name. Returns NULL on a detached HEAD. */
static char *stack_current_branch(struct repository *repo)
{
	int flags = 0;
	const char *full = refs_resolve_ref_unsafe(get_main_ref_store(repo),
						   "HEAD", RESOLVE_REF_READING,
						   NULL, &flags);
	const char *shortn;
	if (!full || !(flags & REF_ISSYMREF))
		return NULL;
	if (skip_prefix(full, "refs/heads/", &shortn))
		return xstrdup(shortn);
	return NULL;
}

static int stack_read_branch_tip(struct repository *repo, const char *name,
				 struct object_id *out)
{
	struct strbuf ref = STRBUF_INIT;
	int ret;
	strbuf_addf(&ref, "refs/heads/%s", name);
	ret = refs_read_ref(get_main_ref_store(repo), ref.buf, out);
	strbuf_release(&ref);
	return ret;
}

/* Compute the single merge-base of two commits; errors on none. */
static int stack_merge_base(struct repository *repo, struct commit *a,
			    struct commit *b, struct object_id *out)
{
	struct commit_list *bases = NULL;
	int ret = 0;

	if (repo_get_merge_bases(repo, a, b, &bases) < 0 || !bases) {
		ret = -1;
		goto done;
	}
	oidcpy(out, &bases->item->object.oid);
done:
	free_commit_list(bases);
	return ret;
}

/* True iff `ancestor` is an ancestor of (or equal to) `descendant`. */
static int stack_is_ancestor(struct repository *repo, struct commit *ancestor,
			     struct commit *descendant)
{
	return repo_in_merge_bases(repo, ancestor, descendant) > 0;
}

/*
 * Creation evidence used only to break exact coincident-tip ties: the
 * timestamp of the first reflog entry for refs/heads/<name>, falling back to
 * the loose-ref file mtime. This is intentionally a local heuristic; the
 * ambiguity it resolves disappears the moment a child gets its first commit.
 */
struct first_reflog_ctx {
	timestamp_t ts;
	int found;
};

static int first_reflog_cb(const char *refname UNUSED,
			   struct object_id *old_oid UNUSED,
			   struct object_id *new_oid UNUSED,
			   const char *committer UNUSED,
			   timestamp_t timestamp, int tz UNUSED,
			   const char *msg UNUSED, void *cb_data)
{
	struct first_reflog_ctx *ctx = cb_data;
	ctx->ts = timestamp;
	ctx->found = 1;
	return 1; /* oldest first; stop after the first entry */
}

static timestamp_t stack_branch_age(struct repository *repo, const char *name)
{
	struct strbuf ref = STRBUF_INIT;
	struct first_reflog_ctx ctx = { 0 };

	strbuf_addf(&ref, "refs/heads/%s", name);
	refs_for_each_reflog_ent(get_main_ref_store(repo), ref.buf,
				 first_reflog_cb, &ctx);
	strbuf_release(&ref);
	return ctx.found ? ctx.ts : (timestamp_t)0;
}

/* Phase 2 candidate-gathering callback. */
struct gather_ctx {
	struct change_set *cs;
	struct commit *fork_commit;
};

static int gather_cb(const struct reference *ref, void *cb_data)
{
	struct gather_ctx *g = cb_data;
	struct change_set *cs = g->cs;
	struct commit *commit;
	struct object_id mb;
	/* refs_for_each_branch_ref trims the refs/heads/ prefix. */
	const char *name = ref->name;

	if (!strcmp(name, cs->trunk))
		return 0;

	commit = lookup_commit_reference(cs->repo, ref->oid);
	if (!commit)
		return 0;

	/* Candidate must contain FORK. */
	if (!stack_is_ancestor(cs->repo, g->fork_commit, commit))
		return 0;
	/* And its merge-base with the trunk must be exactly FORK. */
	if (stack_merge_base(cs->repo, commit, cs->trunk_commit, &mb))
		return 0;
	if (!oideq(&mb, &cs->fork))
		return 0;

	ALLOC_GROW(cs->members, cs->nr + 1, cs->alloc);
	memset(&cs->members[cs->nr], 0, sizeof(cs->members[cs->nr]));
	cs->members[cs->nr].name = xstrdup(name);
	oidcpy(&cs->members[cs->nr].tip, ref->oid);
	cs->members[cs->nr].commit = commit;
	cs->members[cs->nr].parent = STACK_PARENT_TRUNK;
	cs->members[cs->nr].age = stack_branch_age(cs->repo, name);
	cs->nr++;
	return 0;
}

static int member_cmp(const void *va, const void *vb)
{
	const struct stack_member *a = va, *b = vb;
	return strcmp(a->name, b->name);
}

/*
 * Phase 3 — infer each member's parent. The parent of X is the in-tree
 * ancestor branch that is itself a descendant of every other in-tree ancestor
 * of X (the closest ancestor branch). Coincident tips are ordered by age
 * (elder is parent).
 */
static void stack_infer_parents(struct change_set *cs)
{
	size_t i, j, k;

	for (i = 0; i < cs->nr; i++) {
		struct stack_member *x = &cs->members[i];
		int best = STACK_PARENT_TRUNK;

		for (j = 0; j < cs->nr; j++) {
			struct stack_member *cand;
			int is_parent = 1;

			if (j == i)
				continue;
			cand = &cs->members[j];

			/* cand must be an ancestor of x. */
			if (!stack_is_ancestor(cs->repo, cand->commit,
					       x->commit))
				continue;

			/*
			 * Exact coincident tip: ancestry is mutual, so order
			 * by age. cand is only a valid ancestor (parent
			 * candidate) when it is the elder.
			 */
			if (oideq(&cand->tip, &x->tip)) {
				if (cand->age > x->age ||
				    (cand->age == x->age && j > i))
					continue;
			}

			/*
			 * cand is the closest ancestor iff every other in-tree
			 * ancestor of x is also an ancestor of cand.
			 */
			for (k = 0; k < cs->nr; k++) {
				struct stack_member *other;
				if (k == i || k == j)
					continue;
				other = &cs->members[k];
				if (!stack_is_ancestor(cs->repo, other->commit,
						       x->commit))
					continue;
				if (oideq(&other->tip, &x->tip)) {
					/* skip coincident non-elders */
					if (other->age > x->age ||
					    (other->age == x->age && k > i))
						continue;
				}
				if (!stack_is_ancestor(cs->repo, other->commit,
						       cand->commit)) {
					is_parent = 0;
					break;
				}
			}
			if (is_parent) {
				best = (int)j;
				break;
			}
		}

		x->parent = best;
		if (best == STACK_PARENT_TRUNK) {
			oidcpy(&x->branch_point, &cs->fork);
			cs->root = (int)i;
		} else {
			if (stack_merge_base(cs->repo, x->commit,
					     cs->members[best].commit,
					     &x->branch_point))
				oidcpy(&x->branch_point, &cs->fork);
		}
	}
}

/*
 * Build the change-set for `branch` against `trunk_arg` (optional). On success
 * the caller owns *cs and must change_set_clear() it.
 */
static int stack_build(struct repository *repo, const char *branch,
		       const char *trunk_arg, struct change_set *cs)
{
	struct strbuf trunk = STRBUF_INIT;
	struct object_id branch_tip;
	struct commit *branch_commit, *fork_commit;
	int ret = 0;

	change_set_init(cs, repo);

	if (stack_resolve_trunk(repo, trunk_arg, &trunk)) {
		ret = -1;
		goto out;
	}
	cs->trunk = strbuf_detach(&trunk, NULL);

	if (stack_read_branch_tip(repo, cs->trunk, &cs->trunk_tip)) {
		ret = error(_("could not resolve trunk '%s'"), cs->trunk);
		goto out;
	}
	cs->trunk_commit = lookup_commit_reference(repo, &cs->trunk_tip);
	if (!cs->trunk_commit) {
		ret = error(_("could not parse trunk commit"));
		goto out;
	}

	if (stack_read_branch_tip(repo, branch, &branch_tip)) {
		ret = error(_("could not resolve branch '%s'"), branch);
		goto out;
	}
	branch_commit = lookup_commit_reference(repo, &branch_tip);
	if (!branch_commit) {
		ret = error(_("could not parse branch commit"));
		goto out;
	}

	/* Phase 1: fork commit. */
	if (stack_merge_base(repo, branch_commit, cs->trunk_commit,
			     &cs->fork)) {
		ret = error(_("could not find fork point of '%s' and '%s'"),
			    branch, cs->trunk);
		goto out;
	}
	fork_commit = lookup_commit_reference(repo, &cs->fork);
	if (!fork_commit) {
		ret = error(_("could not parse fork commit"));
		goto out;
	}

	/* Phase 2: gather members. */
	{
		struct gather_ctx g = { .cs = cs, .fork_commit = fork_commit };
		refs_for_each_branch_ref(get_main_ref_store(repo),
					 gather_cb, &g);
	}
	if (!cs->nr) {
		ret = error(_("'%s' is not part of a stack off '%s'"),
			    branch, cs->trunk);
		goto out;
	}

	/* Stable order before parent inference so output is deterministic. */
	QSORT(cs->members, cs->nr, member_cmp);

	/* Phase 3: infer parents. */
	stack_infer_parents(cs);

out:
	strbuf_release(&trunk);
	if (ret)
		change_set_clear(cs);
	return ret;
}

/* Find a member's index by name, or -1. */
static int change_set_index(const struct change_set *cs, const char *name)
{
	size_t i;
	for (i = 0; i < cs->nr; i++)
		if (!strcmp(cs->members[i].name, name))
			return (int)i;
	return -1;
}

/*
 * Phase 4 — DFS from the root change. The callback receives each member index
 * in depth-first order (children visited in sorted order, which is the natural
 * order of the member array).
 */
static void stack_dfs_visit(const struct change_set *cs, int idx,
			    void (*cb)(const struct change_set *, int, void *),
			    void *data)
{
	size_t j;
	cb(cs, idx, data);
	for (j = 0; j < cs->nr; j++)
		if (cs->members[j].parent == idx)
			stack_dfs_visit(cs, (int)j, cb, data);
}

static void stack_dfs(const struct change_set *cs,
		      void (*cb)(const struct change_set *, int, void *),
		      void *data)
{
	if (cs->root >= 0)
		stack_dfs_visit(cs, cs->root, cb, data);
}

/* ------------------------------------------------------------------ */
/* Shared command preamble.                                           */
/* ------------------------------------------------------------------ */

/*
 * Resolve the entry branch for an operation-starting command. Returns an
 * xstrdup'd branch name, or NULL (with an error printed) on a detached HEAD or
 * when an explicit argument is not a branch we can name.
 */
static char *stack_entry_branch(struct repository *repo, const char *arg)
{
	if (arg && *arg)
		return xstrdup(arg);
	return stack_current_branch(repo);
}

/* ------------------------------------------------------------------ */
/* Phase 2 — stack show.                                              */
/* ------------------------------------------------------------------ */

struct show_ctx {
	const struct change_set *cs;
	int porcelain;
};

static void show_forest_cb(const struct change_set *cs, int idx, void *data)
{
	struct show_ctx *ctx = data;
	const struct stack_member *m = &cs->members[idx];
	const char *parent_name =
		m->parent == STACK_PARENT_TRUNK ? cs->trunk
						: cs->members[m->parent].name;

	if (ctx->porcelain)
		printf("%s\t%s\t%s\t%s\n", m->name, oid_to_hex(&m->tip),
		       parent_name, oid_to_hex(&m->branch_point));
	else
		printf("%s:%s -> %s:%s\n", m->name, oid_to_hex(&m->tip),
		       parent_name, oid_to_hex(&m->branch_point));
}

static int stack_show(int argc, const char **argv, const char *prefix,
		      struct repository *repo)
{
	int show_parent = 0, show_children = 0, porcelain = 0;
	struct option opts[] = {
		OPT_BOOL(0, "parent", &show_parent,
			 N_("print the inferred parent of <branch>")),
		OPT_BOOL(0, "children", &show_children,
			 N_("print the inferred children of <branch>")),
		OPT_BOOL(0, "porcelain", &porcelain,
			 N_("machine-readable, tab-separated output")),
		OPT_END(),
	};
	const char * const usage[] = {
		N_("git stack show [<branch>] [<trunk>] [--parent] [--children] [--porcelain]"),
		NULL,
	};
	char *branch = NULL;
	const char *branch_arg = NULL, *trunk_arg = NULL;
	struct change_set cs;
	int ret = 0, idx;

	argc = parse_options(argc, argv, prefix, opts, usage, 0);
	if (argc >= 1)
		branch_arg = argv[0];
	if (argc >= 2)
		trunk_arg = argv[1];
	if (argc > 2)
		usage_with_options(usage, opts);

	branch = stack_entry_branch(repo, branch_arg);
	if (!branch)
		return error(_("HEAD is detached; check out a branch first"));

	if (stack_build(repo, branch, trunk_arg, &cs)) {
		ret = -1;
		goto out;
	}

	idx = change_set_index(&cs, branch);

	if (show_parent || show_children) {
		if (idx < 0) {
			ret = error(_("'%s' is not a member of the stack"),
				    branch);
			goto out;
		}
	}

	if (show_parent) {
		const struct stack_member *m = &cs.members[idx];
		const char *pname = m->parent == STACK_PARENT_TRUNK
			? cs.trunk : cs.members[m->parent].name;
		if (porcelain)
			printf("%s\t%s\n", pname, oid_to_hex(&m->branch_point));
		else
			printf("%s:%s\n", pname, oid_to_hex(&m->branch_point));
	}

	if (show_children) {
		size_t j;
		for (j = 0; j < cs.nr; j++) {
			if (cs.members[j].parent != idx)
				continue;
			if (porcelain)
				printf("%s\t%s\n", cs.members[j].name,
				       oid_to_hex(&cs.members[j].tip));
			else
				printf("%s:%s\n", cs.members[j].name,
				       oid_to_hex(&cs.members[j].tip));
		}
	}

	if (!show_parent && !show_children) {
		struct show_ctx ctx = { .cs = &cs, .porcelain = porcelain };
		stack_dfs(&cs, show_forest_cb, &ctx);
	}

out:
	change_set_clear(&cs);
	free(branch);
	return ret;
}

/* ------------------------------------------------------------------ */
/* Phase 3 — splice engine and stack rebase.                          */
/* ------------------------------------------------------------------ */

/* Refuse to run while a native git operation is mid-flight (C7). */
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
			       "resolve or abort it first"), kind);
	return 0;
}

/* Reattach HEAD to <target> and refresh the worktree to its tip. */
static int stack_switch_worktree(struct repository *repo, const char *target)
{
	struct strbuf full = STRBUF_INIT;
	struct reset_head_opts opts = { 0 };
	struct object_id target_oid;
	int ret;

	strbuf_addf(&full, "refs/heads/%s", target);
	if (refs_read_ref(get_main_ref_store(repo), full.buf, &target_oid)) {
		strbuf_release(&full);
		return error(_("could not read '%s'"), full.buf);
	}
	opts.branch = full.buf;
	opts.oid = &target_oid;
	opts.default_reflog_action = (char *)"stack(rebase)";
	opts.flags = RESET_HEAD_RUN_POST_CHECKOUT_HOOK;
	ret = reset_head(repo, &opts);
	strbuf_release(&full);
	return ret;
}

enum splice_result {
	SPLICE_OK = 0,
	SPLICE_CONFLICT = 1,
	SPLICE_ERROR = -1,
};

/*
 * Replay the commits in <base>..<leaf> onto <onto> via the sequencer, leaving
 * HEAD detached at the rebuilt tip on success. Direct C-API only (C6). Returns
 * 0 on a clean replay, >0 on a conflict pause (native rebase state persists),
 * <0 on a setup error.
 */
static int stack_run_splice_sequencer(struct repository *repo,
				      struct commit *onto,
				      const char *onto_name,
				      const struct object_id *base,
				      const struct object_id *leaf)
{
	struct replay_opts replay = REPLAY_OPTS_INIT;
	struct todo_list todo_list = TODO_LIST_INIT;
	struct strvec script_args = STRVEC_INIT;
	struct string_list commands = STRING_LIST_INIT_DUP;
	unsigned flags = TODO_LIST_ABBREVIATE_CMDS;
	char *revisions = NULL, *shortrev = NULL, *merge_dir = NULL;
	struct strbuf path = STRBUF_INIT;
	int created_merge_dir = 0, sequencer_owns_dir = 0;
	int ret = 0;

	replay.action = REPLAY_INTERACTIVE_REBASE;
	replay.allow_ff = 1;
	replay.allow_empty = 1;
	replay.quiet = 1;
	sequencer_init_config(&replay);
	FREE_AND_NULL(replay.reflog_action);
	replay.reflog_action = xstrdup("stack(rebase)");

	revisions = xstrfmt("%s..%s", oid_to_hex(base), oid_to_hex(leaf));
	shortrev = xstrdup(revisions);

	merge_dir = repo_git_path(repo, "rebase-merge");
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
	 * head_name is deliberately NULL: the caller is the sole authority
	 * for advancing refs/heads/<branch>; HEAD is left detached at the
	 * rebuilt tip and the caller commits the per-branch ref move (C7).
	 */
	if (write_basic_state(&replay, NULL, onto, leaf)) {
		ret = error(_("could not write rebase state"));
		goto out;
	}

	strvec_pushl(&script_args, "", revisions, NULL);
	if (sequencer_make_script(repo, &todo_list.buf, &script_args, flags)) {
		ret = error(_("could not generate todo list"));
		goto out;
	}

	discard_index(repo->index);
	if (todo_list_parse_insn_buffer(repo, &replay, todo_list.buf.buf,
					&todo_list)) {
		ret = error(_("unusable todo list"));
		goto out;
	}

	{
		const char *saved_seq = getenv("GIT_SEQUENCE_EDITOR");
		char *saved_seq_copy = saved_seq ? xstrdup(saved_seq) : NULL;
		setenv("GIT_SEQUENCE_EDITOR", ":", 1);
		sequencer_owns_dir = 1;
		ret = complete_action(repo, &replay, flags, shortrev, onto_name,
				      onto, leaf, &commands,
				      0 /* autosquash */, 0 /* update_refs */,
				      &todo_list);
		if (saved_seq_copy) {
			setenv("GIT_SEQUENCE_EDITOR", saved_seq_copy, 1);
			free(saved_seq_copy);
		} else {
			unsetenv("GIT_SEQUENCE_EDITOR");
		}
	}

	/* A non-zero return with the sequencer owning the dir is a pause. */
	if (ret && sequencer_owns_dir)
		ret = SPLICE_CONFLICT;

out:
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
 * Splice one branch: replay <old_base>..<leaf_tip> onto <onto> and commit the
 * branch's ref move in its own transaction (C7). new_tip_out receives the
 * rebuilt tip on success.
 */
static int stack_splice_one(struct repository *repo, const char *branch,
			    struct commit *onto, const char *onto_name,
			    const struct object_id *old_base,
			    const struct object_id *leaf_tip,
			    struct object_id *new_tip_out)
{
	const struct object_id *onto_oid = &onto->object.oid;
	struct strbuf ref = STRBUF_INIT, msg = STRBUF_INIT;
	struct strbuf err = STRBUF_INIT;
	struct ref_transaction *tx = NULL;
	struct object_id newtip;
	int ret = SPLICE_OK;

	/* Already based on the target: nothing to replay. */
	if (oideq(old_base, onto_oid)) {
		oidcpy(new_tip_out, leaf_tip);
		return SPLICE_OK;
	}

	strbuf_addf(&ref, "refs/heads/%s", branch);
	strbuf_addf(&msg, "stack(rebase): %s", branch);

	/*
	 * Coincident branch (no commits of its own): there is nothing to
	 * replay, so simply replant the ref on the new parent tip.
	 */
	if (oideq(old_base, leaf_tip)) {
		oidcpy(&newtip, onto_oid);
	} else {
		ret = stack_run_splice_sequencer(repo, onto, onto_name,
						 old_base, leaf_tip);
		if (ret)
			goto out;
		if (refs_read_ref(get_main_ref_store(repo), "HEAD", &newtip)) {
			ret = error(_("could not read rebuilt HEAD"));
			goto out;
		}
	}

	tx = ref_store_transaction_begin(get_main_ref_store(repo), 0, &err);
	if (!tx ||
	    ref_transaction_update(tx, ref.buf, &newtip, leaf_tip, NULL, NULL,
				   0, msg.buf, &err) ||
	    ref_transaction_commit(tx, &err)) {
		ret = error(_("could not update '%s': %s"), ref.buf, err.buf);
		goto out;
	}
	oidcpy(new_tip_out, &newtip);

out:
	if (tx)
		ref_transaction_free(tx);
	strbuf_release(&ref);
	strbuf_release(&msg);
	strbuf_release(&err);
	return ret;
}

/* Mark idx and every transitive descendant of idx in scope. */
static void scope_mark_subtree(const struct change_set *cs, int idx,
			       char *in_scope)
{
	size_t j;
	in_scope[idx] = 1;
	for (j = 0; j < cs->nr; j++)
		if (cs->members[j].parent == idx)
			scope_mark_subtree(cs, (int)j, in_scope);
}

/* Mark idx and every in-tree ancestor (the leg up to the root). */
static void scope_mark_leg(const struct change_set *cs, int idx,
			   char *in_scope)
{
	while (idx >= 0) {
		in_scope[idx] = 1;
		idx = cs->members[idx].parent;
	}
}

struct dfs_order_ctx {
	int *order;
	size_t nr;
};

static void dfs_order_cb(const struct change_set *cs UNUSED, int idx, void *data)
{
	struct dfs_order_ctx *ctx = data;
	ctx->order[ctx->nr++] = idx;
}

/*
 * Splice every in-scope member of an already-built change-set onto its rebuilt
 * parent, in DFS order (parents before children). cs.members[].tip and
 * .branch_point must hold the pre-operation values so each splice replays the
 * member's own commits onto the live parent ref. On success HEAD is reattached
 * to reattach_branch. Returns 0, or <0 on error/conflict.
 */
static int stack_splice_members(struct repository *repo, struct change_set *cs,
				const char *in_scope,
				const char *reattach_branch)
{
	int *order = xcalloc(cs->nr, sizeof(*order));
	struct object_id *cur_tip = xcalloc(cs->nr, sizeof(*cur_tip));
	struct dfs_order_ctx octx = { .order = order, .nr = 0 };
	int ret = 0;
	size_t i;

	stack_dfs(cs, dfs_order_cb, &octx);
	for (i = 0; i < cs->nr; i++)
		oidcpy(&cur_tip[i], &cs->members[i].tip);

	for (i = 0; i < octx.nr; i++) {
		int m = order[i];
		struct stack_member *mem = &cs->members[m];
		const struct object_id *onto_oid;
		const char *onto_name;
		struct commit *onto;
		struct object_id newtip;

		if (!in_scope[m])
			continue;

		if (mem->parent == STACK_PARENT_TRUNK) {
			onto_oid = &cs->trunk_tip;
			onto_name = cs->trunk;
		} else {
			onto_oid = &cur_tip[mem->parent];
			onto_name = cs->members[mem->parent].name;
		}
		onto = lookup_commit_reference(repo, onto_oid);
		if (!onto) {
			ret = error(_("could not parse parent commit of '%s'"),
				    mem->name);
			goto done;
		}

		ret = stack_splice_one(repo, mem->name, onto, onto_name,
				       &mem->branch_point, &mem->tip, &newtip);
		if (ret == SPLICE_CONFLICT) {
			error(_("rebase of '%s' hit a conflict; resume support "
				"arrives with 'git stack continue'"), mem->name);
			ret = -1;
			goto done;
		} else if (ret) {
			ret = -1;
			goto done;
		}
		oidcpy(&cur_tip[m], &newtip);
	}

	if (reattach_branch)
		ret = stack_switch_worktree(repo, reattach_branch);

done:
	free(order);
	free(cur_tip);
	return ret;
}

static int stack_rebase(int argc, const char **argv, const char *prefix,
			struct repository *repo)
{
	int only = 0, all = 0, descendants = 0;
	struct option opts[] = {
		OPT_BOOL(0, "only", &only,
			 N_("rebase only the current branch")),
		OPT_BOOL(0, "all", &all,
			 N_("rebase the entire stack")),
		OPT_BOOL(0, "descendants", &descendants,
			 N_("rebase the current branch and its descendants")),
		OPT_END(),
	};
	const char * const usage[] = {
		N_("git stack rebase [<branch>] [<trunk>] [--only] [--all] [--descendants]"),
		NULL,
	};
	char *branch = NULL;
	const char *branch_arg = NULL, *trunk_arg = NULL;
	struct change_set cs;
	char *in_scope = NULL;
	int ret = 0, idx;
	size_t i;

	argc = parse_options(argc, argv, prefix, opts, usage, 0);
	if (argc >= 1)
		branch_arg = argv[0];
	if (argc >= 2)
		trunk_arg = argv[1];
	if (argc > 2)
		usage_with_options(usage, opts);

	branch = stack_entry_branch(repo, branch_arg);
	if (!branch)
		return error(_("HEAD is detached; check out a branch first"));

	if (stack_check_no_inflight(repo)) {
		ret = -1;
		goto out_branch;
	}

	if (stack_build(repo, branch, trunk_arg, &cs)) {
		ret = -1;
		goto out_branch;
	}

	idx = change_set_index(&cs, branch);
	if (idx < 0) {
		ret = error(_("'%s' is not a member of the stack"), branch);
		change_set_clear(&cs);
		goto out_branch;
	}

	in_scope = xcalloc(cs.nr, sizeof(*in_scope));
	if (all) {
		for (i = 0; i < cs.nr; i++)
			in_scope[i] = 1;
	} else if (only || descendants) {
		in_scope[idx] = 1;
		if (descendants)
			scope_mark_subtree(&cs, idx, in_scope);
	} else {
		scope_mark_leg(&cs, idx, in_scope);
	}

	ret = stack_splice_members(repo, &cs, in_scope, branch);

	change_set_clear(&cs);
out_branch:
	free(in_scope);
	free(branch);
	return ret;
}

/* ------------------------------------------------------------------ */
/* Phase 4 — lifecycle: create, delete, pop, rename.                  */
/* ------------------------------------------------------------------ */

static int stack_validate_new_name(const char *name)
{
	if (starts_with(name, "refs/"))
		return error(_("branch name '%s' must be a short branch name, "
			       "not a fully-qualified ref"), name);
	if (check_refname_format(name, REFNAME_ALLOW_ONELEVEL))
		return error(_("'%s' is not a valid branch name"), name);
	return 0;
}

static int stack_branch_exists(struct repository *repo, const char *name)
{
	struct object_id oid;
	return stack_read_branch_tip(repo, name, &oid) == 0;
}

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
	struct strbuf ref = STRBUF_INIT, msg = STRBUF_INIT, err = STRBUF_INIT;
	struct ref_transaction *tx = NULL;
	struct object_id head_oid;
	int ret = 0;

	argc = parse_options(argc, argv, prefix, opts, usage, 0);
	if (argc != 1)
		usage_with_options(usage, opts);
	name = argv[0];

	if (stack_validate_new_name(name))
		return -1;

	current = stack_current_branch(repo);
	if (!current)
		return error(_("HEAD is detached; check out a branch first"));
	if (!strcmp(current, name)) {
		ret = error(_("branch '%s' is the current branch"), name);
		goto out;
	}
	if (stack_branch_exists(repo, name)) {
		ret = error(_("branch '%s' already exists"), name);
		goto out;
	}

	if (refs_read_ref(get_main_ref_store(repo), "HEAD", &head_oid)) {
		ret = error(_("could not resolve HEAD"));
		goto out;
	}

	strbuf_addf(&ref, "refs/heads/%s", name);
	strbuf_addf(&msg, "stack(create): %s", name);
	tx = ref_store_transaction_begin(get_main_ref_store(repo), 0, &err);
	if (!tx ||
	    ref_transaction_update(tx, ref.buf, &head_oid,
				   null_oid(the_hash_algo), NULL, NULL, 0,
				   msg.buf, &err) ||
	    ref_transaction_commit(tx, &err)) {
		ret = error("%s", err.buf);
		goto out;
	}

	if (stack_switch_worktree(repo, name)) {
		ret = -1;
		goto out;
	}

	/* Fold any staged changes into a first commit on the child. */
	repo_read_index(repo);
	if (repo_index_has_changes(repo, NULL, NULL)) {
		struct object_id tree_oid, new_commit;
		struct commit_list *parents = NULL;
		char *idx_path = repo_git_path(repo, "index");
		struct commit *parent_commit;
		struct strbuf cmsg = STRBUF_INIT, amsg = STRBUF_INIT;

		if (write_index_as_tree(&tree_oid, repo->index, idx_path,
					WRITE_TREE_SILENT, NULL)) {
			free(idx_path);
			ret = error(_("failed to write tree from index"));
			goto out;
		}
		free(idx_path);

		parent_commit = lookup_commit_reference(repo, &head_oid);
		if (!parent_commit) {
			ret = error(_("could not look up parent commit"));
			goto out;
		}
		commit_list_insert(parent_commit, &parents);
		strbuf_addf(&cmsg, "stack: create %s (staged changes)\n", name);
		if (commit_tree_extended(cmsg.buf, cmsg.len, &tree_oid, parents,
					 &new_commit, NULL, NULL, NULL,
					 NULL)) {
			free_commit_list(parents);
			strbuf_release(&cmsg);
			ret = error(_("failed to create commit"));
			goto out;
		}
		free_commit_list(parents);
		strbuf_release(&cmsg);

		strbuf_addf(&amsg, "stack(create): %s (staged changes)", name);
		ret = refs_update_ref(get_main_ref_store(repo), amsg.buf,
				      ref.buf, &new_commit, &head_oid, 0,
				      UPDATE_REFS_DIE_ON_ERR);
		strbuf_release(&amsg);
		if (ret)
			goto out;
		if (stack_switch_worktree(repo, name)) {
			ret = -1;
			goto out;
		}
	}

out:
	if (tx)
		ref_transaction_free(tx);
	free(current);
	strbuf_release(&ref);
	strbuf_release(&msg);
	strbuf_release(&err);
	return ret;
}

static int stack_delete_ref(struct repository *repo, const char *branch,
			    const char *op)
{
	struct strbuf ref = STRBUF_INIT, msg = STRBUF_INIT, err = STRBUF_INIT;
	struct ref_transaction *tx = NULL;
	int ret = 0;

	strbuf_addf(&ref, "refs/heads/%s", branch);
	strbuf_addf(&msg, "stack(%s): %s", op, branch);
	tx = ref_store_transaction_begin(get_main_ref_store(repo), 0, &err);
	if (!tx ||
	    ref_transaction_delete(tx, ref.buf, NULL, NULL, 0, msg.buf, &err) ||
	    ref_transaction_commit(tx, &err)) {
		ret = error("%s", err.buf);
	}
	if (tx)
		ref_transaction_free(tx);
	strbuf_release(&ref);
	strbuf_release(&msg);
	strbuf_release(&err);
	return ret;
}

static int stack_delete(int argc, const char **argv, const char *prefix,
			struct repository *repo)
{
	int force = 0;
	struct option opts[] = {
		OPT_BOOL('f', "force", &force, N_("delete even if unmerged")),
		OPT_END(),
	};
	const char * const usage[] = {
		N_("git stack delete <branch> [--force]"),
		NULL,
	};
	const char *branch;
	char *current = NULL;
	int ret = 0;

	argc = parse_options(argc, argv, prefix, opts, usage, 0);
	if (argc != 1)
		usage_with_options(usage, opts);
	branch = argv[0];

	if (!stack_branch_exists(repo, branch))
		return error(_("branch '%s' does not exist"), branch);

	current = stack_current_branch(repo);
	if (current && !strcmp(current, branch)) {
		ret = error(_("branch '%s' is checked out; switch away first"),
			    branch);
		goto out;
	}

	ret = stack_delete_ref(repo, branch, "delete");
out:
	free(current);
	return ret;
}

static int stack_pop(int argc, const char **argv, const char *prefix,
		     struct repository *repo)
{
	struct option opts[] = { OPT_END() };
	const char * const usage[] = {
		N_("git stack pop [<trunk>]"),
		NULL,
	};
	const char *trunk_arg = NULL;
	char *branch = NULL, *parent = NULL;
	struct change_set cs;
	int ret = 0, idx, cs_ok = 0;

	argc = parse_options(argc, argv, prefix, opts, usage, 0);
	if (argc >= 1)
		trunk_arg = argv[0];
	if (argc > 1)
		usage_with_options(usage, opts);

	branch = stack_current_branch(repo);
	if (!branch)
		return error(_("HEAD is detached; check out a branch first"));

	if (stack_build(repo, branch, trunk_arg, &cs)) {
		ret = -1;
		goto out;
	}
	cs_ok = 1;

	idx = change_set_index(&cs, branch);
	if (idx < 0) {
		ret = error(_("'%s' is not a member of the stack"), branch);
		goto out;
	}
	if (cs.members[idx].parent == STACK_PARENT_TRUNK)
		parent = xstrdup(cs.trunk);
	else
		parent = xstrdup(cs.members[cs.members[idx].parent].name);

	/* Switch to the parent before deleting the branch we are on. */
	if (stack_switch_worktree(repo, parent)) {
		ret = -1;
		goto out;
	}
	ret = stack_delete_ref(repo, branch, "pop");

out:
	if (cs_ok)
		change_set_clear(&cs);
	free(branch);
	free(parent);
	return ret;
}

static int stack_rename(int argc, const char **argv, const char *prefix,
			struct repository *repo)
{
	struct option opts[] = { OPT_END() };
	const char * const usage[] = {
		N_("git stack rename <new>"),
		NULL,
	};
	const char *newname;
	char *current = NULL;
	struct strbuf oldref = STRBUF_INIT, newref = STRBUF_INIT;
	struct strbuf msg = STRBUF_INIT;
	int ret = 0;

	argc = parse_options(argc, argv, prefix, opts, usage, 0);
	if (argc != 1)
		usage_with_options(usage, opts);
	newname = argv[0];

	if (stack_validate_new_name(newname))
		return -1;

	current = stack_current_branch(repo);
	if (!current)
		return error(_("HEAD is detached; check out a branch first"));
	if (!strcmp(current, newname)) {
		ret = 0; /* nothing to do */
		goto out;
	}
	if (stack_branch_exists(repo, newname)) {
		ret = error(_("branch '%s' already exists"), newname);
		goto out;
	}

	strbuf_addf(&oldref, "refs/heads/%s", current);
	strbuf_addf(&newref, "refs/heads/%s", newname);
	strbuf_addf(&msg, "stack(rename): %s -> %s", current, newname);

	/*
	 * refs_rename_ref moves the ref and, when HEAD pointed at the old
	 * branch, updates the HEAD symref to follow it.
	 */
	if (refs_rename_ref(get_main_ref_store(repo), oldref.buf, newref.buf,
			    msg.buf)) {
		ret = error(_("could not rename '%s' to '%s'"), current,
			    newname);
		goto out;
	}

	/* Retarget HEAD to follow the renamed branch. */
	if (refs_update_symref(get_main_ref_store(repo), "HEAD", newref.buf,
			       msg.buf)) {
		ret = error(_("renamed '%s' but could not move HEAD"), newname);
		goto out;
	}

out:
	free(current);
	strbuf_release(&oldref);
	strbuf_release(&newref);
	strbuf_release(&msg);
	return ret;
}

/* ------------------------------------------------------------------ */
/* Phase 5 — rewrite & restructure: modify, squash, fold, move.       */
/* ------------------------------------------------------------------ */

/* Extract a commit's full message (subject + body). Caller frees. */
static char *stack_commit_message(struct repository *repo,
				  struct commit *commit)
{
	const char *buf = repo_get_commit_buffer(repo, commit, NULL);
	const char *msg = strstr(buf, "\n\n");
	char *out = xstrdup(msg ? msg + 2 : "");
	repo_unuse_commit_buffer(repo, commit, buf);
	return out;
}

/* Write the index as a tree, requiring a clean (mergeable) index. */
static int stack_index_tree(struct repository *repo, struct object_id *out)
{
	char *idx_path = repo_git_path(repo, "index");
	int ret;
	repo_read_index(repo);
	ret = write_index_as_tree(out, repo->index, idx_path,
				  WRITE_TREE_SILENT, NULL);
	free(idx_path);
	return ret;
}

/* Update refs/heads/<branch> -> new, with an old-value guard. */
static int stack_update_branch(struct repository *repo, const char *branch,
			       const struct object_id *new,
			       const struct object_id *old, const char *op)
{
	struct strbuf ref = STRBUF_INIT, msg = STRBUF_INIT;
	int ret;
	strbuf_addf(&ref, "refs/heads/%s", branch);
	strbuf_addf(&msg, "stack(%s): %s", op, branch);
	ret = refs_update_ref(get_main_ref_store(repo), msg.buf, ref.buf, new,
			      old, 0, UPDATE_REFS_DIE_ON_ERR);
	strbuf_release(&ref);
	strbuf_release(&msg);
	return ret;
}

/*
 * Build the descendants-only scope for a member: the subtree rooted at idx with
 * idx itself excluded. Used by modify/squash after the member tip has already
 * been mutated in place.
 */
static char *stack_descendants_scope(struct change_set *cs, int idx)
{
	char *scope = xcalloc(cs->nr, sizeof(*scope));
	scope_mark_subtree(cs, idx, scope);
	scope[idx] = 0;
	return scope;
}

static int stack_modify(int argc, const char **argv, const char *prefix,
			struct repository *repo)
{
	int commit_new = 0;
	const char *message = NULL;
	struct option opts[] = {
		OPT_BOOL('c', "commit", &commit_new,
			 N_("add a new commit instead of amending HEAD")),
		OPT_STRING('m', "message", &message, N_("message"),
			   N_("commit message for --commit")),
		OPT_END(),
	};
	const char * const usage[] = {
		N_("git stack modify [-c] [-m <msg>]"),
		NULL,
	};
	char *branch = NULL, *msg = NULL;
	struct change_set cs;
	char *scope = NULL;
	struct commit *head_commit;
	struct object_id head_oid, tree_oid, new_commit;
	struct commit_list *parents = NULL;
	int ret = 0, idx, cs_ok = 0;

	argc = parse_options(argc, argv, prefix, opts, usage, 0);
	if (argc)
		usage_with_options(usage, opts);

	branch = stack_current_branch(repo);
	if (!branch)
		return error(_("HEAD is detached; check out a branch first"));
	if (stack_check_no_inflight(repo)) {
		ret = -1;
		goto out;
	}

	if (refs_read_ref(get_main_ref_store(repo), "HEAD", &head_oid)) {
		ret = error(_("could not resolve HEAD"));
		goto out;
	}
	head_commit = lookup_commit_reference(repo, &head_oid);
	if (!head_commit) {
		ret = error(_("could not parse HEAD"));
		goto out;
	}

	/* Build the change-set before mutating so old bases are captured. */
	if (stack_build(repo, branch, NULL, &cs)) {
		ret = -1;
		goto out;
	}
	cs_ok = 1;
	idx = change_set_index(&cs, branch);
	if (idx < 0) {
		ret = error(_("'%s' is not a member of the stack"), branch);
		goto out;
	}

	if (stack_index_tree(repo, &tree_oid)) {
		ret = error(_("failed to write tree from index"));
		goto out;
	}

	if (commit_new) {
		commit_list_insert(head_commit, &parents);
		msg = xstrdup(message ? message : "stack: modify");
	} else {
		/* Amend: reuse HEAD's parents and message. */
		struct commit_list *p;
		for (p = head_commit->parents; p; p = p->next)
			commit_list_insert(p->item, &parents);
		/* commit_list_insert reverses; rebuild in order. */
		free_commit_list(parents);
		parents = NULL;
		{
			struct commit_list **tail = &parents;
			for (p = head_commit->parents; p; p = p->next)
				tail = &commit_list_insert(p->item, tail)->next;
		}
		msg = message ? xstrdup(message)
			      : stack_commit_message(repo, head_commit);
	}

	if (commit_tree_extended(msg, strlen(msg), &tree_oid, parents,
				 &new_commit, NULL, NULL, NULL, NULL)) {
		ret = error(_("failed to create commit"));
		goto out;
	}

	if (stack_update_branch(repo, branch, &new_commit, &head_oid,
				"modify")) {
		ret = -1;
		goto out;
	}
	if (stack_switch_worktree(repo, branch)) {
		ret = -1;
		goto out;
	}

	/* Re-splice descendants onto the rebuilt tip. */
	oidcpy(&cs.members[idx].tip, &new_commit);
	scope = stack_descendants_scope(&cs, idx);
	ret = stack_splice_members(repo, &cs, scope, branch);

out:
	if (cs_ok)
		change_set_clear(&cs);
	free_commit_list(parents);
	free(scope);
	free(branch);
	free(msg);
	return ret;
}

static int stack_squash(int argc, const char **argv, const char *prefix,
			struct repository *repo)
{
	const char *message = NULL;
	struct option opts[] = {
		OPT_STRING('m', "message", &message, N_("message"),
			   N_("message for the squashed commit")),
		OPT_END(),
	};
	const char * const usage[] = {
		N_("git stack squash [-m <msg>]"),
		NULL,
	};
	char *branch = NULL, *msg = NULL;
	struct change_set cs;
	char *scope = NULL;
	struct commit *tip_commit, *base_commit;
	struct object_id tree_oid, new_commit;
	struct commit_list *parents = NULL;
	int ret = 0, idx, cs_ok = 0;

	argc = parse_options(argc, argv, prefix, opts, usage, 0);
	if (argc)
		usage_with_options(usage, opts);

	branch = stack_current_branch(repo);
	if (!branch)
		return error(_("HEAD is detached; check out a branch first"));
	if (stack_check_no_inflight(repo)) {
		ret = -1;
		goto out;
	}

	if (stack_build(repo, branch, NULL, &cs)) {
		ret = -1;
		goto out;
	}
	cs_ok = 1;
	idx = change_set_index(&cs, branch);
	if (idx < 0) {
		ret = error(_("'%s' is not a member of the stack"), branch);
		goto out;
	}

	tip_commit = lookup_commit_reference(repo, &cs.members[idx].tip);
	base_commit = lookup_commit_reference(repo, &cs.members[idx].branch_point);
	if (!tip_commit || !base_commit) {
		ret = error(_("could not parse branch commits"));
		goto out;
	}
	if (oideq(&cs.members[idx].tip, &cs.members[idx].branch_point)) {
		ret = error(_("'%s' has no commits to squash"), branch);
		goto out;
	}

	/* One commit carrying the branch tip's tree, parented on the base. */
	oidcpy(&tree_oid, get_commit_tree_oid(tip_commit));
	commit_list_insert(base_commit, &parents);
	msg = xstrdup(message ? message : stack_commit_message(repo, tip_commit));
	if (commit_tree_extended(msg, strlen(msg), &tree_oid, parents,
				 &new_commit, NULL, NULL, NULL, NULL)) {
		ret = error(_("failed to create commit"));
		goto out;
	}

	if (stack_update_branch(repo, branch, &new_commit, &cs.members[idx].tip,
				"squash")) {
		ret = -1;
		goto out;
	}
	if (stack_switch_worktree(repo, branch)) {
		ret = -1;
		goto out;
	}

	oidcpy(&cs.members[idx].tip, &new_commit);
	scope = stack_descendants_scope(&cs, idx);
	ret = stack_splice_members(repo, &cs, scope, branch);

out:
	if (cs_ok)
		change_set_clear(&cs);
	free_commit_list(parents);
	free(scope);
	free(branch);
	free(msg);
	return ret;
}

static int stack_fold(int argc, const char **argv, const char *prefix,
		      struct repository *repo)
{
	int keep = 0;
	struct option opts[] = {
		OPT_BOOL(0, "keep", &keep,
			 N_("keep the folded branch ref")),
		OPT_END(),
	};
	const char * const usage[] = {
		N_("git stack fold [--keep]"),
		NULL,
	};
	char *branch = NULL, *parent = NULL;
	struct change_set cs;
	char *scope = NULL;
	int ret = 0, idx, pidx, cs_ok = 0;

	argc = parse_options(argc, argv, prefix, opts, usage, 0);
	if (argc)
		usage_with_options(usage, opts);

	branch = stack_current_branch(repo);
	if (!branch)
		return error(_("HEAD is detached; check out a branch first"));
	if (stack_check_no_inflight(repo)) {
		ret = -1;
		goto out;
	}

	if (stack_build(repo, branch, NULL, &cs)) {
		ret = -1;
		goto out;
	}
	cs_ok = 1;
	idx = change_set_index(&cs, branch);
	if (idx < 0) {
		ret = error(_("'%s' is not a member of the stack"), branch);
		goto out;
	}
	pidx = cs.members[idx].parent;
	if (pidx == STACK_PARENT_TRUNK) {
		ret = error(_("cannot fold the root change into the trunk"));
		goto out;
	}
	parent = xstrdup(cs.members[pidx].name);

	/*
	 * Fold = advance the parent ref to this branch's tip (the parent
	 * already is this branch's base, so the branch is parent + its own
	 * commits in a line). Advance the parent ref, re-splice the folded
	 * branch's children onto the parent (which also reattaches HEAD to
	 * the parent), then drop the child. No early worktree switch: a reset
	 * while HEAD still names the branch we are mutating corrupts the
	 * cache-tree.
	 */
	if (stack_update_branch(repo, parent, &cs.members[idx].tip,
				&cs.members[pidx].tip, "fold")) {
		ret = -1;
		goto out;
	}

	/* Children of the folded branch re-splice onto the parent's new tip. */
	oidcpy(&cs.members[pidx].tip, &cs.members[idx].tip);
	scope = stack_descendants_scope(&cs, idx);
	if (stack_splice_members(repo, &cs, scope, parent)) {
		ret = -1;
		goto out;
	}

	if (!keep)
		ret = stack_delete_ref(repo, branch, "fold");

out:
	if (cs_ok)
		change_set_clear(&cs);
	free(scope);
	free(branch);
	free(parent);
	return ret;
}

static int stack_move(int argc, const char **argv, const char *prefix,
		      struct repository *repo)
{
	int only = 0;
	const char *to = NULL;
	struct option opts[] = {
		OPT_STRING(0, "to", &to, N_("branch"),
			   N_("new parent branch (or trunk)")),
		OPT_BOOL(0, "only", &only,
			 N_("move only this branch, leaving descendants")),
		OPT_END(),
	};
	const char * const usage[] = {
		N_("git stack move <branch> --to <new-parent> [--only]"),
		NULL,
	};
	char *entry = NULL;
	const char *branch;
	struct change_set cs;
	char *scope = NULL;
	int ret = 0, idx, np, cs_ok = 0;

	argc = parse_options(argc, argv, prefix, opts, usage, 0);
	if (argc != 1 || !to)
		usage_with_options(usage, opts);
	branch = argv[0];

	if (stack_check_no_inflight(repo))
		return -1;

	entry = stack_current_branch(repo);
	if (!entry)
		return error(_("HEAD is detached; check out a branch first"));

	if (stack_build(repo, branch, NULL, &cs)) {
		ret = -1;
		goto out;
	}
	cs_ok = 1;
	idx = change_set_index(&cs, branch);
	if (idx < 0) {
		ret = error(_("'%s' is not a member of the stack"), branch);
		goto out;
	}

	if (!strcmp(to, cs.trunk)) {
		np = STACK_PARENT_TRUNK;
	} else {
		np = change_set_index(&cs, to);
		if (np < 0) {
			ret = error(_("'%s' is not a member of the stack"), to);
			goto out;
		}
	}

	/* Refuse to reparent onto self or a descendant (would cycle). */
	if (np == idx) {
		ret = error(_("cannot move '%s' onto itself"), branch);
		goto out;
	}
	if (np != STACK_PARENT_TRUNK) {
		char *sub = xcalloc(cs.nr, sizeof(*sub));
		int bad;
		scope_mark_subtree(&cs, idx, sub);
		bad = sub[np];
		free(sub);
		if (bad) {
			ret = error(_("cannot move '%s' onto its own descendant '%s'"),
				    branch, to);
			goto out;
		}
	}

	/*
	 * Reparent in the change-set, then splice. branch_point still holds
	 * the merge-base with the OLD parent (the splice's old base), so
	 * stack_splice_members replays only the branch's own commits onto the
	 * new parent's live tip.
	 */
	cs.members[idx].parent = np;

	scope = xcalloc(cs.nr, sizeof(*scope));
	if (only)
		scope[idx] = 1;
	else
		scope_mark_subtree(&cs, idx, scope);

	ret = stack_splice_members(repo, &cs, scope, entry);

out:
	if (cs_ok)
		change_set_clear(&cs);
	free(scope);
	free(entry);
	return ret;
}

/* ------------------------------------------------------------------ */
/* Phase 7 — stack prune.                                             */
/* ------------------------------------------------------------------ */

static int stack_remote_has(struct repository *repo, const char *remote,
			    const char *branch)
{
	struct strbuf ref = STRBUF_INIT;
	struct object_id oid;
	int found;

	strbuf_addf(&ref, "refs/remotes/%s/%s", remote, branch);
	found = refs_read_ref(get_main_ref_store(repo), ref.buf, &oid) == 0;
	strbuf_release(&ref);
	return found;
}

static int stack_prune(int argc, const char **argv, const char *prefix,
		       struct repository *repo)
{
	int dry_run = 0;
	struct option opts[] = {
		OPT_BOOL(0, "dry-run", &dry_run,
			 N_("list what would be pruned without deleting")),
		OPT_END(),
	};
	const char * const usage[] = {
		N_("git stack prune <remote> [<branch>] [<trunk>] [--dry-run]"),
		NULL,
	};
	const char *remote, *branch_arg = NULL, *trunk_arg = NULL;
	char *branch = NULL, *current = NULL;
	struct change_set cs;
	struct strbuf err = STRBUF_INIT;
	struct ref_transaction *tx = NULL;
	int ret = 0, cs_ok = 0, deletions = 0;
	size_t i;

	argc = parse_options(argc, argv, prefix, opts, usage, 0);
	if (argc < 1)
		usage_with_options(usage, opts);
	remote = argv[0];
	if (argc >= 2)
		branch_arg = argv[1];
	if (argc >= 3)
		trunk_arg = argv[2];
	if (argc > 3)
		usage_with_options(usage, opts);

	branch = stack_entry_branch(repo, branch_arg);
	if (!branch) {
		ret = error(_("HEAD is detached; check out a branch first"));
		goto out;
	}
	current = stack_current_branch(repo);

	if (stack_build(repo, branch, trunk_arg, &cs)) {
		ret = -1;
		goto out;
	}
	cs_ok = 1;

	if (!dry_run) {
		tx = ref_store_transaction_begin(get_main_ref_store(repo), 0,
						 &err);
		if (!tx) {
			ret = error("%s", err.buf);
			goto out;
		}
	}

	for (i = 0; i < cs.nr; i++) {
		const char *name = cs.members[i].name;
		struct strbuf ref = STRBUF_INIT, msg = STRBUF_INIT;

		if (stack_remote_has(repo, remote, name))
			continue;
		if (current && !strcmp(current, name)) {
			warning(_("'%s' is checked out; keeping it"), name);
			continue;
		}
		if (dry_run) {
			printf("%s\n", name);
			continue;
		}
		strbuf_addf(&ref, "refs/heads/%s", name);
		strbuf_addf(&msg, "stack(prune): %s", name);
		if (ref_transaction_delete(tx, ref.buf, NULL, NULL, 0, msg.buf,
					   &err)) {
			strbuf_release(&ref);
			strbuf_release(&msg);
			ret = error("%s", err.buf);
			goto out;
		}
		deletions++;
		strbuf_release(&ref);
		strbuf_release(&msg);
	}

	if (!dry_run && deletions && ref_transaction_commit(tx, &err))
		ret = error("%s", err.buf);

out:
	if (tx)
		ref_transaction_free(tx);
	if (cs_ok)
		change_set_clear(&cs);
	free(branch);
	free(current);
	strbuf_release(&err);
	return ret;
}

/* ------------------------------------------------------------------ */
/* Stubs for commands implemented in later phases.                    */
/* ------------------------------------------------------------------ */

static int stack_pending(const char *name)
{
	return error(_("git stack %s: reimplementation pending"), name);
}

#define STACK_STUB(fn, label)                                              \
	static int fn(int argc UNUSED, const char **argv UNUSED,           \
		      const char *prefix UNUSED,                           \
		      struct repository *repo UNUSED)                      \
	{                                                                  \
		return stack_pending(label);                               \
	}

STACK_STUB(stack_split, "split")
STACK_STUB(stack_reorder, "reorder")
STACK_STUB(stack_absorb, "absorb")
STACK_STUB(stack_continue, "continue")
STACK_STUB(stack_abort, "abort")
STACK_STUB(stack_undo, "undo")

int cmd_stack(int argc,
	      const char **argv,
	      const char *prefix,
	      struct repository *repo)
{
	parse_opt_subcommand_fn *fn = NULL;
	struct option builtin_stack_options[] = {
		OPT_SUBCOMMAND("show", &fn, stack_show),
		OPT_SUBCOMMAND("rebase", &fn, stack_rebase),
		OPT_SUBCOMMAND("prune", &fn, stack_prune),
		OPT_SUBCOMMAND("create", &fn, stack_create),
		OPT_SUBCOMMAND("delete", &fn, stack_delete),
		OPT_SUBCOMMAND("pop", &fn, stack_pop),
		OPT_SUBCOMMAND("rename", &fn, stack_rename),
		OPT_SUBCOMMAND("modify", &fn, stack_modify),
		OPT_SUBCOMMAND("squash", &fn, stack_squash),
		OPT_SUBCOMMAND("fold", &fn, stack_fold),
		OPT_SUBCOMMAND("split", &fn, stack_split),
		OPT_SUBCOMMAND("move", &fn, stack_move),
		OPT_SUBCOMMAND("reorder", &fn, stack_reorder),
		OPT_SUBCOMMAND("absorb", &fn, stack_absorb),
		OPT_SUBCOMMAND("continue", &fn, stack_continue),
		OPT_SUBCOMMAND("abort", &fn, stack_abort),
		OPT_SUBCOMMAND("undo", &fn, stack_undo),
		OPT_END(),
	};

	argc = parse_options(argc, argv, prefix,
			     builtin_stack_options,
			     builtin_stack_usage, 0);

	return fn(argc, argv, prefix, repo);
}
