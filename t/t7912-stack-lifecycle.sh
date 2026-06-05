#!/bin/sh

test_description='git stack lifecycle: create, delete, pop, rename'

GIT_TEST_DEFAULT_INITIAL_BRANCH_NAME=main
export GIT_TEST_DEFAULT_INITIAL_BRANCH_NAME

. ./test-lib.sh

# main ── A ── B
setup () {
	test_commit base &&
	git checkout -b A &&
	test_commit a1 &&
	git checkout -b B &&
	test_commit b1
}

test_expect_success 'create makes a coincident child and switches to it' '
	test_when_finished "rm -rf ws" &&
	git init ws &&
	(
		cd ws &&
		setup &&
		git checkout A &&
		git stack create child &&
		test "$(git symbolic-ref --short HEAD)" = "child" &&
		test "$(git rev-parse child)" = "$(git rev-parse A)"
	)
'

test_expect_success 'create commits staged changes onto the child' '
	test_when_finished "rm -rf ws" &&
	git init ws &&
	(
		cd ws &&
		setup &&
		git checkout A &&
		echo new >newfile &&
		git add newfile &&
		git stack create child &&
		test "$(git symbolic-ref --short HEAD)" = "child" &&
		test "$(git rev-parse child)" != "$(git rev-parse A)" &&
		test "$(git rev-parse child^)" = "$(git rev-parse A)"
	)
'

test_expect_success 'create rejects invalid and fully-qualified names' '
	test_when_finished "rm -rf ws" &&
	git init ws &&
	(
		cd ws &&
		setup &&
		test_must_fail git stack create refs/heads/foo &&
		test_must_fail git stack create "bad..name"
	)
'

test_expect_success 'create refuses an existing branch' '
	test_when_finished "rm -rf ws" &&
	git init ws &&
	(
		cd ws &&
		setup &&
		git checkout A &&
		test_must_fail git stack create B
	)
'

test_expect_success 'delete removes a branch and re-roots children' '
	test_when_finished "rm -rf ws" &&
	git init ws &&
	(
		cd ws &&
		setup &&
		git checkout main &&
		git stack delete A &&
		test_must_fail git rev-parse --verify refs/heads/A &&
		# B re-roots onto the trunk now that A is gone.
		git checkout B &&
		git stack show --parent --porcelain >out &&
		grep "^main	" out
	)
'

test_expect_success 'delete refuses the checked-out branch' '
	test_when_finished "rm -rf ws" &&
	git init ws &&
	(
		cd ws &&
		setup &&
		git checkout A &&
		test_must_fail git stack delete A 2>err &&
		test_grep -i "checked out" err
	)
'

test_expect_success 'pop deletes current branch and moves to its parent' '
	test_when_finished "rm -rf ws" &&
	git init ws &&
	(
		cd ws &&
		setup &&
		git checkout B &&
		git stack pop &&
		test "$(git symbolic-ref --short HEAD)" = "A" &&
		test_must_fail git rev-parse --verify refs/heads/B
	)
'

test_expect_success 'rename moves the branch and HEAD, preserving shape' '
	test_when_finished "rm -rf ws" &&
	git init ws &&
	(
		cd ws &&
		setup &&
		git checkout B &&
		oldtip=$(git rev-parse B) &&
		git stack rename renamed &&
		test "$(git symbolic-ref --short HEAD)" = "renamed" &&
		test "$(git rev-parse renamed)" = "$oldtip" &&
		test_must_fail git rev-parse --verify refs/heads/B &&
		git stack show --parent --porcelain >out &&
		grep "^A	" out
	)
'

test_expect_success 'rename refuses an existing destination' '
	test_when_finished "rm -rf ws" &&
	git init ws &&
	(
		cd ws &&
		setup &&
		git checkout B &&
		test_must_fail git stack rename A
	)
'

test_done
