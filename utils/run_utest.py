#!/usr/bin/env python3
"""
  Copyright 2023-2024 Intel Corporation.
  Copyright 2025 Google LLC
  Copyright 2025-2026 Hewlett Packard Enterprise Development LP
  All rights reserved.

  SPDX-License-Identifier: BSD-2-Clause-Patent

  Test script for running all DAOS unit tests
"""
import argparse
import json
# pylint: disable=broad-except
import os
import re
import shutil
import subprocess  # nosec
import sys
import tempfile
import traceback

import yaml
from junit_xml import TestCase, TestSuite


def check_version():
    """Ensure python version is compatible"""
    if sys.version_info < (3, 6):
        print("Python version 3.6 or greater is required""")
        sys.exit(-1)


def _results_dir():
    """Return the directory to write JUnit/cmocka XML results into.

    When running inside the sanitizer container, CMOCKA_XML_FILE is set
    to '<mounted-dir>/cmocka-%g.xml'.  Deriving the directory from that
    env var ensures run_utest.py writes into the Docker-mounted volume
    (test-results/) rather than the source-tree-relative test_results/
    directory which is lost when the container exits.
    """
    cmocka_xml = os.environ.get('CMOCKA_XML_FILE')
    if cmocka_xml:
        return os.path.dirname(cmocka_xml)
    return 'test_results'


def write_xml_result(name, suite_junit):
    """Write an junit result"""
    results_dir = _results_dir()
    os.makedirs(results_dir, exist_ok=True)
    with open(os.path.join(results_dir, f"test_{name}.xml"), "w", encoding='UTF-8') as file:
        TestSuite.to_file(file, [suite_junit], prettyprint=True)


def junit_name(memcheck):
    """Get name of junit test"""
    typestr = "native"
    if memcheck:
        typestr = "memcheck"
    return f"run_utest.py.{typestr}"


def setup_junit(memcheck):
    """Setup single junit for whole suite"""
    name = junit_name(memcheck)
    test = TestCase("run_utest", name)
    suite = TestSuite(name, [test])
    return (suite, test)


class BaseResults():
    """Keep track of test results"""
    def __init__(self):
        """Initializes the values"""
        self.results = {"tests": 0, "errors": 0, "failures": 0, "fail_msg": "", "error_msg": ""}

    def has_failures(self):
        """Return true if there are test failures or errors"""
        return self.results["errors"] or self.results["failures"]

    def merge(self, other):
        """Merge results from other into self"""
        self.results["tests"] += other.results["tests"]
        self.results["errors"] += other.results["errors"]
        self.results["failures"] += other.results["failures"]
        if other.results["failures"]:
            self.results["fail_msg"] += other.results["fail_msg"]
        if other.results["error_msg"]:
            self.results["error_msg"] += other.results["error_msg"]

    def add_test(self):
        """Add a test stat"""
        self.results["tests"] += 1

    def add_failure(self, fail_str):
        """Add a failure stat"""
        self.results["failures"] += 1
        self.results["fail_msg"] += f"{fail_str}\n"

    def add_error(self, error_str):
        """Add an error stat"""
        self.results["errors"] += 1
        self.results["error_msg"] += f"{error_str}\n"


class Results(BaseResults):
    """Keep track of test results to produce final report"""
    def __init__(self, memcheck):
        """Class to keep track of results"""
        super().__init__()
        self.name = junit_name(memcheck)
        self.test = TestCase("run_utest", self.name)
        self.suite = TestSuite(self.name, [self.test])

    def create_junit(self):
        """Create the junit output"""
        if os.environ.get("CMOCKA_XML_FILE", None) is None:
            return
        if self.results["failures"]:
            self.test.add_failure_info(message=f"{self.results['failures']} of "
                                               + f"{self.results['tests']} failed",
                                       output=self.results["fail_msg"])
        if self.results["errors"]:
            self.test.add_error_info(message=f"{self.results['errors']} of "
                                             + f"{self.results['tests']} failed",
                                     output=self.results["error_msg"])
        write_xml_result(self.name, self.suite)

    def print_results(self):
        """Print the output"""
        print(f"Ran {self.results['tests']} tests, {self.results['failures']} tests failed, "
              + f"{self.results['errors']} tests had errors")
        if self.results["failures"]:
            print("FAILURES:")
            print(self.results["fail_msg"])
        if self.results["errors"]:
            print("ERRORS:")
            print(self.results["error_msg"])


