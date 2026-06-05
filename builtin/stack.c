#define USE_THE_REPOSITORY_VARIABLE
#define DISABLE_SIGN_COMPARE_WARNINGS

#include "builtin.h"
#include "abspath.h"
#include "advice.h"
#include "cache-tree.h"
#include "commit-reach.h"
#include "read-cache-ll.h"
#include "commit.h"
#include "config.h"
#include "diff.h"
#include "diffcore.h"
#include "dir.h"
#include "gettext.h"
#include "hash.h"
#include "hex.h"
#include "merge-ort.h"
#include "branch.h"
#include "object-name.h"
#include "parse-options.h"
#include "path.h"
#include "pathspec.h"
#include "read-cache.h"
#include "refs.h"
#include "repository.h"
#include "reset.h"
#include "revision.h"
#include "sequencer.h"
#include "strbuf.h"
#include "string-list.h"
#include "strmap.h"
#include "strvec.h"
#include "tree.h"
#include "tree-walk.h"
#include "wt-status.h"
#include <dirent.h>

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
/* Phase 8 — the optional, non-authoritative on-disk cache.           */
/*                                                                    */
/* A pure performance aid: it lets a command answer parent/children/  */
/* branch-point queries without re-running the ancestry/merge-base    */
/* derivation (Phases 2-3, the costly part the research flagged as     */
/* "looked like a hang"). Correctness ALWAYS comes from topology — a    */
/* missing, stale, or corrupt cache only triggers a full rescan, never */
/* a wrong answer. It lives under <GIT_COMMON_DIR>/stacks/ (outside the */
/* transferable ref/object graph, so C1/C2 hold) and is safe to delete */
/* at any time.                                                       */
/*                                                                    */
/* One binary record per stack, keyed by the root-change tip OID, so a */
/* rebase that rewrites the root produces a new filename and orphans   */
/* the old record (which a later scan prunes).                        */
/* ------------------------------------------------------------------ */

#define STACK_CACHE_SUBDIR "stacks"
#define STACK_CACHE_MAGIC "STKC"
#define STACK_CACHE_VERSION 2

static void stack_cache_trace(const char *what, const char *detail)
{
	if (!getenv("GIT_STACK_TRACE_CACHE"))
		return;
	if (detail)
		fprintf(stderr, "stack-cache: %s (%s)\n", what, detail);
	else
		fprintf(stderr, "stack-cache: %s\n", what);
}

static char *stack_cache_dir(struct repository *repo)
{
	return repo_common_path(repo, STACK_CACHE_SUBDIR);
}

static char *stack_cache_path(struct repository *repo,
			      const struct object_id *root)
{
	return repo_common_path(repo, STACK_CACHE_SUBDIR "/%s",
				oid_to_hex(root));
}

/*
 * Coarse change signal: the count of local branch refs (names only, no object
 * access). It moves whenever a branch is added or deleted ANYWHERE, which is
 * the one mutation the per-member tip confirm below cannot detect. Iterating
 * ref names is the cheap part of the derive; the expensive part the cache
 * elides is the per-candidate merge-base/ancestry walk.
 */
static int stack_count_branches_cb(const struct reference *ref UNUSED,
				   void *cb_data)
{
	(*(uint32_t *)cb_data)++;
	return 0;
}

static uint32_t stack_branch_count(struct repository *repo)
{
	uint32_t n = 0;
	refs_for_each_branch_ref(get_main_ref_store(repo),
				 stack_count_branches_cb, &n);
	return n;
}

/* Serialise/parse little-endian-independent scalars via raw memcpy. The cache
 * is local and non-portable; a foreign-endian read simply misparses and falls
 * back to a rescan, which is safe. */
static void stack_put_u32(struct strbuf *buf, uint32_t v)
{
	strbuf_add(buf, &v, sizeof(v));
}

static int stack_get_u32(const char **p, const char *end, uint32_t *out)
{
	if (*p + sizeof(*out) > end)
		return -1;
	memcpy(out, *p, sizeof(*out));
	*p += sizeof(*out);
	return 0;
}

static void stack_put_oid(struct strbuf *buf, const struct object_id *oid,
			  size_t rawsz)
{
	strbuf_add(buf, oid->hash, rawsz);
}

static int stack_get_oid(const char **p, const char *end,
			 struct object_id *oid, size_t rawsz,
			 int algo)
{
	if (*p + rawsz > end)
		return -1;
	oidread(oid, (const unsigned char *)*p, &hash_algos[algo]);
	*p += rawsz;
	return 0;
}

static void stack_put_str(struct strbuf *buf, const char *s)
{
	stack_put_u32(buf, (uint32_t)strlen(s));
	strbuf_addstr(buf, s);
}

static int stack_get_str(const char **p, const char *end, char **out)
{
	uint32_t len;
	if (stack_get_u32(p, end, &len))
		return -1;
	if (*p + len > end)
		return -1;
	*out = xmemdupz(*p, len);
	*p += len;
	return 0;
}

/*
 * Write a record for `cs` under stacks/<root-OID>. Best-effort: any failure is
 * silently ignored (the cache is non-authoritative). Skips stacks with no
 * resolved root.
 */
static void stack_cache_write(struct repository *repo, const struct change_set *cs)
{
	size_t rawsz = repo->hash_algo->rawsz;
	int algo = hash_algo_by_ptr(repo->hash_algo);
	struct strbuf buf = STRBUF_INIT;
	char *dir, *path;
	size_t i;

	if (cs->root < 0)
		return;

	dir = stack_cache_dir(repo);
	if (!is_directory(dir) && safe_create_dir_in_gitdir(repo, dir)) {
		free(dir);
		return;
	}
	free(dir);

	strbuf_add(&buf, STACK_CACHE_MAGIC, 4);
	stack_put_u32(&buf, STACK_CACHE_VERSION);
	stack_put_u32(&buf, (uint32_t)algo);
	stack_put_u32(&buf, stack_branch_count(repo));
	stack_put_oid(&buf, &cs->fork, rawsz);
	stack_put_oid(&buf, &cs->members[cs->root].tip, rawsz);
	stack_put_oid(&buf, &cs->trunk_tip, rawsz);
	stack_put_str(&buf, cs->trunk);
	stack_put_u32(&buf, (uint32_t)cs->nr);
	stack_put_u32(&buf, (uint32_t)cs->root);
	for (i = 0; i < cs->nr; i++) {
		const struct stack_member *m = &cs->members[i];
		stack_put_oid(&buf, &m->tip, rawsz);
		stack_put_u32(&buf, (uint32_t)m->parent); /* -1 == trunk */
		stack_put_oid(&buf, &m->branch_point, rawsz);
		stack_put_str(&buf, m->name);
	}

	path = stack_cache_path(repo, &cs->members[cs->root].tip);
	write_file_buf(path, buf.buf, buf.len);
	free(path);
	strbuf_release(&buf);
}

/*
 * Parse a record file into `cs` (without yet validating against current refs).
 * Returns 0 on a well-formed record, -1 on corruption/short read.
 */
static int stack_cache_parse(struct repository *repo, const char *path,
			     struct change_set *cs, uint32_t *branch_count)
{
	struct strbuf buf = STRBUF_INIT;
	const char *p, *end;
	uint32_t version, algo, nr, root, i;
	char *trunk = NULL;
	size_t rawsz;
	int ret = 0;

	change_set_init(cs, repo);

	if (strbuf_read_file(&buf, path, 0) < 0)
		return -1;
	p = buf.buf;
	end = buf.buf + buf.len;

	if (buf.len < 4 || memcmp(p, STACK_CACHE_MAGIC, 4)) {
		ret = -1;
		goto out;
	}
	p += 4;
	if (stack_get_u32(&p, end, &version) || version != STACK_CACHE_VERSION ||
	    stack_get_u32(&p, end, &algo) ||
	    algo != (uint32_t)hash_algo_by_ptr(repo->hash_algo) ||
	    stack_get_u32(&p, end, branch_count)) {
		ret = -1;
		goto out;
	}
	rawsz = repo->hash_algo->rawsz;
	{
		struct object_id root_oid;
		if (stack_get_oid(&p, end, &cs->fork, rawsz, algo) ||
		    stack_get_oid(&p, end, &root_oid, rawsz, algo) ||
		    stack_get_oid(&p, end, &cs->trunk_tip, rawsz, algo) ||
		    stack_get_str(&p, end, &trunk) ||
		    stack_get_u32(&p, end, &nr) ||
		    stack_get_u32(&p, end, &root)) {
			ret = -1;
			goto out;
		}
	}
	cs->trunk = trunk;
	trunk = NULL;
	cs->root = (int)root;

	for (i = 0; i < nr; i++) {
		struct stack_member *m;
		uint32_t parent;
		char *name = NULL;
		struct object_id tip, bp;
		if (stack_get_oid(&p, end, &tip, rawsz, algo) ||
		    stack_get_u32(&p, end, &parent) ||
		    stack_get_oid(&p, end, &bp, rawsz, algo) ||
		    stack_get_str(&p, end, &name)) {
			ret = -1;
			goto out;
		}
		ALLOC_GROW(cs->members, cs->nr + 1, cs->alloc);
		m = &cs->members[cs->nr];
		memset(m, 0, sizeof(*m));
		m->name = name;
		oidcpy(&m->tip, &tip);
		m->parent = (int)parent; /* (uint32_t)-1 round-trips to -1 */
		oidcpy(&m->branch_point, &bp);
		cs->nr++;
	}
	if (cs->root < 0 || (size_t)cs->root >= cs->nr) {
		ret = -1;
		goto out;
	}
out:
	free(trunk);
	strbuf_release(&buf);
	if (ret)
		change_set_clear(cs);
	return ret;
}

