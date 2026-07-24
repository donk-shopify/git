#!/bin/sh
#
# Copyright (c) 2026 the git strands authors.
#

test_description='git strands: canonical invariants and exit-code audit'

. ./test-lib.sh

test_expect_success 'setup: a strand with two branches, a message, an intent' '
	mkdir docs &&
	printf "L1\n" >docs/intent.md &&
	git add docs/intent.md &&
	git commit -q -m base &&
	git branch -M main &&
	git checkout -q -b A &&
	printf "A1\n" >docs/intent.md &&
	git commit -q -am a &&
	git checkout -q -b B main &&
	printf "B1\n" >docs/intent.md &&
	git commit -q -am b &&
	git checkout -q main &&
	git strands new --id s --target main --branch A \
		--intent docs/intent.md --message "kickoff" &&
	git strands branch add B --strand s
'

# Invariant 1: single hand-edited surface.
test_expect_success 'inv1: only refs/strands/<id>/* is mutated' '
	git strands talk say --strand s -m note >/dev/null &&
	git for-each-ref "refs/strands/" >refs &&
	# no tool-mode handle refs/strands/for/<target>/<id>
	! grep " refs/strands/for/" refs &&
	# no archive meta-branch
	test_must_fail git rev-parse --verify refs/meta/strands
'

# Invariant 2: the target lives only in the for/ ref path.
test_expect_success 'inv2: target recorded only in the for/ marker' '
	git cat-file -p "refs/strands/s/meta^{tree}:strand.toml" >toml &&
	! grep -i "target" toml &&
	git for-each-ref "refs/strands/s/for/*" >fors &&
	test_line_count = 1 fors &&
	grep "refs/strands/s/for/main" fors
'

test_expect_success 'inv2: retarget is the only mover of the target' '
	git branch release main &&
	git strands retarget --to release --strand s &&
	git for-each-ref "refs/strands/s/for/*" >fors &&
	test_line_count = 1 fors &&
	grep "refs/strands/s/for/release" fors &&
	git strands retarget --to main --strand s
'

# Invariant 3: per-writer refs.
test_expect_success 'inv3: a branch mutation never rewrites a sibling' '
	a1=$(git rev-parse refs/strands/s/heads/A) &&
	git checkout -q B &&
	printf "B2\n" >docs/intent.md &&
	git commit -q -am b2 &&
	git checkout -q main &&
	git update-ref refs/strands/s/heads/B "$(git rev-parse B)" &&
	a2=$(git rev-parse refs/strands/s/heads/A) &&
	test "$a1" = "$a2"
'

test_expect_success 'inv3: talk never rewrites a branch ref' '
	a1=$(git rev-parse refs/strands/s/heads/A) &&
	git strands talk say --strand s -m "another" >/dev/null &&
	test "$a1" = "$(git rev-parse refs/strands/s/heads/A)"
'

# Invariant 4: append-only, projected conversation.
test_expect_success 'inv4: adding a message preserves the earlier blobs' '
	before=$(git ls-tree -r "refs/strands/s/meta^{tree}" |
		grep -c "	conversation/") &&
	git strands talk say --strand s -m "yet more" >/dev/null &&
	after=$(git ls-tree -r "refs/strands/s/meta^{tree}" |
		grep -c "	conversation/") &&
	test "$after" -eq "$((before + 1))" &&
	git strands talk mbox --strand s >mbox &&
	grep "kickoff" mbox &&
	grep "yet more" mbox
'

test_expect_success 'inv4: an identical message is idempotent' '
	git strands talk say --strand s -m "dup-me" >/dev/null &&
	n1=$(git ls-tree -r "refs/strands/s/meta^{tree}" |
		grep -c "	conversation/") &&
	git strands talk say --strand s -m "dup-me" >/dev/null &&
	n2=$(git ls-tree -r "refs/strands/s/meta^{tree}" |
		grep -c "	conversation/") &&
	test "$n1" -eq "$n2"
'

# Invariant 5: reachability.
test_expect_success 'inv5: conversation blobs are reachable from meta' '
	blob=$(git ls-tree -r "refs/strands/s/meta^{tree}" |
		awk "/\tconversation\//{print \$3; exit}") &&
	git rev-list --objects refs/strands/s/meta >objs &&
	grep "$blob" objs
'

