#!/bin/sh

test_description='index v5 compatibility behavior'

. ./test-lib.sh

test_expect_success 'setup repository with v5 index' '
	git init repo &&
	(
		cd repo &&
		echo one >one &&
		git add one &&
		git commit -m initial &&
		git config index.useV5 true &&
		git config index.v5CompactThreshold 100 &&
		git update-index --convert-to-v5
	)
'

test_expect_success 'convert from v5 removes sidecar files' '
	(
		cd repo &&
		git update-index --convert-from-v5 &&
		test_path_is_missing .git/index-v5-base &&
		test_path_is_missing .git/index-v5-delta &&
		test_path_is_file .git/index &&
		git update-index --convert-to-v5
	)
'

test_expect_success 'non-canonical GIT_INDEX_FILE bypasses v5 writes' '
	(
		cd repo &&
		cp .git/index-v5-delta before.delta &&
		cp .git/index alt.index &&
		echo two >two &&
		GIT_INDEX_FILE=$PWD/alt.index git add two &&
		test_cmp before.delta .git/index-v5-delta
	)
'

test_expect_success 'canonical GIT_INDEX_FILE keeps v5 active' '
	(
		cd repo &&
		echo one-mod >one &&
		GIT_INDEX_FILE=.git/index git add one &&
		test-tool index-v5 delta .git/index-v5-delta >delta.out &&
		grep "^replacements 1$" delta.out
	)
'

test_done
