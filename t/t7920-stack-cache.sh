#!/bin/sh

test_description='git stack: optional, non-authoritative topology cache

The cache under <GIT_COMMON_DIR>/stacks/<root-OID> is a pure performance aid:
it must never change a result. These tests pin that invariant — a warm cache
answers without re-deriving (asserted via GIT_STACK_TRACE_CACHE), every kind of
topology change invalidates it and yields a correct rescan, and deleting the
cache file is always safe.'

GIT_TEST_DEFAULT_INITIAL_BRANCH_NAME=main
export GIT_TEST_DEFAULT_INITIAL_BRANCH_NAME

. ./test-lib.sh

# Build a small stack:
#
#   main ── A ── B
#            \
#             C
#
build_stack () {
	test_commit base &&
	git checkout -b A &&
	test_commit a1 &&
	git checkout -b B &&
	test_commit b1 &&
	git checkout -b C A &&
	test_commit c1 &&
	git checkout A
}

# Count "miss" (cold derive) trace lines on stderr.
misses () {
	grep -c "stack-cache: miss" "$1"
}

hits () {
	grep -c "stack-cache: hit" "$1"
}

test_expect_success 'a cold show writes a cache record under the common dir' '
	test_when_finished "rm -rf ws" &&
	git init ws &&
	(
		cd ws &&
		build_stack &&
		test_path_is_missing .git/stacks &&
		git stack show >/dev/null &&
		# Keyed on the root-change tip OID.
		root_oid=$(git rev-parse A) &&
		test_path_is_file ".git/stacks/$root_oid"
	)
'

test_expect_success 'a warm cache answers show without re-deriving' '
	test_when_finished "rm -rf ws" &&
	git init ws &&
	(
		cd ws &&
		build_stack &&

		# First call is a cold derive that warms the cache.
		GIT_STACK_TRACE_CACHE=1 git stack show >/dev/null 2>cold &&
		test 1 = "$(misses cold)" &&

		# Second call hits the warm cache: no derive.
		GIT_STACK_TRACE_CACHE=1 git stack show >/dev/null 2>warm &&
		test 0 = "$(misses warm)" &&
		test 1 = "$(hits warm)"
	)
'

test_expect_success 'a warm hit serves --parent and --children too' '
	test_when_finished "rm -rf ws" &&
	git init ws &&
	(
		cd ws &&
		build_stack &&
		git stack show >/dev/null &&

		git checkout B &&
		GIT_STACK_TRACE_CACHE=1 git stack show --parent --porcelain \
			>parent 2>tp &&
		test 0 = "$(misses tp)" &&
		echo "A	$(git rev-parse A)" >expect_parent &&
		test_cmp expect_parent parent &&

		git checkout A &&
		GIT_STACK_TRACE_CACHE=1 git stack show --children --porcelain \
			>children 2>tc &&
		test 0 = "$(misses tc)" &&
		printf "B\t%s\nC\t%s\n" "$(git rev-parse B)" "$(git rev-parse C)" \
			>expect_children &&
		test_cmp expect_children children
	)
'

test_expect_success 'a warm hit works from any entry point' '
	test_when_finished "rm -rf ws" &&
	git init ws &&
	(
		cd ws &&
		build_stack &&
		# Warm from A.
		git stack show >/dev/null &&
		# Hit from B and C with no re-derive.
		git checkout B &&
		GIT_STACK_TRACE_CACHE=1 git stack show >/dev/null 2>fb &&
		test 0 = "$(misses fb)" &&
		git checkout C &&
		GIT_STACK_TRACE_CACHE=1 git stack show >/dev/null 2>fc &&
		test 0 = "$(misses fc)"
	)
'

test_expect_success 'deleting the cache never changes the result' '
	test_when_finished "rm -rf ws" &&
	git init ws &&
	(
		cd ws &&
		build_stack &&
		git stack show --porcelain >warm &&
		rm -rf .git/stacks &&
		git stack show --porcelain >cold &&
		test_cmp warm cold
	)
