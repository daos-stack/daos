#!/usr/bin/env python3
"""
  Copyright 2026 Hewlett Packard Enterprise Development LP
  All rights reserved.

  SPDX-License-Identifier: BSD-2-Clause-Patent

  Shared base module for the sanitizer report parsers (ASan, UBSan, and TSan).

  A parser reads the logs of its sanitizer into reports and calls main_runner() with the functions
  that build their SARIF 2.1.0 log and their Markdown job summary. This module provides what the
  parsers have in common: the stack frame, the SARIF classes and their builders, the collection of
  the log files, the summary template, and the command line.
  The SARIF classes raise a ValueError on an argument that GitHub would drop or reject.
"""

import argparse
import errno
import json
import os
import re
import sys
from pathlib import Path

_TOOL_VERSION = "1.0"

_SARIF_SCHEMA = "https://json.schemastore.org/sarif-2.1.0.json"
_SARIF_VERSION = "2.1.0"

# Recognized source file extensions when matching a frame's file:line[:col].
_SRC_EXT = r"c|cc|cpp|cxx|h|hpp"

# A "<file>:<line>[:<col>]" fragment, common to every sanitizer's frame format.
FILE_LINE_COL = rf"(?P<file>[^:()\s]+\.(?:{_SRC_EXT})):(?P<line>\d+)(?::(?P<col>\d+))?"

# ASan and UBSan share the exact same "#N 0xADDR in func file:line[:col]" frame format (UBSan only
# produces this when UBSAN_OPTIONS includes print_stacktrace=1). TSan's format lacks the "0xADDR"
# address and has a trailing "(binary+0xaddr)", so it composes its own regex from FILE_LINE_COL
# instead of reusing this one.
ADDR_FRAME_RE = re.compile(
    rf"^\s+#(?P<idx>\d+)\s+0x[0-9a-f]+"
    rf"\s+in\s+(?P<func>\S+)"
    rf"(?:\s+{FILE_LINE_COL})?",
    re.IGNORECASE,
)


def _require(condition, message):
    """Raise a ValueError with the message unless the condition holds."""
    if not condition:
        raise ValueError(message)


class StackFrame:
    # pylint: disable=too-few-public-methods
    """One frame in a sanitizer stack trace (ASan, UBSan, or TSan)."""

    def __init__(self, index, function, file, line, column):
        """Initialize a StackFrame"""
        self.index = index
        self.function = function
        self.file = file
        self.line = line
        self.column = column
        self.rel_file = None

    def resolve_path(self, source_root):
        """Set rel_file to file relative to source_root, or to None when it is outside.

        Args:
            source_root (Path): Absolute path of the checkout root.
        """
        root = Path(source_root)
        # Not resolved on disk: the logs come from a container, so the file may not exist here.
        path = Path(os.path.normpath(root / (self.file or "")))
        self.rel_file = str(path.relative_to(root)) if root in path.parents else None


def collect_reports(report_dir, prefix, parse_fn):
    """Parse the "<prefix>.<pid>" report files of a log directory.

    The test_name of the reports of a file is read from the "<file>.testname" file that
    run_utest.py writes next to it, and is empty when there is none.

    Args:
        report_dir (Path): Directory of the log files.
        prefix (str): Prefix of the names of the report files, such as "asan".
        parse_fn (callable): Called with the Path of a report file; returns a report, a list of
            reports, or None.
    """
    reports = []
    pattern = re.compile(rf"^{re.escape(prefix)}\.")
    for entry in sorted(report_dir.iterdir()):
        if not pattern.match(entry.name):
            continue
        if entry.suffix in (".sarif", ".md", ".testname"):
            continue
        result = parse_fn(entry)
        if result is None:
            continue
        # Attach the test binary name from the companion file (best-effort).
        testname_file = entry.parent / (entry.name + ".testname")
        test_name = testname_file.read_text(encoding="utf-8").strip() \
            if testname_file.exists() else ""
        result = result if isinstance(result, list) else [result]
        for r in result:
            setattr(r, "test_name", test_name)
        reports.extend(result)
    return reports


