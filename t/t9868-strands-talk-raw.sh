#!/bin/sh
#
# Copyright (c) 2026 the git strands authors.
#

test_description='git strands talk say: raw MIME ingestion, verbatim round-trip, and the say alias'

. ./test-lib.sh

test_expect_success 'setup: an empty strand and a raw message file' '
	test_commit initial &&
	git branch -M main &&
	git strands new s --id s --target main --branch main >/dev/null &&
	cat >msg.mime <<-\EOF
	From: Rev Iewer <rev@example.com>
	Date: Mon, 01 Jun 2026 12:00:00 +0000
	Subject: a raw verdict
	X-Strand-Review: approve
	X-Strand-Witness: 1234567890123456789012345678901234567890
	X-Strand-Anchor-Lines: 10-20
	X-Strand-Frobnicate: whatever
	Content-Type: text/markdown; charset=utf-8

	Looks good to me.
	EOF
'

test_expect_success 'piped stdin ingests a raw message and mints a Message-ID' '
	git strands talk say s <msg.mime >id.out &&
	test -s id.out &&
	git ls-tree -r --name-only refs/strands/s/meta^{tree} >tree &&
	test $(grep -c "^conversation/" tree) = 1
'

test_expect_success 'the stored blob is the raw bytes with a Message-ID prepended' '
	path=$(git ls-tree -r --name-only refs/strands/s/meta^{tree} |
		grep "^conversation/") &&
	git cat-file blob "refs/strands/s/meta^{tree}:$path" >stored &&
	msgid=$(cat id.out) &&
	{ printf "Message-ID: %s\n" "$msgid" && cat msg.mime; } >expect &&
	test_cmp expect stored
'

test_expect_success 'the minted Message-ID is scoped to the strand' '
	msgid=$(cat id.out) &&
	case "$msgid" in
	*"@strand-s>") : ok ;;
	*) echo "unexpected msgid: $msgid" && false ;;
	esac
'

test_expect_success 'every client header round-trips verbatim through mbox' '
	git strands talk mbox s >mbox &&
	test_grep "^X-Strand-Review: approve" mbox &&
	test_grep "^X-Strand-Witness: 1234567890123456789012345678901234567890" mbox &&
	test_grep "^X-Strand-Anchor-Lines: 10-20" mbox &&
	test_grep "^X-Strand-Frobnicate: whatever" mbox &&
	test_grep "^Looks good to me." mbox
'

test_expect_success 'client header order is preserved' '
	git strands talk mbox s >mbox &&
	review=$(grep -n "^X-Strand-Review:" mbox | head -1 | cut -d: -f1) &&
	frob=$(grep -n "^X-Strand-Frobnicate:" mbox | head -1 | cut -d: -f1) &&
	test "$review" -lt "$frob"
'

test_expect_success '--file is equivalent to piped stdin and is idempotent' '
	git strands talk say s --file msg.mime >id.file &&
	test_cmp id.out id.file &&
	git ls-tree -r --name-only refs/strands/s/meta^{tree} >tree &&
	test $(grep -c "^conversation/" tree) = 1
'

test_expect_success 'identical raw input is idempotent across stdin and --file' '
	git strands talk say s <msg.mime >id2 &&
	test_cmp id.out id2 &&
	git ls-tree -r --name-only refs/strands/s/meta^{tree} >tree &&
	test $(grep -c "^conversation/" tree) = 1
'

test_expect_success 'a raw reply threads from its own In-Reply-To header' '
	parent=$(cat id.out) &&
	cat >reply.mime <<-EOF &&
	From: Some One <s@example.com>
	Date: Mon, 01 Jun 2026 13:00:00 +0000
	Subject: re: a raw verdict
	In-Reply-To: $parent
	Content-Type: text/markdown; charset=utf-8

	Agreed.
	EOF
	git strands talk say s --file reply.mime >/dev/null &&
	git strands talk thread s "$parent" >thread.out &&
	test_grep "re: a raw verdict" thread.out
'

test_expect_success 'git strands say is a top-level alias for talk say' '
	git strands new a --id a --target main --branch main >/dev/null &&
	printf "From: X <x@example.com>\nSubject: via alias\n\nhi\n" >a.mime &&
	git strands say a --file a.mime >/dev/null &&
	git strands say a <a.mime >/dev/null &&
	git strands talk mbox a >mbox.a &&
	test_grep "^Subject: via alias" mbox.a &&
	git ls-tree -r --name-only refs/strands/a/meta^{tree} >tree.a &&
	test $(grep -c "^conversation/" tree.a) = 1
'

test_expect_success 'the say alias also drives the composed --message path' '
	git strands say s -m "composed via alias" >/dev/null &&
	git strands talk mbox s >mbox &&
	test_grep "composed via alias" mbox
'

test_expect_success 'raw and composed input are mutually exclusive' '
	test_must_fail git strands talk say s -m x --file msg.mime 2>err &&
	test_grep "only one of" err
'

test_expect_success 'an empty message is rejected' '
	test_must_fail git strands talk say s </dev/null 2>err &&
	test_grep "empty\|message\|--file" err
'

test_expect_success 'composed options cannot be combined with raw input' '
	test_must_fail git strands talk say s --file msg.mime --subject nope 2>err &&
	test_grep "cannot be combined\|raw" err
'

test_done
