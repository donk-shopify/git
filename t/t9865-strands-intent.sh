#!/bin/sh
#
# Copyright (c) 2026 the git strands authors.
#

test_description='git strands: synthesising intent from the forest'

. ./test-lib.sh

# main holds a three-line intent; branches edit distinct or overlapping lines.
test_expect_success 'setup: a forest that edits one intent path' '
	mkdir docs &&
	printf "L1\nL2\nL3\n" >docs/intent.md &&
	git add docs/intent.md &&
	git commit -q -m base &&
	git branch -M main &&

	git checkout -q -b feature &&
	printf "F1\nL2\nL3\n" >docs/intent.md &&
	git commit -q -am feature-edit &&

	git checkout -q main &&
	git checkout -q -b topic &&
	printf "L1\nL2\nT3\n" >docs/intent.md &&
	git commit -q -am topic-edit &&

	git checkout -q main &&
	git strands new --id s --target main --branch feature \
		--intent docs/intent.md &&
	git strands branch add topic --strand s
'

test_expect_success 'snapshot takes the newest touching branch copy' '
	git strands intent synthesize s --method snapshot --path docs/intent.md >out &&
	# topic is emitted after feature, so it wins under snapshot
	printf "L1\nL2\nT3\n" >expect &&
	test_cmp expect out
'

test_expect_success 'replay three-way-merges non-overlapping sibling edits' '
	git strands intent synthesize s --method replay --path docs/intent.md >out &&
	printf "F1\nL2\nT3\n" >expect &&
	test_cmp expect out
'

test_expect_success 'replay surfaces a genuine conflict' '
	git checkout -q main &&
	git checkout -q -b left &&
	printf "L1\nLEFT\nL3\n" >docs/intent.md &&
	git commit -q -am left-edit &&
	git checkout -q main &&
	git checkout -q -b right &&
	printf "L1\nRIGHT\nL3\n" >docs/intent.md &&
	git commit -q -am right-edit &&
	git checkout -q main &&
	git strands new --id c --target main --branch left \
		--intent docs/intent.md &&
	git strands branch add right --strand c &&
	test_expect_code 1 git strands intent synthesize c \
		--method replay --path docs/intent.md 2>err &&
	test_grep "conflict" err
'

test_expect_success 'default method is snapshot for a linear chain' '
	# topic depends on feature: rebuild a linear strand
	git strands new --id lin --target main --branch feature \
		--intent docs/intent.md &&
	git strands branch add topic --parent feature --strand lin &&
	git strands intent synthesize lin --path docs/intent.md >out &&
	printf "L1\nL2\nT3\n" >expect &&
	test_cmp expect out
'

test_expect_success 'default method is replay for parallel sibling edits' '
	# s has feature and topic as parallel roots
	git strands intent synthesize s --path docs/intent.md >out &&
	printf "F1\nL2\nT3\n" >expect &&
	test_cmp expect out
'

test_expect_success '--write stores into the meta intents/' '
	git strands intent synthesize s --method replay --path docs/intent.md --write &&
	git cat-file -p "refs/strands/s/meta^{tree}:intents/docs/intent.md" >stored &&
	printf "F1\nL2\nT3\n" >expect &&
	test_cmp expect stored
'

test_expect_success 'show prints a stored intent; list reports status' '
	git strands intent show docs/intent.md --strand s >shown &&
	test_cmp expect shown &&
	git strands intent list --strand s >list &&
	test_grep "stored.*docs/intent.md" list
'

test_expect_success 'check succeeds when fresh and fails on divergence' '
	git strands intent check --strand s --method replay &&
	git checkout -q feature &&
	printf "F1x\nL2\nL3\n" >docs/intent.md &&
	git commit -q -am feature-edit-2 &&
	git checkout -q main &&
	git update-ref refs/strands/s/heads/feature "$(git rev-parse feature)" &&
	test_expect_code 1 git strands intent check --strand s --method replay
'

test_expect_success 'unknown method and missing path fail' '
	test_must_fail git strands intent synthesize s --method bogus \
		--path docs/intent.md 2>err &&
	test_grep "unknown synthesis method" err &&
	test_must_fail git strands intent synthesize s --method snapshot \
		--path docs/nope.md 2>err2 &&
	test_grep "absent from the forest" err2
'

test_expect_success 'regenerate drives the configured generator; unset fails' '
	test_must_fail git strands intent synthesize s --method regenerate \
		--path docs/intent.md 2>err &&
	test_grep "no generator configured" err &&
	git config strands.regenerateCommand "printf regenerated-%s\\\\n \"\$GIT_STRAND_INTENT_PATH\"" &&
	git strands intent synthesize s --method regenerate --path docs/intent.md >out &&
	test_grep "regenerated-docs/intent.md" out
'

test_done