/*
 * Confirm a parsed record still matches the repository, using only cheap ref
 * reads (no ancestry, no merge-base). Returns 1 if the cache is trustworthy.
 *
 * Correctness argument: the branch count detects any add/delete of a branch
 * anywhere; the per-member tip confirm detects any member tip move or member
 * deletion; the trunk tip confirm detects a trunk move (which could shift
 * FORK). With the count and all tips unchanged, the membership and shape of
 * the change-set cannot have changed, so the cached edges are exact.
 */
static int stack_cache_valid(struct repository *repo, const struct change_set *cs,
			     uint32_t cached_count)
{
	struct object_id oid;
	size_t i;

	if (stack_branch_count(repo) != cached_count)
		return 0;
	if (stack_read_branch_tip(repo, cs->trunk, &oid) ||
	    !oideq(&oid, &cs->trunk_tip))
		return 0;
	for (i = 0; i < cs->nr; i++) {
		if (stack_read_branch_tip(repo, cs->members[i].name, &oid))
			return 0;
		if (!oideq(&oid, &cs->members[i].tip))
			return 0;
	}
	return 1;
}

/* Fill in the parsed/derived bookkeeping a fresh change_set carries (commit
 * pointers and branch ages) that the on-disk record omits. */
static int stack_cache_hydrate(struct repository *repo, struct change_set *cs)
{
	size_t i;
	cs->trunk_commit = lookup_commit_reference(repo, &cs->trunk_tip);
	if (!cs->trunk_commit)
		return -1;
	for (i = 0; i < cs->nr; i++) {
		cs->members[i].commit =
			lookup_commit_reference(repo, &cs->members[i].tip);
		if (!cs->members[i].commit)
			return -1;
		cs->members[i].age =
			stack_branch_age(repo, cs->members[i].name);
	}
	return 0;
}

/*
 * Try to answer `branch`/`trunk_arg` from the cache. Scans the small stacks/
 * directory for a record that (a) was built for the same trunk and (b) lists
 * `branch` as a member, then validates it cheaply. On a validated hit fills
 * *cs and returns 0; otherwise returns -1 and leaves *cs untouched. Records
 * that are corrupt or fully stale are pruned opportunistically.
 */
static int stack_cache_try_load(struct repository *repo, const char *branch,
				const char *trunk_arg, struct change_set *cs)
{
	struct strbuf trunk = STRBUF_INIT;
	char *dir = stack_cache_dir(repo);
	DIR *d = opendir(dir);
	struct dirent *de;
	int found = 0;

	if (!d)
		goto out;
	if (stack_resolve_trunk(repo, trunk_arg, &trunk))
		goto out;

	while (!found && (de = readdir_skip_dot_and_dotdot(d))) {
		struct change_set cand;
		uint32_t cached_count;
		char *path = repo_common_path(repo, STACK_CACHE_SUBDIR "/%s",
					      de->d_name);

		struct object_id root_now;

		if (stack_cache_parse(repo, path, &cand, &cached_count)) {
			unlink(path); /* corrupt: prune */
			free(path);
			continue;
		}
		/*
		 * The filename is the root change's tip OID. If that branch no
		 * longer points there the record is definitively superseded (a
		 * rewrite of the root produced a new key); prune the orphan so
		 * the directory cannot grow without bound. A record whose root
		 * is unchanged but whose other members moved is left for the
		 * validity check, then simply overwritten under the same key.
		 */
		if (stack_read_branch_tip(repo, cand.members[cand.root].name,
					  &root_now) ||
		    !oideq(&root_now, &cand.members[cand.root].tip)) {
			unlink(path);
			change_set_clear(&cand);
			free(path);
			continue;
		}
		if (strcmp(cand.trunk, trunk.buf) ||
		    change_set_index(&cand, branch) < 0) {
			change_set_clear(&cand);
			free(path);
			continue;
		}
		if (!stack_cache_valid(repo, &cand, cached_count)) {
			change_set_clear(&cand);
			free(path);
			continue;
		}
		if (stack_cache_hydrate(repo, &cand)) {
			change_set_clear(&cand);
			free(path);
			continue;
		}
		*cs = cand;
		found = 1;
		free(path);
	}
	closedir(d);
out:
	strbuf_release(&trunk);
	free(dir);
	return found ? 0 : -1;
}

/*
 * Read-path entry point: answer from the cache when possible, otherwise derive
 * the change-set from topology (Phases 1-4) and warm the cache. Behaves
 * identically to stack_build() in every observable way; the cache only changes
 * how the answer is obtained, never the answer (Phase 8 invariant).
 */
