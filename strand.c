#include "git-compat-util.h"
#include "strand.h"
#include "gettext.h"
#include "hash.h"
#include "hex.h"
#include "refs.h"
#include "repository.h"
#include "object.h"
#include "odb.h"
#include "commit.h"
#include "commit-reach.h"
#include "tree-walk.h"
#include "cache-tree.h"
#include "date.h"
#include "object-file.h"
#include "wrapper.h"
#include "read-cache-ll.h"
#include "tree.h"
#include "oidset.h"
#include "bundle.h"
#include "strvec.h"
#include "path.h"
#include "pathspec.h"

void strand_init(struct strand *s)
{
	struct strand blank = STRAND_INIT;
	memcpy(s, &blank, sizeof(*s));
}

void strand_release(struct strand *s)
{
	size_t i;

	if (!s)
		return;
	free(s->id);
	free(s->name);
	free(s->target);
	for (i = 0; i < s->branches_nr; i++) {
		free(s->branches[i].name);
		free(s->branches[i].parent);
	}
	free(s->branches);
	string_list_clear(&s->intents, 0);
	strand_init(s);
}

int strand_id_valid(const char *id)
{
	if (!id || !*id)
		return -1;
	/*
	 * The id is a single ref segment so that the <branch> and <target>
	 * tails of the forest refs stay unambiguous.  Within that segment it
	 * obeys the same character rules git applies to a branch name.
	 */
	if (strchr(id, '/'))
		return -1;
	if (check_refname_format(id, REFNAME_ALLOW_ONELEVEL))
		return -1;
	return 0;
}

void strand_ref_meta(struct strbuf *sb, const char *id)
{
	strbuf_reset(sb);
	strbuf_addf(sb, "%s%s/meta", STRAND_REF_PREFIX, id);
}

void strand_ref_head(struct strbuf *sb, const char *id, const char *branch)
{
	strbuf_reset(sb);
	strbuf_addf(sb, "%s%s/heads/%s", STRAND_REF_PREFIX, id, branch);
}

void strand_ref_for(struct strbuf *sb, const char *id, const char *target)
{
	strbuf_reset(sb);
	strbuf_addf(sb, "%s%s/for/%s", STRAND_REF_PREFIX, id, target);
}

static int note_exists(const struct reference *ref UNUSED, void *cb_data)
{
	*(int *)cb_data = 1;
	return 1; /* stop iterating on the first hit */
}

int strand_exists(struct repository *repo, const char *id)
{
	struct strbuf prefix = STRBUF_INIT;
	struct refs_for_each_ref_options opts = { 0 };
	int found = 0;

	strbuf_addf(&prefix, "%s%s/", STRAND_REF_PREFIX, id);
	opts.prefix = prefix.buf;
	refs_for_each_ref_ext(get_main_ref_store(repo), note_exists, &found,
			      &opts);
	strbuf_release(&prefix);
	return found;
}

static int collect_id(const struct reference *ref, void *cb_data)
{
	struct string_list *ids = cb_data;
	const char *slash = strchr(ref->name, '/');
	char *id;

	if (slash)
		id = xstrndup(ref->name, slash - ref->name);
	else
		id = xstrdup(ref->name);
	string_list_insert(ids, id);
	free(id);
	return 0;
}

void strand_list_ids(struct repository *repo, struct string_list *ids)
{
	struct refs_for_each_ref_options opts = {
		.prefix = STRAND_REF_PREFIX,
		.trim_prefix = strlen(STRAND_REF_PREFIX),
	};

	refs_for_each_ref_ext(get_main_ref_store(repo), collect_id, ids, &opts);
}

static char *current_branch_name(struct repository *repo)
{
	struct object_id oid;
	int flags = 0;
	const char *head;

	head = refs_resolve_ref_unsafe(get_main_ref_store(repo), "HEAD",
				       RESOLVE_REF_READING | RESOLVE_REF_NO_RECURSE,
				       &oid, &flags);
	if (!head || !skip_prefix(head, "refs/heads/", &head))
		return NULL;
	return xstrdup(head);
}

int strand_infer_from_head(struct repository *repo,
			   struct string_list *candidates)
{
	struct string_list ids = STRING_LIST_INIT_DUP;
	struct strbuf ref = STRBUF_INIT;
	char *branch = current_branch_name(repo);
	size_t i;

	if (!branch)
		return 0;

	strand_list_ids(repo, &ids);
	for (i = 0; i < ids.nr; i++) {
		const char *id = ids.items[i].string;
		strand_ref_head(&ref, id, branch);
		if (refs_ref_exists(get_main_ref_store(repo), ref.buf))
			string_list_insert(candidates, id);
	}

	strbuf_release(&ref);
	string_list_clear(&ids, 0);
	free(branch);
	return candidates->nr;
}

static void add_branch(struct strand *s, const char *name,
		       const struct object_id *oid)
{
	struct strand_branch *b;

	ALLOC_GROW(s->branches, s->branches_nr + 1, s->branches_alloc);
	b = &s->branches[s->branches_nr++];
	memset(b, 0, sizeof(*b));
	b->name = xstrdup(name);
	oidcpy(&b->oid, oid);
}

struct load_cb {
	struct strand *s;
};

static int load_head(const struct reference *ref, void *cb_data)
{
	struct load_cb *cb = cb_data;

	add_branch(cb->s, ref->name, ref->oid);
	return 0;
}

