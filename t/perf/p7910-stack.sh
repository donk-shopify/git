#!/bin/sh

test_description='git stack show/rebase scaling perf (topology-derived)'
. ./perf-lib.sh

test_perf_fresh_repo

# Build a linear stack main ── B1 ── B2 ── ... ── Bn using git stack create.
build_linear_stack () {
	count=$1
	git commit --allow-empty -q -m base &&
	git switch -q -c B1 &&
	echo v1 >1.t && git add 1.t && git commit -q -m B1 &&
	for i in $(test_seq 2 "$count")
	do
		echo "v$i" >"$i.t" &&
		git add "$i.t" &&
		git stack create "B$i" >/dev/null || return 1
	done
}

for count in 3 10 25 100
do
	test_expect_success "setup linear stack of $count" '
		rm -rf .git [0-9]*.t &&
		git init -q -b main . &&
		build_linear_stack '"$count"'
	'

	test_perf "show, $count branches" '
		git stack show --porcelain >/dev/null
	'

	test_perf "rebase --all (no-op), $count branches" '
		git stack rebase --all
	'
done

test_done
