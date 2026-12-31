# DAOS Debug Tool (ddb)

## Description

The DAOS Debug Tool (ddb) allows a user to navigate through a file in the VOS
format. It is similar to debugfs for ext2/3/4 and offers both a command line and
interactive shell mode.

## Design

DDB will be developed on top of the VOS API which already supports interacting
with a VOS file. The vos_iterate api is heavily used to iterate and navigate
over a VOS tree. Function tables/pointers are used quite a bit as well for
injecting callbacks to vos_iterate which already uses a callback approach. It
also helps support unit testing of the different layers. The user interface is
written in golang to support a richer interactive shell and cli experience. The
golang code wraps c functions which do the heavy lifting of the command.

### Layers

The primary layers for the application are:

#### CLI / User interface

The golang interface which handles parsing most of the user input. The
github.com/jessevdk/go-flags module handles the user input from the command
line. This includes determining if the -f option is passed and if a
path to a vos file was supplied.

The github.com/desertbit/grumble module handles the execution of the commands,
whether from interactive mode or from the -f value. It also supplies
the interactive mode, managing history, input keys, etc.

The golang code also calls the c code functions to initialize daos and vos.

#### ddb commands (sub commands)

The implementation of the individual commands that ddb supports. It
receives a command's options/arguments as a well defined structure (fields of
which are set by ddb). It interacts with a ddb/vos adapter layer for using the
VOS api.

### ddb vos (dv_)

This layer will adapt the needs of the ddb commands to the current VOS API
implementation, making the VOS interaction a bit nicer for ddb.

## Limitations

### SPDK re-initialization

Unlike daos_engine, which initializes SPDK only once during the lifetime of the
process, ddb allows the user to run multiple pool-lifecycle commands (`open`,
`rm_pool`, `feature`, `dev_list`, `dev_replace`, `prov_mem`, `smd_sync`) or
`wal_open` in the same interactive session or by providing a sequence of
commands via `-f`, each potentially triggering its own `vos_self_init()` and
SPDK initialization. SPDK does not support being re-initialized within the same
process: its re-init path only rescans the PCI bus and never rebuilds the DPDK
memory/address-translation tables torn down by the previous `vos_self_fini()`.
This is unsafe for any pool backed by an NVMe device (i.e. whose `db_path` has a
`daos_nvme.conf`), with or without VMD. `smd_sync` is always treated as
NVMe-backed, since its SPDK config comes from a separate `nvme_conf` argument
rather than `db_path`.

`src/utils/ddb/ddb_spdk_reinit_wa.c` enforces a "single SPDK/VOS init per
process for NVMe-backed pools" rule to turn that unsafe sequence into a clean,
actionable error instead of letting ddb crash. Pools with no `daos_nvme.conf`
(pure PMEM) never touch SPDK and are unaffected. This is a workaround, not a
fix, for a limitation in SPDK's initialization model; it can be removed once
the underlying issue is properly resolved.

> **Note (developers only):** in non-release builds (i.e. when
> `DAOS_BUILD_RELEASE` is not defined), setting `DAOS_DDB_ALLOW_SPDK_REINIT`
> in the environment unconditionally bypasses this guard. This is a
> diagnostic-only escape hatch, not a supported workflow, meant to let a
> developer deliberately retry the unsafe sequence against real hardware to
> check whether a newer SPDK/DPDK version has actually fixed the underlying
> re-initialization limitation. It is compiled out of release builds and is
> intentionally not mentioned in the man page or `ddb`'s interactive/`-h`
> help output.

## Help and Usage

```
$ ddb -h
Usage:
  ddb [OPTIONS] [vos_file_path] [ddb_command] [ddb_command_args...]

The DAOS Debug Tool (ddb) allows a user to navigate through and modify
a file in the VOS format. It offers both a command line and interactive
shell mode. If neither a single command or '-f' option is provided, then
the tool will run in interactive mode. In order to modify the VOS file,
the '-w' option must be included. If supplied, the VOS file supplied in
the first positional parameter will be opened before commands are executed.

Many of the commands take a vos tree path. The format for this path
is [cont]/[obj]/[dkey]/[akey]/[extent].
- cont - the full container uuid.
- obj - the object id.
- keys (akey, dkey) - there are multiple types of keys
-- string keys are simply the string value. If the size of the
key is greater than strlen(key), then the size is included at
the end of the string value. Example: 'akey{5}' is the key: akey
with a null terminator at the end.
-- number keys are formatted as '{[type]: NNN}' where type is
'uint8, uint16, uint32, or uint64'. NNN can be a decimal or
hex number. Example: '{uint32: 123456}'
-- binary keys are formatted as '{bin: 0xHHH}' where HHH is the hex
representation of the binary key. Example: '{bin: 0x1a2b}'
- extent for array values - in the format {lo-hi}.

To make it easier to navigate the tree, indexes can be
used instead of the path part. The index is in the format [i]. Indexes
and actual path values can be used together

Example Paths:
/3550f5df-e6b1-4415-947e-82e15cf769af/939000573846355970.0.13.1/dkey/akey/[0-1023]
[0]/[1]/[2]/[1]/[9]
/[0]/939000573846355970.0.13.1/[2]/akey{5}/[0-1023]


Application Options:
      --debug             enable debug output
  -w, --write_mode        Open the vos file in write mode.
  -f, --cmd_file=         Path to a file containing a sequence of ddb commands to execute.
  -p, --db_path=          Path to the sys db.
  -v, --version           Show version

Help Options:
  -h, --help              Show this help message
```

