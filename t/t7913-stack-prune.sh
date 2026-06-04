#!/bin/sh

test_description='git stack prune: drop members no longer on the remote'

GIT_TEST_DEFAULT_INITIAL_BRANCH_NAME=main
export GIT_TEST_DEFAULT_INITIAL_BRANCH_NAME

. ./test-lib.sh

# main ── A ── B ── C, with remote-tracking refs simulated by hand.
setup () {
	test_commit base &&
	git checkout -b A &&
	test_commit a1 &&
	git checkout -b B &&
	test_commit b1 &&
	git checkout -b C &&
	test_commit c1 &&
	# Pretend origin still has A and C but B was merged/deleted.
	git update-ref refs/remotes/origin/A refs/heads/A &&
	git update-ref refs/remotes/origin/C refs/heads/C
}

test_expect_success 'prune deletes members absent from the remote' '
	test_when_finished "rm -rf ws" &&
	git init ws &&
	(
		cd ws &&
		setup &&
		git checkout A &&
		git stack prune origin &&
		git rev-parse --verify refs/heads/A &&
		git rev-parse --verify refs/heads/C &&
		test_must_fail git rev-parse --verify refs/heads/B
	)
'

test_expect_success 'prune --dry-run lists without deleting' '
	test_when_finished "rm -rf ws" &&
	git init ws &&
	(
		cd ws &&
		setup &&
		git checkout A &&
		git stack prune --dry-run origin >out &&
		grep B out &&
		git rev-parse --verify refs/heads/B
	)
'

test_expect_success 'prune protects the checked-out branch' '
	test_when_finished "rm -rf ws" &&
	git init ws &&
	(
		cd ws &&
		setup &&
		# Drop B''s remote ref too, then sit on B.
		git checkout B &&
		git stack prune origin 2>err &&
		# B is checked out, so it is kept and reported.
		git rev-parse --verify refs/heads/B &&
		test_grep -i "checked out" err
	)
'

test_expect_success 'prune makes no network call' '
	test_when_finished "rm -rf ws" &&
	git init ws &&
	(
		cd ws &&
		setup &&
		git checkout A &&
		git config remote.origin.url "https://invalid.invalid/none.git" &&
		git stack prune origin &&
		test_must_fail git rev-parse --verify refs/heads/B
	)
'

test_done
