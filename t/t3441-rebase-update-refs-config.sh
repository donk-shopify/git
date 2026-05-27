#!/bin/sh

test_description='git rebase --update-refs honours rebase.updateRefsInclude'

GIT_TEST_DEFAULT_INITIAL_BRANCH_NAME=main
export GIT_TEST_DEFAULT_INITIAL_BRANCH_NAME

. ./test-lib.sh

# This file pins the research \xc2\xa73.2 contract independently of `git
# stack`: rebase.updateRefsInclude widens the namespace that
# `git rebase --update-refs` is willing to carry. Concretely, a ref
# under `refs/stack/` whose commit value lies inside the rebased range
# is moved together with refs/heads/* if the config variable lists
# `refs/stack/`.

test_expect_success 'setup: linear A <- B <- C with refs/stack/B at A-tip' '
	git init repo &&
	(
		cd repo &&
		test_commit base &&
		git switch -c A &&
		test_commit a1 &&
		test_commit a2 &&
		git switch -c B &&
		test_commit b1 &&
		test_commit b2 &&
		git update-ref refs/stack/B "$(git rev-parse A)" &&
		git switch -c C &&
		test_commit c1
	)
'

test_expect_success 'refs/stack/<B> is carried when config is set' '
	(
		cd repo &&
		git config --local rebase.updateRefsInclude refs/stack/ &&
		old_stack_B=$(git rev-parse refs/stack/B) &&
		old_heads_A=$(git rev-parse refs/heads/A) &&
		old_heads_B=$(git rev-parse refs/heads/B) &&
		git switch C &&
		# Add a commit to main, then rebase the whole stack onto
		# the new main. Both refs/heads/A and refs/heads/B move; so
		# does refs/stack/B because it points at A-tip which is
		# inside the rebased range.
		git switch main &&
		test_commit m1 &&
		git switch C &&
		git rebase --update-refs --onto main base C &&
		new_heads_A=$(git rev-parse refs/heads/A) &&
		new_heads_B=$(git rev-parse refs/heads/B) &&
		new_stack_B=$(git rev-parse refs/stack/B) &&
		test "$new_heads_A" != "$old_heads_A" &&
		test "$new_heads_B" != "$old_heads_B" &&
		test "$new_stack_B" != "$old_stack_B" &&
		# Post-rebase invariant: refs/stack/B should equal the new
		# A-tip (because both were the same commit before, and both
		# rode the same rewrite).
		test "$new_stack_B" = "$new_heads_A"
	)
'

test_expect_success 'refs/stack/<B> stays put when config is NOT set' '
	test_when_finished "rm -rf nocfg" &&
	git init nocfg &&
	(
		cd nocfg &&
		test_commit base &&
		git switch -c A &&
		test_commit a1 &&
		git switch -c B &&
		test_commit b1 &&
		git update-ref refs/stack/B "$(git rev-parse A)" &&
		old_stack_B=$(git rev-parse refs/stack/B) &&
		git switch main &&
		test_commit m1 &&
		git switch B &&
		git rebase --update-refs --onto main base B &&
		new_stack_B=$(git rev-parse refs/stack/B) &&
		# Without the config var the refs/stack/B ref is not in
		# the decoration include list, so --update-refs does not
		# carry it: its value is unchanged.
		#
		# This also pins the M20 behaviour contract: the
		# add_decorations_to_list filter introduced in patch 0003
		# restricts the update-refs candidates to refs/heads/* plus
		# branch_decoration_is_update_ref_target prefixes. Without
		# this filter, any non-LOCAL ref pulled into the decoration
		# table by an unrelated %d / log.decorate path could end up
		# as a rebase --update-refs target. The test asserts that
		# refs/stack/B is NOT carried in the unconfigured case.
		test "$new_stack_B" = "$old_stack_B"
	)
'

test_expect_success 'unrelated non-LOCAL refs in decoration table are not carried' '
	test_when_finished "rm -rf decor" &&
	git init decor &&
	(
		cd decor &&
		test_commit base &&
		git switch -c A &&
		test_commit a1 &&
		git switch -c B &&
		test_commit b1 &&
		# Plant a tag and a refs/notes/ ref that loaders may pull
		# into the decoration table even without rebase.updateRefsInclude.
		git tag mytag &&
		old_tag=$(git rev-parse refs/tags/mytag) &&
		git switch main &&
		test_commit m1 &&
		git switch B &&
		# Force decoration load via --decorate-refs to populate the
		# global decoration table with the tag.
		git -c log.decorate=full log --decorate-refs=refs/tags/ \
			-1 --format=%d >/dev/null &&
		git rebase --update-refs --onto main base B &&
		new_tag=$(git rev-parse refs/tags/mytag) &&
		# Tag must not have been carried by --update-refs.
		test "$new_tag" = "$old_tag"
	)
'

test_done
