# Experimental GPU namespace client

The namespace client performs **component lookup/open, exclusive file create,
mkdir, readdir/rewind and close**, plus positional I/O through those handles, from a GPU-owned request queue against the existing CPU
DAOS object protocol. It does not use a CPU request service or modify the
server protocol. This is an initial namespace subset, not the full libdfs API.

## Setup and requests

Include `namespace_host.h` on the host and `namespace.cuh` in CUDA code. Call
`namespace_client_create(dfs, config, local_ipv4, options, stream,
handle_capacity, oid_count, &owner, &device, buffers, count)` during host setup.
The last two arguments are optional for metadata/control-only use. Register up
to 63 application GPU buffers; their indices are used by subsequent file I/O.
Payload allocations and the mounted DFS, pool and container must remain live
until client destruction succeeds. Setup
reserves one OID lease and prepares the topology, connections, registrations
and serializer manifests. There is no host progress loop during GPU requests.

The root handle is `1u << 16`. Submit `namespace_request` with a parent handle,
a single component of 1–255 bytes, and `opcode::lookup`, `opcode::create` or
`opcode::mkdir`. Create is exclusive: an existing name returns
`status::backend` with `backend_rc == -DER_EXIST`. Missing lookup returns
`-DER_NONEXIST`. These expected conditional errors do not poison the transport.
The permission bits argument applies only to create/mkdir; credentials are
captured from the setup process. Embedded NUL, slash, `.` and `..` are rejected.
There is no symlink resolution or automatic path walking. Open an existing
component with lookup, which returns a new generation-tagged namespace handle.

One GPU owner calls `progress(device)` while producers use separate lanes.
Poll/release tickets through `*device.engine->queue`. Successful lookup/create/
mkdir returns a handle in `result.value`. `namespace_close` retires the handle;
stale generations are rejected, and wrapped generations are never reused.
The root handle cannot be closed. File handles can be passed directly to
`file_io`, `file_control`, `file_resize` and `file_punch` using this same queue.
These are mount-access handles; per-open access flags are not implemented. Handle-table or OID-lease exhaustion is
explicit. A failed or canceled create consumes its allocated OID permanently.

Directory entries use the real DFS layout-v3 `DFS_INODE` byte-array record,
conditional dkey fetch/insert and synchronous DTX update flags. File and
namespace request manifests are produced by actual CPU serializers; device
code rebinds detached manifests using discovered OID/shard offsets. The Linux
inode layout is checked during setup. Inherited chunk sizes are retained;
class overrides incompatible with the reserved lease return unsupported.

## File I/O through GPU-opened handles

Use the generation-tagged value returned by lookup/create as the `file`
argument of the existing request helpers. For example, from a GPU owner:

```cpp
file_io(*device.engine->queue, lane, opcode::write, file,
        file_offset, buffer_index, buffer_offset, length, ticket);
```

Continue `progress(device)` and poll/release the ticket through that same
queue. Successful completion reports transferred bytes; read stops at EOF,
pre-zeroes holes only before EOF and leaves the buffer tail untouched. Size
and modification epoch come from `file_control(..., opcode::stat, ...)`.
Sync is an ordered completion barrier, not a filesystem-wide flush. Existing
libdfs truncate/punch semantics and concurrent-writer restrictions still apply.

The bridge binds CPU-generated array and EOF-query templates to the file OID
on the GPU, and routes logical shards to the existing target sessions. It uses
the positional DFS dispatcher, not a second file-layout implementation. The
most recently used file's bindings are cached; switching files rebinds only
after the previous operation drains. Application payloads use registered GPU
buffers directly. A private registration is reserved for inode and boundary
operations and cannot be selected as an application data buffer.

One namespace owner serializes logical operations across its producer lanes.
A queued close cannot retire a handle with accepted file I/O outstanding.
Cancellation and partial errors preserve byte counts/flags. Timeout retains
accepted calls and bulk registrations until explicit recovery revokes the QPs.
Unsupported/stale maps stop submission; no update is automatically replayed.

## Directory enumeration

`namespace_readdir(queue, lane, directory, buffer, offset, capacity, ticket)`
writes up to `capacity` `dg_directory_entry` records to an application GPU
buffer. Capacity is 1–1024, each record is 260 bytes (`length` plus a terminated
256-byte name), and the destination must be aligned for that type. Completion
returns the entry count in `result.value`, occupied output bytes in
`result.bytes`, and `directory_eof` in `result.flags` when all logical shards
are exhausted. EOF is a normal result flag. Repeated reads at EOF return zero
entries without another RPC. Unused output records remain untouched.

