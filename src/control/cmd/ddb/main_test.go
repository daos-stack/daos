//
// (C) Copyright 2026 Hewlett Packard Enterprise Development LP
//
// SPDX-License-Identifier: BSD-2-Clause-Patent
//

//go:build test_stubs

package main

import (
	"fmt"
	"os"
	"path/filepath"
	"slices"
	"strings"
	"testing"

	"github.com/daos-stack/daos/src/control/common/test"
	"github.com/daos-stack/daos/src/control/logging"
	"github.com/daos-stack/daos/src/control/server/engine"
)

func TestDdb_parseOpts(t *testing.T) {
	for name, tc := range map[string]struct {
		args      []string
		checkFunc func(opts *cliOptions) error
		expStdout []string
		expErr    error
	}{
		"General help message": {
			args: []string{"--help"},
			expStdout: []string{
				"Usage:\n  ddb [OPTIONS] [ddb_command] [ddb_command_args...]\n",
				"VOS Paths:\n",
				"Available Commands:\n",
			},
			expErr: errHelpRequested,
		},
		"General help message with opt": {
			args: []string{"-w", "--help"},
			expStdout: []string{
				"Usage:\n  ddb [OPTIONS] [ddb_command] [ddb_command_args...]\n",
				"VOS Paths:\n",
				"Available Commands:\n",
			},
			expErr: errHelpRequested,
		},
		"General help message lists the wal option": {
			args:      []string{"--help"},
			expStdout: []string{"      --wal "},
			expErr:    errHelpRequested,
		},
		"Unknown commands with help": {
			// With PassAfterNonOption, --help that appears after the subcommand name is no longer
			// processed by go-flags. It lands in RunCmdArgs and is forwarded to grumble, which
			// handles it (and returns an unknown-command error for "foo"). The full flow is
			// exercised in TestDdb_runDdb.
			args: []string{"foo", "--help"},
			checkFunc: func(opts *cliOptions) error {
				if opts.Args.RunCmd != "foo" {
					return fmt.Errorf("expected RunCmd to be 'foo', got %q", opts.Args.RunCmd)
				}
				if len(opts.Args.RunCmdArgs) == 0 || opts.Args.RunCmdArgs[0] != "--help" {
					return fmt.Errorf("expected RunCmdArgs[0] to be '--help', got %v", opts.Args.RunCmdArgs)
				}
				return nil
			},
		},
		"Unknown commands with help and opt": {
			// Same as above: -w is consumed globally (it appears before the subcommand),
			// while --help after "foo" goes into RunCmdArgs.
			args: []string{"-w", "foo", "--help"},
			checkFunc: func(opts *cliOptions) error {
				if !opts.WriteMode {
					return fmt.Errorf("expected WriteMode to be true")
				}
				if opts.Args.RunCmd != "foo" {
					return fmt.Errorf("expected RunCmd to be 'foo', got %q", opts.Args.RunCmd)
				}
				if len(opts.Args.RunCmdArgs) == 0 || opts.Args.RunCmdArgs[0] != "--help" {
					return fmt.Errorf("expected RunCmdArgs[0] to be '--help', got %v", opts.Args.RunCmdArgs)
				}
				return nil
			},
		},
		"Default option values": {
			args: []string{"ls", "-d", "-r"},
			checkFunc: func(opts *cliOptions) error {
				if opts.Debug != "" {
					return fmt.Errorf("expected Debug to be empty, got %q", opts.Debug)
				}
				if opts.WriteMode {
					return fmt.Errorf("expected WriteMode to be false")
				}
				if opts.CmdFile != "" {
					return fmt.Errorf("expected CmdFile to be empty")
				}
				if opts.SysdbPath != "" {
					return fmt.Errorf("expected SysdbPath to be empty")
				}
				if opts.VosPath != "" {
					return fmt.Errorf("expected VosPath to be empty")
				}
				if opts.Wal {
					return fmt.Errorf("expected Wal to be false")
				}
				if opts.Args.RunCmd != "ls" {
					return fmt.Errorf("expected RunCmd to be 'ls', got %q", opts.Args.RunCmd)
				}
				if opts.Args.RunCmdArgs[0] != "-d" {
					return fmt.Errorf("expected first RunCmdArgs to be '-d', got %q", opts.Args.RunCmdArgs[0])
				}
				if opts.Args.RunCmdArgs[1] != "-r" {
					return fmt.Errorf("expected second RunCmdArgs to be '-r', got %q", opts.Args.RunCmdArgs[1])
				}
				return nil
			},
		},
		"Short miss vos path error": {
			args:   []string{"-p", "/foo", "ls"},
			expErr: ddbTestErr(vosPathMissErr),
		},
		"Long miss vos path error": {
			args:   []string{"--db_path=/bar", "ls"},
			expErr: ddbTestErr(vosPathMissErr),
		},
		"Short cmd args error": {
			args:   []string{"-f", "/foo/bar.cmd", "ls"},
			expErr: ddbTestErr(runCmdArgsErr),
		},
		"Long cmd args error": {
			args:   []string{"--cmd_file=/foo/bar.cmd", "ls"},
			expErr: ddbTestErr(runCmdArgsErr),
		},
		"Short vos path miss error": {
			args:   []string{"-p", "/foo"},
			expErr: ddbTestErr(vosPathMissErr),
		},
		"Long vos path miss error": {
			args:   []string{"--db_path=/foo"},
			expErr: ddbTestErr(vosPathMissErr),
		},
		"Wal option without vos path": {
			args:   []string{"--wal"},
			expErr: ddbTestErr(walVosPathMissErr),
		},
		"Wal option with db path but without vos path": {
			// The check of the sys db path comes first.
			args:   []string{"--wal", "--db_path=/bar"},
			expErr: ddbTestErr(vosPathMissErr),
		},
		"Wal option with vos path and db path": {
			args: []string{"--wal", "-s", "/foo/vos-0", "-p", "/bar"},
			checkFunc: func(opts *cliOptions) error {
				if !opts.Wal {
					return fmt.Errorf("expected Wal to be true")
				}
				if opts.VosPath != "/foo/vos-0" {
					return fmt.Errorf("expected VosPath to be '/foo/vos-0', got %q", opts.VosPath)
				}
				if opts.SysdbPath != "/bar" {
					return fmt.Errorf("expected SysdbPath to be '/bar', got %q", opts.SysdbPath)
				}
				return nil
			},
		},
		"Wal option with vos path and command file": {
			args: []string{"--wal", "--vos_path=/foo/vos-0", "--cmd_file=/foo/bar.cmd"},
			checkFunc: func(opts *cliOptions) error {
				if !opts.Wal {
					return fmt.Errorf("expected Wal to be true")
				}
				if opts.CmdFile != "/foo/bar.cmd" {
					return fmt.Errorf("expected CmdFile to be '/foo/bar.cmd', got %q", opts.CmdFile)
				}
				return nil
			},
		},
		// PassAfterNonOption: --wal that appears AFTER the subcommand name is not the
		// top-level option. It lands in RunCmdArgs and the pool is pre-opened as usual.
		"Wal option after subcommand not consumed globally": {
			args: []string{"-s", "/foo/vos-0", "ls", "--wal"},
			checkFunc: func(opts *cliOptions) error {
				if opts.Wal {
					return fmt.Errorf("Wal should be false (PassAfterNonOption)")
				}
				if len(opts.Args.RunCmdArgs) != 1 || opts.Args.RunCmdArgs[0] != "--wal" {
					return fmt.Errorf("expected RunCmdArgs [--wal], got %v", opts.Args.RunCmdArgs)
				}
				return nil
			},
		},
		"Long debug option": {
			args: []string{"--debug=DEBUG", "ls"},
			checkFunc: func(opts *cliOptions) error {
				if opts.Debug != "DEBUG" {
					return fmt.Errorf("expected Debug to be 'DEBUG', got %q", opts.Debug)
				}
				return nil
			},
		},
		"Short write option": {
			args: []string{"-w", "ls"},
			checkFunc: func(opts *cliOptions) error {
				if !opts.WriteMode {
					return fmt.Errorf("expected WriteMode to be true")
				}
				return nil
			},
		},
		"Long write option": {
			args: []string{"--write_mode", "ls"},
			checkFunc: func(opts *cliOptions) error {
				if !opts.WriteMode {
					return fmt.Errorf("expected WriteMode to be true")
				}
				return nil
			},
		},
		"Short vos path option": {
			args: []string{"-s", "/foo/vos-0", "ls"},
			checkFunc: func(opts *cliOptions) error {
				if opts.VosPath != "/foo/vos-0" {
					return fmt.Errorf("expected VosPath to be '/foo/vos-0', got %q", opts.VosPath)
				}
				return nil
			},
		},
		"Long vos path option": {
			args: []string{"--vos_path=/foo/vos-0", "ls"},
			checkFunc: func(opts *cliOptions) error {
				if opts.VosPath != "/foo/vos-0" {
					return fmt.Errorf("expected VosPath to be '/foo/vos-0', got %q", opts.VosPath)
				}
				return nil
			},
		},
		"Short db path option": {
			args: []string{"-s", "/foo/vos-0", "-p", "/bar", "ls"},
			checkFunc: func(opts *cliOptions) error {
				if opts.VosPath != "/foo/vos-0" {
					return fmt.Errorf("expected VosPath to be '/foo/vos-0', got %q", opts.VosPath)
				}
				if opts.SysdbPath != "/bar" {
					return fmt.Errorf("expected SysdbPath to be '/bar', got %q", opts.SysdbPath)
				}
				return nil
			},
		},
		"Long db path option": {
			args: []string{"--vos_path=/foo/vos-0", "--db_path=/bar", "ls"},
			checkFunc: func(opts *cliOptions) error {
				if opts.VosPath != "/foo/vos-0" {
					return fmt.Errorf("expected VosPath to be '/foo/vos-0', got %q", opts.VosPath)
				}
				if opts.SysdbPath != "/bar" {
					return fmt.Errorf("expected SysdbPath to be '/bar', got %q", opts.SysdbPath)
				}
				return nil
			},
		},
		"Short version option": {
			args: []string{"-v"},
			checkFunc: func(opts *cliOptions) error {
				if !opts.Version {
					return fmt.Errorf("expected Version to be true")
				}
				return nil
			},
		},
		"Long version option": {
			args: []string{"--version"},
			checkFunc: func(opts *cliOptions) error {
				if !opts.Version {
					return fmt.Errorf("expected Version to be true")
				}
				return nil
			},
		},
		// PassAfterNonOption regression: a known global flag (--db_path) that appears AFTER
		// the subcommand name must NOT be consumed by go-flags.  It should land in RunCmdArgs
		// so grumble can process it as a command-level flag.
		"cmd-level --db_path after subcommand not consumed globally": {
			args: []string{"rm_pool", "--db_path", "/sysdb", "/mnt/pool/rdb-pool"},
			checkFunc: func(opts *cliOptions) error {
				if opts.SysdbPath != "" {
					return fmt.Errorf("SysdbPath should be empty (PassAfterNonOption), got %q", opts.SysdbPath)
				}
				if opts.Args.RunCmd != "rm_pool" {
					return fmt.Errorf("expected RunCmd to be 'rm_pool', got %q", opts.Args.RunCmd)
				}
				want := []string{"--db_path", "/sysdb", "/mnt/pool/rdb-pool"}
				if len(opts.Args.RunCmdArgs) != len(want) {
					return fmt.Errorf("expected RunCmdArgs %v, got %v", want, opts.Args.RunCmdArgs)
				}
				for i, w := range want {
					if opts.Args.RunCmdArgs[i] != w {
						return fmt.Errorf("RunCmdArgs[%d]: want %q, got %q", i, w, opts.Args.RunCmdArgs[i])
					}
				}
				return nil
			},
		},
		// PassAfterNonOption does not affect flags that appear BEFORE the subcommand: those
		// are still consumed globally, so the existing vosPathMissErr validation still fires.
		"global --db_path before subcommand still consumed and validation fires": {
			args:   []string{"--db_path=/sysdb", "rm_pool", "/mnt/pool/rdb-pool"},
			expErr: ddbTestErr(vosPathMissErr),
		},
	} {
		t.Run(name, func(t *testing.T) {
			ctx := newTestContext(t)

			opts, stdout, err := runCmdToStdout(ctx, tc.args)
			test.CmpErr(t, tc.expErr, err)

			for _, msg := range tc.expStdout {
				test.AssertTrue(t, strings.Contains(stdout, msg),
					fmt.Sprintf("expected stdout to contain %q: got\n%s", msg, stdout))
			}

			if tc.expErr != nil {
				return
			}

			if tc.checkFunc != nil {
				if err := tc.checkFunc(&opts); err != nil {
					t.Fatal(err)
				}
			}
		})
	}
}

