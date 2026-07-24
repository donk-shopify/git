/*
 * "git strands" builtin: create, use, and collaborate on strands.
 */

#include "builtin.h"
#include "commit.h"
#include "config.h"
#include "date.h"
#include "gettext.h"
#include "hex.h"
#include "ident.h"
#include "merge-ll.h"
#include "object.h"
#include "odb.h"
#include "parse-options.h"
#include "read-cache-ll.h"
#include "refs.h"
#include "refspec.h"
#include "remote.h"
#include "repository.h"
#include "reset.h"
#include "run-command.h"
#include "strand.h"
#include "strbuf.h"
#include "string-list.h"
#include "transport.h"
#include "tree.h"
#include "tree-walk.h"
#include "pathspec.h"
#include "xdiff-interface.h"

static const char * const strands_usage[] = {
	N_("(EXPERIMENTAL!) git strands new [--target <branch>] [--id <id>] [--name <name>]\n"
	   "                [--branch <branch>] [--intent <path>]... [--message <md>]\n"
	   "                [--remote <name>] [--dry-run]"),
	N_("(EXPERIMENTAL!) git strands branch (add|rm|reparent|list) [<branch>] [--strand <id>]"),
	N_("(EXPERIMENTAL!) git strands retarget --to <branch> [--strand <id>] [--dry-run]"),
	N_("(EXPERIMENTAL!) git strands rm [<id>] [--archive-first] [--remote <name>] [--force] [--dry-run]"),
	N_("(EXPERIMENTAL!) git strands materialize [<id>] [--ref <refname>] [--sign[=<keyid>]] [--tag <name>] [--push] [--check] [--dry-run]"),
	N_("(EXPERIMENTAL!) git strands archive [<id>] [--branch <branch>] [--no-bundle] [--status <state>] [--delete-forest] [--push] [--dry-run]"),
	N_("(EXPERIMENTAL!) git strands intent (synthesize|show|list|check) [<args>] [--strand <id>]"),
	N_("(EXPERIMENTAL!) git strands push [<branch>...] [--all] [--strand <id>] [--remote <name>] [--set-upstream] [--dry-run]"),
	N_("(EXPERIMENTAL!) git strands fetch [<id>] [--all] [--target <branch>] [--remote <name>] [--prune] [--checkout <branch>] [--dry-run]"),
	N_("(EXPERIMENTAL!) git strands talk (say|log|mbox|thread) [<args>] [--strand <id>]"),
	N_("(EXPERIMENTAL!) git strands list [--target <branch>] [--mine] [--status <state>] [--archived] [--format <fmt>]"),
	N_("(EXPERIMENTAL!) git strands show [<id>] [--tree] [--branches] [--conversation] [--intents]"),
	N_("(EXPERIMENTAL!) git strands status [<id>] [--drift] [--branches] [--unread] [--check]"),
	NULL
};

static char *head_branch(struct repository *repo)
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

static int branch_tip(struct repository *repo, const char *branch,
		      struct object_id *oid)
{
	struct strbuf ref = STRBUF_INIT;
	int found;

	strbuf_addf(&ref, "refs/heads/%s", branch);
	found = !!refs_resolve_ref_unsafe(get_main_ref_store(repo), ref.buf,
					  RESOLVE_REF_READING, oid, NULL);
	strbuf_release(&ref);
	return found;
}

/* "Name <email>" from the configured identity, for a message From header. */
static char *author_ident(void)
{
	return xstrfmt("%s <%s>", ident_default_name(), ident_default_email());
}

/* An RFC2822 timestamp for now, in UTC for stability. */
static char *message_date(void)
{
	return xstrdup(show_date(time(NULL), 0, DATE_MODE(RFC2822)));
}

/* The first non-empty line of `body`, used as a default Subject. */
static void first_body_line(const char *body, struct strbuf *out)
{
	const char *p = body;
	const char *eol;

	while (*p == '\n')
		p++;
	eol = strchrnul(p, '\n');
	strbuf_add(out, p, eol - p);
	strbuf_trim(out);
	if (!out->len)
		strbuf_addstr(out, "(no subject)");
}

/* Resolve a remote by name (default origin), dying if it is unusable. */
static struct remote *strand_remote(const char *remote_name)
{
	struct remote *remote = remote_get(remote_name ? remote_name : "origin");

	if (!remote || !remote->url.nr)
		die(_("no configured remote '%s'"),
		    remote_name ? remote_name : "origin");
	return remote;
}

/* Push `rs` to `remote_name`, dying on transport failure. */
static void transport_push_namespace(struct repository *repo,
				     const char *remote_name, struct refspec *rs)
{
	struct remote *remote = strand_remote(remote_name);
	struct transport *transport = transport_get(remote, remote->url.v[0]);
	unsigned int reject = 0;
	int err;

	err = transport_push(repo, transport, rs, 0, &reject);
	err |= transport_disconnect(transport);
	if (err)
		die(_("failed to push to '%s'"), remote->name);
}

/* Extract the strand id from a refs/strands/<id>/... ref name, or NULL. */
static char *id_from_strand_ref(const char *refname)
{
	const char *rest, *slash;

	if (!skip_prefix(refname, STRAND_REF_PREFIX, &rest))
		return NULL;
	slash = strchr(rest, '/');
	if (!slash)
		return NULL;
	return xstrndup(rest, slash - rest);
}

/*
 * Resolve the strand a command acts on: an explicit positional <id>, else
 * --strand <id>, else inference from HEAD.  Dies with a clear message when
 * the strand cannot be resolved.
 */
static char *resolve_strand(struct repository *repo, const char *positional,
			    const char *opt_strand)
{
	const char *explicit_id = positional ? positional : opt_strand;
	struct string_list candidates = STRING_LIST_INIT_DUP;
	char *id;
	int n;

	if (explicit_id) {
		if (!strand_exists(repo, explicit_id))
			die(_("no such strand: '%s'"), explicit_id);
		return xstrdup(explicit_id);
	}

	n = strand_infer_from_head(repo, &candidates);
	if (n == 0) {
		string_list_clear(&candidates, 0);
		die(_("not in a strand; use <id> or --strand"));
	}
	if (n > 1) {
		struct strbuf list = STRBUF_INIT;
		size_t i;
		for (i = 0; i < candidates.nr; i++)
			strbuf_addf(&list, "%s%s", i ? ", " : "",
				    candidates.items[i].string);
		die(_("ambiguous strand; candidates: %s"), list.buf);
	}
	id = xstrdup(candidates.items[0].string);
	string_list_clear(&candidates, 0);
	return id;
}

static char *slugify(const char *name)
{
	struct strbuf sb = STRBUF_INIT;
	int prev_dash = 1; /* trims leading dashes */

	for (; name && *name; name++) {
		int c = *name;
		if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) {
			strbuf_addch(&sb, c);
			prev_dash = 0;
		} else if (c >= 'A' && c <= 'Z') {
			strbuf_addch(&sb, c - 'A' + 'a');
			prev_dash = 0;
		} else if (!prev_dash) {
			strbuf_addch(&sb, '-');
			prev_dash = 1;
		}
	}
	while (sb.len && sb.buf[sb.len - 1] == '-')
		strbuf_setlen(&sb, sb.len - 1);
	if (!sb.len)
		strbuf_addstr(&sb, "strand");
	return strbuf_detach(&sb, NULL);
}

static char *generate_id(struct repository *repo, const char *name)
{
	char *base = slugify(name);
	char *id = xstrdup(base);
	int counter = 1;

	while (strand_exists(repo, id)) {
		free(id);
		id = xstrfmt("%s-%d", base, ++counter);
	}
	free(base);
	return id;
}

static int subcmd_new(int argc, const char **argv, const char *prefix,
		      struct repository *repo)
{
	char *target = NULL, *branch = NULL, *id = NULL;
	const char *opt_target = NULL, *opt_id = NULL, *opt_name = NULL;
	const char *opt_branch = NULL, *opt_message = NULL, *opt_remote = NULL;
	struct string_list intents = STRING_LIST_INIT_DUP;
	struct strand_meta meta = STRAND_META_INIT;
	struct strbuf frag = STRBUF_INIT;
	struct strand_ref_plan plan = STRAND_REF_PLAN_INIT;
	struct object_id target_oid, branch_oid, meta_oid;
	size_t i;
	struct strbuf ref = STRBUF_INIT;
	int dry_run = 0;
	struct option options[] = {
		OPT_STRING('t', "target", &opt_target, N_("branch"),
			   N_("merges-to target branch")),
		OPT_STRING(0, "id", &opt_id, N_("id"), N_("explicit strand id")),
		OPT_STRING('n', "name", &opt_name, N_("name"),
			   N_("human-readable name")),
		OPT_STRING('b', "branch", &opt_branch, N_("branch"),
			   N_("root branch to seed the forest")),
		OPT_STRING_LIST(0, "intent", &intents, N_("path"),
				N_("reference an intent the strand owns")),
		OPT_STRING('m', "message", &opt_message, N_("md"),
			   N_("opening conversation message")),
		OPT_STRING(0, "remote", &opt_remote, N_("name"),
			   N_("also push the new namespace to this remote")),
		OPT_BOOL(0, "dry-run", &dry_run,
			 N_("print the refs that would be created; write nothing")),
		OPT_END()
	};

	argc = parse_options(argc, argv, prefix, options, strands_usage, 0);
	if (argc)
		die(_("git strands new takes no positional arguments"));

	/* id: explicit and validated, or generated from the name. */
	if (opt_id) {
		if (strand_id_valid(opt_id))
			die(_("invalid strand id: '%s'"), opt_id);
		id = xstrdup(opt_id);
	} else if (opt_name) {
		id = generate_id(repo, opt_name);
	} else {
		die(_("provide --id or --name"));
	}
	if (strand_exists(repo, id))
		die(_("strand '%s' already exists"), id);

	/* target: explicit or the repository's default branch. */
	target = opt_target ? xstrdup(opt_target)
			    : repo_default_branch_name(repo, 0);
	if (!target || !branch_tip(repo, target, &target_oid))
		die(_("target '%s' is not a branch"), target ? target : "");

	/* root branch: explicit or the current HEAD branch. */
	branch = opt_branch ? xstrdup(opt_branch) : head_branch(repo);
	if (!branch)
		die(_("no root branch: detached HEAD, pass --branch"));
	if (!branch_tip(repo, branch, &branch_oid))
		die(_("--branch '%s' does not resolve"), branch);

	/* Assemble the initial meta payload: root fragment + optional message. */
	meta.id = xstrdup(id);
	meta.name = opt_name ? xstrdup(opt_name) : NULL;
	for (i = 0; i < intents.nr; i++)
		string_list_append(&meta.intents, intents.items[i].string);

	strand_branch_fragment_write(&frag, NULL, "root");
	strand_meta_set_fragment(&meta, branch, frag.buf);

	if (opt_message) {
		struct strbuf blob = STRBUF_INIT, msgid = STRBUF_INIT;
		struct strbuf path = STRBUF_INIT, subject = STRBUF_INIT;
		char *from = author_ident();
		char *date = message_date();

		first_body_line(opt_message, &subject);
		strand_message_format(repo, id, from, date, subject.buf, NULL,
				      NULL, NULL, opt_message, &blob, &msgid,
				      &path);
		strand_meta_set_path(&meta, path.buf, blob.buf);

		strbuf_release(&blob);
		strbuf_release(&msgid);
		strbuf_release(&path);
		strbuf_release(&subject);
		free(from);
		free(date);
	}

	strand_meta_write(repo, &meta, NULL, &meta_oid);

	strand_ref_for(&ref, id, target);
	strand_plan_create(&plan, ref.buf, &target_oid);
	strand_ref_head(&ref, id, branch);
	strand_plan_create(&plan, ref.buf, &branch_oid);
	strand_ref_meta(&ref, id);
	strand_plan_create(&plan, ref.buf, &meta_oid);

