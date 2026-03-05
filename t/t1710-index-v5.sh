#!/bin/sh

test_description='index v5 basic read/write flow'

. ./test-lib.sh

test_expect_success 'setup repository' '
	git init repo &&
	(
		cd repo &&
		echo one >one &&
		git add one &&
		git commit -m initial
	)
'

test_expect_success 'convert to v5 creates base and delta files' '
	(
		cd repo &&
		git update-index --convert-to-v5 &&
		test_path_is_file .git/index-v5-base &&
		test_path_is_file .git/index-v5-delta &&
		test-tool index-v5 base .git/index-v5-base >base.out &&
		test-tool index-v5 delta .git/index-v5-delta >delta.out &&
		grep "^entries 1$" base.out &&
		grep "^hash_table_slots [1-9][0-9]*$" base.out &&
		grep "^replacements 0$" delta.out &&
		grep "^additions 0$" delta.out
	)
'

test_expect_success 'v5 read/write updates delta on modify and add' '
	(
		cd repo &&
		git config index.useV5 true &&
		git config index.v5CompactThreshold 100 &&
		echo two >one &&
		git add one &&
		test-tool index-v5 delta .git/index-v5-delta >delta1.out &&
		grep "^replacements 1$" delta1.out &&
		echo three >three &&
		git add three &&
		test-tool index-v5 delta .git/index-v5-delta >delta2.out &&
		grep "^additions 1$" delta2.out
	)
'

test_expect_success 'compact-v5 produces empty delta and bumps generation' '
	(
		cd repo &&
		test-tool index-v5 base .git/index-v5-base >before.out &&
		before_gen=$(sed -n "s/^generation //p" before.out) &&
		git update-index --compact-v5 &&
		test-tool index-v5 base .git/index-v5-base >after.out &&
		after_gen=$(sed -n "s/^generation //p" after.out) &&
		test "$after_gen" -gt "$before_gen" &&
		test-tool index-v5 delta .git/index-v5-delta >delta.out &&
		grep "^replacements 0$" delta.out &&
		grep "^additions 0$" delta.out
	)
'

test_expect_success 'v5 read path handles forced threaded materialization' '
	(
		cd repo &&
		i=1 &&
		while test $i -le 200
		do
			echo "$i" >"bulk-$i" || return 1
			i=$((i + 1))
		done &&
		git add bulk-* &&
		git commit -m bulk >/dev/null &&
		git update-index --convert-to-v5 &&
		GIT_TEST_INDEX_V5=1 \
		GIT_TEST_INDEX_THREADS=2 \
		GIT_TEST_INDEX_V5_THREAD_COST=1 \
		git -c index.useV5=true ls-files >ls.out &&
		grep "^bulk-200$" ls.out &&
		test_line_count = 202 ls.out
	)
'

test_expect_success 'v5 detects corrupt base checksum' '
	git init corrupt-base &&
	(
		cd corrupt-base &&
		echo one >one &&
		git add one &&
		git commit -m one >/dev/null &&
		git update-index --convert-to-v5 &&
		echo x >>.git/index-v5-base &&
		test_must_fail git -c index.useV5=true status 2>err &&
		grep "checksum mismatch" err
	)
'

test_expect_success 'v5 detects corrupt delta checksum' '
	git init corrupt-delta &&
	(
		cd corrupt-delta &&
		echo one >one &&
		git add one &&
		git commit -m one >/dev/null &&
		git update-index --convert-to-v5 &&
		git config index.useV5 true &&
		echo two >two &&
		git add two &&
		echo x >>.git/index-v5-delta &&
		test_must_fail git status 2>err &&
		grep "checksum mismatch" err
	)
'

test_expect_success 'v5 ignores stale delta generation' '
	git init stale-delta &&
	(
		cd stale-delta &&
		echo one >one &&
		git add one &&
		git commit -m one >/dev/null &&
		git update-index --convert-to-v5 &&
		git config index.useV5 true &&
		echo two >two &&
		git add two &&
		cp .git/index-v5-delta stale.delta &&
		git update-index --compact-v5 &&
		cp stale.delta .git/index-v5-delta &&
		git ls-files >actual &&
		cat >expect <<-\EOF &&
		one
		two
		EOF
		test_cmp expect actual
	)
'

test_done
