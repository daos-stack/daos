//
// (C) Copyright 2022-2024 Intel Corporation.
// (C) Copyright 2025-2026 Hewlett Packard Enterprise Development LP
//
// SPDX-License-Identifier: BSD-2-Clause-Patent
//

package main

import (
	"bufio"
	"fmt"
	"io"
	"os"
	"path/filepath"
	"runtime/debug"
	"slices"
	"strings"

	"github.com/desertbit/columnize"
	"github.com/desertbit/go-shlex"
	"github.com/desertbit/grumble"
	"github.com/jessevdk/go-flags"
	"github.com/pkg/errors"

	"github.com/daos-stack/daos/src/control/build"
	"github.com/daos-stack/daos/src/control/common"
	"github.com/daos-stack/daos/src/control/fault"
	"github.com/daos-stack/daos/src/control/logging"
	"github.com/daos-stack/daos/src/control/server/engine"
)

var errHelpRequested = errors.New("help requested")

type unknownCmdError struct {
	cmd string
}

func (e *unknownCmdError) Error() string {
	return fmt.Sprintf("Unknown command: '%s'. Run 'help' to see available commands.", e.cmd)
}

func exitWithError(err error) {
	cmdName := filepath.Base(os.Args[0])
	msg := fmt.Sprintf("ERROR: %s: %v", cmdName, err)
	if fault.HasResolution(err) {
		msg = fmt.Sprintf("%s (%s)", msg, fault.ShowResolutionFor(err))
	}
	fmt.Fprintln(os.Stderr, msg)

	if _, ok := err.(*unknownCmdError); ok {
		app := createGrumbleApp(nil)
		printCommands(os.Stderr, app)
	}
	os.Exit(1)
}

// poolLifecycleCommands lists the pool-lifecycle commands (as opposed to pool-content commands
// like ls/rm, which act on the pool pre-opened by run() and need no list).
var poolLifecycleCommands = []string{
	"feature",
	"open",
	"close",
	"prov_mem",
	"smd_sync",
	"rm_pool",
	"dev_list",
	"dev_replace",
}

// walLifecycleCommands lists the WAL-lifecycle commands (as opposed to the WAL-content commands
// of walContentCommands): they manage a WAL session, not a pool.
var walLifecycleCommands = []string{
	"wal_open",
	"wal_close",
}

// walContentCommands lists the WAL-content commands: they act on an open WAL session, opened by
// wal_open or pre-opened by --wal with --vos_path/--db_path.
var walContentCommands = []string{}

func isWalContentCommand(cmd string) bool {
	return slices.Contains(walContentCommands, cmd)
}

func isPoolLifecycleCommand(cmd string) bool {
	return slices.Contains(poolLifecycleCommands, cmd)
}

func isWalLifecycleCommand(cmd string) bool {
	return slices.Contains(walLifecycleCommands, cmd)
}

type cliOptions struct {
	WriteMode bool   `long:"write_mode" short:"w" description:"Open the VOS file, or the WAL with --wal, in write mode."`
	CmdFile   string `long:"cmd_file" short:"f" description:"Path to a file containing a sequence of ddb commands to execute."`
	SysdbPath string `long:"db_path" short:"p" description:"Path to the sys db."`
	VosPath   string `long:"vos_path" short:"s" description:"Path to the VOS file to open, or with --wal to the VOS target whose WAL to open."`
	Wal       bool   `long:"wal" description:"Open the WAL of the MD-on-SSD VOS target at --vos_path, without replaying it, instead of the VOS file."`
	Version   bool   `short:"v" long:"version" description:"Show version"`
	Debug     string `long:"debug" description:"Logging log level (default to ERROR).  More details can be found in the ddb man page."`
	LogDir    string `long:"log_dir" description:"Directory to write log files to. If not provided, logs will only be written to the console."`
	Args      struct {
		RunCmd     string   `positional-arg-name:"ddb_command" description:"Optional ddb command to run. If not provided, the tool will run in interactive mode."`
		RunCmdArgs []string `positional-arg-name:"ddb_command_args" description:"Arguments for the ddb command to run. If not provided, the command will be run without any arguments."`
	} `positional-args:"yes"`
}

const helpCommandsHeader = `
Available Commands:

`