### Interactive mode help

```
$ help

Commands:
  clear    clear the screen
  exit     exit the shell
  help     use 'help [command]' for command help
  quit, q  exit the shell
  version  Print ddb version

smd
  smd_sync  Restore the SMD file with backup from blob

vos
  close                    Close the currently opened vos pool shard
  csum_check               Check visible checksum(s) against the stored data
  csum_dump                Dump visible checksum(s)
  dev_list                 List all devices
  dev_replace              Replace an old device with a new unused device
  dtx_act_abort            Mark the active dtx entry as aborted
  dtx_act_commit           Mark the active dtx entry as committed
  dtx_act_discard_invalid  Discard the active DTX entry's records if invalid.
  dtx_aggr                 Aggregate DTX entries
  dtx_cmt_clear            Clear the dtx committed table
  dtx_dump                 Dump the dtx tables
  dtx_stat                 Stat on DTX entries
  feature                  Manage vos pool features
  ilog_clear               Remove all the ilog entries
  ilog_commit              Process the ilog
  ilog_dump                Dump the ilog
  ls                       List containers, objects, dkeys, akeys, and values
  open                     Opens the vos file at <path>
  prov_mem                 Prepare the memory environment for md-on-ssd mode
  rm                       Remove a branch of the VOS tree.
  rm_pool                  Remove a vos pool.
  superblock_dump          Dump the pool superblock information
  value_dump               Dump a value
  value_load               Load a value to a vos path.
  vea_dump                 Dump information from the vea about free regions
  vea_update               Alter the VEA tree to mark a region as free.

wal
  wal_close     Close the currently opened WAL session
  wal_dump_hdr  Dump the header of the currently opened WAL
  wal_open      Open the WAL of the MD-on-SSD VOS target at <path> without replaying it
```

### Pool-content commands vs. pool-lifecycle commands

ddb's subcommands fall into two categories:

**Pool-content commands** (`ls`, `rm`, `value_dump`, and most others) operate on the content of an
already-open VOS pool. When one of these is given as a single command or run from a `-f` command
file, the VOS file is opened before the command executes, using the top-level `--vos_path`/
`--db_path`.

**Pool-lifecycle commands** (`open`, `close`, `feature`, `rm_pool`, `dev_list`, `dev_replace`,
`prov_mem`, `smd_sync`) manage the VOS pool's own open/close/remove/replace lifecycle themselves,
so ddb does not pre-open a pool for them. When one of these is given as a single bare command
directly on the command line, `--vos_path`/`--db_path` are **not accepted**: ddb returns an error
and the path must be provided directly to the command instead (see its own `--help`). For example:

```bash
# Rejected: rm_pool manages its own pool lifecycle and does not accept the top-level flags
# as a bare command.
ddb --db_path /path/to/sys/db --vos_path /path/to/vos-0 rm_pool

# Works: provide rm_pool's own db_path flag and path argument directly.
ddb rm_pool --db_path /path/to/sys/db /path/to/vos-0
```

In interactive mode or when running a `-f` command file, `--vos_path`/`--db_path` are accepted: they
only ever drive the one-time initial auto-open, and it is up to the user to close the pre-opened
pool (or target a different one) before running a pool-lifecycle command from within that session or
file that requires it to be closed. A pool still open when ddb exits is closed automatically.

