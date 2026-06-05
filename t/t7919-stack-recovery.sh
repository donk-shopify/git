#!/bin/sh

test_description='git stack: conflict pause/resume and recovery (stage1)

Covers the durable stack-rebase plan under $GIT_DIR/stack-rebase/, pausing a
rebase on a replay conflict, and the continue/abort/undo recovery commands, plus
the ORT mergeability pre-check.'

GIT_TEST_DEFAULT_INITIAL_BRANCH_NAME=main
export GIT_TEST_DEFAULT_INITIAL_BRANCH_NAME

. ./test-lib.sh

# A stack where rebasing A onto a moved trunk conflicts on conflict.txt, while
# B (child of A) touches an unrelated file and replays cleanly onto a resolved
# A.  main ── c0 ── A ── B, then main advances with a conflicting change.
setup_one_conflict () {
	test_commit c0 &&
	echo base >conflict.txt &&
	git add conflict.txt &&
	git commit -m seed &&
	git checkout -b A &&
	echo fromA >conflict.txt &&
	git commit -am a1 &&
	git checkout -b B &&
	test_commit b1 &&
	git checkout main &&
	echo fromMain >conflict.txt &&
	git commit -am moved &&
	git checkout B
}

# A stack where both A and B conflict in turn (both touch conflict.txt), so a
# resumed rebase has to pause twice.  main ── c0 ── A ── B; main advances.
setup_two_conflicts () {
	test_commit c0 &&
	echo base >conflict.txt &&
	git add conflict.txt &&
	git commit -m seed &&
	git checkout -b A &&
	echo fromA >conflict.txt &&
	git commit -am a1 &&
	git checkout -b B &&
	echo fromB >conflict.txt &&
	git commit -am b1 &&
	git checkout main &&
	echo fromMain >conflict.txt &&
	git commit -am moved &&
	git checkout B
}

assert_on () {
	parent=$1 child=$2 n=$3 &&
	got=$(git rev-list --count "$parent..$child") &&
	test "$got" = "$n"
}

test_expect_success 'rebase conflict pauses with the durable plan persisted' '
	test_when_finished "rm -rf ws" &&
	git init ws &&
	(
		cd ws &&
		setup_one_conflict &&
		oldA=$(git rev-parse A) &&
		test_must_fail git stack rebase &&

		# Native rebase state and the stack plan both persist.
		test -d .git/rebase-merge &&
		test -f .git/stack-rebase/plan &&

		# The conflicted branch A has not moved yet.
		test "$(git rev-parse A)" = "$oldA"
	)
'

test_expect_success 'continue finishes the conflict and completes the leg' '
	test_when_finished "rm -rf ws" &&
	git init ws &&
	(
		cd ws &&
		setup_one_conflict &&
		test_must_fail git stack rebase &&

		echo resolved >conflict.txt &&
		git add conflict.txt &&
		git stack continue &&

		# Plan and native state are gone; the leg is rebuilt.
		test ! -e .git/stack-rebase &&
		test ! -d .git/rebase-merge &&
		test "$(git merge-base A main)" = "$(git rev-parse main)" &&
		assert_on main A 1 &&
		assert_on A B 1 &&
		# HEAD is reattached to the entry branch.
		test "$(git symbolic-ref --short HEAD)" = B
	)
'

test_expect_success 'continue resumes across two conflicts to completion' '
	test_when_finished "rm -rf ws" &&
	git init ws &&
	(
		cd ws &&
		setup_two_conflicts &&
		test_must_fail git stack rebase &&

		# First pause: resolve A.
		echo resolvedA >conflict.txt &&
		git add conflict.txt &&
		test_must_fail git stack continue &&

		# Second pause: resolve B.
		test -f .git/stack-rebase/plan &&
		echo resolvedB >conflict.txt &&
		git add conflict.txt &&
		git stack continue &&

		test ! -e .git/stack-rebase &&
		test "$(git merge-base A main)" = "$(git rev-parse main)" &&
		assert_on main A 1 &&
		assert_on A B 1
	)
'

test_expect_success 'abort restores pre-op refs and reattaches HEAD' '
	test_when_finished "rm -rf ws" &&
	git init ws &&
	(
		cd ws &&
		setup_one_conflict &&
		oldA=$(git rev-parse A) &&
		oldB=$(git rev-parse B) &&
		test_must_fail git stack rebase &&

		git stack abort &&

		test ! -e .git/stack-rebase &&
		test ! -d .git/rebase-merge &&
		test "$(git rev-parse A)" = "$oldA" &&
		test "$(git rev-parse B)" = "$oldB" &&
		test "$(git symbolic-ref --short HEAD)" = B &&
		# Worktree is clean after abort.
		git diff --quiet &&
		git diff --cached --quiet
	)
'

test_expect_success 'abort after a partial multi-leg rebase restores every branch' '
	test_when_finished "rm -rf ws" &&
	git init ws &&
	(
		cd ws &&
		setup_two_conflicts &&
		oldA=$(git rev-parse A) &&
		oldB=$(git rev-parse B) &&
		test_must_fail git stack rebase &&
		echo resolvedA >conflict.txt &&
		git add conflict.txt &&
		# A commits, then B conflicts (second pause).
		test_must_fail git stack continue &&

		git stack abort &&
		test "$(git rev-parse A)" = "$oldA" &&
		test "$(git rev-parse B)" = "$oldB" &&
		test "$(git symbolic-ref --short HEAD)" = B
	)