const helpTreePath = `
VOS Paths:

Many of the commands take a VOS tree path. The format for this path is
[cont]/[obj]/[dkey]/[akey]/[extent].  To make it easier to navigate the tree, indexes can be used
instead of the path part. The index is in the format [i]. Indexes and actual path values can be used
together.

More details on the path format can be found in the ddb man page.

`

const ddbLongDescription = `The DAOS Debug Tool (ddb) allows a user to navigate through and modify
a file in the VOS format. It offers both a command line and interactive
shell mode. If neither a single command or '-f' option is provided, then
the tool will run in interactive mode. In order to modify the VOS file,
the '-w' option must be included.

ddb's subcommands fall into two categories -- pool-content and pool-lifecycle -- which differ
in how the top-level --vos_path/--db_path options apply to them. See the POOL-CONTENT VS.
POOL-LIFECYCLE COMMANDS section of the manpage for details.

A DAOS file system can operate in different modes depending on the available hardware resources.
The two primary modes are MD-on-SSD and PMEM. In MD-on-SSD mode (the default), metadata is stored
on NVMe devices, which requires additional preliminary steps before using ddb. See the MD-on-SSD
MODE section of the manpage for details.

ddb can only initialize SPDK once per process for pools backed by an NVMe device. If a
pool-lifecycle command (open, rm_pool, feature, dev_list, dev_replace, prov_mem, smd_sync) or
wal_open needs to access another NVMe-backed pool after SPDK has already been initialized once
in this process, ddb reports an error instead of a crash; restart ddb and run that operation as a
separate invocation. See the SPDK RE-INITIALIZATION section of the manpage for details.

In MD-on-SSD mode, the Write-Ahead Log (WAL) of a VOS target can be inspected without replaying
it with the WAL-lifecycle commands (wal_open, wal_close). With --wal, --vos_path/--db_path
pre-open a WAL session instead of a pool. See the WAL INSPECTION section of the manpage for
details.
`

const grumbleUnknownCmdErr = "unknown command, try 'help'"
const runCmdArgsErr = "Cannot use both command file and a command string"
const vosPathTopLevelLifecycleErr = "%q manages its own pool lifecycle and does not accept --vos_path/--db_path as a single bare command; provide its path directly to %q (see 'ddb %s --help'), or use --vos_path/--db_path only in interactive or -f command-file mode to pre-open a pool"
const vosPathTopLevelWalLifecycleErr = "%q manages its own WAL session (not a pool) and does not accept --vos_path/--db_path as a single bare command; provide its arguments directly to %q (see 'ddb %s --help')"
const walVosPathMissErr = "Cannot use --wal without a VOS path"
const walTopLevelCmdErr = "%q is not a WAL-content command: --wal pre-opens a WAL session and, as a single bare command, only a WAL-content command can use it (see the WAL INSPECTION section of the manpage)"
const walContentCmdErr = "%q acts on an open WAL session: as a single bare command it needs --wal --vos_path <path> [--db_path <path>], which pre-open the WAL of the target without replaying it"
const loggerInitErr = "Logging facilities cannot be initialized"
const ctxInitErr = "DDB Context cannot be initialized"
const vosPathOpenErr = "Error opening VOS path '%s'"
const walPathOpenErr = "Error opening the WAL of VOS path '%s'"

func runFileCmds(app *grumble.App, log logging.Logger, fileName string) error {
	file, err := os.Open(fileName)
	if err != nil {
		return errors.Wrapf(err, "Error opening file %q", fileName)

	}
	defer func() {
		err = file.Close()
		if err != nil {
			log.Errorf("Error closing %q: %s\n", fileName, err)
		}
	}()

	log.Debugf("Running commands in %q\n", fileName)
	scanner := bufio.NewScanner(file)
	for scanner.Scan() {
		lineStr := scanner.Text()
		lineCmd, err := shlex.Split(lineStr, true)
		if err != nil {
			return errors.Wrapf(err, "Failed running command %q", lineStr)
		}
		if len(lineCmd) == 0 || strings.HasPrefix(lineCmd[0], "#") {
			continue
		}
		log.Debugf("Running Command %q\n", lineStr)
		err = runCmdStr(app, nil, lineCmd[0], lineCmd[1:]...)
		if err != nil {
			if err.Error() == grumbleUnknownCmdErr {
				return errors.Wrapf(&unknownCmdError{cmd: lineCmd[0]}, "Failed running command %q", lineStr)
			}
			return errors.Wrapf(err, "Failed running command %q", lineStr)
		}
	}

	return nil
}

