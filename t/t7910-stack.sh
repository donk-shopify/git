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

test_expect_success 'unknown subcommand exits 129' '
	test_when_finished "rm -rf workspace" &&
	git init workspace &&
	(
		cd workspace &&
		test_expect_code 129 git stack nope 2>err &&
		test_grep "unknown subcommand" err
	)
'

# Every subcommand from research §3.4 is recognised by the dispatcher
# and exits 1 with a "not yet implemented" message. Later commits
# replace the stub bodies with real implementations one at a time;
# this test catches typos and dispatch-table bugs.
SUBCOMMANDS="init track untrack parent children create modify squash
	     fold split absorb move reorder restack delete pop rename
	     prune-merged continue abort undo freeze unfreeze checkout
	     up down top bottom"

for sub in $SUBCOMMANDS
do
	case $sub in
	init|track|untrack|parent|children|create|modify|squash|fold|restack|move|reorder|split|pop|rename|delete|prune-merged|freeze|unfreeze|checkout|up|down|top|bottom|continue|abort|undo|absorb)
		# implemented; the stub test no longer applies.
		continue ;;
	esac
	test_expect_success "git stack $sub is recognised as a stub" "
		test_when_finished 'rm -rf workspace' &&
		git init workspace &&
		(
			cd workspace &&
			test_expect_code 1 git stack $sub 2>err &&
			test_grep 'not yet implemented' err
		)
	"
done

# -------------------------------------------------------------------
# init (C5 tests / C6 implementation)
# -------------------------------------------------------------------

test_expect_success 'init on a clean repo sets trunk and updateRefsInclude' '
	test_when_finished "rm -rf w" &&
	git init w &&
	(
		cd w &&
		test_commit base &&
		git stack init &&
		test "$(git config --local stack.trunk)" = "refs/heads/main" &&
		test "$(git config --local --get-all rebase.updateRefsInclude | grep -c "^refs/stack/$")" = 1
	)
'

test_expect_success 'init with explicit trunk argument' '
	test_when_finished "rm -rf w" &&
	git init w &&
	(
		cd w &&
		test_commit base &&
		git branch trunk &&
		git stack init trunk &&
		test "$(git config --local stack.trunk)" = "refs/heads/trunk"
	)
'

test_expect_success 'double init dies' '
	test_when_finished "rm -rf w" &&
	git init w &&
	(
		cd w &&
		test_commit base &&
		git stack init &&
		test_must_fail git stack init 2>err &&
		test_grep "already initialized" err
	)
'

test_expect_success 'init --reinit overwrites trunk and is idempotent' '
	test_when_finished "rm -rf w" &&
	git init w &&
	(
		cd w &&
		test_commit base &&
		git branch alt &&
		git stack init &&
		git stack init --reinit alt &&
		test "$(git config --local stack.trunk)" = "refs/heads/alt" &&
		# rebase.updateRefsInclude must not be duplicated.
		test "$(git config --local --get-all rebase.updateRefsInclude | grep -c "^refs/stack/$")" = 1
	)
'

test_expect_success 'init detects trunk via origin/HEAD' '
	test_when_finished "rm -rf u d" &&
	git init -b custom u &&
	(
		cd u &&
		test_commit base
	) &&
	git clone u d &&
	(
		cd d &&
		git stack init &&
		test "$(git config --local stack.trunk)" = "refs/heads/custom"
	)
'

test_expect_success 'init falls back to master when no origin and no main' '
	test_when_finished "rm -rf w" &&
	git init -b master w &&
	(
		cd w &&
		test_commit base &&
		git stack init &&
		test "$(git config --local stack.trunk)" = "refs/heads/master"
	)
'

# -------------------------------------------------------------------
# track / untrack (C7 tests / C8 implementation)
# -------------------------------------------------------------------

setup_two_branch_repo () {
	git init "$1" &&
	(
		cd "$1" &&
		test_commit base &&
		git branch parent &&
		git switch -c child &&
		test_commit c1 &&
		git stack init
	)
}

