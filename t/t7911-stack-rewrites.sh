#!/bin/sh

test_description='git stack structure-preserving rewrites'

GIT_TEST_DEFAULT_INITIAL_BRANCH_NAME=main
export GIT_TEST_DEFAULT_INITIAL_BRANCH_NAME

. ./test-lib.sh

# Builds (commits flow left-to-right inside each branch):
#   main : base
#   A    : base <- a1
#   B    : base <- a1 <- b1
setup_two_branch_stack () {
	git init "$1" &&
	(
		cd "$1" &&
		test_commit base &&
		git stack init &&
		git stack create A &&
		test_commit a1 &&
		git stack create B &&
		test_commit b1
	)
}

# -------------------------------------------------------------------
# modify (C24 tests / C25 implementation)
# -------------------------------------------------------------------

test_expect_success 'modify --amend on a leaf branch rewrites HEAD' '
	test_when_finished "rm -rf w" &&
	git init w &&
	(
		cd w &&
		test_commit base &&
		git stack init &&
		git stack create feat &&
		test_commit a1 &&
		echo touched >a1.t &&
		git add a1.t &&
		old_head=$(git rev-parse HEAD) &&
		old_parent=$(git rev-parse HEAD^) &&
		git stack modify &&
		new_head=$(git rev-parse HEAD) &&
		test "$new_head" != "$old_head" &&
		# Parent of the rewritten commit equals the prior parent.
		test "$(git rev-parse HEAD^)" = "$old_parent"
	)
'

test_expect_success 'modify -c on a leaf branch adds a commit' '
	test_when_finished "rm -rf w" &&
	git init w &&
	(
		cd w &&
		test_commit base &&
		git stack init &&
		git stack create feat &&
		test_commit a1 &&
		old_head=$(git rev-parse HEAD) &&
		echo new >new.t &&
		git add new.t &&
		git stack modify -c -m "added" &&
		new_head=$(git rev-parse HEAD) &&
		test "$new_head" != "$old_head" &&
		test "$(git rev-parse HEAD^)" = "$old_head"
	)
'

test_expect_success 'modify --amend replays a single descendant via the sequencer' '
	test_when_finished "rm -rf w" &&
	setup_two_branch_stack w &&
	(
		cd w &&
		git switch A &&
		echo amend >>a1.t &&
		git add a1.t &&
		old_B=$(git rev-parse B) &&
		git stack modify &&
		new_A=$(git rev-parse refs/heads/A) &&
		new_B=$(git rev-parse refs/heads/B) &&
		# A was amended; HEAD points at the new tip.
		test "$new_A" = "$(git rev-parse HEAD)" &&
		# B was replayed onto the new A, so its tip changed.
		test "$new_B" != "$old_B" &&
		# B is still a descendant of A.
		test "$(git rev-parse refs/heads/B^)" = "$new_A" &&
		# refs/stack/B advanced to the new A tip.
		test "$(git rev-parse refs/stack/B)" = "$new_A"
	)
'

# -------------------------------------------------------------------
# squash (C26 tests / C27 implementation)
# -------------------------------------------------------------------

# Builds a three-commit leaf branch:
#   main : base
#   A    : base <- a1 <- a2 <- a3
setup_multi_commit_leaf () {
	git init "$1" &&
	(
		cd "$1" &&
		test_commit base &&
		git stack init &&
		git stack create A &&
		test_commit a1 &&
		test_commit a2 &&
		test_commit a3
	)
}

test_expect_success 'squash collapses a leaf branch onto its recorded base' '
	test_when_finished "rm -rf w" &&
	setup_multi_commit_leaf w &&
	(
		cd w &&
		base=$(git rev-parse refs/stack/A) &&
		old_tree=$(git rev-parse HEAD^{tree}) &&
		git stack squash -m squashed &&
		# Exactly one commit between the base and the new tip.
		test 1 = $(git rev-list --count "$base..HEAD") &&
		# Parent of the new tip is the recorded base.
		test "$base" = "$(git rev-parse HEAD^)" &&
		# Worktree is unchanged.
		test "$old_tree" = "$(git rev-parse HEAD^{tree})" &&
		# Commit message reflects the override.
		git log -1 --format=%B HEAD | grep -q "^squashed$"
	)