class ValgrindHelper():
    """Helper class to setup xml command"""
    @staticmethod
    def get_xml_name(name):
        """Get the xml file name"""
        return f"unit-test-{name}.memcheck.xml"

    @staticmethod
    def get_supp(base):
        """Get suppression file"""
        return os.path.join(base, 'utils', 'test_memcheck.supp')

    @staticmethod
    def get_go_supp(base):
        """Get Go-runtime suppression file (shared with NLT)"""
        return os.path.join(base, 'src', 'cart', 'utils', 'memcheck-go.supp')

    @staticmethod
    def setup_cmd(base, cmd, name):
        """Return a new command using valgrind"""
        cmd_prefix = ["valgrind", "--leak-check=full", "--show-reachable=yes", "--num-callers=20",
                      "--error-limit=no", "--fair-sched=try",
                      f"--suppressions={ValgrindHelper.get_supp(base)}",
                      f"--suppressions={ValgrindHelper.get_go_supp(base)}",
                      "--gen-suppressions=all", "--error-exitcode=42", "--xml=yes",
                      f"--xml-file={ValgrindHelper.get_xml_name(name)}"]
        return cmd_prefix + cmd

    @staticmethod
    def set_memcheck_env(env):
        """Adjust the Go runtime for memcheck runs.

        Async preemption signals can write to goroutine stacks mid-instruction,
        producing spurious Memcheck:Addr/Cond reports that the valgrind tag
        alone does not eliminate.
        """
        godebug = env.get('GODEBUG')
        env['GODEBUG'] = f'{godebug},asyncpreemptoff=1' if godebug else 'asyncpreemptoff=1'
        # disable GC, as it wastes time and interacts poorly with valgrind
        env['GOGC'] = 'off'


def run_cmd(cmd, output_log=None, env=None):
    """Run a command, optionally capturing output to a log file."""
    if output_log:
        with open(output_log, "w", encoding="UTF-8") as output:
            print(f"RUNNING COMMAND {' '.join(cmd)}\n    Log: {output_log}")
            ret = subprocess.run(cmd, check=False, env=env, stdout=output,
                                 stderr=subprocess.STDOUT)
    else:
        print(f"RUNNING COMMAND {' '.join(cmd)}", flush=True)
        ret = subprocess.run(cmd, check=False, env=env)
    print(f'rc is {ret.returncode}')
    return ret.returncode


class TestSkipped(Exception):
    """Used to indicate a test is skipped"""


class SuiteSkipped(Exception):
    """Used to indicate a test is skipped"""


class SuiteConfigError(Exception):
    """Used to indicate a test is skipped"""


def change_ownership(fname, _arg):
    """For files created by sudo process, change the permissions and ownership"""
    if not os.path.isfile(fname):
        print(f"{fname} not a file")
        return
    uname = os.getlogin()
    print(f"chown {fname}")
    run_cmd(["sudo", "-E", "chgrp", uname, fname])
    run_cmd(["sudo", "-E", "chown", uname, fname])


def process_cmocka(fname, suite_name):
    """For files created by sudo process, change the permissions and ownership

    NOTE: the renamed target is UTEST_<suite_name>.<basename>, where basename
    is derived from cmocka's own CMOCKA_XML_FILE "%g" substitution (the cmocka
    group name passed to cmocka_run_group_tests_name()). Two tests within the
    SAME suite that use the same cmocka group name will collide on this target
    filename and silently overwrite each other's result -- group names only
    need to be unique within a suite, not repo-wide (cross-suite reuse is safe
    since the suite_name prefix disambiguates it).
    """
    dirname = os.path.dirname(fname)
    basename = os.path.basename(fname)

    if re.search("run_utest.py", basename):
        return
    if re.search("UTEST_", basename):
        return
    print(f"Processing cmocka {basename}")
    target = os.path.join(dirname, f"UTEST_{suite_name}.{basename}")
    suite = None
    with open(target, "w", encoding='UTF-8') as outfile:
        with open(fname, "r", encoding='UTF-8') as infile:
            for line in infile.readlines():
                line = line.strip()
                if suite is None:
                    match = re.search(r"testsuite.*name=\"(\w+)", line)
                    if match:
                        suite = match.group(1)
                else:
                    match = re.search("^(.*case )name(.*$)", line)
                    if match:
                        outfile.write(f"{match.group(1)}classname=\"UTEST_{suite_name}.{suite}\""
                                      + f" name{match.group(2)}\n")
                        continue
                    match = re.search("^(.*case classname=\")(.*$)", line)
                    if match:
                        outfile.write(f"{match.group(1)}UTEST_{suite_name}.{match.group(2)}\n")
                        continue
                outfile.write(f"{line}\n")
    os.unlink(fname)