class SarifLocation:
    # pylint: disable=too-few-public-methods
    """A SARIF location: a file of the checkout with, optionally, a position and a symbol."""

    def __init__(self, rel_file, line=None, column=None, logical_name=None,
                 logical_kind="function"):
        """Initialize a SarifLocation object.

        Args:
            rel_file (str): Path of the file relative to the source root.
            line (int, optional): Line in the file; there is no region when it is 0 or None.
                Defaults to None.
            column (int, optional): Column in the line; 1 when it is 0 or None. Defaults to None.
            logical_name (str, optional): Name of the function or variable at the location.
                Defaults to None.
            logical_kind (str, optional): What logical_name is: "function" or "variable".
                Defaults to "function".
        """
        _require(rel_file and not os.path.isabs(rel_file) and ".." not in Path(rel_file).parts,
                 f"a location needs a path inside the source root, not {rel_file!r}")
        self.rel_file = rel_file
        self.line = line
        self.column = column
        self.logical_name = logical_name
        self.logical_kind = logical_kind

    def to_dict(self):
        """Return the JSON object of the location."""
        physical = {"artifactLocation": {"uri": self.rel_file, "uriBaseId": "%SRCROOT%"}}
        if self.line:
            physical["region"] = {"startLine": self.line, "startColumn": self.column or 1}
        loc = {"physicalLocation": physical}
        if self.logical_name:
            loc["logicalLocations"] = [{"name": self.logical_name, "kind": self.logical_kind}]
        return loc


class SarifRule:
    # pylint: disable=too-few-public-methods
    """A SARIF reporting descriptor: one error type of a tool."""

    def __init__(self, rule_id, name, description, help_uri, tags):
        """Initialize a SarifRule object.

        Args:
            rule_id (str): Identifier of the rule: the rule_id of its results.
            name (str): Name of the rule.
            description (str): Short description of the rule.
            help_uri (str): URL of the documentation of the rule.
            tags (list): Tags of the rule.
        """
        self.rule_id = rule_id
        self.name = name
        self.description = description
        self.help_uri = help_uri
        self.tags = list(tags)

    def to_dict(self):
        """Return the JSON object of the rule."""
        return {
            "id": self.rule_id,
            "name": self.name,
            "shortDescription": {"text": self.description},
            "helpUri": self.help_uri,
            "properties": {"tags": self.tags},
        }


class SarifFlowStep:
    # pylint: disable=too-few-public-methods
    """One step of a code flow: a location and its depth in the call stack."""

    def __init__(self, location, depth):
        """Initialize a SarifFlowStep object.

        Args:
            location (SarifLocation): Location of the step.
            depth (int): Depth of the step in the call stack: 0 for the outermost frame.
        """
        self.location = location
        self.depth = depth

    def to_dict(self):
        """Return the JSON object of the step."""
        return {"location": self.location.to_dict(), "nestingLevel": self.depth}


class SarifCodeFlow:
    # pylint: disable=too-few-public-methods
    """A SARIF code flow with one thread flow: the call stack that leads to a finding."""

    def __init__(self, text, steps):
        """Initialize a SarifCodeFlow object.

        Args:
            text (str): Description of the code flow.
            steps (list): The SarifFlowStep objects of one call stack, in execution order.
        """
        steps = list(steps)
        _require(steps, "a code flow needs at least one step")
        self.text = text
        self.steps = steps

    def to_dict(self):
        """Return the JSON object of the code flow."""
        return {
            "message": {"text": self.text},
            "threadFlows": [{"locations": [step.to_dict() for step in self.steps]}],
        }