	if (dry_run) {
		strand_plan_print(&plan);
	} else {
		strand_plan_commit(repo, &plan, "strands: new");
		if (opt_remote) {
			struct refspec rs = REFSPEC_INIT_PUSH;
			refspec_appendf(&rs, "refs/strands/%s/*:refs/strands/%s/*",
					id, id);
			transport_push_namespace(repo, opt_remote, &rs);
			refspec_clear(&rs);
		}
	}

	printf("%s\n", id);

	strand_plan_release(&plan);
	strbuf_release(&ref);
	strbuf_release(&frag);
	strand_meta_release(&meta);
	string_list_clear(&intents, 0);
	free(id);
	free(target);
	free(branch);
	return 0;
}

/* Load a strand's ref forest or die. */
static void load_strand_or_die(struct repository *repo, const char *id,
			       struct strand *s)
{
	if (strand_load(repo, id, s))
		die(_("unable to load strand '%s'"), id);
}

/* Load a strand's editable meta payload or die. */
static void load_meta_or_die(struct repository *repo, const struct strand *s,
			     struct strand_meta *meta)
{
	if (strand_meta_load(repo, s, meta))
		die(_("strand '%s' has no meta commit"), s->id);
}

static int branch_add(int argc, const char **argv, const char *prefix,
		      struct repository *repo)
{
	const char *opt_parent = NULL, *opt_strand = NULL;
	int dry_run = 0;
	struct option options[] = {
		OPT_STRING('p', "parent", &opt_parent, N_("branch"),
			   N_("parent branch within the strand")),
		OPT_STRING(0, "strand", &opt_strand, N_("id"),
			   N_("strand to act on")),
		OPT_BOOL(0, "dry-run", &dry_run,
			 N_("print the refs that would change; write nothing")),
		OPT_END()
	};
	struct strand s = STRAND_INIT;
	struct strand_meta meta = STRAND_META_INIT;
	struct strand_ref_plan plan = STRAND_REF_PLAN_INIT;
	struct strbuf frag = STRBUF_INIT;
	struct strbuf ref = STRBUF_INIT;
	struct object_id tip, new_meta;
	const char *branch;
	char *id;

	argc = parse_options(argc, argv, prefix, options, strands_usage, 0);
	if (argc != 1)
		die(_("git strands branch add takes one branch"));
	branch = argv[0];

	id = resolve_strand(repo, NULL, opt_strand);
	load_strand_or_die(repo, id, &s);
	load_meta_or_die(repo, &s, &meta);

	if (strand_find_branch(&s, branch))
		die(_("branch '%s' is already in the strand"), branch);
	if (!branch_tip(repo, branch, &tip))
		die(_("no branch named '%s'"), branch);
	if (opt_parent && !strand_find_branch(&s, opt_parent))
		die(_("parent '%s' is not in the strand"), opt_parent);

	strand_branch_fragment_write(&frag, opt_parent,
				     opt_parent ? "child" : "root");
	strand_meta_set_fragment(&meta, branch, frag.buf);
	strand_meta_write(repo, &meta, &s.meta_oid, &new_meta);

	strand_ref_head(&ref, id, branch);
	strand_plan_create(&plan, ref.buf, &tip);
	strand_ref_meta(&ref, id);
	strand_plan_update(&plan, ref.buf, &new_meta, &s.meta_oid);

	if (dry_run)
		strand_plan_print(&plan);
	else
		strand_plan_commit(repo, &plan, "strands: branch add");

	strand_plan_release(&plan);
	strbuf_release(&frag);
	strbuf_release(&ref);
	strand_meta_release(&meta);
	strand_release(&s);
	free(id);
	return 0;
}

static int branch_rm(int argc, const char **argv, const char *prefix,
		     struct repository *repo)
{
	const char *opt_strand = NULL;
	int dry_run = 0;
	struct option options[] = {
		OPT_STRING(0, "strand", &opt_strand, N_("id"),
			   N_("strand to act on")),
		OPT_BOOL(0, "dry-run", &dry_run,
			 N_("print the refs that would change; write nothing")),
		OPT_END()
	};
	struct strand s = STRAND_INIT;
	struct strand_meta meta = STRAND_META_INIT;
	struct strand_ref_plan plan = STRAND_REF_PLAN_INIT;
	struct strbuf ref = STRBUF_INIT;
	struct strand_branch *b;
	struct object_id new_meta;
	const char *branch;
	char *id;
	size_t i;

	argc = parse_options(argc, argv, prefix, options, strands_usage, 0);
	if (argc != 1)
		die(_("git strands branch rm takes one branch"));
	branch = argv[0];

	id = resolve_strand(repo, NULL, opt_strand);
	load_strand_or_die(repo, id, &s);
	load_meta_or_die(repo, &s, &meta);

	b = strand_find_branch(&s, branch);
	if (!b)
		die(_("branch '%s' is not in the strand"), branch);

	for (i = 0; i < s.branches_nr; i++) {
		const char *fc = strand_meta_fragment(&meta, s.branches[i].name);
		char *parent = fc ? strand_fragment_parent(fc) : NULL;
		int is_child = parent && !strcmp(parent, branch);
		free(parent);
		if (is_child)
			die(_("branch '%s' has children; reparent them first"),
			    branch);
	}

	strand_meta_remove_fragment(&meta, branch);
	strand_meta_write(repo, &meta, &s.meta_oid, &new_meta);

	strand_ref_head(&ref, id, branch);
	strand_plan_delete(&plan, ref.buf, &b->oid);
	strand_ref_meta(&ref, id);
	strand_plan_update(&plan, ref.buf, &new_meta, &s.meta_oid);

	if (dry_run)
		strand_plan_print(&plan);
	else
		strand_plan_commit(repo, &plan, "strands: branch rm");

	strand_plan_release(&plan);
	strbuf_release(&ref);
	strand_meta_release(&meta);
	strand_release(&s);
	free(id);
	return 0;
}

static int branch_reparent(int argc, const char **argv, const char *prefix,
			   struct repository *repo)
{
	const char *opt_onto = NULL, *opt_strand = NULL;
	int dry_run = 0;
	struct option options[] = {
		OPT_STRING(0, "onto", &opt_onto, N_("branch"),
			   N_("new parent branch")),
		OPT_STRING(0, "strand", &opt_strand, N_("id"),
			   N_("strand to act on")),
		OPT_BOOL(0, "dry-run", &dry_run,
			 N_("print the refs that would change; write nothing")),
		OPT_END()
	};
	struct strand s = STRAND_INIT;
	struct strand_meta meta = STRAND_META_INIT;
	struct strand_ref_plan plan = STRAND_REF_PLAN_INIT;
	struct strbuf frag = STRBUF_INIT;
	struct strbuf ref = STRBUF_INIT;
	struct object_id new_meta;
	const char *branch;
	char *walk, *id;
	size_t guard;

	argc = parse_options(argc, argv, prefix, options, strands_usage, 0);
	if (argc != 1)
		die(_("git strands branch reparent takes one branch"));
	if (!opt_onto)
		die(_("reparent requires --onto <branch>"));
	branch = argv[0];

	id = resolve_strand(repo, NULL, opt_strand);
	load_strand_or_die(repo, id, &s);
	load_meta_or_die(repo, &s, &meta);

	if (!strand_find_branch(&s, branch))
		die(_("branch '%s' is not in the strand"), branch);
	if (!strand_find_branch(&s, opt_onto))
		die(_("parent '%s' is not in the strand"), opt_onto);
	if (!strcmp(branch, opt_onto))
		die(_("a branch cannot be its own parent (cycle)"));

	/* Walking up from the new parent must not reach the branch. */
	walk = xstrdup(opt_onto);
	for (guard = 0; guard <= meta.entries.nr; guard++) {
		const char *fc = strand_meta_fragment(&meta, walk);
		char *parent = fc ? strand_fragment_parent(fc) : NULL;
		if (!parent)
			break;
		if (!strcmp(parent, branch)) {
			free(parent);
			free(walk);
			die(_("reparenting '%s' onto '%s' would create a cycle"),
			    branch, opt_onto);
		}
		free(walk);
		walk = parent;
	}
	free(walk);

	strand_branch_fragment_write(&frag, opt_onto, "child");
	strand_meta_set_fragment(&meta, branch, frag.buf);
	strand_meta_write(repo, &meta, &s.meta_oid, &new_meta);

	strand_ref_meta(&ref, id);
	strand_plan_update(&plan, ref.buf, &new_meta, &s.meta_oid);

	if (dry_run)
		strand_plan_print(&plan);
	else
		strand_plan_commit(repo, &plan, "strands: branch reparent");

	strand_plan_release(&plan);
	strbuf_release(&frag);
	strbuf_release(&ref);
	strand_meta_release(&meta);
	strand_release(&s);
	free(id);
	return 0;
}

static void print_tree(const struct strand_meta *meta, struct string_list *all,
		       const char *branch, int depth)
{
	size_t i;
	int d;

	for (d = 0; d < depth; d++)
		fputs("  ", stdout);
	printf("%s\n", branch);

	for (i = 0; i < all->nr; i++) {
		const char *cand = all->items[i].string;
		const char *fc = strand_meta_fragment(meta, cand);
		char *parent = fc ? strand_fragment_parent(fc) : NULL;
		if (parent && !strcmp(parent, branch))
			print_tree(meta, all, cand, depth + 1);
		free(parent);
	}
}

static int branch_list(int argc, const char **argv, const char *prefix,
		       struct repository *repo)
{
	const char *opt_strand = NULL;
	int tree = 0;
	struct option options[] = {
		OPT_STRING(0, "strand", &opt_strand, N_("id"),
			   N_("strand to act on")),
		OPT_BOOL(0, "tree", &tree, N_("show parent/child topology")),
		OPT_END()
	};
	struct strand s = STRAND_INIT;
	struct strand_meta meta = STRAND_META_INIT;
	struct string_list all = STRING_LIST_INIT_DUP;
	char *id;
	size_t i;

	argc = parse_options(argc, argv, prefix, options, strands_usage, 0);
	if (argc)
		die(_("git strands branch list takes no arguments"));

	id = resolve_strand(repo, NULL, opt_strand);
	load_strand_or_die(repo, id, &s);
	load_meta_or_die(repo, &s, &meta);

	for (i = 0; i < s.branches_nr; i++)
		string_list_insert(&all, s.branches[i].name);

	if (!tree) {
		for (i = 0; i < all.nr; i++)
			printf("%s\n", all.items[i].string);
	} else {
		for (i = 0; i < all.nr; i++) {
			const char *cand = all.items[i].string;
			const char *fc = strand_meta_fragment(&meta, cand);
			char *parent = fc ? strand_fragment_parent(fc) : NULL;
			int is_root = !parent ||
				      !strand_meta_fragment(&meta, parent);
			free(parent);
			if (is_root)
				print_tree(&meta, &all, cand, 0);
		}
	}

	string_list_clear(&all, 0);
	strand_meta_release(&meta);
	strand_release(&s);
	free(id);
	return 0;
}

static int subcmd_branch(int argc, const char **argv, const char *prefix,
			 struct repository *repo)
{
	parse_opt_subcommand_fn *fn = NULL;
	struct option options[] = {
		OPT_SUBCOMMAND("add", &fn, branch_add),
		OPT_SUBCOMMAND("rm", &fn, branch_rm),
		OPT_SUBCOMMAND("reparent", &fn, branch_reparent),
		OPT_SUBCOMMAND("list", &fn, branch_list),
		OPT_END()
	};

	argc = parse_options(argc, argv, prefix, options, strands_usage, 0);
	return fn(argc, argv, prefix, repo);
}

static int subcmd_retarget(int argc, const char **argv, const char *prefix,
			   struct repository *repo)
{
	const char *opt_to = NULL, *opt_strand = NULL;
	int dry_run = 0;
	struct option options[] = {
		OPT_STRING(0, "to", &opt_to, N_("branch"),
			   N_("new merges-to target")),
		OPT_STRING(0, "strand", &opt_strand, N_("id"),
			   N_("strand to act on")),
		OPT_BOOL(0, "dry-run", &dry_run,
			 N_("print the refs that would change; write nothing")),
		OPT_END()
	};
	struct strand s = STRAND_INIT;
	struct strand_ref_plan plan = STRAND_REF_PLAN_INIT;
	struct strbuf ref = STRBUF_INIT;
	struct object_id new_tip, old_for;
	char *id;