The WAL commands (`wal_open`, `wal_close`, `wal_dump_hdr`) do not belong to either category: they
manage or inspect a WAL session, not a pool. With the top-level `--wal` option,
`--vos_path`/`--db_path` pre-open such a WAL session instead of a pool (see
[WAL inspection commands](#wal-inspection-commands)).

## `prov_mem` command

```
Prepare the memory environment for md-on-ssd mode

Usage:
  prov_mem [flags] tmpfs_mount

Args:
  tmpfs_mount  string    Path to the tmpfs mountpoint.

Flags:
  -h, --help               display help
  -p, --db_path string     Path to the sys db. This command manages its own pool lifecycle and
                           does not accept the top-level --vos_path/--db_path as a bare command;
                           see "Pool-content commands vs. pool-lifecycle commands" above.
  -s, --tmpfs_size uint    Specify tmpfs size(GiB) for mount. By default, the total size of all VOS files will be used.
```

### Description

This command is used when working with DAOS in md-on-ssd (metadata-on-SSD) mode. It:

1. Verifies the system is running in MD-on-SSD mode.
2. Creates a tmpfs mount at the specified path (if not already mounted).
3. Sets up the necessary directory structure.
4. Recreates VOS pool target files on the tmpfs mount.

### Examples

**Note**: The user you use have to have access to specified resources and be able to mount(2).

```bash
# Prepare memory environment with auto-calculated tmpfs size
ddb prov_mem --db_path /path/to/sys/db /mnt/tmpfs

# Prepare memory environment with specific tmpfs size of 16 GiB
ddb prov_mem --db_path /path/to/sys/db -s 16 /mnt/tmpfs
```

### Notes

- The `tmpfs_mount` path must not already be a mount point; otherwise, the command will fail with a "busy" error. 
- If `tmpfs_size` is not specified, the size will be automatically calculated based on the total size of all VOS files. 
- This command requires the system to be configured for MD-on-SSD mode.
- `db_path` used to be a positional argument (`ddb prov_mem <db_path> <tmpfs_mount>`); it is now
  a `-p`/`--db_path` flag, consistent with the other pool-lifecycle commands (`open`, `feature`,
  `rm_pool`, `dev_list`, `dev_replace`, `smd_sync`).

## WAL inspection commands

In MD-on-SSD mode, every VOS target (`vos-N` file or the `rdb-pool` of a pool) is backed by a
meta blob and a Write-Ahead Log (WAL) blob on the NVMe devices. When a pool is opened, VOS replays
the WAL transactions committed since the last checkpoint onto the meta blob before the pool can
be used. The WAL commands let a user look at the WAL **as it is on the device**, without
triggering this replay:

```
wal_open      Open the WAL of the MD-on-SSD VOS target at <path> without replaying it
wal_close     Close the currently opened WAL session
wal_dump_hdr  Dump the header of the currently opened WAL
```

A WAL session is started either by `wal_open` or, before the first command runs, by ddb itself
with the top-level `--wal` option (see
[Pre-opening a WAL session with `--wal`](#pre-opening-a-wal-session-with---wal)).

### WAL-lifecycle commands

`wal_open` and `wal_close` are the **WAL-lifecycle commands**: they manage a WAL session, not a
pool. As for the pool-lifecycle commands, when one of them is given as a single bare command
directly on the command line, `--vos_path`/`--db_path` are **not accepted**: ddb returns an error
and the arguments must be provided directly to the command instead (see its own `--help`). For
example:

```bash
# Rejected: wal_open manages its own WAL session and does not accept the top-level flags
# as a bare command.
ddb --db_path /path/to/sys/db --vos_path /path/to/vos-0 wal_open

# Works: provide wal_open's own db_path flag and path argument directly.
ddb wal_open --db_path /path/to/sys/db /path/to/vos-0
```

### Pre-opening a WAL session with `--wal`

In interactive mode and when running a `-f` command file, the top-level `--vos_path`/`--db_path`
pre-open a pool or a WAL session before the first command runs, depending on `--wal`:

- Without `--wal`: a **pool**, as `open` does. The WAL commands cannot then be used: `wal_open` is
  refused while a pool is open. Closing the pool first (with `close`) does not help if it is
  NVMe-backed: SPDK can be initialized only once per ddb process and opening the pool has already
  initialized it, so `wal_open` is still refused (see
  [SPDK re-initialization](#spdk-re-initialization)).
- With `--wal`, which requires `--vos_path`: a **WAL session**, exactly as `wal_open` does. The
  commands that follow then find the session open: `wal_open` is not needed (and refused),
  `wal_close` ends it, and the pool-content commands cannot be used, as no pool is open.

So, to inspect a WAL, either run `wal_open` in a ddb process started without
`--vos_path`/`--db_path`, or pre-open the session with `--wal`, but do not combine them. What is
still open when ddb exits is closed automatically.

```bash
# Pre-open the WAL session of a target for an interactive session
ddb --wal --db_path /path/to/sys/db --vos_path /path/to/vos-0

# Pre-open it for the commands of a command file
ddb --wal --db_path /path/to/sys/db --vos_path /path/to/vos-0 -f /path/to/cmd_file

# Pre-open it for a single WAL-content command
ddb --wal --db_path /path/to/sys/db --vos_path /path/to/vos-0 wal_dump_hdr
```

The **WAL-content commands** are the commands acting on an open WAL session (`wal_dump_hdr`). When
`--wal` is given with a single bare command, this command must be a WAL-content command: any other
command is rejected before anything is opened. Conversely, a WAL-content command given as a single
bare command is rejected without `--wal`; only its `--help` is served, when `--vos_path` is not
given.

### `wal_open` command

```
Usage:
  wal_open [flags] path

Args:
  path  string    Path to the VOS target whose WAL to open.

Flags:
  -p, --db_path    string    Path to the sys db to open.
  -h, --help                 display help
  -w, --write_mode           Open the WAL in write mode.
```

`wal_open` initializes the standalone VOS/BIO environment (like `open` does) and opens only the
meta and WAL blobs of the target through the BIO layer: the VOS pool itself is never opened. The
path has the same format as for `open` (`[/db_path/]<pool-uuid>/(vos-N|rdb-pool)`); the VOS file
itself does not need to exist on the tmpfs, so `prov_mem` is not required beforehand. The
`-w`/`--write_mode` flag is reserved for the WAL modifying commands.

### `wal_close` command

```
Usage:
  wal_close [flags]
```

Ends the WAL session started with `wal_open` or pre-opened with the top-level `--wal`. A WAL session
that is still open when ddb exits is closed automatically.

### `wal_dump_hdr` command

```
Usage:
  wal_dump_hdr [flags]
```

Prints the header of the WAL of the session, one field per line:

```
Magic: 0xaf202209
Version: 2
Generation: 3049215994
Flags: 0x0
Compat Flags: 0x0
Pool UUID: 3550f5df-e6b1-4415-947e-82e15cf769af
Target ID: 0
Block Size: 4KB
Total Blocks: 131071
Used Blocks: 155
Free Blocks: 130916
Checkpoint ID: 0 (seq: 0, off: 0)
Checkpoint Blocks: 0
Commit ID: 154 (seq: 0, off: 154)
Commit Blocks: 1
Next Unused ID: 155 (seq: 0, off: 155)
Checksum: 0x12bdb24b
```

- The header was verified when the session was opened (magic, version, checksum and content): it
  is printed as it is on the device.
- `Flags` are decoded: `NO_TAIL` means that the transactions have no tail checksum.
- A transaction ID is a 32-bit sequence number, increased each time the WAL wraps, over the 32-bit
  block offset of the transaction: it is printed raw and decoded.
- `Checkpoint ID` and `Commit ID` are the last check-pointed and the last committed transactions,
  with their sizes in blocks. `Used Blocks` counts the blocks of the transactions not
  check-pointed yet, which the next open of the pool replays.

### Examples

```bash
# Dump the WAL header of a target with a command file
cat > /tmp/wal.ddb <<EOC
wal_open -p /mnt/daos/daos_sys /mnt/daos/3550f5df-e6b1-4415-947e-82e15cf769af/vos-0
wal_dump_hdr
wal_close
EOC
ddb -f /tmp/wal.ddb

# The same with a single command
ddb --wal -p /mnt/daos/daos_sys -s /mnt/daos/3550f5df-e6b1-4415-947e-82e15cf769af/vos-0 \
    wal_dump_hdr

# The RDB of a pool also has a WAL
ddb wal_open -p /mnt/daos/daos_sys /mnt/daos/3550f5df-e6b1-4415-947e-82e15cf769af/rdb-pool
```

### Notes

- A WAL session is exclusive with an opened pool: `open` is rejected while a WAL session is open
  and `wal_open` is rejected while a pool is open. `wal_close` (or `close`) must be run first.
- Only one WAL session can be open at a time; `wal_close` or `wal_dump_hdr` without a session is
  an error (`DER_NO_HDL`).
- Like the pool-lifecycle commands, `wal_open` is subject to the SPDK re-initialization
  limitation described above: a second `wal_open` in the same ddb process is refused once the
  SPDK/VOS environment has been torn down by `wal_close` (or by `close`, `rm_pool`, ...).
- `wal_open` fails with `DER_NOTAPPLICABLE` on a PMEM target (no WAL), and with `DER_NONEXIST`
  when the sys db at `db_path` has no meta/WAL blob for the target.
- `wal_open` validates the meta and WAL headers (magic, version, checksum and content) and fails
  with `DER_UNINIT`, `DER_DF_INCOMPT` or `DER_CSUM` when they are invalid, and with `DER_DF_INVAL`
  when they are valid but inconsistent; such a header will be repairable with the
  `wal_repair_hdr` command (not available yet).
- `wal_open` never writes to the target: the headers are verified read-only before the WAL
  session is opened, and a version 1 header is refused with `DER_DF_INCOMPT` instead of being
  upgraded to version 2.
