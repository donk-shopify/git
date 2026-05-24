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

# -------------------------------------------------------------------
# move --only (C35 tests / C36 implementation)
# -------------------------------------------------------------------

# Move --only's contract per research \xc2\xa73.3: refs/stack/<c> for each
# child of the moved branch must keep pointing at the moved branch's
# OLD tip (so a subsequent `git stack restack` replays only <c>'s
# own commits, not the moved branch's commits as well).
test_expect_success 'move --only leaves descendant refs/stack pointing at B old tip' '
	test_when_finished "rm -rf w" &&
	setup_move_fixture w &&
	(
		cd w &&
		git switch A &&
		B_old_tip=$(git rev-parse refs/heads/B) &&
		A_old_tip=$(git rev-parse refs/heads/A) &&
		# refs/stack/B before move equals A old tip (B was created
		# on A).
		test "$(git rev-parse refs/stack/B)" = "$A_old_tip" &&
		git stack move --to X --only &&
		# A was moved (its commits replayed onto X).
		test "$(git config branch.A.stackparent)" = "X" &&
		test "$(git rev-parse refs/heads/A^)" = "$(git rev-parse refs/heads/X)" &&
		test "$(git rev-parse refs/stack/A)" = "$(git rev-parse refs/heads/X)" &&
		# B was NOT moved. Its commits still parented at A old tip.
		test "$(git rev-parse refs/heads/B)" = "$B_old_tip" &&
		test "$(git rev-parse refs/heads/B^)" = "$A_old_tip" &&
		# Critical: refs/stack/B still points at A OLD tip, not new.
		test "$(git rev-parse refs/stack/B)" = "$A_old_tip" &&
		test "$(git rev-parse refs/stack/B)" != "$(git rev-parse refs/heads/A)"
	)
'

test_expect_success 'after move --only a follow-up restack replays only descendant commits' '
	test_when_finished "rm -rf w" &&
	setup_move_fixture w &&
	(
		cd w &&
		git switch A &&
		B_old_tip=$(git rev-parse refs/heads/B) &&
		git stack move --to X --only &&
		# Restack runs from the moved branch (A). It replays each
		# descendant chain onto A. B is the only direct child.
		old_B=$(git rev-parse refs/heads/B) &&
		git stack restack &&
		# B was replayed onto the new A.
		test "$(git rev-parse refs/heads/B)" != "$old_B" &&
		test "$(git rev-parse refs/heads/B^)" = "$(git rev-parse refs/heads/A)" &&
		test "$(git rev-parse refs/stack/B)" = "$(git rev-parse refs/heads/A)"
	)
'

test_expect_success 'move --only restores HEAD to the moved branch' '
	test_when_finished "rm -rf w" &&
	setup_move_fixture w &&
	(
		cd w &&
		git switch A &&
		git stack move --to X --only &&
		test "$(git symbolic-ref HEAD)" = "refs/heads/A"
	)
'

# -------------------------------------------------------------------
# reorder (C37 tests / C38 implementation)
# -------------------------------------------------------------------

# Linear stack:
#   main : base
#   A    : base <- a1
#   B    : base <- a1 <- b1
#   C    : base <- a1 <- b1 <- c1
setup_three_branch_linear () {
	git init "$1" &&
	(
		cd "$1" &&
		test_commit base &&
		git stack init &&
		git stack create A &&
		test_commit a1 &&
		git stack create B &&
		test_commit b1 &&
		git stack create C &&
		test_commit c1
	)
}

test_expect_success 'reorder rewrites a 3-branch linear segment' '
	test_when_finished "rm -rf w" &&
	setup_three_branch_linear w &&
	(
		cd w &&
		# Reorder so the new chain is A -> C -> B (was A -> B -> C).
		# We name the chain in new order from bottom to top; the
		# bottom of the chain is reparented onto its current
		# stackparent (A).
		git stack reorder C B &&
		# Topology check: C^ is now A; B^ is now C.
		test "$(git rev-parse refs/heads/C^)" = "$(git rev-parse refs/heads/A)" &&
		test "$(git rev-parse refs/heads/B^)" = "$(git rev-parse refs/heads/C)" &&
		# Stack metadata reflects the new chain.
		test "$(git config branch.C.stackparent)" = "A" &&
		test "$(git config branch.B.stackparent)" = "C" &&
		test "$(git rev-parse refs/stack/C)" = "$(git rev-parse refs/heads/A)" &&
		test "$(git rev-parse refs/stack/B)" = "$(git rev-parse refs/heads/C)"
	)
'

test_expect_success 'reorder rewrites a 4-branch linear segment' '
	test_when_finished "rm -rf w" &&
	# Build A -> B -> C -> D, then reorder to A -> D -> B -> C.
	git init w &&
	(
		cd w &&
		test_commit base &&
		git stack init &&
		git stack create A &&
		test_commit a1 &&
		git stack create B &&
		test_commit b1 &&
		git stack create C &&
		test_commit c1 &&
		git stack create D &&
		test_commit d1 &&
		git stack reorder D B C &&
		test "$(git rev-parse refs/heads/D^)" = "$(git rev-parse refs/heads/A)" &&
		test "$(git rev-parse refs/heads/B^)" = "$(git rev-parse refs/heads/D)" &&
		test "$(git rev-parse refs/heads/C^)" = "$(git rev-parse refs/heads/B)" &&
		test "$(git config branch.D.stackparent)" = "A" &&
		test "$(git config branch.B.stackparent)" = "D" &&
		test "$(git config branch.C.stackparent)" = "B"
	)
'

test_expect_success 'reorder refuses when the named chain is not contiguous' '
	test_when_finished "rm -rf w" &&
	setup_three_branch_linear w &&
	(
		cd w &&
		# A and C are not adjacent (B sits between them in the old
		# chain). The new chain itself is fine -- A then C -- but
		# B is dropped from the reorder, which is ambiguous.
		test_must_fail git stack reorder A C 2>err &&
		test_grep "does not cover" err
	)
'

test_done