	argc = parse_options(argc, argv, prefix, options, strands_usage, 0);
	if (argc)
		die(_("git strands retarget takes no positional arguments"));
	if (!opt_to)
		die(_("retarget requires --to <branch>"));

	id = resolve_strand(repo, NULL, opt_strand);
	load_strand_or_die(repo, id, &s);
	if (!s.target)
		die(_("strand '%s' has no target"), id);
	if (!branch_tip(repo, opt_to, &new_tip))
		die(_("target '%s' is not a branch"), opt_to);

	if (strcmp(s.target, opt_to)) {
		strand_ref_for(&ref, id, s.target);
		if (refs_resolve_ref_unsafe(get_main_ref_store(repo), ref.buf,
					    RESOLVE_REF_READING, &old_for, NULL))
			strand_plan_delete(&plan, ref.buf, &old_for);
		strand_ref_for(&ref, id, opt_to);
		strand_plan_create(&plan, ref.buf, &new_tip);

		if (dry_run)
			strand_plan_print(&plan);
		else
			strand_plan_commit(repo, &plan, "strands: retarget");
	}

	strand_plan_release(&plan);
	strbuf_release(&ref);
	strand_release(&s);
	free(id);
	return 0;
}

struct collect_delete {
	struct strand_ref_plan *plan;
};

static int collect_delete_cb(const struct reference *ref, void *cb_data)
{
	struct collect_delete *c = cb_data;
	strand_plan_delete(c->plan, ref->name, ref->oid);
	return 0;
}

static int subcmd_rm(int argc, const char **argv, const char *prefix,
		     struct repository *repo)
{
	const char *opt_strand = NULL, *opt_remote = NULL;
	int force = 0, dry_run = 0, archive_first = 0;
	struct option options[] = {
		OPT_STRING(0, "strand", &opt_strand, N_("id"),
			   N_("strand to act on")),
		OPT_BOOL('f', "force", &force,
			 N_("delete even if branches are unmerged")),
		OPT_BOOL(0, "archive-first", &archive_first,
			 N_("archive the strand before deleting it")),
		OPT_STRING(0, "remote", &opt_remote, N_("name"),
			   N_("also delete the strand on this remote")),
		OPT_BOOL(0, "dry-run", &dry_run,
			 N_("print the refs that would change; write nothing")),
		OPT_END()
	};
	struct strand s = STRAND_INIT;
	struct strand_ref_plan plan = STRAND_REF_PLAN_INIT;
	struct collect_delete cd = { .plan = &plan };
	struct refs_for_each_ref_options iter = { 0 };
	struct strbuf prefix_buf = STRBUF_INIT;
	const char *positional;
	char *id;

	argc = parse_options(argc, argv, prefix, options, strands_usage, 0);
	positional = argc ? argv[0] : NULL;

	id = resolve_strand(repo, positional, opt_strand);
	load_strand_or_die(repo, id, &s);

	if (!force && s.target) {
		struct object_id target_tip;
		if (branch_tip(repo, s.target, &target_tip)) {
			struct strbuf unmerged = STRBUF_INIT;
			size_t i;
			for (i = 0; i < s.branches_nr; i++)
				if (!strand_branch_merged(repo, &s.branches[i].oid,
							  &target_tip))
					strbuf_addf(&unmerged, "%s%s",
						    unmerged.len ? ", " : "",
						    s.branches[i].name);
			if (unmerged.len)
				die(_("strand '%s' has unmerged branches (%s); "
				      "use --force"), id, unmerged.buf);
			strbuf_release(&unmerged);
		}
	}

	if (archive_first && !dry_run) {
		struct strand_meta meta = STRAND_META_INIT;
		struct strand_ref_plan mp = STRAND_REF_PLAN_INIT;
		struct object_id commit, parent;
		int have_parent;
		load_meta_or_die(repo, &s, &meta);
		have_parent = !!refs_resolve_ref_unsafe(get_main_ref_store(repo),
							"refs/meta/strands",
							RESOLVE_REF_READING,
							&parent, NULL);
		strand_archive(repo, &s, &meta, force ? "abandoned" : "merged", 1,
			       have_parent, &parent, &commit);
		if (have_parent)
			strand_plan_update(&mp, "refs/meta/strands", &commit,
					   &parent);
		else
			strand_plan_create(&mp, "refs/meta/strands", &commit);
		strand_plan_commit(repo, &mp, "strands: rm --archive-first");
		strand_plan_release(&mp);
		strand_meta_release(&meta);
	}

	strbuf_addf(&prefix_buf, "%s%s/", STRAND_REF_PREFIX, id);
	iter.prefix = prefix_buf.buf;
	refs_for_each_ref_ext(get_main_ref_store(repo), collect_delete_cb, &cd,
			      &iter);

	if (dry_run) {
		strand_plan_print(&plan);
	} else {
		strand_plan_commit(repo, &plan, "strands: rm");
		if (opt_remote) {
			struct refspec rs = REFSPEC_INIT_PUSH;
			refspec_appendf(&rs, ":refs/strands/%s/*", id);
			transport_push_namespace(repo, opt_remote, &rs);
			refspec_clear(&rs);
		}
	}

	strand_plan_release(&plan);
	strbuf_release(&prefix_buf);
	strand_release(&s);
	free(id);
	return 0;
}

static int talk_say(int argc, const char **argv, const char *prefix,
		    struct repository *repo)
{
	const char *opt_message = NULL, *opt_file = NULL, *opt_in_reply_to = NULL;
	const char *opt_about = NULL, *opt_subject = NULL, *opt_strand = NULL;
	int dry_run = 0;
	struct option options[] = {
		OPT_STRING('m', "message", &opt_message, N_("md"),
			   N_("message body")),
		OPT_STRING('F', "file", &opt_file, N_("path"),
			   N_("read the message body from a file")),
		OPT_STRING(0, "in-reply-to", &opt_in_reply_to, N_("msg-id"),
			   N_("thread this message under another")),
		OPT_STRING(0, "about", &opt_about, N_("ref"),
			   N_("branch, commit, or path:line the message is about")),
		OPT_STRING(0, "subject", &opt_subject, N_("subject"),
			   N_("message subject (defaults to the first body line)")),
		OPT_STRING(0, "strand", &opt_strand, N_("id"),
			   N_("strand to act on")),
		OPT_BOOL(0, "dry-run", &dry_run,
			 N_("print the refs that would change; write nothing")),
		OPT_END()
	};
	struct strand s = STRAND_INIT;
	struct strand_meta meta = STRAND_META_INIT;
	struct strand_ref_plan plan = STRAND_REF_PLAN_INIT;
	struct strbuf bodybuf = STRBUF_INIT, subject = STRBUF_INIT;
	struct strbuf blob = STRBUF_INIT, msgid = STRBUF_INIT, path = STRBUF_INIT;
	struct strbuf ref = STRBUF_INIT;
	char *from = NULL, *date = NULL, *references = NULL, *id = NULL;
	const char *body;
	struct object_id new_meta;

	argc = parse_options(argc, argv, prefix, options, strands_usage, 0);
	if (argc)
		die(_("git strands talk say takes no positional arguments"));
	if (opt_message && opt_file)
		die(_("use only one of --message or --file"));
	if (!opt_message && !opt_file)
		die(_("provide --message or --file"));

	if (opt_file) {
		if (strbuf_read_file(&bodybuf, opt_file, 0) < 0)
			die_errno(_("unable to read '%s'"), opt_file);
		body = bodybuf.buf;
	} else {
		body = opt_message;
	}

	id = resolve_strand(repo, NULL, opt_strand);
	load_strand_or_die(repo, id, &s);
	load_meta_or_die(repo, &s, &meta);

	if (opt_in_reply_to) {
		struct strand_messages msgs = STRAND_MESSAGES_INIT;
		struct strand_message *parent;
		strand_messages_collect(&meta, &msgs);
		parent = strand_messages_find(&msgs, opt_in_reply_to);
		if (!parent)
			die(_("unknown message '%s'"), opt_in_reply_to);
		if (parent->references)
			references = xstrfmt("%s %s", parent->references,
					     opt_in_reply_to);
		else
			references = xstrdup(opt_in_reply_to);
		strand_messages_release(&msgs);
	}

	if (opt_subject)
		strbuf_addstr(&subject, opt_subject);
	else
		first_body_line(body, &subject);

	from = author_ident();
	date = message_date();
	strand_message_format(repo, id, from, date, subject.buf,
			      opt_in_reply_to, references, opt_about, body,
			      &blob, &msgid, &path);

	if (!strand_meta_has_path(&meta, path.buf)) {
		strand_meta_set_path(&meta, path.buf, blob.buf);
		strand_meta_write(repo, &meta, &s.meta_oid, &new_meta);
		strand_ref_meta(&ref, id);
		strand_plan_update(&plan, ref.buf, &new_meta, &s.meta_oid);
		if (dry_run)
			strand_plan_print(&plan);
		else
			strand_plan_commit(repo, &plan, "strands: talk say");
	}

	printf("%s\n", msgid.buf);

	strand_plan_release(&plan);
	strbuf_release(&bodybuf);
	strbuf_release(&subject);
	strbuf_release(&blob);
	strbuf_release(&msgid);
	strbuf_release(&path);
	strbuf_release(&ref);
	free(from);
	free(date);
	free(references);
	strand_meta_release(&meta);
	strand_release(&s);
	free(id);
	return 0;
}

static void collect_sorted_messages(struct repository *repo, const char *id,
				    struct strand *s, struct strand_meta *meta,
				    struct strand_messages *msgs)
{
	load_strand_or_die(repo, id, s);
	load_meta_or_die(repo, s, meta);
	strand_messages_collect(meta, msgs);
	strand_messages_thread_sort(msgs);
}

static int talk_mbox(int argc, const char **argv, const char *prefix,
		     struct repository *repo)
{
	const char *opt_output = NULL, *opt_strand = NULL;
	struct option options[] = {
		OPT_STRING('o', "output", &opt_output, N_("path"),
			   N_("write the mbox to a file instead of stdout")),
		OPT_STRING(0, "strand", &opt_strand, N_("id"),
			   N_("strand to act on")),
		OPT_END()
	};
	struct strand s = STRAND_INIT;
	struct strand_meta meta = STRAND_META_INIT;
	struct strand_messages msgs = STRAND_MESSAGES_INIT;
	struct strbuf out = STRBUF_INIT;
	char *id;

	argc = parse_options(argc, argv, prefix, options, strands_usage, 0);
	if (argc)
		die(_("git strands talk mbox takes no positional arguments"));

	id = resolve_strand(repo, NULL, opt_strand);
	collect_sorted_messages(repo, id, &s, &meta, &msgs);
	strand_mbox_write(&msgs, &out);

	if (opt_output)
		write_file_buf(opt_output, out.buf, out.len);
	else
		fwrite(out.buf, 1, out.len, stdout);

	strbuf_release(&out);
	strand_messages_release(&msgs);
	strand_meta_release(&meta);
	strand_release(&s);
	free(id);
	return 0;
}

static int talk_log(int argc, const char **argv, const char *prefix,
		    struct repository *repo)
{
	const char *opt_strand = NULL;
	int oneline = 0;
	struct option options[] = {
		OPT_BOOL(0, "oneline", &oneline, N_("one line per message")),
		OPT_STRING(0, "strand", &opt_strand, N_("id"),
			   N_("strand to act on")),
		OPT_END()
	};
	struct strand s = STRAND_INIT;
	struct strand_meta meta = STRAND_META_INIT;
	struct strand_messages msgs = STRAND_MESSAGES_INIT;
	char *id;
	size_t i;

	argc = parse_options(argc, argv, prefix, options, strands_usage, 0);
	if (argc)
		die(_("git strands talk log takes no positional arguments"));

	id = resolve_strand(repo, NULL, opt_strand);
	collect_sorted_messages(repo, id, &s, &meta, &msgs);