// openFnChecking returns a ddb_run_open_Fn stub that verifies the vos path and
// sysdb path arguments passed to the open call. called is set to true when the
// stub is invoked, allowing the caller to assert that open was called.
func openFnChecking(t *testing.T, wantPath, wantDbPath string, called *bool) func(string, string, bool) error {
	return func(path, dbPath string, _ bool) error {
		*called = true
		test.CmpAny(t, "vos path", wantPath, path)
		test.CmpAny(t, "sysdb path", wantDbPath, dbPath)
		return nil
	}
}

// openFnCheckingWriteMode returns a ddb_run_open_Fn stub that verifies the
// write_mode argument passed to the open call. called is set to true when the
// stub is invoked, allowing the caller to assert that open was called.
func openFnCheckingWriteMode(t *testing.T, wantWriteMode bool, called *bool) func(string, string, bool) error {
	return func(_ string, _ string, writeMode bool) error {
		*called = true
		test.CmpAny(t, "write_mode", wantWriteMode, writeMode)
		return nil
	}
}

// closeFnChecking returns a ddb_run_close_Fn stub. called is set to true
// when the stub is invoked, allowing the caller to assert that close was
// called.
func closeFnChecking(called *bool) func() error {
	return func() error {
		*called = true
		return nil
	}
}