def for_each_file(path, operate, arg, ext=None):
    """Find cmocka files, run some operation on each"""
    for file in os.listdir(path):
        full_path = os.path.join(path, file)
        if not os.path.isfile(full_path):
            continue
        if ext is None or ext == os.path.splitext(file)[-1]:
            operate(full_path, arg)


class AIO():
    """Handle AIO specific setup and teardown"""
    def __init__(self, mount, device=None):
        """Initialize an AIO device"""
        self.config_name = os.path.join(mount, "daos_nvme.conf")
        self.device = device
        self.current_info = {}
        self.fname = None
        self.ready = False

    def initialize(self):
        """Initialize global AIO information"""
        if self.ready:
            return
        if self.device is not None:
            self.fname = self.device
            print(f"Using aio device {self.fname}")
            return
        (_fd, self.fname) = tempfile.mkstemp(prefix="aio_", dir="/tmp")
        self.ready = True
        print(f"Using aio file {self.fname}")

    def create_config(self, name):
        """Create the AIO config file"""

        contents = f"""
{{
  "daos_data": {{
    "config": []
  }},
  "subsystems": [
    {{
      "subsystem": "bdev",
      "config": [
        {{
          "params": {{
            "bdev_io_pool_size": 65536,
            "bdev_io_cache_size": 256
          }},
          "method": "bdev_set_options"
        }},
        {{
          "params": {{
            "bdev_retry_count": 4,
            "timeout_us": 0,
            "nvme_adminq_poll_period_us": 100000,
            "action_on_timeout": "none",
            "nvme_ioq_poll_period_us": 0
          }},
          "method": "bdev_nvme_set_options"
        }},
        {{
          "params": {{
            "enable": false,
            "period_us": 0
          }},
          "method": "bdev_nvme_set_hotplug"
        }},
        {{
          "params": {{
            "block_size": 4096,
            "name": "{name}",
            "filename": "{self.fname}"
          }},
          "method": "bdev_aio_create"
        }}
      ]
    }}
  ]
}}
"""
        with open(self.config_name, "w", encoding='UTF-8') as config_file:
            config_file.write(contents)

    def prepare_test(self, name="AIO_1", min_size=4):
        """Prepare AIO for a test, min_size in GB. Erase 4K header if device exists (no truncate
        opt makes dd behavior consistent across device disks and files enabling unit tests to be
        run locally with /dev/vdb filt).
        """
        if self.device is None:
            run_cmd(["dd", "if=/dev/zero", f"of={self.fname}", "bs=1G", f"count={min_size}"])
        else:
            run_cmd(["sudo", "-E", "dd", "if=/dev/zero", f"of={self.fname}", "bs=4K", "count=1",
                     "conv=notrunc"])
        self.create_config(name)

    def finalize_test(self):
        """Finalize AIO for a test"""
        if self.device is None:
            os.unlink(self.fname)
        if os.path.exists(self.config_name):
            os.unlink(self.config_name)

    def finalize(self):
        """Finalize global AIO information"""
        if self.ready and self.device is None:
            if os.path.exists(self.fname):
                os.unlink(self.fname)
        if os.path.exists(self.config_name):
            os.unlink(self.config_name)