	for (i = 0; i < msgs.nr; i++) {
		const struct strand_message *m = &msgs.items[i];
		int pad = m->depth * 2;
		if (oneline)
			printf("%*s%s %s\n", pad, "", m->msgid ? m->msgid : "",
			       m->subject ? m->subject : "");
		else
			printf("%*s* %s (%s, %s)\n", pad, "",
			       m->subject ? m->subject : "",
			       m->from ? m->from : "",
			       m->date ? m->date : "");
	}

	strand_messages_release(&msgs);
	strand_meta_release(&meta);
	strand_release(&s);
	free(id);
	return 0;
}

static int talk_thread(int argc, const char **argv, const char *prefix,
		       struct repository *repo)
{
	const char *opt_strand = NULL;
	struct option options[] = {
		OPT_STRING(0, "strand", &opt_strand, N_("id"),
			   N_("strand to act on")),
		OPT_END()
	};
	struct strand s = STRAND_INIT;
	struct strand_meta meta = STRAND_META_INIT;
	struct strand_messages msgs = STRAND_MESSAGES_INIT;
	const char *want;
	char *id;
	size_t i, start = 0;
	int found = 0, root_depth = 0;

	argc = parse_options(argc, argv, prefix, options, strands_usage, 0);
	if (argc != 1)
		die(_("git strands talk thread takes one message id"));
	want = argv[0];

	id = resolve_strand(repo, NULL, opt_strand);
	collect_sorted_messages(repo, id, &s, &meta, &msgs);

	for (i = 0; i < msgs.nr; i++)
		if (msgs.items[i].msgid && !strcmp(msgs.items[i].msgid, want)) {
			start = i;
			root_depth = msgs.items[i].depth;
			found = 1;
			break;
		}
	if (!found)
		die(_("unknown message '%s'"), want);

	/* The DFS order emits a subtree contiguously. */
	for (i = start; i < msgs.nr; i++) {
		const struct strand_message *m = &msgs.items[i];
		if (i > start && m->depth <= root_depth)
			break;
		printf("%*s* %s (%s)\n", (m->depth - root_depth) * 2, "",
		       m->subject ? m->subject : "", m->msgid ? m->msgid : "");
	}

	strand_messages_release(&msgs);
	strand_meta_release(&meta);
	strand_release(&s);
	free(id);
	return 0;
}

static int subcmd_talk(int argc, const char **argv, const char *prefix,
		       struct repository *repo)
{
	parse_opt_subcommand_fn *fn = NULL;
	struct option options[] = {
		OPT_SUBCOMMAND("say", &fn, talk_say),
		OPT_SUBCOMMAND("log", &fn, talk_log),
		OPT_SUBCOMMAND("mbox", &fn, talk_mbox),
		OPT_SUBCOMMAND("thread", &fn, talk_thread),
		OPT_END()
	};

	argc = parse_options(argc, argv, prefix, options, strands_usage, 0);
	return fn(argc, argv, prefix, repo);
}

static int subcmd_push(int argc, const char **argv, const char *prefix,
		       struct repository *repo)
{
	const char *opt_strand = NULL, *opt_remote = NULL;
	int all = 0, set_upstream = 0, dry_run = 0;
	struct option options[] = {
		OPT_STRING(0, "strand", &opt_strand, N_("id"),
			   N_("strand to act on")),
		OPT_STRING(0, "remote", &opt_remote, N_("name"),
			   N_("remote to publish to")),
		OPT_BOOL(0, "all", &all, N_("push every branch in the strand")),
		OPT_BOOL('u', "set-upstream", &set_upstream,
			 N_("record tracking for later plain git push")),
		OPT_BOOL(0, "dry-run", &dry_run,
			 N_("print the refspecs; publish nothing")),
		OPT_END()
	};
	struct strand s = STRAND_INIT;
	struct string_list branches = STRING_LIST_INIT_DUP;
	struct strand_ref_plan plan = STRAND_REF_PLAN_INIT;
	struct refspec rs = REFSPEC_INIT_PUSH;
	struct transport_ls_refs_options ls = TRANSPORT_LS_REFS_OPTIONS_INIT;
	struct remote *remote;
	struct transport *transport;
	const struct ref *remote_refs;
	struct strbuf mirror = STRBUF_INIT;
	char *id;
	size_t i;

	argc = parse_options(argc, argv, prefix, options, strands_usage, 0);

	id = resolve_strand(repo, NULL, opt_strand);
	load_strand_or_die(repo, id, &s);

	if (argc) {
		int j;
		for (j = 0; j < argc; j++)
			string_list_append(&branches, argv[j]);
	} else if (all) {
		for (i = 0; i < s.branches_nr; i++)
			string_list_append(&branches, s.branches[i].name);
	} else {
		char *head = head_branch(repo);
		if (!head)
			die(_("detached HEAD; name a branch or use --all"));
		string_list_append_nodup(&branches, head);
	}

	remote = strand_remote(opt_remote);
	transport = transport_get(remote, remote->url.v[0]);
	remote_refs = transport_get_remote_refs(transport, &ls);

	for (i = 0; i < branches.nr; i++) {
		const char *branch = branches.items[i].string;
		struct strand_branch *b = strand_find_branch(&s, branch);
		const struct ref *rref;
		struct object_id tip;

		if (!b)
			die(_("branch '%s' is not in the strand"), branch);
		if (!branch_tip(repo, branch, &tip))
			die(_("no branch named '%s'"), branch);

		strand_ref_head(&mirror, id, branch);
		rref = get_remote_ref(remote_refs, mirror.buf);
		if (rref && !oideq(&rref->old_oid, &b->oid))
			die(_("stale lease: the remote mirror of '%s' moved; "
			      "fetch first"), branch);

		refspec_appendf(&rs, "+refs/heads/%s:refs/strands/%s/heads/%s",
				branch, id, branch);
		strand_plan_update(&plan, mirror.buf, &tip, &b->oid);
	}

	/* Done reading the advertisement; a push needs a fresh connection. */
	transport_disconnect(transport);

	if (dry_run) {
		for (i = 0; i < (size_t)rs.nr; i++)
			printf("push %s\n", rs.items[i].raw);
	} else {
		struct transport *pusht = transport_get(remote, remote->url.v[0]);
		unsigned int reject = 0;
		int err = transport_push(repo, pusht, &rs,
					 TRANSPORT_PUSH_FORCE, &reject);
		err |= transport_disconnect(pusht);
		if (err)
			die(_("failed to push to '%s'"), remote->name);
		strand_plan_commit(repo, &plan, "strands: push");
		if (set_upstream) {
			for (i = 0; i < branches.nr; i++) {
				const char *branch = branches.items[i].string;
				struct strbuf key = STRBUF_INIT, val = STRBUF_INIT;
				strbuf_addf(&key, "branch.%s.remote", branch);
				repo_config_set_gently(repo, key.buf, remote->name);
				strbuf_reset(&key);
				strbuf_addf(&key, "branch.%s.merge", branch);
				strbuf_addf(&val, "refs/strands/%s/heads/%s", id, branch);
				repo_config_set_gently(repo, key.buf, val.buf);
				strbuf_release(&key);
				strbuf_release(&val);
			}
		}
	}

	refspec_clear(&rs);
	strand_plan_release(&plan);
	transport_ls_refs_options_release(&ls);
	string_list_clear(&branches, 0);
	strbuf_release(&mirror);
	strand_release(&s);
	free(id);
	return 0;
}

/* Collect the strand ids advertised by a remote, optionally by --target. */
static void ids_on_remote(const struct ref *remote_refs, const char *target,
			  struct string_list *ids)
{
	const struct ref *r;
	size_t i;

	for (r = remote_refs; r; r = r->next) {
		char *rid = id_from_strand_ref(r->name);
		if (rid)
			string_list_insert(ids, rid);
		free(rid);
	}
	if (!target)
		return;
	for (i = ids->nr; i-- > 0;) {
		struct strbuf want = STRBUF_INIT;
		const struct ref *rr;
		int found = 0;
		strbuf_addf(&want, "refs/strands/%s/for/%s",
			    ids->items[i].string, target);
		for (rr = remote_refs; rr; rr = rr->next)
			if (!strcmp(rr->name, want.buf)) {
				found = 1;
				break;
			}
		strbuf_release(&want);
		if (!found)
			string_list_remove(ids, ids->items[i].string, 0);
	}
}

struct prune_cb {
	struct strand_ref_plan *plan;
	struct string_list *fetched;
};

static int prune_cb(const struct reference *ref, void *cb_data)
{
	struct prune_cb *p = cb_data;
	if (!string_list_has_string(p->fetched, ref->name))
		strand_plan_delete(p->plan, ref->name, ref->oid);
	return 0;
}

static int subcmd_fetch(int argc, const char **argv, const char *prefix,
			struct repository *repo)
{
	const char *opt_remote = NULL, *opt_target = NULL, *opt_checkout = NULL;
	int all = 0, prune = 0, materialize = 0, dry_run = 0;
	struct option options[] = {
		OPT_STRING(0, "remote", &opt_remote, N_("name"),
			   N_("remote to fetch from")),
		OPT_STRING(0, "target", &opt_target, N_("branch"),
			   N_("fetch every strand that merges to this target")),
		OPT_STRING(0, "checkout", &opt_checkout, N_("branch"),
			   N_("check out a strand branch after fetching")),
		OPT_BOOL(0, "all", &all, N_("fetch every strand on the remote")),
		OPT_BOOL(0, "prune", &prune,
			 N_("delete local strand refs absent upstream")),
		OPT_BOOL(0, "materialize", &materialize,
			 N_("recompute the local handle after fetching")),
		OPT_BOOL(0, "dry-run", &dry_run,
			 N_("print the refspecs; fetch nothing")),
		OPT_END()
	};
	struct string_list ids = STRING_LIST_INIT_DUP;
	struct string_list fetched = STRING_LIST_INIT_DUP;
	struct strand_ref_plan plan = STRAND_REF_PLAN_INIT;
	struct transport_ls_refs_options ls = TRANSPORT_LS_REFS_OPTIONS_INIT;
	struct remote *remote;
	struct transport *transport;
	const struct ref *remote_refs;
	struct ref *ref_map = NULL, **tail = &ref_map, *rm;
	size_t i;

	argc = parse_options(argc, argv, prefix, options, strands_usage, 0);

	if (materialize)
		die(_("--materialize is not yet available"));

	remote = strand_remote(opt_remote);
	transport = transport_get(remote, remote->url.v[0]);
	remote_refs = transport_get_remote_refs(transport, &ls);

	if (argc) {
		int j;
		for (j = 0; j < argc; j++)
			string_list_insert(&ids, argv[j]);
	} else if (all || opt_target) {
		ids_on_remote(remote_refs, opt_target, &ids);
	} else {
		die(_("specify a strand id, --all, or --target"));
	}
	if (!ids.nr)
		die(_("no matching strand on '%s'"), remote->name);

	for (i = 0; i < ids.nr; i++) {
		struct refspec_item spec = { 0 };
		struct strbuf raw = STRBUF_INIT;
		strbuf_addf(&raw, "+refs/strands/%s/*:refs/strands/%s/*",
			    ids.items[i].string, ids.items[i].string);
		if (refspec_item_init_fetch(&spec, raw.buf))
			get_fetch_map(remote_refs, &spec, &tail, 0);
		refspec_item_clear(&spec);
		strbuf_release(&raw);
	}

	if (dry_run) {
		for (i = 0; i < ids.nr; i++)
			printf("fetch +refs/strands/%s/*:refs/strands/%s/*\n",
			       ids.items[i].string, ids.items[i].string);
		transport_disconnect(transport);
		goto done;
	}

	if (transport_fetch_refs(transport, ref_map))
		die(_("failed to fetch from '%s'"), remote->name);

	for (rm = ref_map; rm; rm = rm->next) {
		if (!rm->peer_ref)
			continue;
		strand_plan_update(&plan, rm->peer_ref->name, &rm->old_oid,
				   NULL);
		string_list_insert(&fetched, rm->peer_ref->name);
	}

