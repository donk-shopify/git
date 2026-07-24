#!/bin/sh
#
# Copyright (c) 2026 the git strands authors.
#

test_description='git strands: shaping the forest (branch, reparent, retarget, rm)'

. ./test-lib.sh

test_expect_success 'setup: a strand rooted on feature merging to main' '
	test_commit initial &&
	git branch -M main &&
	git branch release &&
	git checkout -b feature &&
	test_commit feature-work &&
	git checkout -b topic main &&
	test_commit topic-work &&
	git checkout -b sub feature &&
	test_commit sub-work &&
	git checkout main &&
	git strands new s --id s --target main --branch feature >/dev/null
'

test_expect_success 'branch add mirrors the branch and writes one fragment' '
	git strands branch add s topic &&
	git rev-parse refs/heads/topic >topic.tip &&
	git rev-parse refs/strands/s/heads/topic >topic.mirror &&
	test_cmp topic.tip topic.mirror &&
	git cat-file -p refs/strands/s/meta^{tree}:branches/topic >frag &&
	test_grep "role" frag
'

test_expect_success 'branch add --parent records the parent in the fragment' '
	git strands branch add s sub --parent feature &&
	git cat-file -p refs/strands/s/meta^{tree}:branches/sub >subfrag &&
	test_grep "parent = \"feature\"" subfrag
'

test_expect_success 'branch add refuses a duplicate' '
	test_must_fail git strands branch add s feature 2>err &&
	test_grep "already" err
'

test_expect_success 'branch add refuses an unknown --parent' '
	test_must_fail git strands branch add s release --parent ghost 2>err &&
	test_grep "parent" err
'

test_expect_success 'branch add refuses a non-existent branch' '
	test_must_fail git strands branch add s no-such-branch 2>err &&
	test_grep "does not\|not a branch\|no branch" err
'

test_expect_success 'branch list prints the forest branches' '
	git strands branch list s >list.out &&
	test_grep "feature" list.out &&
	test_grep "topic" list.out &&
	test_grep "sub" list.out
'

test_expect_success 'branch list --tree indents children under their parent' '
	git strands branch list s --tree >tree.out &&
	test_grep "  sub" tree.out
'

test_expect_success 'branch ls is an alias for branch list' '
	git strands branch list s >expect &&
	git strands branch ls s >actual &&
	test_cmp expect actual
'

test_expect_success 'reparent rewrites only the target fragment' '
	git cat-file -p refs/strands/s/meta^{tree}:branches/topic >topic.before &&
	git strands branch reparent s sub --onto topic &&
	git cat-file -p refs/strands/s/meta^{tree}:branches/sub >sub.after &&
	test_grep "parent = \"topic\"" sub.after &&
	git cat-file -p refs/strands/s/meta^{tree}:branches/topic >topic.after &&
	test_cmp topic.before topic.after
'

test_expect_success 'reparent refuses a cycle' '
	test_must_fail git strands branch reparent s topic --onto sub 2>err &&
	test_grep "cycle" err
'

test_expect_success 'per-writer isolation: adding a branch preserves other fragments' '
	git rev-parse refs/strands/s/meta^{tree}:branches/sub >sub.blob.before &&
	git strands branch add s release &&
	git rev-parse refs/strands/s/meta^{tree}:branches/sub >sub.blob.after &&
	test_cmp sub.blob.before sub.blob.after
'

test_expect_success 'branch rm deletes the mirror and fragment but keeps the branch' '
	git strands branch rm s release &&
	test_must_fail git rev-parse --verify refs/strands/s/heads/release 2>/dev/null &&
	test_must_fail git cat-file -e refs/strands/s/meta^{tree}:branches/release 2>/dev/null &&
	git rev-parse --verify refs/heads/release
'

test_expect_success 'branch rm refuses an unknown branch' '
	test_must_fail git strands branch rm s ghost 2>err &&
	test_grep "not in\|no such\|unknown" err
'

test_expect_success 'retarget renames only the for/ marker ref' '
	git strands retarget s --to release &&
	test_must_fail git rev-parse --verify refs/strands/s/for/main 2>/dev/null &&
	git rev-parse refs/heads/release >release.tip &&
	git rev-parse refs/strands/s/for/release >for.release &&
	test_cmp release.tip for.release
'

test_expect_success 'retarget refuses a non-existent target' '
	test_must_fail git strands retarget s --to no-such-branch 2>err &&
	test_grep "not a branch\|does not" err
'

test_expect_success 'retarget is idempotent' '
	git strands retarget s --to release &&
	git rev-parse refs/strands/s/for/release >still.for
'

test_expect_success 'branch add --dry-run writes nothing' '
	git strands branch add s release --dry-run >plan &&
	test_grep "create refs/strands/s/heads/release" plan &&
	test_must_fail git rev-parse --verify refs/strands/s/heads/release 2>/dev/null
'

test_expect_success 'rm refuses to delete an unmerged strand without --force' '
	test_must_fail git strands rm s 2>err &&
	test_grep "unmerged\|--force" err &&
	git rev-parse --verify refs/strands/s/meta
'

test_expect_success 'rm --force deletes every ref under the strand' '
	git strands rm s --force &&
	git for-each-ref --format="%(refname)" "refs/strands/s/" >leftover &&
	test_must_be_empty leftover
'

test_done
