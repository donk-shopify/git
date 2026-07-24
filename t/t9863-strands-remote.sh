#!/bin/sh
#
# Copyright (c) 2026 the git strands authors.
#

test_description='git strands: collaboration (push and fetch) over a remote'

. ./test-lib.sh

test_expect_success 'setup: a strand published to a bare remote' '
	git init --bare remote.git &&
	git init server &&
	(
		cd server &&
		git remote add origin ../remote.git &&
		test_commit initial &&
		git branch -M main &&
		git checkout -b feature &&
		test_commit work &&
		git checkout main &&
		git strands new --id s --target main --branch feature --remote origin
	)
'

test_expect_success 'new --remote publishes the whole namespace' '
	git -C remote.git for-each-ref --format="%(refname)" "refs/strands/s/" >refs &&
	grep "refs/strands/s/for/main" refs &&
	grep "refs/strands/s/heads/feature" refs &&
	grep "refs/strands/s/meta" refs
'

test_expect_success 'push publishes the caller mirror and leaves meta untouched' '
	git -C remote.git rev-parse refs/strands/s/meta >meta.before &&
	(
		cd server &&
		git checkout feature &&
		test_commit more &&
		git strands push feature --strand s
	) &&
	git -C server rev-parse feature >local.tip &&
	git -C remote.git rev-parse refs/strands/s/heads/feature >remote.tip &&
	test_cmp local.tip remote.tip &&
	git -C remote.git rev-parse refs/strands/s/meta >meta.after &&
	test_cmp meta.before meta.after
'

test_expect_success 'push --dry-run writes nothing' '
	git -C remote.git rev-parse refs/strands/s/heads/feature >before &&
	(cd server && git checkout main && git strands push feature --strand s --dry-run >plan) &&
	test_grep "refs/strands/s/heads/feature" server/plan &&
	git -C remote.git rev-parse refs/strands/s/heads/feature >after &&
	test_cmp before after
'

test_expect_success 'a stale lease is refused' '
	# Simulate another writer moving the remote mirror out from under us.
	other=$(git -C server rev-parse main) &&
	git -C remote.git update-ref refs/strands/s/heads/feature "$other" &&
	(
		cd server &&
		git checkout feature &&
		test_must_fail git strands push feature --strand s 2>err &&
		test_grep "lease\|stale\|moved" err
	)
'

test_expect_success 'transport failure is reported' '
	(
		cd server &&
		test_must_fail git strands push feature --strand s --remote no-such-remote 2>err &&
		test -s err
	)
'

test_expect_success '--set-upstream records tracking' '
	# realign the remote mirror with our local mirror first
	git -C remote.git update-ref refs/strands/s/heads/feature "$(git -C server rev-parse refs/strands/s/heads/feature)" &&
	(
		cd server &&
		git checkout feature &&
		git strands push feature --strand s --set-upstream &&
		git config --get branch.feature.remote >up.remote &&
		grep origin up.remote
	)
'

test_expect_success 'fetch reconstructs the whole strand' '
	git init client &&
	(
		cd client &&
		git remote add origin ../remote.git &&
		git strands fetch s --remote origin &&
		git for-each-ref --format="%(refname)" "refs/strands/s/" >refs &&
		grep "refs/strands/s/for/main" refs &&
		grep "refs/strands/s/heads/feature" refs &&
		grep "refs/strands/s/meta" refs
	)
'

test_expect_success 'fetch --dry-run prints refspecs and writes nothing' '
	git init client2 &&
	(
		cd client2 &&
		git remote add origin ../remote.git &&
		git strands fetch s --remote origin --dry-run >plan &&
		test_grep "refs/strands/s" plan &&
		test_must_fail git rev-parse --verify refs/strands/s/meta 2>/dev/null
	)
'

test_expect_success 'fetch --prune drops refs that vanished upstream' '
	git -C remote.git update-ref refs/strands/s/heads/extra "$(git -C server rev-parse main)" &&
	(cd client && git strands fetch s --remote origin) &&
	git -C client rev-parse refs/strands/s/heads/extra &&
	git -C remote.git update-ref -d refs/strands/s/heads/extra &&
	(cd client && git strands fetch s --remote origin --prune) &&
	test_must_fail git -C client rev-parse --verify refs/strands/s/heads/extra 2>/dev/null
'

test_expect_success 'fetch --checkout switches to a strand branch; absent fails' '
	(
		cd client &&
		git strands fetch s --remote origin --checkout feature &&
		echo refs/heads/feature >expect &&
		git symbolic-ref HEAD >actual &&
		test_cmp expect actual &&
		test_must_fail git strands fetch s --remote origin --checkout no-such-branch 2>err &&
		test_grep "not in\|no such\|absent" err
	)
'

test_done
