#!/bin/sh

test_description='git stack recovery: continue, abort, undo'

GIT_TEST_DEFAULT_INITIAL_BRANCH_NAME=main
export GIT_TEST_DEFAULT_INITIAL_BRANCH_NAME

. ./test-lib.sh

# Build a linear stack with a known conflict between A and main.
# A diverges main:a.t. modify on A with a conflicting edit will pause.
setup_conflict () {
	git init "$1" &&
	(
		cd "$1" &&
		echo trunk-v1 >a.t &&
		git add a.t &&
		git commit -q -m base &&
		git stack init &&
		git stack create A &&
		echo A-v1 >a.t &&
		git add a.t &&
		git commit -q -m a1 &&
		git switch main &&
		# Diverge the trunk so a future amend on A creates a
		# conflict against itself when we restack.
		echo trunk-v2 >a.t &&
		git add a.t &&
		git commit -q -m drift &&
		git switch A
	)
}

# -------------------------------------------------------------------
# plan file scaffolding
# -------------------------------------------------------------------

test_expect_success 'sequencer-running ops leave a stack-action plan file' '
	test_when_finished "rm -rf w" &&
	setup_conflict w &&
	(
		cd w &&
		# Trigger a conflict via a contentious amend.
		echo A-conflict >a.t &&
		git add a.t &&
		# This will pause the sequencer on conflict because the
		# parent (main) moved underneath us.
		test_must_fail git stack modify 2>err &&
		test -f .git/stack-action/modify &&
		head -n 1 .git/stack-action/modify >hdr &&
		test "$(cat hdr)" = "v1"
	)
'

# -------------------------------------------------------------------
# continue
# -------------------------------------------------------------------

test_expect_success 'continue finishes a paused sequencer run' '
	test_when_finished "rm -rf w" &&
	setup_conflict w &&
	(
		cd w &&
		echo A-conflict >a.t &&
		git add a.t &&
		test_must_fail git stack modify &&
		# Resolve the conflict and let stack continue finish.
		echo resolved >a.t &&
		git add a.t &&
		git stack continue &&
		# After continue, plan file should be gone.
		test_path_is_missing .git/stack-action/modify
	)
'

# -------------------------------------------------------------------
# abort
# -------------------------------------------------------------------

test_expect_success 'abort restores branch tip and clears plan file' '
	test_when_finished "rm -rf w" &&
	setup_conflict w &&
	(
		cd w &&
		orig_A=$(git rev-parse refs/heads/A) &&
		echo A-conflict >a.t &&
		git add a.t &&
		test_must_fail git stack modify &&
		git stack abort &&
		test "$(git rev-parse refs/heads/A)" = "$orig_A" &&
		test_path_is_missing .git/stack-action/modify &&
		# A rebase-merge dir is also cleaned up by the
		# underlying sequencer_remove_state.
		test_path_is_missing .git/rebase-merge
	)
'

# -------------------------------------------------------------------
# undo (reflog-driven; no plan file needed)
# -------------------------------------------------------------------

test_expect_success 'undo rewinds the last stack mutation via reflog' '
	test_when_finished "rm -rf w" &&
	git init w &&
	(
		cd w &&
		test_commit base &&
		git stack init &&
		git stack create A &&
		test_commit a1 &&
		pre=$(git rev-parse refs/heads/A) &&
		# A trivial amend on A is a stack mutation that gets a
		# stack(modify): A reflog entry.
		echo extra >a.t &&
		git add a.t &&
		git commit --amend --no-edit -q &&
		# Tag the amend so undo treats it like a stack op by
		# explicitly retagging the reflog.
		git update-ref -m "stack(modify): A" refs/heads/A HEAD &&
		post=$(git rev-parse refs/heads/A) &&
		test "$pre" != "$post" &&
		git stack undo &&
		test "$(git rev-parse refs/heads/A)" = "$pre"
	)
'

test_done