static int load_target(const struct reference *ref, void *cb_data)
{
	struct load_cb *cb = cb_data;

	if (!cb->s->target)
		cb->s->target = xstrdup(ref->name);
	return 0;
}

int strand_load(struct repository *repo, const char *id, struct strand *out)
{
	struct load_cb cb = { .s = out };
	struct refs_for_each_ref_options opts = { 0 };
	struct strbuf prefix = STRBUF_INIT;
	struct strbuf ref = STRBUF_INIT;
	struct object_id oid;

	if (!strand_exists(repo, id))
		return -1;

	strand_init(out);
	out->repo = repo;
	out->id = xstrdup(id);

	/* target from the sole for/<target> ref */
	strbuf_reset(&prefix);
	strbuf_addf(&prefix, "%s%s/for/", STRAND_REF_PREFIX, id);
	opts.prefix = prefix.buf;
	opts.trim_prefix = prefix.len;
	refs_for_each_ref_ext(get_main_ref_store(repo), load_target, &cb, &opts);

	/* branches from heads/<branch> mirror refs */
	strbuf_reset(&prefix);
	strbuf_addf(&prefix, "%s%s/heads/", STRAND_REF_PREFIX, id);
	opts.prefix = prefix.buf;
	opts.trim_prefix = prefix.len;
	refs_for_each_ref_ext(get_main_ref_store(repo), load_head, &cb, &opts);

	/* meta commit */
	strand_ref_meta(&ref, id);
	if (refs_resolve_ref_unsafe(get_main_ref_store(repo), ref.buf,
				    RESOLVE_REF_READING, &oid, NULL)) {
		oidcpy(&out->meta_oid, &oid);
		out->have_meta = 1;
	}

	strbuf_release(&prefix);
	strbuf_release(&ref);
	return 0;
}

struct strand_branch *strand_find_branch(struct strand *s, const char *name)
{
	size_t i;

	for (i = 0; i < s->branches_nr; i++)
		if (!strcmp(s->branches[i].name, name))
			return &s->branches[i];
	return NULL;
}

void strand_manifest_write(struct strbuf *sb, const char *id,
			   const char *name, const struct string_list *intents)
{
	size_t i;

	strbuf_reset(sb);
	strbuf_addf(sb, "id = \"%s\"\n", id);
	if (name && *name)
		strbuf_addf(sb, "name = \"%s\"\n", name);
	if (intents && intents->nr) {
		strbuf_addstr(sb, "intents = [\n");
		for (i = 0; i < intents->nr; i++)
			strbuf_addf(sb, "  \"%s\",\n", intents->items[i].string);
		strbuf_addstr(sb, "]\n");
	}
}

void strand_branch_fragment_write(struct strbuf *sb, const char *parent,
				  const char *role)
{
	strbuf_reset(sb);
	strbuf_addf(sb, "role = \"%s\"\n", role ? role : "root");
	if (parent && *parent)
		strbuf_addf(sb, "parent = \"%s\"\n", parent);
}

void strand_plan_release(struct strand_ref_plan *plan)
{
	size_t i;

	for (i = 0; i < plan->nr; i++)
		free(plan->ops[i].refname);
	free(plan->ops);
	plan->ops = NULL;
	plan->nr = plan->alloc = 0;
}

static struct strand_ref_op *plan_append(struct strand_ref_plan *plan,
					 enum strand_ref_op_kind kind,
					 const char *refname)
{
	struct strand_ref_op *op;

	ALLOC_GROW(plan->ops, plan->nr + 1, plan->alloc);
	op = &plan->ops[plan->nr++];
	memset(op, 0, sizeof(*op));
	op->kind = kind;
	op->refname = xstrdup(refname);
	return op;
}

void strand_plan_create(struct strand_ref_plan *plan, const char *refname,
			const struct object_id *new_oid)
{
	struct strand_ref_op *op = plan_append(plan, STRAND_REF_CREATE, refname);
	oidcpy(&op->new_oid, new_oid);
}

void strand_plan_update(struct strand_ref_plan *plan, const char *refname,
			const struct object_id *new_oid,
			const struct object_id *old_oid)
{
	struct strand_ref_op *op = plan_append(plan, STRAND_REF_UPDATE, refname);
	oidcpy(&op->new_oid, new_oid);
	if (old_oid) {
		oidcpy(&op->old_oid, old_oid);
		op->have_old = 1;
	}
}

void strand_plan_delete(struct strand_ref_plan *plan, const char *refname,
			const struct object_id *old_oid)
{
	struct strand_ref_op *op = plan_append(plan, STRAND_REF_DELETE, refname);
	if (old_oid) {
		oidcpy(&op->old_oid, old_oid);
		op->have_old = 1;
	}
}

void strand_plan_print(const struct strand_ref_plan *plan)
{
	size_t i;

	for (i = 0; i < plan->nr; i++) {
		const struct strand_ref_op *op = &plan->ops[i];
		switch (op->kind) {
		case STRAND_REF_CREATE:
			printf("create %s %s\n", op->refname,
			       oid_to_hex(&op->new_oid));
			break;
		case STRAND_REF_UPDATE:
			printf("update %s %s", op->refname,
			       oid_to_hex(&op->new_oid));
			if (op->have_old)
				printf(" %s", oid_to_hex(&op->old_oid));
			printf("\n");
			break;
		case STRAND_REF_DELETE:
			printf("delete %s", op->refname);
			if (op->have_old)
				printf(" %s", oid_to_hex(&op->old_oid));
			printf("\n");
			break;
		}
	}
}