test_expect_success 'track creates ref and config atomically' '
	test_when_finished "rm -rf w" &&
	setup_two_branch_repo w &&
	(
		cd w &&
		git stack track child --parent parent &&
		test "$(git config --local branch.child.stackParent)" = parent &&
		test -n "$(git rev-parse --verify refs/stack/child)" &&
		test "$(git rev-parse refs/stack/child)" = "$(git rev-parse parent)"
	)
'

test_expect_success 'track on current branch when no name given' '
	test_when_finished "rm -rf w" &&
	setup_two_branch_repo w &&
	(
		cd w &&
		git stack track --parent parent &&
		test "$(git config --local branch.child.stackParent)" = parent
	)
'

test_expect_success 'track refuses unknown parent' '
	test_when_finished "rm -rf w" &&
	setup_two_branch_repo w &&
	(
		cd w &&
		test_must_fail git stack track child --parent nope 2>err &&
		test_grep "does not exist" err
	)
'

test_expect_success 'track detects direct cycle' '
	test_when_finished "rm -rf w" &&
	setup_two_branch_repo w &&
	(
		cd w &&
		git stack track child --parent parent &&
		test_must_fail git stack track parent --parent child 2>err &&
		test_grep "cycle" err
	)
'

test_expect_success 'untrack removes both ref and config' '
	test_when_finished "rm -rf w" &&
	setup_two_branch_repo w &&
	(
		cd w &&
		git stack track child --parent parent &&
		git stack untrack child &&
		test_must_fail git config --local --get branch.child.stackParent &&
		test_must_fail git rev-parse --verify refs/stack/child
	)
'

test_expect_success 'untrack refuses to drop a parent referenced by children' '
	test_when_finished "rm -rf w" &&
	git init w &&
	(
		cd w &&
		test_commit base &&
		git stack init &&
		git branch top &&
		git branch mid &&
		git stack track mid --parent main &&
		git stack track top --parent mid &&
		test_must_fail git stack untrack mid 2>err &&
		test_grep "children" err
	)
'

test_expect_success 'untrack --force drops a parent referenced by children' '
	test_when_finished "rm -rf w" &&
	git init w &&
	(
		cd w &&
		test_commit base &&
		git stack init &&
		git branch top &&
		git branch mid &&
		git stack track mid --parent main &&
		git stack track top --parent mid &&
		git stack untrack --force mid &&
		test_must_fail git rev-parse --verify refs/stack/mid
	)
'

test_expect_success 'track on an already-tracked branch reparents it' '
	test_when_finished "rm -rf w" &&
	# Build a fixture: parentA and parentB both off main; child
	# starts tracked at parentA.
	git init w &&
	(
		cd w &&
		test_commit base &&
		git stack init &&
		git branch parentA &&
		git branch parentB &&
		git switch -c child &&
		test_commit c1 &&
		git stack track child --parent parentA &&
		test "$(git config --local branch.child.stackParent)" = parentA &&
		# Reparent via track.
		git stack track child --parent parentB 2>err &&
		test "$(git config --local branch.child.stackParent)" = parentB &&
		test "$(git rev-parse refs/stack/child)" = "$(git rev-parse parentB)" &&
		# A reparent should advise the user to restack.
		test_grep "git stack restack" err
	)
'

test_expect_success 'untrack reconciles a config-only half-write' '
	test_when_finished "rm -rf w" &&
	setup_two_branch_repo w &&
	(
		cd w &&
		git config --local branch.child.stackParent parent &&
		# refs/stack/child intentionally missing; untrack must clear
		# the dangling config.
		git stack untrack child &&
		test_must_fail git config --local --get branch.child.stackParent
	)
'

# -------------------------------------------------------------------
# parent / children (C9 tests / C10 / C11 implementations)
# -------------------------------------------------------------------

setup_linear_4 () {
	git init "$1" &&
	(
		cd "$1" &&
		test_commit base &&
		git stack init &&
		for b in A B C D
		do
			prev=main &&
			case $b in
			B) prev=A ;;
			C) prev=B ;;
			D) prev=C ;;
			esac &&
			git branch "$b" "$prev" &&
			git stack track "$b" --parent "$prev" || return 1
		done
	)
}