// openFnFailing is a ddb_run_open_Fn stub that always returns an error,
// used to verify that open failures are propagated correctly.
func openFnFailing(_ string, _ string, _ bool) error {
	return fmt.Errorf("simulated open failure")
}

// failOnPoolOpen installs a ddb_run_open_Fn stub that fails the test: with --wal, the top-level
// --vos_path/--db_path must never open a pool.
func failOnPoolOpen(t *testing.T) {
	ddb_run_open_Fn = func(path, _ string, _ bool) error {
		t.Errorf("unexpected open of the pool %q", path)
		return nil
	}
}

// failOnAnyOpen also installs a ddb_run_wal_open_Fn stub that fails the test: used to verify
// that a rejected command line opens neither a pool nor a WAL session.
func failOnAnyOpen(t *testing.T) {
	failOnPoolOpen(t)
	ddb_run_wal_open_Fn = func(path, _ string, _ bool) error {
		t.Errorf("unexpected open of the WAL of %q", path)
		return nil
	}
}

// TestRun covers the non-interactive command-line execution paths of runDdb().
// Interactive mode is intentionally not tested: it delegates entirely to
// grumble's app.Run(), which requires a real terminal and is hard to automate.
func TestDdb_runDdb(t *testing.T) {
	for name, tc := range map[string]struct {
		args      []string
		setup     func(*testing.T)
		expStdout []string
		expErr    error
	}{
		"Version output": {
			args:      []string{"-v"},
			expStdout: []string{"ddb version"},
		},
		"Long version output": {
			args:      []string{"--version"},
			expStdout: []string{"ddb version"},
		},
		"Unknown command": {
			args:   []string{"foo"},
			expErr: errUnknownCmd,
		},
		"Unknown command with write option": {
			args:   []string{"-w", "foo"},
			expErr: errUnknownCmd,
		},
		"Open called with short vos path and db path": {
			args: []string{"-s", "/foo/vos-0", "-p", "/bar", "ls"},
			setup: func(t *testing.T) {
				var called bool
				ddb_run_open_Fn = openFnChecking(t, "/foo/vos-0", "/bar", &called)
				t.Cleanup(func() { test.AssertTrue(t, called, "open was not called") })
			},
		},
		"Open called with long vos path and db path": {
			args: []string{"--vos_path=/foo/vos-0", "--db_path=/bar", "ls"},
			setup: func(t *testing.T) {
				var called bool
				ddb_run_open_Fn = openFnChecking(t, "/foo/vos-0", "/bar", &called)
				t.Cleanup(func() { test.AssertTrue(t, called, "open was not called") })
			},
		},
		"Open called with write mode": {
			args: []string{"-w", "-s", "/foo/vos-0", "ls"},
			setup: func(t *testing.T) {
				var called bool
				ddb_run_open_Fn = openFnCheckingWriteMode(t, true, &called)
				t.Cleanup(func() { test.AssertTrue(t, called, "open was not called") })
			},
		},
		"Reject top-level flags for feature (pool-lifecycle command)": {
			args:   []string{"-s", "/foo/vos-0", "feature", "--show"},
			expErr: ddbTestErr(`"feature" manages its own pool lifecycle`),
		},
		"Reject top-level flags for open (pool-lifecycle command)": {
			args:   []string{"-s", "/foo/vos-0", "open", "/foo/vos-0"},
			expErr: ddbTestErr(`"open" manages its own pool lifecycle`),
		},
		"Reject top-level flags for smd_sync (pool-lifecycle command)": {
			args:   []string{"-s", "/foo/vos-0", "smd_sync"},
			expErr: ddbTestErr(`"smd_sync" manages its own pool lifecycle`),
		},
		"Reject top-level vos_path and db_path for rm_pool (pool-lifecycle command)": {
			args:   []string{"-s", "/foo/vos-0", "-p", "/sysdb", "rm_pool", "/mnt/rdb-pool"},
			expErr: ddbTestErr(`"rm_pool" manages its own pool lifecycle`),
		},
		"Reject top-level flags for close (pool-lifecycle command)": {
			args:   []string{"-s", "/foo/vos-0", "close"},
			expErr: ddbTestErr(`"close" manages its own pool lifecycle`),
		},
		"Reject top-level flags for prov_mem (pool-lifecycle command)": {
			args:   []string{"-s", "/foo/vos-0", "prov_mem", "-p", "/db", "/mnt"},
			expErr: ddbTestErr(`"prov_mem" manages its own pool lifecycle`),
		},
		"Reject top-level flags for dev_list (pool-lifecycle command)": {
			args:   []string{"-s", "/foo/vos-0", "dev_list", "-p", "/db"},
			expErr: ddbTestErr(`"dev_list" manages its own pool lifecycle`),
		},
		"Reject top-level flags for dev_replace (pool-lifecycle command)": {
			args:   []string{"-s", "/foo/vos-0", "dev_replace", "-p", "/db", "old-uuid", "new-uuid"},
			expErr: ddbTestErr(`"dev_replace" manages its own pool lifecycle`),
		},
		"Reject top-level flags for wal_open (WAL-lifecycle command)": {
			args:   []string{"-s", "/foo/vos-0", "wal_open", "-p", "/db", "/foo/vos-0"},
			expErr: ddbTestErr(`"wal_open" manages its own WAL session`),
		},
		"Reject top-level flags for wal_close (WAL-lifecycle command)": {
			args:   []string{"-s", "/foo/vos-0", "wal_close"},
			expErr: ddbTestErr(`"wal_close" manages its own WAL session`),
		},
		"Reject --wal without vos path": {
			args:   []string{"--wal"},
			setup:  failOnAnyOpen,
			expErr: ddbTestErr(walVosPathMissErr),
		},
		"Reject --wal for ls (pool-content command)": {
			args:   []string{"--wal", "-s", "/foo/vos-0", "ls"},
			setup:  failOnAnyOpen,
			expErr: ddbTestErr(`"ls" is not a WAL-content command`),
		},
		"Reject --wal for open (pool-lifecycle command)": {
			args:   []string{"--wal", "-s", "/foo/vos-0", "open", "/foo/vos-0"},
			setup:  failOnAnyOpen,
			expErr: ddbTestErr(`"open" is not a WAL-content command`),
		},
		"Reject --wal for wal_open (WAL-lifecycle command)": {
			args:   []string{"--wal", "-s", "/foo/vos-0", "wal_open", "-p", "/db", "/foo/vos-0"},
			setup:  failOnAnyOpen,
			expErr: ddbTestErr(`"wal_open" is not a WAL-content command`),
		},
		"Reject --wal for wal_close (WAL-lifecycle command)": {
			args:   []string{"--wal", "-s", "/foo/vos-0", "wal_close"},
			setup:  failOnAnyOpen,
			expErr: ddbTestErr(`"wal_close" is not a WAL-content command`),
		},
		"Reject --wal for an unknown command": {
			args:   []string{"--wal", "-s", "/foo/vos-0", "foo"},
			setup:  failOnAnyOpen,
			expErr: ddbTestErr(`"foo" is not a WAL-content command`),
		},
		"Init failure": {
			args:   []string{"ls"},
			expErr: ddbTestErr(ctxInitErr),
			setup: func(t *testing.T) {
				ddb_init_RC = -1 // non-zero triggers DER_UNKNOWN
			},
		},
		"Open failure": {
			args:   []string{"-s", "/foo/vos-0", "ls"},
			expErr: ddbTestErr("Error opening VOS path"),
			setup: func(t *testing.T) {
				ddb_run_open_Fn = openFnFailing
			},
		},
	} {
		t.Run(name, func(t *testing.T) {
			ctx := newTestContext(t)
			if tc.setup != nil {
				tc.setup(t)
			}
			stdout, err := captureStdout(func() error {
				return runDdb(ctx, tc.args)
			})
			test.CmpErr(t, tc.expErr, err)
			if tc.expErr == nil {
				test.AssertStringContains(t, stdout, tc.expStdout...)
			}
		})
	}
}

