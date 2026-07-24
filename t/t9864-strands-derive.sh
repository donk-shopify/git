#!/bin/sh
#
# Copyright (c) 2026 the git strands authors.
#

test_description='git strands: deriving the tool-mode handle and the archive'

. ./test-lib.sh

test_expect_success 'setup: a small forest' '
	test_commit initial &&
	git branch -M main &&
	git checkout -b feature &&
	test_commit work &&
	git checkout -b topic &&
	test_commit topic-work &&
	git checkout main &&
	git strands new s --id s --target main --branch feature \
		--message "opening note" &&
	git strands branch add s topic
'

test_expect_success 'materialize writes a deterministic strand-commit' '
	oid=$(git strands materialize s) &&
	git rev-parse --verify "refs/strands/for/main/s" >stored &&
	echo "$oid" >expect &&
	test_cmp expect stored
'

test_expect_success 'the handle carries the projected payload' '
	git ls-tree --name-only "refs/strands/for/main/s^{tree}" >top &&
	grep "^strand.toml$" top &&
	grep "^conversation.mbox$" top &&
	git cat-file -p "refs/strands/for/main/s^{tree}:conversation.mbox" >mbox &&
	test_grep "opening note" mbox
'

test_expect_success "the handle's parents are the branch tips in sorted order" '
	git rev-parse "refs/strands/for/main/s^1" >p1 &&
	git rev-parse "refs/strands/for/main/s^2" >p2 &&
	git rev-parse feature >feat &&
	git rev-parse topic >topic &&
	# feature < topic, so parent order is feature then topic
	test_cmp feat p1 &&
	test_cmp topic p2
'

test_expect_success 'materialize is a byte-identical no-op on an unchanged forest' '
	before=$(git rev-parse refs/strands/for/main/s) &&
	again=$(git strands materialize s) &&
	after=$(git rev-parse refs/strands/for/main/s) &&
	test "$before" = "$after" &&
	test "$before" = "$again"
'

test_expect_success 'materialize --check succeeds when fresh, fails when stale' '
	git strands materialize s >/dev/null &&
	git strands materialize s --check >/dev/null &&
	git checkout feature && test_commit more && git checkout main &&
	# move the feature mirror so the forest differs from the handle
	git update-ref refs/strands/s/heads/feature "$(git rev-parse feature)" &&
	test_expect_code 1 git strands materialize s --check &&
	git strands materialize s >/dev/null
'

test_expect_success 'materialize --tag also writes a tag at the handle' '
	git strands materialize s --tag handle-tag >/dev/null &&
	git rev-parse refs/tags/handle-tag >t &&
	git rev-parse refs/strands/for/main/s >h &&
	test_cmp t h
'

test_expect_success 'materialize fails on an inconsistent forest' '
	git strands new incons --id incons --target main --branch feature >/dev/null &&
	git update-ref refs/strands/incons/heads/orphan "$(git rev-parse feature)" &&
	test_must_fail git strands materialize incons 2>err &&
	test_grep "fragment" err
'

test_expect_success 'archive writes a meta-branch record with a bundle' '
	git strands archive s --status merged &&
	git ls-tree -r --name-only "refs/meta/strands^{tree}" >arch &&
	grep "for/main/s/strand.toml" arch &&
	grep "for/main/s/conversation.mbox" arch &&
	grep "for/main/s/STATUS" arch &&
	grep "for/main/s/branches.bundle" arch &&
	git cat-file -p "refs/meta/strands^{tree}:for/main/s/STATUS" >st &&
	test_grep merged st
'

test_expect_success 'archive --no-bundle omits the bundle' '
	git strands new nb --id nb --target main --branch feature >/dev/null &&
	git strands archive nb --no-bundle &&
	git ls-tree -r --name-only "refs/meta/strands^{tree}" >arch &&
	grep "for/main/nb/strand.toml" arch &&
	! grep "for/main/nb/branches.bundle" arch
'

test_expect_success 'the archived bundle reconstructs a branch after deletion' '
	git cat-file -p "refs/meta/strands^{tree}:for/main/s/branches.bundle" >s.bundle &&
	test_when_finished "rm -f s.bundle" &&
	git bundle verify s.bundle &&
	git bundle list-heads s.bundle >heads &&
	grep "refs/strands/s/heads/feature" heads
'

test_expect_success 'archive --delete-forest refuses an unmerged, non-abandoned strand' '
	git strands new live --id live --target main --branch feature >/dev/null &&
	test_must_fail git strands archive live --delete-forest 2>err &&
	test_grep "abandoned" err &&
	git rev-parse --verify refs/strands/live/heads/feature
'

test_expect_success 'archive --delete-forest abandons and removes the forest' '
	git strands archive live --status abandoned --delete-forest &&
	test_must_fail git rev-parse --verify refs/strands/live/heads/feature 2>/dev/null &&
	git ls-tree -r --name-only "refs/meta/strands^{tree}" >arch &&
	grep "for/main/live/STATUS" arch
'

test_done