'

test_expect_success 'undo rewinds the last clean rebase' '
	test_when_finished "rm -rf ws" &&
	git init ws &&
	(
		cd ws &&
		test_commit c0 &&
		git checkout -b A &&
		test_commit a1 &&
		git checkout -b B &&
		test_commit b1 &&
		git checkout main &&
		test_commit moved &&
		git checkout B &&

		oldA=$(git rev-parse A) &&
		oldB=$(git rev-parse B) &&
		git stack rebase &&
		test "$(git rev-parse A)" != "$oldA" &&

		git stack undo &&
		test "$(git rev-parse A)" = "$oldA" &&
		test "$(git rev-parse B)" = "$oldB"
	)
'

test_expect_success 'undo works on a detached HEAD' '
	test_when_finished "rm -rf ws" &&
	git init ws &&
	(
		cd ws &&
		test_commit c0 &&
		git checkout -b A &&
		test_commit a1 &&
		git checkout -b B &&
		test_commit b1 &&
		git checkout main &&
		test_commit moved &&
		git checkout B &&

		oldA=$(git rev-parse A) &&
		oldB=$(git rev-parse B) &&
		git stack rebase &&

		git checkout --detach &&
		git stack undo &&
		test "$(git rev-parse A)" = "$oldA" &&
		test "$(git rev-parse B)" = "$oldB"
	)
'

test_expect_success 'pre-check predicts a conflicting replay' '
	test_when_finished "rm -rf ws" &&
	git init ws &&
	(
		cd ws &&
		setup_one_conflict &&
		GIT_STACK_TRACE_PRECHECK=1 \
			test_must_fail git stack rebase 2>trace &&
		grep "precheck .A. onto .main.: conflict" trace
	)
'

test_expect_success 'pre-check predicts a clean replay' '
	test_when_finished "rm -rf ws" &&
	git init ws &&
	(
		cd ws &&
		test_commit c0 &&
		git checkout -b A &&
		test_commit a1 &&
		git checkout main &&
		test_commit moved &&
		git checkout A &&
		GIT_STACK_TRACE_PRECHECK=1 git stack rebase 2>trace &&
		grep "precheck .A. onto .main.: clean" trace
	)
'

test_expect_success 'continue without a paused operation fails clearly' '
	test_when_finished "rm -rf ws" &&
	git init ws &&
	(
		cd ws &&
		test_commit c0 &&
		test_must_fail git stack continue 2>err &&
		test_grep -i "no stack operation" err
	)
'

test_expect_success 'a starting command refuses while an operation is paused' '
	test_when_finished "rm -rf ws" &&
	git init ws &&
	(
		cd ws &&
		setup_one_conflict &&
		test_must_fail git stack rebase &&
		test_must_fail git stack rebase 2>err &&
		test_grep -i "in progress" err
	)
'

test_expect_success 'modify conflict in the descendant re-splice pauses and resumes' '
	test_when_finished "rm -rf ws" &&
	git init ws &&
	(
		cd ws &&
		# main ── c0 ── seed; A and B both touch f.txt, so amending A
		# conflicts when B is re-spliced onto the rewritten A.
		test_commit c0 &&
		echo base >f.txt &&
		git add f.txt &&
		git commit -m seed &&
		git checkout -b A &&
		echo A1 >f.txt &&
		git commit -am a1 &&
		git checkout -b B &&
		echo B1 >f.txt &&
		git commit -am b1 &&

		git checkout A &&
		echo A2 >f.txt &&
		git add f.txt &&
		test_must_fail git stack modify &&
		test -f .git/stack-rebase/plan &&

		echo resolved >f.txt &&
		git add f.txt &&
		git stack continue &&

		test ! -e .git/stack-rebase &&
		assert_on A B 1 &&
		test "$(git symbolic-ref --short HEAD)" = A
	)
'

test_expect_success 'modify conflict can be aborted, restoring the amend' '
	test_when_finished "rm -rf ws" &&
	git init ws &&
	(
		cd ws &&
		test_commit c0 &&
		echo base >f.txt &&
		git add f.txt &&
		git commit -m seed &&
		git checkout -b A &&
		echo A1 >f.txt &&
		git commit -am a1 &&
		git checkout -b B &&
		echo B1 >f.txt &&
		git commit -am b1 &&

		git checkout A &&
		oldA=$(git rev-parse A) &&
		oldB=$(git rev-parse B) &&
		echo A2 >f.txt &&
		git add f.txt &&
		test_must_fail git stack modify &&

		git stack abort &&
		test ! -e .git/stack-rebase &&
		test "$(git rev-parse A)" = "$oldA" &&
		test "$(git rev-parse B)" = "$oldB"
	)
'

test_expect_success 'fold routes through the plan and still deletes the child' '
	test_when_finished "rm -rf ws" &&
	git init ws &&
	(
		cd ws &&
		test_commit c0 &&
		git checkout -b A &&
		test_commit a1 &&
		git checkout -b B &&
		test_commit b1 &&
		git checkout -b C &&
		test_commit c1 &&
		git checkout B &&

		git stack fold &&
		test ! -e .git/stack-rebase &&
		test_must_fail git rev-parse --verify refs/heads/B &&
		# C re-roots onto A with its own commit intact.
		assert_on A C 1
	)
'

test_done
