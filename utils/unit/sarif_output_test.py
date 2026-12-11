#!/usr/bin/env python3
"""
  Copyright 2026 Hewlett Packard Enterprise Development LP
  All rights reserved.

  SPDX-License-Identifier: BSD-2-Clause-Patent

  Structural test of the SARIF 2.1.0 files written by the sanitizer report parsers of utils/ci
  (standard library only).

  It covers the SARIF classes and helpers of sanitizer_report_base.py and the runner that writes
  the file. Every document is checked with a table-driven structural check. That check is not the
  OASIS schema: each object lists the properties the parsers may emit, so a misspelled key is an
  error, and it enforces what the schema cannot express and GitHub code scanning needs
  (repository-relative URIs below `%SRCROOT%`, 1-based positions, declared and unique rule ids,
  limits on locations, results and tags). It is itself tested against defects injected into a
  document built with the helpers.
"""

import argparse
import contextlib
import copy
import io
import json
import os
import re
import sys
import tempfile
import unittest

CI_DIR = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "ci")

sys.path.insert(0, CI_DIR)

from sanitizer_report_base import (SarifLocation, StackFrame, build_sarif_doc,  # noqa: E402
                                   main_runner, resolve_frame_path, sarif_code_flow,
                                   sarif_location, sarif_result, sarif_rule)

# -- Structural check of the SARIF subset the parsers emit ---------------------

LEVELS = ("none", "note", "warning", "error")
MAX_RESULTS = 25000    # GitHub code scanning limits
MAX_LOCATIONS = 1000
MAX_TAGS = 20


def _str(path, node, errs):
    if not isinstance(node, str) or not node:
        errs.append(f"{path}: expected a non-empty string, got {node!r}")


def _int(minimum):
    def check(path, node, errs):
        if not isinstance(node, int) or isinstance(node, bool) or node < minimum:
            errs.append(f"{path}: expected an integer >= {minimum}, got {node!r}")
    return check


def _one_of(*values):
    def check(path, node, errs):
        if node not in values:
            errs.append(f"{path}: {node!r} is not one of {list(values)}")
    return check


def _rel_uri(path, node, errs):
    _str(path, node, errs)
    if isinstance(node, str) and (node.startswith("/") or "\\" in node or ".." in node.split("/")
                                  or re.match(r"[A-Za-z][A-Za-z0-9+.-]*:", node)):
        errs.append(f"{path}: not a repository-relative URI: {node!r}")


def _obj(spec):
    """Return the checker of an object whose properties are listed in *spec*.

    *spec* maps a property name to (required, checker of its value).
    """
    def check(path, node, errs):
        if not isinstance(node, dict):
            errs.append(f"{path}: expected an object, got {type(node).__name__}")
            return
        for key in sorted(node.keys() - spec.keys()):
            errs.append(f"{path}.{key}: unexpected property")
        for key, (required, sub) in spec.items():
            if key in node:
                sub(f"{path}.{key}", node[key], errs)
            elif required:
                errs.append(f"{path}: missing required property '{key}'")
    return check


def _arr(item, low=0, high=None):
    def check(path, node, errs):
        if not isinstance(node, list):
            errs.append(f"{path}: expected an array, got {type(node).__name__}")
            return
        if len(node) < low or (high is not None and len(node) > high):
            errs.append(f"{path}: {len(node)} item(s), expected {low}..{high or 'n'}")
        for idx, sub in enumerate(node):
            item(f"{path}[{idx}]", sub, errs)
    return check


_check_message = _obj({"text": (True, _str)})
_check_region = _obj({"startLine": (True, _int(1)), "startColumn": (False, _int(1))})
_check_physical = _obj({
    "artifactLocation": (True, _obj({"uri": (True, _rel_uri),
                                     "uriBaseId": (True, _one_of("%SRCROOT%"))})),
    "region": (False, _check_region)})
_check_location = _obj({
    "physicalLocation": (True, _check_physical),
    "logicalLocations": (False, _arr(_obj({"name": (True, _str),
                                           "kind": (True, _one_of("function", "variable"))}), 1))})
_check_step = _obj({"location": (True, _check_location), "nestingLevel": (True, _int(0)),
                    "executionOrder": (True, _int(0))})
