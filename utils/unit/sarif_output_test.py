#!/usr/bin/env python3
"""
  Copyright 2026 Hewlett Packard Enterprise Development LP
  All rights reserved.

  SPDX-License-Identifier: BSD-2-Clause-Patent

  Unit tests of the SARIF facilities of utils/ci/sanitizer_report_base.py.

  They cover the classes and helpers that build the SARIF 2.1.0 log read by GitHub code scanning,
  and the runner shared by the sanitizer report parsers. The expected log is spelled out in
  SAMPLE_SARIF, so a change of its layout is a deliberate edit of this test.
"""

import argparse
import contextlib
import errno
import io
import json
import os
import shutil
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

CI_DIR = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "ci")

sys.path.insert(0, CI_DIR)

from sanitizer_report_base import (SarifLocation, StackFrame, build_sarif_doc,  # noqa: E402
                                   build_summary_md, main_runner, sarif_code_flow, sarif_location,
                                   sarif_result, sarif_rule)

TOP = {
    "physicalLocation": {
        "artifactLocation": {"uri": "src/object/cli_obj.c", "uriBaseId": "%SRCROOT%"},
        "region": {"startLine": 4521, "startColumn": 7},
    },
    "logicalLocations": [{"name": "obj_update", "kind": "function"}],
}

SAMPLE_SARIF = {
    "$schema": "https://json.schemastore.org/sarif-2.1.0.json",
    "version": "2.1.0",
    "runs": [{
        "tool": {"driver": {
            "name": "tool",
            "version": "1.0",
            "informationUri": "https://example.org/",
            "rules": [{
                "id": "heap-buffer-overflow",
                "name": "HeapBufferOverflow",
                "shortDescription": {"text": "Heap buffer overflow"},
                "helpUri": "https://example.org/heap-buffer-overflow",
                "properties": {"tags": ["memory"]},
            }],
        }},
        "results": [{
            "ruleId": "heap-buffer-overflow",
            "level": "error",
            "message": {"text": "READ of size 8"},
            "locations": [TOP],
            "codeFlows": [{
                "message": {"text": "stack"},
                # The execution order: the caller of the finding first, the finding last
                "threadFlows": [{"locations": [
                    {"location": {
                        "physicalLocation": {
                            "artifactLocation": {"uri": "src/tests/suite/daos_test.c",
                                                 "uriBaseId": "%SRCROOT%"},
                            "region": {"startLine": 77, "startColumn": 1},
                        },
                        "logicalLocations": [{"name": "main", "kind": "function"}],
                    }, "nestingLevel": 0},
                    {"location": TOP, "nestingLevel": 1},
                ]}],
            }],
        }, {
            "ruleId": "heap-buffer-overflow",
            "level": "warning",
            "message": {"text": "WRITE of size 4"},
            "locations": [{"physicalLocation": {
                "artifactLocation": {"uri": "src/a.c", "uriBaseId": "%SRCROOT%"}}}],
        }],
    }],
}

EMPTY_SARIF = {
    "$schema": "https://json.schemastore.org/sarif-2.1.0.json",
    "version": "2.1.0",
    "runs": [{
        "tool": {"driver": {
            "name": "tool",
            "version": "1.0",
            "informationUri": "https://example.org/",
            "rules": [],
        }},
        "results": [],
    }],
}

# The locations that sarif_location() writes for src/a.c, from the file alone to a variable
SRC_A = {"uri": "src/a.c", "uriBaseId": "%SRCROOT%"}

LOCATION_FILE = {"physicalLocation": {"artifactLocation": SRC_A}}

LOCATION_LINE = {"physicalLocation": {
    "artifactLocation": SRC_A,
    "region": {"startLine": 12, "startColumn": 1},
}}

LOCATION_COLUMN = {"physicalLocation": {
    "artifactLocation": SRC_A,
    "region": {"startLine": 12, "startColumn": 3},
}}

LOCATION_VARIABLE = {
    "physicalLocation": {
        "artifactLocation": SRC_A,
        "region": {"startLine": 12, "startColumn": 3},
    },
    "logicalLocations": [{"name": "daos_io_bypass", "kind": "variable"}],
}


def sample_log():
    """Build, with the helpers, the SarifLog that SAMPLE_SARIF spells out."""
    rule = sarif_rule("heap-buffer-overflow", "HeapBufferOverflow", "Heap buffer overflow",
                      "https://example.org/heap-buffer-overflow", ["memory"])
    top = sarif_location("src/object/cli_obj.c", 4521, 7, "obj_update")
    caller = sarif_location("src/tests/suite/daos_test.c", 77, None, "main")
    flow = sarif_code_flow("stack", [(top, 0), (caller, 1)])
    flowed = sarif_result(rule.rule_id, "READ of size 8", [top], [flow])
    plain = sarif_result(rule.rule_id, "WRITE of size 4", [sarif_location("src/a.c", 0)],
                         level="warning")
    return build_sarif_doc("tool", "https://example.org/", [rule], [flowed, plain])


