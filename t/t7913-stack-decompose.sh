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

test_expect_success 'split refuses on a non-leaf branch and leaves graph intact' '
	test_when_finished "rm -rf w" &&
	git init w &&
	(
		cd w &&
		test_commit base &&
		git stack init &&
		git stack create A &&
		test_commit a1 &&
		test_commit a2 &&
		git stack create B &&
		test_commit b1 &&
		git switch A &&
		A_oid=$(git rev-parse refs/heads/A) &&
		A_base=$(git rev-parse refs/stack/A) &&
		B_parent=$(git config --local branch.B.stackParent) &&
		B_base=$(git rev-parse refs/stack/B) &&
		# --by-commit
		test_must_fail git stack split --by-commit A2 2>err &&
		test_grep "refusing to split" err &&
		test_grep "\-\-force" err &&
		test "$(git rev-parse refs/heads/A)" = "$A_oid" &&
		test "$(git rev-parse refs/stack/A)" = "$A_base" &&
		test "$(git config --local branch.B.stackParent)" = "$B_parent" &&
		test "$(git rev-parse refs/stack/B)" = "$B_base"
	)
'

# -------------------------------------------------------------------
# split --by-file (C42 tests / C43 implementation)
# -------------------------------------------------------------------

# A single commit that touches two files is split: the named pathspec
# moves to a NEW branch on top of the current one, and the current
# branch's tip is rewritten to no longer include those changes.

test_expect_success 'split --by-file moves matching paths to a new branch above' '
	test_when_finished "rm -rf w" &&
	git init w &&
	(
		cd w &&
		test_commit base &&
		git stack init &&
		git stack create feat &&
		# A single commit touching two files.
		echo aaa >a.txt &&
		echo bbb >b.txt &&
		git add a.txt b.txt &&
		git commit -q -m mixed &&
		# Split: move a.txt out of feat into a new branch a-only.
		git stack split --by-file a.txt a-only &&
		# feat tip no longer has a.txt as a change vs main.
		test_must_fail git diff --quiet refs/heads/main..refs/heads/feat -- b.txt &&
		git diff --quiet refs/heads/main..refs/heads/feat -- a.txt &&
		# a-only contains a.txt (relative to feat).
		test_must_fail git diff --quiet refs/heads/feat..refs/heads/a-only -- a.txt &&
		# a-only tip equals what feat used to be (full original tree).
		test "$(git ls-tree -r --name-only refs/heads/a-only | sort)" = "$(printf "%s\n" a.txt b.txt base.t)" &&
		# Schema: a-only is parented at feat.
		test "$(git config branch.a-only.stackparent)" = feat &&
		test "$(git rev-parse refs/stack/a-only)" = "$(git rev-parse refs/heads/feat)"
	)
'

test_expect_success 'split --by-file refuses when the pathspec matches no changes' '
	test_when_finished "rm -rf w" &&
	git init w &&
	(
		cd w &&
		test_commit base &&
		git stack init &&
		git stack create feat &&
		echo aaa >a.txt &&
		git add a.txt &&
		git commit -q -m only-a &&
		test_must_fail git stack split --by-file nothere.txt newbr 2>err &&
		test_grep "no matching changes" err
	)
'

test_expect_success 'split --by-file refuses on the bottom commit (no parent diff)' '
	test_when_finished "rm -rf w" &&
	git init w &&
	(
		cd w &&
		test_commit base &&
		git stack init &&
		git switch -c root_branch &&
		# root_branch has no recorded base inside the stack (no
		# create), so split --by-file has no parent diff to work
		# with. Refuses.
		test_must_fail git stack split --by-file base.t newbr 2>err &&
		test_grep "not a tracked stack branch" err
	)
'

# -------------------------------------------------------------------
# split --by-hunk (C45 tests / C46 implementation)
# -------------------------------------------------------------------

# split --by-hunk uses run_add_p interactively. Tests script the
# stdin responses: 'y' keeps the hunk in the current branch's new tip,
# 'n' lifts it to the new branch above. 'q' aborts the picker but
# accepts what was selected so far (matching add -p semantics).

test_expect_success 'split --by-hunk with all-y refuses (all hunks would stay)' '
	test_when_finished "rm -rf w" &&
	git init w &&
	(
		cd w &&
		test_commit base &&
		git stack init &&
		git stack create feat &&
		echo first >a.txt &&
		echo "" >>a.txt &&
		echo middle >>a.txt &&
		echo "" >>a.txt &&
		echo last >>a.txt &&
		git add a.txt &&
		git commit -q -m multi-hunk &&
		# Reply "y" to every hunk -- nothing moves out.
		yes y | test_must_fail git stack split --by-hunk newbr 2>err &&
		test_grep "all hunks selected" err
	)
'

test_expect_success 'split --by-hunk with all-n refuses (current would lose every change)' '
	test_when_finished "rm -rf w" &&
	git init w &&
	(
		cd w &&
		test_commit base &&
		git stack init &&
		git stack create feat &&
		echo first >a.txt &&
		git add a.txt &&
		git commit -q -m only-a &&
		yes n | test_must_fail git stack split --by-hunk newbr 2>err &&
		test_grep "no hunks selected" err
	)
'

test_expect_success 'split --by-hunk refuses on untracked branches' '
	test_when_finished "rm -rf w" &&
	git init w &&
	(
		cd w &&
		test_commit base &&
		git stack init &&
		git switch -c free_branch &&
		echo aaa >a.txt &&
		git add a.txt &&
		git commit -q -m a &&
		yes y | test_must_fail git stack split --by-hunk newbr 2>err &&
		test_grep "not a tracked stack branch" err
	)
'

test_done