class SarifResult:
    # pylint: disable=too-few-public-methods
    """A SARIF result: one finding of a tool, located in the checkout."""

    def __init__(self, rule_id, text, locations, code_flows=None, level="error"):
        """Initialize a SarifResult object.

        Args:
            rule_id (str): Identifier of the SarifRule of the finding.
            text (str): Description of the finding.
            locations (list): The SarifLocation objects of the finding.
            code_flows (list, optional): The SarifCodeFlow objects of the finding.
                Defaults to None.
            level (str, optional): Severity: "none", "note", "warning" or "error".
                Defaults to "error".
        """
        locations = list(locations)
        _require(locations, "a result needs at least one location")
        self.rule_id = rule_id
        self.text = text
        self.locations = locations
        self.code_flows = list(code_flows or [])
        self.level = level

    def to_dict(self):
        """Return the JSON object of the result."""
        result = {
            "ruleId": self.rule_id,
            "level": self.level,
            "message": {"text": self.text},
            "locations": [loc.to_dict() for loc in self.locations],
        }
        if self.code_flows:
            result["codeFlows"] = [flow.to_dict() for flow in self.code_flows]
        return result


class SarifLog:
    """A SARIF 2.1.0 document with one run: the rules of a tool and its results."""

    def __init__(self, tool_name, tool_uri, rules, results):
        """Initialize a SarifLog object.

        Args:
            tool_name (str): Name of the tool.
            tool_uri (str): URL of the documentation of the tool.
            rules (list): The SarifRule objects of the tool.
            results (list): The SarifResult objects of the run, each for a rule of rules.
        """
        rules = list(rules)
        results = list(results)
        rule_ids = {rule.rule_id for rule in rules}
        _require(len(rule_ids) == len(rules), "a rule is declared twice")
        for result in results:
            _require(result.rule_id in rule_ids, f"the rule {result.rule_id!r} is not declared")
        self.tool_name = tool_name
        self.tool_uri = tool_uri
        self.rules = rules
        self.results = results

    def to_dict(self):
        """Return the JSON object of the whole document."""
        driver = {
            "name": self.tool_name,
            "version": _TOOL_VERSION,
            "informationUri": self.tool_uri,
            "rules": [rule.to_dict() for rule in self.rules],
        }
        return {
            "$schema": _SARIF_SCHEMA,
            "version": _SARIF_VERSION,
            "runs": [
                {
                    "tool": {"driver": driver},
                    "results": [result.to_dict() for result in self.results],
                }
            ],
        }

    def write(self, path):
        """Write the document, as JSON, to the file at path."""
        Path(path).write_text(json.dumps(self.to_dict(), indent=2), encoding="utf-8")


def sarif_location(rel_file, line, col=None, logical_name=None, logical_kind="function"):
    """Build a SarifLocation; see SarifLocation for the arguments.

    Returns:
        SarifLocation: The location, or None when rel_file is None or empty (a frame outside the
            checkout).
    """
    if not rel_file:
        return None
    return SarifLocation(rel_file, line, col, logical_name, logical_kind)


def sarif_rule(rule_id, name, description, help_uri, tags):
    """Build the SarifRule of one error type; see SarifRule for the arguments."""
    return SarifRule(rule_id, name, description, help_uri, tags)


def sarif_result(rule_id, text, locations, code_flows=None, level="error"):
    """Build a SarifResult; see SarifResult for the arguments."""
    return SarifResult(rule_id, text, locations, code_flows, level)


def sarif_code_flow(text, steps):
    """Build the SarifCodeFlow of a call stack, with its steps in execution order.

    Args:
        text (str): Description of the code flow.
        steps (list): Pairs (SarifLocation, index of its frame in the stack) of the frames that
            have a location, the innermost frame first as the sanitizer prints them.
    """
    outermost = max((index for _, index in steps), default=0)
    return SarifCodeFlow(text, [SarifFlowStep(loc, outermost - index)
                                for loc, index in reversed(steps)])


def build_sarif_doc(tool_name, tool_uri, rules, results):
    """Build the SarifLog of a run of a tool; see SarifLog for the arguments."""
    return SarifLog(tool_name, tool_uri, rules, results)