test_expect_success 'parent prints the recorded parent' '
	test_when_finished "rm -rf w" &&
	setup_linear_4 w &&
	(
		cd w &&
		test "$(git stack parent B)" = A &&
		test "$(git stack parent A)" = main
	)
'

test_expect_success 'parent on untracked branch exits 1' '
	test_when_finished "rm -rf w" &&
	setup_linear_4 w &&
	(
		cd w &&
		test_expect_code 1 git stack parent main
	)
'

test_expect_success 'parent --porcelain emits tab-separated record' '
	test_when_finished "rm -rf w" &&
	setup_linear_4 w &&
	(
		cd w &&
		git stack parent --porcelain B >out &&
		printf "%s\t%s\n" B A >expected &&
		test_cmp expected out
	)
'

test_expect_success 'children lists names sorted' '
	test_when_finished "rm -rf w" &&
	git init w &&
	(
		cd w &&
		test_commit base &&
		git stack init &&
		git branch x &&
		git branch y &&
		git branch z &&
		git stack track x --parent main &&
		git stack track y --parent main &&
		git stack track z --parent main &&
		git stack children main >out &&
		printf "x\ny\nz\n" >expected &&
		test_cmp expected out
	)
'

test_expect_success 'children --porcelain emits one record per child' '
	test_when_finished "rm -rf w" &&
	setup_linear_4 w &&
	(
		cd w &&
		git stack children A --porcelain >out &&
		printf "A\tB\n" >expected &&
		test_cmp expected out
	)
'

# -------------------------------------------------------------------
# create (C13 tests / C14 implementation)
# -------------------------------------------------------------------

test_expect_success 'create on clean HEAD records parent and switches' '
	test_when_finished "rm -rf w" &&
	git init w &&
	(
		cd w &&
		test_commit base &&
		git stack init &&
		old=$(git rev-parse HEAD) &&
		git stack create feature &&
		test "$(git symbolic-ref HEAD)" = refs/heads/feature &&
		test "$(git rev-parse HEAD)" = "$old" &&
		test "$(git config --local branch.feature.stackParent)" = main &&
		test "$(git rev-parse refs/stack/feature)" = "$old"
	)
'

test_expect_success 'create with staged changes commits in-place' '
	test_when_finished "rm -rf w" &&
	git init w &&
	(
		cd w &&
		test_commit base &&
		git stack init &&
		old=$(git rev-parse HEAD) &&
		echo new >file &&
		git add file &&
		git stack create feat &&
		test "$(git symbolic-ref HEAD)" = refs/heads/feat &&
		test "$(git rev-parse HEAD)" != "$old" &&
		test "$(git rev-parse HEAD^)" = "$old" &&
		# Synthesized commit has a proper subject (not just the
		# branch name) and the in-place amend writes a distinct
		# stack(create(in-place)) reflog tag.
		git log -1 --format=%s | grep -q "^stack: create feat" &&
		git reflog refs/heads/feat | head -1 | grep -q "stack(create(in-place))"
	)
'

test_expect_success 'create refuses a fully-qualified ref name' '
	test_when_finished "rm -rf w" &&
	git init w &&
	(
		cd w &&
		test_commit base &&
		git stack init &&
		test_must_fail git stack create refs/heads/feat 2>err &&
		test_grep "short branch name" err &&
		test_must_fail git rev-parse --verify refs/heads/refs/heads/feat
	)
'

test_expect_success 'create refuses an invalid branch name' '
	test_when_finished "rm -rf w" &&
	git init w &&
	(
		cd w &&
		test_commit base &&
		git stack init &&
		test_must_fail git stack create "bad..name" 2>err &&
		test_grep "not a valid branch name" err
	)
'

# -------------------------------------------------------------------
# pop (C15 tests / C16 implementation)
# -------------------------------------------------------------------

