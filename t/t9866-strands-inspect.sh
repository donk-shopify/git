#!/bin/sh
#
# Copyright (c) 2026 the git strands authors.
#

test_description='git strands: inspection (list, show, status)'

. ./test-lib.sh

test_expect_success 'setup: two strands' '
	test_commit initial &&
	git branch -M main &&
	git checkout -b feature &&
	test_commit work &&
	git checkout -b topic &&
	test_commit more &&
	git checkout main &&
	git checkout -b release &&
	test_commit rel &&
	git checkout main &&
	git strands new alpha --id alpha --target main --branch feature \
		--message "kickoff" &&
	git strands branch add alpha topic --parent feature &&
	git strands new beta --id beta --target release --branch release \
		--message "hello beta"
'

test_expect_success 'list enumerates strands and is read-only' '
	git strands list >out &&
	test_grep alpha out &&
	test_grep beta out &&
	git strands list >out2 &&
	test_cmp out out2
'

test_expect_success 'ls is an alias for list' '
	git strands list >expect &&
	git strands ls >actual &&
	test_cmp expect actual
'

test_expect_success 'list --target filters by merges-to target' '
	git strands list --target release >out &&
	test_grep beta out &&
	! test_grep alpha out
'

test_expect_success 'list --format oneline and json' '
	git strands list --format oneline >one &&
	grep "^alpha" one &&
	git strands list --format json >js &&
	grep "\"id\": \"alpha\"" js &&
	grep "\"target\": \"main\"" js
'

test_expect_success 'list --mine includes a strand the caller branched' '
	git strands list --mine >mine &&
	test_grep alpha mine
'

test_expect_success 'show reports target and topology' '
	git strands show alpha --tree >out &&
	test_grep "target main" out &&
	test_grep feature out &&
	test_grep topic out
'

test_expect_success 'show --branches reports per-branch merge state' '
	git strands show alpha --branches >out &&
	test_grep "feature" out &&
	test_grep "unmerged" out
'

test_expect_success 'show --conversation summarises the thread' '
	git strands show alpha --conversation >conv &&
	test_grep "kickoff" conv
'

test_expect_success 'status reports merged branches and --check flags unhealthy' '
	git strands status alpha >st &&
	test_grep "feature" st &&
	test_expect_code 1 git strands status alpha --check
'

test_expect_success 'status --check is clean once branches are merged' '
	git checkout main &&
	git merge --no-ff -m m1 feature &&
	git merge --no-ff -m m2 topic &&
	git update-ref refs/strands/alpha/heads/feature "$(git rev-parse feature)" &&
	git update-ref refs/strands/alpha/heads/topic "$(git rev-parse topic)" &&
	git strands status alpha --check
'

test_expect_success 'status --unread tracks a local-only read marker' '
	git strands status beta --unread >u1 &&
	test_grep "1" u1 &&
	git strands status beta --unread >u2 &&
	test_grep "0" u2 &&
	git strands talk say beta -m "another note" >/dev/null &&
	git strands status beta --unread >u3 &&
	test_grep "1" u3 &&
	git rev-parse --verify refs/strands-read/beta
'

test_expect_success 'status --drift detects intent drift' '
	printf "one\n" >spec.md &&
	git add spec.md &&
	git commit -q -m spec &&
	git checkout -b drifter &&
	printf "two\n" >spec.md &&
	git commit -q -am change &&
	git checkout main &&
	git strands new d --id d --target main --branch drifter --intent spec.md &&
	test_expect_code 1 git strands status d --drift --check
'

test_done
