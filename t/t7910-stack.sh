#!/bin/sh

test_description='git stack scaffolding'

GIT_TEST_DEFAULT_INITIAL_BRANCH_NAME=main
export GIT_TEST_DEFAULT_INITIAL_BRANCH_NAME

. ./test-lib.sh

test_expect_success 'git stack -h prints usage' '
	test_when_finished "rm -rf workspace" &&
	git init workspace &&
	(
		cd workspace &&
		test_expect_code 129 git stack -h >out 2>err
	) &&
	test_grep "git stack" workspace/out
'

test_expect_success 'invocation without subcommand exits 129' '
	test_when_finished "rm -rf workspace" &&
	git init workspace &&
	(
		cd workspace &&
		test_expect_code 129 git stack 2>err
	) &&
	test_grep "git stack" workspace/err
'

test_expect_success 'unknown subcommand exits 129' '
	test_when_finished "rm -rf workspace" &&
	git init workspace &&
	(
		cd workspace &&
		test_expect_code 129 git stack nope 2>err &&
		test_grep "unknown subcommand" err
	)
'

# Every subcommand from research §3.4 is recognised by the dispatcher
# and exits 1 with a "not yet implemented" message. Later commits
# replace the stub bodies with real implementations one at a time;
# this test catches typos and dispatch-table bugs.
SUBCOMMANDS="init track untrack parent children create modify squash
	     fold split absorb move reorder restack delete pop rename
	     prune-merged continue abort undo freeze unfreeze checkout
	     up down top bottom"

for sub in $SUBCOMMANDS
do
	case $sub in
	init)
		# init is implemented from C6 onward; the stub test no
		# longer applies.
		continue ;;
	esac
	test_expect_success "git stack $sub is recognised as a stub" "
		test_when_finished 'rm -rf workspace' &&
		git init workspace &&
		(
			cd workspace &&
			test_expect_code 1 git stack $sub 2>err &&
			test_grep 'not yet implemented' err
		)
	"
done

# -------------------------------------------------------------------
# init (C5 tests / C6 implementation)
# -------------------------------------------------------------------

test_expect_success 'init on a clean repo sets trunk and updateRefsInclude' '
	test_when_finished "rm -rf w" &&
	git init w &&
	(
		cd w &&
		test_commit base &&
		git stack init &&
		test "$(git config --local stack.trunk)" = "refs/heads/main" &&
		test "$(git config --local --get-all rebase.updateRefsInclude | grep -c "^refs/stack/$")" = 1
	)
'

test_expect_success 'init with explicit trunk argument' '
	test_when_finished "rm -rf w" &&
	git init w &&
	(
		cd w &&
		test_commit base &&
		git branch trunk &&
		git stack init trunk &&
		test "$(git config --local stack.trunk)" = "refs/heads/trunk"
	)
'

test_expect_success 'double init dies' '
	test_when_finished "rm -rf w" &&
	git init w &&
	(
		cd w &&
		test_commit base &&
		git stack init &&
		test_must_fail git stack init 2>err &&
		test_grep "already initialized" err
	)
'

test_expect_success 'init --reinit overwrites trunk and is idempotent' '
	test_when_finished "rm -rf w" &&
	git init w &&
	(
		cd w &&
		test_commit base &&
		git branch alt &&
		git stack init &&
		git stack init --reinit alt &&
		test "$(git config --local stack.trunk)" = "refs/heads/alt" &&
		# rebase.updateRefsInclude must not be duplicated.
		test "$(git config --local --get-all rebase.updateRefsInclude | grep -c "^refs/stack/$")" = 1
	)
'

test_expect_success 'init detects trunk via origin/HEAD' '
	test_when_finished "rm -rf u d" &&
	git init -b custom u &&
	(
		cd u &&
		test_commit base
	) &&
	git clone u d &&
	(
		cd d &&
		git stack init &&
		test "$(git config --local stack.trunk)" = "refs/heads/custom"
	)
'

test_expect_success 'init falls back to master when no origin and no main' '
	test_when_finished "rm -rf w" &&
	git init -b master w &&
	(
		cd w &&
		test_commit base &&
		git stack init &&
		test "$(git config --local stack.trunk)" = "refs/heads/master"
	)
'

test_done