// One cannot relay on grumble to print the list of commands since app does not allow executing
// the help command from the outside of the interactive mode.
// This method extracts commands and their respective help (short) messages in the simplest possible way,
// put them in columns and print them using the provided log.
func printCommands(fd io.Writer, app *grumble.App) {
	var output []string
	for _, c := range app.Commands().All() {
		if c.Name == "quit" {
			continue
		}
		row := c.Name + columnize.DefaultConfig().Delim + c.Help
		output = append(output, row)
	}
	fmt.Fprintf(fd, "%s%s\n\n", helpCommandsHeader, columnize.SimpleFormat(output))
}

func printGeneralHelp(app *grumble.App, generalMsg string) {
	fmt.Println(generalMsg)       // standard help from go-flags
	printCommands(os.Stdout, app) // list of commands
	fmt.Printf(helpTreePath)      // extra info on VOS Tree Path syntax
}

// Ask grumble to generate a help message for the requested command.
// Caveat: There is no known easy way of forcing grumble to use log to print the generated message
// so the output goes directly to stdout.
func printCmdHelp(app *grumble.App, opts cliOptions) error {
	if err := runCmdStr(app, nil, string(opts.Args.RunCmd), "--help"); err != nil {
		return &unknownCmdError{cmd: opts.Args.RunCmd}
	}
	return errHelpRequested
}

// Prints either general or command-specific help message.
// Returns a reasonable return code in case the caller chooses to terminate the process.
func printHelp(opts cliOptions, generalMsg string) error {
	// ctx is not necessary since this instance of the app is not intended to run any of the commands
	app := createGrumbleApp(nil)

	if string(opts.Args.RunCmd) == "" {
		printGeneralHelp(app, generalMsg)
		return errHelpRequested
	}

	return printCmdHelp(app, opts)
}

func setenvIfNotSet(key, value string) {
	if os.Getenv(key) == "" {
		os.Setenv(key, value)
	}
}

// The golang cli and the C engine use separate logging systems with different log levels.
// This function maps a string log level to the closest matching levels for both systems.
// More details on the log levels can be found in the LOGGING section of the ddb man page.
func strToLogLevels(level string) (logging.LogLevel, engine.LogLevel, error) {
	switch strings.ToUpper(level) {
	case "TRACE":
		return logging.LogLevelTrace, engine.LogLevelDbug, nil
	case "DEBUG", "DBUG":
		return logging.LogLevelDebug, engine.LogLevelDbug, nil
	case "INFO":
		return logging.LogLevelInfo, engine.LogLevelInfo, nil
	case "NOTE", "NOTICE":
		return logging.LogLevelNotice, engine.LogLevelNote, nil
	case "WARN":
		return logging.LogLevelNotice, engine.LogLevelWarn, nil
	case "ERROR", "ERR":
		return logging.LogLevelError, engine.LogLevelErr, nil
	case "CRIT":
		return logging.LogLevelError, engine.LogLevelCrit, nil
	case "ALRT":
		return logging.LogLevelError, engine.LogLevelAlrt, nil
	case "FATAL", "EMRG":
		return logging.LogLevelError, engine.LogLevelEmrg, nil
	case "EMIT":
		return logging.LogLevelError, engine.LogLevelEmit, nil
	default:
		return logging.LogLevelDisabled, engine.LogLevelUndefined, errors.Errorf("invalid log level %q", level)
	}
}