test_expect_success 'pop on a leaf branches back to parent' '
	test_when_finished "rm -rf w" &&
	git init w &&
	(
		cd w &&
		test_commit base &&
		git stack init &&
		git stack create feat &&
		echo wt-content >wt.t &&
		git stack pop &&
		test "$(git symbolic-ref HEAD)" = refs/heads/main &&
		test -f wt.t &&
		test_must_fail git rev-parse --verify refs/heads/feat &&
		test_must_fail git rev-parse --verify refs/stack/feat &&
		test_must_fail git config --local --get branch.feat.stackParent
	)
'

test_expect_success 'pop on a non-leaf branch refuses and leaves graph intact' '
	test_when_finished "rm -rf w" &&
	git init w &&
	(
		cd w &&
		test_commit base &&
		git stack init &&
		git stack create A &&
		test_commit a1 &&
		git stack create B &&
		test_commit b1 &&
		git switch A &&
		A_oid=$(git rev-parse refs/heads/A) &&
		B_parent=$(git config --local branch.B.stackParent) &&
		test_must_fail git stack pop 2>err &&
		test_grep "refusing to pop" err &&
		test_grep "\-\-force" err &&
		test "$(git symbolic-ref HEAD)" = refs/heads/A &&
		test "$(git rev-parse refs/heads/A)" = "$A_oid" &&
		test "$(git rev-parse refs/stack/A)" = "$(git rev-parse refs/heads/main)" &&
		test "$(git config --local branch.A.stackParent)" = main &&
		test "$(git config --local branch.B.stackParent)" = "$B_parent"
	)
'

test_expect_success 'pop --force on a non-leaf branch pops but orphans descendants' '
	test_when_finished "rm -rf w" &&
	git init w &&
	(
		cd w &&
		test_commit base &&
		git stack init &&
		git stack create A &&
		test_commit a1 &&
		git stack create B &&
		test_commit b1 &&
		git switch A &&
		git stack pop --force &&
		test "$(git symbolic-ref HEAD)" = refs/heads/main &&
		test_must_fail git rev-parse --verify refs/heads/A &&
		test_must_fail git rev-parse --verify refs/stack/A &&
		test_must_fail git config --local --get branch.A.stackParent &&
		# B is left orphaned by design when --force is used; the
		# user has been warned. We only assert that pop went through.
		test -n "$(git rev-parse --verify refs/heads/B)"
	)
'

# -------------------------------------------------------------------
# rename (C17 tests / C18 implementation)
# -------------------------------------------------------------------

test_expect_success 'rename rewrites branch, stack ref, and child stackParent' '
	test_when_finished "rm -rf w" &&
	git init w &&
	(
		cd w &&
		test_commit base &&
		git stack init &&
		git stack create mid &&
		git stack create top &&
		git switch mid &&
		old_oid=$(git rev-parse HEAD) &&
		old_base=$(git rev-parse refs/stack/mid) &&
		git stack rename middle &&
		test "$(git symbolic-ref HEAD)" = refs/heads/middle &&
		test "$(git rev-parse refs/heads/middle)" = "$old_oid" &&
		test "$(git rev-parse refs/stack/middle)" = "$old_base" &&
		test_must_fail git rev-parse --verify refs/heads/mid &&
		test_must_fail git rev-parse --verify refs/stack/mid &&
		test "$(git config --local branch.top.stackParent)" = middle
	)
'

test_expect_success 'rename refuses a fully-qualified ref name' '
	test_when_finished "rm -rf w" &&
	git init w &&
	(
		cd w &&
		test_commit base &&
		git stack init &&
		git stack create mid &&
		test_must_fail git stack rename refs/heads/foo 2>err &&
		test_grep "short branch name" err &&
		test "$(git symbolic-ref HEAD)" = refs/heads/mid &&
		test_must_fail git rev-parse --verify refs/heads/refs/heads/foo
	)
'

