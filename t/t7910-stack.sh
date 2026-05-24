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

test_done
