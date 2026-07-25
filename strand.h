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
 * The editable payload of a strand's meta commit.  It carries the manifest
 * fields (id, name, intent-path references) plus every non-manifest tree path
 * (branches/<branch> fragments, conversation/<xx>/<rest> messages, and
 * intents/<path> documents) as path->content entries.  This is the read side
 * of the read-modify-write cycle the writing commands use; a rewrite preserves
 * every untouched path byte-for-byte so concurrent writers union cleanly.
 *
 * Meta blobs are text (Markdown, TOML, fragments, messages); content is held
 * as NUL-terminated strings.
 */
struct strand_meta {
	char *id;
	char *name;
	struct string_list intents;	/* DUP: intent-path references */
	struct string_list entries;	/* DUP; item->util = char* content (owned);
					   excludes strand.toml */
};

#define STRAND_META_INIT { \
	.intents = STRING_LIST_INIT_DUP, \
	.entries = STRING_LIST_INIT_DUP, \
}

void strand_meta_init(struct strand_meta *m);
void strand_meta_release(struct strand_meta *m);

/*
 * Load the editable meta payload for a loaded strand: parse the manifest and
 * read every other blob in the meta tree.  Returns 0 on success, -1 if the
 * strand has no meta commit.
 */
int strand_meta_load(struct repository *repo, const struct strand *s,
		     struct strand_meta *out);

/* Insert or replace the blob at `path`. */
void strand_meta_set_path(struct strand_meta *m, const char *path,
			  const char *content);

/* Return the content at `path`, or NULL. */
const char *strand_meta_get_path(const struct strand_meta *m, const char *path);

/* Return 1 if `path` is present. */
int strand_meta_has_path(const struct strand_meta *m, const char *path);

/* Insert or replace the fragment for `branch` (branches/<branch>). */
void strand_meta_set_fragment(struct strand_meta *m, const char *branch,
			      const char *content);

/* Remove the fragment for `branch`; returns 1 if one was removed. */
int strand_meta_remove_fragment(struct strand_meta *m, const char *branch);

/* Return the fragment content for `branch`, or NULL. */
const char *strand_meta_fragment(const struct strand_meta *m,
				 const char *branch);

/* Rewrite the meta commit from the payload, chaining onto `parent_meta`. */
void strand_meta_write(struct repository *repo, const struct strand_meta *m,
		       const struct object_id *parent_meta,
		       struct object_id *out_meta);

/* Extract the parent branch recorded in a fragment, or NULL. */
char *strand_fragment_parent(const char *content);

/*
 * Return 1 if `branch_tip` is contained in (merged into) `target_tip`.
 */
int strand_branch_merged(struct repository *repo,
			 const struct object_id *branch_tip,
			 const struct object_id *target_tip);

/*
 * The conversation: an append-only set of immutable per-message objects keyed
 * by Message-ID, projected to mboxrd on read.  Threading is carried by
 * In-Reply-To/References; rendering order derives from those and Date, never
 * from storage order.
 */
struct strand_message {
	char *path;		/* conversation/<xx>/<rest> */
	char *from;
	char *date;		/* RFC2822 */
	timestamp_t timestamp;	/* parsed from Date, for ordering */
	char *subject;
	char *msgid;
	char *in_reply_to;
	char *references;
	char *about;
	char *body;
	char *raw;		/* the full stored blob, preserved verbatim */
	int depth;		/* thread depth, filled by thread_sort */
};

struct strand_messages {
	struct strand_message *items;
	size_t nr, alloc;
};

#define STRAND_MESSAGES_INIT { 0 }

void strand_messages_release(struct strand_messages *msgs);

/* Parse every conversation/ entry in the meta payload into `out`. */
void strand_messages_collect(const struct strand_meta *m,
			     struct strand_messages *out);

/*
 * Reorder `msgs` into threaded order (parent before children; siblings and
 * roots by timestamp then Message-ID) and fill each message's `depth`.
 */
void strand_messages_thread_sort(struct strand_messages *msgs);

/* Find a message by Message-ID, or NULL. */
struct strand_message *strand_messages_find(struct strand_messages *msgs,
					    const char *msgid);

/*
 * Format an immutable message blob (headers then a blank line then body) and
 * derive its Message-ID and conversation/<xx>/<rest> fanout path from a content
 * hash.  `in_reply_to`, `references`, and `about` may be NULL.
 */
void strand_message_format(struct repository *repo, const char *strand_id,
			   const char *from, const char *date,
			   const char *subject, const char *in_reply_to,
			   const char *references, const char *about,
			   const char *body, struct strbuf *out_blob,
			   struct strbuf *out_msgid, struct strbuf *out_path);

/*
 * Ingest a complete, opaque message (`raw`/`raw_len`, assumed to be valid MIME)
 * without parsing it: derive its Message-ID and conversation/<xx>/<rest> fanout
 * path from a content hash of the bytes, and build the stored blob by prepending
 * the derived `Message-ID` header to the raw bytes.  Everything the client wrote
 * is preserved verbatim.
 */
void strand_message_ingest(struct repository *repo, const char *strand_id,
			   const char *raw, size_t raw_len,
			   struct strbuf *out_blob, struct strbuf *out_msgid,
			   struct strbuf *out_path);

/*
 * Project `msgs` (which the caller has thread-sorted) into a byte-stable,
 * reverse-decodable mboxrd document appended to `out`.
 */
void strand_mbox_write(const struct strand_messages *msgs, struct strbuf *out);

/*
 * Tool mode: compute the deterministic strand-commit from the forest and the
 * loaded meta payload.  Its parents are the forest branch tips in sorted,
 * deduplicated order; its tree is the meta tree plus a projected
 * conversation.mbox; its committer identity is fixed and its date is derived
 * solely from the forest, so identical forests yield byte-identical commits.
 * `sign_keyid` (NULL for unsigned) signs the commit.  Returns 0.
 */
int strand_materialize(struct repository *repo, const struct strand *s,
		       const struct strand_meta *m, const char *sign_keyid,
		       struct object_id *out);

/*
 * Archive mode: write the terminal archive record for the strand into the
 * meta-branch tree at for/<target>/<id>/ (strand.toml, conversation.mbox,
 * intents/, STATUS, and by default branches.bundle), unioning with any other
 * archived strands, and return the new meta-branch commit in `out_commit`.
 * `have_parent`/`parent` give the meta-branch's current tip, if any.
 */
void strand_archive(struct repository *repo, const struct strand *s,
		    const struct strand_meta *m, const char *status,
		    int with_bundle, int have_parent,
		    const struct object_id *parent,
		    struct object_id *out_commit);

#endif /* STRAND_H */
