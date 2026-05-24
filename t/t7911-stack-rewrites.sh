#!/bin/sh

test_description='git stack structure-preserving rewrites'

GIT_TEST_DEFAULT_INITIAL_BRANCH_NAME=main
export GIT_TEST_DEFAULT_INITIAL_BRANCH_NAME

. ./test-lib.sh

# Builds:
#   main: O -- M  (M is the trunk-only commit added after the stack)
#               \
#                A1 -- A2 (A)
#                       \
#                        B1 -- B2 (B)
#                               \
#                                C1 (C)
setup_linear_stack () {
	git init "$1" &&
	(
		cd "$1" &&
		test_commit base &&
		git stack init &&
		git stack create A &&
		test_commit a1 &&
		test_commit a2 &&
		git stack create B &&
		test_commit b1 &&
		test_commit b2 &&
		git stack create C &&
		test_commit c1
	)
}

# Placeholder test. C25 (modify) is the first commit to actually drive
# stack_run_sequencer end-to-end through a public subcommand; until
# then we assert the scaffolding compiled and the test file slot is
# claimed.
test_expect_success 'C23 driver scaffolding is in place' '
	test_when_finished "rm -rf w" &&
	setup_linear_stack w &&
	(
		cd w &&
		git log --oneline >log &&
		test_line_count -gt 1 log
	)
'

test_done
