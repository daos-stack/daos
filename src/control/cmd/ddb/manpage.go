//
// Copyright 2025-2026 Hewlett Packard Enterprise Development LP
//
// SPDX-License-Identifier: BSD-2-Clause-Patent
//

package main

import (
	"fmt"
	"io"
	"os"

	"github.com/desertbit/grumble"
	"github.com/jessevdk/go-flags"
	"github.com/pkg/errors"
)

const manMacroSection = `." Miscellaneous Helper macros
.de Sp " Vertical space (when we can't use .PP)
.if t .sp .5v
.if n .sp
..
.de Vb " Begin verbatim text
.ft CW
.nf
.ne \$1
..
.de Ve " End verbatim text
.ft R
.fi
..
." ========================================================================
."`

const manArgsHeader = `.SH ARGUMENTS
.SS Application Arguments`

const manCmdsHeader = `.SH COMMANDS
.SS Available Commands`

const manPathSection = `.SH PATH
.SS VOS Tree Path
Many of the commands take a VOS tree path. The format for this path is [cont]/[obj]/[dkey]/[akey]/[extent].
.TP
.B cont
The full container uuid.
.TP
.B obj
The object id.
.TP
.B keys (akey, dkey)
There are multiple types of keys:
.RS
.IP "*" 4
.B string keys
are simply the string value. If the size of the key is greater than strlen(key), then
the size is included at the end of the string value. Example: 'akey{5}' is the key: akey with a null
terminator at the end.
.IP "*" 4
.B number keys
are formatted as '{[type]: NNN}' where type is 'uint8, uint16, uint32, or uint64'. NNN
can be a decimal or hex number. Example: '{uint32: 123456}'
.IP "*" 4
.B binary keys
are formatted as '{bin: 0xHHH}' where HHH is the hex representation of the binary key.
Example: '{bin: 0x1a2b}'
.RE
.TP
.B extent
For array values in the format {lo-hi}.
.SS Index Tree Path
.RE
To make it easier to navigate the tree, indexes can be used instead of the path part. The index is
in the format [i]. Indexes and actual path values can be used together.
.SS Path Examples
VOS tree path examples:
.sp
.EX
    /3550f5df-e6b1-4415-947e-82e15cf769af/939000573846355970.0.13.1/dkey/akey/[0\-1023]
.EE
.sp
Index tree path examples:
.sp
.EX
    [0]/[1]/[2]/[1]/[9]
.EE
.sp
Mixed tree path examples:
.sp
.EX
    /[0]/939000573846355970.0.13.1/[2]/akey{5}/[0\-1023]
.EE
.sp`

const manLoggingSection = `.SH LOGGING
The Go CLI and the C engine use separate logging systems with different log levels.
The \fI--debug=<log level>\fR option sets the log level for both systems to the closest matching
levels. The available log levels are: \fBTRACE\fR, \fBDEBUG\fR (or \fBDBUG\fR), \fBINFO\fR,
\fBNOTICE\fR (or \fBNOTE\fR), \fBWARN\fR, \fBERROR\fR (or \fBERR\fR), \fBCRIT\fR, \fBALRT\fR,
\fBFATAL\fR (or \fBEMRG\fR), and \fBEMIT\fR. The default log level is \fBERROR\fR.

Logs can be redirected to a file using the \fI--log_dir=<path>\fR option. Note that \fBERROR\fR
and above are always printed to the console, even when \fI--log_dir\fR is set.`