// TestRunCommandFile covers command-file execution paths of runDdb().
// It exercises the same behavior as TestRun for cases where command-file
// mode produces the same result as command-line mode.
func TestDdb_runDdbCommandFile(t *testing.T) {
	for name, tc := range map[string]struct {
		flags     []string // CLI flags (before --cmd_file)
		cmdLine   string   // line written to the temporary command file
		setup     func(*testing.T)
		expStdout []string
		expErr    error
	}{
		"Unknown command": {
			cmdLine: "foo",
			expErr:  errUnknownCmd,
		},
		"Unknown command with write option": {
			flags:   []string{"-w"},
			cmdLine: "foo",
			expErr:  errUnknownCmd,
		},
		"Open called with short vos path and db path": {
			flags:   []string{"-s", "/foo/vos-0", "-p", "/bar"},
			cmdLine: "ls",
			setup: func(t *testing.T) {
				var called bool
				ddb_run_open_Fn = openFnChecking(t, "/foo/vos-0", "/bar", &called)
				t.Cleanup(func() { test.AssertTrue(t, called, "open was not called") })
			},
		},
		"Open called with long vos path and db path": {
			flags:   []string{"--vos_path=/foo/vos-0", "--db_path=/bar"},
			cmdLine: "ls",
			setup: func(t *testing.T) {
				var called bool
				ddb_run_open_Fn = openFnChecking(t, "/foo/vos-0", "/bar", &called)
				t.Cleanup(func() { test.AssertTrue(t, called, "open was not called") })
			},
		},
		"Open called with write mode": {
			flags:   []string{"-w", "-s", "/foo/vos-0"},
			cmdLine: "ls",
			setup: func(t *testing.T) {
				var called bool
				ddb_run_open_Fn = openFnCheckingWriteMode(t, true, &called)
				t.Cleanup(func() { test.AssertTrue(t, called, "open was not called") })
			},
		},
		"Top-level flags accepted in -f mode even for a bare pool-lifecycle command": {
			flags:   []string{"-s", "/foo/vos-0", "-p", "/bar"},
			cmdLine: "close",
			setup: func(t *testing.T) {
				var openCalled, closeCalled bool
				ddb_run_open_Fn = openFnChecking(t, "/foo/vos-0", "/bar", &openCalled)
				ddb_run_close_Fn = closeFnChecking(&closeCalled)
				t.Cleanup(func() {
					test.AssertTrue(t, openCalled, "open was not called")
					test.AssertTrue(t, closeCalled, "close was not called")
				})
			},
		},
		"WAL session pre-opened with wal, short vos path and db path": {
			flags:   []string{"--wal", "-s", "/foo/vos-0", "-p", "/bar"},
			cmdLine: "wal_close",
			setup: func(t *testing.T) {
				var openCalled, closeCalled bool
				failOnPoolOpen(t)
				ddb_run_wal_open_Fn = openFnChecking(t, "/foo/vos-0", "/bar", &openCalled)
				ddb_run_wal_close_Fn = closeFnChecking(&closeCalled)
				t.Cleanup(func() {
					test.AssertTrue(t, openCalled, "wal_open was not called")
					test.AssertTrue(t, closeCalled, "wal_close was not called")
				})
			},
		},
		"WAL session pre-opened with wal, long vos path and db path": {
			flags:   []string{"--wal", "--vos_path=/foo/vos-0", "--db_path=/bar"},
			cmdLine: "# no command",
			setup: func(t *testing.T) {
				var called bool
				failOnPoolOpen(t)
				ddb_run_wal_open_Fn = openFnChecking(t, "/foo/vos-0", "/bar", &called)
				t.Cleanup(func() { test.AssertTrue(t, called, "wal_open was not called") })
			},
		},
		"WAL session pre-opened with wal in read-only mode": {
			flags:   []string{"--wal", "-s", "/foo/vos-0"},
			cmdLine: "# no command",
			setup: func(t *testing.T) {
				var called bool
				failOnPoolOpen(t)
				ddb_run_wal_open_Fn = openFnCheckingWriteMode(t, false, &called)
				t.Cleanup(func() { test.AssertTrue(t, called, "wal_open was not called") })
			},
		},
		"WAL session pre-opened with wal in write mode": {
			flags:   []string{"-w", "--wal", "-s", "/foo/vos-0"},
			cmdLine: "# no command",
			setup: func(t *testing.T) {
				var called bool
				failOnPoolOpen(t)
				ddb_run_wal_open_Fn = openFnCheckingWriteMode(t, true, &called)
				t.Cleanup(func() { test.AssertTrue(t, called, "wal_open was not called") })
			},
		},
		"WAL session pre-open failure": {
			flags:   []string{"--wal", "-s", "/foo/vos-0"},
			cmdLine: "wal_close",
			expErr:  ddbTestErr("Error opening the WAL of VOS path '/foo/vos-0'"),
			setup: func(t *testing.T) {
				failOnPoolOpen(t)
				ddb_run_wal_open_Fn = openFnFailing
				ddb_run_wal_close_Fn = func() error {
					t.Error("unexpected run of a command after a failed pre-open")
					return nil
				}
			},
		},
	} {
		t.Run(name, func(t *testing.T) {
			tmpDir := t.TempDir()
			cmdFile := filepath.Join(tmpDir, "cmds.txt")
			if err := os.WriteFile(cmdFile, []byte(tc.cmdLine), 0644); err != nil {
				t.Fatalf("failed to write command file: %v", err)
			}
			ctx := newTestContext(t)
			if tc.setup != nil {
				tc.setup(t)
			}
			args := append(tc.flags, "--cmd_file="+cmdFile)
			stdout, err := captureStdout(func() error {
				return runDdb(ctx, args)
			})
			test.CmpErr(t, tc.expErr, err)
			if tc.expErr == nil {
				test.AssertStringContains(t, stdout, tc.expStdout...)
			}
		})
	}
}