class Test():
    """Define a test"""

    test_num = 1

    def __init__(self, suite, config, path_info, args):
        """Initialize a test"""
        self.suite = suite
        self.cmd = self.subst(config["cmd"], config.get("replace_path", {}), path_info)
        self.env = os.environ.copy()
        self.last = []
        self._san_log_snapshot = None
        self._cmocka_xml_snapshot = None
        env_vars = config.get("env_vars", {})
        if env_vars:
            self.env.update(env_vars)
        self.warn_if_missing = config.get("warn_if_missing", None)
        self.aio = {"aio": config.get("aio", None),
                    "size": config.get("size", 4)}
        if self.filter(args.test_filter):
            print(f"Filtered test  {' '.join(self.cmd)}")
            raise TestSkipped()

        self.path_info = path_info
        name = '-'.join(self.cmd).replace(';', '-').replace('/', '-') + f"_{Test.test_num}"
        self.name = name.replace(' ', '-').replace('"', '')
        self.env["D_LOG_FILE"] = os.path.join(self.log_dir(), "daos.log")
        Test.test_num = Test.test_num + 1

        if self.needs_aio():
            self.env["VOS_BDEV_CLASS"] = "AIO"

        # If set, retain the HTTPS_PROXY for valgrind
        http_proxy = os.environ.get('HTTPS_PROXY')
        if http_proxy:
            self.env['HTTPS_PROXY'] = http_proxy
        no_proxy = os.environ.get('NO_PROXY')
        if no_proxy:
            self.env['NO_PROXY'] = no_proxy

    def log_dir(self):
        """Return the log directory"""
        return os.path.join(self.path_info["LOG_DIR"], self.name)

    def root_dir(self):
        """Return the log directory"""
        return self.path_info["DAOS_BASE"]

    def cmocka_dir(self):
        """Return the directory where cmocka XML result files are written"""
        cmocka_xml = os.environ.get('CMOCKA_XML_FILE')
        if cmocka_xml:
            return os.path.dirname(cmocka_xml)
        return os.path.join(self.root_dir(), "test_results")

    @staticmethod
    def subst(cmd, replacements, path_info):
        """Make any substitutions for variables in path_info"""
        if not replacements:
            return cmd

        new_cmd = []
        for entry in cmd:
            for key, value in replacements.items():
                try:
                    path = path_info[value]
                except KeyError as exception:
                    print(f"Invalid path_info key {value} in configuration")
                    raise exception
                entry = entry.replace(key, path)
            new_cmd.append(entry)

        return new_cmd

    def filter(self, test_filter):
        """Determine if the test should run"""
        if test_filter is None:
            return False

        if re.search(test_filter, ' '.join(self.cmd), re.IGNORECASE):
            return False

        return True

    def needs_aio(self):
        """Returns true if the test uses aio"""
        return self.aio["aio"] is not None

    def get_last(self):
        """Retrieve the last command run"""
        return self.last

    def setup(self, base, aio):
        """Setup the test"""
        fname = os.path.join(base, self.cmd[0])
        if not os.path.isfile(fname):
            if self.warn_if_missing:
                print(f"{fname} is not found\n{self.warn_if_missing}")
                return False
            raise FileNotFoundError(fname)
        if self.needs_aio():
            aio.prepare_test(self.aio["aio"], self.aio["size"])

        os.makedirs(self.log_dir(), exist_ok=True)
        for file in os.listdir():
            fname = os.path.join(self.log_dir(), file)
            if os.path.isfile(fname):
                print(f"Removing old log {fname}")
                os.unlink(fname)

        # Snapshot existing sanitizer log files so teardown can find new ones.
        self._san_log_snapshot = self._sanitizer_log_snapshot()
        # Snapshot existing cmocka XML files so teardown only relabels the
        # ones this test produces; the cmocka directory is shared across all
        # suites, and a previous suite's write_xml_result() output (also a
        # plain <suite>.xml file in that same directory) must not be
        # relabeled with this test's suite name.
        self._cmocka_xml_snapshot = self._cmocka_xml_files()

        return True

    def _cmocka_xml_files(self):
        """Return the set of .xml files currently in the shared cmocka directory."""
        cmocka_dir = self.cmocka_dir()
        if not os.path.isdir(cmocka_dir):
            return set()
        return {os.path.join(cmocka_dir, f)
                for f in os.listdir(cmocka_dir) if f.endswith(".xml")}

    @staticmethod
    def _sanitizer_log_dirs():
        """Return a dict mapping sanitizer env var name → global log directory.

        Each sanitizer runtime writes per-PID files to the directory given
        by log_path= in its OPTIONS env var. Extract those directories so we
        can copy newly created log files into the per-test log directory after
        each test run.
        """
        dirs = {}
        for var in ('ASAN_OPTIONS', 'UBSAN_OPTIONS', 'TSAN_OPTIONS'):
            val = os.environ.get(var, '')
            m = re.search(r'log_path=([^:]+)', val)
            if m:
                # log_path is a file prefix; the directory is its parent.
                dirs[var] = os.path.dirname(m.group(1))
        return dirs

    def _sanitizer_log_snapshot(self):
        """Return the set of existing sanitizer log files in all global dirs."""
        existing = set()
        for san_dir in self._sanitizer_log_dirs().values():
            if os.path.isdir(san_dir):
                for entry in os.listdir(san_dir):
                    existing.add(os.path.join(san_dir, entry))
        return existing

    def _copy_new_sanitizer_logs(self):
        """Copy sanitizer log files created during this test into its log dir.

        Sanitizer logs are written to the global sanitizer-logs/ directory
        where the detection scripts and parsers expect them.  This method
        additionally copies any log files that appeared AFTER the test started
        into the per-test log_dir so that the finding can be trivially
        correlated with the test that triggered it.

        For each new sanitizer log a companion ``<logfile>.testname`` file is
        written containing the test binary basename, so the sanitizer report
        parsers can attribute each finding to the command that triggered it.
        """
        binary_name = os.path.basename(self.cmd[0])
        dest_dir = self.log_dir()
        os.makedirs(dest_dir, exist_ok=True)
        for san_dir in self._sanitizer_log_dirs().values():
            if not os.path.isdir(san_dir):
                continue
            for entry in os.listdir(san_dir):
                full_path = os.path.join(san_dir, entry)
                if full_path not in self._san_log_snapshot and os.path.isfile(full_path):
                    try:
                        shutil.copy2(full_path, dest_dir)
                        with open(full_path + ".testname", "w",
                                  encoding="utf-8") as tf:
                            tf.write(binary_name)
                    except OSError as exc:
                        print(f"Warning: failed to copy sanitizer log {full_path}: {exc}")

    def run(self, base, memcheck, sudo):
        """Run the test"""
        cmd = [os.path.join(base, self.cmd[0])] + self.cmd[1:]
        if memcheck:
            ValgrindHelper.set_memcheck_env(self.env)
            if os.path.splitext(cmd[0])[-1] in [".sh", ".py"]:
                self.env.update({"USE_VALGRIND": "memcheck",
                                 "VALGRIND_SUPP": ValgrindHelper.get_supp(self.root_dir()),
                                 "VALGRIND_GO_SUPP": ValgrindHelper.get_go_supp(self.root_dir())})
            else:
                cmd = ValgrindHelper.setup_cmd(self.root_dir(), cmd, self.name)
        if sudo:
            new_cmd = ["sudo", "-E"]
            new_cmd.extend(cmd)
            cmd = new_cmd
        self.last = cmd

        self.env.update({"PMEMOBJ_CONF": "sds.at_create=0"})
        output_log = os.path.join(self.log_dir(), "output.log")
        return run_cmd(cmd, output_log=output_log, env=self.env)

    def teardown(self, suite_name, aio, sudo, gha_ctx=False):
        """Teardown the test"""
        if self.needs_aio():
            aio.finalize_test()
        if sudo:
            change_ownership(ValgrindHelper.get_xml_name(self.name), None)
            for_each_file(self.log_dir(), change_ownership, None)
            for_each_file(self.cmocka_dir(), change_ownership, None, ".xml")
        # Only process cmocka XML files that appeared since this test's setup()
        # snapshot (see _cmocka_xml_files()) to avoid relabeling a previous
        # suite's leftover write_xml_result() output with this suite's name.
        for fname in sorted(self._cmocka_xml_files() - self._cmocka_xml_snapshot):
            process_cmocka(fname, suite_name)
        self._copy_new_sanitizer_logs()
        self.remove_empty_files(self.log_dir(), gha_ctx)

    def remove_empty_files(self, log_dir, gha_ctx=False):
        """Remove empty log files, they are useless"""
        if not os.path.isdir(log_dir):
            return
        if not gha_ctx:
            print(f"Processing logs for {self.name}")
        for log in os.listdir(log_dir):
            fname = os.path.join(log_dir, log)
            if not os.path.isfile(fname):
                continue
            if os.path.getsize(fname) == 0:
                os.unlink(fname)
            print(f"   produced {fname}")


