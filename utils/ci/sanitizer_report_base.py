#!/usr/bin/env python3
"""
  Copyright 2026 Hewlett Packard Enterprise Development LP
  All rights reserved.

  SPDX-License-Identifier: BSD-2-Clause-Patent

  Shared base module for sanitizer report parsers (ASan, UBSan, TSan).

  Provides the common infrastructure used by parse_asan_reports.py,
  parse_ubsan_reports.py, and parse_tsan_reports.py:

    - StackFrame class
    - FILE_LINE_COL / ADDR_FRAME_RE -- shared frame-regex fragments
    - SARIF 2.1.0 constants
    - SarifLocation, SarifRule, SarifFlowStep, SarifCodeFlow, SarifResult, SarifLog
                              -- the SARIF objects, each one with a to_dict() giving its JSON
    - collect_reports()       -- scan a log directory for <prefix>.<pid> files
    - resolve_frame_path()    -- set a frame's source-root-relative path (unset outside the root)
    - resolve_paths_frames()  -- resolve rel_file on a flat frames list (ASan/UBSan)
    - resolve_paths_threaded() -- resolve rel_file in TSan's thread->frames structure
    - sarif_location()        -- build a SarifLocation (None without a file)
    - sarif_rule()            -- build a SarifRule for one error type
    - sarif_result()          -- build a SarifResult
    - sarif_code_flow()       -- build a SarifCodeFlow from (location, depth) pairs
    - build_sarif_doc()       -- assemble the SarifLog of a run; its write() saves it as JSON
    - build_summary_md()      -- shared Markdown summary template for all parsers
    - report_heading()        -- shared per-report details block (used directly
                                 as build_summary_md's details_fn by all three)
    - get_args()              -- parse the four standard CLI arguments
    - main_runner()           -- shared control flow used by each parser main()
"""

import argparse
import json
import re
from pathlib import Path

# -- Shared data structure -----------------------------------------------------


class StackFrame:
    # pylint: disable=too-few-public-methods
    """One frame in a sanitizer stack trace (ASan, UBSan, or TSan)."""

    def __init__(self, index, function, file, line, column, rel_file):
        self.index = index
        self.function = function
        self.file = file          # absolute path as reported by the sanitizer
        self.line = line
        self.column = column
        self.rel_file = rel_file  # relative to source_root, filled in later


# -- Shared frame-regex fragments ----------------------------------------------

# Recognized source file extensions when matching a frame's file:line[:col].
_SRC_EXT = r"c|cc|cpp|cxx|h|hpp"

# A "<file>:<line>[:<col>]" fragment, common to every sanitizer's frame format.
FILE_LINE_COL = rf"(?P<file>[^:()\s]+\.(?:{_SRC_EXT})):(?P<line>\d+)(?::(?P<col>\d+))?"

# ASan and UBSan share the exact same "#N 0xADDR in func file:line[:col]" frame
# format (UBSan only produces this when UBSAN_OPTIONS includes
# print_stacktrace=1). TSan's format lacks the "0xADDR" address and has a
# trailing "(binary+0xaddr)", so it composes its own regex from FILE_LINE_COL
# instead of reusing this one.
ADDR_FRAME_RE = re.compile(
    rf"^\s+#(?P<idx>\d+)\s+0x[0-9a-f]+"
    rf"\s+in\s+(?P<func>\S+)"
    rf"(?:\s+{FILE_LINE_COL})?",
    re.IGNORECASE,
)


# -- SARIF 2.1.0 constants -----------------------------------------------------

_SARIF_SCHEMA = "https://json.schemastore.org/sarif-2.1.0.json"
_SARIF_VERSION = "2.1.0"
_TOOL_VERSION = "1.0"


# -- Log file collection -------------------------------------------------------