'

test_expect_success 'a moved member tip invalidates the cache' '
	test_when_finished "rm -rf ws" &&
	git init ws &&
	(
		cd ws &&
		build_stack &&
		git stack show >/dev/null &&

		# Add a commit to B, moving its tip.
		git checkout B &&
		test_commit b2 &&
		git checkout A &&

		GIT_STACK_TRACE_CACHE=1 git stack show --porcelain >got 2>tr &&
		test 1 = "$(misses tr)" &&
		grep "^B	$(git rev-parse B)	A	" got
	)
'

test_expect_success 'a moved trunk tip invalidates the cache' '
	test_when_finished "rm -rf ws" &&
	git init ws &&
	(
		cd ws &&
		build_stack &&
		git stack show >/dev/null &&

		git checkout main &&
		test_commit trunk2 &&
		git checkout A &&

		GIT_STACK_TRACE_CACHE=1 git stack show >/dev/null 2>tr &&
		test 1 = "$(misses tr)"
	)
'

test_expect_success 'deleting a member invalidates the cache' '
	test_when_finished "rm -rf ws" &&
	git init ws &&
	(
		cd ws &&
		build_stack &&
		git stack show >/dev/null &&

		# B is a leaf, safe to delete while on A.
		git branch -D B &&

		GIT_STACK_TRACE_CACHE=1 git stack show --porcelain >got 2>tr &&
		test 1 = "$(misses tr)" &&
		! grep "^B	" got &&
		grep "^C	" got
	)
'

test_expect_success 'a newly added member invalidates the cache' '
	test_when_finished "rm -rf ws" &&
	git init ws &&
	(
		cd ws &&
		build_stack &&
		git stack show >/dev/null &&

		# New child off C joins the stack.
		git checkout -b D C &&
		test_commit d1 &&
		git checkout A &&

		GIT_STACK_TRACE_CACHE=1 git stack show --porcelain >got 2>tr &&
		test 1 = "$(misses tr)" &&
		grep "^D	$(git rev-parse D)	C	" got
	)
'

test_expect_success 'a mutator leaves the next read correct (lazy rebuild)' '
	test_when_finished "rm -rf ws" &&
	git init ws &&
	(
		cd ws &&
		build_stack &&
		git stack show --porcelain >before &&

		# Move B onto C with a stack mutator; the cache must not lie.
		git checkout B &&
		git stack move B --to C &&
		git checkout A &&

		git stack show --porcelain >after &&
		grep "^B	$(git rev-parse B)	C	" after
	)
'

test_expect_success 'a record superseded by a root rewrite is pruned' '
	test_when_finished "rm -rf ws" &&
	git init ws &&
	(
		cd ws &&
		build_stack &&
		git stack show >/dev/null &&
		test $(ls .git/stacks | wc -l) -eq 1 &&

		# Move the trunk, then rebase the whole stack: the root change A
		# gets a new tip, so the old record (keyed on the old root OID) is
		# orphaned.
		git checkout main &&
		test_commit trunk2 &&
		git checkout A &&
		git stack rebase --all &&

		# The next read prunes the orphan and writes a fresh record.
		git stack show >/dev/null &&
		test $(ls .git/stacks | wc -l) -eq 1 &&
		test_path_is_file ".git/stacks/$(git rev-parse A)"
	)
'

test_expect_success 'a corrupt cache record falls back to a derive' '
	test_when_finished "rm -rf ws" &&
	git init ws &&
	(
		cd ws &&
		build_stack &&
		git stack show --porcelain >good &&

		# Truncate/garble every record.
		for f in .git/stacks/*
		do
			printf "garbage" >"$f" || return 1
		done &&

		GIT_STACK_TRACE_CACHE=1 git stack show --porcelain >got 2>tr &&
		test 1 = "$(misses tr)" &&
		test_cmp good got
	)
'

test_done