void strand_plan_commit(struct repository *repo,
			const struct strand_ref_plan *plan,
			const char *reflog_msg)
{
	struct ref_transaction *transaction;
	struct strbuf err = STRBUF_INIT;
	size_t i;

	if (!plan->nr)
		return;

	transaction = ref_store_transaction_begin(get_main_ref_store(repo),
						  0, &err);
	if (!transaction)
		die("%s", err.buf);

	for (i = 0; i < plan->nr; i++) {
		const struct strand_ref_op *op = &plan->ops[i];
		int ret = 0;

		switch (op->kind) {
		case STRAND_REF_CREATE:
			ret = ref_transaction_create(transaction, op->refname,
						     &op->new_oid, NULL, 0,
						     reflog_msg, &err);
			break;
		case STRAND_REF_UPDATE:
			ret = ref_transaction_update(transaction, op->refname,
						     &op->new_oid,
						     op->have_old ? &op->old_oid : NULL,
						     NULL, NULL, 0, reflog_msg, &err);
			break;
		case STRAND_REF_DELETE:
			ret = ref_transaction_delete(transaction, op->refname,
						     op->have_old ? &op->old_oid : NULL,
						     NULL, 0, reflog_msg, &err);
			break;
		}
		if (ret)
			die("%s", err.buf);
	}

	if (ref_transaction_commit(transaction, &err))
		die("%s", err.buf);

	ref_transaction_free(transaction);
	strbuf_release(&err);
}

static void index_add_blob(struct repository *repo, struct index_state *istate,
			   const char *path, const void *buf, size_t len)
{
	struct object_id blob;
	struct cache_entry *ce;

	if (odb_write_object(repo->objects, buf, len, OBJ_BLOB, &blob))
		die(_("unable to write strand object for '%s'"), path);
	ce = make_cache_entry(istate, 0100644, &blob, path, 0, 0);
	if (!ce)
		die(_("unable to create index entry for '%s'"), path);
	if (add_index_entry(istate, ce,
			    ADD_CACHE_OK_TO_ADD | ADD_CACHE_OK_TO_REPLACE))
		die(_("unable to add '%s' to the strand meta tree"), path);
}

/*
 * Build a meta commit: strand.toml derived from the manifest fields, plus one
 * blob per `entries` path (path -> content).  Chains onto `parent_meta`.
 */
static void build_meta_tree(struct repository *repo, const char *id,
			    const char *name,
			    const struct string_list *intents,
			    const struct string_list *entries,
			    const struct object_id *parent_meta,
			    struct object_id *out_meta)
{
	struct index_state istate = INDEX_STATE_INIT(repo);
	struct strbuf manifest = STRBUF_INIT;
	struct tree *tree;
	struct commit_list *parents = NULL;
	size_t i;

	strand_manifest_write(&manifest, id, name, intents);
	index_add_blob(repo, &istate, "strand.toml", manifest.buf, manifest.len);

	for (i = 0; entries && i < entries->nr; i++) {
		const char *path = entries->items[i].string;
		const char *content = entries->items[i].util;
		index_add_blob(repo, &istate, path, content, strlen(content));
	}

	tree = write_in_core_index_as_tree(repo, &istate);
	if (!tree)
		die(_("unable to write the strand meta tree"));

	if (parent_meta) {
		struct commit *p = lookup_commit(repo, parent_meta);
		if (!p || repo_parse_commit(repo, p))
			die(_("unable to read the previous strand meta commit"));
		commit_list_insert(p, &parents);
	}

	if (commit_tree("strand meta\n", strlen("strand meta\n"),
			&tree->object.oid, parents, out_meta, NULL, NULL))
		die(_("unable to write the strand meta commit"));

	commit_list_free(parents);
	strbuf_release(&manifest);
	release_index(&istate);
}

void strand_meta_init(struct strand_meta *m)
{
	struct strand_meta blank = STRAND_META_INIT;
	memcpy(m, &blank, sizeof(*m));
}

void strand_meta_release(struct strand_meta *m)
{
	if (!m)
		return;
	free(m->id);
	free(m->name);
	string_list_clear(&m->intents, 0);
	string_list_clear(&m->entries, 1); /* frees util (blob content) */
	strand_meta_init(m);
}

/* Read the blob at `path` in the tree of commit `commit_oid` into `out`. */
static int read_commit_blob(struct repository *repo,
			    const struct object_id *commit_oid,
			    const char *path, struct strbuf *out)
{
	struct commit *c = lookup_commit(repo, commit_oid);
	struct object_id blob;
	unsigned short mode;
	enum object_type type;
	void *buf;
	size_t size;

	if (!c || repo_parse_commit(repo, c))
		return -1;
	if (get_tree_entry(repo, get_commit_tree_oid(c), path, &blob, &mode))
		return -1;
	buf = odb_read_object(repo->objects, &blob, &type, &size);
	if (!buf || type != OBJ_BLOB) {
		free(buf);
		return -1;
	}
	strbuf_add(out, buf, size);
	free(buf);
	return 0;
}

