#!/bin/sh
#
# Copyright (c) 2026 the git strands authors.
#

test_description='git strands: the conversation (talk say/log/mbox/thread)'

. ./test-lib.sh

test_expect_success 'setup: an empty strand' '
	test_commit initial &&
	git branch -M main &&
	git strands new --id s --target main --branch main >/dev/null
'

test_expect_success 'say requires a message or a file' '
	test_must_fail git strands talk say --strand s 2>err &&
	test_grep "message\|--file" err
'

test_expect_success 'say adds exactly one conversation blob and prints its id' '
	msgid=$(git strands talk say --strand s -m "First body line") &&
	test -n "$msgid" &&
	echo "$msgid" >msgid1 &&
	git ls-tree -r --name-only refs/strands/s/meta^{tree} >tree &&
	test $(grep -c "^conversation/" tree) = 1
'

test_expect_success 'the message carries the required headers' '
	git strands talk mbox --strand s >mbox &&
	test_grep "^From: " mbox &&
	test_grep "^Date: " mbox &&
	test_grep "^Message-ID: " mbox &&
	test_grep "^Content-Type: text/markdown" mbox
'

test_expect_success 'subject defaults to the first body line' '
	git strands talk mbox --strand s >mbox &&
	test_grep "^Subject: First body line" mbox
'

test_expect_success 'saying an identical message does not add a second blob' '
	git strands talk say --strand s -m "First body line" >/dev/null &&
	git ls-tree -r --name-only refs/strands/s/meta^{tree} >tree &&
	test $(grep -c "^conversation/" tree) = 1
'

test_expect_success 'a distinct say unions in as a new message' '
	git strands talk say --strand s -m "Second message" >/dev/null &&
	git ls-tree -r --name-only refs/strands/s/meta^{tree} >tree &&
	test $(grep -c "^conversation/" tree) = 2
'

test_expect_success '--in-reply-to threads and sets References; unknown parent fails' '
	parent=$(cat msgid1) &&
	reply=$(git strands talk say --strand s -m "A reply" --in-reply-to "$parent") &&
	git strands talk mbox --strand s >mbox &&
	grep -A20 "Message-ID: $reply" mbox >replyblock &&
	test_grep "In-Reply-To: $parent" replyblock &&
	test_grep "References: .*$parent" replyblock &&
	test_must_fail git strands talk say --strand s -m x --in-reply-to "<no-such@strand-s>" 2>err &&
	test_grep "unknown\|no such\|not found" err
'

test_expect_success '--about populates X-Strand-About' '
	git strands talk say --strand s -m "about a line" --about "src/foo.c:42" >/dev/null &&
	git strands talk mbox --strand s >mbox &&
	test_grep "X-Strand-About: src/foo.c:42" mbox
'

test_expect_success 'log renders the threaded conversation' '
	git strands talk log --strand s >log.out &&
	test_grep "First body line" log.out &&
	test_grep "A reply" log.out
'

test_expect_success 'thread prints a subtree and rejects an unknown id' '
	parent=$(cat msgid1) &&
	git strands talk thread "$parent" --strand s >thread.out &&
	test_grep "A reply" thread.out &&
	test_must_fail git strands talk thread "<no-such@strand-s>" --strand s 2>err &&
	test_grep "unknown\|no such\|not found" err
'

test_expect_success 'mbox quotes >*From lines and is byte-stable and reverse-decodable' '
	printf "top matter\nFrom here\n>From there\n>>From yonder\n" >body.md &&
	git strands talk say --strand s -F body.md >/dev/null &&
	git strands talk mbox --strand s >mbox1 &&
	git strands talk mbox --strand s >mbox2 &&
	test_cmp mbox1 mbox2 &&
	grep "^>From here$" mbox1 &&
	grep "^>>From there$" mbox1 &&
	grep "^>>>From yonder$" mbox1 &&
	# reverse-decode: stripping one leading > restores the body lines
	sed -n "s/^>\(>*From .*\)/\1/p" mbox1 >decoded &&
	grep "^From here$" decoded &&
	grep "^>From there$" decoded &&
	grep "^>>From yonder$" decoded
'

test_done