def build_summary_md(
        tool_name,
        items,
        headers,
        row_fn,
        details_fn,
        note="",
        no_items_msg=""):
    """Build the Markdown job summary of the findings of a sanitizer.

    Args:
        tool_name (str): Name of the tool, such as "AddressSanitizer".
        items (list): Findings to render: the reports, or anything that row_fn and details_fn
            accept, such as the (report, count) pairs of UBSan.
        headers (list): Column names of the table.
        row_fn (callable): Called with the index of an item, starting at 1, and the item; returns
            the cells of its row as Markdown strings.
        details_fn (callable): Called with the index of an item, starting at 1, and the item;
            returns the Markdown lines of its details block.
        note (str, optional): Markdown note shown above the table.
            Defaults to "".
        no_items_msg (str, optional): Summary of an empty items list.
            Defaults to a "no issues detected" line for tool_name.

    Returns:
        str: A table with one row per finding, followed by a collapsible section with the details
            of each finding.
    """
    if not items:
        msg = no_items_msg or f"#### PASS {tool_name} -- No issues detected"
        return msg + "\n"

    lines = [f"#### FAIL {tool_name} -- {len(items)} issue(s) detected", ""]

    if note:
        lines += [note, ""]

    # Summary table
    header_row = " | ".join(headers)
    sep_row = " | ".join(["---"] * len(headers))
    lines += [f"| {header_row} |", f"| {sep_row} |"]
    for i, item in enumerate(items, 1):
        cells = row_fn(i, item)
        lines.append("| " + " | ".join(cells) + " |")

    # Collapsible details section
    lines += [
        "",
        "<details>",
        f"<summary>Full {tool_name} reports</summary>",
        "",
    ]
    for i, item in enumerate(items, 1):
        lines += details_fn(i, item)
    lines += ["</details>", ""]

    return "\n".join(lines) + "\n"


def report_heading(index, report):
    """Return the Markdown lines of the details block of a report: its title and its raw log.

    Args:
        index (int): Index of the report in the summary, starting at 1.
        report (object): Report with the attributes error_type, test_name, pid and raw.
    """
    return [
        f"#### Report {index} -- `{report.error_type}` in "
        f"**{report.test_name or 'unknown'}** (pid {report.pid})",
        "",
        "```text",
        report.raw.strip(),
        "```",
        "",
    ]


def get_args(description):
    """Parse the command line shared by all the sanitizer parsers.

    Args:
        description (str): Description of the parser, shown in its help.
    """
    parser = argparse.ArgumentParser(description=description)
    parser.add_argument("--report-dir", required=True,
                        help="Directory containing <sanitizer>.<pid> log files")
    parser.add_argument("--source-root", required=True,
                        help="Absolute path to the repository checkout root")
    parser.add_argument("--sarif-out", required=True,
                        help="Output path for the SARIF 2.1.0 file")
    parser.add_argument("--summary-out", required=True,
                        help="Output path for the Markdown summary file")
    return parser.parse_args()


def main_runner(args, collect_fn, build_sarif_fn, build_summary_fn, tool_label):
    """Run a sanitizer parser: write the SARIF log and the summary of the reports found.

    Args:
        args (argparse.Namespace): Command line arguments, as returned by get_args().
        collect_fn (callable): Called with the report directory (Path); returns the reports.
        build_sarif_fn (callable): Called with the reports; returns their SarifLog.
        build_summary_fn (callable): Called with the reports; returns the Markdown summary.
        tool_label (str): Short name of the sanitizer in the messages, such as "ASan".

    Returns:
        int: 0 when there is no report, 1 when there are some, which fails the step, and
            `errno.ENOENT` when the report directory does not exist.
    """
    report_dir = Path(args.report_dir).resolve()
    source_root = Path(args.source_root).resolve()
    sarif_out = Path(args.sarif_out)
    summary_out = Path(args.summary_out)

    if not report_dir.is_dir():
        print(f"::error::{tool_label} log directory not found: {report_dir}", file=sys.stderr)
        return errno.ENOENT

    reports = collect_fn(report_dir)
    for report in reports:
        report.resolve_paths(source_root)
    print(f"Parsed {len(reports)} {tool_label} report(s) from {report_dir}")

    if not reports:
        print(f"No {tool_label} violations found.")

    build_sarif_fn(reports).write(sarif_out)
    summary_out.write_text(build_summary_fn(reports), encoding="utf-8")
    return 1 if reports else 0
