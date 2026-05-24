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

test_done
