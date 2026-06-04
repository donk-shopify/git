#!/bin/sh

test_description='git stack rebase: topology-derived splice engine'

GIT_TEST_DEFAULT_INITIAL_BRANCH_NAME=main
export GIT_TEST_DEFAULT_INITIAL_BRANCH_NAME

. ./test-lib.sh

# main ── A ── B ── C   (linear), then advance main by one commit.
setup_linear () {
	test_commit base &&
	git checkout -b A &&
	test_commit a1 &&
	git checkout -b B &&
	test_commit b1 &&
	git checkout -b C &&
	test_commit c1 &&
	git checkout main &&
	test_commit moved &&
	git checkout C
}

# Assert <child> sits directly on <parent>: exactly <n> unique commits.
assert_on () {
	parent=$1 child=$2 n=$3 &&
	got=$(git rev-list --count "$parent..$child") &&
	test "$got" = "$n"
}

test_expect_success 'rebase refuses on a detached HEAD' '
	test_when_finished "rm -rf ws" &&
	git init ws &&
	(
		cd ws &&
		setup_linear &&
		git checkout --detach &&
		test_must_fail git stack rebase 2>err &&
		test_grep -i "detached" err
	)
'

test_expect_success 'default leg rebases root..entry onto moved trunk' '
	test_when_finished "rm -rf ws" &&
	git init ws &&
	(
		cd ws &&
		setup_linear &&
		git stack rebase &&

		# A now sits directly on the advanced trunk.
		test "$(git merge-base A main)" = "$(git rev-parse main)" &&
		assert_on main A 1 &&
		assert_on A B 1 &&
		assert_on B C 1
	)
'

test_expect_success 'rebase --only moves just the current branch' '
	test_when_finished "rm -rf ws" &&
	git init ws &&
	(
		cd ws &&
		setup_linear &&
		git checkout A &&
		oldB=$(git rev-parse B) &&
		git stack rebase --only &&
		test "$(git merge-base A main)" = "$(git rev-parse main)" &&
		assert_on main A 1 &&
		# B was left untouched by --only.
		test "$(git rev-parse B)" = "$oldB"
	)
'

test_expect_success 'rebase --descendants carries the subtree' '
	test_when_finished "rm -rf ws" &&
	git init ws &&
	(
		cd ws &&
		setup_linear &&
		git checkout A &&
		git stack rebase --descendants &&
		test "$(git merge-base A main)" = "$(git rev-parse main)" &&
		assert_on main A 1 &&
		assert_on A B 1 &&
		assert_on B C 1
	)
'

test_expect_success 'rebase --all rebases a diamond per-leg' '
	test_when_finished "rm -rf ws" &&
	git init ws &&
	(
		cd ws &&
		test_commit base &&
		git checkout -b A &&
		test_commit a1 &&
		git checkout -b B &&
		test_commit b1 &&
		git checkout -b C A &&
		test_commit c1 &&
		git checkout main &&
		test_commit moved &&

		git checkout B &&
		git stack rebase --all &&

		test "$(git merge-base A main)" = "$(git rev-parse main)" &&
		assert_on main A 1 &&
		assert_on A B 1 &&
		assert_on A C 1
	)
'

test_expect_success 'rebase is a no-op when already current' '
	test_when_finished "rm -rf ws" &&
	git init ws &&
	(
		cd ws &&
		test_commit base &&
		git checkout -b A &&
		test_commit a1 &&
		git checkout -b B &&
		test_commit b1 &&
		oldA=$(git rev-parse A) &&
		oldB=$(git rev-parse B) &&
		git stack rebase &&
		test "$(git rev-parse A)" = "$oldA" &&
		test "$(git rev-parse B)" = "$oldB"
	)
'

test_done