_check_result = _obj({
    "ruleId": (True, _str), "level": (True, _one_of(*LEVELS)), "message": (True, _check_message),
    "locations": (True, _arr(_check_location, 1, MAX_LOCATIONS)),
    "codeFlows": (False, _arr(_obj({
        "message": (False, _check_message),
        "threadFlows": (True, _arr(_obj({"locations": (True, _arr(_check_step, 1))}), 1))}), 1))})
_check_rule = _obj({
    "id": (True, _str), "name": (True, _str), "shortDescription": (True, _check_message),
    "helpUri": (True, _str),
    "properties": (False, _obj({"tags": (False, _arr(_str, 0, MAX_TAGS))}))})
_check_run = _obj({
    "tool": (True, _obj({"driver": (True, _obj({
        "name": (True, _str), "version": (True, _str), "informationUri": (True, _str),
        "rules": (True, _arr(_check_rule))}))})),
    "results": (True, _arr(_check_result, 0, MAX_RESULTS))})
_check_doc = _obj({"$schema": (True, _str), "version": (True, _one_of("2.1.0")),
                   "runs": (True, _arr(_check_run, 1))})


def check_sarif(doc):
    """Return a list of human-readable problems; empty when *doc* is acceptable."""
    errs = []
    _check_doc("sarif", doc, errs)
    if errs:
        return errs
    for run_idx, run in enumerate(doc["runs"]):
        ids = [rule["id"] for rule in run["tool"]["driver"]["rules"]]
        if len(ids) != len(set(ids)):
            errs.append(f"sarif.runs[{run_idx}]: duplicate rule ids")
        for res_idx, res in enumerate(run["results"]):
            if res["ruleId"] not in ids:
                errs.append(f"sarif.runs[{run_idx}].results[{res_idx}].ruleId: "
                            f"{res['ruleId']!r} is not declared in tool.driver.rules")
    return errs


# -- Defects injected into a document of the helpers to test the check ---------

def _rename(obj, old, new):
    obj[new] = obj.pop(old)


def _rules(doc):
    return doc["runs"][0]["tool"]["driver"]["rules"]


def _result(doc):
    return doc["runs"][0]["results"][0]


def _physical(doc):
    return _result(doc)["locations"][0]["physicalLocation"]


def _thread_flow(doc):
    return _result(doc)["codeFlows"][0]["threadFlows"][0]


def _repeat_location(doc):
    _result(doc)["locations"] *= MAX_LOCATIONS + 1


def _declare_rule_twice(doc):
    _rules(doc).append(dict(_rules(doc)[0], name="OtherName"))


DEFECTS = [
    ("misspelled key startLine", lambda doc: _rename(_physical(doc)["region"], "startLine",
                                                     "startLinee")),
    ("misspelled key ruleId", lambda doc: _rename(_result(doc), "ruleId", "ruleID")),
    ("unknown property on a result", lambda doc: _result(doc).update(bogus=1)),
    ("startLine = 0", lambda doc: _physical(doc)["region"].update(startLine=0)),
    ("startColumn = 0", lambda doc: _physical(doc)["region"].update(startColumn=0)),
    ("startLine is a string", lambda doc: _physical(doc)["region"].update(startLine="1172")),
    ("level is not a SARIF level", lambda doc: _result(doc).update(level="fatal")),
    ("result without message", lambda doc: _result(doc).pop("message")),
    ("message text is a number", lambda doc: _result(doc)["message"].update(text=42)),
    ("version 2.0", lambda doc: doc.update(version="2.0")),
    ("no run", lambda doc: doc.update(runs=[])),
    ("results is a string", lambda doc: doc["runs"][0].update(results="none")),
    ("negative nestingLevel",
     lambda doc: _thread_flow(doc)["locations"][0].update(nestingLevel=-1)),
    ("empty thread flow", lambda doc: _thread_flow(doc).update(locations=[])),
    ("1001 locations in a result", _repeat_location),
    ("absolute uri", lambda doc: _physical(doc)["artifactLocation"].update(
        uri="/usr/src/debug/glibc-2.34/csu/libc-start.c")),
    ("uri with a .. segment",
     lambda doc: _physical(doc)["artifactLocation"].update(uri="../../etc/passwd")),
    ("ruleId not declared", lambda doc: _result(doc).update(ruleId="no-such-rule")),
    ("same rule declared twice", _declare_rule_twice),
]


# -- A document built with the helpers -----------------------------------------

