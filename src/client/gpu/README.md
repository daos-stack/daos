# Experimental GPU-native client work

Branch: `jlo/daos-gpu-client`, based on `jlo/cart-native-verbs`.

This branch implements GPU-owned request queues, native RPC/bulk transport and
an initial GPU-native single-value DAOS object client. There is no CPU request
service or implicit CPU fallback. See [OBJECTS.md](OBJECTS.md) for the supported
object subset, recovery contract and real storage smoke test. Pre-opened DFS
positional I/O is implemented in [DFS.md](DFS.md), including sparse reads, EOF
and chunk splitting. The GPU namespace/file-handle and dynamic-placement subset
is documented in [NAMESPACE.md](NAMESPACE.md). Target-node validation is still required.

## Code boundaries

| Location | Responsibility |
| --- | --- |
| `src/client/gpu/include/daos_gpu/queue.cuh` | Bounded producer lanes, tickets, ownership and completions |
| `src/client/gpu/include/daos_gpu/requests.cuh` | Object/file descriptor construction; object subset dispatched by `object.cuh` |
| `src/client/gpu/namespace.*` | GPU namespace operations, file handles and setup |
| `src/client/gpu/directory.cuh` | GPU directory cursors, inline enumeration and reply validation |
| `src/client/gpu/namespace_file.cuh` | Bridge from GPU-opened handles to positional DFS I/O |
| `src/client/gpu/rebind.cuh` | Detached OID/shard and query-template rebinding |
| `src/client/gpu/layout.cuh` | Dynamic OID placement against a healthy jump-v2 topology |
| `src/client/gpu/oid.cuh` | Concurrent GPU allocation from container-issued OID leases |
| `src/client/gpu/dfs.cuh` | GPU positional DFS dispatcher, EOF queries and chunk splitting |
| `src/client/dfs/gpu.c` | CPU-only pre-opened file binding |
| `src/client/gpu/object.cuh` | Device object encoding, reply validation, clock and dispatch |
| `src/client/gpu/client.*` | Object client setup, stream ownership and device progress |
| `src/object/gpu/` | CPU-only metadata export and real serializer template generation |
| `src/cart/native/gpu/codec.cuh` | Device-compatible canonical native CaRT envelope/scalar codec |
| `src/cart/native/gpu/rpc.cuh` | GPU-owned RPC state machine and receive replenishment |
| `src/cart/native/gpu/bulk.cuh` | Export/import generations, ownership and release acknowledgments |
| `src/cart/native/gpu/transfer.cuh` | Bounded scatter/gather RDMA transfers and completion ownership |
| `src/cart/native/gpu/progress.cuh` | Combined device-owned control/bulk progress and fault propagation |
| `src/cart/native/gpu/verbs.cuh` | Proprietary GPUNetIO posting, CQ polling and READ credits |
| `src/cart/native/gpu/provider.cu` | GPUNetIO resources and host adapter, isolated from CPU verbs |
| `src/cart/native/gpu/host.h` | Exclusive stream/QP/MR ownership transfer and revocation |
| `src/cart/native/gpu/session.*` | Host-only two-QP connection setup and teardown |
| `src/cart/native/tests/gpu_rpc_smoke.cu` | CPU server and GPU-only steady-state RPC client |
| `src/client/gpu/tests` | Portable tests of actual shared queue/codec/RPC logic |

Application threads (or elected warp leaders) own separate submission lanes.
One device transport owner serializes its QP operations. Separate lanes do not
imply separate QPs. No CPU thread consumes the lanes in this implementation.
The object dispatcher supports the subset documented in `OBJECTS.md`.

All capacities and control-message slabs are allocated before execution. A
request retains its payload allocation until its completion is consumed.
Cancellation is a request to stop, not proof of DMA quiescence. A completed
reply does not release a still-active SEND. Unknown/duplicate replies and CQ
errors stop new work and request explicit recovery; updates are never blindly
replayed. The RPC engine accepts standalone and piggybacked RELEASE frames, and waits
for export acknowledgments before completing bulk-carrying calls. See
`src/cart/native/gpu/BULK.md` for ownership rules and transfer usage.

## Build and transport smoke test

Requirements are the same proprietary SDK/CUDA/GPU requirements as
`src/cart/native/GPUNETIO.md`. Build on Linux:

```sh
scons -j8 --build-deps=yes CART_NATIVE_GPUNETIO=yes install
```

Start a CPU server in one terminal (use the actual IPv4 address on eth1):

```sh
./install/bin/native_gpu_rpc_smoke server eth1 LOCAL_IPV4
```

Run the client in another terminal, with the printed server URI:

```sh
./install/bin/native_gpu_rpc_smoke client eth1 LOCAL_IPV4 doca+rc://SERVER_IPV4:31417
```

The client CPU establishes the connection and registrations, preposts receives,
and waits for one bounded GPU kernel. That kernel submits, posts, polls and
matches 1024 requests, checking every response. There is no host CaRT progress
loop on the client. This test covers a native transport echo protocol, **not**
the DAOS object protocol. It does not claim storage IOPS or bandwidth.

The session is outbound-only: the advertised ephemeral client port is not a
listener for reverse connections. Do not use it for server-initiated RPCs or
protocols that require reconnecting to the client. The bootstrap retains the
existing native transport's lack of authentication/encryption.

## Validation and limits

Portable tests:

```sh
make -C src/client/gpu test BUILD=/tmp/daos-gpu-client-tests
```

They exercise concurrent lane publication/reuse, early-reply ownership, stale
tickets, malformed frames, duplicate replies, transport backpressure and wire
parity with the existing CPU encoder/decoder. A separate test runs 2000
pipelined round trips against the actual CPU RPC engine, with replies arriving
before SEND completions. The same headers are compiled
for host and device; tests do not emulate the NIC or validate DMA ordering.

Mac development permits SDK-header host/device syntax checks only. Linux NVCC
compilation/linking and the hardware smoke test are required before claiming
the device transport works on a target node. Concurrent CPU/GPU queue access
requires suitable coherent memory and system-scope atomics; no host shared-queue
allocator is supplied. Queue storage can instead remain entirely on the GPU.

## Remaining requested milestones

1. **Validate on hardware.** Run the transport and object storage smoke tests on
   the target node. Verify both RDMA directions, data visibility, faults and
   teardown before making performance or production-readiness claims.
2. **Broaden object semantics and recovery.** The current non-replicated subset
   stops on map changes and ambiguous results. Add map refresh, redirects,
   transaction restart/commit, replay reconciliation, checksums and redundancy
   with explicit ownership rules and fault-injection tests.
3. **Broaden DFS support.** The current dispatcher supports positional I/O on
   pre-opened non-replicated byte-array files. Multi-shard routing is implemented. Add pipelined chunks,
   atomic GPU append, xattr migration and ancestry-validated directory moves
   with complete placement and recovery semantics. The namespace factory supports component lookup/create,
   mkdir, file I/O, readdir/rewind and native transactional unlink/rmdir/rename; see
   [NAMESPACE.md](NAMESPACE.md) for the supported subset and removal lifetime.
