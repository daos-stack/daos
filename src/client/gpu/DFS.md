# Experimental GPU-native DFS I/O

`dfs_client_create()` binds a pre-opened regular file to a GPU-owned native
session. Host setup inspects the real DFS handle, gets its chunk size, opens an
independent raw object handle, snapshots placement and generates control
messages through DAOS's v10 serializers. Namespace operations and registration
remain host setup. Positional file reads and writes run entirely on the GPU;
there is no CPU request service or implicit fallback.

## Supported file operations

- `file_io(*client.requests, lane, opcode::read /* or write */, 0, file_offset,
  buffer_id, buffer_offset, length, ticket)` with contiguous registered GPU
  memory. Zero-length I/O completes without an RPC. Maximum request size: 1 GiB.
- Files stored as `DAOS_OT_ARRAY_BYTE`, with up to 128 non-replicated shards
  (S1 through SX). The
  actual DFS chunk size is respected, including non-power-of-two sizes.
- Correct libdfs layout: little-endian uint64 dkey `offset / chunk_size + 1`,
  akey `'0'`, byte ARRAY IOD, chunk-relative record extents. File size follows
  the highest visible extent; no private size record is introduced.
- Extending writes, overwrites, sparse holes, empty files, short reads and EOF.
  Reads query EOF on every shard through device-native object query RPCs,
  pin the first server epoch across all size queries and chunks, and clear only the requested bytes before EOF. The
  existing CPU server skips RDMA over holes; those bytes remain zero. Buffer
  bytes beyond EOF remain untouched.
- CPU libdfs writes and truncation between GPU operations are observed by fresh
  size queries. The hardware smoke checks CPU→GPU and GPU→CPU interoperability,
  including CPU truncation followed by another GPU read on the same client.

The object client's restrictions still apply: protocol v10, little endian, no
EC, replication, checksums, deduplication, compression or encryption. Snapshot
mounts, append mode and non-regular files are rejected during setup. File and
mount handles must stay open, with unchanged chunk configuration, until client
teardown succeeds. This API does not provide GPU open/lookup, namespace updates,
append or a filesystem-wide fsync. Host libdfs remains responsible for those APIs.

## Ordering, concurrency and errors

One elected GPU thread calls `progress(client)`. Producers have separate lanes;
the initial DFS dispatcher serializes file operations and issues one chunk at a
time through a private object queue. Independent clients/sessions may be used
for independent work. This version makes no performance claim.

Successful completion reports the logical byte count, including zero-filled
holes, after every chunk's SEND, reply and bulk-release acknowledgment. Writes
across chunks are independent updates, as with nontransactional libdfs writes;
the whole file request is not an atomic transaction.

Cancellation before an operation starts performs no I/O. Once a chunk is in
flight, it drains before cancellation can stop the remaining chunks. Errors
report a negative DER in `result.backend_rc` and the confirmed prefix in
`result.bytes`; `partial_io` marks an interrupted request with a completed
prefix. A failing write may also have modified its
current chunk: `may_have_committed` must not be interpreted as a safe retry.
`needs_recovery` stops new submissions after map/clock/backend failures. Only
the reported prefix is valid after an error; later buffer bytes may be modified.

Timeouts and transport failures retain in-flight request/buffer ownership. They
do not synthesize completions. Stop producers, return from the GPU kernel on a
recovery error, synchronize its stream and call `client_destroy()` to revoke
both QPs before reusing allocations. Do not retry ambiguous writes automatically.
Clock calibration has the same bounded lifetime as the object client (default
300 seconds); recreate a quiescent session to refresh clock and placement.

## Build and test

Requirements: Linux, the proprietary DOCA GPUNetIO SDK, CUDA, and a supported
GPU/RDMA NIC. The DAOS server uses the CPU `doca+rc` provider. Use a disposable
POSIX container with redundancy factor zero and unsupported features disabled.
From the repository root:

```sh
scons -j8 --build-deps=yes CART_NATIVE_GPUNETIO=yes install
./install/bin/gpu_object_schema_test
./install/bin/native_gpu_dfs_smoke POOL POSIX_CONTAINER eth1 LOCAL_IPV4 SX
```

The smoke uses GPU 0. It exclusively creates a uniquely named SX file, writes a
CPU prefix, performs a cross-chunk GPU write and sparse GPU read, verifies data
through CPU libdfs, truncates on the CPU, and verifies the new EOF with a second
GPU kernel. It removes only the file it created. CPU verification/control work
happens between kernels; no CPU thread services device requests.

Portable regression tests (no CUDA required):

