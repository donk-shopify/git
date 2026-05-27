#!/bin/sh

test_description='git stack freeze/unfreeze and navigation'

GIT_TEST_DEFAULT_INITIAL_BRANCH_NAME=main
export GIT_TEST_DEFAULT_INITIAL_BRANCH_NAME

. ./test-lib.sh

# Standard 4-branch linear fixture: main -> A -> B -> C
setup_linear_4 () {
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

# -------------------------------------------------------------------
# freeze / unfreeze (C56 tests / C57 implementation)
# -------------------------------------------------------------------

test_expect_success 'freeze sets stack.frozen.<B> and unfreeze clears it' '
	test_when_finished "rm -rf w" &&
	setup_linear_4 w &&
	(
		cd w &&
		git switch A &&
		git stack freeze &&
		test "$(git config --local stack.frozen.A)" = true &&
		git stack unfreeze &&
		test_must_fail git config --local --get stack.frozen.A
	)
'

test_expect_success 'freeze refuses an untracked branch' '
	test_when_finished "rm -rf w" &&
	setup_linear_4 w &&
	(
		cd w &&
		test_must_fail git stack freeze nonexistent 2>err &&
		test_grep "is not a tracked stack branch" err &&
		test_must_fail git config --local --get stack.frozen.nonexistent
	)
'

test_expect_success 'unfreeze refuses an untracked branch' '
	test_when_finished "rm -rf w" &&
	setup_linear_4 w &&
	(
		cd w &&
		test_must_fail git stack unfreeze nonexistent 2>err &&
		test_grep "is not a tracked stack branch" err
	)
'

test_expect_success 'modify refuses on a frozen branch' '
	test_when_finished "rm -rf w" &&
	setup_linear_4 w &&
	(
		cd w &&
		git switch A &&
		git stack freeze &&
		echo extra >a1.t &&
		git add a1.t &&
		test_must_fail git stack modify 2>err &&
		test_grep "frozen" err
	)
'

test_expect_success 'restack skips frozen descendants' '
	test_when_finished "rm -rf w" &&
	setup_linear_4 w &&
	(
		cd w &&
		# Freeze B; advance A; run restack from A. B should be
		# skipped (not replayed); C downstream of B is unaffected
		# because B was skipped.
		git switch B &&
		git stack freeze &&
		git switch A &&
		echo drift >>a1.t &&
		git add a1.t &&
		git commit --amend --no-edit -q &&
		old_B=$(git rev-parse refs/heads/B) &&
		git stack restack &&
		# B was not replayed.
		test "$(git rev-parse refs/heads/B)" = "$old_B"
	)
'

# -------------------------------------------------------------------
# checkout (C58 tests / C59 implementation)
# -------------------------------------------------------------------

test_expect_success 'checkout <branch> switches HEAD' '
	test_when_finished "rm -rf w" &&
	setup_linear_4 w &&
	(
		cd w &&
		git switch A &&
		git stack checkout C &&
		test "$(git symbolic-ref HEAD)" = "refs/heads/C"
	)
'

test_expect_success 'checkout without arg refuses with porcelain candidate list' '
	test_when_finished "rm -rf w" &&
	setup_linear_4 w &&
	(
		cd w &&
		git switch A &&
		test_must_fail git stack checkout 2>err &&
		test_grep "ambiguous" err &&
		git stack checkout --porcelain >out &&
		# Output is tab-separated; every tracked branch appears.
		grep -q "^A$" out &&
		grep -q "^B$" out &&
		grep -q "^C$" out
	)
'

# -------------------------------------------------------------------
# up / down / top / bottom (C60 tests / C61-C63 implementation)
# -------------------------------------------------------------------

test_expect_success 'up moves HEAD to the unique child' '
	test_when_finished "rm -rf w" &&
	setup_linear_4 w &&
	(
		cd w &&
		git switch A &&
		git stack up &&
		test "$(git symbolic-ref HEAD)" = "refs/heads/B"
	)
'

test_expect_success 'up [n] hops n times' '
	test_when_finished "rm -rf w" &&
	setup_linear_4 w &&
	(
		cd w &&
		git switch A &&
		git stack up 2 &&
		test "$(git symbolic-ref HEAD)" = "refs/heads/C"
	)
'

test_expect_success 'up refuses on an ambiguous (diamond) parent' '
	test_when_finished "rm -rf w" &&
	# A -> B; A -> Z. From A, up is ambiguous.
	git init w &&
	(
		cd w &&
		test_commit base &&
		git stack init &&
		git stack create A &&
		test_commit a1 &&
		git stack create B &&
		test_commit b1 &&
		git switch A &&
		git stack create Z &&
		test_commit z1 &&
		git switch A &&
		test_must_fail git stack up 2>err &&
		test_grep "ambiguous" err &&
		git stack up --porcelain >out &&
		grep -q "^B$" out &&
		grep -q "^Z$" out
	)
'

test_expect_success 'down moves HEAD to stack parent' '
	test_when_finished "rm -rf w" &&
	setup_linear_4 w &&
	(
		cd w &&
		git switch C &&
		git stack down &&
		test "$(git symbolic-ref HEAD)" = "refs/heads/B" &&
		git stack down 2 &&
		test "$(git symbolic-ref HEAD)" = "refs/heads/A"
	)
'

test_expect_success 'top walks to the deepest descendant' '
	test_when_finished "rm -rf w" &&
	setup_linear_4 w &&
	(
		cd w &&
		git switch A &&
		git stack top &&
		test "$(git symbolic-ref HEAD)" = "refs/heads/C"
	)
'

test_expect_success 'bottom walks to the trunk-rooted ancestor' '
	test_when_finished "rm -rf w" &&
	setup_linear_4 w &&
	(
		cd w &&
		git switch C &&
		git stack bottom &&
		test "$(git symbolic-ref HEAD)" = "refs/heads/A"
	)
'

test_expect_success 'up rejects non-numeric hop counts' '
	test_when_finished "rm -rf w" &&
	setup_linear_4 w &&
	(
		cd w &&
		git switch A &&
		test_must_fail git stack up xyz 2>err &&
		test_grep "not a positive integer" err &&
		test_must_fail git stack up 5abc 2>err &&
		test_grep "not a positive integer" err &&
		test_must_fail git stack up 0 2>err &&
		test_grep "not a positive integer" err
	)
'

test_expect_success 'down rejects non-numeric hop counts' '
	test_when_finished "rm -rf w" &&
	setup_linear_4 w &&
	(
		cd w &&
		git switch C &&
		test_must_fail git stack down xyz 2>err &&
		test_grep "not a positive integer" err
	)
'

test_expect_success 'continue/abort/undo/absorb reject unexpected positionals' '
	test_when_finished "rm -rf w" &&
	setup_linear_4 w &&
	(
		cd w &&
		test_must_fail git stack continue extra &&
		test_must_fail git stack abort extra &&
		test_must_fail git stack undo extra &&
		test_must_fail git stack absorb extra
	)
'

test_done