def collect_reports(report_dir, prefix, parse_fn):
    """Scan *report_dir* for files named ``<prefix>.<pid>`` and parse each one.

    *parse_fn* must accept a ``Path`` and return either a single report object
    or a list of report objects (both styles are supported).

    After parsing each file this function also looks for a companion
    ``<filename>.testname`` file written by ``run_utest.py``.  When found, its
    content (the test binary basename) is attached to every report object via
    ``setattr(report, "test_name", ...)``.  If absent, ``test_name`` is set to
    the empty string.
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


# -- Source-path resolution ----------------------------------------------------

def resolve_frame_path(frame, source_root):
    """Populate *frame.rel_file* with the checkout-relative path of *frame.file*.

    A relative path is taken as is: the DAOS build compiles with paths relative to the checkout
    root. An absolute path below *source_root* is made relative to it. Any other absolute path
    (libc, system headers, ...) lies outside the checkout and leaves ``rel_file`` unset, so
    it is never used as a SARIF location nor as the primary location of a finding.
    """
    if not frame.file:
        return
    path = Path(frame.file)
    if path.is_absolute():
        try:
            path = path.relative_to(source_root)
        except ValueError:
            return
    frame.rel_file = str(path)


def resolve_paths_frames(reports, source_root):
    """Resolve rel_file for every frame in ``report.frames``.

    Suitable for ASan reports where each report has a plain ``frames`` list.
    For UBSan (which also has a top-level ``file``/``rel_file`` pair),
    use a wrapper that also calls ``resolve_frame_path`` on the report itself.
    """
    for report in reports:
        for frame in report.frames:
            resolve_frame_path(frame, source_root)


def resolve_paths_threaded(reports, source_root):
    """Resolve rel_file for TSan reports whose frames are nested inside threads."""
    for report in reports:
        for thread in report.threads:
            for frame in thread.frames:
                resolve_frame_path(frame, source_root)


# -- SARIF data model ----------------------------------------------------------

# The SARIF objects the parsers produce are small classes, not nested dicts: a misspelled attribute
# fails at once, the constructors refuse what code scanning cannot use (a result without location,
# a rule that is not declared, ...) and to_dict() is the only place that knows the JSON layout.
# They are plain classes like StackFrame: DAOS Python code uses neither data classes nor type hints.
# The checks only catch a misuse by a parser: a value read from a log is never refused, e.g. a line
# 0 gives a location without region and a column 0 is the column 1.

_SARIF_LEVELS = ("none", "note", "warning", "error")


def _require(condition, message):
    """Raise ValueError(*message*) unless *condition* holds."""
    if not condition:
        raise ValueError(message)


def _is_count(value):
    """Return True when *value* is an int that is not negative."""
    return isinstance(value, int) and not isinstance(value, bool) and value >= 0


def _is_name(value):
    """Return True when *value* is a string that is not empty."""
    return isinstance(value, str) and bool(value)


class SarifLocation:
    # pylint: disable=too-few-public-methods
    """A SARIF ``location``: a file of the checkout with, optionally, a position and a symbol."""

    def __init__(self, rel_file, line=None, column=None, logical_name=None,
                 logical_kind="function"):
        _require(_is_name(rel_file), f"a location needs a file, not {rel_file!r}")
        _require(line is None or _is_count(line), f"invalid line {line!r}")
        _require(column is None or _is_count(column), f"invalid column {column!r}")
        self.rel_file = rel_file          # relative to the source root
        self.line = line                  # no region when 0 or None
        self.column = column              # 1 in the region when 0 or None
        self.logical_name = logical_name  # the function or the variable at the location, if any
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
    """A SARIF ``reportingDescriptor``: one error type of a tool."""

    def __init__(self, rule_id, name, description, help_uri, tags):
        _require(_is_name(rule_id), f"a rule needs an id, not {rule_id!r}")
        _require(not isinstance(tags, str), f"the tags of a rule are a list, not {tags!r}")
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
        _require(isinstance(location, SarifLocation), f"a step needs a SarifLocation: {location!r}")
        _require(_is_count(depth), f"invalid depth {depth!r}")
        self.location = location
        self.depth = depth

    def to_dict(self):
        """Return the JSON object of the step."""
        return {
            "location": self.location.to_dict(),
            "nestingLevel": self.depth,
            "executionOrder": self.depth,
        }


class SarifCodeFlow:
    # pylint: disable=too-few-public-methods
    """A SARIF ``codeFlow`` with one thread flow."""

    def __init__(self, text, steps):
        steps = list(steps)
        _require(steps, "a code flow needs at least one step")
        _require(all(isinstance(step, SarifFlowStep) for step in steps),
                 "the steps of a code flow are SarifFlowStep objects")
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
    """A SARIF ``result``: one finding, located in the checkout."""

    def __init__(self, rule_id, text, locations, code_flows=None, level="error"):
        locations = list(locations)
        code_flows = list(code_flows or [])
        _require(_is_name(rule_id), f"a result needs a rule id, not {rule_id!r}")
        _require(level in _SARIF_LEVELS, f"invalid level {level!r}")
        _require(locations, "a result needs at least one location")
        _require(all(isinstance(loc, SarifLocation) for loc in locations),
                 "the locations of a result are SarifLocation objects")
        _require(all(isinstance(flow, SarifCodeFlow) for flow in code_flows),
                 "the code flows of a result are SarifCodeFlow objects")
        self.rule_id = rule_id
        self.text = text
        self.locations = locations
        self.code_flows = code_flows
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
        rules = list(rules)
        results = list(results)
        _require(all(isinstance(rule, SarifRule) for rule in rules),
                 "the rules of a log are SarifRule objects")
        _require(all(isinstance(result, SarifResult) for result in results),
                 "the results of a log are SarifResult objects")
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
        return {
            "$schema": _SARIF_SCHEMA,
            "version": _SARIF_VERSION,
            "runs": [
                {
                    "tool": {
                        "driver": {
                            "name": self.tool_name,
                            "version": _TOOL_VERSION,
                            "informationUri": self.tool_uri,
                            "rules": [rule.to_dict() for rule in self.rules],
                        }
                    },
                    "results": [result.to_dict() for result in self.results],
                }
            ],
        }

    def write(self, path):
        """Write the document, as JSON, to the file *path*."""
        Path(path).write_text(json.dumps(self.to_dict(), indent=2), encoding="utf-8")


# -- SARIF helpers -------------------------------------------------------------

def sarif_location(rel_file, line, col=None, logical_name=None, logical_kind="function"):
    """Build the SarifLocation of a source position; None when there is no *rel_file*.

    *logical_name* names the function (or, with *logical_kind* "variable", the global) there.
    """
    if not rel_file:
        return None
    return SarifLocation(rel_file, line, col, logical_name, logical_kind)


def sarif_rule(rule_id, name, description, help_uri, tags):
    """Build the SarifRule of one error type."""
    return SarifRule(rule_id, name, description, help_uri, tags)


def sarif_result(rule_id, text, locations, code_flows=None, level="error"):
    """Build a SarifResult; *locations* must not be empty to be shown by GitHub."""
    return SarifResult(rule_id, text, locations, code_flows, level)


def sarif_code_flow(text, steps):
    """Build a SarifCodeFlow with one thread flow from (location, depth) pairs."""
    return SarifCodeFlow(text, [SarifFlowStep(loc, depth) for loc, depth in steps])


def build_sarif_doc(tool_name, tool_uri, rules, results):
    """Assemble the SarifLog of a run of the tool *tool_name*."""
    return SarifLog(tool_name, tool_uri, rules, results)


# -- Markdown summary template -------------------------------------------------

def build_summary_md(
        tool_name,
        emoji,
        items,
        headers,
        row_fn,
        details_fn,
        note="",
        no_items_msg=""):
    """Build a unified Markdown summary for any sanitizer parser.

    All three parsers (ASan, UBSan, TSan) share the same output structure:
    a short summary table followed by a collapsible details section that
    contains the full raw report for each finding.

    Args:
        tool_name:    Human-readable tool name, e.g. ``"AddressSanitizer"``.
        emoji:        Status emoji: ``"FAIL"`` when issues found, ``"PASS"`` otherwise.
        items:        List of items to render; may be plain reports or any objects
                      accepted by ``row_fn`` / ``details_fn`` (e.g. deduplicated
                      ``(report, count)`` tuples for UBSan).
        headers:      Column names for the summary table.
        row_fn:       ``(index: int, item) -> list[str]`` -- returns the table cell
                      values (already Markdown-formatted) for one row.
        details_fn:   ``(index: int, item) -> list[str]`` -- returns the Markdown
                      lines that make up the ``#### Report N`` details block.
        note:         Optional Markdown note displayed above the summary table
                      (e.g. the Argobots false-positive warning for TSan).
        no_items_msg: Message to return when ``items`` is empty.  Defaults to a
                      standard "no issues" line for *tool_name*.
    """
    if not items:
        msg = no_items_msg or f"#### PASS {tool_name} -- No issues detected"
        return msg + "\n"

    lines = [f"#### {emoji} {tool_name} -- {len(items)} issue(s) detected", ""]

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


# -- Shared "#### Report N" details block --------------------------------------

def report_heading(index, report):
    """Return the Markdown lines for one report's details block.

    Used directly as the ``details_fn`` argument to ``build_summary_md()`` by
    all three parsers: a heading naming the error type, test, and pid,
    followed by the raw captured log text in a fenced block. This is the
    entire details block for every finding - a prior "call chain" table
    reformatting the same file/line/function information immediately above
    was removed as redundant (raw sanitizer output is already readable, and
    the summary table above already surfaces the one primary location).

    *report* only needs ``error_type``, ``test_name``, ``pid``, and ``raw``
    attributes, which AsanReport, UbsanReport, and TsanReport all provide.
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


