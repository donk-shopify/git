#!/bin/sh
#
# Copyright (c) 2026 the git strands authors.
#

test_description='git strands: command skeleton, identity, resolution, dry-run'

. ./test-lib.sh

test_expect_success 'setup: a repo with a default branch and a feature branch' '
	test_commit initial &&
	git branch -M main &&
	git checkout -b feature &&
	test_commit work &&
	git checkout main
'

test_expect_success 'git strands prints usage without a subcommand' '
	test_expect_code 129 git strands 2>err &&
	test_grep "git strands"  err
'

test_expect_success 'git strands -h works outside a repository' '
	nongit git strands -h >usage 2>&1 &&
	test_grep "git strands"  usage
'

test_expect_success 'new rejects a malformed id' '
	test_must_fail git strands new --id "bad..id" --target main 2>err &&
	test_grep "invalid strand id" err
'

test_expect_success 'new rejects an id containing a slash' '
	test_must_fail git strands new --id "a/b" --target main 2>err &&
	test_grep "invalid strand id" err
'

test_expect_success 'new accepts a branch-name-legal id' '
	git strands new --id valid.id --target main --branch feature >out &&
	test_grep "valid.id" out
'

test_expect_success 'new creates exactly the three forest refs' '
	git for-each-ref --format="%(refname)" "refs/strands/valid.id/" >refs &&
	cat >expect <<-\EOF &&
	refs/strands/valid.id/for/main
	refs/strands/valid.id/heads/feature
	refs/strands/valid.id/meta
	EOF
	sort expect >expect.sorted &&
	sort refs >refs.sorted &&
	test_cmp expect.sorted refs.sorted
'

test_expect_success 'the for/ ref names the target and points at its tip' '
	git rev-parse refs/heads/main >main.tip &&
	git rev-parse refs/strands/valid.id/for/main >for.tip &&
	test_cmp main.tip for.tip
'

test_expect_success 'the heads/ mirror points at the branch tip' '
	git rev-parse refs/heads/feature >feature.tip &&
	git rev-parse refs/strands/valid.id/heads/feature >mirror.tip &&
	test_cmp feature.tip mirror.tip
'

test_expect_success 'new rejects a duplicate id' '
	test_must_fail git strands new --id valid.id --target main 2>err &&
	test_grep "already exists" err
'

test_expect_success 'new rejects a non-existent target' '
	test_must_fail git strands new --id other --target no-such-branch 2>err &&
	test_grep "not a branch\|does not" err
'

test_expect_success 'new --dry-run prints ref updates and writes nothing' '
	git strands new --id dryrun --target main --branch feature --dry-run >plan &&
	test_grep "create refs/strands/dryrun/for/main" plan &&
	test_grep "create refs/strands/dryrun/heads/feature" plan &&
	test_grep "create refs/strands/dryrun/meta" plan &&
	test_must_fail git rev-parse --verify refs/strands/dryrun/meta 2>/dev/null
'

test_expect_success 'explicit id resolution: show finds the named strand' '
	git strands show valid.id >show.out &&
	test_grep "valid.id" show.out
'

test_expect_success '--strand option resolves the strand' '
	git strands show --strand valid.id >show2.out &&
	test_grep "valid.id" show2.out
'

test_expect_success 'inference from HEAD resolves the unique strand' '
	git checkout feature &&
	git strands show >inferred.out &&
	test_grep "valid.id" inferred.out &&
	git checkout main
'

test_expect_success 'inference fails cleanly when HEAD is in no strand' '
	git checkout -b lonely &&
	test_must_fail git strands show 2>err &&
	test_grep "not in a strand" err &&
	git checkout main
'

test_expect_success 'inference reports ambiguity when several strands share the branch' '
	git strands new --id share1 --target main --branch feature >/dev/null &&
	git strands new --id share2 --target main --branch feature >/dev/null &&
	git checkout feature &&
	test_must_fail git strands show 2>err &&
	test_grep "ambiguous\|share1" err &&
	git checkout main
'

test_done
