# Experimental GPU-native client work

Branch: `jlo/daos-gpu-client`, based on `jlo/cart-native-verbs`.

**This branch does not yet provide GPU-native DAOS object or DFS I/O.** It
implements the device request-queue, native RPC and bulk transport foundation.
There is no CPU request service and no implicit CPU fallback. A successful
transport smoke test must not be reported as a successful DAOS storage test.

## Code boundaries

| Location | Responsibility |
| --- | --- |
| `src/client/gpu/include/daos_gpu/queue.cuh` | Bounded producer lanes, tickets, ownership and completions |
| `src/client/gpu/include/daos_gpu/requests.cuh` | Object/file request construction; storage dispatch is not implemented |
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
The lane-to-DAOS request dispatcher is still missing.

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

1. **Validate device bulk on hardware.** Device descriptor imports/exports,
   release acknowledgments, bounded SGL transfers and completion ownership are
   implemented. Portable CPU/GPU protocol interoperability tests pass. Test
   GPUDirect payload visibility, both RDMA directions, faults and teardown on
   the target node. The higher-level DAOS request dispatcher is still missing.
2. **Implement the DAOS object protocol.** Port the supported version's actual
   field schema and reply handling. Export immutable pre-opened object/pool/
   container metadata, route shards from a consistent pool-map snapshot, and
   generate unique transaction IDs and valid HLC epochs on the GPU. Validate
   encoders against real CPU object RPC callbacks, not synthetic messages.
3. **Implement DAOS recovery semantics.** Handle map changes, redirects,
   ambiguous updates, resends, transaction restart/commit, checksums and
   redundancy. Explicit host recovery may refresh setup, but successful
   steady-state operations must not call a CPU service. Unknown semantics must
   be rejected before issuing I/O rather than acknowledged as successful.
4. **Implement pre-opened DFS I/O.** Follow the existing array client's chunk,
   dkey, extent and EOF/hole behavior. Preserve file-size, transaction and
   truncation semantics. Host open/lookup is allowed; device data I/O must use
   the real object client above. Test cross-chunk writes, sparse reads and EOF
   against CPU libdfs before adding namespace operations.

Object protocol, recovery and DFS milestones remain unimplemented.
`requests.cuh` constructs descriptors; it does not dispatch storage operations.