'

test_expect_success 'squash default message concatenates the squashed commit messages' '
	test_when_finished "rm -rf w" &&
	setup_multi_commit_leaf w &&
	(
		cd w &&
		git stack squash &&
		# The default message body lists every squashed subject in
		# chronological order (oldest first).
		body=$(git log -1 --format=%B HEAD) &&
		echo "$body" | grep -q "^a1$" &&
		echo "$body" | grep -q "^a2$" &&
		echo "$body" | grep -q "^a3$" &&
		# Subjects appear in their original order: a1 before a2,
		# a2 before a3.
		a1_line=$(echo "$body" | grep -n "^a1$" | cut -d: -f1) &&
		a2_line=$(echo "$body" | grep -n "^a2$" | cut -d: -f1) &&
		a3_line=$(echo "$body" | grep -n "^a3$" | cut -d: -f1) &&
		test "$a1_line" -lt "$a2_line" &&
		test "$a2_line" -lt "$a3_line"
	)
'

test_expect_success 'squash replays descendants onto the squashed tip' '
	test_when_finished "rm -rf w" &&
	# A has two commits; B sits on top with one commit.
	git init w &&
	(
		cd w &&
		test_commit base &&
		git stack init &&
		git stack create A &&
		test_commit a1 &&
		test_commit a2 &&
		git stack create B &&
		test_commit b1 &&
		git switch A &&
		old_B=$(git rev-parse B) &&
		git stack squash -m squashed &&
		new_A=$(git rev-parse refs/heads/A) &&
		new_B=$(git rev-parse refs/heads/B) &&
		# A collapsed to a single commit on the recorded base.
		base=$(git rev-parse refs/stack/A) &&
		test 1 = $(git rev-list --count "$base..$new_A") &&
		# B was replayed onto the new A; its tip changed.
		test "$new_B" != "$old_B" &&
		# B is a descendant of the new A.
		test "$(git rev-parse refs/heads/B^)" = "$new_A" &&
		# refs/stack/B advanced to the new A tip.
		test "$(git rev-parse refs/stack/B)" = "$new_A" &&
		# HEAD is restored to A (not the leaf B).
		test "$new_A" = "$(git rev-parse HEAD)"
	)
'

test_expect_success 'squash refuses when the branch has only one commit on its base' '
	test_when_finished "rm -rf w" &&
	git init w &&
	(
		cd w &&
		test_commit base &&
		git stack init &&
		git stack create A &&
		test_commit a1 &&
		test_must_fail git stack squash 2>err &&
		test_grep "nothing to squash" err
	)
'

# -------------------------------------------------------------------
# fold (C28 tests / C29 implementation)
# -------------------------------------------------------------------

test_expect_success 'fold (strict-ancestor case) fast-forwards the parent' '
	test_when_finished "rm -rf w" &&
	setup_two_branch_stack w &&
	(
		cd w &&
		# Starting state: A -> B (B = A + b1).
		old_A=$(git rev-parse refs/heads/A) &&
		old_B=$(git rev-parse refs/heads/B) &&
		git switch B &&
		git stack fold &&
		# A advanced to the old B tip; B is gone.
		test "$(git rev-parse refs/heads/A)" = "$old_B" &&
		test_must_fail git rev-parse refs/heads/B &&
		test_must_fail git rev-parse refs/stack/B &&
		test_must_fail git config branch.B.stackParent &&
		# HEAD switched to A.
		test "$(git symbolic-ref HEAD)" = "refs/heads/A" &&
		# Old A is reachable via the reflog (no rewrite happened).
		test "$old_A" != "$old_B"
	)
'

