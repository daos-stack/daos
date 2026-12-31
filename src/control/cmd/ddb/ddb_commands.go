//
// (C) Copyright 2022-2024 Intel Corporation.
// (C) Copyright 2025 Vdura Inc.
// (C) Copyright 2025-2027 Hewlett Packard Enterprise Development LP.
//
// SPDX-License-Identifier: BSD-2-Clause-Patent
//

package main

import (
	"fmt"
	"math"

	"github.com/desertbit/grumble"
)

const vosPathMissErr = "Cannot use sys db path without a VOS path"
const dtxAggrMutuallyExclusiveErr = "'--cmt_time' and '--cmt_date' options are mutually exclusive"
const dtxAggrRequiredOptErr = "'--cmt_time' or '--cmt_date' option has to be defined"
const featureOnlyOneOptErr = "exactly one of --enable, --disable, --show must be provided"

func onlyOne(bools ...bool) bool {
	count := 0
	for _, b := range bools {
		if b {
			count++
		}
	}
	return count == 1
}

// poolLifecycleCmdHelpNote is appended to pool-lifecycle commands' LongHelp;
// see poolLifecycleCommands in main.go for the full explanation. This text is
// embedded verbatim into the groff man page (see fprintManPage), so no
// line may start with a quote character: groff treats a leading "'" as a
// control character and silently drops the rest of that line.
const poolLifecycleCmdHelpNote = `

This command manages its own pool lifecycle: it does not accept the
top-level --vos_path/--db_path when given as a single bare command
(see 'ddb --help' or the POOL-CONTENT VS. POOL-LIFECYCLE COMMANDS
section of the man page for details).`

// walLifecycleCmdHelpNote is the WAL counterpart of poolLifecycleCmdHelpNote,
// appended to WAL-lifecycle commands' LongHelp (see walLifecycleCommands in
// main.go). The same groff constraint applies.
const walLifecycleCmdHelpNote = `

This command manages a WAL session, not a pool: it does not accept the
top-level --vos_path/--db_path when given as a single bare command (see the
WAL INSPECTION section of the man page or 'ddb --help' for details).`

// walContentCmdHelpNote is appended to WAL-content commands' LongHelp (see
// walContentCommands in main.go). The same groff constraint applies.
const walContentCmdHelpNote = `

This command acts on an open WAL session: given as a single bare command, it
requires the top-level --wal --vos_path (and optionally --db_path) to pre-open
the session. In interactive mode or from a -f command file, the session can
also be opened with wal_open (see 'ddb --help' or the WAL INSPECTION section
of the man page for details).`