func newLogger(opts cliOptions) (*logging.LeveledLogger, error) {
	level := "ERR"
	if opts.Debug != "" {
		level = opts.Debug
	}
	cliLogLevel, engineLogLevel, err := strToLogLevels(level)
	if err != nil {
		return nil, errors.Wrap(err, "Error parsing log level")
	}

	consoleLog := logging.NewCommandLineLogger()
	consoleLog.WithLogLevel(cliLogLevel)

	setenvIfNotSet("D_LOG_MASK", engineLogLevel.String())
	setenvIfNotSet("DD_STDERR", "ERR")

	if opts.LogDir == "" {
		return consoleLog, nil
	}

	path := filepath.Clean(opts.LogDir)
	fi, err := os.Stat(path)
	if err != nil {
		return nil, errors.Wrapf(err, "Error accessing debug directory %q", path)
	}
	if !fi.IsDir() {
		return nil, errors.Errorf("Debug path %q is not a directory", path)
	}

	setenvIfNotSet("D_LOG_FILE", filepath.Join(path, "ddb-engine.log"))

	var fd *os.File
	fd, err = common.AppendFile(filepath.Join(path, "ddb-cli.log"))
	if err != nil {
		return nil, errors.Wrapf(err, "Error opening debug log file 'ddb-cli.log' in %q", path)
	}

	consoleLog.WithLogLevel(logging.LogLevelError)
	fileLog := logging.NewCombinedLogger("DDB", fd)
	fileLog.WithLogLevel(cliLogLevel)
	fileLog.WithErrorLogger(consoleLog)

	return fileLog, nil
}

func closePoolIfOpen(ctx *DdbContext, log *logging.LeveledLogger) {
	if !ctx.PoolIsOpen() {
		return
	}

	log.Info("Closing pool...\n")
	if err := ctx.Close(); err != nil {
		log.Errorf("Error closing pool: %s\n", err)
	}
}

func closeWalIfOpen(ctx *DdbContext, log *logging.LeveledLogger) {
	if !ctx.WalIsOpen() {
		return
	}

	log.Info("Closing WAL session...\n")
	if err := ctx.WalClose(); err != nil {
		log.Errorf("Error closing WAL session: %s\n", err)
	}
}

func parseOpts(args []string, ctx *DdbContext) (cliOptions, *flags.Parser, error) {
	var opts cliOptions
	parser := flags.NewParser(&opts, flags.HelpFlag|flags.IgnoreUnknown|flags.PassAfterNonOption)
	parser.Name = "ddb"
	parser.Usage = "[OPTIONS]"
	parser.ShortDescription = "daos debug tool"
	parser.LongDescription = ddbLongDescription

	if _, err := parser.ParseArgs(args); err != nil {
		if fe, ok := errors.Cause(err).(*flags.Error); ok && fe.Type == flags.ErrHelp {
			return opts, nil, printHelp(opts, fe.Error())
		}

		return opts, nil, err
	}

	if opts.Args.RunCmd != "" && opts.CmdFile != "" {
		return opts, nil, errors.New(runCmdArgsErr)
	}

	if opts.VosPath == "" && opts.SysdbPath != "" {
		return opts, nil, errors.New(vosPathMissErr)
	}

	if opts.Wal && opts.VosPath == "" {
		return opts, nil, errors.New(walVosPathMissErr)
	}

	// A single bare command must match what --vos_path/--db_path pre-open: a WAL session with
	// --wal, a pool otherwise (see walContentCommands).
	if cmd := opts.Args.RunCmd; cmd != "" {
		if opts.Wal && !isWalContentCommand(cmd) {
			return opts, nil, errors.Errorf(walTopLevelCmdErr, cmd)
		}
		if !opts.Wal && isWalContentCommand(cmd) {
			return opts, nil, errors.Errorf(walContentCmdErr, cmd)
		}
	}

	// Reject --vos_path/--db_path for a bare lifecycle command (see poolLifecycleCommands and
	// walLifecycleCommands).
	if opts.VosPath != "" {
		cmd := opts.Args.RunCmd
		switch {
		case isPoolLifecycleCommand(cmd):
			return opts, nil, errors.Errorf(vosPathTopLevelLifecycleErr, cmd, cmd, cmd)
		case isWalLifecycleCommand(cmd):
			return opts, nil, errors.Errorf(vosPathTopLevelWalLifecycleErr, cmd, cmd, cmd)
		}
	}

	return opts, parser, nil
}

