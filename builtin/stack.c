#define USE_THE_REPOSITORY_VARIABLE
#define DISABLE_SIGN_COMPARE_WARNINGS

#include "builtin.h"
#include "gettext.h"
#include "parse-options.h"

static char const * const builtin_stack_usage[] = {
	N_("git stack <subcommand> [<options>]"),
	NULL
};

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

STACK_STUB(stack_init, "init")
STACK_STUB(stack_track, "track")
STACK_STUB(stack_untrack, "untrack")
STACK_STUB(stack_parent, "parent")
STACK_STUB(stack_children, "children")
STACK_STUB(stack_create, "create")
STACK_STUB(stack_modify, "modify")
STACK_STUB(stack_squash, "squash")
STACK_STUB(stack_fold, "fold")
STACK_STUB(stack_split, "split")
STACK_STUB(stack_absorb, "absorb")
STACK_STUB(stack_move, "move")
STACK_STUB(stack_reorder, "reorder")
STACK_STUB(stack_restack, "restack")
STACK_STUB(stack_delete, "delete")
STACK_STUB(stack_pop, "pop")
STACK_STUB(stack_rename, "rename")
STACK_STUB(stack_prune_merged, "prune-merged")
STACK_STUB(stack_continue, "continue")
STACK_STUB(stack_abort, "abort")
STACK_STUB(stack_undo, "undo")
STACK_STUB(stack_freeze, "freeze")
STACK_STUB(stack_unfreeze, "unfreeze")
STACK_STUB(stack_checkout, "checkout")
STACK_STUB(stack_up, "up")
STACK_STUB(stack_down, "down")
STACK_STUB(stack_top, "top")
STACK_STUB(stack_bottom, "bottom")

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