static void manifest_parse(const char *buf, char **name,
			   struct string_list *intents)
{
	struct string_list lines = STRING_LIST_INIT_DUP;
	int in_intents = 0;
	size_t i;

	string_list_split(&lines, buf, "\n", -1);
	for (i = 0; i < lines.nr; i++) {
		const char *line = lines.items[i].string;
		const char *v;

		if (in_intents) {
			const char *q1;
			if (line[0] == ']') {
				in_intents = 0;
				continue;
			}
			q1 = strchr(line, '"');
			if (q1) {
				const char *q2 = strchr(q1 + 1, '"');
				if (q2 && intents)
					string_list_append_nodup(intents,
						xstrndup(q1 + 1, q2 - q1 - 1));
			}
		} else if (skip_prefix(line, "name = \"", &v)) {
			const char *q2 = strchr(v, '"');
			if (q2 && name && !*name)
				*name = xstrndup(v, q2 - v);
		} else if (starts_with(line, "intents = [")) {
			in_intents = 1;
		}
	}
	string_list_clear(&lines, 0);
}

/* Recursively read every blob (except strand.toml) into `out` (path->content). */
static void read_all_blobs(struct repository *repo,
			   const struct object_id *tree_oid,
			   struct strbuf *prefix, struct string_list *out)
{
	struct tree *tree = lookup_tree(repo, tree_oid);
	struct tree_desc desc;
	struct name_entry entry;

	if (!tree || repo_parse_tree(repo, tree))
		return;
	init_tree_desc(&desc, &tree->object.oid, tree->buffer, tree->size);
	while (tree_entry(&desc, &entry)) {
		size_t base = prefix->len;

		strbuf_addstr(prefix, entry.path);
		if (S_ISDIR(entry.mode)) {
			strbuf_addch(prefix, '/');
			read_all_blobs(repo, &entry.oid, prefix, out);
		} else if (strcmp(prefix->buf, "strand.toml")) {
			enum object_type type;
			size_t size;
			void *buf = odb_read_object(repo->objects, &entry.oid,
						   &type, &size);
			if (buf && type == OBJ_BLOB)
				string_list_insert(out, prefix->buf)->util =
					xmemdupz(buf, size);
			free(buf);
		}
		strbuf_setlen(prefix, base);
	}
}

int strand_meta_load(struct repository *repo, const struct strand *s,
		     struct strand_meta *out)
{
	struct strbuf blob = STRBUF_INIT;
	struct strbuf prefix = STRBUF_INIT;
	struct commit *c;

	if (!s->have_meta)
		return -1;

	strand_meta_init(out);
	out->id = xstrdup(s->id);

	if (!read_commit_blob(repo, &s->meta_oid, "strand.toml", &blob))
		manifest_parse(blob.buf, &out->name, &out->intents);

	c = lookup_commit(repo, &s->meta_oid);
	if (c && !repo_parse_commit(repo, c))
		read_all_blobs(repo, get_commit_tree_oid(c), &prefix,
			       &out->entries);

	strbuf_release(&blob);
	strbuf_release(&prefix);
	return 0;
}

void strand_meta_set_path(struct strand_meta *m, const char *path,
			  const char *content)
{
	struct string_list_item *it = string_list_lookup(&m->entries, path);

	if (it) {
		free(it->util);
		it->util = xstrdup(content);
	} else {
		string_list_insert(&m->entries, path)->util = xstrdup(content);
	}
}

const char *strand_meta_get_path(const struct strand_meta *m, const char *path)
{
	struct string_list_item *it =
		string_list_lookup((struct string_list *)&m->entries, path);
	return it ? it->util : NULL;
}

int strand_meta_has_path(const struct strand_meta *m, const char *path)
{
	return strand_meta_get_path(m, path) != NULL;
}

void strand_meta_set_fragment(struct strand_meta *m, const char *branch,
			      const char *content)
{
	struct strbuf path = STRBUF_INIT;
	strbuf_addf(&path, "branches/%s", branch);
	strand_meta_set_path(m, path.buf, content);
	strbuf_release(&path);
}

int strand_meta_remove_fragment(struct strand_meta *m, const char *branch)
{
	struct strbuf path = STRBUF_INIT;
	int removed = 0;

	strbuf_addf(&path, "branches/%s", branch);
	if (string_list_lookup(&m->entries, path.buf)) {
		string_list_remove(&m->entries, path.buf, 1);
		removed = 1;
	}
	strbuf_release(&path);
	return removed;
}

const char *strand_meta_fragment(const struct strand_meta *m,
				 const char *branch)
{
	struct strbuf path = STRBUF_INIT;
	const char *content;

	strbuf_addf(&path, "branches/%s", branch);
	content = strand_meta_get_path(m, path.buf);
	strbuf_release(&path);
	return content;
}

void strand_meta_write(struct repository *repo, const struct strand_meta *m,
		       const struct object_id *parent_meta,
		       struct object_id *out_meta)
{
	build_meta_tree(repo, m->id, m->name, &m->intents, &m->entries,
			parent_meta, out_meta);
}

char *strand_fragment_parent(const char *content)
{
	struct string_list lines = STRING_LIST_INIT_DUP;
	char *parent = NULL;
	size_t i;

	string_list_split(&lines, content, "\n", -1);
	for (i = 0; i < lines.nr; i++) {
		const char *v;
		if (skip_prefix(lines.items[i].string, "parent = \"", &v)) {
			const char *q = strchr(v, '"');
			if (q)
				parent = xstrndup(v, q - v);
			break;
		}
	}
	string_list_clear(&lines, 0);
	return parent;
}