// TestRunMultiLineCommandFile verifies that runFileCmds iterates over multiple
// lines in a command file, executing each one in sequence.
func TestDdb_runFileCmds(t *testing.T) {
	ctx := newTestContext(t)
	var lsCalled, versionCalled bool
	ddb_run_ls_Fn = func(path string, recursive bool, details bool) error {
		lsCalled = true
		return nil
	}
	ddb_run_version_Fn = func() error {
		versionCalled = true
		return nil
	}

	tmpDir := t.TempDir()
	cmdFile := filepath.Join(tmpDir, "cmds.txt")
	if err := os.WriteFile(cmdFile, []byte("ls\nversion\n"), 0644); err != nil {
		t.Fatalf("failed to write command file: %v", err)
	}

	if err := runDdb(ctx, []string{"--cmd_file=" + cmdFile}); err != nil {
		t.Fatalf("unexpected error: %v", err)
	}
	test.AssertTrue(t, lsCalled, "ls was not called")
	test.AssertTrue(t, versionCalled, "version was not called")
}

func TestDdb_strToLogLevels(t *testing.T) {
	for name, tc := range map[string]struct {
		input          string
		expCliLevel    logging.LogLevel
		expEngineLevel engine.LogLevel
		expErr         bool
	}{
		"TRACE":  {input: "TRACE", expCliLevel: logging.LogLevelTrace, expEngineLevel: engine.LogLevelDbug},
		"DEBUG":  {input: "DEBUG", expCliLevel: logging.LogLevelDebug, expEngineLevel: engine.LogLevelDbug},
		"DBUG":   {input: "DBUG", expCliLevel: logging.LogLevelDebug, expEngineLevel: engine.LogLevelDbug},
		"INFO":   {input: "INFO", expCliLevel: logging.LogLevelInfo, expEngineLevel: engine.LogLevelInfo},
		"NOTE":   {input: "NOTE", expCliLevel: logging.LogLevelNotice, expEngineLevel: engine.LogLevelNote},
		"NOTICE": {input: "NOTICE", expCliLevel: logging.LogLevelNotice, expEngineLevel: engine.LogLevelNote},
		"WARN":   {input: "WARN", expCliLevel: logging.LogLevelNotice, expEngineLevel: engine.LogLevelWarn},
		"ERROR":  {input: "ERROR", expCliLevel: logging.LogLevelError, expEngineLevel: engine.LogLevelErr},
		"ERR":    {input: "ERR", expCliLevel: logging.LogLevelError, expEngineLevel: engine.LogLevelErr},
		"CRIT":   {input: "CRIT", expCliLevel: logging.LogLevelError, expEngineLevel: engine.LogLevelCrit},
		"ALRT":   {input: "ALRT", expCliLevel: logging.LogLevelError, expEngineLevel: engine.LogLevelAlrt},
		"FATAL":  {input: "FATAL", expCliLevel: logging.LogLevelError, expEngineLevel: engine.LogLevelEmrg},
		"EMRG":   {input: "EMRG", expCliLevel: logging.LogLevelError, expEngineLevel: engine.LogLevelEmrg},
		"EMIT":   {input: "EMIT", expCliLevel: logging.LogLevelError, expEngineLevel: engine.LogLevelEmit},
		"lowercase debug": {
			input: "debug", expCliLevel: logging.LogLevelDebug, expEngineLevel: engine.LogLevelDbug,
		},
		"invalid level": {input: "INVALID", expErr: true},
		"empty string":  {input: "", expErr: true},
	} {
		t.Run(name, func(t *testing.T) {
			cliLevel, engineLevel, err := strToLogLevels(tc.input)
			if tc.expErr {
				if err == nil {
					t.Fatalf("expected an error for input %q: got nil", tc.input)
				}
				return
			}
			if err != nil {
				t.Fatalf("unexpected error for input %q: %v", tc.input, err)
			}
			test.AssertTrue(t, cliLevel == tc.expCliLevel,
				fmt.Sprintf("unexpected CLI log level for input %q: want %v, got %v", tc.input, tc.expCliLevel, cliLevel))
			test.AssertTrue(t, engineLevel == tc.expEngineLevel,
				fmt.Sprintf("unexpected engine log level for input %q: want %v, got %v", tc.input, tc.expEngineLevel, engineLevel))
		})
	}
}