class HelperTest(unittest.TestCase):
    """The helpers shared by the sanitizer parsers."""

    maxDiff = None

    def test_resolve_path(self):
        """A frame path is normalized and relative to the source root, unset when not below it."""
        cases = [
            ("src/object/cli_obj.c", "src/object/cli_obj.c"),
            # An absolute path is made relative to the source root, or left unset outside of it
            ("/work/checkout/src/object/cli_obj.c", "src/object/cli_obj.c"),
            ("/work/checkout-other/src/object/cli_obj.c", None),
            ("/usr/include/bits/string_fortified.h", None),
            # GCC leaves the ".." of an #include "../x.h" in the path
            ("src/object/../x.c", "src/x.c"),
            ("/work/checkout/src/object/../x.c", "src/x.c"),
            # Argobots is built in its own directory
            ("../checkout/src/include/abtd_fcontext.h", "src/include/abtd_fcontext.h"),
            ("../src/include/abtd_fcontext.h", None),
            # A leading "./" is dropped
            ("./src/object/x.c", "src/object/x.c"),
            (None, None),
        ]
        for path, expected in cases:
            with self.subTest(path=path):
                frame = StackFrame(0, "obj_update", path, 1, None)
                frame.resolve_path("/work/checkout")
                self.assertEqual(frame.rel_file, expected)

    def test_sarif_document(self):
        """The helpers build the SARIF document that GitHub code scanning reads."""
        self.assertEqual(sample_log().to_dict(), SAMPLE_SARIF)

    def test_code_flow_steps(self):
        """The steps are in execution order, with the depth of their frame."""
        locs = [sarif_location(f"src/{name}.c", 1) for name in "abc"]
        # The frames #0, #2 and #5 of a stack are in the checkout: the others are system frames
        pairs = ((locs[0], 0), (locs[1], 2), (locs[2], 5))
        flow = sarif_code_flow("stack", pairs).to_dict()
        steps = flow["threadFlows"][0]["locations"]
        self.assertEqual([step["location"] for step in steps],
                         [locs[2].to_dict(), locs[1].to_dict(), locs[0].to_dict()])
        self.assertEqual([step["nestingLevel"] for step in steps], [0, 3, 5])

    def test_sarif_location(self):
        """A region needs a line and starts at the column 1 by default; the symbol is optional."""
        # No region without a line, whatever the column
        self.assertEqual(sarif_location("src/a.c", None).to_dict(), LOCATION_FILE)
        self.assertEqual(sarif_location("src/a.c", 0, 5).to_dict(), LOCATION_FILE)

        # The column is 1 when it is unknown, as the columns of SARIF start at 1
        self.assertEqual(sarif_location("src/a.c", 12).to_dict(), LOCATION_LINE)
        self.assertEqual(sarif_location("src/a.c", 12, 0).to_dict(), LOCATION_LINE)
        self.assertEqual(sarif_location("src/a.c", 12, 3).to_dict(), LOCATION_COLUMN)

        # The symbol is written with its kind, and only when there is a name
        variable = sarif_location("src/a.c", 12, 3, "daos_io_bypass", "variable")
        self.assertEqual(variable.to_dict(), LOCATION_VARIABLE)
        nameless = sarif_location("src/a.c", 12, logical_kind="variable")
        self.assertEqual(nameless.to_dict(), LOCATION_LINE)

        # No file, no location
        self.assertIsNone(sarif_location("", 12))
        self.assertIsNone(sarif_location(None, 12))

    def test_summary(self):
        """The summary has a title, a table row and a details block per finding."""
        def row(idx, item):
            return [str(idx), item]

        def details(idx, item):
            return [f"details {idx}: {item}"]

        summary = build_summary_md("Tool", ["a", "b"], ["#", "Item"], row, details,
                                   note="> Note")
        self.assertEqual(summary.splitlines(), [
            "#### FAIL Tool -- 2 issue(s) detected", "",
            "> Note", "",
            "| # | Item |", "| --- | --- |", "| 1 | a |", "| 2 | b |", "",
            "<details>", "<summary>Full Tool reports</summary>", "",
            "details 1: a", "details 2: b",
            "</details>", ""])
        self.assertEqual(build_summary_md("Tool", [], [], row, details),
                         "#### PASS Tool -- No issues detected\n")