test_expect_success 'inv5: archive bundle reconstructs after forest deletion' '
	git strands materialize s >/dev/null &&
	git strands archive s --status abandoned --delete-forest &&
	test_must_fail git rev-parse --verify refs/strands/s/meta &&
	git cat-file -p "refs/meta/strands^{tree}" >/dev/null &&
	git ls-tree -r "refs/meta/strands^{tree}" | grep branches.bundle
'

# Invariant 6: dry-run and idempotence.
test_expect_success 'setup: a fresh strand for dry-run auditing' '
	git branch C main &&
	git branch elsewhere main &&
	git strands new --id dr --target main --branch A \
		--intent docs/intent.md --message hi &&
	git strands branch add B --strand dr
'

test_expect_success 'inv6: dry-run makes no change: branch add' '
	git for-each-ref >before &&
	git strands branch add C --strand dr --dry-run >plan &&
	grep -E "^(create|update|delete) " plan &&
	git for-each-ref >after &&
	test_cmp before after
'

test_expect_success 'inv6: dry-run makes no change: branch reparent' '
	git for-each-ref >before &&
	git strands branch reparent B --onto A --strand dr --dry-run >plan &&
	grep -E "^(create|update|delete) " plan &&
	git for-each-ref >after &&
	test_cmp before after
'

test_expect_success 'inv6: dry-run makes no change: retarget' '
	git for-each-ref >before &&
	git strands retarget --to elsewhere --strand dr --dry-run >plan &&
	grep -E "^(create|update|delete) " plan &&
	git for-each-ref >after &&
	test_cmp before after
'

test_expect_success 'inv6: dry-run makes no change: talk say' '
	git for-each-ref >before &&
	git strands talk say --strand dr -m dry --dry-run >plan &&
	grep -E "^(create|update|delete) " plan &&
	git for-each-ref >after &&
	test_cmp before after
'

test_expect_success 'inv6: dry-run makes no change: materialize' '
	git for-each-ref >before &&
	git strands materialize dr --dry-run >plan &&
	grep -E "^(create|update|delete) " plan &&
	git for-each-ref >after &&
	test_cmp before after
'

test_expect_success 'inv6: dry-run makes no change: archive' '
	git for-each-ref >before &&
	git strands archive dr --status abandoned --dry-run >plan &&
	grep -E "^(create|update|delete) " plan &&
	git for-each-ref >after &&
	test_cmp before after
'

test_expect_success 'inv6: intent synthesize --write --dry-run makes no change' '
	git for-each-ref >before &&
	git strands intent synthesize dr --path docs/intent.md --write \
		--method snapshot --dry-run >plan &&
	grep -E "^update refs/strands/dr/meta " plan &&
	git for-each-ref >after &&
	test_cmp before after
'

test_expect_success 'inv6: rm --dry-run makes no change' '
	git for-each-ref >before &&
	git strands rm dr --force --dry-run >plan &&
	grep -E "^delete refs/strands/dr/" plan &&
	git for-each-ref >after &&
	test_cmp before after
'

test_expect_success 'inv6: materialize is idempotent (no-op re-run)' '
	git strands materialize dr >/dev/null &&
	oid1=$(git rev-parse "refs/strands/for/main/dr") &&
	git for-each-ref >before &&
	git strands materialize dr >/dev/null &&
	oid2=$(git rev-parse "refs/strands/for/main/dr") &&
	test "$oid1" = "$oid2" &&
	git for-each-ref >after &&
	test_cmp before after
'

# Derivation invariant: byte-identical tool-mode output.
test_expect_success 'derivation: materialize is a pure function of the forest' '
	c1=$(git strands materialize dr --check) &&
	c2=$(git strands materialize dr --check) &&
	test "$c1" = "$c2"
'

# Exit-code audit.
test_expect_success 'exit codes: check-modes return 1, not 128' '
	git checkout -q A &&
	printf "A-drift\n" >docs/intent.md &&
	git commit -q -am drift &&
	git checkout -q main &&
	git update-ref refs/strands/dr/heads/A "$(git rev-parse A)" &&
	test_expect_code 1 git strands materialize dr --check &&
	test_expect_code 1 git strands status dr --drift --check
'

test_expect_success 'exit codes: bad option is 129' '
	test_expect_code 129 git strands new --no-such-option 2>/dev/null
'

test_expect_success 'exit codes: a missing strand dies (128)' '
	test_expect_code 128 git strands show does-not-exist 2>/dev/null
'

test_done
