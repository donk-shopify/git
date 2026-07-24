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
	test_must_fail git strands new "bad..id" --id "bad..id" --target main 2>err &&
	test_grep "invalid strand id" err
'

test_expect_success 'new rejects an id containing a slash' '
	test_must_fail git strands new "a/b" --id "a/b" --target main 2>err &&
	test_grep "invalid strand id" err
'

test_expect_success 'new accepts a branch-name-legal id' '
	git strands new valid.id --id valid.id --target main --branch feature >out &&
	test_grep "valid.id" out
'

test_expect_success 'commit-writing subcommands read identity from config' '
	test_when_finished "git update-ref -d refs/strands/cfgid/meta 2>/dev/null; \
		git for-each-ref --format=\"%(refname)\" refs/strands/cfgid/ | \
		while read r; do git update-ref -d \$r; done" &&
	(
		sane_unset GIT_AUTHOR_NAME GIT_AUTHOR_EMAIL &&
		sane_unset GIT_COMMITTER_NAME GIT_COMMITTER_EMAIL &&
		git -c user.name="Cfg User" -c user.email="cfg@example.com" \
			strands new cfgid --target main --branch feature >/dev/null
	) &&
	git cat-file commit refs/strands/cfgid/meta >meta.commit &&
	test_grep "cfg@example.com" meta.commit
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
	test_must_fail git strands new valid.id --id valid.id --target main 2>err &&
	test_grep "already exists" err
'

test_expect_success 'new rejects a non-existent target' '
	test_must_fail git strands new other --id other --target no-such-branch 2>err &&
	test_grep "not a branch\|does not" err
'

test_expect_success 'new --dry-run prints ref updates and writes nothing' '
	git strands new dryrun --id dryrun --target main --branch feature --dry-run >plan &&
	test_grep "create refs/strands/dryrun/for/main" plan &&
	test_grep "create refs/strands/dryrun/heads/feature" plan &&
	test_grep "create refs/strands/dryrun/meta" plan &&
	test_must_fail git rev-parse --verify refs/strands/dryrun/meta 2>/dev/null
'

test_expect_success 'explicit id resolution: show finds the named strand' '
	git strands show valid.id >show.out &&
	test_grep "valid.id" show.out
'

test_expect_success 'a missing strand id is a usage error' '
	test_must_fail git strands show 2>err &&
	test_grep "requires <strand-id>" err
'

test_expect_success 'an unknown strand id fails cleanly' '
	test_must_fail git strands show no-such-strand 2>err &&
	test_grep "no such strand" err
'

test_expect_success 'the strand is never inferred from the current branch' '
	git checkout feature &&
	test_must_fail git strands show 2>err &&
	test_grep "requires <strand-id>" err &&
	git checkout main
'

test_done
