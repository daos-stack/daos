---
name: daos-build-and-test
description: >-
  Select and run DAOS SCons builds, targeted tests, and code-quality checks, accounting for the
  checkout and available Linux or cluster environment.
license: BSD-2-Clause-Patent
---

<!--
Copyright 2026 NVIDIA CORPORATION & AFFILIATES
SPDX-License-Identifier: BSD-2-Clause-Patent
-->

# Build and test a DAOS change

Read the repository [AGENTS.md](../../../AGENTS.md),
[build guide](../../../docs/QSG/build_from_scratch.md), and relevant sections of
the [development guide](../../../docs/dev/development.md). Choose checks based
on the changed behavior and the environment; do not run every suite by default.

## Determine what can be verified

- Record the checkout revision, changed files, OS, compiler, existing SCons
  options, dependency availability, and install prefix. Check actual library
  loading paths when validating an installed build.
- Distinguish a development workstation from an allocated DAOS test node. State
  which checks require Linux, running services, MPI, or configured storage.
- Resolve build options from the current `SConstruct`, affected `SConscript`, and
  `scons --help`. Reuse working prerequisites and saved settings unless the task
  requires changing them. Do not install system packages or reconfigure a node
  merely to run a lightweight source check.

## Select checks from the change

| Change | Relevant starting points |
| --- | --- |
| C/C++ implementation | Affected `SConscript`, neighboring unit suites, `.clang-format` |
| DFS or dfuse behavior | `src/tests/suite/dfs_unit_test.c`, `src/tests/ftest/dfuse` |
| Interception behavior | Corresponding library tests and explicit intercepted-access verification |
| Python functional test | `.flake8`, `utils/cq/daos_pylint.py`, `src/tests/ftest/tags.py`, paired YAML |
| Control-plane Go code | Affected package tests and neighboring build conventions in `src/control` |
| Documentation or instruction files | Relative links, examples, formatting, and consistency with current code |

- Inspect `utils/run_utest.py --help` and `utils/utest.yaml` to select unit suites;
  the runner supports listing suites and filtering tests. Do not assume the
  standalone test binary accepts the same filter as the runner.
- For functional tests, inspect `src/tests/ftest/launch.py --help`, the test tags,
  YAML, fixture setup, and cleanup. Use only allocated hosts and storage covered
  by the task. Confirm the selected variants actually exercise the changed path.
- Read the current [lint workflow](../../../.github/workflows/linting.yml) and
  [Git hook guide](../../../utils/githooks/README.md) for tool configuration.
  Match CI's formatter version when investigating a formatting discrepancy.
- Add a regression test that fails for the original behavior. Keep failures
  visible: check return codes, byte counts, data, and relevant error/cleanup
  behavior rather than relying only on a command reaching its final step.

## Execute and report

Run the selected build and tests, fixing failures attributable to the change.
Keep generated files and logs out of the source diff. Preserve failure output
before retrying, and investigate dependency or environment failures instead of
weakening assertions or disabling warnings to obtain a pass.

Report commands, tool versions when relevant, tested revision, and pass/fail
results. Identify unexecuted tests and why. A mocked test, syntax check, or
successful link must not be reported as a successful DAOS functional run.
Broaden testing when interface changes, failures, or unresolved risks justify it.