	if (prune) {
		struct prune_cb pc = { .plan = &plan, .fetched = &fetched };
		for (i = 0; i < ids.nr; i++) {
			struct refs_for_each_ref_options iter = { 0 };
			struct strbuf pfx = STRBUF_INIT;
			strbuf_addf(&pfx, "refs/strands/%s/",
				    ids.items[i].string);
			iter.prefix = pfx.buf;
			refs_for_each_ref_ext(get_main_ref_store(repo), prune_cb,
					      &pc, &iter);
			strbuf_release(&pfx);
		}
	}

	strand_plan_commit(repo, &plan, "strands: fetch");
	transport_disconnect(transport);

	if (opt_checkout) {
		const char *fid = ids.items[0].string;
		struct strbuf mref = STRBUF_INIT, bref = STRBUF_INIT;
		struct object_id tip;
		struct reset_working_tree_options ropts = { 0 };

		strand_ref_head(&mref, fid, opt_checkout);
		if (!refs_resolve_ref_unsafe(get_main_ref_store(repo), mref.buf,
					     RESOLVE_REF_READING, &tip, NULL))
			die(_("branch '%s' is not in the strand"), opt_checkout);
		strbuf_addf(&bref, "refs/heads/%s", opt_checkout);
		refs_update_ref(get_main_ref_store(repo),
				"strands: fetch --checkout", bref.buf, &tip,
				NULL, 0, UPDATE_REFS_DIE_ON_ERR);
		ropts.oid = &tip;
		ropts.branch = bref.buf;
		ropts.flags = RESET_WORKING_TREE_UPDATE_HEAD |
			      RESET_WORKING_TREE_HARD;
		ropts.default_reflog_action = "strands fetch";
		if (reset_working_tree(repo, &ropts))
			die(_("could not check out '%s'"), opt_checkout);
		strbuf_release(&mref);
		strbuf_release(&bref);
	}

done:
	free_refs(ref_map);
	strand_plan_release(&plan);
	transport_ls_refs_options_release(&ls);
	string_list_clear(&ids, 0);
	string_list_clear(&fetched, 0);
	return 0;
}

/* Default tool-mode handle ref for a strand. */
static void default_handle_ref(struct strbuf *sb, const struct strand *s)
{
	strbuf_addf(sb, "refs/strands/for/%s/%s", s->target ? s->target : "",
		    s->id);
}

/* Die unless the forest is self-consistent enough to derive from. */
static void assert_forest_consistent(const struct strand *s,
				     const struct strand_meta *meta)
{
	size_t i;

	if (!s->target)
		die(_("strand '%s' has no target (missing for/<target>)"),
		    s->id);
	for (i = 0; i < s->branches_nr; i++)
		if (!strand_meta_fragment(meta, s->branches[i].name))
			die(_("branch '%s' has no manifest fragment"),
			    s->branches[i].name);
}

static int subcmd_materialize(int argc, const char **argv, const char *prefix,
			      struct repository *repo)
{
	const char *opt_strand = NULL, *opt_ref = NULL, *opt_tag = NULL;
	const char *opt_sign = NULL, *opt_remote = NULL;
	int check = 0, do_push = 0, dry_run = 0;
	struct option options[] = {
		OPT_STRING(0, "strand", &opt_strand, N_("id"),
			   N_("strand to act on")),
		OPT_STRING(0, "ref", &opt_ref, N_("refname"),
			   N_("write the handle to this ref")),
		OPT_BOOL(0, "dry-run", &dry_run,
			 N_("print the ref updates without making them")),
		{ .type = OPTION_STRING, .long_name = "sign",
		  .value = &opt_sign, .argh = N_("keyid"),
		  .help = N_("GPG-sign the strand-commit"),
		  .flags = PARSE_OPT_OPTARG, .defval = (intptr_t)"" },
		OPT_STRING(0, "tag", &opt_tag, N_("name"),
			   N_("also write a tag pointing at the handle")),
		OPT_STRING(0, "remote", &opt_remote, N_("name"),
			   N_("remote for --push")),
		OPT_BOOL(0, "push", &do_push, N_("publish the handle")),
		OPT_BOOL(0, "check", &check,
			 N_("exit non-zero if the handle is stale; write nothing")),
		OPT_END()
	};
	struct strand s = STRAND_INIT;
	struct strand_meta meta = STRAND_META_INIT;
	struct strand_ref_plan plan = STRAND_REF_PLAN_INIT;
	struct strbuf ref = STRBUF_INIT;
	struct object_id commit, cur;
	int have_cur, stale = 0;
	const char *positional;
	char *id;

	argc = parse_options(argc, argv, prefix, options, strands_usage, 0);
	positional = argc ? argv[0] : NULL;

	id = resolve_strand(repo, positional, opt_strand);
	load_strand_or_die(repo, id, &s);
	load_meta_or_die(repo, &s, &meta);
	assert_forest_consistent(&s, &meta);

	strand_materialize(repo, &s, &meta, opt_sign, &commit);

	if (opt_ref)
		strbuf_addstr(&ref, opt_ref);
	else
		default_handle_ref(&ref, &s);

	have_cur = !!refs_resolve_ref_unsafe(get_main_ref_store(repo), ref.buf,
					     RESOLVE_REF_READING, &cur, NULL);
	stale = !have_cur || !oideq(&cur, &commit);

	if (check) {
		printf("%s\n", oid_to_hex(&commit));
		strbuf_release(&ref);
		strand_meta_release(&meta);
		strand_release(&s);
		free(id);
		return stale ? 1 : 0;
	}

	if (stale) {
		if (have_cur)
			strand_plan_update(&plan, ref.buf, &commit, &cur);
		else
			strand_plan_create(&plan, ref.buf, &commit);
	}
	if (opt_tag) {
		struct strbuf tag = STRBUF_INIT;
		struct object_id tagcur;
		int have_tag;
		strbuf_addf(&tag, "refs/tags/%s", opt_tag);
		have_tag = !!refs_resolve_ref_unsafe(get_main_ref_store(repo),
						     tag.buf, RESOLVE_REF_READING,
						     &tagcur, NULL);
		if (have_tag) {
			if (!oideq(&tagcur, &commit))
				strand_plan_update(&plan, tag.buf, &commit,
						   &tagcur);
		} else {
			strand_plan_create(&plan, tag.buf, &commit);
		}
		strbuf_release(&tag);
	}
	if (dry_run) {
		strand_plan_print(&plan);
		strand_plan_release(&plan);
		strbuf_release(&ref);
		strand_meta_release(&meta);
		strand_release(&s);
		free(id);
		return 0;
	}
	if (plan.nr)
		strand_plan_commit(repo, &plan, "strands: materialize");

	if (do_push) {
		struct refspec rs = REFSPEC_INIT_PUSH;
		refspec_appendf(&rs, "+%s:%s", ref.buf, ref.buf);
		if (opt_tag)
			refspec_appendf(&rs, "+refs/tags/%s:refs/tags/%s",
					opt_tag, opt_tag);
		transport_push_namespace(repo, opt_remote, &rs);
		refspec_clear(&rs);
	}

	printf("%s\n", oid_to_hex(&commit));

	strand_plan_release(&plan);
	strbuf_release(&ref);
	strand_meta_release(&meta);
	strand_release(&s);
	free(id);
	return 0;
}

static int subcmd_archive(int argc, const char **argv, const char *prefix,
			  struct repository *repo)
{
	const char *opt_strand = NULL, *opt_branch = NULL, *opt_status = NULL;
	const char *opt_remote = NULL;
	int no_bundle = 0, delete_forest = 0, do_push = 0, dry_run = 0;
	struct option options[] = {
		OPT_STRING(0, "strand", &opt_strand, N_("id"),
			   N_("strand to act on")),
		OPT_BOOL(0, "dry-run", &dry_run,
			 N_("print the ref updates without making them")),
		OPT_STRING(0, "branch", &opt_branch, N_("branch"),
			   N_("meta-branch to write to (default refs/meta/strands)")),
		OPT_STRING(0, "status", &opt_status, N_("state"),
			   N_("record merged or abandoned")),
		OPT_STRING(0, "remote", &opt_remote, N_("name"),
			   N_("remote for --push")),
		OPT_BOOL(0, "no-bundle", &no_bundle,
			 N_("omit the branches bundle")),
		OPT_BOOL(0, "delete-forest", &delete_forest,
			 N_("delete the live forest after archiving")),
		OPT_BOOL(0, "push", &do_push, N_("publish the meta-branch")),
		OPT_END()
	};
	struct strand s = STRAND_INIT;
	struct strand_meta meta = STRAND_META_INIT;
	struct strand_ref_plan plan = STRAND_REF_PLAN_INIT;
	const char *meta_branch, *status;
	struct object_id commit, parent;
	int have_parent;
	const char *positional;
	char *id;

	argc = parse_options(argc, argv, prefix, options, strands_usage, 0);
	positional = argc ? argv[0] : NULL;

	id = resolve_strand(repo, positional, opt_strand);
	load_strand_or_die(repo, id, &s);
	load_meta_or_die(repo, &s, &meta);

	meta_branch = opt_branch ? opt_branch : "refs/meta/strands";
	status = opt_status ? opt_status : "merged";

	if (delete_forest && strcmp(status, "abandoned") && s.target) {
		struct object_id tt;
		if (branch_tip(repo, s.target, &tt)) {
			struct strbuf unmerged = STRBUF_INIT;
			size_t i;
			for (i = 0; i < s.branches_nr; i++)
				if (!strand_branch_merged(repo, &s.branches[i].oid,
							  &tt))
					strbuf_addf(&unmerged, "%s%s",
						    unmerged.len ? ", " : "",
						    s.branches[i].name);
			if (unmerged.len)
				die(_("strand '%s' has unmerged branches (%s); "
				      "use --status abandoned"), id, unmerged.buf);
			strbuf_release(&unmerged);
		}
	}

	have_parent = !!refs_resolve_ref_unsafe(get_main_ref_store(repo),
						meta_branch, RESOLVE_REF_READING,
						&parent, NULL);
	strand_archive(repo, &s, &meta, status, !no_bundle, have_parent,
		       &parent, &commit);

	if (have_parent)
		strand_plan_update(&plan, meta_branch, &commit, &parent);
	else
		strand_plan_create(&plan, meta_branch, &commit);

	if (delete_forest) {
		struct strand_ref_plan dp = STRAND_REF_PLAN_INIT;
		struct collect_delete cd = { .plan = &dp };
		struct refs_for_each_ref_options iter = { 0 };
		struct strbuf pfx = STRBUF_INIT;
		strbuf_addf(&pfx, "%s%s/", STRAND_REF_PREFIX, id);
		iter.prefix = pfx.buf;
		refs_for_each_ref_ext(get_main_ref_store(repo), collect_delete_cb,
				      &cd, &iter);
		if (dry_run) {
			strand_plan_print(&plan);
			strand_plan_print(&dp);
		} else {
			strand_plan_commit(repo, &plan, "strands: archive");
			strand_plan_commit(repo, &dp,
					   "strands: archive --delete-forest");
		}
		strand_plan_release(&dp);
		strbuf_release(&pfx);
	} else if (dry_run) {
		strand_plan_print(&plan);
	} else {
		strand_plan_commit(repo, &plan, "strands: archive");
	}

	if (dry_run) {
		strand_plan_release(&plan);
		strand_meta_release(&meta);
		strand_release(&s);
		free(id);
		return 0;
	}

	if (do_push) {
		struct refspec rs = REFSPEC_INIT_PUSH;
		refspec_appendf(&rs, "+%s:%s", meta_branch, meta_branch);
		transport_push_namespace(repo, opt_remote, &rs);
		refspec_clear(&rs);
	}

	printf("%s\n", oid_to_hex(&commit));

	strand_plan_release(&plan);
	strand_meta_release(&meta);
	strand_release(&s);
	free(id);
	return 0;
}