int strand_branch_merged(struct repository *repo,
			 const struct object_id *branch_tip,
			 const struct object_id *target_tip)
{
	struct commit *branch = lookup_commit(repo, branch_tip);
	struct commit *target = lookup_commit(repo, target_tip);

	if (!branch || !target ||
	    repo_parse_commit(repo, branch) || repo_parse_commit(repo, target))
		return 0;
	return repo_in_merge_bases(repo, branch, target);
}

/* ---- The conversation: messages, threading, and mboxrd projection ---- */

#define HDR_IS(p, klen, name) \
	((klen) == strlen(name) && !strncasecmp((p), (name), (klen)))

void strand_messages_release(struct strand_messages *msgs)
{
	size_t i;

	for (i = 0; i < msgs->nr; i++) {
		struct strand_message *m = &msgs->items[i];
		free(m->path);
		free(m->from);
		free(m->date);
		free(m->subject);
		free(m->msgid);
		free(m->in_reply_to);
		free(m->references);
		free(m->about);
		free(m->body);
	}
	free(msgs->items);
	msgs->items = NULL;
	msgs->nr = msgs->alloc = 0;
}

static void parse_message(const char *path, const char *text,
			  struct strand_message *out)
{
	const char *body_split = strstr(text, "\n\n");
	const char *hdr_end = body_split ? body_split : text + strlen(text);
	const char *p = text;

	memset(out, 0, sizeof(*out));
	out->path = xstrdup(path);

	while (p < hdr_end) {
		const char *eol = memchr(p, '\n', hdr_end - p);
		size_t len = eol ? (size_t)(eol - p) : (size_t)(hdr_end - p);
		const char *colon = memchr(p, ':', len);

		if (colon) {
			size_t klen = colon - p;
			const char *v = colon + 1;
			size_t vlen;
			char *val;

			while (v < p + len && *v == ' ')
				v++;
			vlen = (p + len) - v;
			val = xstrndup(v, vlen);

			if (HDR_IS(p, klen, "From"))
				out->from = val;
			else if (HDR_IS(p, klen, "Date"))
				out->date = val;
			else if (HDR_IS(p, klen, "Subject"))
				out->subject = val;
			else if (HDR_IS(p, klen, "Message-ID"))
				out->msgid = val;
			else if (HDR_IS(p, klen, "In-Reply-To"))
				out->in_reply_to = val;
			else if (HDR_IS(p, klen, "References"))
				out->references = val;
			else if (HDR_IS(p, klen, "X-Strand-About"))
				out->about = val;
			else
				free(val);
		}
		p = eol ? eol + 1 : hdr_end;
	}

	out->body = xstrdup(body_split ? body_split + 2 : "");
	if (out->date) {
		timestamp_t ts;
		int tz;
		if (!parse_date_basic(out->date, &ts, &tz))
			out->timestamp = ts;
	}
}

void strand_messages_collect(const struct strand_meta *m,
			     struct strand_messages *out)
{
	size_t i;

	for (i = 0; i < m->entries.nr; i++) {
		const char *path = m->entries.items[i].string;
		if (!starts_with(path, "conversation/"))
			continue;
		ALLOC_GROW(out->items, out->nr + 1, out->alloc);
		parse_message(path, m->entries.items[i].util,
			      &out->items[out->nr]);
		out->nr++;
	}
}

struct strand_message *strand_messages_find(struct strand_messages *msgs,
					    const char *msgid)
{
	size_t i;

	for (i = 0; msgid && i < msgs->nr; i++)
		if (msgs->items[i].msgid && !strcmp(msgs->items[i].msgid, msgid))
			return &msgs->items[i];
	return NULL;
}

/* Compare two messages by (timestamp, Message-ID) for a stable base order. */
static int base_less(const struct strand_message *a,
		     const struct strand_message *b)
{
	if (a->timestamp != b->timestamp)
		return a->timestamp < b->timestamp;
	return strcmp(a->msgid ? a->msgid : "", b->msgid ? b->msgid : "") < 0;
}