const manPoolLifecycleSection = `.SH POOL-CONTENT VS. POOL-LIFECYCLE COMMANDS
.SS Overview
ddb's subcommands fall into two categories, based on how the top-level \fI--vos_path\fR/
\fI--db_path\fR options apply to them.
.PP
\fBPool-content commands\fR (\fBls\fR, \fBrm\fR, \fBvalue_dump\fR, and most others) operate on
the content of an already-open VOS pool. When one of these is given as a single command or run
from a \fI-f\fR command file, the VOS file is opened before the command executes, using the
top-level \fI--vos_path\fR/\fI--db_path\fR.
.PP
\fBPool-lifecycle commands\fR (\fBopen\fR, \fBclose\fR, \fBfeature\fR, \fBrm_pool\fR,
\fBdev_list\fR, \fBdev_replace\fR, \fBprov_mem\fR, \fBsmd_sync\fR) manage the VOS pool's own
open/close/remove/replace lifecycle themselves, so ddb does not pre-open a pool for them. When
one of these is given as a single bare command directly on the command line, \fI--vos_path\fR/
\fI--db_path\fR are \fBnot accepted\fR: ddb returns an error and the path must be provided
directly to the command instead (see its own \fI--help\fR).
.PP
In interactive mode or when running a \fI-f\fR command file, \fI--vos_path\fR/\fI--db_path\fR are
accepted: they only ever drive the one-time initial auto-open, and it is up to the user to close the
pre-opened pool (or target a different one) before running a pool-lifecycle command from within that
session or file that requires it to be closed. A pool still open when ddb exits is closed
automatically.
.PP
The WAL commands (\fBwal_open\fR, \fBwal_close\fR, \fBwal_dump_hdr\fR) do not belong to either
category: they manage or inspect a WAL session, not a pool. With the top-level \fI--wal\fR option,
\fI--vos_path\fR/\fI--db_path\fR pre-open such a WAL session instead of a pool (see the WAL
INSPECTION section).
.SS Examples
Rejected: \fBrm_pool\fR manages its own pool lifecycle and does not accept the top-level flags
as a bare command.
.sp
.EX
    ddb --db_path /path/to/sys/db --vos_path /path/to/vos-0 rm_pool
.EE
.sp
Works: provide \fBrm_pool\fR's own db_path flag and path argument directly.
.sp
.EX
    ddb rm_pool --db_path /path/to/sys/db /path/to/vos-0
.EE
.sp`

const manMdOnSsdSection = `.SH MD-ON-SSD MODE
.SS Overview
The MD-on-SSD workflow differs from PMEM mode. In PMEM mode, mount points are permanently
mounted and VOS files are created directly on PMEM devices. In MD-on-SSD mode, VOS files and
other DAOS metadata reside permanently on NVMe devices and must be recreated on a tmpfs mount
before ddb commands can operate on them.
.PP
The \fBprov_mem\fR command prepares the memory environment for ddb in MD-on-SSD mode. It
recreates the VOS files on the specified tmpfs mount so that ddb commands can be run against
them. Any modifications are automatically synced back to the NVMe devices; once finished, the
tmpfs mount can simply be unmounted to free memory.
.PP
.SS Synopsis
.Vb 1
\&    prov_mem [flags] tmpfs_mount
.Ve
.SS Description
This command performs the following steps:
.IP "1." 4
Verifies the system is running in MD-on-SSD mode.
.IP "2." 4
Creates a tmpfs mount at the specified path (if not already mounted).
.IP "3." 4
Sets up the necessary directory structure.
.IP "4." 4
Recreates VOS pool target files on the tmpfs mount.
.SS Arguments
.TP
.B tmpfs_mount
Path to the tmpfs mountpoint.
.SS Flags
.TP
.B \-p, \-\-db_path string
Path to the sys db. This command manages its own pool lifecycle and does not accept the
top-level \fI--vos_path\fR/\fI--db_path\fR as a single bare command; see the POOL-CONTENT VS.
POOL-LIFECYCLE COMMANDS section for details.
.TP
.B \-s, \-\-tmpfs_size uint
Size of the tmpfs mount in GiB. Defaults to the total size of all VOS files.
.SS Examples
Prepare the memory environment with an auto-calculated tmpfs size:
.sp
.EX
    ddb prov_mem --db_path /path/to/sys/db /mnt/tmpfs
.EE
.sp
Prepare the memory environment with a specific tmpfs size of 16 GiB:
.sp
.EX
    ddb prov_mem --db_path /path/to/sys/db -s 16 /mnt/tmpfs
.EE
.sp
.SS Notes
.IP "*" 4
The \fBtmpfs_mount\fR path must not already be a mount point; otherwise the command will fail
with a "busy" error.
.IP "*" 4
If \fBtmpfs_size\fR is not specified, it is automatically calculated from the total size of
all VOS files.
.IP "*" 4
This command requires the system to be configured for MD-on-SSD mode.`

