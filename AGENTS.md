<!--
Copyright 2026 NVIDIA CORPORATION & AFFILIATES
SPDX-License-Identifier: BSD-2-Clause-Patent
-->

# Working on DAOS

Use this file for repository-wide guidance. Read any more specific `AGENTS.md`
in the directories being changed. Start with [CONTRIBUTING.md](CONTRIBUTING.md)
and the [contribution guide](docs/dev/contributing.md); keep detailed procedures
in the linked documentation rather than duplicating them here.

## Source map

| Area | Entry points |
| --- | --- |
| DFS filesystem API | `src/client/dfs`, `src/include/daos_fs.h` |
| dfuse and interception libraries | `src/client/dfuse` |
| Object and container services | `src/object`, `src/container` |
| Storage engine and persistence | `src/engine`, `src/vos`, `src/bio` |
| Management, agent, and CLI | `src/control` |
| Distributed API and filesystem tests | `src/tests/suite` |
| Functional tests and shared helpers | `src/tests/ftest`, `src/tests/ftest/util` |
| Build and code-quality tooling | `SConstruct`, `site_scons`, `utils/cq` |

Read adjacent code, its `SConscript`, and existing tests before changing behavior.
Check installed headers, callers, and tests when changing a public API, serialized
handle, ioctl structure, or command-line option. Preserve documented compatibility
or make the compatibility change explicit and test it.

## Build and verification

- DAOS uses SCons. Consult the [build guide](docs/QSG/build_from_scratch.md),
  [development guide](docs/dev/development.md), and `scons --help` for the checkout
  being used. Existing compiler, dependency, and install options can be persisted;
  inspect them before reconfiguring an existing build.
- Select the smallest relevant build and test targets from the local build files.
  Do not assume a target or executable path from another branch or installation.
- Add regression coverage for behavior fixes. Exercise the affected production
  entry point and observable result, including relevant failure and cleanup paths.
- Find unit suites through `utils/utest.yaml` and `utils/run_utest.py`. Functional
  tests use `src/tests/ftest/launch.py`, test tags, and paired YAML configuration.
  Check their help and prerequisites before running them.
- Inspect the selected test and configuration before using a Linux test node or
  cluster: functional tests can start services and provision or clean up storage.
- Report the revision, commands run, results, and remaining validation. Parsing,
  lint, or compilation alone does not establish a successful functional test.

## Style and contributions

- Use `.clang-format` for C/C++ and `.flake8` for Python. Follow the repository's
  wrappers and CI configuration for additional language-specific checks; see
  [code-quality tooling](utils/cq/README.md) and [Git hooks](utils/githooks/README.md).
- Format changed lines rather than unrelated code. Preserve applicable license
  and copyright notices and use the correct attribution for new contributions.
- Follow the [commit format](docs/dev/contributing.md#commit-message-format):
  a real DAOS Jira ticket and lower-case component, a subject of at most 62
  characters, and body lines of at most 70 characters. Do not invent a ticket;
  identify a missing ticket before presenting a change as ready to land.
- Sign off commits with the contributor's authorized name and email, including
  amended commits. Keep sign-offs and other authors' attribution when rebasing.
- Confirm the PR's actual head repository, head branch, and base branch before
  updating it. Remote names do not establish where a push will go. Review CI
  failures against the exact tested revision before attributing them to a patch.

## Task-specific skills

The following repository-local skills provide workflows when the task needs them:

- [daos-pr-maintenance](.agents/skills/daos-pr-maintenance/SKILL.md): review feedback,
  refresh a branch, resolve conflicts, validate changes, and update a PR.
- [daos-build-and-test](.agents/skills/daos-build-and-test/SKILL.md): choose and run
  the appropriate build, test, and lint checks for the available environment.
- [daos-ci-triage](.agents/skills/daos-ci-triage/SKILL.md): analyze failing checks,
  logs, and test archives and separate regressions from external failures.

Keep machine-specific paths, credentials, allocated hosts, storage configuration,
and dated experiment results outside these instructions. These instructions and
skills do not grant permission to publish, rewrite remote history, or change
cluster configuration beyond the user's task.
