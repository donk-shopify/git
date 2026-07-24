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
#include "read-cache-ll.h"
#include "tree.h"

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

void strand_write_meta(struct repository *repo,
		       const char *id, const char *name,
		       const struct string_list *intents,
		       const struct string_list *branch_fragments,
		       const struct object_id *parent_meta,
		       struct object_id *out_meta)
{
	struct index_state istate = INDEX_STATE_INIT(repo);
	struct strbuf manifest = STRBUF_INIT;
	struct strbuf path = STRBUF_INIT;
	struct tree *tree;
	struct commit_list *parents = NULL;
	size_t i;

	strand_manifest_write(&manifest, id, name, intents);
	index_add_blob(repo, &istate, "strand.toml", manifest.buf, manifest.len);

	for (i = 0; branch_fragments && i < branch_fragments->nr; i++) {
		const char *branch = branch_fragments->items[i].string;
		const char *content = branch_fragments->items[i].util;

		strbuf_reset(&path);
		strbuf_addf(&path, "branches/%s", branch);
		index_add_blob(repo, &istate, path.buf, content, strlen(content));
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
	strbuf_release(&path);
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
	string_list_clear(&m->fragments, 1); /* frees util (fragment content) */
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

int strand_meta_load(struct repository *repo, const struct strand *s,
		     struct strand_meta *out)
{
	struct strbuf blob = STRBUF_INIT;
	struct strbuf path = STRBUF_INIT;
	size_t i;

	if (!s->have_meta)
		return -1;

	strand_meta_init(out);
	out->id = xstrdup(s->id);

	if (!read_commit_blob(repo, &s->meta_oid, "strand.toml", &blob))
		manifest_parse(blob.buf, &out->name, &out->intents);

	for (i = 0; i < s->branches_nr; i++) {
		const char *branch = s->branches[i].name;
		strbuf_reset(&blob);
		strbuf_reset(&path);
		strbuf_addf(&path, "branches/%s", branch);
		if (!read_commit_blob(repo, &s->meta_oid, path.buf, &blob))
			string_list_insert(&out->fragments, branch)->util =
				xstrdup(blob.buf);
	}

	strbuf_release(&blob);
	strbuf_release(&path);
	return 0;
}

void strand_meta_set_fragment(struct strand_meta *m, const char *branch,
			      const char *content)
{
	struct string_list_item *it = string_list_lookup(&m->fragments, branch);

	if (it) {
		free(it->util);
		it->util = xstrdup(content);
	} else {
		string_list_insert(&m->fragments, branch)->util = xstrdup(content);
	}
}

int strand_meta_remove_fragment(struct strand_meta *m, const char *branch)
{
	if (!string_list_lookup(&m->fragments, branch))
		return 0;
	string_list_remove(&m->fragments, branch, 1);
	return 1;
}

void strand_meta_write(struct repository *repo, const struct strand_meta *m,
		       const struct object_id *parent_meta,
		       struct object_id *out_meta)
{
	strand_write_meta(repo, m->id, m->name, &m->intents, &m->fragments,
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
