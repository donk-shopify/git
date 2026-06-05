#!/bin/sh

test_description='git stack absorb: route staged changes to ancestor commits'

GIT_TEST_DEFAULT_INITIAL_BRANCH_NAME=main
export GIT_TEST_DEFAULT_INITIAL_BRANCH_NAME

. ./test-lib.sh

test_expect_success 'absorb folds a staged change into the commit that introduced the file' '
	test_when_finished "rm -rf ws" &&
	git init ws &&
	(
		cd ws &&
		test_commit base &&
		git checkout -b A &&
		echo one >f1 &&
		git add f1 &&
		git commit -q -m c1 &&
		echo two >f2 &&
		git add f2 &&
		git commit -q -m c2 &&

		# Stage a change to f1, introduced two commits down.
		echo one-fixed >f1 &&
		git add f1 &&
		git stack absorb &&

		# Still two commits; the fix landed in c1, not a new commit.
		test 2 = "$(git rev-list --count main..A)" &&
		test one-fixed = "$(git show A~1:f1)" &&
		test two = "$(git show A:f2)" &&
		git diff --quiet
	)
'

test_expect_success 'absorb routes changes across branches in a leg' '
	test_when_finished "rm -rf ws" &&
	git init ws &&
	(
		cd ws &&
		test_commit base &&
		git checkout -b A &&
		echo one >f1 &&
		git add f1 &&
		git commit -q -m c1 &&
		git checkout -b B &&
		echo two >f2 &&
		git add f2 &&
		git commit -q -m c2 &&

		# On B, stage a change to f1 (owned by A).
		echo one-fixed >f1 &&
		git add f1 &&
		git stack absorb &&

		# A absorbed the fix; B keeps its own single commit.
		test one-fixed = "$(git show A:f1)" &&
		test 1 = "$(git rev-list --count A..B)" &&
		test "$(git rev-parse A)" = "$(git merge-base A B)" &&
		git diff --quiet
	)
'

test_expect_success 'absorb refuses with no staged changes' '
	test_when_finished "rm -rf ws" &&
	git init ws &&
	(
		cd ws &&
		test_commit base &&
		git checkout -b A &&
		echo one >f1 &&
		git add f1 &&
		git commit -q -m c1 &&
		test_must_fail git stack absorb 2>err &&
		test_grep "no staged changes" err
	)
'

test_expect_success 'absorb refuses on a detached HEAD' '
	test_when_finished "rm -rf ws" &&
	git init ws &&
	(
		cd ws &&
		test_commit base &&
		git checkout -b A &&
		echo one >f1 &&
		git add f1 &&
		git commit -q -m c1 &&
		echo one-fixed >f1 &&
		git add f1 &&
		git checkout --detach &&
		test_must_fail git stack absorb 2>err &&
		test_grep "detached" err
	)
'

test_done