// TestNewLogger verifies the newLogger code paths: default level, explicit debug
// level, invalid level, and all three LogDir branches (valid dir, non-existent
// path, path that is a file rather than a directory).
func TestDdb_newLogger(t *testing.T) {
	t.Run("no LogDir default level", func(t *testing.T) {
		log, err := newLogger(cliOptions{})
		if err != nil {
			t.Fatalf("unexpected error: %v", err)
		}
		if log == nil {
			t.Fatal("expected non-nil logger")
		}
	})

	t.Run("explicit valid debug level", func(t *testing.T) {
		log, err := newLogger(cliOptions{Debug: "DEBUG"})
		if err != nil {
			t.Fatalf("unexpected error: %v", err)
		}
		if log == nil {
			t.Fatal("expected non-nil logger")
		}
	})

	t.Run("invalid debug level", func(t *testing.T) {
		_, err := newLogger(cliOptions{Debug: "INVALID"})
		if err == nil {
			t.Fatal("expected error for invalid log level, got nil")
		}
	})

	t.Run("valid LogDir", func(t *testing.T) {
		tmpDir := t.TempDir()
		log, err := newLogger(cliOptions{LogDir: tmpDir})
		if err != nil {
			t.Fatalf("unexpected error: %v", err)
		}
		if log == nil {
			t.Fatal("expected non-nil logger")
		}
	})

	t.Run("non-existent LogDir", func(t *testing.T) {
		_, err := newLogger(cliOptions{LogDir: "/non/existent/path"})
		if err == nil {
			t.Fatal("expected error for non-existent log dir, got nil")
		}
	})

	t.Run("LogDir is a file", func(t *testing.T) {
		tmpDir := t.TempDir()
		tmpFile := filepath.Join(tmpDir, "not-a-dir")
		if err := os.WriteFile(tmpFile, []byte(""), 0644); err != nil {
			t.Fatalf("failed to create temp file: %v", err)
		}
		_, err := newLogger(cliOptions{LogDir: tmpFile})
		if err == nil {
			t.Fatal("expected error when LogDir is a file, got nil")
		}
	})
}

