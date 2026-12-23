# Pull Requests and CI

What a CUBRID engine PR must satisfy, which CI runs on it, and how to run regression suites.
Read this before you add a file, push, open or update a PR, comment `/run`, change testcases, or decide which checks to run.

## PR Title, License Headers, and CLA

- Format PR titles to match `^\[[A-Z]+-[0-9]+\] .+` (`.github/actions/check-pr-title/action.yml`).
- Keep an accepted Apache 2.0 header (`.github/workflows/license_headers/`) on checked extensions (`.c`, `.h`, `.cpp`, `.hpp`, `.C`, `.H`, `.CPP`, `.HPP`, `.ipp`, `.sh`, `.bat`, `.y`, `.l`, `.msg`). List a third-party file that keeps its own license in `.github/workflows/license_headers/license_check_ignore_files.txt`.
- In a new file, put `Copyright 2016 CUBRID Corporation` on the line right after the comment opener. Do not add a `Copyright 2008 Search Solution Corporation` line or an empty comment line above the CUBRID line. Many older files have one or both, so do not copy the header of an existing file. The templates for this form are `apache_src4.txt` (`/* */` comment) and `apache_sh8.txt` (`#!/bin/bash` script) in `.github/workflows/license_headers/`. A checked file type with no such template (`.bat`, `.msg`, a `#!/bin/sh` script) uses its template without the Search Solution line. Files that the check does not cover, such as `CMakeLists.txt` and `.java`, also follow this rule. A file that you only modify keeps its header. A file that you make by moving code out of an existing file keeps the copyright lines of that file, the Search Solution line included, because section 4(c) of the Apache License 2.0 asks a derivative work to retain the copyright notices of its source.
- Satisfy the CLA before merge.

## PR Static Checks

`.github/workflows/check.yml` runs `license`, `pr-style`, `code-style` (`.github/workflows/codestyle.sh`), `cppcheck` (using `.github/workflows/cppcheck-spr-list`), and `memory-monitor-check`. `pr-style` checks the PR title; the others check only files the PR adds or modifies (`.github/actions/changed-files/action.yml`), so run them yourself on renamed files (CBRD-28409).

## Regression CI

`.github/workflows/gha-ci.yml` (with `.github/workflows/gha-ci-suite.yml` via `workflow_call`) builds `release` and `optdebug` (packaged as `debug`) artifacts:

- `develop` pushes build and update caches only (`test_run=false`).
- Regression suites (`shell`, `sql`, and `medium` on `optdebug`; `sql_by_cci` on `release`) run on PR `/run` comments and on `workflow_dispatch` runs that `github-actions[bot]` starts: the nightly `schedule` dispatches one per `develop` commit, and `.github/workflows/submodule-bump-receiver.yml` one per submodule bump PR.
- In `CUBRID/cubrid`, `gate` fails a `workflow_dispatch` that a person starts. Re-run in the Actions UI keeps the first run's actor, so a bot's run can be re-run.

Legacy or supplementary configurations also exist in `Jenkinsfile` and `.circleci/config.yml` (its workflow is disabled with `when: false` on `develop`'s lineage); inspect live workflow triggers before assuming which pipeline covers a branch.

## Regression Suites and `/run`

- The runner is CTP in `CUBRID/cubrid-testtools`; `sql`/`medium` cases live in `CUBRID/cubrid-testcases` and `shell` cases live in private `CUBRID/cubrid-testcases-private-ex`.
- On PRs targeting `develop` or `feature/*`, comment `/run shell|sql|medium|sql_by_cci|all` or `/run rerun <run id>`. Combine suites in one comment: a new `/run` cancels an in-progress run on the same PR.
- `/run` needs an open PR. Before one exists, the only regression run is isolated CTP (see [Running CTP Locally](#running-ctp-locally)), and opening a draft PR to use `/run` is outward-facing, so confirm first.

## Testcase Branches

- Testcase changes for PR `<N>` go to the `tc/pr-<N>` branch that `.github/workflows/tc-branch-sync.yml` creates in both testcase repositories, with a draft testcase PR from it, when the PR opens; CI checks it out.
- `.github/workflows/tc-merge-gate.yml` runs `Check TC PRs`, the required check on `develop`; it also runs on PRs onto `feature/**`. It blocks the merge only when the bot could not merge the testcase changes after the engine PR: a testcase PR with changes conflicts with its testcase base or is onto a testcase base not named like the engine PR's base, or `tc/pr-<N>` holds files the testcase base lacks and no testcase PR is open from it. An empty testcase PR, or one behind its base, passes. To lift a block, fix the testcase branch as the gate's PR comment says, test it with `/run`, and re-run the gate; `/run` alone does not lift it.
- Do not merge or close a testcase PR from `tc/pr-<N>` yourself. When the engine PR merges, `.github/workflows/tc-pin.yml` squash-merges its testcase PRs that have changes and deletes `tc/pr-<N>`; the testcase `develop` rulesets refuse any other merge of them through the commit status `tc-sync-bot: merge-guard`. When one cannot merge, TC Pin comments on the engine PR.
- The squash commit of a testcase PR has the PR title as its title. Its body is the text between the lines `<!-- squash-message -->` and `<!-- /squash-message -->` in the testcase PR's body, without HTML comments; `tc-branch-sync.yml` puts a form there in a comment. Write the text before the engine PR merges, and delete the parts of the form that do not apply. Without it, or while a placeholder of the form is left, the body is the JIRA link of the issue key in the engine PR's title, unless the messages start with it, and the messages of the commits on `tc/pr-<N>`, with the bot's first commit and any temporary commits. A testcase PR opened without the form, such as one opened before the form or the testcase PR of a revert, uses the lines when you add them to its body.
- `.github/workflows/tc-branch-finalize.yml` closes the empty testcase PRs when the engine PR merges. When the engine PR closes without merging, it closes the testcase PRs and deletes `tc/pr-<N>`. When the engine PR reopens, `tc-branch-sync.yml` restores `tc/pr-<N>` from the closed testcase PRs and reopens them; when the title of the engine PR starts with `Revert "`, it reverts the merged testcase PRs of the reverted PR again instead. A new engine PR starts without the changes.

## Running CTP Locally

CTP cleanup runs `pkill cub` and then `kill -9` on every process of the invoking user except its own ancestors (shells, editors, terminal multiplexers, and agents included) (`CTP/common/script/util_common.sh` in `cubrid-testtools`). Run CTP only in a container or under a dedicated account, never as a user that owns other CUBRID servers.

## Proportional Verification

- For docs-only edits, check that every relative link target exists and that every `#anchor` in a relative link matches a heading in its target file (GitHub heading slug); no link checker is configured. When you rename a heading, search the repository for links to its old anchor. Run `git diff --check` rather than full engine regression suites.
- For code edits, build affected targets, run relevant local unit tests (see [build.md](build.md#unit-tests)), and run regression suites via PR `/run` (outward-facing; confirm first) or isolated CTP only.
