#!/bin/sh

test_description='git stack reorder: replay a leg in a new order on topology'

GIT_TEST_DEFAULT_INITIAL_BRANCH_NAME=main
export GIT_TEST_DEFAULT_INITIAL_BRANCH_NAME

. ./test-lib.sh

assert_on () {
	parent=$1 child=$2 n=$3 &&
	got=$(git rev-list --count "$parent..$child") &&
	test "$got" = "$n"
}

# main ── A(fa) ── B(fb), each branch a single independent-file commit.
setup_ab () {
	test_commit base &&
	git checkout -b A &&
	echo a >fa &&
	git add fa &&
	git commit -q -m a1 &&
	git checkout -b B &&
	echo b >fb &&
	git add fb &&
	git commit -q -m b1
}

test_expect_success 'reorder swaps two branches in a leg' '
	test_when_finished "rm -rf ws" &&
	git init ws &&
	(
		cd ws &&
		setup_ab &&

		git stack reorder B A &&

		# New chain: main <- B <- A.
		assert_on main B 1 &&
		assert_on B A 1 &&
		# B now carries fb directly off main, A carries fa on top.
		git cat-file -e B:fb &&
		test_must_fail git cat-file -e B:fa &&
		git cat-file -e A:fa &&
		git cat-file -e A:fb &&
		git stack show --porcelain >out &&
		grep "^B	" out | cut -f3 | grep -qx main &&
		grep "^A	" out | cut -f3 | grep -qx B
	)
'

test_expect_success 'reorder keeps a leg sitting on its external parent' '
	test_when_finished "rm -rf ws" &&
	git init ws &&
	(
		cd ws &&
		test_commit base &&
		git checkout -b root &&
		test_commit r1 &&
		git checkout -b A &&
		echo a >fa &&
		git add fa &&
		git commit -q -m a1 &&
		git checkout -b B &&
		echo b >fb &&
		git add fb &&
		git commit -q -m b1 &&

		git stack reorder B A &&

		# root is untouched; B then A sit on top of it.
		assert_on root B 1 &&
		assert_on B A 1 &&
		test "$(git rev-parse root)" = "$(git merge-base root B)"
	)
'

test_expect_success 'reorder refuses a non-contiguous set' '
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
		test_must_fail git stack reorder A C 2>err &&
		test_grep "contiguous" err
	)
'

test_expect_success 'reorder refuses fewer than two branches' '
	test_when_finished "rm -rf ws" &&
	git init ws &&
	(
		cd ws &&
		setup_ab &&
		test_must_fail git stack reorder A 2>err &&
		test_grep "at least two" err
	)
'

test_expect_success 'reorder refuses leaving a child orphaned' '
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
		# Reordering A and B would orphan C, whose parent B is in the set.
		test_must_fail git stack reorder A B 2>err &&
		test_grep "orphan" err
	)
'

test_done