class Suite():
    """Define a suite"""
    def __init__(self, path_info, config, args):
        """Initialize a test suite"""
        self.name = config["name"]
        val = config.get("base", "DAOS_BASE")
        self.base = path_info.get(val, None)
        if self.base is None:
            print(f"{val} not found in path_info")
            raise SuiteConfigError()
        self.sudo = config.get("sudo", None)
        self.memcheck = config.get("memcheck", True)
        self.gha = config.get("gha", True)
        self.asan = config.get("asan", True)
        self.tsan = config.get("tsan", False)
        self.tests = []
        self.has_aio = False

        if self.skip(path_info, config, args):
            raise SuiteSkipped()

        for test in config["tests"]:
            try:
                real_test = Test(self, test, path_info, args)
            except TestSkipped:
                continue
            if real_test.needs_aio():
                self.has_aio = True
            self.tests.append(real_test)
        if not self.tests:
            print(f"Skipped  suite {self.name}, no tests matched filters")
            raise SuiteSkipped()

    def skip(self, path_info, config, args):
        """Check all of the conditions for skipping the suite"""
        required = config.get("required_src", [])

        for file in required:
            fname = os.path.join(path_info["DAOS_BASE"], file)
            if not os.path.isfile(fname):
                print(f"Skipped  suite {self.name}, not enabled on branch")
                return True

        if self.filter(args.suite_filter):
            print(f"Filtered suite {self.name}")
            return True

        if self.sudo:
            if args.sudo == 'no':
                print(f"Skipped  suite {self.name}, requires sudo")
                return True
        elif args.sudo == 'only':
            print(f"Skipped  suite {self.name}, doesn't require sudo")
            return True

        if args.memcheck and not self.memcheck:
            print(f"Skipped  suite {self.name}, valgrind not supported")
            raise SuiteSkipped()

        if args.gha and not self.gha:
            print(f"Skipped  suite {self.name}, running on GitHub Actions")
            raise SuiteSkipped()

        if (args.asan or args.ubsan) and not self.asan:
            print(f"Skipped  suite {self.name}, not supported under ASan/UBSan")
            raise SuiteSkipped()

        if args.tsan and not self.tsan:
            print(f"Skipped  suite {self.name}, not tagged for TSan")
            raise SuiteSkipped()

        return False

    def needs_aio(self):
        """The suite needs to use aio"""
        return self.has_aio

    def filter(self, suite_filter):
        """Determine if suite should run"""
        if suite_filter is None:
            return False

        if re.search(suite_filter, self.name, re.IGNORECASE):
            return False

        return True

    def run_suite(self, args, aio):
        """Run the test suite"""
        gha_ctx = args.gha
        if gha_ctx:
            print(f"::group:: {self.name}")
        else:
            print(f"\nRunning suite {self.name}")
        results = BaseResults()
        cases = []

        if self.needs_aio() and aio is not None:
            aio.initialize()
        for test in self.tests:
            run_test = True
            ret = 0
            case = TestCase(' '.join(test.cmd), classname=self.name)
            try:
                if not test.setup(self.base, aio):
                    continue
            except Exception:
                err = traceback.format_exc()
                results.add_error(err)
                case.add_error_info(err)
                run_test = False
            results.add_test()
            if run_test:
                try:
                    ret = test.run(self.base, args.memcheck, self.sudo)
                    if ret != 0:
                        failure_msg = (f"{' '.join(test.get_last())} failed: ret={ret} "
                                       + f"logs={test.log_dir()}")
                        results.add_failure(failure_msg)
                        case.add_failure_info(failure_msg)
                except Exception:
                    err = traceback.format_exc()
                    results.add_error(err)
                    case.add_error_info(err)
                    ret = 1  # prevent reporting errors on teardown too
            try:
                test.teardown(self.name, aio, self.sudo, gha_ctx)
            except Exception:
                if not run_test or ret != 0:
                    pass
                results.add_error(f"{traceback.format_exc()}")
            cases.append(case)

        if self.needs_aio() and aio is not None:
            aio.finalize()
        if gha_ctx:
            print("::endgroup::")
            # Write one TestCase per test so publish-test-results shows accurate counts.
            # Only in GHA context: in Jenkins the per-suite files land in the same
            # directory as cmocka output and get renamed/corrupted by process_cmocka,
            # creating spurious UTEST_*.xml files that cause the JUnit plugin to mark
            # the build UNSTABLE.
            write_xml_result(self.name, TestSuite(self.name, cases))
        return results