func run(ctx *DdbContext, log *logging.LeveledLogger, opts cliOptions, parser *flags.Parser) error {
	cleanup, err := ctx.Init()
	if err != nil {
		return errors.Wrap(err, ctxInitErr)
	}
	defer cleanup()
	app := createGrumbleApp(ctx)
	// A pool or a WAL session only lives within one ddb process: close what is still
	// open before the ddb context is finalized, whatever opened it (--vos_path, open,
	// wal_open) and whatever the mode (single command, -f file, interactive).
	defer closePoolIfOpen(ctx, log)
	defer closeWalIfOpen(ctx, log)

	// --vos_path/--db_path pre-open a WAL session with --wal, a pool otherwise: parseOpts
	// already rejected a bare command that does not match, and made sure that --vos_path
	// is set with --wal.
	if opts.Wal {
		log.Debugf("Open the WAL of path: %s\n", opts.VosPath)
		if err := ctx.WalOpen(opts.VosPath, opts.SysdbPath, opts.WriteMode); err != nil {
			return errors.Wrapf(err, walPathOpenErr, opts.VosPath)
		}
	} else if opts.VosPath != "" {
		log.Debugf("Connect to path: %s\n", opts.VosPath)
		if err := ctx.Open(string(opts.VosPath), string(opts.SysdbPath), opts.WriteMode); err != nil {
			return errors.Wrapf(err, vosPathOpenErr, opts.VosPath)
		}
	}

	if opts.Args.RunCmd != "" || opts.CmdFile != "" {
		// Non-interactive mode
		if opts.Args.RunCmd != "" {
			err = runCmdStr(app, parser, string(opts.Args.RunCmd), opts.Args.RunCmdArgs...)
		} else {
			err = runFileCmds(app, log, opts.CmdFile)
		}
		if err != nil && err.Error() == grumbleUnknownCmdErr {
			return &unknownCmdError{cmd: opts.Args.RunCmd}
		}
		return err
	}

	// Interactive mode
	// Print the version upon entry
	log.Infof("ddb version %s", build.DaosVersion)
	// app.Run() uses the os.Args so need to clear them before running
	os.Args = []string{}
	return app.Run()
}

// runDdb contains the core ddb execution logic. It is separate from main() so
// that it can be tested without triggering os.Exit. main() handles only
// OS-level setup (traceback, stdout buffering) and calls exitWithError on
// failure; runDdb returns errors instead.
func runDdb(ctx *DdbContext, args []string) error {
	opts, parser, err := parseOpts(args, ctx)
	if errors.Is(err, errHelpRequested) {
		return nil
	}
	if err != nil {
		return err
	}

	if opts.Version {
		fmt.Printf("ddb version %s\n", build.DaosVersion)
		return nil
	}

	log, err := newLogger(opts)
	if err != nil {
		return errors.Wrap(err, loggerInitErr)
	}
	log.Debug("Logging facilities initialized")

	return run(ctx, log, opts, parser)
}

func main() {
	// Set the traceback level such that a crash results in
	// a coredump (when ulimit -c is set appropriately).
	debug.SetTraceback("crash")

	// Must be called before any write to stdout.
	if err := logging.DisableCStdoutBuffering(); err != nil {
		exitWithError(err)
	}

	ctx := &DdbContext{}
	if err := runDdb(ctx, os.Args[1:]); err != nil {
		exitWithError(err)
	}
}

func createGrumbleApp(ctx *DdbContext) *grumble.App {
	homedir, err := os.UserHomeDir()
	if err != nil {
		homedir = "/tmp"
	}
	var app = grumble.New(&grumble.Config{
		Name:        "ddb",
		Flags:       nil,
		HistoryFile: filepath.Join(homedir, ".ddb_history"),
		NoColor:     false,
		Prompt:      "ddb:  ",
	})

	addAppCommands(app, ctx)

	// Add the quit command. grumble also includes a builtin exit command
	app.AddCommand(&grumble.Command{
		Name:      "quit",
		Aliases:   []string{"q"},
		Help:      "exit the shell",
		LongHelp:  "",
		HelpGroup: "",
		Run: func(c *grumble.Context) error {
			c.Stop()
			return nil
		},
		Completer: nil,
	})
	return app
}

// Run the command in 'run' using the grumble app. shlex is used to parse the string into an argv/c format
func runCmdStr(app *grumble.App, p *flags.Parser, cmd string, args ...string) error {
	if p != nil {
		addManPageCommand(app, p)
	}

	return app.RunCommand(append([]string{cmd}, args...))
}
