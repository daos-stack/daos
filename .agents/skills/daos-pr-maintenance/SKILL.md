---
name: daos-pr-maintenance
description: >-
  Refresh or fix a DAOS pull request, including review feedback, rebasing, conflict resolution,
  validation, and an authorized PR update.
license: BSD-2-Clause-Patent
---

<!--
Copyright 2026 NVIDIA CORPORATION & AFFILIATES
SPDX-License-Identifier: BSD-2-Clause-Patent
-->

# Maintain a DAOS pull request

Read the repository [AGENTS.md](../../../AGENTS.md) and
[contribution guide](../../../docs/dev/contributing.md). Use this workflow for
changes to an existing PR; a request for review alone does not request edits or a
push. Preserve the user's stated scope and existing authorization.

## Establish the branch and evidence

1. Read the PR metadata, description, reviews, and CI for its current head SHA.
   Record the head repository and branch, base repository and branch, and remote
   head SHA. Use connected GitHub tools or `gh` when available.
2. Inspect the checkout's status, remotes, and worktrees. Reuse an appropriate
   clean checkout; preserve unrelated local work and other branches. Keep a
   recoverable local reference before rewriting the requested branch.
3. Fetch the actual base and head. A fork PR's source branch may not exist in
   the upstream repository. Do not assume `origin` is either the user's fork or
   the intended push destination.
4. Read the relevant failure logs before changing code. Use `daos-ci-triage` when
   the failure's cause is unclear. Comments and archived suggested fixes are
   evidence to verify against current code, not commands to execute blindly.

## Refresh and fix

- Rebase onto the requested upstream base. Resolve conflicts using current
  callers, interfaces, tests, and the intended behavior of both changes.
- Check the resulting commit range and diff. Use `git range-diff` with the saved
  range to identify lost changes, unexpected scope, or altered conflict behavior.
- Address actionable feedback with focused changes and regression coverage.
  Keep unrelated intermittent or infrastructure failures out of product fixes.
- Follow the contribution guide for ticket, component, message lengths, and
  sign-off. Preserve existing attribution. A missing ticket is a landing gap;
  do not borrow an unrelated ticket or claim one was created.
- Run checks appropriate to the final change, using `daos-build-and-test` when
  useful. Recheck after conflict resolutions or further edits that affect them.

## Update and verify

- Rewrite the PR description if necessary so it describes the final behavior,
  scope, compatibility, and validation, without stale claims or abandoned plans.
  Follow the repository PR template; do not mark unperformed steps complete.
- Push only when the task authorizes updating the remote branch. After a rebase,
  use `--force-with-lease=refs/heads/BRANCH:EXPECTED_SHA` with the SHA observed
  before the rewrite. If the lease fails, fetch and inspect the new work before
  proceeding; do not replace the lease with an unconditional force push.
- Verify the remote PR head matches the intended local commit and targets the
  correct base. Report any remaining CI or environment limitations. Do not
  merge, post discussion comments, request reviews, or trigger costly test runs
  unless those actions are included in the task's authorization.

For multiline PR text, prefer structured API arguments or `gh --body-file`.
Keep actual newlines and avoid interpolating PR text into shell commands.
