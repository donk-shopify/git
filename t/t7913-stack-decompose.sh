#!/bin/sh

test_description='git stack hunk-level decomposition (split / absorb)'

GIT_TEST_DEFAULT_INITIAL_BRANCH_NAME=main
export GIT_TEST_DEFAULT_INITIAL_BRANCH_NAME

. ./test-lib.sh

# -------------------------------------------------------------------
# split --by-commit (C40 tests / C41 implementation)
# -------------------------------------------------------------------

# A branch with N commits, split --by-commit with k new names, leaves
# the current branch with the OLDEST commit and assigns each subsequent
# commit to the next named branch in order. Result: a linear chain of
# (1 + k) branches, each with one commit.

test_expect_success 'split --by-commit splits a 3-commit branch into a 3-branch chain' '
	test_when_finished "rm -rf w" &&
	git init w &&
	(
		cd w &&
		test_commit base &&
		git stack init &&
		git stack create feat &&
		test_commit c1 &&
		test_commit c2 &&
		test_commit c3 &&
		# feat now has c1, c2, c3. Split so feat keeps c1 and the
		# names "feat2", "feat3" take c2 and c3 respectively.
		git stack split --by-commit feat2 feat3 &&
		# feat now points at c1 only.
		test 1 = $(git rev-list --count refs/stack/feat..refs/heads/feat) &&
		git log -1 --format=%s refs/heads/feat | grep -q "^c1$" &&
		# feat2 has c2 and is parented at feat.
		test 1 = $(git rev-list --count refs/stack/feat2..refs/heads/feat2) &&
		git log -1 --format=%s refs/heads/feat2 | grep -q "^c2$" &&
		test "$(git config branch.feat2.stackparent)" = feat &&
		test "$(git rev-parse refs/stack/feat2)" = "$(git rev-parse refs/heads/feat)" &&
		# feat3 has c3 and is parented at feat2.
		test 1 = $(git rev-list --count refs/stack/feat3..refs/heads/feat3) &&
		git log -1 --format=%s refs/heads/feat3 | grep -q "^c3$" &&
		test "$(git config branch.feat3.stackparent)" = feat2 &&
		test "$(git rev-parse refs/stack/feat3)" = "$(git rev-parse refs/heads/feat2)"
	)
'

test_expect_success 'split --by-commit refuses fewer commits than names' '
	test_when_finished "rm -rf w" &&
	git init w &&
	(
		cd w &&
		test_commit base &&
		git stack init &&
		git stack create feat &&
		test_commit c1 &&
		# Only one commit on feat; split into two new branches
		# would require at least 2 + 1 = 3 commits.
		test_must_fail git stack split --by-commit A B 2>err &&
		test_grep "not enough commits" err
	)
'

test_expect_success 'split --by-commit refuses when a target branch already exists' '
	test_when_finished "rm -rf w" &&
	git init w &&
	(
		cd w &&
		test_commit base &&
		git stack init &&
		git stack create feat &&
		test_commit c1 &&
		test_commit c2 &&
		git branch existing main &&
		test_must_fail git stack split --by-commit existing 2>err &&
		test_grep "already exists" err
	)
'

test_done