def sample_log():
    """Return the SarifLog of one result with a code flow, built with the helpers.

    It has what the defects need to be injected: a rule with tags, locations with a line, a column
    and a symbol, and a code flow of two steps.
    """
    rule = sarif_rule("heap-buffer-overflow", "HeapBufferOverflow", "Heap buffer overflow",
                      "https://example.org/heap-buffer-overflow", ["memory"])
    top = sarif_location("src/object/cli_obj.c", 4521, 7, "obj_update")
    caller = sarif_location("src/tests/suite/daos_test.c", 77, None, "main")
    flow = sarif_code_flow("stack", [(top, 0), (caller, 1)])
    result = sarif_result(rule.rule_id, "READ of size 8", [top], [flow])
    return build_sarif_doc("tool", "https://example.org/", [rule], [result])


def results(sarif):
    """Return the results of the only run of a SARIF document."""
    return sarif["runs"][0]["results"]


def position(location):
    """Return the (file, line) of a SARIF location."""
    physical = location["physicalLocation"]
    return physical["artifactLocation"]["uri"], physical["region"]["startLine"]


def steps(result):
    """Return the (file, line, execution order) of the steps of the code flow of *result*."""
    flow = result["codeFlows"][0]["threadFlows"][0]["locations"]
    return [position(step["location"]) + (step["executionOrder"],) for step in flow]


# -- Tests ---------------------------------------------------------------------

class CheckTest(unittest.TestCase):
    """The structural check accepts a document of the helpers and rejects each injected defect."""

    @classmethod
    def setUpClass(cls):
        """Build a document with a code flow."""
        cls.sarif = sample_log().to_dict()

    def test_accepts_helper_output(self):
        """The document is acceptable and has what the defects need to be injected."""
        self.assertEqual(check_sarif(self.sarif), [])
        self.assertEqual(len(steps(_result(self.sarif))), 2)

    def test_rejects_injected_defects(self):
        """Each defect makes the check report a problem."""
        for label, inject in DEFECTS:
            with self.subTest(defect=label):
                doc = copy.deepcopy(self.sarif)
                inject(doc)
                self.assertNotEqual(check_sarif(doc), [])


class HelperTest(unittest.TestCase):
    """The helpers shared by the sanitizer parsers."""

    def test_resolve_frame_path(self):
        """A frame path is relative to the source root, and unset when outside of it."""
        cases = [
            ("src/object/cli_obj.c", "src/object/cli_obj.c"),
            ("/work/checkout/src/object/cli_obj.c", "src/object/cli_obj.c"),
            ("/usr/include/bits/string_fortified.h", None),
            ("/work/checkout-other/src/object/cli_obj.c", None),
            (None, None),
        ]
        for path, expected in cases:
            with self.subTest(path=path):
                frame = StackFrame(0, "obj_update", path, 1, None, None)
                resolve_frame_path(frame, "/work/checkout")
                self.assertEqual(frame.rel_file, expected)

    def test_sarif_builders(self):
        """The helpers give the SARIF layout of each object and a document the check accepts."""
        loc = sarif_location("src/object/cli_obj.c", 4521, 7, "obj_update")
        self.assertEqual(loc.to_dict(), {
            "physicalLocation": {
                "artifactLocation": {"uri": "src/object/cli_obj.c", "uriBaseId": "%SRCROOT%"},
                "region": {"startLine": 4521, "startColumn": 7},
            },
            "logicalLocations": [{"name": "obj_update", "kind": "function"}],
        })
        flow = sarif_code_flow("stack", [(loc, 2), (loc, 5)])
        order = [(step["nestingLevel"], step["executionOrder"])
                 for step in flow.to_dict()["threadFlows"][0]["locations"]]
        self.assertEqual(order, [(2, 2), (5, 5)])

        plain = sarif_result("rule-id", "text", [loc])
        self.assertNotIn("codeFlows", plain.to_dict())
        self.assertNotIn("codeFlows", sarif_result("rule-id", "text", [loc], []).to_dict())
        flowed = sarif_result("rule-id", "text", [loc], [flow], level="warning")
        self.assertEqual(flowed.to_dict()["codeFlows"], [flow.to_dict()])
        self.assertEqual(flowed.to_dict()["level"], "warning")

        rule = sarif_rule("rule-id", "RuleId", "description", "https://example.org/", ["memory"])
        log = build_sarif_doc("tool", "https://example.org/", [rule], [plain, flowed])
        self.assertEqual(check_sarif(log.to_dict()), [])

    def test_sarif_location_layout(self):
        """A region needs a line and starts at the column 1 by default; the symbol is optional."""
        cases = [
            # line, column, region of the location
            (0, 5, None),
            (None, None, None),
            (12, None, {"startLine": 12, "startColumn": 1}),
            (12, 0, {"startLine": 12, "startColumn": 1}),
            (12, 3, {"startLine": 12, "startColumn": 3}),
        ]
        for line, column, region in cases:
            with self.subTest(line=line, column=column):
                physical = sarif_location("src/a.c", line, column).to_dict()["physicalLocation"]
                self.assertEqual(physical.get("region"), region)
        self.assertNotIn("logicalLocations", sarif_location("src/a.c", 1).to_dict())
        variable = sarif_location("src/a.c", 1, None, "daos_io_bypass", "variable")
        self.assertEqual(variable.to_dict()["logicalLocations"],
                         [{"name": "daos_io_bypass", "kind": "variable"}])
        self.assertIsNone(sarif_location("", 12))
        self.assertIsNone(sarif_location(None, 12))