```sh
make -C src/client/gpu test BUILD=/tmp/daos-gpu-dfs-tests
```

They test chunk boundaries, holes, EOF, pinned epochs, permissions, buffer
bounds, zero-length I/O, cancellation, partial errors and timeout ownership.
The real-serializer suite compares 2,688 KV/array/punch/namespace/enumeration requests, validates EOF-query
replies and exercises truncated encoding cleanup. SDK-header CUDA syntax checks
are possible on macOS, but do not validate NVCC linking, NIC DMA ordering or
storage execution. Run the real DFS smoke on the target node before relying on
this experimental client.

## Multi-shard routing

Setup snapshots every healthy non-replicated shard and prepares a separate
GPU-owned session, registration set and private object queue for each route.
The device uses DAOS's jump hash on the integer chunk key to select a route.
The same routing is available for hashed KV objects using their Murmur dkey
hash. All exported routes must have the same map version; changes still stop
for explicit recovery. Replication and EC remain unsupported.

This is placement for objects already opened during CPU setup. Dynamic GPU
lookup/open/create still needs device object-placement generation from an
exported pool map, OID allocation, directory inode encoding and DAOS transaction
support. Full GPU namespace APIs and atomic append are not implemented by this
routing change. The existing pre-opened file API restrictions above still apply.

## File status and completion barrier

`file_control(queue, lane, opcode::stat, 0, ticket)` queries all file shards at
one epoch. Completion returns the byte-array size in `result.value` and the
maximum modification epoch in `result.epoch`, matching `daos_array_stat`.
This does not fetch POSIX directory inode attributes such as uid, gid or mode.

`file_control(queue, lane, opcode::sync, 0, ticket)` is an ordered completion
barrier for this client. It completes after prior file operations; each write
already requests synchronous DTX commit. Like the current CPU `dfs_sync`, it
adds no filesystem-wide flush or snapshot operation. It is not a distributed
barrier for other clients. Both operations require no application data buffer.

## GPU truncate and range punch

`file_resize(queue, lane, 0, new_size, ticket)` changes the size of the bound
file. `file_punch(queue, lane, 0, offset, length, ticket)` follows **libdfs**
semantics: a range reaching EOF shrinks the file to `offset`; an interior range
becomes a sparse hole. `UINT64_MAX` length selects the explicit truncate form.
This differs from a POSIX `FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE` operation.

Shrink queries the highest visible extent on each shard, punches the relevant
chunk tail, then re-queries that shard. It skips unallocated chunks instead of
walking a potentially enormous sparse address range. The last retained byte
is read into an internal registered GPU byte and rewritten unchanged; a hole
there becomes a zero byte, preserving the exact requested EOF. Growth creates
only this final zero/retained byte. Empty truncation preserves a dkey-1 epoch.
Pure punches have no bulk handle and perform no payload DMA.

Resize completion reports zero `result.bytes` and the new size in
`result.value`. Range punch reports the affected logical range before EOF.
Cancellation/errors after a metadata update set `partial_io` and
`may_have_committed`; no rollback or automatic replay is performed. Accepted
RPCs still drain before their ownership is released. Concurrent writers must
be excluded by the application during resize/punch, as these are independent
multi-RPC operations rather than a distributed transaction. A re-query that
does not decrease the shard's EOF stops for explicit recovery.

The factory reserves one registered byte for control I/O, leaving at most 63
application buffer registrations. This byte remains private and live until
all route QPs are revoked. A DFS client used only for control operations may
pass a null application-buffer list with count zero. The node smoke now checks GPU grow, interior punch,
shrink and truncate-to-zero through independent CPU libdfs reads. Hardware
execution remains to be validated on the target node.

## Device object-ID leases

During setup, `daos_gpu_dfs_oid_reserve` obtains a fresh container-allocated
64-bit prefix, and uses `daos_obj_generate_oid` to resolve the requested file
and directory classes. Initialize one `oid_allocator` with that lease and a
zero `next` counter. Device threads call `oid_allocate` concurrently; the shared
counter assigns distinct low-32-bit suffixes across both object types. The
high DAOS-owned type/class bits remain unchanged. No CPU request service runs.

IDs are consumed permanently, including failed/canceled creates. Exhaustion
returns `status::exhausted`, without wrapping. Stop device work before reserving
and installing a new lease. Never copy/reset a live allocator, persist/replay a
used lease, or install the same lease in independent allocators. A lease is an
allocation grant, not proof that its objects exist or have a supported layout.

GPU component namespace operations and dynamic OID placement are documented
in [NAMESPACE.md](NAMESPACE.md), including the currently unsupported APIs.