// TestClosePoolIfOpen verifies that closePoolIfOpen only calls Close when the
// pool is actually open, and that it tolerates a Close error (log only, no panic).
func TestDdb_closePoolIfOpen(t *testing.T) {
	log := logging.NewCommandLineLogger()

	t.Run("pool not open, close not called", func(t *testing.T) {
		ctx := newTestContext(t)
		ddb_pool_is_open_RC = false
		ddb_run_close_Fn = func() error {
			t.Fatal("Close should not be called when pool is not open")
			return nil
		}
		closePoolIfOpen(ctx, log)
	})

	t.Run("pool open, close called", func(t *testing.T) {
		ctx := newTestContext(t)
		ddb_pool_is_open_RC = true
		closeCalled := false
		ddb_run_close_Fn = func() error {
			closeCalled = true
			return nil
		}
		closePoolIfOpen(ctx, log)
		test.AssertTrue(t, closeCalled, "expected Close to have been called when pool is open")
	})

	t.Run("pool open, close returns error", func(t *testing.T) {
		log, buf := logging.NewTestCommandLineLogger()
		ctx := newTestContext(t)
		ddb_pool_is_open_RC = true
		ddb_run_close_Fn = func() error {
			return fmt.Errorf("close failed")
		}
		// Should not panic; the error is only logged.
		closePoolIfOpen(ctx, log)
		test.AssertStringContains(t, buf.String(), "ERROR: Error closing pool: DER_UNKNOWN")
	})
}

// TestDdb_closeWalIfOpen verifies that closeWalIfOpen only calls WalClose when a
// WAL session is actually open, and that it tolerates a WalClose error (log only, no panic).
func TestDdb_closeWalIfOpen(t *testing.T) {
	log := logging.NewCommandLineLogger()

	t.Run("WAL not open, wal_close not called", func(t *testing.T) {
		ctx := newTestContext(t)
		ddb_wal_is_open_RC = false
		ddb_run_wal_close_Fn = func() error {
			t.Fatal("WalClose should not be called when no WAL session is open")
			return nil
		}
		closeWalIfOpen(ctx, log)
	})

	t.Run("WAL open, wal_close called", func(t *testing.T) {
		ctx := newTestContext(t)
		ddb_wal_is_open_RC = true
		closeCalled := false
		ddb_run_wal_close_Fn = func() error {
			closeCalled = true
			return nil
		}
		closeWalIfOpen(ctx, log)
		test.AssertTrue(t, closeCalled, "expected WalClose to have been called when a WAL session is open")
	})

	t.Run("WAL open, wal_close returns error", func(t *testing.T) {
		log, buf := logging.NewTestCommandLineLogger()
		ctx := newTestContext(t)
		ddb_wal_is_open_RC = true
		ddb_run_wal_close_Fn = func() error {
			return fmt.Errorf("wal_close failed")
		}
		// Should not panic; the error is only logged.
		closeWalIfOpen(ctx, log)
		test.AssertStringContains(t, buf.String(), "ERROR: Error closing WAL session: DER_UNKNOWN")
	})
}

// TestDdb_lifecycleCommandLists guards the explicit command lists: they must only name
// registered commands, be disjoint, and classify every command of the "wal" help group as
// either a WAL-lifecycle or a WAL-content command, so that a WAL command added later cannot be
// left unclassified by accident.
func TestDdb_lifecycleCommandLists(t *testing.T) {
	groups := make(map[string]string)
	for _, cmd := range createGrumbleApp(nil).Commands().All() {
		groups[cmd.Name] = cmd.HelpGroup
	}

	for _, cmd := range poolLifecycleCommands {
		_, registered := groups[cmd]
		test.AssertTrue(t, registered, fmt.Sprintf("pool-lifecycle command %q is not registered", cmd))
		test.AssertFalse(t, slices.Contains(walLifecycleCommands, cmd),
			fmt.Sprintf("%q is both a pool-lifecycle and a WAL-lifecycle command", cmd))
		test.AssertFalse(t, slices.Contains(walContentCommands, cmd),
			fmt.Sprintf("%q is both a pool-lifecycle and a WAL-content command", cmd))
	}
	for _, cmd := range walLifecycleCommands {
		test.AssertEqual(t, "wal", groups[cmd], fmt.Sprintf("help group of WAL-lifecycle command %q", cmd))
		test.AssertFalse(t, slices.Contains(walContentCommands, cmd),
			fmt.Sprintf("%q is both a WAL-lifecycle and a WAL-content command", cmd))
	}
	for _, cmd := range walContentCommands {
		test.AssertEqual(t, "wal", groups[cmd], fmt.Sprintf("help group of WAL-content command %q", cmd))
	}
	for cmd, group := range groups {
		if group == "wal" {
			test.AssertTrue(t,
				slices.Contains(walLifecycleCommands, cmd) || slices.Contains(walContentCommands, cmd),
				fmt.Sprintf("WAL command %q is neither in walLifecycleCommands nor in "+
					"walContentCommands: add it to the list of its category", cmd))
		}
	}
}