class ModelTest(unittest.TestCase):
    """The SARIF classes refuse what GitHub would reject, instead of writing a bad document."""

    def test_misuse_is_refused(self):
        """Each misuse of the classes by a parser raises a ValueError."""
        loc = sarif_location("src/a.c", 1)
        rule = sarif_rule("rule-id", "RuleId", "description", "https://example.org/", [])
        cases = [
            ("location without file", lambda: SarifLocation("", 1)),
            ("location with a path object", lambda: SarifLocation(["src/a.c"], 1)),
            ("negative line", lambda: SarifLocation("src/a.c", -1)),
            ("line as a string", lambda: SarifLocation("src/a.c", "1")),
            ("tags as a string", lambda: sarif_rule("rule-id", "n", "d", "u", "memory")),
            ("unknown level", lambda: sarif_result("rule-id", "t", [loc], level="fatal")),
            ("result without location", lambda: sarif_result("rule-id", "t", [])),
            ("location of a missing file", lambda: sarif_result("rule-id", "t", [None])),
            ("location as a dict", lambda: sarif_result("rule-id", "t", [loc.to_dict()])),
            ("code flow without step", lambda: sarif_code_flow("t", [])),
            ("step without location", lambda: sarif_code_flow("t", [(None, 0)])),
            ("negative depth", lambda: sarif_code_flow("t", [(loc, -1)])),
            ("rule not declared",
             lambda: build_sarif_doc("t", "u", [], [sarif_result("rule-id", "t", [loc])])),
            ("rule declared twice", lambda: build_sarif_doc("t", "u", [rule, rule], [])),
        ]
        for label, build in cases:
            with self.subTest(label):
                with self.assertRaises(ValueError):
                    build()


class RunnerTest(unittest.TestCase):
    """The runner shared by the parsers writes their SARIF file and returns the exit status."""

    @staticmethod
    def run_runner(args, reports):
        """Run main_runner() on stub parsers that find *reports*; return its exit status."""
        def build_sarif(found):
            return sample_log() if found else build_sarif_doc("tool", "https://example.org/",
                                                              [], [])

        with contextlib.redirect_stdout(io.StringIO()):
            return main_runner(args, lambda _dir: reports, lambda _found, _root: None, build_sarif,
                               lambda found: f"{len(found)} report(s)", "Test")

    def test_exit_status_and_files(self):
        """The SARIF file is always written and acceptable; the status is 1 only with reports."""
        cases = [
            # label, log directory exists, reports, exit status, summary written, results
            ("missing log directory", False, [], 0, False, 0),
            ("no report", True, [], 0, True, 0),
            ("reports", True, ["report"], 1, True, 1),
        ]
        for label, has_dir, reports, status, has_summary, count in cases:
            with self.subTest(label), tempfile.TemporaryDirectory() as work:
                args = argparse.Namespace(report_dir=os.path.join(work, "logs"), source_root=work,
                                          sarif_out=os.path.join(work, "report.sarif"),
                                          summary_out=os.path.join(work, "summary.md"))
                if has_dir:
                    os.mkdir(args.report_dir)
                self.assertEqual(self.run_runner(args, reports), status)
                with open(args.sarif_out, encoding="utf-8") as ifh:
                    doc = json.load(ifh)
                self.assertEqual(check_sarif(doc), [])
                self.assertEqual(len(results(doc)), count)
                self.assertEqual(os.path.exists(args.summary_out), has_summary)


if __name__ == "__main__":
    unittest.main()