void strand_messages_thread_sort(struct strand_messages *msgs)
{
	size_t n = msgs->nr, i, j, top = 0;
	size_t *order, *parent, *stack, *seq;
	int *depth;
	struct strand_message *tmp;

	if (n < 2 && n) {
		msgs->items[0].depth = 0;
		return;
	}
	if (!n)
		return;

	/* base order: selection sort of indices by (timestamp, msgid) */
	order = xmalloc(n * sizeof(*order));
	for (i = 0; i < n; i++)
		order[i] = i;
	for (i = 0; i < n; i++) {
		size_t sel = i;
		for (j = i + 1; j < n; j++)
			if (base_less(&msgs->items[order[j]],
				      &msgs->items[order[sel]]))
				sel = j;
		if (sel != i) {
			size_t t = order[i];
			order[i] = order[sel];
			order[sel] = t;
		}
	}

	/* resolve each message's parent index (or SIZE_MAX for a root) */
	parent = xmalloc(n * sizeof(*parent));
	for (i = 0; i < n; i++) {
		struct strand_message *p =
			strand_messages_find(msgs, msgs->items[i].in_reply_to);
		parent[i] = p ? (size_t)(p - msgs->items) : SIZE_MAX;
	}

	/*
	 * Depth-first walk: emit roots in base order, then recurse into each
	 * node's children in base order.  An explicit stack keeps it iterative.
	 */
	seq = xmalloc(n * sizeof(*seq));
	depth = xmalloc(n * sizeof(*depth));
	stack = xmalloc(n * sizeof(*stack));
	/* seed the stack with roots in reverse base order so they pop in order */
	for (i = n; i-- > 0;)
		if (parent[order[i]] == SIZE_MAX)
			stack[top++] = order[i];
	{
		size_t out = 0;
		int *d = xcalloc(n, sizeof(*d));
		while (top) {
			size_t node = stack[--top];
			seq[out] = node;
			depth[out] = d[node];
			out++;
			/* push children in reverse base order */
			for (i = n; i-- > 0;) {
				size_t cand = order[i];
				if (parent[cand] == node) {
					d[cand] = d[node] + 1;
					stack[top++] = cand;
				}
			}
		}
		/* any messages unreachable (cyclic refs) trail in base order */
		for (i = 0; i < n && out < n; i++) {
			size_t cand = order[i];
			size_t k;
			int seen = 0;
			for (k = 0; k < out; k++)
				if (seq[k] == cand) {
					seen = 1;
					break;
				}
			if (!seen) {
				seq[out] = cand;
				depth[out] = 0;
				out++;
			}
		}
		free(d);
	}

	/* materialise the new order */
	tmp = xmalloc(n * sizeof(*tmp));
	for (i = 0; i < n; i++) {
		tmp[i] = msgs->items[seq[i]];
		tmp[i].depth = depth[i];
	}
	memcpy(msgs->items, tmp, n * sizeof(*tmp));

	free(tmp);
	free(order);
	free(parent);
	free(seq);
	free(depth);
	free(stack);
}

void strand_message_format(struct repository *repo, const char *strand_id,
			   const char *from, const char *date,
			   const char *subject, const char *in_reply_to,
			   const char *references, const char *about,
			   const char *body, struct strbuf *out_blob,
			   struct strbuf *out_msgid, struct strbuf *out_path)
{
	struct strbuf hashed = STRBUF_INIT;
	struct object_id oid;
	const char *hex;

	/* Hash everything except the Message-ID to derive a unique id/path. */
	strbuf_addf(&hashed, "From: %s\nDate: %s\n", from, date);
	if (subject)
		strbuf_addf(&hashed, "Subject: %s\n", subject);
	if (in_reply_to)
		strbuf_addf(&hashed, "In-Reply-To: %s\n", in_reply_to);
	if (references)
		strbuf_addf(&hashed, "References: %s\n", references);
	if (about)
		strbuf_addf(&hashed, "X-Strand-About: %s\n", about);
	strbuf_addstr(&hashed,
		      "Content-Type: text/markdown; charset=utf-8\n\n");
	strbuf_addstr(&hashed, body);

	hash_object_file(repo->hash_algo, hashed.buf, hashed.len,
			 OBJ_BLOB, &oid);
	hex = oid_to_hex(&oid);

	strbuf_reset(out_msgid);
	strbuf_addf(out_msgid, "<%s@strand-%s>", hex, strand_id);
	strbuf_reset(out_path);
	strbuf_addf(out_path, "conversation/%.2s/%s", hex, hex + 2);

	strbuf_reset(out_blob);
	strbuf_addf(out_blob, "From: %s\nDate: %s\n", from, date);
	if (subject)
		strbuf_addf(out_blob, "Subject: %s\n", subject);
	strbuf_addf(out_blob, "Message-ID: %s\n", out_msgid->buf);
	if (in_reply_to)
		strbuf_addf(out_blob, "In-Reply-To: %s\n", in_reply_to);
	if (references)
		strbuf_addf(out_blob, "References: %s\n", references);
	if (about)
		strbuf_addf(out_blob, "X-Strand-About: %s\n", about);
	strbuf_addstr(out_blob,
		      "Content-Type: text/markdown; charset=utf-8\n\n");
	strbuf_addstr(out_blob, body);

	strbuf_release(&hashed);
}

/* Append `body` to `out`, quoting every >*From line with one extra '>'. */
static void mbox_quote_body(struct strbuf *out, const char *body)
{
	const char *p = body;

	while (*p) {
		const char *eol = strchrnul(p, '\n');
		size_t len = eol - p;
		const char *q = p;

		while (q < eol && *q == '>')
			q++;
		if ((size_t)(eol - q) >= 5 && !strncmp(q, "From ", 5))
			strbuf_addch(out, '>');
		strbuf_add(out, p, len);
		strbuf_addch(out, '\n');
		p = *eol ? eol + 1 : eol;
	}
}