# -- CLI helpers ---------------------------------------------------------------

def get_args(description):
    """Parse the standard four CLI arguments shared by all sanitizer parsers."""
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


def main_runner(args, collect_fn, resolve_fn, build_sarif_fn, build_summary_fn, tool_label):
    """Shared control flow for all sanitizer parsers.

    *build_sarif_fn* returns the SarifLog of the reports (see ``build_sarif_doc()``).

    Returns 1 when violations are found (non-zero exit signals GHA step
    failure), 0 when the report directory is absent or empty.
    """
    report_dir = Path(args.report_dir).resolve()
    source_root = Path(args.source_root).resolve()
    sarif_out = Path(args.sarif_out)
    summary_out = Path(args.summary_out)

    if not report_dir.is_dir():
        print(f"::warning::{tool_label} log directory not found: {report_dir}")
        build_sarif_fn([]).write(sarif_out)
        return 0

    reports = collect_fn(report_dir)
    resolve_fn(reports, source_root)
    print(f"Parsed {len(reports)} {tool_label} report(s) from {report_dir}")

    if not reports:
        print(f"No {tool_label} violations found.")

    build_sarif_fn(reports).write(sarif_out)
    summary_out.write_text(build_summary_fn(reports), encoding="utf-8")
    return 1 if reports else 0