const manSpdkReinitSection = `.SH SPDK RE-INITIALIZATION
.SS Overview
Unlike \fBdaos_engine\fR, which initializes SPDK only once during the lifetime of the process,
ddb allows several pool-lifecycle commands (and \fBwal_open\fR) to run within the same interactive
session or by providing a sequence of commands via \fI-f\fR, each potentially
performing its own SPDK/VOS initialization. SPDK does not support being
re-initialized within the same process: this is unsafe for any pool
backed by an NVMe device (i.e. whose \fIdb_path\fR has a \fBdaos_nvme.conf\fR), whether or not
it uses the VMD subsystem. \fBsmd_sync\fR is always treated as NVMe-backed, since its SPDK
config comes from a separate \fInvme_conf\fR argument rather than \fIdb_path\fR.
.PP
To avoid crashing, ddb allows only one such initialization per process: once an NVMe-backed pool
has been used by one of \fBopen\fR, \fBrm_pool\fR, \fBfeature\fR, \fBdev_list\fR,
\fBdev_replace\fR, \fBprov_mem\fR, \fBsmd_sync\fR, or \fBwal_open\fR, any later attempt by one of
these commands to initialize SPDK again for another NVMe-backed pool is refused with an error.
Pools with no \fBdaos_nvme.conf\fR (pure PMEM) never touch SPDK and are unaffected by this
limitation.
.SS Notes
.IP "*" 4
If you hit this error, restart the ddb process and run the remaining operation as a separate
invocation.
.IP "*" 4
This limitation does not apply across separate ddb process invocations, only within the same
one.`

const manWalSection = `.SH WAL INSPECTION
.SS Overview
In MD-on-SSD mode, every VOS target persists its metadata updates in a Write-Ahead Log (WAL)
stored on an NVMe device. When a pool is opened (by \fBdaos_engine\fR or by ddb's \fBopen\fR
command), the committed WAL transactions are replayed onto the metadata blob and the WAL content
is then discarded. The WAL commands give access to the WAL \fBwithout replaying it\fR: they open
only the meta and WAL blobs of a target through the BIO layer, never the VOS pool itself, so the
WAL can be examined as it is on the device.
.PP
\fBwal_open\fR starts a WAL session for the target designated by its VOS path
([/db_path/]<pool-uuid>/(vos-N|rdb-pool)); the VOS file does not need to exist on a tmpfs
mount and \fBprov_mem\fR is not required. The pool and target are resolved through the system
DB at \fIdb_path\fR, exactly as for \fBopen\fR. \fBwal_close\fR ends the session. ddb can also open
the session itself, before the first command runs, with the top-level \fI--wal\fR option (see
Pre-opening a WAL session below).
.PP
\fBwal_dump_hdr\fR prints the header of the WAL of the session: magic, version, generation, flags,
pool UUID and target ID, block size, total, used and free blocks, the last check-pointed and the
last committed transactions, the next unused transaction ID and the checksum. A transaction ID is
a 32-bit sequence number, increased each time the WAL wraps, over the 32-bit block offset of the
transaction: it is printed raw and decoded. The header was verified when the session was opened.
.PP
A WAL session and an opened pool are mutually exclusive: \fBopen\fR fails while a WAL session is
open and \fBwal_open\fR fails while a pool is open. Only one WAL session can exist at a time.
Opening a WAL session, like opening an NVMe-backed pool, uses the one SPDK initialization a ddb
process is allowed (see the SPDK RE-INITIALIZATION section): once either has been closed, no
further WAL session and no further NVMe-backed pool can be opened in the same ddb process.
.SS WAL-lifecycle commands
\fBwal_open\fR and \fBwal_close\fR are the \fBWAL-lifecycle commands\fR: they manage a WAL
session, not a pool. As for the pool-lifecycle commands, when one of them is given as a single bare
command directly on the command line, \fI--vos_path\fR/\fI--db_path\fR are \fBnot accepted\fR: ddb
returns an error and the arguments must be provided directly to the command instead (see its own
\fI--help\fR).
.sp
Rejected: \fBwal_open\fR manages its own WAL session and does not accept the top-level flags as a
bare command.
.sp
.EX
    ddb --db_path /path/to/sys/db --vos_path /path/to/vos-0 wal_open
.EE
.sp
Works: provide \fBwal_open\fR's own db_path flag and path argument directly.
.sp
.EX
    ddb wal_open --db_path /path/to/sys/db /path/to/vos-0
.EE
.sp
.SS Pre-opening a WAL session
In interactive mode and when running a \fI-f\fR command file, the top-level
\fI--vos_path\fR/\fI--db_path\fR pre-open a pool or a WAL session before the first command runs,
depending on \fI--wal\fR:
.IP "*" 4
Without \fI--wal\fR: a \fBpool\fR, as \fBopen\fR does. The WAL commands cannot then be used:
\fBwal_open\fR is refused while a pool is open. Closing the pool first (with \fBclose\fR) does not
help if it is NVMe-backed: SPDK can be initialized only once per ddb process and opening the pool
has already initialized it, so \fBwal_open\fR is still refused (see the SPDK RE-INITIALIZATION
section).
.IP "*" 4
With \fI--wal\fR, which requires \fI--vos_path\fR: a \fBWAL session\fR, exactly as \fBwal_open\fR
does. The commands that follow then find the session open: \fBwal_open\fR is not needed (and
refused), \fBwal_close\fR ends it, and the pool-content commands cannot be used, as no pool is
open.
.PP
So, to inspect a WAL, either run \fBwal_open\fR in a ddb process started without
\fI--vos_path\fR/\fI--db_path\fR, or pre-open the session with \fI--wal\fR, but do not combine
them. What is still open when ddb exits is closed automatically.
.PP
The \fBWAL-content commands\fR are the commands acting on an open WAL session
(\fBwal_dump_hdr\fR). When \fI--wal\fR is given with a single bare command, this command must be a
WAL-content command: any other command is rejected before anything is opened. Conversely, a
WAL-content command given as a single bare command is rejected without \fI--wal\fR; only its
\fI--help\fR is served, when \fI--vos_path\fR is not given.
.sp
Pre-open the WAL session of a target for an interactive session:
.sp
.EX
    ddb --wal --db_path /path/to/sys/db --vos_path /path/to/vos-0
.EE
.sp
Pre-open it for the commands of a command file:
.sp
.EX
    ddb --wal --db_path /path/to/sys/db --vos_path /path/to/vos-0 -f /path/to/cmd_file
.EE
.sp
Pre-open it for a single WAL-content command:
.sp
.EX
    ddb --wal --db_path /path/to/sys/db --vos_path /path/to/vos-0 wal_dump_hdr
.EE
.sp
.SS Notes
.IP "*" 4
The WAL commands require the system DB at \fIdb_path\fR to be configured in MD-on-SSD mode;
otherwise \fBwal_open\fR fails with a "not applicable" error.
.IP "*" 4
If the meta or WAL header of the target is invalid (bad magic, unsupported version or bad
checksum), or valid but inconsistent (its content does not describe this target and pool),
\fBwal_open\fR fails and reports which kind of check failed.
.IP "*" 4
\fBwal_open\fR never writes to the target: the headers are verified read-only before the WAL
session is opened, and a header in an older on-disk format (version 1) is refused as an
unsupported version instead of being upgraded.`

