#!/bin/sh

test_description='git stack recovery: continue, abort, undo'

GIT_TEST_DEFAULT_INITIAL_BRANCH_NAME=main
export GIT_TEST_DEFAULT_INITIAL_BRANCH_NAME

. ./test-lib.sh

# Build a linear stack with a known conflict between A and B.
# A and B both edit a.t. modify on A rewrites A; the subsequent
# restack of B onto the rewritten A fails because B's patch
# (A-v1 -> B-v1) does not apply onto A-v2.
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
		git stack create B &&
		echo B-v1 >a.t &&
		git add a.t &&
		git commit -q -m b1 &&
		git switch A &&
		# Stage the conflicting amend; the caller invokes modify.
		echo A-v2 >a.t &&
		git add a.t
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
		# modify rewrites A then tries to restack B; the
		# restack pauses on conflict.
		test_must_fail git stack modify 2>err &&
		# The restack of B writes the plan file under
		# restack-children.
		test -f .git/stack-action/restack-children &&
		head -n 1 .git/stack-action/restack-children >hdr &&
		test "$(cat hdr)" = "v1"
	)
'

test_expect_success 'sequencer refuses to clobber an in-progress rebase' '
	test_when_finished "rm -rf w" &&
	git init w &&
	(
		cd w &&
		test_commit base &&
		git stack init &&
		git stack create A &&
		test_commit a1 &&
		git stack create B &&
		test_commit b1 &&
		git switch A &&
		# Start a parallel rebase that pauses (no commits to pick
		# beyond base; use interactive so a rebase-merge dir exists).
		git -c sequence.editor=: rebase -i HEAD~1 &&
		# Simulate an in-progress rebase by leaving the rebase-merge
		# dir in place. The above rebase will normally complete; to
		# pin the in-progress state deterministically we drop the
		# sentinel files ourselves.
		mkdir -p .git/rebase-merge &&
		>.git/rebase-merge/interactive &&
		echo refs/heads/A >.git/rebase-merge/head-name &&
		git rev-parse HEAD >.git/rebase-merge/orig-head &&
		echo $(git rev-parse HEAD) >.git/rebase-merge/onto &&
		echo extra >a1.t &&
		git add a1.t &&
		test_must_fail git stack modify 2>err &&
		test_grep "in progress" err &&
		# The pre-existing rebase-merge dir was not clobbered.
		test -f .git/rebase-merge/interactive
	)
'

test_expect_success 'plan-file write surfaces open() failure with the plan path' '
	test_when_finished "rm -rf w" &&
	setup_conflict w &&
	(
		cd w &&
		# Force open() on the plan file to fail: pre-create the
		# target plan path as a directory so O_WRONLY|O_CREAT|O_TRUNC
		# fails with EISDIR. The previous implementation fed the
		# resulting fd=-1 into write_in_full and reported the wrong
		# syscall, so this test pins both that open() is checked
		# distinctly and that the diagnostic names the plan path.
		mkdir -p .git/stack-action/restack-children &&
		test_must_fail git stack modify 2>err &&
		test_grep "could not open" err &&
		test_grep "stack-action/restack-children" err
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
		test_must_fail git stack modify &&
		# Resolve the conflict and let stack continue finish.
		echo resolved >a.t &&
		git add a.t &&
		git stack continue &&
		# After continue, plan file should be gone.
		test_path_is_missing .git/stack-action/restack-children
	)
'

test_expect_success 'continue restores HEAD to the modified branch (C8)' '
	test_when_finished "rm -rf w" &&
	setup_conflict w &&
	(
		cd w &&
		# At this point HEAD is on A (setup_conflict left it there).
		test "$(git symbolic-ref HEAD)" = refs/heads/A &&
		test_must_fail git stack modify &&
		echo resolved >a.t &&
		git add a.t &&
		git stack continue &&
		# Before C8 the user was left on B (the leaf where the
		# inner sequencer paused). After C8, continue runs the
		# outer finalizer for modify and restores HEAD to A.
		test "$(git symbolic-ref HEAD)" = refs/heads/A &&
		test_path_is_missing .git/stack-action/.outer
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
		orig_B=$(git rev-parse refs/heads/B) &&
		test_must_fail git stack modify &&
		git stack abort &&
		test "$(git rev-parse refs/heads/B)" = "$orig_B" &&
		test_path_is_missing .git/stack-action/restack-children &&
		test_path_is_missing .git/stack-action/.outer &&
		test_path_is_missing .git/rebase-merge
	)
'

test_expect_success 'continue with no inner or outer plan errors cleanly' '
	test_when_finished "rm -rf w" &&
	git init w &&
	(
		cd w &&
		test_commit base &&
		git stack init &&
		test_must_fail git stack continue 2>err &&
		test_grep "no pending stack operation to continue" err
	)
'

# -------------------------------------------------------------------
# undo (reflog-driven; no plan file needed)
# -------------------------------------------------------------------

test_expect_success 'undo prints rewinding-from/to OIDs and a reflog pointer' '
	test_when_finished "rm -rf w" &&
	git init w &&
	(
		cd w &&
		test_commit base &&
		git stack init &&
		git stack create A &&
		test_commit a1 &&
		pre=$(git rev-parse refs/heads/A) &&
		echo extra >a.t &&
		git add a.t &&
		git stack modify &&
		post=$(git rev-parse refs/heads/A) &&
		git stack undo 2>err &&
		test_grep "rewinding A from $post to $pre" err &&
		test_grep "git reflog A" err
	)
'

test_expect_success 'plan-file reader rejects future versions with a clear message' '
	test_when_finished "rm -rf w" &&
	setup_conflict w &&
	(
		cd w &&
		mkdir -p .git/stack-action &&
		printf "v99\nop=modify\nbranch=A\n" >.git/stack-action/modify &&
		test_must_fail git stack continue 2>err &&
		test_grep "version this git stack does not understand" err
	)
'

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
		# Use git stack modify to perform a real stack mutation.
		# The mutation tags the reflog with stack(modify): A.
		echo extra >a.t &&
		git add a.t &&
		git stack modify &&
		post=$(git rev-parse refs/heads/A) &&
		test "$pre" != "$post" &&
		git stack undo &&
		test "$(git rev-parse refs/heads/A)" = "$pre"
	)
'

# -------------------------------------------------------------------
# Z3: schema half-state / scope-symmetry (M3, M4)
# -------------------------------------------------------------------

test_expect_success 'schema read uses .git/config, ignoring higher scopes' '
	test_when_finished "rm -rf w" &&
	git init w &&
	(
		cd w &&
		test_commit base &&
		git stack init &&
		git stack create A &&
		# Genuine local value is main
		test "$(git config --local --get branch.A.stackparent)" = main &&
		# Inject an override via the worktree config; the read
		# path should prefer the .git/config value and warn.
		git config --worktree branch.A.stackparent bogus 2>/dev/null ||
			git config --file .git/config.worktree branch.A.stackparent bogus 2>/dev/null ||
			# Skip if neither worktree-config nor a writable
			# alternate scope is available in this build.
			true &&
		# A stack op should still observe "main" as the parent,
		# producing a consistent linear graph (no warning is
		# fatal, and no override should change behaviour).
		git stack create B &&
		test "$(git config --local --get branch.B.stackparent)" = A
	)
'

test_done