static int stack_build_cached(struct repository *repo, const char *branch,
			      const char *trunk_arg, struct change_set *cs)
{
	int ret;

	if (!stack_cache_try_load(repo, branch, trunk_arg, cs)) {
		stack_cache_trace("hit", branch);
		return 0;
	}
	stack_cache_trace("miss", branch);
	ret = stack_build(repo, branch, trunk_arg, cs);
	if (!ret)
		stack_cache_write(repo, cs);
	return ret;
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

	if (stack_build_cached(repo, branch, trunk_arg, &cs)) {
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
/* stage1 — durable stack-rebase plan (operation state, not a stack    */
/* schema; C8). It lives beside git's native rebase state under         */
/* $GIT_DIR/stack-rebase/, is deleted on completion/abort, and is never */
/* pushed. Deleting it merely aborts the in-flight operation.           */
/* ------------------------------------------------------------------ */

#define STACK_PLAN_SUBDIR "stack-rebase"

/* One splice the plan intends to perform (parents before children). */
struct stack_plan_step {
	char *branch;			/* member being rebuilt */
	char *parent;			/* parent branch, or NULL for trunk */
	struct object_id old_base;	/* merge-base(branch, parent), pre-op */
	struct object_id leaf_tip;	/* branch tip to replay, pre-op */
	int done;			/* per-branch tx already committed */
};

/* A branch the operation will move, recorded so `abort` can restore it. */
struct stack_pre_image {
	char *branch;
	struct object_id oid;
};

struct stack_plan {
	char *op;			/* reflog/op label, e.g. "rebase" */
	char *trunk;			/* short trunk name */
	struct object_id trunk_tip;	/* trunk tip at plan-build time */
	char *reattach;			/* branch to reattach HEAD to, or NULL */
	int cursor;			/* next step index to attempt */
	struct stack_plan_step *steps;
	size_t step_nr, step_alloc;
	struct stack_pre_image *pre;
	size_t pre_nr, pre_alloc;
	char **fin_delete;		/* branches to delete after all steps */
	size_t fin_nr, fin_alloc;
};

static void stack_plan_init(struct stack_plan *p)
{
	memset(p, 0, sizeof(*p));
}

static void stack_plan_clear(struct stack_plan *p)
{
	size_t i;
	free(p->op);
	free(p->trunk);
	free(p->reattach);
	for (i = 0; i < p->step_nr; i++) {
		free(p->steps[i].branch);
		free(p->steps[i].parent);
	}
	free(p->steps);
	for (i = 0; i < p->pre_nr; i++)
		free(p->pre[i].branch);
	free(p->pre);
	for (i = 0; i < p->fin_nr; i++)
		free(p->fin_delete[i]);
	free(p->fin_delete);
	memset(p, 0, sizeof(*p));
}

static char *stack_plan_dir(struct repository *repo)
{
	return repo_git_path(repo, STACK_PLAN_SUBDIR);
}

static char *stack_plan_path(struct repository *repo)
{
	return repo_git_path(repo, STACK_PLAN_SUBDIR "/plan");
}

static int stack_plan_exists(struct repository *repo)
{
	char *path = stack_plan_path(repo);
	int e = file_exists(path);
	free(path);
	return e;
}

static void stack_plan_remove(struct repository *repo)
{
	char *dir = stack_plan_dir(repo);
	struct strbuf sb = STRBUF_INIT;
	strbuf_addstr(&sb, dir);
	remove_dir_recursively(&sb, 0);
	strbuf_release(&sb);
	free(dir);
}

static void stack_plan_add_pre(struct stack_plan *p, const char *branch,
			       const struct object_id *oid)
{
	ALLOC_GROW(p->pre, p->pre_nr + 1, p->pre_alloc);
	p->pre[p->pre_nr].branch = xstrdup(branch);
	oidcpy(&p->pre[p->pre_nr].oid, oid);
	p->pre_nr++;
}

static int stack_plan_write(struct repository *repo, const struct stack_plan *p)
{
	char *dir = stack_plan_dir(repo);
	char *path = stack_plan_path(repo);
	struct strbuf buf = STRBUF_INIT;
	size_t i;
	int ret = 0;

	if (!is_directory(dir) && safe_create_dir_in_gitdir(repo, dir)) {
		ret = error_errno(_("could not create %s"), dir);
		goto out;
	}
	strbuf_addf(&buf, "op %s\n", p->op);
	strbuf_addf(&buf, "trunk %s %s\n", p->trunk, oid_to_hex(&p->trunk_tip));
	strbuf_addf(&buf, "reattach %s\n", p->reattach ? p->reattach : "-");
	strbuf_addf(&buf, "cursor %d\n", p->cursor);
	for (i = 0; i < p->pre_nr; i++)
		strbuf_addf(&buf, "pre %s %s\n", p->pre[i].branch,
			    oid_to_hex(&p->pre[i].oid));
	for (i = 0; i < p->step_nr; i++) {
		const struct stack_plan_step *s = &p->steps[i];
		strbuf_addf(&buf, "step %s %s %s %s %d\n", s->branch,
			    s->parent ? s->parent : "-",
			    oid_to_hex(&s->old_base), oid_to_hex(&s->leaf_tip),
			    s->done);
	}
	for (i = 0; i < p->fin_nr; i++)
		strbuf_addf(&buf, "final-delete %s\n", p->fin_delete[i]);
	write_file_buf(path, buf.buf, buf.len);
out:
	strbuf_release(&buf);
	free(dir);
	free(path);
	return ret;
}

/* Parse "<branch> <parent> <oid> <oid> <int>" of a step line. */
static int stack_plan_parse_step(struct stack_plan *p, char *line)
{
	struct string_list f = STRING_LIST_INIT_NODUP;
	struct stack_plan_step *s;
	int ret = 0;

	string_list_split_in_place(&f, line, " ", -1);
	if (f.nr != 5) {
		ret = error(_("corrupt stack plan: bad step"));
		goto out;
	}
	ALLOC_GROW(p->steps, p->step_nr + 1, p->step_alloc);
	s = &p->steps[p->step_nr];
	memset(s, 0, sizeof(*s));
	s->branch = xstrdup(f.items[0].string);
	s->parent = strcmp(f.items[1].string, "-")
		? xstrdup(f.items[1].string) : NULL;
	if (get_oid_hex(f.items[2].string, &s->old_base) ||
	    get_oid_hex(f.items[3].string, &s->leaf_tip)) {
		free(s->branch);
		free(s->parent);
		ret = error(_("corrupt stack plan: bad oid"));
		goto out;
	}
	s->done = atoi(f.items[4].string);
	p->step_nr++;
out:
	string_list_clear(&f, 0);
	return ret;
}

static int stack_plan_read(struct repository *repo, struct stack_plan *p)
{
	char *path = stack_plan_path(repo);
	struct strbuf buf = STRBUF_INIT;
	char *cursor, *line;
	int ret = 0;

	stack_plan_init(p);
	if (strbuf_read_file(&buf, path, 0) < 0) {
		ret = -1;
		goto out;
	}

	cursor = buf.buf;
	while ((line = cursor) && *line) {
		char *nl = strchr(line, '\n');
		char *rest;
		if (nl) {
			*nl = '\0';
			cursor = nl + 1;
		} else {
			cursor = line + strlen(line);
		}
		if (!*line)
			continue;
		if (skip_prefix(line, "op ", &rest)) {
			free(p->op);
			p->op = xstrdup(rest);
		} else if (skip_prefix(line, "trunk ", &rest)) {
			struct string_list tf = STRING_LIST_INIT_NODUP;
			string_list_split_in_place(&tf, rest, " ", -1);
			if (tf.nr != 2 ||
			    get_oid_hex(tf.items[1].string, &p->trunk_tip)) {
				string_list_clear(&tf, 0);
				ret = error(_("corrupt stack plan: trunk"));
				goto out;
			}
			free(p->trunk);
			p->trunk = xstrdup(tf.items[0].string);
			string_list_clear(&tf, 0);
		} else if (skip_prefix(line, "reattach ", &rest)) {
			free(p->reattach);
			p->reattach = strcmp(rest, "-") ? xstrdup(rest) : NULL;
		} else if (skip_prefix(line, "cursor ", &rest)) {
			p->cursor = atoi(rest);
		} else if (skip_prefix(line, "pre ", &rest)) {
			struct string_list pf = STRING_LIST_INIT_NODUP;
			struct object_id o;
			string_list_split_in_place(&pf, rest, " ", -1);
			if (pf.nr != 2 ||
			    get_oid_hex(pf.items[1].string, &o)) {
				string_list_clear(&pf, 0);
				ret = error(_("corrupt stack plan: pre"));
				goto out;
			}
			stack_plan_add_pre(p, pf.items[0].string, &o);
			string_list_clear(&pf, 0);
		} else if (skip_prefix(line, "step ", &rest)) {
			if (stack_plan_parse_step(p, rest)) {
				ret = -1;
				goto out;
			}
		} else if (skip_prefix(line, "final-delete ", &rest)) {
			ALLOC_GROW(p->fin_delete, p->fin_nr + 1, p->fin_alloc);
			p->fin_delete[p->fin_nr++] = xstrdup(rest);
		}
	}
	if (!p->op) {
		ret = error(_("corrupt stack plan: missing op"));
		goto out;
	}
out:
	strbuf_release(&buf);
	free(path);
	if (ret && p->op)
		stack_plan_clear(p);
	return ret;
}

/* ------------------------------------------------------------------ */
/* Phase 3 — splice engine and stack rebase.                          */
/* ------------------------------------------------------------------ */

static int stack_delete_ref(struct repository *repo, const char *branch,
			    const char *op);

/* Refuse to run while a native git operation is mid-flight (C7). */
static int stack_check_no_inflight(struct repository *repo)
{
	struct wt_status_state state = { 0 };
	int inflight = 0;
	const char *kind = NULL;

	if (stack_plan_exists(repo))
		return error(_("a stack operation is in progress; run "
			       "'git stack continue' or 'git stack abort'"));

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
				      const struct object_id *leaf,
				      int autosquash, int update_refs,
				      const char *head_name,
				      const char *op)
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
	replay.reflog_action = xstrfmt("stack(%s)", op);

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
	 * For the per-branch splice (head_name == NULL) the caller is the sole
	 * authority for advancing refs/heads/<branch>; HEAD is left detached at
	 * the rebuilt tip and the caller commits the per-branch ref move (C7).
	 * absorb passes a head_name so the sequencer updates the current branch
	 * itself (the current branch is excluded from --update-refs) while
	 * update_refs moves the leg's ancestor branches.
	 */
	if (write_basic_state(&replay, head_name, onto, leaf)) {
		ret = error(_("could not write rebase state"));
		goto out;
	}

	/*
	 * Object flags (SEEN/UNINTERESTING) persist on in-memory commits
	 * across revision walks in this process. A previous splice in the
	 * same command would otherwise mask commits this walk needs, making
	 * sequencer_make_script emit an empty todo and silently drop picks.
	 */
	clear_object_flags(repo, ALL_REV_FLAGS);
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
				      autosquash, update_refs,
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
			    struct object_id *new_tip_out, const char *op)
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
	strbuf_addf(&msg, "stack(%s): %s", op, branch);

	/*
	 * Coincident branch (no commits of its own): there is nothing to
	 * replay, so simply replant the ref on the new parent tip.
	 */
	if (oideq(old_base, leaf_tip)) {
		oidcpy(&newtip, onto_oid);
	} else {
		ret = stack_run_splice_sequencer(repo, onto, onto_name,
						 old_base, leaf_tip,
						 0, 0, NULL, op);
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
 * Fast in-core mergeability pre-check (C8, stage1 item 4): predict whether
 * replaying <old_base>..<leaf_tip> onto <onto> applies cleanly, without
 * touching the index or worktree. Returns 1 (clean), 0 (conflict), or <0
 * (error). This is a hint only; correctness comes from the actual replay.
 */
static int stack_precheck_clean(struct repository *repo, struct commit *onto,
				const struct object_id *old_base,
				const struct object_id *leaf_tip)
{
	struct merge_options o;
	struct merge_result res;
	struct commit *base_c, *leaf_c;
	struct tree *base_t, *side1_t, *side2_t;
	int clean;

	base_c = lookup_commit_reference(repo, old_base);
	leaf_c = lookup_commit_reference(repo, leaf_tip);
	if (!base_c || !leaf_c)
		return -1;
	base_t = repo_get_commit_tree(repo, base_c);
	side1_t = repo_get_commit_tree(repo, onto);
	side2_t = repo_get_commit_tree(repo, leaf_c);
	if (!base_t || !side1_t || !side2_t)
		return -1;

	init_basic_merge_options(&o, repo);
	o.mergeability_only = 1;
	o.ancestor = "old-base";
	o.branch1 = "parent";
	o.branch2 = "branch";
	memset(&res, 0, sizeof(res));
	merge_incore_nonrecursive(&o, base_t, side1_t, side2_t, &res);
	clean = res.clean;
	merge_finalize(&o, &res);
	return clean;
}

/*
 * Resolve a step's "onto" commit: the trunk tip for a root step, otherwise the
 * LIVE parent ref (a parent's per-branch transaction commits before its
 * children are attempted, so by the time a child runs its parent already
 * points at the rebuilt tip; the plan carries no computed new-tip).
 */
static int stack_step_onto(struct repository *repo, const struct stack_plan *p,
			   const struct stack_plan_step *s,
			   struct object_id *onto_oid, const char **onto_name)
{
	if (!s->parent) {
		oidcpy(onto_oid, &p->trunk_tip);
		*onto_name = p->trunk;
		return 0;
	}
	if (stack_read_branch_tip(repo, s->parent, onto_oid))
		return error(_("could not read parent '%s'"), s->parent);
	*onto_name = s->parent;
	return 0;
}

/*
 * Walk the persisted plan from its cursor, splicing each remaining step in its
 * own per-branch transaction (C7). On a replay conflict the plan is persisted
 * with the cursor parked at the conflicted step and SPLICE_CONFLICT is
 * returned, with native rebase state left in place for `git stack continue`.
 * On completion the finalize deletes run, HEAD is reattached, and the plan is
 * removed. Returns SPLICE_OK, SPLICE_CONFLICT, or <0 on error.
 */
static int stack_run_plan(struct repository *repo, struct stack_plan *p)
{
	const char *trace = getenv("GIT_STACK_TRACE_PRECHECK");
	size_t i;

	for (i = p->cursor; i < p->step_nr; i++) {
		struct stack_plan_step *s = &p->steps[i];
		struct object_id onto_oid, newtip;
		const char *onto_name;
		struct commit *onto;
		int ret;

		if (s->done)
			continue;
		if (stack_step_onto(repo, p, s, &onto_oid, &onto_name))
			return -1;
		onto = lookup_commit_reference(repo, &onto_oid);
		if (!onto)
			return error(_("could not parse parent commit of '%s'"),
				     s->branch);

		/*
		 * Mergeability pre-check before each real replay (C8 item 4):
		 * a fast in-core ORT merge predicts clean vs. conflicting.
		 * It is a hint only — correctness comes from the actual
		 * replay below — so it is skipped for trivial fast-paths (an
		 * already-based or coincident branch never replays).
		 */
		if (!oideq(&s->old_base, &onto->object.oid) &&
		    !oideq(&s->old_base, &s->leaf_tip)) {
			int c = stack_precheck_clean(repo, onto, &s->old_base,
						     &s->leaf_tip);
			if (trace)
				fprintf(stderr,
					"stack: precheck '%s' onto '%s': %s\n",
					s->branch, onto_name,
					c > 0 ? "clean" :
					c == 0 ? "conflict" : "error");
		}

		ret = stack_splice_one(repo, s->branch, onto, onto_name,
				       &s->old_base, &s->leaf_tip, &newtip,
				       p->op);
		if (ret == SPLICE_CONFLICT) {
			p->cursor = i;
			if (stack_plan_write(repo, p))
				return -1;
			error(_("rebase of '%s' hit a conflict"), s->branch);
			advise(_("resolve the conflict and run 'git stack "
				 "continue', or 'git stack abort' to undo"));
			return SPLICE_CONFLICT;
		} else if (ret) {
			return -1;
		}
		s->done = 1;
		p->cursor = i + 1;
		if (stack_plan_write(repo, p))
			return -1;
	}

	/*
	 * All splices landed. Reattach HEAD first (the finalize deletes may
	 * target the branch HEAD was on, e.g. fold's folded child), then run
	 * the finalize deletes, then drop the plan.
	 */
	if (p->reattach && stack_switch_worktree(repo, p->reattach))
		return -1;
	for (i = 0; i < p->fin_nr; i++) {
		if (stack_delete_ref(repo, p->fin_delete[i], p->op))
			return -1;
	}
	stack_plan_remove(repo);
	return SPLICE_OK;
}

/* Options controlling a plan-backed splice run. */
struct splice_opts {
	const char *op;			/* reflog/op label; default "rebase" */
	const char *reattach;		/* branch to reattach HEAD, or NULL */
	const struct stack_pre_image *pre;	/* extra abort pre-images */
	size_t pre_nr;
	const char **fin_delete;	/* branches to delete after all steps */
	size_t fin_nr;
};

/*
 * Splice every in-scope member of an already-built change-set onto its rebuilt
 * parent, in DFS order (parents before children). cs.members[].tip and
 * .branch_point must hold the pre-operation values so each splice replays the
 * member's own commits onto the live parent ref. A durable plan is written
 * before any ref moves so a conflict can pause and resume (C8). On success
 * HEAD is reattached to opts->reattach. Returns SPLICE_OK, SPLICE_CONFLICT, or
 * <0 on error.
 */
static int stack_splice_members(struct repository *repo, struct change_set *cs,
				const char *in_scope,
				const struct splice_opts *opts)
{
	int *order = xcalloc(cs->nr, sizeof(*order));
	struct dfs_order_ctx octx = { .order = order, .nr = 0 };
	struct stack_plan plan;
	size_t i;
	int ret;

	stack_plan_init(&plan);
	plan.op = xstrdup(opts->op ? opts->op : "rebase");
	plan.trunk = xstrdup(cs->trunk);
	oidcpy(&plan.trunk_tip, &cs->trunk_tip);
	plan.reattach = opts->reattach ? xstrdup(opts->reattach) : NULL;
	plan.cursor = 0;

	for (i = 0; i < opts->pre_nr; i++)
		stack_plan_add_pre(&plan, opts->pre[i].branch,
				   &opts->pre[i].oid);
	for (i = 0; i < opts->fin_nr; i++) {
		ALLOC_GROW(plan.fin_delete, plan.fin_nr + 1, plan.fin_alloc);
		plan.fin_delete[plan.fin_nr++] = xstrdup(opts->fin_delete[i]);
	}

	stack_dfs(cs, dfs_order_cb, &octx);
	for (i = 0; i < octx.nr; i++) {
		int m = order[i];
		struct stack_member *mem = &cs->members[m];
		struct stack_plan_step *s;

		if (!in_scope[m])
			continue;
		stack_plan_add_pre(&plan, mem->name, &mem->tip);
		ALLOC_GROW(plan.steps, plan.step_nr + 1, plan.step_alloc);
		s = &plan.steps[plan.step_nr++];
		memset(s, 0, sizeof(*s));
		s->branch = xstrdup(mem->name);
		s->parent = (mem->parent == STACK_PARENT_TRUNK)
			? NULL : xstrdup(cs->members[mem->parent].name);
		oidcpy(&s->old_base, &mem->branch_point);
		oidcpy(&s->leaf_tip, &mem->tip);
		s->done = 0;
	}

	if (stack_plan_write(repo, &plan)) {
		ret = -1;
		goto done;
	}
	ret = stack_run_plan(repo, &plan);

done:
	free(order);
	stack_plan_clear(&plan);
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

	if (stack_check_no_inflight(repo))
		return -1;

	branch = stack_entry_branch(repo, branch_arg);
	if (!branch)
		return error(_("HEAD is detached; check out a branch first"));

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

	{
		struct splice_opts so = { .op = "rebase", .reattach = branch };
		ret = stack_splice_members(repo, &cs, in_scope, &so);
	}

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
	{
		struct stack_pre_image pre = { .branch = (char *)branch };
		struct splice_opts so = { .op = "modify", .reattach = branch,
					  .pre = &pre, .pre_nr = 1 };
		oidcpy(&pre.oid, &head_oid);
		ret = stack_splice_members(repo, &cs, scope, &so);
	}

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

	{
		struct stack_pre_image pre = { .branch = (char *)branch };
		oidcpy(&pre.oid, &cs.members[idx].tip);

		if (stack_update_branch(repo, branch, &new_commit,
					&cs.members[idx].tip, "squash")) {
			ret = -1;
			goto out;
		}
		if (stack_switch_worktree(repo, branch)) {
			ret = -1;
			goto out;
		}

		oidcpy(&cs.members[idx].tip, &new_commit);
		scope = stack_descendants_scope(&cs, idx);
		{
			struct splice_opts so = { .op = "squash",
						  .reattach = branch,
						  .pre = &pre, .pre_nr = 1 };
			ret = stack_splice_members(repo, &cs, scope, &so);
		}
	}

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
	{
		struct stack_pre_image pre[2];
		const char *fin[1];
		struct splice_opts so = { .op = "fold", .reattach = parent,
					  .pre = pre, .pre_nr = 1 };

		/* Pre-images for abort: parent (about to move) and child. */
		pre[0].branch = parent;
		oidcpy(&pre[0].oid, &cs.members[pidx].tip);
		pre[1].branch = branch;
		oidcpy(&pre[1].oid, &cs.members[idx].tip);
		so.pre_nr = 2;

		/*
		 * The folded child is deleted only after every splice lands
		 * (the plan's finalize step), so a conflict pause keeps the
		 * child ref until `git stack continue` finishes — and `abort`
		 * restores the parent and leaves the child in place.
		 */
		if (!keep) {
			fin[0] = branch;
			so.fin_delete = fin;
			so.fin_nr = 1;
		}

		if (stack_update_branch(repo, parent, &cs.members[idx].tip,
					&cs.members[pidx].tip, "fold")) {
			ret = -1;
			goto out;
		}

		/* Children of the folded branch re-splice onto the new tip. */
		oidcpy(&cs.members[pidx].tip, &cs.members[idx].tip);
		scope = stack_descendants_scope(&cs, idx);
		ret = stack_splice_members(repo, &cs, scope, &so);
	}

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

	{
		struct splice_opts so = { .op = "move", .reattach = entry };
		ret = stack_splice_members(repo, &cs, scope, &so);
	}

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
/* Phase 5 — decomposition: split, reorder, absorb.                   */
/* ------------------------------------------------------------------ */

/* Hard-reset HEAD's worktree to the current tip of <branch>. */
static int stack_hard_reset(struct repository *repo, const char *branch)
{
	struct strbuf full = STRBUF_INIT;
	struct reset_head_opts opts = { 0 };
	struct object_id oid;
	int ret;

	strbuf_addf(&full, "refs/heads/%s", branch);
	if (refs_read_ref(get_main_ref_store(repo), full.buf, &oid)) {
		strbuf_release(&full);
		return error(_("could not read '%s'"), full.buf);
	}
	opts.branch = full.buf;
	opts.oid = &oid;
	opts.flags = RESET_HEAD_HARD | RESET_HEAD_RUN_POST_CHECKOUT_HOOK;
	opts.default_reflog_action = (char *)"stack(split)";
	ret = reset_head(repo, &opts);
	strbuf_release(&full);
	return ret;
}

/* Collect <base>..<tip> oldest-first into *out (caller frees). */
static int stack_collect_range(struct repository *repo,
			       const struct object_id *base,
			       const struct object_id *tip,
			       struct object_id **out, int *nr)
{
	struct rev_info revs;
	struct commit *c;
	struct object_id tcopy = *tip, bcopy = *base;
	struct object_id *arr = NULL;
	int n = 0, alloc = 0;

	repo_init_revisions(repo, &revs, NULL);
	revs.reverse = 1;
	revs.topo_order = 1;
	revs.limited = 1;
	clear_object_flags(repo, ALL_REV_FLAGS);
	add_pending_oid(&revs, NULL, &tcopy, 0);
	add_pending_oid(&revs, NULL, &bcopy, UNINTERESTING);
	if (prepare_revision_walk(&revs)) {
		release_revisions(&revs);
		return -1;
	}
	while ((c = get_revision(&revs))) {
		ALLOC_GROW(arr, n + 1, alloc);
		oidcpy(&arr[n++], &c->object.oid);
	}
	release_revisions(&revs);
	*out = arr;
	*nr = n;
	return 0;
}

/* Overlay a tree into an index, recursively (used by split/absorb). */
struct read_tree_idx_ctx {
	struct index_state *index;
};

static int read_tree_idx_cb(const struct object_id *oid, struct strbuf *base,
			    const char *path, unsigned int mode, void *data)
{
	struct read_tree_idx_ctx *c = data;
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

static int stack_read_tree_into_index(struct repository *repo,
				      const struct object_id *tree_oid,
				      struct index_state *out)
{
	struct tree *tree;
	struct strbuf base = STRBUF_INIT;
	struct read_tree_idx_ctx ctx = { .index = out };
	struct pathspec empty_ps;
	int ret;

	tree = repo_parse_tree_indirect(repo, tree_oid);
	if (!tree)
		return error(_("could not parse tree %s"), oid_to_hex(tree_oid));
	memset(&empty_ps, 0, sizeof(empty_ps));
	empty_ps.recursive = 1;
	empty_ps.has_wildcard = 1;
	empty_ps.max_depth = -1;
	ret = read_tree_at(repo, tree, &base, 0, &empty_ps,
			   read_tree_idx_cb, &ctx);
	strbuf_release(&base);
	return ret;
}

/*
 * split --by-commit: the current branch keeps its bottom commits; each new
 * name takes one commit off the top, forming a chain. Children of the split
 * branch re-root onto the new top automatically by topology (the old tip
 * becomes the last new branch's tip), so no reparenting is written.
 */
static int stack_split_by_commit(struct repository *repo, const char *branch,
				 const char **names, int nnames)
{
	struct change_set cs;
	struct object_id *commits = NULL;
	struct strbuf head_ref = STRBUF_INIT, msg = STRBUF_INIT, err = STRBUF_INIT;
	struct ref_transaction *tx = NULL;
	int ncommits = 0, ret = 0, idx, i, cs_ok = 0;

	if (stack_build(repo, branch, NULL, &cs))
		return -1;
	cs_ok = 1;
	idx = change_set_index(&cs, branch);
	if (idx < 0) {
		ret = error(_("'%s' is not a member of the stack"), branch);
		goto out;
	}

	if (stack_collect_range(repo, &cs.members[idx].branch_point,
				&cs.members[idx].tip, &commits, &ncommits)) {
		ret = error(_("could not walk '%s' commits"), branch);
		goto out;
	}
	if (ncommits < nnames + 1) {
		ret = error(_("not enough commits on '%s' to split into %d "
			      "branches (have %d, need at least %d)"),
			    branch, nnames, ncommits, nnames + 1);
		goto out;
	}

	for (i = 0; i < nnames; i++) {
		int j;
		if (stack_validate_new_name(names[i])) {
			ret = -1;
			goto out;
		}
		if (stack_branch_exists(repo, names[i])) {
			ret = error(_("branch '%s' already exists"), names[i]);
			goto out;
		}
		for (j = 0; j < i; j++)
			if (!strcmp(names[i], names[j])) {
				ret = error(_("branch '%s' named twice"),
					    names[i]);
				goto out;
			}
	}

	strbuf_addf(&head_ref, "refs/heads/%s", branch);
	strbuf_addf(&msg, "stack(split): %s", branch);
	tx = ref_store_transaction_begin(get_main_ref_store(repo), 0, &err);
	if (!tx) {
		ret = error("%s", err.buf);
		goto out;
	}

	/* Rewind the current branch to the last commit it keeps. */
	if (ref_transaction_update(tx, head_ref.buf,
				   &commits[ncommits - nnames - 1],
				   &cs.members[idx].tip, NULL, NULL, 0,
				   msg.buf, &err)) {
		ret = error("%s", err.buf);
		goto out;
	}
	/* Create each new branch at its commit. */
	for (i = 0; i < nnames; i++) {
		struct strbuf bref = STRBUF_INIT, bmsg = STRBUF_INIT;
		int rc;
		strbuf_addf(&bref, "refs/heads/%s", names[i]);
		strbuf_addf(&bmsg, "stack(split): %s", names[i]);
		rc = ref_transaction_update(tx, bref.buf,
					    &commits[ncommits - nnames + i],
					    null_oid(the_hash_algo), NULL,
					    NULL, 0, bmsg.buf, &err);
		strbuf_release(&bref);
		strbuf_release(&bmsg);
		if (rc) {
			ret = error("%s", err.buf);
			goto out;
		}
	}
	if (ref_transaction_commit(tx, &err)) {
		ret = error("%s", err.buf);
		goto out;
	}

	/* Hard reset: the dropped commits' files must leave the worktree. */
	ret = stack_hard_reset(repo, branch);

out:
	if (tx)
		ref_transaction_free(tx);
	if (cs_ok)
		change_set_clear(&cs);
	free(commits);
	strbuf_release(&head_ref);
	strbuf_release(&msg);
	strbuf_release(&err);
	return ret;
}

/*
 * split --by-file: peel the pathspec-matching changes out of the current
 * branch's tip commit into a new branch stacked on top. Two fresh commits are
 * created (C1 = tip without the pathspec changes; C2 = full tip tree on top of
 * C1), so any existing descendants must be re-spliced onto the new branch.
 */
static int stack_split_by_file(struct repository *repo, const char *branch,
			       const char *pathspec_str, const char *new_name)
{
	struct change_set cs;
	struct index_state idx = { 0 };
	struct pathspec pathspec;
	const char *pathspec_argv[2];
	struct commit *tip_commit, *parent_commit;
	struct object_id parent_tree_oid, new_t1, c1_oid, c2_oid;
	struct commit_list *p1 = NULL, *p2 = NULL;
	struct strbuf head_ref = STRBUF_INIT, new_ref = STRBUF_INIT;
	struct strbuf msg = STRBUF_INIT, err = STRBUF_INIT;
	struct ref_transaction *tx = NULL;
	char *tip_msg = NULL;
	int *child_idx = NULL, nchildren = 0;
	char *scope = NULL;
	int ret = 0, cur = -1, cs_ok = 0, matched = 0, i, newidx;

	memset(&pathspec, 0, sizeof(pathspec));
	index_state_init(&idx, repo);

	if (stack_validate_new_name(new_name))
		return -1;
	if (stack_branch_exists(repo, new_name))
		return error(_("branch '%s' already exists"), new_name);

	if (stack_build(repo, branch, NULL, &cs)) {
		ret = -1;
		goto out;
	}
	cs_ok = 1;
	cur = change_set_index(&cs, branch);
	if (cur < 0) {
		ret = error(_("'%s' is not a member of the stack"), branch);
		goto out;
	}

	tip_commit = lookup_commit_reference(repo, &cs.members[cur].tip);
	if (!tip_commit || repo_parse_commit(repo, tip_commit) ||
	    !tip_commit->parents) {
		ret = error(_("'%s' has no parent commit to split against"),
			    branch);
		goto out;
	}
	parent_commit = tip_commit->parents->item;
	if (repo_parse_commit(repo, parent_commit)) {
		ret = error(_("could not parse parent of '%s'"), branch);
		goto out;
	}
	oidcpy(&parent_tree_oid, get_commit_tree_oid(parent_commit));

	if (stack_read_tree_into_index(repo, get_commit_tree_oid(tip_commit),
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

		if (!ce_path_match(&idx, ce, &pathspec, NULL)) {
			i++;
			continue;
		}
		if (!get_tree_entry(repo, &parent_tree_oid, ce->name, &poid,
				    &pmode)) {
			if (!oideq(&ce->oid, &poid) || ce->ce_mode != pmode) {
				struct cache_entry *nce =
					make_cache_entry(&idx, pmode, &poid,
							 ce->name, 0, 0);
				if (!nce) {
					ret = error(_("could not build cache "
						      "entry for '%s'"),
						    ce->name);
					goto out;
				}
				nce->ce_flags |= CE_VALID;
				remove_index_entry_at(&idx, i);
				add_index_entry(&idx, nce,
						ADD_CACHE_OK_TO_ADD |
						ADD_CACHE_OK_TO_REPLACE);
				matched = 1;
				continue;
			}
		} else {
			remove_index_entry_at(&idx, i);
			matched = 1;
			continue;
		}
		i++;
	}
	if (!matched) {
		ret = error(_("no matching changes between '%s' and its "
			      "parent for '%s'"), branch, pathspec_str);
		goto out;
	}

	{
		char *idx_path = repo_git_path(repo, "stack-split-index");
		int rc = write_index_as_tree(&new_t1, &idx, idx_path,
					    WRITE_TREE_SILENT, NULL);
		unlink(idx_path);
		free(idx_path);
		if (rc) {
			ret = error(_("failed to write split tree"));
			goto out;
		}
	}

	/* C1: current branch's new tip (without the pathspec changes). */
	tip_msg = stack_commit_message(repo, tip_commit);
	commit_list_insert(parent_commit, &p1);
	if (commit_tree_extended(tip_msg, strlen(tip_msg), &new_t1, p1,
				 &c1_oid, NULL, NULL, NULL, NULL)) {
		ret = error(_("failed to create base commit"));
		goto out;
	}
	/* C2: the moved-out changes, on top of C1 (the new branch tip). */
	{
		const char *m = "split: moved out";
		struct commit *c1c = lookup_commit_reference(repo, &c1_oid);
		commit_list_insert(c1c, &p2);
		if (commit_tree_extended(m, strlen(m),
					 get_commit_tree_oid(tip_commit), p2,
					 &c2_oid, NULL, NULL, NULL, NULL)) {
			ret = error(_("failed to create split commit"));
			goto out;
		}
	}

	/* Capture the split branch's direct children before mutating cs. */
	for (i = 0; i < (int)cs.nr; i++)
		if (cs.members[i].parent == cur)
			nchildren++;
	if (nchildren) {
		int c = 0;
		child_idx = xcalloc(nchildren, sizeof(*child_idx));
		for (i = 0; i < (int)cs.nr; i++)
			if (cs.members[i].parent == cur)
				child_idx[c++] = i;
	}

	strbuf_addf(&head_ref, "refs/heads/%s", branch);
	strbuf_addf(&new_ref, "refs/heads/%s", new_name);
	strbuf_addf(&msg, "stack(split): %s", branch);
	tx = ref_store_transaction_begin(get_main_ref_store(repo), 0, &err);
	if (!tx ||
	    ref_transaction_update(tx, head_ref.buf, &c1_oid,
				   &cs.members[cur].tip, NULL, NULL, 0,
				   msg.buf, &err) ||
	    ref_transaction_update(tx, new_ref.buf, &c2_oid,
				   null_oid(the_hash_algo), NULL, NULL, 0,
				   msg.buf, &err) ||
	    ref_transaction_commit(tx, &err)) {
		ret = error("%s", err.buf);
		goto out;
	}

	/* Re-splice descendants onto the new branch (C2). */
	if (nchildren) {
		newidx = cs.nr;
		ALLOC_GROW(cs.members, cs.nr + 1, cs.alloc);
		memset(&cs.members[newidx], 0, sizeof(cs.members[newidx]));
		cs.members[newidx].name = xstrdup(new_name);
		oidcpy(&cs.members[newidx].tip, &c2_oid);
		cs.members[newidx].commit = lookup_commit_reference(repo, &c2_oid);
		cs.members[newidx].parent = cur;
		oidcpy(&cs.members[newidx].branch_point, &c1_oid);
		cs.nr++;

		oidcpy(&cs.members[cur].tip, &c1_oid);
		cs.members[cur].commit = lookup_commit_reference(repo, &c1_oid);
		for (i = 0; i < nchildren; i++)
			cs.members[child_idx[i]].parent = newidx;

		scope = xcalloc(cs.nr, sizeof(*scope));
		scope_mark_subtree(&cs, newidx, scope);
		scope[newidx] = 0;
		{
			struct splice_opts so = { .op = "split",
						  .reattach = branch };
			if (stack_splice_members(repo, &cs, scope, &so)) {
				ret = -1;
				goto out;
			}
		}
	}

	ret = stack_hard_reset(repo, branch);

out:
	if (tx)
		ref_transaction_free(tx);
	if (cs_ok)
		change_set_clear(&cs);
	free_commit_list(p1);
	free_commit_list(p2);
	free(tip_msg);
	free(child_idx);
	free(scope);
	clear_pathspec(&pathspec);
	release_index(&idx);
	strbuf_release(&head_ref);
	strbuf_release(&new_ref);
	strbuf_release(&msg);
	strbuf_release(&err);
	return ret;
}

static int stack_split(int argc, const char **argv, const char *prefix,
		       struct repository *repo)
{
	int by_commit = 0, by_file = 0;
	struct option opts[] = {
		OPT_BOOL(0, "by-commit", &by_commit,
			 N_("split at commit boundaries; arguments name the "
			    "new branches")),
		OPT_BOOL(0, "by-file", &by_file,
			 N_("split the tip commit; arguments are <pathspec> "
			    "<new-branch>")),
		OPT_END(),
	};
	const char * const usage[] = {
		N_("git stack split (--by-commit <name>... | "
		   "--by-file <pathspec> <name>)"),
		NULL,
	};
	char *branch = NULL;
	int ret = 0;

	argc = parse_options(argc, argv, prefix, opts, usage, 0);
	if (by_commit + by_file != 1)
		return error(_("exactly one of --by-commit or --by-file is "
			       "required"));

	branch = stack_current_branch(repo);
	if (!branch)
		return error(_("HEAD is detached; check out a branch first"));
	if (stack_check_no_inflight(repo)) {
		ret = -1;
		goto out;
	}

	if (by_commit) {
		if (argc < 1) {
			ret = error(_("--by-commit requires at least one new "
				      "branch name"));
			goto out;
		}
		ret = stack_split_by_commit(repo, branch, argv, argc);
	} else {
		if (argc != 2) {
			ret = error(_("--by-file requires <pathspec> "
				      "<new-branch>"));
			goto out;
		}
		ret = stack_split_by_file(repo, branch, argv[0], argv[1]);
	}

out:
	free(branch);
	return ret;
}

/*
 * reorder: replay a contiguous leg segment in a new order. The named branches
 * must form a single chain (exactly one has a parent outside the set) and no
 * out-of-set branch may hang off the set (no orphans). Parent pointers are
 * reassigned into the requested order and the segment is replayed through the
 * shared splice engine; each branch's own commits ride onto its new parent.
 */
static int stack_reorder(int argc, const char **argv, const char *prefix,
			 struct repository *repo)
{
	struct option opts[] = { OPT_END() };
	const char * const usage[] = {
		N_("git stack reorder <branch> <branch>..."),
		NULL,
	};
	char *entry = NULL;
	struct change_set cs;
	int *order = NULL;
	char *named = NULL, *scope = NULL;
	int ret = 0, cs_ok = 0, k, i, ext = STACK_PARENT_TRUNK, ext_count = 0;

	argc = parse_options(argc, argv, prefix, opts, usage, 0);
	if (argc < 2)
		return error(_("at least two branches are required to reorder"));
	k = argc;

	if (stack_check_no_inflight(repo))
		return -1;
	entry = stack_current_branch(repo);
	if (!entry)
		return error(_("HEAD is detached; check out a branch first"));

	if (stack_build(repo, entry, NULL, &cs)) {
		ret = -1;
		goto out;
	}
	cs_ok = 1;

	order = xcalloc(k, sizeof(*order));
	named = xcalloc(cs.nr, sizeof(*named));
	for (i = 0; i < k; i++) {
		int m = change_set_index(&cs, argv[i]);
		if (m < 0) {
			ret = error(_("'%s' is not a member of the stack"),
				    argv[i]);
			goto out;
		}
		if (named[m]) {
			ret = error(_("branch '%s' named twice"), argv[i]);
			goto out;
		}
		named[m] = 1;
		order[i] = m;
	}

	/* Exactly one named branch may have a parent outside the set. */
	for (i = 0; i < k; i++) {
		int p = cs.members[order[i]].parent;
		if (p == STACK_PARENT_TRUNK || !named[p]) {
			ext = p;
			ext_count++;
		}
	}
	if (ext_count != 1) {
		ret = error(_("the named branches are not a contiguous chain"));
		goto out;
	}
	/* No out-of-set branch may depend on a named branch. */
	for (i = 0; i < (int)cs.nr; i++) {
		int p;
		if (named[i])
			continue;
		p = cs.members[i].parent;
		if (p != STACK_PARENT_TRUNK && named[p]) {
			ret = error(_("reorder would orphan '%s' (its parent "
				      "'%s' is in the set)"),
				    cs.members[i].name, cs.members[p].name);
			goto out;
		}
	}

	for (i = 0; i < k; i++)
		cs.members[order[i]].parent = (i == 0) ? ext : order[i - 1];
	if (ext == STACK_PARENT_TRUNK)
		cs.root = order[0];

	scope = xcalloc(cs.nr, sizeof(*scope));
	for (i = 0; i < k; i++)
		scope[order[i]] = 1;
	{
		struct splice_opts so = { .op = "reorder", .reattach = entry };
		ret = stack_splice_members(repo, &cs, scope, &so);
	}

out:
	if (cs_ok)
		change_set_clear(&cs);
	free(order);
	free(named);
	free(scope);
	free(entry);
	return ret;
}

/* ---- absorb ---- */

struct absorb_paths_ctx {
	struct string_list *paths;
};

static void absorb_collect_paths_cb(struct diff_queue_struct *q,
				    struct diff_options *opt UNUSED, void *data)
{
	struct absorb_paths_ctx *ctx = data;
	int i;
	for (i = 0; i < q->nr; i++) {
		struct diff_filepair *p = q->queue[i];
		/* Renames carry the old path in p->one (M13). */
		if (p->one->path && *p->one->path &&
		    (!p->two->path || strcmp(p->one->path, p->two->path)))
			string_list_append(ctx->paths, p->one->path);
		if (p->two->path && *p->two->path)
			string_list_append(ctx->paths, p->two->path);
	}
	string_list_sort(ctx->paths);
	string_list_remove_duplicates(ctx->paths, 0);
}

static int absorb_collect_modified_paths(struct repository *repo,
					 const struct object_id *head_tree,
					 struct string_list *paths)
{
	struct diff_options opt;
	struct absorb_paths_ctx ctx = { .paths = paths };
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

/* Most recent commit in (base, leaf] touching <path>, else -1. */
static int absorb_find_target(struct repository *repo,
			      const struct object_id *base,
			      const struct object_id *leaf,
			      const char *path, struct object_id *out)
{
	struct rev_info revs;
	struct setup_revision_opt s_r_opt = { 0 };
	struct commit *c;
	const char *argv[5];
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

/* Overlay <paths> from the live index onto <base_tree>, write *out. */
static int absorb_build_fixup_tree(struct repository *repo,
				   const struct object_id *base_tree,
				   const struct string_list *paths,
				   struct object_id *out)
{
	struct index_state idx = INDEX_STATE_INIT(repo);
	struct tree *tree;
	int i, ret = 0;

	if (stack_read_tree_into_index(repo, base_tree, &idx)) {
		ret = error(_("could not read base tree"));
		goto out;
	}
	for (i = 0; i < paths->nr; i++) {
		const char *p = paths->items[i].string;
		int pos = index_name_pos(repo->index, p, strlen(p));
		struct cache_entry *src, *nce;
		int existing;

		if (pos < 0) {
			existing = index_name_pos(&idx, p, strlen(p));
			if (existing >= 0)
				remove_index_entry_at(&idx, existing);
			continue;
		}
		src = repo->index->cache[pos];
		nce = make_cache_entry(&idx, src->ce_mode, &src->oid, p, 0, 0);
		if (!nce) {
			ret = error(_("could not build cache entry for '%s'"), p);
			goto out;
		}
		nce->ce_flags |= CE_VALID;
		existing = index_name_pos(&idx, p, strlen(p));
		if (existing >= 0)
			remove_index_entry_at(&idx, existing);
		add_index_entry(&idx, nce,
				ADD_CACHE_OK_TO_ADD | ADD_CACHE_OK_TO_REPLACE);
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

static char *absorb_subject_of(struct repository *repo,
			       const struct object_id *oid)
{
	struct commit *c = lookup_commit_reference(repo, oid);
	const char *raw, *body;
	char *line, *eol;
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
	line = eol ? xmemdupz(body, eol - body) : xstrdup(body);
	repo_unuse_commit_buffer(repo, c, raw);
	return line;
}

static int stack_absorb(int argc, const char **argv, const char *prefix,
			struct repository *repo)
{
	struct option opts[] = { OPT_END() };
	const char * const usage[] = { N_("git stack absorb"), NULL };
	char *branch = NULL;
	struct change_set cs;
	struct commit *tip_commit, *fork_commit;
	struct object_id branch_tip, running_head, running_tree, new_tip;
	struct string_list paths = STRING_LIST_INIT_DUP;
	struct strmap target_to_paths = STRMAP_INIT;
	struct string_list ordered = STRING_LIST_INIT_DUP;
	struct strbuf head_ref = STRBUF_INIT;
	char *scope = NULL;
	int ret = 0, idx, cs_ok = 0, i;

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
	oidcpy(&branch_tip, &cs.members[idx].tip);
	tip_commit = lookup_commit_reference(repo, &branch_tip);
	fork_commit = lookup_commit_reference(repo, &cs.fork);
	if (!tip_commit || !fork_commit) {
		ret = error(_("could not parse stack commits"));
		goto out;
	}

	if (repo_read_index(repo) < 0) {
		ret = error(_("could not read index"));
		goto out;
	}
	if (absorb_collect_modified_paths(repo,
					  get_commit_tree_oid(tip_commit),
					  &paths)) {
		ret = error(_("could not collect staged changes"));
		goto out;
	}
	if (!paths.nr) {
		ret = error(_("no staged changes to absorb"));
		goto out;
	}

	/* Route each path to the most recent leg commit that touched it. */
	for (i = 0; i < paths.nr; i++) {
		const char *path = paths.items[i].string;
		struct object_id target;
		char *hex;
		struct string_list *bucket;

		if (absorb_find_target(repo, &cs.fork, &branch_tip, path,
				       &target)) {
			warning(_("skipping new path '%s' (no commit in the "
				  "stack touches it)"), path);
			continue;
		}
		hex = xstrdup(oid_to_hex(&target));
		bucket = strmap_get(&target_to_paths, hex);
		if (!bucket) {
			bucket = xmalloc(sizeof(*bucket));
			string_list_init_dup(bucket);
			strmap_put(&target_to_paths, hex, bucket);
		}
		string_list_append(bucket, path);
		free(hex);
	}

	/* Order targets oldest-first to match the autosquash slot order. */
	{
		struct object_id *range = NULL;
		int n = 0;
		if (stack_collect_range(repo, &cs.fork, &branch_tip, &range,
					&n)) {
			ret = error(_("could not order absorb targets"));
			goto out;
		}
		for (i = 0; i < n; i++) {
			const char *hex = oid_to_hex(&range[i]);
			if (strmap_get(&target_to_paths, hex))
				string_list_append(&ordered, hex);
		}
		free(range);
	}
	if (!ordered.nr) {
		ret = error(_("no staged paths route to any commit in the "
			      "stack"));
		goto out;
	}

	/* Build a chain of fixup! commits on top of the branch tip. */
	oidcpy(&running_head, &branch_tip);
	oidcpy(&running_tree, get_commit_tree_oid(tip_commit));
	for (i = 0; i < ordered.nr; i++) {
		const char *hex = ordered.items[i].string;
		struct string_list *bucket = strmap_get(&target_to_paths, hex);
		struct object_id target_oid, new_tree, new_commit;
		struct commit *running_commit;
		struct commit_list *parents = NULL;
		char *subj, *fixup_msg;

		if (get_oid_hex(hex, &target_oid)) {
			ret = error(_("internal: bad target oid"));
			goto out;
		}
		if (absorb_build_fixup_tree(repo, &running_tree, bucket,
					    &new_tree)) {
			ret = -1;
			goto out;
		}
		running_commit = lookup_commit_reference(repo, &running_head);
		commit_list_insert(running_commit, &parents);
		subj = absorb_subject_of(repo, &target_oid);
		if (!subj) {
			free_commit_list(parents);
			ret = error(_("could not read subject of target %s"),
				    oid_to_hex(&target_oid));
			goto out;
		}
		fixup_msg = xstrfmt("fixup! %s\n", subj);
		free(subj);
		if (commit_tree_extended(fixup_msg, strlen(fixup_msg), &new_tree,
					 parents, &new_commit, NULL, NULL,
					 NULL, NULL)) {
			free(fixup_msg);
			free_commit_list(parents);
			ret = error(_("failed to create fixup commit"));
			goto out;
		}
		free(fixup_msg);
		free_commit_list(parents);
		oidcpy(&running_head, &new_commit);
		oidcpy(&running_tree, &new_tree);
	}

	/* Advance the branch to the fixup-chain tip, then autosquash-replay. */
	strbuf_addf(&head_ref, "refs/heads/%s", branch);
	if (refs_update_ref(get_main_ref_store(repo), "stack(absorb)",
			    head_ref.buf, &running_head, &branch_tip, 0,
			    UPDATE_REFS_MSG_ON_ERR)) {
		ret = error(_("could not advance '%s' to the fixup chain"),
			    head_ref.buf);
		goto out;
	}
	clear_object_flags(repo, ALL_REV_FLAGS);
	if (stack_run_splice_sequencer(repo, fork_commit, cs.trunk, &cs.fork,
				       &running_head, 1 /* autosquash */,
				       1 /* update_refs */, head_ref.buf,
				       "absorb")) {
		/*
		 * absorb's autosquash is a single non-resumable run; on a
		 * conflict restore the branch and clear native state rather
		 * than leaving an orphaned rebase in progress.
		 */
		char *merge_dir = repo_git_path(repo, "rebase-merge");
		struct strbuf rm = STRBUF_INIT;
		refs_update_ref(get_main_ref_store(repo), "stack(absorb): abort",
				head_ref.buf, &branch_tip, &running_head, 0,
				UPDATE_REFS_MSG_ON_ERR);
		strbuf_addstr(&rm, merge_dir);
		remove_dir_recursively(&rm, 0);
		strbuf_release(&rm);
		free(merge_dir);
		remove_branch_state(repo, 0);
		ret = error(_("absorb hit a conflict; resolve manually or "
			      "simplify the staged change"));
		goto out;
	}

	if (stack_switch_worktree(repo, branch)) {
		ret = -1;
		goto out;
	}

	/* Re-splice descendants of the branch onto its rewritten tip. */
	if (refs_read_ref(get_main_ref_store(repo), head_ref.buf, &new_tip)) {
		ret = error(_("could not read '%s'"), head_ref.buf);
		goto out;
	}
	oidcpy(&cs.members[idx].tip, &new_tip);
	scope = stack_descendants_scope(&cs, idx);
	{
		struct splice_opts so = { .op = "absorb", .reattach = branch };
		ret = stack_splice_members(repo, &cs, scope, &so);
	}

out:
	if (cs_ok)
		change_set_clear(&cs);
	{
		struct hashmap_iter it;
		struct strmap_entry *e;
		strmap_for_each_entry(&target_to_paths, &it, e) {
			struct string_list *bucket = e->value;
			string_list_clear(bucket, 0);
			free(bucket);
		}
		strmap_clear(&target_to_paths, 0);
	}
	string_list_clear(&paths, 0);
	string_list_clear(&ordered, 0);
	free(scope);
	strbuf_release(&head_ref);
	free(branch);
	return ret;
}

/* ------------------------------------------------------------------ */
/* Phase 6 — recovery: continue, abort, undo (native state + reflog).  */
/* ------------------------------------------------------------------ */

/* True iff git's native rebase state is present. */
static int stack_native_rebase_active(struct repository *repo)
{
	char *dir = repo_git_path(repo, "rebase-merge");
	int active = is_directory(dir);
	free(dir);
	return active;
}

/*
 * Resume a paused stack operation. Finish the conflicted step's native
 * cherry-pick (sequencer_continue), commit that branch's per-branch ref
 * transaction (C7), then resume walking the plan from the cursor.
 */
static int stack_continue(int argc, const char **argv, const char *prefix,
			  struct repository *repo)
{
	struct option opts[] = { OPT_END() };
	const char * const usage[] = { N_("git stack continue"), NULL };
	struct stack_plan plan;
	struct stack_plan_step *s;
	struct replay_opts replay = REPLAY_OPTS_INIT;
	struct object_id newtip;
	int ret = 0;

	argc = parse_options(argc, argv, prefix, opts, usage, 0);
	if (argc)
		usage_with_options(usage, opts);

	if (stack_plan_read(repo, &plan))
		return error(_("no stack operation is in progress"));

	if (stack_native_rebase_active(repo)) {
		replay.action = REPLAY_INTERACTIVE_REBASE;
		sequencer_init_config(&replay);
		ret = sequencer_continue(repo, &replay);
		replay_opts_release(&replay);
		if (ret) {
			/* Conflicts remain (or a hard error); leave state. */
			error(_("could not continue: resolve the conflict, "
				"'git add' the result, then run "
				"'git stack continue'"));
			ret = -1;
			goto out;
		}
		/* The conflicted step finished: commit its per-branch tx. */
		if (plan.cursor < 0 || (size_t)plan.cursor >= plan.step_nr) {
			ret = error(_("corrupt stack plan: cursor out of range"));
			goto out;
		}
		s = &plan.steps[plan.cursor];
		if (refs_read_ref(get_main_ref_store(repo), "HEAD", &newtip)) {
			ret = error(_("could not read rebuilt HEAD"));
			goto out;
		}
		if (stack_update_branch(repo, s->branch, &newtip, &s->leaf_tip,
					plan.op)) {
			ret = -1;
			goto out;
		}
		s->done = 1;
		plan.cursor++;
		if (stack_plan_write(repo, &plan)) {
			ret = -1;
			goto out;
		}
	} else if (plan.cursor < (int)plan.step_nr) {
		/* No native rebase but unfinished steps: nothing to resolve. */
		error(_("no paused replay to continue"));
		ret = -1;
		goto out;
	}

	ret = stack_run_plan(repo, &plan);
	if (ret == SPLICE_CONFLICT)
		ret = 1;
out:
	stack_plan_clear(&plan);
	return ret;
}

/*
 * Abort a paused stack operation: roll back the in-progress native step,
 * restore every branch the plan recorded to its pre-operation value, reattach
 * HEAD, and delete the plan.
 */
static int stack_abort(int argc, const char **argv, const char *prefix,
		       struct repository *repo)
{
	struct option opts[] = { OPT_END() };
	const char * const usage[] = { N_("git stack abort"), NULL };
	struct stack_plan plan;
	struct strbuf err = STRBUF_INIT;
	struct ref_transaction *tx = NULL;
	struct object_id reattach_oid;
	int ret = 0;
	size_t i;

	argc = parse_options(argc, argv, prefix, opts, usage, 0);
	if (argc)
		usage_with_options(usage, opts);

	if (stack_plan_read(repo, &plan))
		return error(_("no stack operation is in progress"));

	/* Clear native rebase state if a step is paused mid-replay. */
	if (stack_native_rebase_active(repo)) {
		char *dir = repo_git_path(repo, "rebase-merge");
		struct strbuf rm = STRBUF_INIT;
		strbuf_addstr(&rm, dir);
		remove_dir_recursively(&rm, 0);
		strbuf_release(&rm);
		free(dir);
		remove_branch_state(repo, 0);
	}

	/* Restore every recorded branch to its pre-operation tip. */
	tx = ref_store_transaction_begin(get_main_ref_store(repo), 0, &err);
	if (!tx) {
		ret = error("%s", err.buf);
		goto out;
	}
	for (i = 0; i < plan.pre_nr; i++) {
		struct strbuf ref = STRBUF_INIT, msg = STRBUF_INIT;
		strbuf_addf(&ref, "refs/heads/%s", plan.pre[i].branch);
		strbuf_addf(&msg, "stack(%s): abort", plan.op);
		if (ref_transaction_update(tx, ref.buf, &plan.pre[i].oid, NULL,
					   NULL, NULL, 0, msg.buf, &err)) {
			strbuf_release(&ref);
			strbuf_release(&msg);
			ret = error("%s", err.buf);
			goto out;
		}
		strbuf_release(&ref);
		strbuf_release(&msg);
	}
	if (ref_transaction_commit(tx, &err)) {
		ret = error("%s", err.buf);
		goto out;
	}

	/* Reattach HEAD to the entry branch with a hard reset (clears the
	 * conflicted index/worktree). */
	if (plan.reattach) {
		struct strbuf full = STRBUF_INIT;
		struct reset_head_opts ropts = { 0 };
		strbuf_addf(&full, "refs/heads/%s", plan.reattach);
		if (refs_read_ref(get_main_ref_store(repo), full.buf,
				  &reattach_oid)) {
			strbuf_release(&full);
			ret = error(_("could not read '%s'"), full.buf);
			goto out;
		}
		ropts.branch = full.buf;
		ropts.oid = &reattach_oid;
		ropts.flags = RESET_HEAD_HARD;
		ropts.default_reflog_action = (char *)"stack(abort)";
		ret = reset_head(repo, &ropts);
		strbuf_release(&full);
		if (ret)
			goto out;
	}

	stack_plan_remove(repo);
out:
	if (tx)
		ref_transaction_free(tx);
	strbuf_release(&err);
	stack_plan_clear(&plan);
	return ret;
}

/* Newest stack-tagged reflog entry of a branch, for `undo`. */
struct last_stack_reflog {
	int found;
	struct object_id old;
	timestamp_t ts;
};

static int last_stack_reflog_cb(const char *refname UNUSED,
				struct object_id *old_oid,
				struct object_id *new_oid UNUSED,
				const char *committer UNUSED,
				timestamp_t timestamp, int tz UNUSED,
				const char *msg, void *cb_data)
{
	struct last_stack_reflog *ctx = cb_data;
	if (!starts_with(msg, "stack("))
		return 1; /* newest entry is not ours; stop, leave found=0 */
	ctx->found = 1;
	oidcpy(&ctx->old, old_oid);
	ctx->ts = timestamp;
	return 1; /* newest first; one entry is enough */
}

struct undo_ctx {
	struct repository *repo;
	struct last_stack_reflog *hits; /* parallel to names */
	char **names;
	size_t nr, alloc;
	timestamp_t max_ts;
};

static int undo_scan_cb(const struct reference *ref, void *cb_data)
{
	struct undo_ctx *ctx = cb_data;
	struct last_stack_reflog hit = { 0 };
	struct strbuf full = STRBUF_INIT;

	strbuf_addf(&full, "refs/heads/%s", ref->name);
	refs_for_each_reflog_ent_reverse(get_main_ref_store(ctx->repo),
					 full.buf, last_stack_reflog_cb, &hit);
	strbuf_release(&full);
	if (!hit.found)
		return 0;
	ALLOC_GROW(ctx->names, ctx->nr + 1, ctx->alloc);
	ctx->hits = xrealloc(ctx->hits, ctx->alloc * sizeof(*ctx->hits));
	ctx->names[ctx->nr] = xstrdup(ref->name);
	ctx->hits[ctx->nr] = hit;
	ctx->nr++;
	if (hit.ts > ctx->max_ts)
		ctx->max_ts = hit.ts;
	return 0;
}

/*
 * Rewind the branches touched by the last stack operation using the ordinary
 * refs/heads reflog (C8). No plan is required, so this works even after a
 * clean operation removed its plan, and on a detached HEAD. The "last
 * operation" is the set of branches whose newest reflog entry is a stack entry
 * within one second of the most recent such entry (one invocation's per-branch
 * commits land in a tight loop).
 */
static int stack_undo(int argc, const char **argv, const char *prefix,
		      struct repository *repo)
{
	struct option opts[] = { OPT_END() };
	const char * const usage[] = { N_("git stack undo"), NULL };
	struct undo_ctx ctx = { .repo = repo };
	struct strbuf err = STRBUF_INIT;
	struct ref_transaction *tx = NULL;
	int ret = 0, rewound = 0;
	size_t i;

	argc = parse_options(argc, argv, prefix, opts, usage, 0);
	if (argc)
		usage_with_options(usage, opts);

	refs_for_each_branch_ref(get_main_ref_store(repo), undo_scan_cb, &ctx);
	if (!ctx.nr) {
		ret = error(_("no stack operation to undo"));
		goto out;
	}

	tx = ref_store_transaction_begin(get_main_ref_store(repo), 0, &err);
	if (!tx) {
		ret = error("%s", err.buf);
		goto out;
	}
	for (i = 0; i < ctx.nr; i++) {
		struct strbuf ref = STRBUF_INIT;
		struct object_id cur;
		/* Only the most recent operation (1s window). */
		if (ctx.hits[i].ts + 1 < ctx.max_ts)
			continue;
		strbuf_addf(&ref, "refs/heads/%s", ctx.names[i]);
		if (refs_read_ref(get_main_ref_store(repo), ref.buf, &cur)) {
			strbuf_release(&ref);
			continue;
		}
		/* Already at the pre-op value: nothing to rewind. */
		if (oideq(&cur, &ctx.hits[i].old)) {
			strbuf_release(&ref);
			continue;
		}
		if (ref_transaction_update(tx, ref.buf, &ctx.hits[i].old, &cur,
					   NULL, NULL, 0, "stack(undo)", &err)) {
			strbuf_release(&ref);
			ret = error("%s", err.buf);
			goto out;
		}
		strbuf_release(&ref);
		rewound++;
	}
	if (ref_transaction_commit(tx, &err)) {
		ret = error("%s", err.buf);
		goto out;
	}
	if (!rewound)
		error(_("nothing to undo"));
out:
	if (tx)
		ref_transaction_free(tx);
	strbuf_release(&err);
	for (i = 0; i < ctx.nr; i++)
		free(ctx.names[i]);
	free(ctx.names);
	free(ctx.hits);
	return ret;
}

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
