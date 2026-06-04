#!/bin/sh

test_description='git stack rewrite/restructure: modify, squash, fold, move'

GIT_TEST_DEFAULT_INITIAL_BRANCH_NAME=main
export GIT_TEST_DEFAULT_INITIAL_BRANCH_NAME

. ./test-lib.sh

assert_on () {
	parent=$1 child=$2 n=$3 &&
	got=$(git rev-list --count "$parent..$child") &&
	test "$got" = "$n"
}

# main ── A ── B
setup_ab () {
	test_commit base &&
	git checkout -b A &&
	test_commit a1 &&
	git checkout -b B &&
	test_commit b1
}

test_expect_success 'modify amends HEAD and re-splices descendants' '
	test_when_finished "rm -rf ws" &&
	git init ws &&
	(
		cd ws &&
		setup_ab &&
		git checkout A &&
		echo more >>a1.t &&
		git add a1.t &&
		git stack modify &&

		# A is still a single commit (amended, not added).
		assert_on main A 1 &&
		# B was replanted onto the rebuilt A.
		assert_on A B 1 &&
		test "$(git merge-base B A)" = "$(git rev-parse A)"
	)
'

test_expect_success 'modify -c adds a commit and re-splices descendants' '
	test_when_finished "rm -rf ws" &&
	git init ws &&
	(
		cd ws &&
		setup_ab &&
		git checkout A &&
		echo extra >extra &&
		git add extra &&
		git stack modify -c -m "extra commit" &&
		assert_on main A 2 &&
		assert_on A B 1
	)
'

test_expect_success 'squash collapses a branch to one commit' '
	test_when_finished "rm -rf ws" &&
	git init ws &&
	(
		cd ws &&
		test_commit base &&
		git checkout -b A &&
		test_commit a1 &&
		test_commit a2 &&
		git checkout -b B &&
		test_commit b1 &&

		git checkout A &&
		git stack squash -m squashed &&
		assert_on main A 1 &&
		assert_on A B 1
	)
'

test_expect_success 'fold merges a branch into its parent and re-roots children' '
	test_when_finished "rm -rf ws" &&
	git init ws &&
	(
		cd ws &&
		test_commit base &&
		git checkout -b A &&
		test_commit a1 &&
		git checkout -b B &&
		test_commit b1 &&
		git checkout -b C &&
		test_commit c1 &&

		git checkout B &&
		git stack fold &&

		# B is gone; A absorbed its commit.
		test_must_fail git rev-parse --verify refs/heads/B &&
		assert_on main A 2 &&
		# C re-splices onto A.
		assert_on A C 1
	)
'

test_expect_success 'move reparents a branch onto a new parent' '
	test_when_finished "rm -rf ws" &&
	git init ws &&
	(
		cd ws &&
		test_commit base &&
		git checkout -b A &&
		test_commit a1 &&
		git checkout -b B &&
		test_commit b1 &&
		git checkout -b C main &&
		test_commit c1 &&

		git checkout B &&
		git stack move B --to C &&
		test "$(git merge-base B C)" = "$(git rev-parse C)" &&
		assert_on C B 1
	)
'

test_expect_success 'move --only leaves descendants in place' '
	test_when_finished "rm -rf ws" &&
	git init ws &&
	(
		cd ws &&
		test_commit base &&
		git checkout -b A &&
		test_commit a1 &&
		git checkout -b B &&
		test_commit b1 &&
		git checkout -b D &&
		test_commit d1 &&
		git checkout -b C main &&
		test_commit c1 &&

		git checkout B &&
		oldD=$(git rev-parse D) &&
		git stack move B --to C --only &&
		test "$(git merge-base B C)" = "$(git rev-parse C)" &&
		test "$(git rev-parse D)" = "$oldD"
	)
'

test_done