func addAppCommands(app *grumble.App, ctx *DdbContext) {
	// Command: ls
	app.AddCommand(&grumble.Command{
		Name:      "ls",
		Aliases:   nil,
		Help:      "List containers, objects, dkeys, akeys, and values",
		LongHelp:  "",
		HelpGroup: "vos",
		Flags: func(f *grumble.Flags) {
			f.Bool("r", "recursive", false, "Recursively list the contents of the path")
			f.Bool("d", "details", false, "List more details of items in path")
		},
		Args: func(a *grumble.Args) {
			a.String("path", "Optional, list contents of the provided path", grumble.Default(""))
		},
		Run: func(c *grumble.Context) error {
			return ctx.Ls(c.Args.String("path"), c.Flags.Bool("recursive"), c.Flags.Bool("details"))
		},
		Completer: nil,
	})
	// Command: open
	app.AddCommand(&grumble.Command{
		Name:    "open",
		Aliases: nil,
		Help:    "Opens the VOS file at <path>",
		LongHelp: `Opens the VOS file at <path>. The '-w' option allows for modifying the VOS file
with the rm, load, commit_ilog, etc commands. The path <path> should be an absolute path to the
pool shard. Part of the path is used to determine what the pool uuid is.` + poolLifecycleCmdHelpNote,
		HelpGroup: "vos",
		Flags: func(f *grumble.Flags) {
			f.Bool("w", "write_mode", false, "Open the VOS file in write mode.")
			f.String("p", "db_path", "", "Path to the sys db to open.")
		},
		Args: func(a *grumble.Args) {
			a.String("path", "Path to the VOS file to open.")
		},
		Run: func(c *grumble.Context) error {
			return ctx.Open(c.Args.String("path"), c.Flags.String("db_path"), c.Flags.Bool("write_mode"))
		},
		Completer: openCompleter,
	})
	// Command: version
	app.AddCommand(&grumble.Command{
		Name:      "version",
		Aliases:   nil,
		Help:      "Print ddb version",
		LongHelp:  "",
		HelpGroup: "",
		Run: func(c *grumble.Context) error {
			return ctx.Version()
		},
		Completer: nil,
	})
	// Command: close
	app.AddCommand(&grumble.Command{
		Name:      "close",
		Aliases:   nil,
		Help:      "Close the currently opened VOS file",
		LongHelp:  "Close the currently opened VOS file." + poolLifecycleCmdHelpNote,
		HelpGroup: "vos",
		Run: func(c *grumble.Context) error {
			return ctx.Close()
		},
		Completer: nil,
	})
	// Command: superblock_dump
	app.AddCommand(&grumble.Command{
		Name:      "superblock_dump",
		Aliases:   nil,
		Help:      "Dump the pool superblock information",
		LongHelp:  "",
		HelpGroup: "vos",
		Run: func(c *grumble.Context) error {
			return ctx.SuperblockDump()
		},
		Completer: nil,
	})
	// Command: value_dump
	app.AddCommand(&grumble.Command{
		Name:    "value_dump",
		Aliases: nil,
		Help:    "Dump a value",
		LongHelp: `Dump a value to the screen or file. The VOS path should be a complete
path, including the akey and if the value is an array value it should include
the extent. If a path to a file was provided then the value will be written to
the file, else it will be printed to the screen.`,
		HelpGroup: "vos",
		Args: func(a *grumble.Args) {
			a.String("path", "VOS tree path to dump.")
			a.String("dst", "File path to dump the value to.", grumble.Default(""))
		},
		Run: func(c *grumble.Context) error {
			return ctx.ValueDump(c.Args.String("path"), c.Args.String("dst"))
		},
		Completer: nil,
	})
	// Command: rm
	app.AddCommand(&grumble.Command{
		Name:    "rm",
		Aliases: nil,
		Help:    "Remove a branch of the VOS tree.",
		LongHelp: `Remove a branch of the VOS tree. The branch can be anything from a container
and everything under it, to a single value.`,
		HelpGroup: "vos",
		Args: func(a *grumble.Args) {
			a.String("path", "VOS tree path to remove.")
		},
		Run: func(c *grumble.Context) error {
			return ctx.Rm(c.Args.String("path"))
		},
		Completer: nil,
	})
	// Command: value_load
	app.AddCommand(&grumble.Command{
		Name:    "value_load",
		Aliases: nil,
		Help:    "Load a value to a VOS path. ",
		LongHelp: `Load a value to a VOS path. This can be used to update
the value of an existing key, or create a new key. The <src> is a path to a
file on the file system. The <dst> is a VOS tree path to a value where the
data will be loaded. If the <dst> path currently exists, then the destination
path must match the value type, meaning, if the value type is an array, then
the path must include the extent, otherwise, it must not.`,
		HelpGroup: "vos",
		Args: func(a *grumble.Args) {
			a.String("src", "Source file path.")
			a.String("dst", "Destination VOS tree path to a value.")
		},
		Run: func(c *grumble.Context) error {
			return ctx.ValueLoad(c.Args.String("src"), c.Args.String("dst"))
		},
		Completer: nil,
	})
	// Command: ilog_dump
	app.AddCommand(&grumble.Command{
		Name:      "ilog_dump",
		Aliases:   nil,
		Help:      "Dump the ilog",
		LongHelp:  "",
		HelpGroup: "vos",
		Args: func(a *grumble.Args) {
			a.String("path", "VOS tree path to an object, dkey, or akey.")
		},
		Run: func(c *grumble.Context) error {
			return ctx.IlogDump(c.Args.String("path"))
		},
		Completer: nil,
	})
	// Command: ilog_commit
	app.AddCommand(&grumble.Command{
		Name:      "ilog_commit",
		Aliases:   nil,
		Help:      "Process the ilog",
		LongHelp:  "",
		HelpGroup: "vos",
		Args: func(a *grumble.Args) {
			a.String("path", "VOS tree path to an object, dkey, or akey.")
		},
		Run: func(c *grumble.Context) error {
			return ctx.IlogCommit(c.Args.String("path"))
		},
		Completer: nil,
	})
	// Command: ilog_clear
	app.AddCommand(&grumble.Command{
		Name:      "ilog_clear",
		Aliases:   nil,
		Help:      "Remove all the ilog entries",
		LongHelp:  "",
		HelpGroup: "vos",
		Args: func(a *grumble.Args) {
			a.String("path", "VOS tree path to an object, dkey, or akey.")
		},
		Run: func(c *grumble.Context) error {
			return ctx.IlogClear(c.Args.String("path"))
		},
		Completer: nil,
	})
	// Command: dtx_dump
	app.AddCommand(&grumble.Command{
		Name:      "dtx_dump",
		Aliases:   nil,
		Help:      "Dump the dtx tables",
		LongHelp:  "",
		HelpGroup: "vos",
		Flags: func(f *grumble.Flags) {
			f.Bool("a", "active", false, "Only dump entries from the active table")
			f.Bool("c", "committed", false, "Only dump entries from the committed table")
		},
		Args: func(a *grumble.Args) {
			a.String("path", "VOS tree path to a container.")
		},
		Run: func(c *grumble.Context) error {
			return ctx.DtxDump(c.Args.String("path"), c.Flags.Bool("active"), c.Flags.Bool("committed"))
		},
		Completer: nil,
	})
	// Command: dtx_cmt_clear
	app.AddCommand(&grumble.Command{
		Name:      "dtx_cmt_clear",
		Aliases:   nil,
		Help:      "Clear the dtx committed table",
		LongHelp:  "",
		HelpGroup: "vos",
		Args: func(a *grumble.Args) {
			a.String("path", "VOS tree path to a container.")
		},
		Run: func(c *grumble.Context) error {
			return ctx.DtxCmtClear(c.Args.String("path"))
		},
		Completer: nil,
	})
	// Command: smd_sync
	app.AddCommand(&grumble.Command{
		Name:      "smd_sync",
		Help:      "Restore the SMD file with backup from blob",
		LongHelp:  "Restore the SMD file with backup from blob." + poolLifecycleCmdHelpNote,
		HelpGroup: "smd",
		Flags: func(f *grumble.Flags) {
			f.String("p", "db_path", "", "Path to the sys db. (default /mnt/daos)")
		},
		Args: func(a *grumble.Args) {
			a.String("nvme_conf", "Path to the nvme conf file. (default /mnt/daos/daos_nvme.conf)", grumble.Default(""))
		},
		Run: func(c *grumble.Context) error {
			return ctx.SmdSync(c.Args.String("nvme_conf"), c.Flags.String("db_path"))
		},
		Completer: nil,
	})
	// Command: vea_dump
	app.AddCommand(&grumble.Command{
		Name:      "vea_dump",
		Aliases:   nil,
		Help:      "Dump information from the vea about free regions",
		LongHelp:  "",
		HelpGroup: "vos",
		Run: func(c *grumble.Context) error {
			return ctx.VeaDump()
		},
		Completer: nil,
	})
	// Command: vea_update
	app.AddCommand(&grumble.Command{
		Name:      "vea_update",
		Aliases:   nil,
		Help:      "Alter the VEA tree to mark a region as free.",
		LongHelp:  "",
		HelpGroup: "vos",
		Args: func(a *grumble.Args) {
			a.String("offset", "Block offset of the region to mark free.")
			a.String("blk_cnt", "Total blocks of the region to mark free.")
		},
		Run: func(c *grumble.Context) error {
			return ctx.VeaUpdate(c.Args.String("offset"), c.Args.String("blk_cnt"))
		},
		Completer: nil,
	})
	// Command: dtx_act_commit
	app.AddCommand(&grumble.Command{
		Name:      "dtx_act_commit",
		Aliases:   nil,
		Help:      "Mark the active dtx entry as committed",
		LongHelp:  "",
		HelpGroup: "vos",
		Args: func(a *grumble.Args) {
			a.String("path", "VOS tree path to a container.")
			a.String("dtx_id", "DTX id of the entry to commit. ")
		},
		Run: func(c *grumble.Context) error {
			return ctx.DtxActCommit(c.Args.String("path"), c.Args.String("dtx_id"))
		},
		Completer: nil,
	})
	// Command: dtx_act_abort
	app.AddCommand(&grumble.Command{
		Name:      "dtx_act_abort",
		Aliases:   nil,
		Help:      "Mark the active dtx entry as aborted",
		LongHelp:  "",
		HelpGroup: "vos",
		Args: func(a *grumble.Args) {
			a.String("path", "VOS tree path to a container.")
			a.String("dtx_id", "DTX id of the entry to abort. ")
		},
		Run: func(c *grumble.Context) error {
			return ctx.DtxActAbort(c.Args.String("path"), c.Args.String("dtx_id"))
		},
		Completer: nil,
	})
	// Command: feature
	app.AddCommand(&grumble.Command{
		Name:    "feature",
		Aliases: nil,
		Help:    "Manage VOS pool features",
		LongHelp: `Manage VOS pool features. Exactly one of --enable, --disable, or --show must be provided.
If --db_path is provided, a VOS file path must also be given as a positional argument.` + poolLifecycleCmdHelpNote,
		HelpGroup: "vos",
		Flags: func(f *grumble.Flags) {
			f.String("e", "enable", "", "Enable VOS pool features")
			f.String("d", "disable", "", "Disable VOS pool features")
			f.String("p", "db_path", "", "Path to the sys db")
			f.Bool("s", "show", false, "Show current features")
		},
		Args: func(a *grumble.Args) {
			a.String("path", "Optional, Path to the VOS file", grumble.Default(""))
		},
		Run: func(c *grumble.Context) error {
			path := c.Args.String("path")
			dbPath := c.Flags.String("db_path")
			enable := c.Flags.String("enable")
			disable := c.Flags.String("disable")
			show := c.Flags.Bool("show")
			if path == "" && dbPath != "" {
				return fmt.Errorf(vosPathMissErr)
			}
			if !onlyOne(enable != "", disable != "", show) {
				return fmt.Errorf(featureOnlyOneOptErr)
			}
			return ctx.Feature(path, dbPath, enable, disable, show)
		},
		Completer: featureCompleter,
	})
	// Command: rm_pool
	app.AddCommand(&grumble.Command{
		Name:      "rm_pool",
		Aliases:   nil,
		Help:      "Remove a VOS pool file.",
		LongHelp:  "Remove a VOS pool file." + poolLifecycleCmdHelpNote,
		HelpGroup: "vos",
		Flags: func(f *grumble.Flags) {
			f.String("p", "db_path", "", "Path to the sys db")
		},
		Args: func(a *grumble.Args) {
			a.String("path", "Path to the VOS file")
		},
		Run: func(c *grumble.Context) error {
			return ctx.RmPool(c.Args.String("path"), c.Flags.String("db_path"))
		},
		Completer: rmPoolCompleter,
	})
	// Command: dtx_act_discard_invalid
	app.AddCommand(&grumble.Command{
		Name:      "dtx_act_discard_invalid",
		Aliases:   nil,
		Help:      "Discard the active DTX entry's records if invalid.",
		LongHelp:  "",
		HelpGroup: "vos",
		Args: func(a *grumble.Args) {
			a.String("path", "VOS tree path to a container.")
			a.String("dtx_id", "DTX id of the entry to validate or 'all' to validate all active DTX entries.")
		},
		Run: func(c *grumble.Context) error {
			return ctx.DtxActDiscardInvalid(c.Args.String("path"), c.Args.String("dtx_id"))
		},
		Completer: nil,
	})
	// Command: dev_list
	app.AddCommand(&grumble.Command{
		Name:      "dev_list",
		Help:      "List all devices",
		LongHelp:  "List all devices." + poolLifecycleCmdHelpNote,
		HelpGroup: "vos",
		Flags: func(f *grumble.Flags) {
			f.String("p", "db_path", "", "Path to the sys db.")
		},
		Run: func(c *grumble.Context) error {
			return ctx.DevList(c.Flags.String("db_path"))
		},
		Completer: nil,
	})
	// Command dev_replace
	app.AddCommand(&grumble.Command{
		Name:      "dev_replace",
		Help:      "Replace an old device with a new unused device",
		LongHelp:  "Replace an old device with a new unused device." + poolLifecycleCmdHelpNote,
		HelpGroup: "vos",
		Flags: func(f *grumble.Flags) {
			f.String("p", "db_path", "", "Path to the sys db.")
		},
		Args: func(a *grumble.Args) {
			a.String("old_dev", "Old device UUID.")
			a.String("new_dev", "New device UUID.")
		},
		Run: func(c *grumble.Context) error {
			return ctx.DevReplace(c.Flags.String("db_path"), c.Args.String("old_dev"), c.Args.String("new_dev"))
		},
		Completer: nil,
	})
	// Command dtx_stat
	app.AddCommand(&grumble.Command{
		Name:      "dtx_stat",
		Aliases:   nil,
		Help:      "Stat on DTX entries",
		LongHelp:  "Print statistic on the DTX entries",
		HelpGroup: "vos",
		Flags: func(a *grumble.Flags) {
			a.Bool("d", "details", false, "Show detailed time related stats.")
		},
		Args: func(a *grumble.Args) {
			a.String("path", "Optional, VOS tree path of a container to query.", grumble.Default(""))
		},
		Run: func(c *grumble.Context) error {
			return ctx.DtxStat(c.Args.String("path"), c.Flags.Bool("details"))
		},
		Completer: nil,
	})
	// Command prov_mem
	app.AddCommand(&grumble.Command{
		Name:      "prov_mem",
		Help:      "Prepare the memory environment for md-on-ssd mode",
		LongHelp:  "Prepare the memory environment for md-on-ssd mode." + poolLifecycleCmdHelpNote,
		HelpGroup: "vos",
		Flags: func(f *grumble.Flags) {
			f.String("p", "db_path", "", "Path to the sys db.")
			f.Uint("s", "tmpfs_size", 0, "Specify tmpfs size(GiB) for mount. By default, The total size of all VOS files will be used")
		},
		Args: func(a *grumble.Args) {
			a.String("tmpfs_mount", "Path to the tmpfs mountpoint.")
		},
		Run: func(c *grumble.Context) error {
			return ctx.ProvMem(c.Flags.String("db_path"), c.Args.String("tmpfs_mount"), c.Flags.Uint("tmpfs_size"))
		},
		Completer: nil,
	})
	// Command dtx_aggr
	app.AddCommand(&grumble.Command{
		Name:      "dtx_aggr",
		Aliases:   nil,
		Help:      "Aggregate DTX entries",
		LongHelp:  "Aggregate DTX entries until a given aggregation commit time or date",
		HelpGroup: "vos",
		Args: func(a *grumble.Args) {
			a.String("path", "Optional, VOS tree path of a container to aggregate.", grumble.Default(""))
		},
		Flags: func(f *grumble.Flags) {
			f.Uint64("t", "cmt_time", math.MaxUint64, "Max aggregation committed time in seconds")
			f.String("d", "cmt_date", "", "Max aggregation committed date (format '1970-01-01 00:00:00')")
		},
		Run: func(c *grumble.Context) error {
			cmtTime := c.Flags.Uint64("cmt_time")
			cmtDate := c.Flags.String("cmt_date")
			if cmtTime != math.MaxUint64 && cmtDate != "" {
				return fmt.Errorf(dtxAggrMutuallyExclusiveErr)
			}
			if cmtTime == math.MaxUint64 && cmtDate == "" {
				return fmt.Errorf(dtxAggrRequiredOptErr)
			}
			return ctx.DtxAggr(c.Args.String("path"), cmtTime, cmtDate)
		},
		Completer: nil,
	})
	// Command csum_dump
	app.AddCommand(&grumble.Command{
		Name:    "csum_dump",
		Aliases: nil,
		Help:    "Dump visible checksum(s)",
		LongHelp: `Dump visible checksum(s) to the screen or in a file.  The vos
path must be complete, including the akey and, for an array value, the extent.
If a path to a file was provided then the value(s) will be written to the
file, else it will be printed to the screen.
The --epoch flag selects which version of the checksum to dump: for a single
value akey it selects the value visible at or before that epoch, and for an
array value it defines the maximal epoch of the visible record extent to
select`,
		HelpGroup: "vos",
		Args: func(a *grumble.Args) {
			a.String("path", "VOS tree path to dump.")
			a.String("dst", "Optional, file path to dump the value to.", grumble.Default(""))
		},
		Flags: func(f *grumble.Flags) {
			f.Uint64("e", "epoch", math.MaxUint64, "Maximal epoch of the checksum value to select.")
		},
		Run: func(c *grumble.Context) error {
			return ctx.CsumDump(c.Args.String("path"), c.Args.String("dst"), c.Flags.Uint64("epoch"))
		},
		Completer: nil,
	})
	// Command csum_check
	app.AddCommand(&grumble.Command{
		Name:    "csum_check",
		Aliases: nil,
		Help:    "Check visible checksum(s) against the stored data",
		LongHelp: `Recompute the checksum(s) of the value at the vos path and compare them with the
ones stored on disk. The vos path must be complete, including the akey and, for
an array value, the extent. The --epoch flag selects the version to check, as
for csum_dump. By default only corrupted entries are printed, so a clean check
prints nothing; entries without a stored checksum cannot be verified and are
only shown with --verbose. The command fails if a corruption is detected.`,
		HelpGroup: "vos",
		Args: func(a *grumble.Args) {
			a.String("path", "VOS tree path to check.")
		},
		Flags: func(f *grumble.Flags) {
			f.Uint64("e", "epoch", math.MaxUint64, "Maximal epoch of the checksum value to select.")
			f.Bool("v", "verbose", false, "Print every checksum entry, not just corrupted ones.")
		},
		Run: func(c *grumble.Context) error {
			return ctx.CsumCheck(c.Args.String("path"), c.Flags.Uint64("epoch"), c.Flags.Bool("verbose"))
		},
		Completer: nil,
	})
	// Command: wal_open
	app.AddCommand(&grumble.Command{
		Name:    "wal_open",
		Aliases: nil,
		Help:    "Open the WAL of the MD-on-SSD VOS target at <path> without replaying it",
		LongHelp: `Open the WAL of the MD-on-SSD VOS target at <path> without replaying it. Only the
meta and WAL blobs of the target are opened through the BIO layer: the VOS pool itself is not
opened, so the WAL content is left untouched and can be inspected as it is on the device. The
path <path> has the same format as for 'open' ([/db_path/]<pool-uuid>/(vos-N|rdb-pool)); the
VOS file itself does not need to exist. A WAL session is exclusive with an opened pool: 'open'
and 'wal_open' cannot be used at the same time, so 'wal_open' is refused when the top-level
--vos_path/--db_path have pre-opened a pool or, with --wal, the WAL session itself. The '-w'
option allows the WAL modifying commands.` + walLifecycleCmdHelpNote,
		HelpGroup: "wal",
		Flags: func(f *grumble.Flags) {
			f.Bool("w", "write_mode", false, "Open the WAL in write mode.")
			f.String("p", "db_path", "", "Path to the sys db to open.")
		},
		Args: func(a *grumble.Args) {
			a.String("path", "Path to the VOS target whose WAL to open.")
		},
		Run: func(c *grumble.Context) error {
			return ctx.WalOpen(c.Args.String("path"), c.Flags.String("db_path"), c.Flags.Bool("write_mode"))
		},
		Completer: openCompleter,
	})
	// Command: wal_close
	app.AddCommand(&grumble.Command{
		Name:    "wal_close",
		Aliases: nil,
		Help:    "Close the currently opened WAL session",
		LongHelp: "Close the WAL session opened with 'wal_open' or pre-opened with the " +
			"top-level --wal." + walLifecycleCmdHelpNote,
		HelpGroup: "wal",
		Run: func(c *grumble.Context) error {
			return ctx.WalClose()
		},
		Completer: nil,
	})
	// Command: wal_dump_hdr
	app.AddCommand(&grumble.Command{
		Name:    "wal_dump_hdr",
		Aliases: nil,
		Help:    "Dump the header of the currently opened WAL",
		LongHelp: `Dump the header of the WAL opened with 'wal_open' or the top-level --wal: magic,
version, generation, flags, pool UUID and target ID, block size, total, used and free blocks, last
check-pointed and last committed transactions, next unused transaction ID and checksum. A
transaction ID is also printed as a sequence number and a block offset. The header was verified
when the WAL session was opened.` + walContentCmdHelpNote,
		HelpGroup: "wal",
		Run: func(c *grumble.Context) error {
			return ctx.WalDumpHdr()
		},
		Completer: nil,
	})
}