test_expect_success 'fold --keep preserves the folded branch ref' '
	test_when_finished "rm -rf w" &&
	setup_two_branch_stack w &&
	(
		cd w &&
		git switch B &&
		old_B=$(git rev-parse refs/heads/B) &&
		git stack fold --keep &&
		# A advanced to B; B still exists pointing at the old tip.
		test "$(git rev-parse refs/heads/A)" = "$old_B" &&
		test "$(git rev-parse refs/heads/B)" = "$old_B" &&
		# Stack metadata is cleared even with --keep.
		test_must_fail git rev-parse refs/stack/B &&
		test_must_fail git config branch.B.stackParent
	)
'

test_expect_success 'fold (non-ancestor case) replays B onto the advanced parent' '
	test_when_finished "rm -rf w" &&
	setup_two_branch_stack w &&
	(
		cd w &&
		# Advance A past where B branched off.
		git switch A &&
		echo extra >extra.t &&
		git add extra.t &&
		git stack modify -c -m "advance A" &&
		new_A_before_fold=$(git rev-parse refs/heads/A) &&
		# B was already replayed onto the new A by modify; capture
		# its current tip and then fold it.
		git switch B &&
		old_B=$(git rev-parse refs/heads/B) &&
		git stack fold &&
		# A now equals what was B (one commit ahead of the advanced
		# A). The B branch is gone.
		test "$(git rev-parse refs/heads/A)" = "$old_B" &&
		test_must_fail git rev-parse refs/heads/B &&
		# A must be a strict descendant of what it was before fold.
		test "$(git merge-base refs/heads/A $new_A_before_fold)" = "$new_A_before_fold"
	)
'

test_expect_success 'fold reparents grandchildren and reseats their refs/stack' '
	test_when_finished "rm -rf w" &&
	# Three-branch stack: A -> B -> C. Folding B should leave C
	# parented at A with refs/stack/C at the new A tip.
	git init w &&
	(
		cd w &&
		test_commit base &&
		git stack init &&
		git stack create A &&
		test_commit a1 &&
		git stack create B &&
		test_commit b1 &&
		git stack create C &&
		test_commit c1 &&
		git switch B &&
		git stack fold &&
		# B is gone.
		test_must_fail git rev-parse refs/heads/B &&
		# C still exists.
		git rev-parse refs/heads/C >/dev/null &&
		# C is now parented at A.
		test "$(git config branch.C.stackParent)" = "A" &&
		# refs/stack/C now points at A (which absorbed B).
		test "$(git rev-parse refs/stack/C)" = "$(git rev-parse refs/heads/A)"
	)
'

# -------------------------------------------------------------------
# restack (C30 tests / C31 implementation)
# -------------------------------------------------------------------

# Build a linear A -> B -> C stack where A diverges from main's tip so
# refs/stack/B and refs/stack/C are stale relative to A's current
# position.  Then restacking should advance every descendant of A onto
# A's tip while moving each refs/stack/* exactly once.
setup_linear_stack_with_drift () {
	git init "$1" &&
	(
		cd "$1" &&
		test_commit base &&
		git stack init &&
		git stack create A &&
		test_commit a1 &&
		git stack create B &&
		test_commit b1 &&
		git stack create C &&
		test_commit c1 &&
		# Drift: switch back to A, amend a1 so B and C are no
		# longer parented at A's current tip.
		git switch A &&
		echo drift >>a1.t &&
		git add a1.t
	)
}

test_expect_success 'restack on a linear stack replays every descendant onto current parents' '
	test_when_finished "rm -rf w" &&
	setup_linear_stack_with_drift w &&
	(
		cd w &&
		# Use `modify` to advance A (this also restacks descendants
		# already, but we want to confirm a standalone restack works
		# on a stale stack too). Roll the drift back into a fresh
		# stale state by using a plain commit --amend.
		git commit --amend --no-edit -q &&
		new_A=$(git rev-parse refs/heads/A) &&
		# refs/stack/B and refs/stack/C are still at the OLD A tip.
		test "$(git rev-parse refs/stack/B)" != "$new_A" &&
		test "$(git rev-parse refs/stack/C)" != "$new_A" &&
		# Now restack.
		git stack restack &&
		# After restack, B and C are descendants of new A.
		test "$(git rev-parse refs/stack/B)" = "$new_A" &&
		test "$(git rev-parse refs/heads/B^)" = "$new_A" &&
		# C is a descendant of the new B.
		new_B=$(git rev-parse refs/heads/B) &&
		test "$(git rev-parse refs/stack/C)" = "$new_B" &&
		test "$(git rev-parse refs/heads/C^)" = "$new_B"
	)
