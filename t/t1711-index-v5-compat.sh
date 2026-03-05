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

test_expect_success 'missing compatibility index disables v5 sidecar reads' '
	(
		cd repo &&
		test_path_is_file .git/index-v5-base &&
		test_path_is_file .git/index-v5-delta &&
		rm -f .git/index &&
		git ls-files >out &&
		test_must_be_empty out
	)
'

test_expect_success 'v5 rejects split-index enablement' '
	git init split-v5 &&
	(
		cd split-v5 &&
		echo one >one &&
		git add one &&
		git commit -m one >/dev/null &&
		git update-index --convert-to-v5 &&
		git config index.useV5 true &&
		test_must_fail git update-index --split-index 2>err &&
		grep "cannot use split index with index v5" err
	)
'

test_expect_success 'v5 round-trips intent-to-add entries' '
	git init ita-v5 &&
	(
		cd ita-v5 &&
		echo one >one &&
		git add one &&
		git commit -m one >/dev/null &&
		git update-index --convert-to-v5 &&
		git config index.useV5 true &&
		touch ita &&
		git add -N ita &&
		empty=$(git hash-object --stdin </dev/null) &&
		git ls-files --stage ita >out &&
		grep "100644 $empty 0[[:space:]]*ita" out &&
		git status --short -- ita >status &&
		test_cmp - status <<-\EOF
		 A ita
		EOF
	)
'

test_expect_success 'v5 round-trips skip-worktree entries' '
	git init skip-v5 &&
	(
		cd skip-v5 &&
		echo keep >keep &&
		git add keep &&
		git commit -m keep >/dev/null &&
		git update-index --convert-to-v5 &&
		git config index.useV5 true &&
		git update-index --skip-worktree keep &&
		git ls-files -t keep >out &&
		test_cmp - out <<-\EOF
		S keep
		EOF
	)
'

test_expect_success 'v5 handles unmerged entries' '
	git init unmerged-v5 &&
	(
		cd unmerged-v5 &&
		echo base >file &&
		git add file &&
		git commit -m base >/dev/null &&
		git checkout -b side >/dev/null &&
		echo side >file &&
		git commit -am side >/dev/null &&
		git checkout - >/dev/null &&
		echo main >file &&
		git commit -am main >/dev/null &&
		git update-index --convert-to-v5 &&
		git config index.useV5 true &&
		test_must_fail git merge side >/dev/null 2>err &&
		git ls-files -u file >u &&
		test_line_count = 3 u
	)
'

test_expect_success 'v5 preserves compatibility index version selection' '
	git init version-v5 &&
	(
		cd version-v5 &&
		echo one >one &&
		git add one &&
		git commit -m one >/dev/null &&
		git update-index --convert-to-v5 &&
		git config index.useV5 true &&
		git update-index --index-version 4 &&
		test "$(git update-index --show-index-version)" = 4 &&
		git update-index --index-version 2 &&
		test "$(git update-index --show-index-version)" = 2
	)
'

test_expect_success 'v5 imports fsmonitor extension state from compat index' '
	git init fsm-v5 &&
	(
		cd fsm-v5 &&
		echo one >one &&
		git add one &&
		git commit -m one >/dev/null &&
		git config core.fsmonitor .git/hooks/fsmonitor-test &&
		cat >.git/hooks/fsmonitor-test <<-\EOF &&
		#!/bin/sh
		printf "last_update_token\\0"
		EOF
		chmod +x .git/hooks/fsmonitor-test &&
		git update-index --convert-to-v5 &&
		git config index.useV5 true &&
		git update-index --fsmonitor &&
		test-tool dump-fsmonitor >actual &&
		grep "^fsmonitor last update" actual
	)
'

test_done