func fprintManPage(dest io.Writer, app *grumble.App, parser *flags.Parser) {
	fmt.Fprintln(dest, manMacroSection)

	parser.WriteManPage(dest)

	fmt.Fprintln(dest, manArgsHeader)
	for _, arg := range parser.Args() {
		fmt.Fprintf(dest, ".TP\n.B %s\n%s\n", arg.Name, arg.Description)
	}

	fmt.Fprintln(dest, manCmdsHeader)
	for _, cmd := range app.Commands().All() {
		if cmd.Name == "manpage" {
			continue
		}

		var cmdHelp string
		if cmd.LongHelp != "" {
			cmdHelp = cmd.LongHelp
		} else {
			cmdHelp = cmd.Help
		}
		fmt.Fprintf(dest, ".TP\n.B %s\n%s\n", cmd.Name, cmdHelp)
	}

	fmt.Fprintln(dest, manPoolLifecycleSection)

	fmt.Fprintln(dest, manPathSection)

	fmt.Fprintln(dest, manMdOnSsdSection)

	fmt.Fprintln(dest, manSpdkReinitSection)

	fmt.Fprintln(dest, manWalSection)

	fmt.Fprint(dest, manLoggingSection)
}

// addManPageCommand registers the 'manpage' grumble command with the app.
// When executed, it generates a man page in groff format, writing to stdout
// or to the file specified via the --output flag.
func addManPageCommand(app *grumble.App, p *flags.Parser) {
	app.AddCommand(&grumble.Command{
		Name:      "manpage",
		Help:      "Generate an application man page in groff format.",
		LongHelp:  "Generate an application man page in groff format. This command is used internally to generate the man page for the application and is not intended for general use.",
		HelpGroup: "",
		Flags: func(a *grumble.Flags) {
			a.String("o", "output", "", "Output file for the man page. If not provided, the man page will be printed to stdout.")
		},
		Run: func(c *grumble.Context) error {
			dest := os.Stdout
			if c.Flags.String("output") != "" {
				fd, err := os.Create(c.Flags.String("output"))
				if err != nil {
					return errors.Wrapf(err, "Error creating file %q", c.Flags.String("output"))
				}
				defer func() {
					err = fd.Close()
					if err != nil {
						fmt.Fprintf(os.Stderr, "Error closing file %q: %s\n", c.Flags.String("output"), err)
					}
				}()
				dest = fd
			}

			fprintManPage(dest, app, p)
			return nil
		},
		Completer: nil,
	})
}