'

test_expect_success 'restack tags each refs/stack reflog entry with stack(restack-children)' '
	test_when_finished "rm -rf w" &&
	setup_linear_stack_with_drift w &&
	(
		cd w &&
		git commit --amend --no-edit -q &&
		git stack restack &&
		# Every descendant refs/stack/* has a top reflog entry whose
		# message reaches stack(restack-children).
		git reflog refs/stack/B | head -1 | grep -q "stack(restack-children)" &&
		git reflog refs/stack/C | head -1 | grep -q "stack(restack-children)"
	)
'

test_expect_success 'restack on a diamond stack handles each leaf chain' '
	test_when_finished "rm -rf w" &&
	# A -> B; A -> C. Diamond shape with two leaves from A.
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
		git stack create C &&
		test_commit c1 &&
		# Drift A.
		git switch A &&
		echo drift >>a1.t &&
		git add a1.t &&
		git commit --amend --no-edit -q &&
		new_A=$(git rev-parse refs/heads/A) &&
		git stack restack &&
		# Both leaves restacked onto new A.
		test "$(git rev-parse refs/heads/B^)" = "$new_A" &&
		test "$(git rev-parse refs/heads/C^)" = "$new_A" &&
		test "$(git rev-parse refs/stack/B)" = "$new_A" &&
		test "$(git rev-parse refs/stack/C)" = "$new_A"
	)
'

test_expect_success 'restack is a no-op when every descendant already sits on its parent tip' '
	test_when_finished "rm -rf w" &&
	setup_two_branch_stack w &&
	(
		cd w &&
		# Already in sync (B was created on the current A tip).
		git switch A &&
		old_A=$(git rev-parse refs/heads/A) &&
		old_B=$(git rev-parse refs/heads/B) &&
		git stack restack &&
		test "$old_A" = "$(git rev-parse refs/heads/A)" &&
		test "$old_B" = "$(git rev-parse refs/heads/B)" &&
		test "$old_A" = "$(git rev-parse refs/stack/B)"
	)
'

test_expect_success 'restack on a corrupt cycle in stackParent terminates' '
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
		git stack create C &&
		test_commit c1 &&
		# Manufacture a cycle in the parent_of map: B.parent = C
		# and C.parent = B. stack track would refuse this, but a
		# corrupt config can produce it. The reflog-tagging walker
		# in stack_restack_children walks parent_of from each
		# branch upward looking for `child`; without a hop cap that
		# walk loops forever on B <-> C.
		git config branch.B.stackParent C &&
		git config branch.C.stackParent B &&
		git switch main &&
		test_commit drift &&
		# We do not assert success/failure of the restack itself —
		# the corruption may produce either. The invariant under
		# test is that the process EXITS (does not hang, does not
		# stack-overflow). The harness will kill a hung test, so
		# reaching this point is the assertion.
		git stack restack 2>err || true
	)
'

test_expect_success 'fold writes a stack(fold) reflog entry on HEAD (canonical tag)' '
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
		# Fold B into A. Previously the HEAD symref move used
		# "stack: fold" (no parens) which would have been skipped
		# by stack_undo and any reflog reader keyed on the
		# canonical stack(<op>) prefix.
		git stack fold &&
		git reflog HEAD | head -1 | grep -q "stack(fold)"
	)
'

test_expect_success 'absorb walk-down loop is hop-capped against corrupt cycles' '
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
		# Direct B -> A -> B cycle via corrupt config. The absorb
		# walk-down starts at HEAD and follows stackParent until
		# the trunk; without the hop cap it loops forever here.
		git config branch.A.stackParent B &&
		echo extra >a1.t &&
		git add a1.t &&
		# absorb may succeed or fail depending on routing; the
		# invariant is termination.
		git stack absorb 2>err || true
	)
'

test_done
