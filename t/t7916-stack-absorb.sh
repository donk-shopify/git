#!/bin/sh

test_description='git stack absorb'

GIT_TEST_DEFAULT_INITIAL_BRANCH_NAME=main
export GIT_TEST_DEFAULT_INITIAL_BRANCH_NAME

. ./test-lib.sh

# Build a stack where each branch touches a distinct file. absorb's
# routing decision per modified file is then unambiguous: foo.t was
# last touched by branch A, bar.t by branch B, baz.t by branch C.
setup_distinct () {
	git init "$1" &&
	(
		cd "$1" &&
		test_commit base &&
		git stack init &&
		git stack create A &&
		echo a1 >foo.t &&
		git add foo.t &&
		git commit -q -m "A: add foo" &&
		git stack create B &&
		echo b1 >bar.t &&
		git add bar.t &&
		git commit -q -m "B: add bar" &&
		git stack create C &&
		echo c1 >baz.t &&
		git add baz.t &&
		git commit -q -m "C: add baz"
	)
}

# -------------------------------------------------------------------
# refusal cases
# -------------------------------------------------------------------

test_expect_success 'absorb refuses when no staged changes' '
	test_when_finished "rm -rf w" &&
	setup_distinct w &&
	(
		cd w &&
		test_must_fail git stack absorb 2>err &&
		test_grep "no staged changes" err
	)
'

test_expect_success 'absorb refuses on untracked branches' '
	test_when_finished "rm -rf w" &&
	setup_distinct w &&
	(
		cd w &&
		git switch -c free_branch main &&
		echo x >x.t &&
		git add x.t &&
		test_must_fail git stack absorb 2>err &&
		test_grep "not a tracked stack branch" err
	)
'

# -------------------------------------------------------------------
# happy path: per-file routing
# -------------------------------------------------------------------

test_expect_success 'absorb routes a single-file fix to the right ancestor' '
	test_when_finished "rm -rf w" &&
	setup_distinct w &&
	(
		cd w &&
		# Stage a fix to foo.t (last touched by A) while on C.
		echo a-fix >>foo.t &&
		git add foo.t &&
		git stack absorb &&
		# After absorb + autosquash:
		# - HEAD is back on C.
		# - A''s commit content now includes the foo.t fix.
		# - The number of commits in the stack is unchanged.
		test "$(git symbolic-ref HEAD)" = "refs/heads/C" &&
		git switch A &&
		git show --stat HEAD | grep -q foo.t &&
		grep a-fix foo.t &&
		git switch C &&
		# foo.t at C should also have the fix (it carries through).
		grep a-fix foo.t
	)
'

test_expect_success 'absorb routes multi-file fixes to multiple ancestors' '
	test_when_finished "rm -rf w" &&
	setup_distinct w &&
	(
		cd w &&
		# Stage fixes to foo.t (->A) and bar.t (->B) simultaneously.
		echo a-fix >>foo.t &&
		echo b-fix >>bar.t &&
		git add foo.t bar.t &&
		git stack absorb &&
		git switch A &&
		grep a-fix foo.t &&
		git switch B &&
		grep b-fix bar.t &&
		git switch C &&
		# Both fixes also appear at C (carried forward).
		grep a-fix foo.t &&
		grep b-fix bar.t
	)
'

test_expect_success 'absorb skips new files by default and emits notice' '
	test_when_finished "rm -rf w" &&
	setup_distinct w &&
	(
		cd w &&
		echo n1 >new.t &&
		git add new.t &&
		# Per Z14 (M13): new files no longer fold into the branch
		# tip by default. Absorb refuses with a hint pointing at
		# --include-new.
		test_must_fail git stack absorb 2>err &&
		test_grep "skipping new path" err &&
		test_grep -e "--include-new" err &&
		# new.t is still staged in the index (absorb did not modify
		# user state) and the staging is on the current branch tip.
		git ls-files --stage | grep new.t
	)
'

test_expect_success 'absorb --include-new folds new files into branch tip' '
	test_when_finished "rm -rf w" &&
	setup_distinct w &&
	(
		cd w &&
		echo n1 >new.t &&
		git add new.t &&
		git stack absorb --include-new &&
		git switch C &&
		test -f new.t
	)
'

test_done
