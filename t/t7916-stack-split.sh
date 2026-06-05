#!/bin/sh

test_description='git stack split: --by-commit and --by-file on topology'

GIT_TEST_DEFAULT_INITIAL_BRANCH_NAME=main
export GIT_TEST_DEFAULT_INITIAL_BRANCH_NAME

. ./test-lib.sh

assert_on () {
	parent=$1 child=$2 n=$3 &&
	got=$(git rev-list --count "$parent..$child") &&
	test "$got" = "$n"
}

test_expect_success 'split --by-commit splits a branch into a chain' '
	test_when_finished "rm -rf ws" &&
	git init ws &&
	(
		cd ws &&
		test_commit base &&
		git checkout -b A &&
		test_commit a1 &&
		test_commit a2 &&
		test_commit a3 &&

		git stack split --by-commit A2 A3 &&

		# A keeps a1; A2 takes a2; A3 takes a3.
		assert_on main A 1 &&
		assert_on A A2 1 &&
		assert_on A2 A3 1 &&
		test "$(git log -1 --format=%s A)" = a1 &&
		test "$(git log -1 --format=%s A2)" = a2 &&
		test "$(git log -1 --format=%s A3)" = a3 &&

		# The inferred forest is the new chain.
		git stack show --porcelain >out &&
		grep "^A	" out | cut -f3 | grep -qx main &&
		grep "^A2	" out | cut -f3 | grep -qx A &&
		grep "^A3	" out | cut -f3 | grep -qx A2
	)
'

test_expect_success 'split --by-commit re-roots existing children onto the new top' '
	test_when_finished "rm -rf ws" &&
	git init ws &&
	(
		cd ws &&
		test_commit base &&
		git checkout -b A &&
		test_commit a1 &&
		test_commit a2 &&
		test_commit a3 &&
		git checkout -b B &&
		test_commit b1 &&

		git checkout A &&
		git stack split --by-commit A2 A3 &&

		# B now sits directly on A3 (the new top) with only its own commit.
		assert_on A3 B 1 &&
		git stack show B --parent --porcelain >out &&
		cut -f1 out | grep -qx A3
	)
'

test_expect_success 'split --by-commit refuses fewer commits than names' '
	test_when_finished "rm -rf ws" &&
	git init ws &&
	(
		cd ws &&
		test_commit base &&
		git checkout -b A &&
		test_commit a1 &&
		test_must_fail git stack split --by-commit X Y 2>err &&
		test_grep "not enough commits" err
	)
'

test_expect_success 'split --by-commit refuses an existing target name' '
	test_when_finished "rm -rf ws" &&
	git init ws &&
	(
		cd ws &&
		test_commit base &&
		git checkout -b A &&
		test_commit a1 &&
		test_commit a2 &&
		git branch taken main &&
		test_must_fail git stack split --by-commit taken 2>err &&
		test_grep "already exists" err
	)
'

test_expect_success 'split --by-file moves matching paths to a new branch above' '
	test_when_finished "rm -rf ws" &&
	git init ws &&
	(
		cd ws &&
		test_commit base &&
		git checkout -b A &&
		echo aaa >a.txt &&
		echo bbb >b.txt &&
		git add a.txt b.txt &&
		git commit -q -m mixed &&

		git stack split --by-file a.txt a-only &&

		# A keeps b.txt but not a.txt.
		git diff --quiet main..A -- a.txt &&
		test_must_fail git diff --quiet main..A -- b.txt &&
		# a-only carries a.txt on top of A.
		test_must_fail git diff --quiet A..a-only -- a.txt &&
		# a-only is the inferred child of A.
		assert_on A a-only 1 &&
		git stack show a-only --parent --porcelain >out &&
		cut -f1 out | grep -qx A
	)
'

test_expect_success 'split --by-file re-splices descendants onto the new top' '
	test_when_finished "rm -rf ws" &&
	git init ws &&
	(
		cd ws &&
		test_commit base &&
		git checkout -b A &&
		echo aaa >a.txt &&
		echo bbb >b.txt &&
		git add a.txt b.txt &&
		git commit -q -m mixed &&
		git checkout -b B &&
		test_commit b1 &&

		git checkout A &&
		git stack split --by-file a.txt a-only &&

		# B keeps only its own commit, now atop a-only.
		assert_on a-only B 1 &&
		git stack show B --parent --porcelain >out &&
		cut -f1 out | grep -qx a-only
	)
'

test_expect_success 'split --by-file refuses when nothing matches' '
	test_when_finished "rm -rf ws" &&
	git init ws &&
	(
		cd ws &&
		test_commit base &&
		git checkout -b A &&
		echo aaa >a.txt &&
		git add a.txt &&
		git commit -q -m only-a &&
		test_must_fail git stack split --by-file nope.txt newbr 2>err &&
		test_grep "no matching changes" err
	)
'

test_expect_success 'split refuses on a detached HEAD' '
	test_when_finished "rm -rf ws" &&
	git init ws &&
	(
		cd ws &&
		test_commit base &&
		git checkout -b A &&
		test_commit a1 &&
		test_commit a2 &&
		git checkout --detach &&
		test_must_fail git stack split --by-commit X 2>err &&
		test_grep "detached" err
	)
'

test_done