class ModelTest(unittest.TestCase):
    """The SARIF classes refuse what GitHub would drop or reject, instead of writing a bad log."""

    @contextlib.contextmanager
    def refused(self, message):
        """Check that the block raises a ValueError with exactly the given message."""
        with self.assertRaises(ValueError) as caught:
            yield
        self.assertEqual(str(caught.exception), message)

    def test_misuse_is_refused(self):
        """Each misuse of the classes by a parser raises its own ValueError."""
        url = "https://example.org/"
        loc = sarif_location("src/a.c", 1)
        rule = sarif_rule("rule-id", "RuleId", "description", url, [])

        # A path that is not inside the source root, which is the one of a frame outside of it
        with self.refused("a location needs a path inside the source root, not ''"):
            SarifLocation("", 1)
        with self.refused("a location needs a path inside the source root, "
                          "not '/usr/include/a.h'"):
            SarifLocation("/usr/include/a.h", 1)
        with self.refused("a location needs a path inside the source root, "
                          "not '../src/include/a.h'"):
            SarifLocation("../src/include/a.h", 1)

        with self.refused("a result needs at least one location"):
            sarif_result("rule-id", "t", [])

        with self.refused("a code flow needs at least one step"):
            sarif_code_flow("t", [])

        with self.refused("the rule 'rule-id' is not declared"):
            build_sarif_doc("t", url, [], [sarif_result("rule-id", "t", [loc])])
        with self.refused("a rule is declared twice"):
            build_sarif_doc("t", url, [rule, rule], [])


class RunnerTest(unittest.TestCase):
    """The runner shared by the parsers prints its findings and writes the SARIF log and summary."""

    maxDiff = None

    def setUp(self):
        """Create a working directory, and the arguments of a runner that works in it."""
        self.work = Path(tempfile.mkdtemp()).resolve()
        self.addCleanup(shutil.rmtree, self.work)
        self.logs = self.work / "logs"
        self.sarif_out = self.work / "report.sarif"
        self.summary_out = self.work / "summary.md"
        # The command line gives strings, not Path objects
        self.args = argparse.Namespace(report_dir=str(self.logs), source_root=str(self.work),
                                       sarif_out=str(self.sarif_out),
                                       summary_out=str(self.summary_out))
        self.tool_label = "Test"

    def run_main(self, collect, build_sarif, build_summary):
        """Run main_runner() with the functions; return its status, stdout and stderr."""
        stdout = io.StringIO()
        stderr = io.StringIO()
        with contextlib.redirect_stdout(stdout), contextlib.redirect_stderr(stderr):
            status = main_runner(self.args, collect, build_sarif, build_summary, self.tool_label)
        return status, stdout.getvalue(), stderr.getvalue()

    def assert_resolved(self, reports):
        """Check that every report had its source paths resolved, against the checkout root."""
        for report in reports:
            report.resolve_paths.assert_called_once_with(self.work)

    def test_log_directory_missing(self):
        """A missing log directory is an error: nothing is written and the status is ENOENT."""
        def collect(_dir):
            self.fail("collect() should not be called when the log directory is missing")

        def build_sarif(_reports):
            self.fail("build_sarif() should not be called when the log directory is missing")

        def build_summary(_reports):
            self.fail("build_summary() should not be called when the log directory is missing")

        status, stdout, stderr = self.run_main(collect, build_sarif, build_summary)

        self.assertEqual(status, errno.ENOENT)
        self.assertEqual(stdout, "")
        self.assertEqual(stderr,
                         f"::error::{self.tool_label} log directory not found: {self.logs}\n")
        self.assertFalse(self.sarif_out.exists())
        self.assertFalse(self.summary_out.exists())

    def test_no_report(self):
        """No report is a success: the SARIF log has no result, and the summary is written."""
        def collect(report_dir):
            self.assertEqual(report_dir, self.logs)
            return []

        def build_sarif(reports):
            self.assertEqual(reports, [])
            return build_sarif_doc("tool", "https://example.org/", [], [])

        def build_summary(reports):
            self.assertEqual(reports, [])
            return "0 reports"

        self.logs.mkdir()
        status, stdout, stderr = self.run_main(collect, build_sarif, build_summary)

        self.assertEqual(status, 0)
        self.assertIn(f"Parsed 0 Test report(s) from {self.logs}", stdout)
        self.assertIn("No Test violations found.", stdout)
        self.assertEqual(stderr, "")
        self.assertEqual(json.loads(self.sarif_out.read_text(encoding="utf-8")), EMPTY_SARIF)
        self.assertEqual(self.summary_out.read_text(encoding="utf-8"), "0 reports")

    def test_reports(self):
        """Reports are a failure: they are written as a SARIF log and a summary."""
        reports = [mock.Mock(), mock.Mock()]

        def collect(report_dir):
            self.assertEqual(report_dir, self.logs)
            return reports

        # resolve_paths() only updates the reports in place: the builders check that it ran first
        def build_sarif(found):
            self.assertIs(found, reports)
            self.assert_resolved(found)
            return sample_log()

        def build_summary(found):
            self.assertIs(found, reports)
            self.assert_resolved(found)
            return "2 reports"

        self.logs.mkdir()
        status, stdout, stderr = self.run_main(collect, build_sarif, build_summary)

        self.assertEqual(status, 1)
        self.assertIn(f"Parsed 2 Test report(s) from {self.logs}", stdout)
        self.assertNotIn("No Test violations found.", stdout)
        self.assertEqual(stderr, "")
        self.assertEqual(json.loads(self.sarif_out.read_text(encoding="utf-8")), SAMPLE_SARIF)
        self.assertEqual(self.summary_out.read_text(encoding="utf-8"), "2 reports")


if __name__ == "__main__":
    unittest.main()