def run_suites(args, suites, results, aio):
    """Run a set of suites"""
    for suite in suites:
        results.merge(suite.run_suite(args, aio))


def move_codecov(base):
    """Move any code coverage results"""
    try:
        target = "/tmp/test.cov"
        if os.path.isfile(target):
            os.unlink(target)
        src = os.path.join(base, "test.cov")
        if os.path.isfile(src):
            print(f"Moving {src} to {target}")
            shutil.move(src, target)
    except Exception:
        print("Exception trying to copy test.cov")
        traceback.print_exc()


def get_args():
    """Parse the arguments"""
    parser = argparse.ArgumentParser(description='Run DAOS unit tests')
    parser.add_argument('--memcheck', action='store_true', help='Run tests with Valgrind memcheck')
    parser.add_argument('--gha', action='store_true', help='Run tests tagged for GitHub Actions')
    parser.add_argument('--asan', action='store_true',
                        help='Run tests under ASan (skip suites with asan: False)')
    parser.add_argument('--ubsan', action='store_true',
                        help='Run tests under UBSan (same suite exclusion as --asan)')
    parser.add_argument('--tsan', action='store_true',
                        help='Run only tests tagged tsan: True for ThreadSanitizer')
    parser.add_argument('--test-filter', '--test_filter', default=None,
                        help='Regular expression to select tests to run')
    parser.add_argument('--suite-filter', '--suite_filter', default=None,
                        help='Regular expression to select suites to run')
    parser.add_argument('--no-fail-on-error', action='store_true',
                        help='Disable non-zero return code on failure')
    parser.add_argument('--sudo', choices=['yes', 'only', 'no'], default='yes',
                        help='How to handle tests requiring sudo')
    parser.add_argument('--bdev', default=None,
                        help="Device to use for AIO, will create file by default")
    parser.add_argument('--log_dir', default="/tmp/daos_utest",
                        help="Path to store test logs")
    parser.add_argument('--list', action='store_true',
                        help='List the suites/tests that would run (honoring all the '
                             'above selection/filter options) without running them, '
                             'then exit')
    return parser.parse_args()


