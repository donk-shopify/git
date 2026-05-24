#!/bin/sh

test_description='git stack structure-changing operations'

GIT_TEST_DEFAULT_INITIAL_BRANCH_NAME=main
export GIT_TEST_DEFAULT_INITIAL_BRANCH_NAME

. ./test-lib.sh

# Build the standard pre-move fixture:
#   main : base
#   X    : base <- x1     (new parent)
#   A    : base <- a1     (current branch we'll move)
#   B    : base <- a1 <- b1
setup_move_fixture () {
	git init "$1" &&
	(
		cd "$1" &&
		test_commit base &&
		git stack init &&
		# Create a sibling branch X off main; it's tracked so it
		# qualifies as a stack parent.
		git stack create X &&
		test_commit x1 &&
		git switch main &&
		git stack create A &&
		test_commit a1 &&
		git stack create B &&
		test_commit b1
	)
}

# -------------------------------------------------------------------
# move (C33 tests / C34 implementation)
# -------------------------------------------------------------------

test_expect_success 'move carries descendants onto the new parent' '
	test_when_finished "rm -rf w" &&
	setup_move_fixture w &&
	(
		cd w &&
		git switch A &&
		old_A=$(git rev-parse refs/heads/A) &&
		old_B=$(git rev-parse refs/heads/B) &&
		new_parent=$(git rev-parse refs/heads/X) &&
		git stack move --to X &&
		# A is now parented at X.
		test "$(git config branch.A.stackparent)" = "X" &&
		test "$(git rev-parse refs/stack/A)" = "$new_parent" &&
		test "$(git rev-parse refs/heads/A^)" = "$new_parent" &&
		# A was rewritten.
		test "$(git rev-parse refs/heads/A)" != "$old_A" &&
		# B was rewritten too (carried along).
		test "$(git rev-parse refs/heads/B)" != "$old_B" &&
		# B is still parented at A.
		test "$(git config branch.B.stackparent)" = "A" &&
		test "$(git rev-parse refs/heads/B^)" = "$(git rev-parse refs/heads/A)" &&
		# refs/stack/B advanced to the new A tip.
		test "$(git rev-parse refs/stack/B)" = "$(git rev-parse refs/heads/A)"
	)
'

test_expect_success 'move restores HEAD to the moved branch' '
	test_when_finished "rm -rf w" &&
	setup_move_fixture w &&
	(
		cd w &&
		git switch A &&
		git stack move --to X &&
		# HEAD is on A, not on the leaf B.
		test "$(git symbolic-ref HEAD)" = "refs/heads/A"
	)
'

test_expect_success 'move refuses when --to is not a tracked branch' '
	test_when_finished "rm -rf w" &&
	setup_move_fixture w &&
	(
		cd w &&
		git switch A &&
		test_must_fail git stack move --to main 2>err &&
		test_grep "not a tracked stack branch" err
	)
'

test_expect_success 'move refuses when --to would create a cycle' '
	test_when_finished "rm -rf w" &&
	setup_move_fixture w &&
	(
		cd w &&
		git switch A &&
		# Try to move A onto its own descendant B.
		test_must_fail git stack move --to B 2>err &&
		test_grep "cycle" err
	)
'

test_done