void strand_mbox_write(const struct strand_messages *msgs, struct strbuf *out)
{
	size_t i;

	for (i = 0; i < msgs->nr; i++) {
		const struct strand_message *m = &msgs->items[i];
		const char *email = m->from ? m->from : "strand";
		char *email_owned = NULL;

		if (m->from) {
			const char *lt = strchr(m->from, '<');
			const char *gt = lt ? strchr(lt, '>') : NULL;
			if (lt && gt && gt > lt + 1) {
				email_owned = xstrndup(lt + 1, gt - lt - 1);
				email = email_owned;
			}
		}

		strbuf_addf(out, "From %s %s\n", email,
			    show_date(m->timestamp, 0, DATE_MODE(NORMAL)));
		strbuf_addf(out, "From: %s\n", m->from ? m->from : "");
		strbuf_addf(out, "Date: %s\n", m->date ? m->date : "");
		if (m->subject)
			strbuf_addf(out, "Subject: %s\n", m->subject);
		if (m->msgid)
			strbuf_addf(out, "Message-ID: %s\n", m->msgid);
		if (m->in_reply_to)
			strbuf_addf(out, "In-Reply-To: %s\n", m->in_reply_to);
		if (m->references)
			strbuf_addf(out, "References: %s\n", m->references);
		if (m->about)
			strbuf_addf(out, "X-Strand-About: %s\n", m->about);
		strbuf_addstr(out,
			      "Content-Type: text/markdown; charset=utf-8\n");
		strbuf_addch(out, '\n');
		mbox_quote_body(out, m->body);
		strbuf_addch(out, '\n');
		free(email_owned);
	}
}

/* --- Tool mode and archive mode: deterministic derivations ------------- */

/* Fixed committer identity plus a forest-derived date -> a stable ident. */
static char *forest_ident(const struct strand *s, timestamp_t *out_date)
{
	timestamp_t date = 0;
	size_t i;

	for (i = 0; i < s->branches_nr; i++) {
		struct commit *c = lookup_commit(s->repo, &s->branches[i].oid);
		if (c && !repo_parse_commit(s->repo, c) && c->date > date)
			date = c->date;
	}
	if (out_date)
		*out_date = date;
	return xstrfmt("git strands <strands@localhost> %"PRItime" +0000", date);
}

/* Build the tool/archive payload tree: strand.toml, every meta entry, and a
 * projected conversation.mbox.  When `prefix` is non-NULL every path is placed
 * under it (used by the archive record); `status`/`bundle` add the archive-only
 * STATUS and branches.bundle blobs. */
static void build_payload_index(struct repository *repo,
				const struct strand_meta *m, const char *prefix,
				const char *status, const struct strbuf *bundle,
				struct index_state *istate)
{
	struct strbuf manifest = STRBUF_INIT, mbox = STRBUF_INIT, path = STRBUF_INIT;
	struct strand_messages msgs = STRAND_MESSAGES_INIT;
	size_t i;

#define PAYLOAD_PATH(name) \
	(strbuf_reset(&path), \
	 prefix ? strbuf_addf(&path, "%s%s", prefix, (name)) \
		: strbuf_addstr(&path, (name)), path.buf)

	strand_manifest_write(&manifest, m->id, m->name, &m->intents);
	index_add_blob(repo, istate, PAYLOAD_PATH("strand.toml"),
		       manifest.buf, manifest.len);

	/*
	 * The archive record is a curated subset (no branches/ or per-message
	 * conversation/ fanout); the tool tree keeps the whole meta payload.
	 */
	for (i = 0; i < m->entries.nr; i++) {
		const char *p = m->entries.items[i].string;
		const char *content = m->entries.items[i].util;
		if (prefix && !starts_with(p, "intents/"))
			continue;
		index_add_blob(repo, istate, PAYLOAD_PATH(p),
			       content, strlen(content));
	}

	strand_messages_collect(m, &msgs);
	strand_messages_thread_sort(&msgs);
	strand_mbox_write(&msgs, &mbox);
	index_add_blob(repo, istate, PAYLOAD_PATH("conversation.mbox"),
		       mbox.buf, mbox.len);

	if (status)
		index_add_blob(repo, istate, PAYLOAD_PATH("STATUS"),
			       status, strlen(status));
	if (bundle)
		index_add_blob(repo, istate, PAYLOAD_PATH("branches.bundle"),
			       bundle->buf, bundle->len);

#undef PAYLOAD_PATH
	strand_messages_release(&msgs);
	strbuf_release(&manifest);
	strbuf_release(&mbox);
	strbuf_release(&path);
}

static int strand_branch_name_cmp(const void *a, const void *b)
{
	const struct strand_branch *x = a, *y = b;
	return strcmp(x->name, y->name);
}

int strand_materialize(struct repository *repo, const struct strand *s,
		       const struct strand_meta *m, const char *sign_keyid,
		       struct object_id *out)
{
	struct index_state istate = INDEX_STATE_INIT(repo);
	struct strand_branch *sorted;
	struct commit **uniq;
	struct oidset seen = OIDSET_INIT;
	struct commit_list *parents = NULL;
	struct tree *tree;
	struct strbuf msg = STRBUF_INIT;
	timestamp_t date = 0;
	char *ident;
	size_t i, n = s->branches_nr, un = 0;
	int ret;

	build_payload_index(repo, m, NULL, NULL, NULL, &istate);
	tree = write_in_core_index_as_tree(repo, &istate);
	if (!tree)
		die(_("unable to write the strand tool tree"));

