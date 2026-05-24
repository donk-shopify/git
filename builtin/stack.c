#define USE_THE_REPOSITORY_VARIABLE
#define DISABLE_SIGN_COMPARE_WARNINGS

#include "builtin.h"
#include "gettext.h"
#include "parse-options.h"

static char const * const builtin_stack_usage[] = {
	N_("git stack <subcommand> [<options>]"),
	NULL
};

int cmd_stack(int argc,
	      const char **argv,
	      const char *prefix,
	      struct repository *repo UNUSED)
{
	parse_opt_subcommand_fn *fn = NULL;
	struct option builtin_stack_options[] = {
		OPT_END(),
	};

	argc = parse_options(argc, argv, prefix,
			     builtin_stack_options,
			     builtin_stack_usage, 0);

	if (!fn)
		usage_with_options(builtin_stack_usage,
				   builtin_stack_options);
	return fn(argc, argv, prefix, repo);
}