Each open directory handle owns an independent cursor. Repeated calls page
through that cursor; `namespace_rewinddir` resets it. Names do not include
synthetic `.`/`..` entries. Enumeration returns names, not `readdirplus` stat
records. It follows the existing non-transactional DFS iteration model:
concurrent namespace changes do not provide a snapshot view or stable ordering.
Coordinate writers externally when an application needs a fixed listing.

The initial implementation requests one name per native RPC and assembles a
user page from bounded inline replies. It walks logical shards in order and
uses their normal dynamic placement. There is no bulk export or CPU request
service. Request templates and anchor/OID offsets come from the real CPU
serializer; no host sub-anchor pointers are accepted. A reply is consumed only
after both reply and SEND completion. Cancellation preserves the last consumed
cursor, and partial completion reports the number of names actually written.
Malformed/stalled anchors, map changes and transport errors stop for recovery;
an uncompleted RPC retains its owning request and output allocation.

## Dynamic placement

`daos_gpu_layout_export` captures a healthy jump-v2 topology with its original
child and target order. It discovers every target URI during setup and checks
that discovery did not change the map version. `layout_place` places arbitrary
supported OIDs on the GPU, including IDs allocated after the kernel starts.
There is no table of pre-opened OIDs. The namespace dispatcher computes the
parent's layout, hashes the component into a logical shard, and uses that
shard's established target session. All rebinding finishes before submission;
accepted calls retain their manifests and registered memory through completion.

The supported map has at most 256 domains and 128 targets, all UPIN, with no
PDA, replication or EC. Object layout version must be 2; S1 through SX-style
non-replicated hashed directories and byte-array files are supported. Pool
changes, remapping and unsupported properties require explicit host recovery.
All target sessions must be revoked before metadata or registrations are freed.

## Validation

Portable state-machine tests cover inode fields, create/lookup/mkdir, expected
errors, 255-byte names, and handle generations. The serializer suite includes
256 namespace fetch/insert requests, 384 dynamically rebound file requests,
128 directory-enumeration requests and 128 EOF-query templates against actual CPU serializers. The separate
`gpu_layout_test` compares 7,680 OIDs across healthy multi-domain topologies
against the actual CPU jump-v2 implementation.

On the Linux GPU node, build and run:

```sh
scons -j8 --build-deps=yes CART_NATIVE_GPUNETIO=yes install
./install/bin/gpu_layout_test
./install/bin/gpu_object_schema_test
./install/bin/native_gpu_namespace_smoke POOL POSIX_CONTAINER IFACE LOCAL_IPV4
```

Use a disposable relaxed-mode POSIX test container with redundancy disabled,
non-replicated directory/file classes and checksums/compression/dedup/encryption
disabled, as required by the existing GPU object subset. The smoke creates a
uniquely named directory and child on the GPU, checks duplicate/missing names,
then writes/reads the GPU-opened file, checks EOF, resizes/punches it,
checks paginated/empty-directory enumeration, rewind, unlink and rmdir,
and verifies the resulting bytes, size and removed names with CPU libdfs. It removes the test
directory only after the GPU and all sessions stop. It has not yet been executed on hardware in this workspace.
CUDA SDK-header syntax checks are not an NVCC build or a NIC/GPU execution test.

## GPU unlink and rmdir

`namespace_unlink(queue, lane, parent, name, length, ticket)` removes a regular
file. `namespace_rmdir` has the same arguments and removes an empty directory.
Both operate on a single relative component; root, `.` and `..` cannot be
removed. Local errors use `status::is_directory`, `status::not_directory` and
`status::not_empty`. Missing entries return backend `-DER_NONEXIST` and
read-only mounts return `-DER_NO_PERM` without submitting a mutation.

The device fetches the parent inode entry and pins its server-selected epoch.
For rmdir it enumerates every logical directory shard at that epoch, stopping
when a child is found. One CPD request then validates the parent lookup and all
empty-directory reads, punches every victim object shard, and punches the
parent dkey. There is no sequence of independent deletes. Concurrent changes
that conflict with these reads are handled by the normal server DTX checks;
a backend conflict stops for explicit recovery rather than silently replaying
or reporting a successful removal.

