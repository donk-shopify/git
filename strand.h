#ifndef STRAND_H
#define STRAND_H

#include "hash.h"
#include "strbuf.h"
#include "string-list.h"

struct repository;
struct ref_transaction;

/*
 * A strand is a federated forest of related branches bound by one
 * conversation, a merges-to target, and optionally some synthesised intents.
 * Its live, hand-edited store is the "active mode" ref forest under
 * refs/strands/<id>/ :
 *
 *   refs/strands/<id>/heads/<branch>  one mirror ref per forest branch
 *   refs/strands/<id>/for/<target>    the sole marker ref naming the target
 *   refs/strands/<id>/meta            a commit carrying the non-branch payload
 *
 * The <id> is a single ref segment (branch-name character rules) so that the
 * <branch> and <target> tails, which may themselves contain slashes, remain
 * unambiguously parseable.
 */

#define STRAND_REF_PREFIX "refs/strands/"

/* A branch belonging to a strand's forest. */
struct strand_branch {
	char *name;			/* branch name, may contain slashes */
	char *parent;			/* parent branch name, or NULL for a root */
	struct object_id oid;		/* mirror tip */
};

struct strand {
	struct repository *repo;
	char *id;
	char *name;			/* human-readable, may be NULL */
	char *target;			/* merges-to branch, from for/<target> */
	struct object_id meta_oid;	/* current meta commit */
	int have_meta;
	struct string_list intents;	/* intent path references */
	struct strand_branch *branches;
	size_t branches_nr, branches_alloc;
};

#define STRAND_INIT { .intents = STRING_LIST_INIT_DUP }

void strand_init(struct strand *s);
void strand_release(struct strand *s);

/*
 * Validate a strand id.  A strand id is a single ref segment obeying the same
 * character rules git applies to a branch name.  Returns 0 when valid, -1
 * otherwise.
 */
int strand_id_valid(const char *id);

/* Append forest ref names for a strand into `sb` (which is reset first). */
void strand_ref_meta(struct strbuf *sb, const char *id);
void strand_ref_head(struct strbuf *sb, const char *id, const char *branch);
void strand_ref_for(struct strbuf *sb, const char *id, const char *target);

/* Return 1 if any ref exists beneath refs/strands/<id>/, else 0. */
int strand_exists(struct repository *repo, const char *id);

/*
 * Collect every strand id present under refs/strands/ into `ids`
 * (sorted, unique, string_list of dup strings).
 */
void strand_list_ids(struct repository *repo, struct string_list *ids);

/*
 * Infer the current strand from HEAD: the strand(s) whose heads/<branch>
 * mirror matches the checked-out branch by name.  Matching ids are appended
 * to `candidates` (sorted, unique).  Returns the number of matches; 0 means
 * HEAD is in no strand, >1 means the choice is ambiguous.
 */
int strand_infer_from_head(struct repository *repo,
			   struct string_list *candidates);

/*
 * Load a strand from its ref forest.  Returns 0 on success, -1 if the strand
 * does not exist.  On success `out` owns all its memory (release with
 * strand_release).
 */
int strand_load(struct repository *repo, const char *id, struct strand *out);

/* Look a branch up in a loaded strand, or NULL. */
struct strand_branch *strand_find_branch(struct strand *s, const char *name);

/*
 * Serialise the manifest blob (strand.toml) for a strand into `sb`.
 */
void strand_manifest_write(struct strbuf *sb, const char *id,
			   const char *name, const struct string_list *intents);

/*
 * Serialise a per-branch manifest fragment (branches/<branch>) into `sb`.
 */
void strand_branch_fragment_write(struct strbuf *sb, const char *parent,
				  const char *role);

/*
 * A planned ref mutation.  Commands assemble a plan, then apply it either by
 * printing (dry-run) or by committing one atomic ref transaction.
 */
enum strand_ref_op_kind {
	STRAND_REF_CREATE,
	STRAND_REF_UPDATE,
	STRAND_REF_DELETE
};

struct strand_ref_op {
	enum strand_ref_op_kind kind;
	char *refname;
	struct object_id new_oid;
	struct object_id old_oid;
	int have_old;
};

struct strand_ref_plan {
	struct strand_ref_op *ops;
	size_t nr, alloc;
};

#define STRAND_REF_PLAN_INIT { 0 }

void strand_plan_release(struct strand_ref_plan *plan);
void strand_plan_create(struct strand_ref_plan *plan, const char *refname,
			const struct object_id *new_oid);
void strand_plan_update(struct strand_ref_plan *plan, const char *refname,
			const struct object_id *new_oid,
			const struct object_id *old_oid);
void strand_plan_delete(struct strand_ref_plan *plan, const char *refname,
			const struct object_id *old_oid);

/* Print a plan (the --dry-run rendering) to stdout. */
void strand_plan_print(const struct strand_ref_plan *plan);

/*
 * Apply a plan as one atomic ref transaction with the given reflog message.
 * Dies on failure.
 */
void strand_plan_commit(struct repository *repo,
			const struct strand_ref_plan *plan,
			const char *reflog_msg);

/*
 * Build the meta commit for a strand from its manifest and branch fragments,
 * writing the resulting commit oid into `out_meta`.  `parent_meta` chains the
 * meta history (NULL for the first meta commit).  Dies on failure.
 */
void strand_write_meta(struct repository *repo,
		       const char *id, const char *name,
		       const struct string_list *intents,
		       const struct string_list *branch_fragments,
		       const struct object_id *parent_meta,
		       struct object_id *out_meta);

#endif /* STRAND_H */