def get_path_info(args):
    """Retrieve the build variables"""
    script_dir = os.path.dirname(os.path.realpath(__file__))
    daos_base = os.path.realpath(os.path.join(script_dir, '..'))
    build_vars_file = os.path.join(daos_base, '.build_vars.json')
    path_info = {"DAOS_BASE": daos_base,
                 "UTEST_YAML": os.path.join(daos_base, "utils", "utest.yaml"),
                 "MOUNT_DIR": "/mnt/daos",
                 "LOG_DIR": args.log_dir}
    try:
        with open(build_vars_file, "r", encoding="UTF-8") as vars_file:
            build_vars = json.load(vars_file)
        path_info.update(build_vars)
    except ValueError as error:
        print(f"Could not load json build info {build_vars_file}, have you built DAOS")
        print(f"{error}")
        sys.exit(-1)

    return path_info


def main():
    """Run the the core tests"""
    args = get_args()
    path_info = get_path_info(args)

    os.makedirs(os.path.join(path_info["DAOS_BASE"], "test_results"), exist_ok=True)

    aio = None

    if args.sudo in ['yes', 'only']:
        aio = AIO(path_info["MOUNT_DIR"], args.bdev)

    suites = []
    with open(path_info["UTEST_YAML"], "r", encoding="UTF-8") as file:
        all_suites = yaml.safe_load(file)

    is_gha_ctx = args.gha
    if is_gha_ctx:
        print("::group:: Preamble", flush=True)

    for suite_yaml in all_suites:
        try:
            real_suite = Suite(path_info, suite_yaml, args)
        except SuiteSkipped:
            continue
        except SuiteConfigError as exception:
            print(f"Error processing {path_info['UTEST_YAML']} {exception}")
            raise exception
        except (KeyError, ValueError) as exception:
            print(f"Error processing {path_info['UTEST_YAML']}")
            raise exception
        suites.append(real_suite)
    if is_gha_ctx:
        print("::endgroup::")

    if args.list:
        # Pure listing mode: suites/tests above already reflect every
        # selection/skip/filter rule a real run would apply (--gha, --asan,
        # --ubsan, --tsan, --sudo, --suite-filter, --test-filter), so this
        # can't drift out of sync with what actually executes. No suite is
        # run and no side effects (AIO init, log dirs, etc.) occur.
        for suite in suites:
            print(f"{suite.name}:")
            for test in suite.tests:
                print(f"  {' '.join(test.cmd)}")
        return

    results = Results(args.memcheck)

    run_suites(args, suites, results, aio=aio)

    results.print_results()

    results.create_junit()

    move_codecov(path_info["DAOS_BASE"])

    if args.no_fail_on_error:
        return

    if results.has_failures():
        sys.exit(-1)


if __name__ == '__main__':
    check_version()
    main()