After a confirmed successful reply and local SEND completion, all local
handles to the victim become stale. Wrapped generations retire permanently,
and matching cached file bindings are invalidated. Queued operations using
old handles consequently fail as stale. Accepted requests retain ownership
through timeout or transport failure; ambiguous results leave handles intact
and stop further submissions. Cancellation after submission reports the actual
commit outcome. Recursive removal and deferred POSIX open-unlink lifetime are
not provided. External clients' already-open handles are not coordinated by
this namespace owner, consistent with the raw DFS object-removal model.

Placement setup now exports global pool target IDs in private layout ABI 2.
The CPD assembler translates placement indices into these IDs for dispatch and
recovery membership. Writable namespace sessions now size their frames for rename and xattr values,
sized conservatively for a full 128-shard removal and a 255-byte name. Setup
fails if the negotiated frame cannot hold that bound; a transaction is never
split into multiple commits. Read-only sessions retain 4 KiB frames.

Portable tests cover 1, 4 and 128 shards, last-shard non-emptiness, type errors,
read-only/missing entries, generation retirement, queued stale-handle I/O,
cancellation before/after submission, early replies, changed epochs, transport
timeouts and invalid memberships. Real CPU serializers verify assembled
removal requests and pinned-epoch enumeration. The hardware smoke also creates
and unlinks a disposable file, removes an empty directory, verifies stale GPU
handles and checks absence through CPU libdfs after GPU shutdown. Hardware
execution remains pending.

## Transactional GPU rename

```cpp
namespace_rename(queue, lane, parent, name, length,
                 new_parent, new_name, new_length, noreplace, ticket);
```

The API copies both component names (1–255 bytes) into the queue descriptor.
It supports regular-file moves across parents, directory renames within one
parent, replacement of regular files or empty directories of the same type,
and `noreplace`. Same-path rename succeeds after checking source existence;
`noreplace` instead reports `-DER_EXIST`. Missing sources, stale handles,
read-only mounts and incompatible source/destination types fail before mutation.

Source and destination are read at one server-selected epoch. Before a move,
a device akey enumeration verifies that the complete source entry contains
`DFS_INODE` and supported xattr keys. DFS `x:` attributes are collected,
fetched at that epoch into a private registered GPU arena, and written to the destination in the same commit.
Binary and zero-length values are preserved. Unknown non-DFS metadata and
oversized keys/backend errors are rejected before mutation.
Cross-parent directory moves are also unsupported until ancestry validation
can prevent cycles. Moving a directory directly into itself is invalid.
Snapshots, symlinks, exchange and whiteout are not provided.

One CPD commit revalidates the full source and destination dkeys and, for an
empty-directory replacement, every destination shard's enumeration. It punches
replacement object shards and the old destination dkey, writes the moved
88-byte inode, and punches the source dkey. Clearing the destination dkey also
removes its old xattrs. Source OID, ownership, permissions, object class, chunk
size and other inode fields are retained; mtime/ctime are updated as in CPU
DFS. Source data objects are never punched or copied. Open source handles
remain usable, and their cached inode times are updated after confirmed
commit. Replaced destination handles become stale only after commit and SEND
completion. Same-OID aliases are treated as a no-op.

A full-dkey CPD read record protects the key enumeration and fetched values
against concurrent metadata changes. The attribute updates, moved inode and
source/destination dkey changes are committed together. Conflicts and ambiguous results stop for explicit recovery
without automatic replay. Cancellation/timeout use the same ownership rules
as removal. The generic transaction setup ABI is now 3. Queue/serializer ABI 10
supports 257-byte internal xattr keys (255-byte DFS names plus `x:`), including
variable-key SINGLE fetches derived from real CPU serializer templates. Rebuild host and device code together; mixed
versions of this private experimental API are not supported. Writable sessions size frames for the configured xattr budget and reject
insufficient negotiated capacity before enabling requests.

`test_rename` exercises 1, 4 and 128 targets, cross-parent files, empty-directory
replacement, long names, source metadata, xattr preservation, no-op/exclusive
cases, replacement handle invalidation, cancellation, stale epochs and timeout
ownership. Real CPU serializers validate akey requests/replies and the CPD
assemblies. The GPU smoke moves a file between parents and back, renames a
directory within its parent, replaces a file and checks that old destination
handles become stale while the source remains readable. Hardware execution
and server-side conflict/fault injection remain pending.

### Xattr bounds and copies

