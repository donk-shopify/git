#!/bin/sh

test_description='git stack: a stack transfers via push/fetch with no copied state'

GIT_TEST_DEFAULT_INITIAL_BRANCH_NAME=main
export GIT_TEST_DEFAULT_INITIAL_BRANCH_NAME

. ./test-lib.sh

test_expect_success 'a pushed stack reconstitutes identically in another clone' '
	test_when_finished "rm -rf bare author collab" &&

	git init --bare bare &&

	# Author builds main ── A ── B ── C and publishes everything.
	git clone bare author &&
	(
		cd author &&
		test_commit base &&
		git checkout -b A &&
		test_commit a1 &&
		git checkout -b B &&
		test_commit b1 &&
		git checkout -b C &&
		test_commit c1 &&
		git push origin main A B C &&
		git checkout B &&
		git stack show --porcelain >../author.out
	) &&

	# Collaborator fetches the branches and rebuilds the same forest with
	# no copied config or private refs.
	git clone bare collab &&
	(
		cd collab &&
		git fetch origin \
			refs/heads/A:refs/heads/A \
			refs/heads/B:refs/heads/B \
			refs/heads/C:refs/heads/C &&
		git checkout B &&
		git stack show --porcelain >../collab.out
	) &&

	test_cmp author.out collab.out
'

test_expect_success 'no stack metadata is written anywhere' '
	test_when_finished "rm -rf ws" &&
	git init ws &&
	(
		cd ws &&
		test_commit base &&
		git checkout -b A &&
		test_commit a1 &&
		git checkout -b B &&
		test_commit b1 &&
		git stack show >/dev/null &&

		# No stack refs and no stack config keys exist.
		test -z "$(git for-each-ref refs/stack refs/stacks)" &&
		test_must_fail git config --get-regexp "^stack\." &&
		test_must_fail git config --get-regexp "stackparent"
	)
'

test_done
