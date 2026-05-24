#!/bin/sh

test_description='git stack structure-preserving rewrites'

GIT_TEST_DEFAULT_INITIAL_BRANCH_NAME=main
export GIT_TEST_DEFAULT_INITIAL_BRANCH_NAME

. ./test-lib.sh

# Builds (commits flow left-to-right inside each branch):
#   main : base
#   A    : base <- a1
#   B    : base <- a1 <- b1
setup_two_branch_stack () {
	git init "$1" &&
	(
		cd "$1" &&
		test_commit base &&
		git stack init &&
		git stack create A &&
		test_commit a1 &&
		git stack create B &&
		test_commit b1
	)
}

# -------------------------------------------------------------------
# modify (C24 tests / C25 implementation)
# -------------------------------------------------------------------

test_expect_success 'modify --amend on a leaf branch rewrites HEAD' '
	test_when_finished "rm -rf w" &&
	git init w &&
	(
		cd w &&
		test_commit base &&
		git stack init &&
		git stack create feat &&
		test_commit a1 &&
		echo touched >a1.t &&
		git add a1.t &&
		old_head=$(git rev-parse HEAD) &&
		old_parent=$(git rev-parse HEAD^) &&
		git stack modify &&
		new_head=$(git rev-parse HEAD) &&
		test "$new_head" != "$old_head" &&
		# Parent of the rewritten commit equals the prior parent.
		test "$(git rev-parse HEAD^)" = "$old_parent"
	)
'

test_expect_success 'modify -c on a leaf branch adds a commit' '
	test_when_finished "rm -rf w" &&
	git init w &&
	(
		cd w &&
		test_commit base &&
		git stack init &&
		git stack create feat &&
		test_commit a1 &&
		old_head=$(git rev-parse HEAD) &&
		echo new >new.t &&
		git add new.t &&
		git stack modify -c -m "added" &&
		new_head=$(git rev-parse HEAD) &&
		test "$new_head" != "$old_head" &&
		test "$(git rev-parse HEAD^)" = "$old_head"
	)
'

test_expect_success 'modify --amend replays a single descendant via the sequencer' '
	test_when_finished "rm -rf w" &&
	setup_two_branch_stack w &&
	(
		cd w &&
		git switch A &&
		echo amend >>a1.t &&
		git add a1.t &&
		old_B=$(git rev-parse B) &&
		git stack modify &&
		new_A=$(git rev-parse refs/heads/A) &&
		new_B=$(git rev-parse refs/heads/B) &&
		# A was amended; HEAD points at the new tip.
		test "$new_A" = "$(git rev-parse HEAD)" &&
		# B was replayed onto the new A, so its tip changed.
		test "$new_B" != "$old_B" &&
		# B is still a descendant of A.
		test "$(git rev-parse refs/heads/B^)" = "$new_A" &&
		# refs/stack/B advanced to the new A tip.
		test "$(git rev-parse refs/stack/B)" = "$new_A"
	)
'

test_done