Each rename supports up to eight xattrs with 255-byte names and values up to
64 KiB. `options::rename_xattr_budget` limits their total value bytes: the
default is 16 KiB, the maximum is 64 KiB, and zero permits only empty values.
Exceeding the count or total budget returns `status::exhausted` before any
mutation. The count is bounded by `DG_XATTR_COUNT`; no device allocation or
CPU service is used. A writable namespace registers a private arena of
`128 + 8 * 65536` bytes; application requests cannot name this private buffer.

Values are fetched through native RDMA directly into that arena and copied
once by the device encoder into inline CPD SINGLE updates. Inline encoding
keeps the existing CPU leader's forwarding path usable; it does not require
forwarding imported remote bulk handles. This is not a zero-copy commit path.
Whole-file read/write payloads keep their existing RDMA path.

The default budget requires 32–64 KiB negotiated frames, within the native
server's default 64 KiB frame. Selecting the full 64 KiB budget requires
128 KiB frames, so configure `CRT_NATIVE_FRAME_SIZE=131072` on the server.
A transaction is never split to fit a smaller frame. SINGLE fetch completion
requires reply, local SEND and bulk-lease ACK before its buffer may be reused;
a canceled or timed-out fetch retains ownership until drained or revoked.

Tests cover eight binary/empty values, maximum-length keys, a 64 KiB value,
budget/count exhaustion, duplicate/unknown metadata, stale epochs, backend
errors and cancellation/timeout during value fetch. Real CPU serializers
verify variable-key fetches and CPD messages carrying 64 KiB of values across
1, 4 and 128 targets. The hardware smoke seeds source binary/empty/long-name
xattrs and a destination-only xattr using CPU libdfs while the GPU is idle,
executes rename on the GPU, then verifies source values and removal of the
old destination xattr with CPU libdfs after shutdown. It remains unexecuted
on hardware in this workspace.

## Compound transaction foundation

`transaction.cuh` implements the device encoder, reply decoder and one-owner
RPC lifecycle for the existing CPU object CPD protocol. The host-only
`daos_gpu_transaction_plan` exports pool/container identities and map version.
The GPU emits read-validation records, inline 88-byte inode updates, object
punches and dkey punches in one transaction. Explicit participant global target
IDs, read-only flags, per-target dispatch and non-replicated recovery groups
are transmitted; endpoint indices must never be substituted for global IDs.
The codec supports at most 272 operations and 128 targets. It rejects bodies
that exceed the 128 KiB frame limit; it does not split a transaction into
non-atomic RPCs. Namespace unlink/rmdir and the supported rename subset use
this transaction path.

Reads must precede mutations and use the same validated snapshot epoch.
`object_drive` now returns the server-selected epoch to its caller, including
expected namespace lookup errors. `tx_start` creates a fresh DTI from the
shared HLC/UUID and submits to the first mutation's target. The caller must
supply correctly placed, validated objects from the plan's healthy map.
The generic CPD layer does not perform those reads or assemble filesystem
semantics. The removal dispatcher supplies lookup and emptiness validation
and membership for unlink/rmdir and rename, including bounded xattr migration.

Queued cancellation can abandon an unsent transaction. Once sent, cancellation
drains the operation and reports its actual outcome. Reply completion also
requires local SEND completion. A timeout or broken transport retains the RPC
slot until explicit session revocation. Malformed replies, stale maps and
backend errors stop the session for recovery, with `may_have_committed` set;
there is no automatic replay or transaction restart. The request owner must
honor `finished=false` and retain its storage during recovery.

Portable tests cover ownership and error cases. The serializer test compares
compound requests across 1, 2, 7, 32 and 128 targets and component lengths up to
255 against real CPU CPD callbacks, checks CPU-generated replies and truncated
frames, and rejects oversized batches. These checks verify wire representation
and local lifecycle, **not server-side atomicity or hardware execution**.
Remaining work includes ancestry-validated directory moves and hardware tests of concurrent updates, conflicts and recovery. The portable tests do not
exercise server-side DTX conflict detection.

## Still missing

Ancestry-validated cross-parent directory moves,
symlink/path traversal and full
open flags are not implemented. Balanced DFS mounts and snapshots are rejected.
The separate positional DFS factory still accepts a pre-opened host file;
the namespace factory now supports I/O through GPU-opened regular files.
Full transaction/recovery and redundancy support remain outside the current
object subset.