// TestDdb_walLifecycleErr verifies that rejecting the top-level flags for a bare WAL-lifecycle
// command does not advise to pre-open a pool: an opened pool makes wal_open fail.
func TestDdb_walLifecycleErr(t *testing.T) {
	for _, cmd := range walLifecycleCommands {
		_, _, err := parseOpts([]string{"-s", "/foo/vos-0", cmd}, newTestContext(t))
		test.AssertTrue(t, err != nil, fmt.Sprintf("expected %q to be rejected", cmd))
		test.AssertFalse(t, strings.Contains(err.Error(), "pre-open"),
			fmt.Sprintf("unexpected pool pre-open advice for %q: %s", cmd, err))
	}
}

// TestDdb_runClosesAtExit verifies that run() closes a pool or a WAL session still open once the
// commands are done, whatever opened it and whatever the mode, and that it does not close twice
// what a command already closed.
func TestDdb_runClosesAtExit(t *testing.T) {
	for name, tc := range map[string]struct {
		args          []string
		cmdFile       string // content of a command file, run with the top-level flags of args
		expPoolCloses int
		expWalCloses  int
	}{
		"Pool opened by a bare open": {
			args:          []string{"open", "/foo/vos-0"},
			expPoolCloses: 1,
		},
		"Pool opened by open in a command file": {
			cmdFile:       "open /foo/vos-0\nls\n",
			expPoolCloses: 1,
		},
		"Pool opened by vos_path": {
			args:          []string{"-s", "/foo/vos-0", "ls"},
			expPoolCloses: 1,
		},
		"Pool closed by close in a command file": {
			cmdFile:       "open /foo/vos-0\nclose\n",
			expPoolCloses: 1,
		},
		"WAL session opened by a bare wal_open": {
			args:         []string{"wal_open", "/foo/vos-0"},
			expWalCloses: 1,
		},
		"WAL session opened by wal_open in a command file": {
			cmdFile:      "wal_open /foo/vos-0\n",
			expWalCloses: 1,
		},
		"WAL session closed by wal_close in a command file": {
			cmdFile:      "wal_open /foo/vos-0\nwal_close\n",
			expWalCloses: 1,
		},
		"WAL session pre-opened by wal for a command file": {
			args:         []string{"--wal", "-s", "/foo/vos-0"},
			cmdFile:      "# no command\n",
			expWalCloses: 1,
		},
		"WAL session pre-opened by wal and closed by wal_close in a command file": {
			args:         []string{"--wal", "-s", "/foo/vos-0"},
			cmdFile:      "wal_close\n",
			expWalCloses: 1,
		},
	} {
		t.Run(name, func(t *testing.T) {
			ctx := newTestContext(t)
			var poolCloses, walCloses int
			ddb_run_open_Fn = func(_, _ string, _ bool) error {
				ddb_pool_is_open_RC = true
				return nil
			}
			ddb_run_close_Fn = func() error {
				poolCloses++
				ddb_pool_is_open_RC = false
				return nil
			}
			ddb_run_wal_open_Fn = func(_, _ string, _ bool) error {
				ddb_wal_is_open_RC = true
				return nil
			}
			ddb_run_wal_close_Fn = func() error {
				walCloses++
				ddb_wal_is_open_RC = false
				return nil
			}

			args := tc.args
			if tc.cmdFile != "" {
				cmdFile := filepath.Join(t.TempDir(), "cmds.txt")
				if err := os.WriteFile(cmdFile, []byte(tc.cmdFile), 0644); err != nil {
					t.Fatalf("failed to write command file: %v", err)
				}
				args = append(slices.Clone(tc.args), "--cmd_file="+cmdFile)
			}
			_, err := captureStdout(func() error {
				return runDdb(ctx, args)
			})
			test.CmpErr(t, nil, err)
			test.AssertEqual(t, tc.expPoolCloses, poolCloses, "pool closes")
			test.AssertEqual(t, tc.expWalCloses, walCloses, "WAL session closes")
		})
	}
}

// TestDdb_walContentCommand verifies how a WAL-content command given as a single bare command
// is handled: it requires --wal, which pre-opens the WAL session it acts on and never a pool.
// No WAL-content command exists yet, so the "version" command stands in for one: parseOpts()
// and run() only look at the name of the command.
func TestDdb_walContentCommand(t *testing.T) {
	saved := walContentCommands
	walContentCommands = []string{"version"}
	t.Cleanup(func() { walContentCommands = saved })

	for name, args := range map[string][]string{
		"bare":                      {"version"},
		"with vos path and db path": {"-s", "/foo/vos-0", "-p", "/bar", "version"},
	} {
		t.Run("Rejected without --wal, "+name, func(t *testing.T) {
			ctx := newTestContext(t)
			failOnAnyOpen(t)

			_, err := captureStdout(func() error {
				return runDdb(ctx, args)
			})
			test.CmpErr(t, ddbTestErr(`"version" acts on an open WAL session: as a single bare `+
				`command it needs --wal --vos_path`), err)
		})
	}

	t.Run("Run on the WAL session pre-opened by --wal", func(t *testing.T) {
		ctx := newTestContext(t)
		var opened, ran bool
		failOnPoolOpen(t)
		ddb_run_wal_open_Fn = openFnCheckingWriteMode(t, false, &opened)
		ddb_run_version_Fn = func() error {
			ran = true
			return nil
		}

		_, err := captureStdout(func() error {
			return runDdb(ctx, []string{"--wal", "-s", "/foo/vos-0", "version"})
		})
		test.CmpErr(t, nil, err)
		test.AssertTrue(t, opened, "wal_open was not called")
		test.AssertTrue(t, ran, "the command was not run")
	})
}
