#!/bin/sh

test_description='git stack restack scaling perf'
. ./perf-lib.sh

# We need a clean scratch repo, not the test harness's reusable one,
# because the perf measurements need predictable stack shapes.
test_perf_fresh_repo

setup_linear_stack () {
	count=$1
	git init -q -b main . &&
	git commit --allow-empty -q -m base &&
	git stack init >/dev/null &&
	for i in $(test_seq 1 "$count"); do
		git stack create "B$i" >/dev/null &&
		echo "v$i" >"$i.t" &&
		git add "$i.t" &&
		git commit -q -m "B$i"
	done
}

# A fan-out stack: B1 at the root, then N siblings parented at B1.
# (Previously misnamed "diamond"; an actual diamond would have a
# descendant with multiple parents, which the stack schema doesn't
# admit since branch.<x>.stackParent is single-valued.)
setup_fanout_stack () {
	count=$1
	git init -q -b main . &&
	git commit --allow-empty -q -m base &&
	git stack init >/dev/null &&
	git stack create B1 >/dev/null &&
	echo v1 >1.t && git add 1.t && git commit -q -m B1 &&
	for i in $(test_seq 2 "$count"); do
		git switch -q B1 &&
		git stack create "B$i" >/dev/null &&
		echo "v$i" >"$i.t" && git add "$i.t" && git commit -q -m "B$i"
	done
}

run_restack_case () {
	label="$1"
	setup="$2"
	count="$3"

	test_expect_success "setup: $label N=$count" "
		rm -rf scratch &&
		mkdir scratch &&
		(
			cd scratch &&
			$setup $count
		)
	"
	# test_perf runs the body GIT_PERF_REPEAT_COUNT times (default
	# 3). Each iteration drifts B1 so the restack has work to do;
	# without this, iterations 2 and 3 would find every descendant
	# already on its parent tip and measure a no-op. The drift cost
	# (one amend on a single file) is constant in N and dwarfed by
	# restack-on-N-branches for any N >= 3, so it does not skew the
	# scaling shape.
	#
	# Inline the drift directly in the test body rather than using
	# $(declare -f) on a helper function, which was the previous
	# shape -- declare -f output is bash-specific and the inlining
	# trick was a portability footgun.
	test_perf "restack $label N=$count" "
		(
			cd scratch &&
			git switch -q B1 &&
			echo drift-\$RANDOM >>1.t &&
			git add 1.t &&
			git commit --amend --no-edit -q &&
			git stack restack
		)
	"
}

for n in 3 10 25 100; do
	run_restack_case linear setup_linear_stack "$n"
done

for n in 3 10 25; do
	run_restack_case fanout setup_fanout_stack "$n"
done

test_done
