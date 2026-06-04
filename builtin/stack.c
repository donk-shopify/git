#define USE_THE_REPOSITORY_VARIABLE
#define DISABLE_SIGN_COMPARE_WARNINGS

#include "builtin.h"
#include "commit-reach.h"
#include "commit.h"
#include "config.h"
#include "gettext.h"
#include "hash.h"
#include "hex.h"
#include "object-name.h"
#include "parse-options.h"
#include "refs.h"
#include "repository.h"
#include "strbuf.h"
#include "string-list.h"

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

STACK_STUB(stack_rebase, "rebase")
STACK_STUB(stack_prune, "prune")
STACK_STUB(stack_create, "create")
STACK_STUB(stack_delete, "delete")
STACK_STUB(stack_pop, "pop")
STACK_STUB(stack_rename, "rename")
STACK_STUB(stack_modify, "modify")
STACK_STUB(stack_squash, "squash")
STACK_STUB(stack_fold, "fold")
STACK_STUB(stack_split, "split")
STACK_STUB(stack_move, "move")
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
