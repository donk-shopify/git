#!/bin/sh

test_description='git stack: topology-derived dispatch and show'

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

# Eliminated commands must no longer be recognised.
test_expect_success 'eliminated subcommands are gone' '
	test_when_finished "rm -rf workspace" &&
	git init workspace &&
	(
		cd workspace &&
		for sub in init track untrack checkout up down top bottom \
			   freeze unfreeze parent children restack prune-merged
		do
			test_expect_code 129 git stack "$sub" 2>err || return 1
			test_grep "unknown subcommand" err || return 1
		done
	)
'

# Build a small stack:
#
#   main ── A ── B
#            \
#             C
#
# A forks off main, B descends from A, C also descends from A.
build_stack () {
	test_commit base &&
	git checkout -b A &&
	test_commit a1 &&
	git checkout -b B &&
	test_commit b1 &&
	git checkout -b C A &&
	test_commit c1
}

test_expect_success 'show derives the forest from any entry point' '
	test_when_finished "rm -rf ws" &&
	git init ws &&
	(
		cd ws &&
		build_stack &&

		git checkout A &&
		git stack show --porcelain >from_a &&
		git checkout B &&
		git stack show --porcelain >from_b &&
		git checkout C &&
		git stack show --porcelain >from_c &&

		test_cmp from_a from_b &&
		test_cmp from_a from_c
	)
'

test_expect_success 'show forest names parents and branch points' '
	test_when_finished "rm -rf ws" &&
	git init ws &&
	(
		cd ws &&
		build_stack &&
		fork=$(git merge-base A main) &&
		atip=$(git rev-parse A) &&

		git checkout B &&
		git stack show --porcelain >out &&

		# A is the root change: its parent is the trunk at the fork.
		grep "^A	" out >a_line &&
		echo "A	$(git rev-parse A)	main	$fork" >expect_a &&
		test_cmp expect_a a_line &&

		# B descends from A, branch-point is A''s tip.
		echo "B	$(git rev-parse B)	A	$atip" >expect_b &&
		grep "^B	" out >b_line &&
		test_cmp expect_b b_line &&

		# C also descends from A.
		echo "C	$(git rev-parse C)	A	$atip" >expect_c &&
		grep "^C	" out >c_line &&
		test_cmp expect_c c_line
	)
'

test_expect_success 'show --parent prints the inferred parent' '
	test_when_finished "rm -rf ws" &&
	git init ws &&
	(
		cd ws &&
		build_stack &&
		atip=$(git rev-parse A) &&
		git checkout B &&
		git stack show --parent --porcelain >out &&
		echo "A	$atip" >expect &&
		test_cmp expect out
	)
'

test_expect_success 'show --parent of the root prints the trunk' '
	test_when_finished "rm -rf ws" &&
	git init ws &&
	(
		cd ws &&
		build_stack &&
		fork=$(git merge-base A main) &&
		git checkout A &&
		git stack show --parent --porcelain >out &&
		echo "main	$fork" >expect &&
		test_cmp expect out
	)
'

test_expect_success 'show --children lists inferred children sorted' '
	test_when_finished "rm -rf ws" &&
	git init ws &&
	(
		cd ws &&
		build_stack &&
		git checkout A &&
		git stack show --children --porcelain >out &&
		printf "B\t%s\nC\t%s\n" "$(git rev-parse B)" "$(git rev-parse C)" >expect &&
		test_cmp expect out
	)
'

test_expect_success 'show excludes an unrelated stack off a different fork' '
	test_when_finished "rm -rf ws" &&
	git init ws &&
	(
		cd ws &&
		test_commit base &&
		test_commit second &&
		git checkout -b A &&
		test_commit a1 &&
		# Unrelated stack forks from main at an *earlier* commit.
		git checkout -b U main~1 &&
		test_commit u1 &&

		git checkout A &&
		git stack show --porcelain >out &&
		test_grep "^A	" out &&
		! grep "^U	" out
	)
'

test_expect_success 'show refuses on a detached HEAD' '
	test_when_finished "rm -rf ws" &&
	git init ws &&
	(
		cd ws &&
		build_stack &&
		git checkout --detach &&
		test_must_fail git stack show 2>err &&
		test_grep -i "detached" err
	)
'

test_done