test_expect_success 'rename refuses an invalid branch name' '
	test_when_finished "rm -rf w" &&
	git init w &&
	(
		cd w &&
		test_commit base &&
		git stack init &&
		git stack create mid &&
		test_must_fail git stack rename "bad..name" 2>err &&
		test_grep "not a valid branch name" err
	)
'

test_expect_success 'rename onto existing branch fails without moving HEAD' '
	test_when_finished "rm -rf w" &&
	git init w &&
	(
		cd w &&
		test_commit base &&
		git stack init &&
		git stack create mid &&
		git switch main &&
		# A pre-existing target outside the stack.
		git branch other &&
		git switch mid &&
		test_must_fail git stack rename other 2>err &&
		test_grep "already exists" err &&
		# HEAD did not move to the pre-existing target.
		test "$(git symbolic-ref HEAD)" = refs/heads/mid &&
		# Original branch survives.
		git rev-parse --verify refs/heads/mid >/dev/null &&
		git rev-parse --verify refs/heads/other >/dev/null
	)
'

# -------------------------------------------------------------------
# delete (C19 tests / C20 implementation, leafy-children only)
# -------------------------------------------------------------------

test_expect_success 'delete a leaf branch removes both refs and config' '
	test_when_finished "rm -rf w" &&
	git init w &&
	(
		cd w &&
		test_commit base &&
		git stack init &&
		git stack create leaf &&
		git switch main &&
		git stack delete leaf &&
		test_must_fail git rev-parse --verify refs/heads/leaf &&
		test_must_fail git rev-parse --verify refs/stack/leaf &&
		test_must_fail git config --local --get branch.leaf.stackParent
	)
'

test_expect_success 'delete refuses to remove the current branch' '
	test_when_finished "rm -rf w" &&
	git init w &&
	(
		cd w &&
		test_commit base &&
		git stack init &&
		git stack create leaf &&
		# Stay on leaf; delete should refuse rather than leave
		# HEAD dangling at a deleted ref.
		test_must_fail git stack delete leaf 2>err &&
		test_grep "current branch" err &&
		test "$(git symbolic-ref HEAD)" = refs/heads/leaf &&
		test -n "$(git rev-parse --verify refs/heads/leaf)"
	)
'

test_expect_success 'delete a mid-stack branch with leafy children repoints them' '
	test_when_finished "rm -rf w" &&
	git init w &&
	(
		cd w &&
		test_commit base &&
		git stack init &&
		git stack create mid &&
		# Create two leafy children of mid (no descendants of their own).
		git branch leafA mid &&
		git stack track leafA --parent mid &&
		git branch leafB mid &&
		git stack track leafB --parent mid &&
		git switch main &&
		parent_tip=$(git rev-parse main) &&
		git stack delete mid &&
		test "$(git config --local branch.leafA.stackParent)" = main &&
		test "$(git config --local branch.leafB.stackParent)" = main &&
		test "$(git rev-parse refs/stack/leafA)" = "$parent_tip" &&
		test "$(git rev-parse refs/stack/leafB)" = "$parent_tip"
	)
'

# -------------------------------------------------------------------
# prune-merged (C21 tests / C22 implementation, leafy-children only)
# -------------------------------------------------------------------

test_expect_success 'prune-merged deletes branches that are ancestors of trunk' '
	test_when_finished "rm -rf w" &&
	git init w &&
	(
		cd w &&
		test_commit base &&
		git stack init &&
		# Three children of main; two are pure ancestors (nothing
		# above base), one has its own commit that lives ahead of
		# trunk.
		git branch merged1 main &&
		git stack track merged1 --parent main &&
		git branch merged2 main &&
		git stack track merged2 --parent main &&
		git switch -c live main &&
		test_commit ahead &&
		git stack track --parent main &&
		git switch main &&
		git stack prune-merged &&
		test_must_fail git rev-parse --verify refs/heads/merged1 &&
		test_must_fail git rev-parse --verify refs/heads/merged2 &&
		test "$(git rev-parse --verify refs/heads/live)" != "" &&
		test "$(git config --local branch.live.stackParent)" = main
	)
'

test_done