	/* parents: branch tips in sorted, deduplicated order */
	ALLOC_ARRAY(sorted, n);
	COPY_ARRAY(sorted, s->branches, n);
	QSORT(sorted, n, strand_branch_name_cmp);
	ALLOC_ARRAY(uniq, n);
	for (i = 0; i < n; i++) {
		struct commit *c = lookup_commit(repo, &sorted[i].oid);
		if (!c || repo_parse_commit(repo, c))
			die(_("unable to read branch tip for '%s'"),
			    sorted[i].name);
		if (oidset_insert(&seen, &sorted[i].oid))
			continue;
		uniq[un++] = c;
	}
	for (i = un; i-- > 0;)
		commit_list_insert(uniq[i], &parents);

	ident = forest_ident(s, &date);
	strbuf_addf(&msg, "strand %s\n", m->id);
	ret = commit_tree_extended(msg.buf, msg.len, &tree->object.oid, parents,
				   out, ident, ident, sign_keyid, NULL);
	if (ret)
		die(_("unable to write the strand-commit"));

	commit_list_free(parents);
	oidset_clear(&seen);
	strbuf_release(&msg);
	release_index(&istate);
	free(sorted);
	free(uniq);
	free(ident);
	return 0;
}

/* Copy every blob of an existing meta-branch tree into `istate`, skipping any
 * path under `skip` (the record we are about to rewrite). */
struct copy_ctx {
	struct repository *repo;
	struct index_state *istate;
	const char *skip;
};

static int copy_tree_entry(const struct object_id *oid, struct strbuf *base,
			   const char *pathname, unsigned int mode, void *data)
{
	struct copy_ctx *ctx = data;
	struct strbuf full = STRBUF_INIT;
	struct cache_entry *ce;

	if (S_ISDIR(mode))
		return READ_TREE_RECURSIVE;
	strbuf_addbuf(&full, base);
	strbuf_addstr(&full, pathname);
	if (ctx->skip && starts_with(full.buf, ctx->skip)) {
		strbuf_release(&full);
		return 0;
	}
	ce = make_cache_entry(ctx->istate, mode, oid, full.buf, 0, 0);
	if (!ce || add_index_entry(ctx->istate, ce,
				   ADD_CACHE_OK_TO_ADD | ADD_CACHE_OK_TO_REPLACE))
		die(_("unable to carry forward archived record '%s'"), full.buf);
	strbuf_release(&full);
	return 0;
}

/* Bundle every branch tip and its history into `out`. */
static void write_branches_bundle(struct repository *repo, const struct strand *s,
				  struct strbuf *out)
{
	struct strvec args = STRVEC_INIT;
	struct strvec pack_opts = STRVEC_INIT;
	struct strbuf ref = STRBUF_INIT;
	char *path;
	int fd;
	size_t i;

	strvec_push(&args, "strands"); /* argv[0] is skipped by setup_revisions */
	for (i = 0; i < s->branches_nr; i++) {
		strbuf_reset(&ref);
		strand_ref_head(&ref, s->id, s->branches[i].name);
		strvec_push(&args, ref.buf);
	}

	path = repo_git_path(repo, "strand-bundle-XXXXXX");
	fd = git_mkstemp_mode(path, 0600);
	if (fd < 0)
		die_errno(_("unable to create a temporary bundle"));
	close(fd);
	if (create_bundle(repo, path, args.nr, args.v, &pack_opts, -1))
		die(_("unable to bundle the strand branches"));
	if (strbuf_read_file(out, path, 0) < 0)
		die_errno(_("unable to read the strand bundle"));
	unlink(path);

	free(path);
	strbuf_release(&ref);
	strvec_clear(&args);
	strvec_clear(&pack_opts);
}

void strand_archive(struct repository *repo, const struct strand *s,
		    const struct strand_meta *m, const char *status,
		    int with_bundle, int have_parent,
		    const struct object_id *parent, struct object_id *out_commit)
{
	struct index_state istate = INDEX_STATE_INIT(repo);
	struct strbuf prefix = STRBUF_INIT, statusbuf = STRBUF_INIT;
	struct strbuf bundle = STRBUF_INIT;
	struct commit_list *parents = NULL;
	struct tree *tree;
	char *ident;

	strbuf_addf(&prefix, "for/%s/%s/", s->target ? s->target : "", m->id);

	if (have_parent) {
		struct commit *pc = lookup_commit(repo, parent);
		struct copy_ctx ctx = { repo, &istate, prefix.buf };
		struct pathspec ps;
		if (!pc || repo_parse_commit(repo, pc))
			die(_("unable to read the meta-branch tip"));
		memset(&ps, 0, sizeof(ps));
		read_tree(repo, repo_get_commit_tree(repo, pc), &ps,
			  copy_tree_entry, &ctx);
		commit_list_insert(pc, &parents);
	}

	strbuf_addf(&statusbuf, "%s\n", status ? status : "merged");
	if (with_bundle)
		write_branches_bundle(repo, s, &bundle);
	build_payload_index(repo, m, prefix.buf, statusbuf.buf,
			    with_bundle ? &bundle : NULL, &istate);

	tree = write_in_core_index_as_tree(repo, &istate);
	if (!tree)
		die(_("unable to write the archive tree"));

	ident = forest_ident(s, NULL);
	if (commit_tree_extended("strand archive\n", strlen("strand archive\n"),
				 &tree->object.oid, parents, out_commit,
				 ident, ident, NULL, NULL))
		die(_("unable to write the archive commit"));

	commit_list_free(parents);
	strbuf_release(&prefix);
	strbuf_release(&statusbuf);
	strbuf_release(&bundle);
	release_index(&istate);
	free(ident);
}