/* Read the blob at `path` in the tree of commit `oid` into `out`; 0 if present. */
static int read_path_at(struct repository *repo, const struct object_id *oid,
			const char *path, struct strbuf *out)
{
	struct commit *c = lookup_commit(repo, oid);
	struct object_id blob;
	unsigned short mode;
	enum object_type type;
	unsigned long size;
	void *buf;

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

/* Populate each branch's parent from its manifest fragment. */
static void fill_branch_parents(struct strand *s, const struct strand_meta *meta)
{
	size_t i;
	for (i = 0; i < s->branches_nr; i++) {
		const char *frag = strand_meta_fragment(meta, s->branches[i].name);
		free(s->branches[i].parent);
		s->branches[i].parent = frag ? strand_fragment_parent(frag) : NULL;
	}
}

/* Order branch indices parent-before-child. */
static void topo_order(const struct strand *s, size_t *order, size_t *n_out)
{
	size_t n = s->branches_nr, done = 0;
	char *emitted = xcalloc(n, 1);

	while (done < n) {
		int progress = 0;
		size_t i;
		for (i = 0; i < n; i++) {
			struct strand_branch *pb;
			if (emitted[i])
				continue;
			if (s->branches[i].parent &&
			    (pb = strand_find_branch((struct strand *)s,
						     s->branches[i].parent)) &&
			    !emitted[pb - s->branches])
				continue;
			order[done++] = i;
			emitted[i] = 1;
			progress = 1;
		}
		if (!progress) {
			for (i = 0; i < n; i++)
				if (!emitted[i]) {
					order[done++] = i;
					emitted[i] = 1;
				}
		}
	}
	*n_out = done;
	free(emitted);
}

/* Content of `path` at a branch's parent (or `onto` for a root). */
static void parent_version(struct repository *repo, const struct strand *s,
			   const struct strand_branch *b, const char *path,
			   const struct object_id *onto, struct strbuf *out)
{
	struct strand_branch *pb;
	if (b->parent &&
	    (pb = strand_find_branch((struct strand *)s, b->parent)))
		read_path_at(repo, &pb->oid, path, out);
	else
		read_path_at(repo, onto, path, out);
}

/* 1 if branch `a` is an ancestor of branch `b` in the forest topology. */
static int branch_is_ancestor(const struct strand *s, size_t a, size_t b)
{
	const char *p = s->branches[b].parent;
	while (p) {
		struct strand_branch *pb =
			strand_find_branch((struct strand *)s, p);
		if (!pb)
			break;
		if ((size_t)(pb - s->branches) == a)
			return 1;
		p = pb->parent;
	}
	return 0;
}

/* Did branch `i` change `path` versus its parent? */
static int branch_touched(struct repository *repo, const struct strand *s,
			  size_t i, const char *path,
			  const struct object_id *onto)
{
	struct strbuf v = STRBUF_INIT, pv = STRBUF_INIT;
	int touched;
	read_path_at(repo, &s->branches[i].oid, path, &v);
	parent_version(repo, s, &s->branches[i], path, onto, &pv);
	touched = (v.len != pv.len) || memcmp(v.buf, pv.buf, v.len);
	strbuf_release(&v);
	strbuf_release(&pv);
	return touched;
}

/* True when two independent branches edited `path` in parallel. */
static int path_is_parallel(struct repository *repo, const struct strand *s,
			    const char *path, const struct object_id *onto,
			    const size_t *order, size_t n)
{
	size_t i, j;
	for (i = 0; i < n; i++) {
		if (!branch_touched(repo, s, order[i], path, onto))
			continue;
		for (j = i + 1; j < n; j++) {
			if (!branch_touched(repo, s, order[j], path, onto))
				continue;
			if (!branch_is_ancestor(s, order[i], order[j]) &&
			    !branch_is_ancestor(s, order[j], order[i]))
				return 1;
		}
	}
	return 0;
}

static void snapshot_path(struct repository *repo, const struct strand *s,
			  const char *path, const struct object_id *onto,
			  const size_t *order, size_t n, struct strbuf *out)
{
	size_t k;
	strbuf_reset(out);
	read_path_at(repo, onto, path, out);
	for (k = 0; k < n; k++) {
		size_t i = order[k];
		struct strbuf v = STRBUF_INIT, pv = STRBUF_INIT;
		read_path_at(repo, &s->branches[i].oid, path, &v);
		parent_version(repo, s, &s->branches[i], path, onto, &pv);
		if (v.len != pv.len || memcmp(v.buf, pv.buf, v.len)) {
			strbuf_reset(out);
			strbuf_addbuf(out, &v);
		}
		strbuf_release(&v);
		strbuf_release(&pv);
	}
}

/* Returns 1 on a clean merge, 0 on conflict. */
static int replay_path(struct repository *repo, const struct strand *s,
		       const char *path, const struct object_id *onto,
		       const size_t *order, size_t n, struct strbuf *out)
{
	struct index_state idx = INDEX_STATE_INIT(repo);
	struct ll_merge_options opts = LL_MERGE_OPTIONS_INIT;
	struct strbuf acc = STRBUF_INIT;
	size_t k;
	int clean = 1;

	read_path_at(repo, onto, path, &acc);
	for (k = 0; k < n; k++) {
		size_t i = order[k];
		struct strbuf theirs = STRBUF_INIT, anc = STRBUF_INIT;
		mmfile_t a, o, t;
		mmbuffer_t res = { 0 };
		enum ll_merge_result r;

		read_path_at(repo, &s->branches[i].oid, path, &theirs);
		parent_version(repo, s, &s->branches[i], path, onto, &anc);
		a.ptr = anc.buf; a.size = anc.len;
		o.ptr = acc.buf; o.size = acc.len;
		t.ptr = theirs.buf; t.size = theirs.len;
		r = ll_merge(&res, path, &a, "target", &o, "synthesis",
			     &t, s->branches[i].name, &idx, &opts);
		if (r != LL_MERGE_OK)
			clean = 0;
		strbuf_reset(&acc);
		strbuf_add(&acc, res.ptr, res.size);
		free(res.ptr);
		strbuf_release(&theirs);
		strbuf_release(&anc);
	}
	strbuf_reset(out);
	strbuf_addbuf(out, &acc);
	strbuf_release(&acc);
	release_index(&idx);
	return clean;
}

enum synth_method { SYNTH_SNAPSHOT, SYNTH_REPLAY, SYNTH_REGENERATE };

static enum synth_method parse_method(const char *m)
{
	if (!strcmp(m, "snapshot"))
		return SYNTH_SNAPSHOT;
	if (!strcmp(m, "replay"))
		return SYNTH_REPLAY;
	if (!strcmp(m, "regenerate"))
		return SYNTH_REGENERATE;
	die(_("unknown synthesis method '%s'"), m);
}

/* Run strands.regenerateCommand for `path`; dies if unset. */
static void regenerate_path(struct repository *repo, const char *id,
			    const char *path, struct strbuf *out)
{
	struct child_process cp = CHILD_PROCESS_INIT;
	char *cmd = NULL;

	if (repo_config_get_string(repo, "strands.regeneratecommand", &cmd) ||
	    !cmd || !*cmd)
		die(_("no generator configured (set strands.regenerateCommand)"));

	strvec_push(&cp.args, cmd);
	strvec_pushf(&cp.env, "GIT_STRAND_ID=%s", id);
	strvec_pushf(&cp.env, "GIT_STRAND_INTENT_PATH=%s", path);
	cp.use_shell = 1;
	if (capture_command(&cp, out, 0))
		die(_("generator failed for intent '%s'"), path);
	free(cmd);
}

/* Synthesise one intent path; dies (or returns 0) on an unresolved conflict. */
static int synthesize_one(struct repository *repo, const struct strand *s,
			  const struct strand_meta *meta, const char *path,
			  enum synth_method method, const struct object_id *onto,
			  const size_t *order, size_t n, struct strbuf *out)
{
	int present = 0;
	size_t k;

	if (method == SYNTH_REGENERATE) {
		regenerate_path(repo, s->id, path, out);
		return 1;
	}

	/* the path must exist somewhere in the forest */
	if (!read_path_at(repo, onto, path, out))
		present = 1;
	strbuf_reset(out);
	for (k = 0; k < n && !present; k++) {
		struct strbuf v = STRBUF_INIT;
		if (!read_path_at(repo, &s->branches[order[k]].oid, path, &v))
			present = 1;
		strbuf_release(&v);
	}
	if (!present)
		die(_("intent path '%s' is absent from the forest"), path);
	(void)meta;

	if (method == SYNTH_REPLAY)
		return replay_path(repo, s, path, onto, order, n, out);
	snapshot_path(repo, s, path, onto, order, n, out);
	return 1;
}

/* Resolve the intent paths to operate on into `paths`. */
static void select_intent_paths(const struct strand_meta *meta,
				const char *only, int all,
				struct string_list *paths)
{
	size_t i;
	if (only) {
		string_list_append(paths, only);
		return;
	}
	for (i = 0; i < meta->intents.nr; i++)
		string_list_append(paths, meta->intents.items[i].string);
	if (!paths->nr && !all)
		die(_("the strand references no intents; use --path"));
}

static enum synth_method resolve_method(struct repository *repo,
					const struct strand *s, const char *only,
					const char *opt_method,
					const struct object_id *onto,
					const size_t *order, size_t n)
{
	if (opt_method)
		return parse_method(opt_method);
	/* default: replay when a path was edited in parallel, else snapshot */
	if (only)
		return path_is_parallel(repo, s, only, onto, order, n)
			? SYNTH_REPLAY : SYNTH_SNAPSHOT;
	return SYNTH_SNAPSHOT;
}

static int intent_synthesize(int argc, const char **argv, const char *prefix,
			     struct repository *repo)
{
	const char *opt_strand = NULL, *opt_method = NULL, *opt_path = NULL;
	const char *opt_onto = NULL;
	int all = 0, write = 0, dry_run = 0;
	struct option options[] = {
		OPT_STRING(0, "method", &opt_method, N_("m"),
			   N_("snapshot, replay, or regenerate")),
		OPT_STRING(0, "path", &opt_path, N_("p"),
			   N_("limit to one intent path")),
		OPT_STRING(0, "onto", &opt_onto, N_("branch"),
			   N_("base synthesis on this branch (default the target)")),
		OPT_BOOL(0, "all", &all, N_("cover every referenced intent")),
		OPT_BOOL(0, "write", &write, N_("store into the meta intents/")),
		OPT_BOOL(0, "dry-run", &dry_run,
			 N_("with --write, print the ref update only")),
		OPT_STRING(0, "strand", &opt_strand, N_("id"),
			   N_("strand to act on")),
		OPT_END()
	};
	struct strand s = STRAND_INIT;
	struct strand_meta meta = STRAND_META_INIT;
	struct string_list paths = STRING_LIST_INIT_DUP;
	struct object_id onto;
	size_t *order, n = 0, i;
	char *id;
	int ret = 0;

	argc = parse_options(argc, argv, prefix, options, strands_usage, 0);

	id = resolve_strand(repo, argc ? argv[0] : NULL, opt_strand);
	load_strand_or_die(repo, id, &s);
	load_meta_or_die(repo, &s, &meta);
	fill_branch_parents(&s, &meta);
	if (!s.target)
		die(_("strand '%s' has no target"), id);
	if (!branch_tip(repo, opt_onto ? opt_onto : s.target, &onto))
		die(_("no branch named '%s'"), opt_onto ? opt_onto : s.target);

	order = xcalloc(s.branches_nr ? s.branches_nr : 1, sizeof(*order));
	topo_order(&s, order, &n);
	select_intent_paths(&meta, opt_path, all, &paths);

	for (i = 0; i < paths.nr; i++) {
		const char *path = paths.items[i].string;
		enum synth_method method = resolve_method(repo, &s, opt_path,
							  opt_method, &onto,
							  order, n);
		struct strbuf content = STRBUF_INIT;
		struct strbuf metapath = STRBUF_INIT;
		int clean = synthesize_one(repo, &s, &meta, path, method, &onto,
					  order, n, &content);
		if (!clean) {
			error(_("intent '%s' conflicts under replay"), path);
			ret = 1;
		}
		if (write) {
			strbuf_addf(&metapath, "intents/%s", path);
			strand_meta_set_path(&meta, metapath.buf, content.buf);
		} else {
			fwrite(content.buf, 1, content.len, stdout);
		}
		strbuf_release(&content);
		strbuf_release(&metapath);
	}

	if (write && !ret) {
		struct object_id new_meta;
		struct strand_ref_plan plan = STRAND_REF_PLAN_INIT;
		struct strbuf ref = STRBUF_INIT;
		strand_meta_write(repo, &meta, &s.meta_oid, &new_meta);
		strand_ref_meta(&ref, id);
		strand_plan_update(&plan, ref.buf, &new_meta, &s.meta_oid);
		if (dry_run)
			strand_plan_print(&plan);
		else
			strand_plan_commit(repo, &plan,
					   "strands: intent synthesize");
		strand_plan_release(&plan);
		strbuf_release(&ref);
	}

	free(order);
	string_list_clear(&paths, 0);
	strand_meta_release(&meta);
	strand_release(&s);
	free(id);
	return ret;
}

static int intent_show(int argc, const char **argv, const char *prefix,
		       struct repository *repo)
{
	const char *opt_strand = NULL;
	struct option options[] = {
		OPT_STRING(0, "strand", &opt_strand, N_("id"),
			   N_("strand to act on")),
		OPT_END()
	};
	struct strand s = STRAND_INIT;
	struct strand_meta meta = STRAND_META_INIT;
	struct strbuf metapath = STRBUF_INIT;
	const char *content;
	char *id;

	argc = parse_options(argc, argv, prefix, options, strands_usage, 0);
	if (argc != 1)
		die(_("git strands intent show takes one path"));

	id = resolve_strand(repo, NULL, opt_strand);
	load_strand_or_die(repo, id, &s);
	load_meta_or_die(repo, &s, &meta);

	strbuf_addf(&metapath, "intents/%s", argv[0]);
	content = strand_meta_get_path(&meta, metapath.buf);
	if (!content)
		die(_("no stored intent at '%s'"), argv[0]);
	fputs(content, stdout);

	strbuf_release(&metapath);
	strand_meta_release(&meta);
	strand_release(&s);
	free(id);
	return 0;
}

static int intent_list(int argc, const char **argv, const char *prefix,
		       struct repository *repo)
{
	const char *opt_strand = NULL;
	struct option options[] = {
		OPT_STRING(0, "strand", &opt_strand, N_("id"),
			   N_("strand to act on")),
		OPT_END()
	};
	struct strand s = STRAND_INIT;
	struct strand_meta meta = STRAND_META_INIT;
	char *id;
	size_t i;

	argc = parse_options(argc, argv, prefix, options, strands_usage, 0);

	id = resolve_strand(repo, argc ? argv[0] : NULL, opt_strand);
	load_strand_or_die(repo, id, &s);
	load_meta_or_die(repo, &s, &meta);

	for (i = 0; i < meta.intents.nr; i++) {
		const char *path = meta.intents.items[i].string;
		struct strbuf metapath = STRBUF_INIT;
		strbuf_addf(&metapath, "intents/%s", path);
		printf("%s\t%s\n", strand_meta_has_path(&meta, metapath.buf) ?
		       "stored" : "unsynthesized", path);
		strbuf_release(&metapath);
	}

	strand_meta_release(&meta);
	strand_release(&s);
	free(id);
	return 0;
}

static int intent_check(int argc, const char **argv, const char *prefix,
			struct repository *repo)
{
	const char *opt_strand = NULL, *opt_method = NULL, *opt_path = NULL;
	struct option options[] = {
		OPT_STRING(0, "method", &opt_method, N_("m"),
			   N_("snapshot, replay, or regenerate")),
		OPT_STRING(0, "path", &opt_path, N_("p"),
			   N_("limit to one intent path")),
		OPT_STRING(0, "strand", &opt_strand, N_("id"),
			   N_("strand to act on")),
		OPT_END()
	};
	struct strand s = STRAND_INIT;
	struct strand_meta meta = STRAND_META_INIT;
	struct string_list paths = STRING_LIST_INIT_DUP;
	struct object_id onto;
	size_t *order, n = 0, i;
	char *id;
	int ret = 0;

	argc = parse_options(argc, argv, prefix, options, strands_usage, 0);

	id = resolve_strand(repo, argc ? argv[0] : NULL, opt_strand);
	load_strand_or_die(repo, id, &s);
	load_meta_or_die(repo, &s, &meta);
	fill_branch_parents(&s, &meta);
	if (!s.target || !branch_tip(repo, s.target, &onto))
		die(_("strand '%s' has no resolvable target"), id);

	order = xcalloc(s.branches_nr ? s.branches_nr : 1, sizeof(*order));
	topo_order(&s, order, &n);
	select_intent_paths(&meta, opt_path, 0, &paths);

	for (i = 0; i < paths.nr; i++) {
		const char *path = paths.items[i].string;
		enum synth_method method = resolve_method(repo, &s, opt_path,
							  opt_method, &onto,
							  order, n);
		struct strbuf content = STRBUF_INIT, metapath = STRBUF_INIT;
		const char *stored;
		synthesize_one(repo, &s, &meta, path, method, &onto, order, n,
			       &content);
		strbuf_addf(&metapath, "intents/%s", path);
		stored = strand_meta_get_path(&meta, metapath.buf);
		if (!stored || strcmp(stored, content.buf)) {
			printf("drift\t%s\n", path);
			ret = 1;
		}
		strbuf_release(&content);
		strbuf_release(&metapath);
	}

	free(order);
	string_list_clear(&paths, 0);
	strand_meta_release(&meta);
	strand_release(&s);
	free(id);
	return ret;
}

static int subcmd_intent(int argc, const char **argv, const char *prefix,
			 struct repository *repo)
{
	parse_opt_subcommand_fn *fn = NULL;
	struct option options[] = {
		OPT_SUBCOMMAND("synthesize", &fn, intent_synthesize),
		OPT_SUBCOMMAND("show", &fn, intent_show),
		OPT_SUBCOMMAND("list", &fn, intent_list),
		OPT_SUBCOMMAND("check", &fn, intent_check),
		OPT_END()
	};

	argc = parse_options(argc, argv, prefix, options, strands_usage, 0);
	return fn(argc, argv, prefix, repo);
}

/* Author email of a commit, into `out`; empty if unavailable. */
static void commit_author_email(struct repository *repo,
				const struct object_id *oid, struct strbuf *out)
{
	struct commit *c = lookup_commit(repo, oid);
	const char *buf, *author, *lt, *gt;
	size_t len;

	if (!c || repo_parse_commit(repo, c))
		return;
	buf = repo_get_commit_buffer(repo, c, NULL);
	author = find_commit_header(buf, "committer", &len);
	if (author) {
		lt = memchr(author, '<', len);
		gt = lt ? memchr(lt, '>', len - (lt - author)) : NULL;
		if (lt && gt)
			strbuf_add(out, lt + 1, gt - lt - 1);
	}
	repo_unuse_commit_buffer(repo, c, buf);
}

/* The current user's email, from the committer ident. */
static void my_email(struct repository *repo, struct strbuf *out)
{
	const char *ident, *lt, *gt;
	char *cfg = NULL;

	if (!repo_config_get_string(repo, "user.email", &cfg) && cfg && *cfg) {
		strbuf_addstr(out, cfg);
		free(cfg);
		return;
	}
	free(cfg);
	ident = git_committer_info(IDENT_STRICT | IDENT_NO_DATE);
	lt = strchr(ident, '<');
	gt = lt ? strchr(lt, '>') : NULL;
	if (lt && gt)
		strbuf_add(out, lt + 1, gt - lt - 1);
}

/* 1 if a branch tip in the strand was authored by the current user. */
static int strand_is_mine(struct repository *repo, const struct strand *s)
{
	struct strbuf myemail = STRBUF_INIT;
	int mine = 0;
	size_t i;

	my_email(repo, &myemail);
	if (!myemail.len) {
		strbuf_release(&myemail);
		return 0;
	}
	for (i = 0; i < s->branches_nr && !mine; i++) {
		struct strbuf e = STRBUF_INIT;
		commit_author_email(repo, &s->branches[i].oid, &e);
		if (!strcmp(e.buf, myemail.buf))
			mine = 1;
		strbuf_release(&e);
	}
	strbuf_release(&myemail);
	return mine;
}

static void json_add_escaped(struct strbuf *out, const char *s)
{
	for (; *s; s++) {
		if (*s == '"' || *s == '\\')
			strbuf_addch(out, '\\');
		strbuf_addch(out, *s);
	}
}

enum strand_format { FMT_TABLE, FMT_ONELINE, FMT_JSON };

struct archived_cb {
	struct repository *repo;
	const char *target;
	const char *status;
	enum strand_format fmt;
	int *first;
};

static int archived_entry(const struct object_id *oid, struct strbuf *base,
			  const char *pathname, unsigned int mode, void *data)
{
	struct archived_cb *cb = data;
	struct strbuf full = STRBUF_INIT, status = STRBUF_INIT;
	const char *rest, *slash;
	char *tgt, *sid;
	enum object_type type;
	unsigned long size;
	void *buf;

	if (S_ISDIR(mode))
		return READ_TREE_RECURSIVE;
	strbuf_addbuf(&full, base);
	strbuf_addstr(&full, pathname);
	if (!ends_with(full.buf, "/STATUS") ||
	    !skip_prefix(full.buf, "for/", &rest)) {
		strbuf_release(&full);
		return 0;
	}
	/* rest = "<target>/<id>/STATUS" */
	strbuf_setlen(&full, full.len - strlen("/STATUS"));
	rest = full.buf + strlen("for/");
	slash = strrchr(rest, '/');
	if (!slash) {
		strbuf_release(&full);
		return 0;
	}
	sid = xstrdup(slash + 1);
	tgt = xstrndup(rest, slash - rest);

	buf = odb_read_object(cb->repo->objects, oid, &type, &size);
	if (buf)
		strbuf_add(&status, buf, size);
	free(buf);
	strbuf_trim(&status);

	if ((cb->target && strcmp(tgt, cb->target)) ||
	    (cb->status && strcmp(status.buf, cb->status)))
		goto out;

	switch (cb->fmt) {
	case FMT_ONELINE:
		printf("%s -> %s (archived: %s)\n", sid, tgt, status.buf);
		break;
	case FMT_JSON:
		printf("%s  { \"id\": \"%s\", \"target\": \"%s\", "
		       "\"status\": \"%s\", \"archived\": true }",
		       *cb->first ? "" : ",\n", sid, tgt, status.buf);
		break;
	default:
		printf("%-20s %-16s %s (archived)\n", sid, tgt, status.buf);
	}
	*cb->first = 0;
out:
	free(sid);
	free(tgt);
	strbuf_release(&full);
	strbuf_release(&status);
	return 0;
}

static void list_archived(struct repository *repo, const char *target,
			  const char *status, enum strand_format fmt, int *first)
{
	struct object_id oid;
	struct commit *c;
	struct archived_cb cb = { repo, target, status, fmt, first };
	struct pathspec ps;

	if (!refs_resolve_ref_unsafe(get_main_ref_store(repo),
				     "refs/meta/strands", RESOLVE_REF_READING,
				     &oid, NULL))
		return;
	c = lookup_commit(repo, &oid);
	if (!c || repo_parse_commit(repo, c))
		return;
	memset(&ps, 0, sizeof(ps));
	read_tree(repo, repo_get_commit_tree(repo, c), &ps, archived_entry, &cb);
}

static enum strand_format parse_format(const char *f)
{
	if (!f || !strcmp(f, "table"))
		return FMT_TABLE;
	if (!strcmp(f, "oneline"))
		return FMT_ONELINE;
	if (!strcmp(f, "json"))
		return FMT_JSON;
	die(_("unknown format '%s'"), f);
}

static int subcmd_list(int argc, const char **argv, const char *prefix,
		       struct repository *repo)
{
	const char *opt_target = NULL, *opt_status = NULL, *opt_format = NULL;
	int mine = 0, archived = 0;
	struct option options[] = {
		OPT_STRING(0, "target", &opt_target, N_("branch"),
			   N_("only strands that merge to this target")),
		OPT_STRING(0, "status", &opt_status, N_("state"),
			   N_("only strands in this lifecycle state")),
		OPT_STRING(0, "format", &opt_format, N_("fmt"),
			   N_("oneline, table, or json")),
		OPT_BOOL(0, "mine", &mine,
			 N_("only strands the caller branched in")),
		OPT_BOOL(0, "archived", &archived,
			 N_("include archived strands")),
		OPT_END()
	};
	struct string_list ids = STRING_LIST_INIT_DUP;
	enum strand_format fmt;
	int first = 1;
	size_t i;

	argc = parse_options(argc, argv, prefix, options, strands_usage, 0);
	fmt = parse_format(opt_format);
	strand_list_ids(repo, &ids);

	if (fmt == FMT_JSON)
		printf("[\n");

	for (i = 0; i < ids.nr; i++) {
		struct strand s = STRAND_INIT;
		const char *tgt;
		if (strand_load(repo, ids.items[i].string, &s))
			continue;
		tgt = s.target ? s.target : "";
		if ((opt_target && strcmp(tgt, opt_target)) ||
		    (opt_status && strcmp(opt_status, "active")) ||
		    (mine && !strand_is_mine(repo, &s))) {
			strand_release(&s);
			continue;
		}
		switch (fmt) {
		case FMT_ONELINE:
			printf("%s -> %s (%"PRIuMAX" branches)\n", s.id, tgt,
			       (uintmax_t)s.branches_nr);
			break;
		case FMT_JSON: {
			struct strbuf j = STRBUF_INIT;
			strbuf_addstr(&j, first ? "" : ",\n");
			strbuf_addstr(&j, "  { \"id\": \"");
			json_add_escaped(&j, s.id);
			strbuf_addstr(&j, "\", \"target\": \"");
			json_add_escaped(&j, tgt);
			strbuf_addf(&j, "\", \"branches\": %"PRIuMAX", "
				    "\"status\": \"active\" }",
				    (uintmax_t)s.branches_nr);
			fputs(j.buf, stdout);
			strbuf_release(&j);
			break;
		}
		default:
			printf("%-20s %-16s active  %"PRIuMAX"\n", s.id, tgt,
			       (uintmax_t)s.branches_nr);
		}
		first = 0;
		strand_release(&s);
	}

	if (archived)
		list_archived(repo, opt_target, opt_status, fmt, &first);

	if (fmt == FMT_JSON)
		printf("\n]\n");

	string_list_clear(&ids, 0);
	return 0;
}

static int subcmd_show(int argc, const char **argv, const char *prefix,
		       struct repository *repo)
{
	const char *opt_strand = NULL;
	int tree = 0, branches = 0, conversation = 0, intents = 0;
	struct option options[] = {
		OPT_STRING(0, "strand", &opt_strand, N_("id"),
			   N_("strand to act on")),
		OPT_BOOL(0, "tree", &tree, N_("show the branch topology")),
		OPT_BOOL(0, "branches", &branches,
			 N_("show per-branch merge state")),
		OPT_BOOL(0, "conversation", &conversation,
			 N_("summarise the conversation")),
		OPT_BOOL(0, "intents", &intents, N_("list stored intents")),
		OPT_END()
	};
	const char *positional;
	struct strand s = STRAND_INIT;
	struct strand_meta meta = STRAND_META_INIT;
	struct object_id target_tip;
	int have_target;
	char *id;
	size_t i;

	argc = parse_options(argc, argv, prefix, options, strands_usage, 0);
	positional = argc ? argv[0] : NULL;

	id = resolve_strand(repo, positional, opt_strand);
	load_strand_or_die(repo, id, &s);
	load_meta_or_die(repo, &s, &meta);
	fill_branch_parents(&s, &meta);
	have_target = s.target && branch_tip(repo, s.target, &target_tip);

	printf("strand %s\n", s.id);
	if (s.target)
		printf("target %s\n", s.target);
	printf("branches %"PRIuMAX"\n", (uintmax_t)s.branches_nr);

	if (tree) {
		printf("topology:\n");
		for (i = 0; i < s.branches_nr; i++)
			printf("  %s%s%s\n", s.branches[i].name,
			       s.branches[i].parent ? " <- " : "",
			       s.branches[i].parent ? s.branches[i].parent : "");
	}
	if (branches) {
		printf("branch state:\n");
		for (i = 0; i < s.branches_nr; i++) {
			int merged = have_target &&
				strand_branch_merged(repo, &s.branches[i].oid,
						     &target_tip);
			printf("  %-20s %s\n", s.branches[i].name,
			       merged ? "merged" : "unmerged");
		}
	}
	if (conversation) {
		struct strand_messages msgs = STRAND_MESSAGES_INIT;
		strand_messages_collect(&meta, &msgs);
		strand_messages_thread_sort(&msgs);
		printf("conversation (%"PRIuMAX" messages):\n",
		       (uintmax_t)msgs.nr);
		for (i = 0; i < msgs.nr; i++)
			printf("  %s\n", msgs.items[i].subject ?
			       msgs.items[i].subject : "(no subject)");
		strand_messages_release(&msgs);
	}
	if (intents) {
		printf("intents:\n");
		for (i = 0; i < meta.intents.nr; i++)
			printf("  %s\n", meta.intents.items[i].string);
	}

	strand_meta_release(&meta);
	strand_release(&s);
	free(id);
	return 0;
}

/* Count conversation messages present now but not in `marker`. */
static size_t unread_count(struct repository *repo, const struct strand *s,
			   const struct strand_meta *meta, int have_marker,
			   const struct object_id *marker)
{
	struct strand_messages cur = STRAND_MESSAGES_INIT;
	size_t unread, i;

	strand_messages_collect(meta, &cur);
	if (!have_marker) {
		unread = cur.nr;
		strand_messages_release(&cur);
		return unread;
	}

	{
		struct strand tmp = *s;
		struct strand_meta mm = STRAND_META_INIT;
		struct strand_messages old = STRAND_MESSAGES_INIT;
		struct string_list seen = STRING_LIST_INIT_DUP;
		tmp.meta_oid = *marker;
		tmp.have_meta = 1;
		if (!strand_meta_load(repo, &tmp, &mm))
			strand_messages_collect(&mm, &old);
		for (i = 0; i < old.nr; i++)
			if (old.items[i].msgid)
				string_list_insert(&seen, old.items[i].msgid);
		unread = 0;
		for (i = 0; i < cur.nr; i++)
			if (cur.items[i].msgid &&
			    !string_list_has_string(&seen, cur.items[i].msgid))
				unread++;
		string_list_clear(&seen, 0);
		strand_messages_release(&old);
		strand_meta_release(&mm);
	}
	strand_messages_release(&cur);
	return unread;
}

static int subcmd_status(int argc, const char **argv, const char *prefix,
			 struct repository *repo)
{
	const char *opt_strand = NULL;
	int drift = 0, branches = 0, unread = 0, check = 0;
	struct option options[] = {
		OPT_STRING(0, "strand", &opt_strand, N_("id"),
			   N_("strand to act on")),
		OPT_BOOL(0, "drift", &drift, N_("report intent drift")),
		OPT_BOOL(0, "branches", &branches,
			 N_("report per-branch merge state")),
		OPT_BOOL(0, "unread", &unread,
			 N_("report unread conversation messages")),
		OPT_BOOL(0, "check", &check,
			 N_("exit non-zero when the strand is unhealthy")),
		OPT_END()
	};
	struct strand s = STRAND_INIT;
	struct strand_meta meta = STRAND_META_INIT;
	struct object_id target_tip;
	int have_target, unhealthy = 0;
	char *id;
	size_t i;

	(void)branches;
	argc = parse_options(argc, argv, prefix, options, strands_usage, 0);

	id = resolve_strand(repo, argc ? argv[0] : NULL, opt_strand);
	load_strand_or_die(repo, id, &s);
	load_meta_or_die(repo, &s, &meta);
	fill_branch_parents(&s, &meta);
	have_target = s.target && branch_tip(repo, s.target, &target_tip);

	printf("branches:\n");
	for (i = 0; i < s.branches_nr; i++) {
		int merged = have_target &&
			strand_branch_merged(repo, &s.branches[i].oid,
					     &target_tip);
		if (!merged)
			unhealthy = 1;
		printf("  %-20s %s\n", s.branches[i].name,
		       merged ? "merged" : "unmerged");
	}

	if (unread) {
		struct strbuf mref = STRBUF_INIT;
		struct object_id marker;
		int have_marker;
		size_t n;
		strbuf_addf(&mref, "refs/strands-read/%s", id);
		have_marker = !!refs_resolve_ref_unsafe(get_main_ref_store(repo),
							mref.buf,
							RESOLVE_REF_READING,
							&marker, NULL);
		n = unread_count(repo, &s, &meta, have_marker, &marker);
		printf("unread %"PRIuMAX"\n", (uintmax_t)n);
		if (s.have_meta)
			refs_update_ref(get_main_ref_store(repo),
					"strands: status --unread", mref.buf,
					&s.meta_oid,
					have_marker ? &marker : NULL, 0,
					UPDATE_REFS_DIE_ON_ERR);
		strbuf_release(&mref);
	}

	if (drift) {
		struct string_list paths = STRING_LIST_INIT_DUP;
		size_t *order = xcalloc(s.branches_nr ? s.branches_nr : 1,
					sizeof(*order));
		size_t n = 0;
		struct object_id onto;
		topo_order(&s, order, &n);
		select_intent_paths(&meta, NULL, 1, &paths);
		if (have_target)
			oidcpy(&onto, &target_tip);
		for (i = 0; i < paths.nr; i++) {
			const char *path = paths.items[i].string;
			enum synth_method method = resolve_method(repo, &s, path,
								  NULL, &onto,
								  order, n);
			struct strbuf content = STRBUF_INIT, mp = STRBUF_INIT;
			const char *stored;
			synthesize_one(repo, &s, &meta, path, method, &onto,
				       order, n, &content);
			strbuf_addf(&mp, "intents/%s", path);
			stored = strand_meta_get_path(&meta, mp.buf);
			if (!stored || strcmp(stored, content.buf)) {
				printf("drift %s\n", path);
				unhealthy = 1;
			}
			strbuf_release(&content);
			strbuf_release(&mp);
		}
		string_list_clear(&paths, 0);
		free(order);
	}

	strand_meta_release(&meta);
	strand_release(&s);
	free(id);
	return check ? (unhealthy ? 1 : 0) : 0;
}

int cmd_strands(int argc, const char **argv, const char *prefix,
		struct repository *repo)
{
	parse_opt_subcommand_fn *fn = NULL;
	struct option options[] = {
		OPT_SUBCOMMAND("new", &fn, subcmd_new),
		OPT_SUBCOMMAND("branch", &fn, subcmd_branch),
		OPT_SUBCOMMAND("retarget", &fn, subcmd_retarget),
		OPT_SUBCOMMAND("rm", &fn, subcmd_rm),
		OPT_SUBCOMMAND("push", &fn, subcmd_push),
		OPT_SUBCOMMAND("fetch", &fn, subcmd_fetch),
		OPT_SUBCOMMAND("materialize", &fn, subcmd_materialize),
		OPT_SUBCOMMAND("archive", &fn, subcmd_archive),
		OPT_SUBCOMMAND("intent", &fn, subcmd_intent),
		OPT_SUBCOMMAND("talk", &fn, subcmd_talk),
		OPT_SUBCOMMAND("list", &fn, subcmd_list),
		OPT_SUBCOMMAND("show", &fn, subcmd_show),
		OPT_SUBCOMMAND("status", &fn, subcmd_status),
		OPT_END()
	};

	argc = parse_options(argc, argv, prefix, options, strands_usage, 0);

	return fn(argc, argv, prefix, repo);
}
