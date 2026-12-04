# Experimental GPU-native object I/O

The object client implements independent single-value fetch and update against
an unchanged CPU `doca+rc` DAOS server. The host opens the pool, container and
object, snapshots placement, resolves the target URI with a metadata-only fetch,
registers GPU buffers and creates a session. A GPU thread then consumes request
lanes, encodes RPCs, posts SENDs, polls completions and matches replies. Payloads
move directly between registered GPU memory and the CPU server through RDMA.
There is no CPU request service or implicit fallback.

## Supported subset

- Object protocol v10; one pre-opened `DAOS_OT_MULTI_HASHED` object per client.
- Up to 128 non-replicated shards; no EC, checksums, deduplication, compression
  or encryption. Setup rejects those container/object configurations.
- One `DAOS_IOD_SINGLE` value per request, 1 byte to 1 GiB, in one contiguous
  registered GPU allocation. No record arrays or multi-IOD requests.
- Fixed dkey and akey lengths chosen at setup, each 1–64 bytes. Key contents may
  change for every GPU operation. This is the KV interface; see [DFS.md](DFS.md) for byte-array file I/O.
- Independent operations only. Updates use unique session UUID/HLC DTIs and
  synchronous commit flags. Fetch asks the server for the latest epoch.
- Little-endian CPU/GPU hosts. The raw DTI representation follows the current
  DAOS ABI; this is a private experimental API, not a portable stored format.

`src/object/gpu/schema.c` generates small control templates through the actual
CPU serializers. Setup discovers typed field relocations and rejects unexpected
schemas. `object.cuh` applies those relocations directly in the final RPC slab;
only keys/control metadata are copied. The payload is never staged on the CPU.
`gpu_object_schema_test` compares 2,688 KV/array/punch/namespace/enumeration request encodings with actual CPU
serializers, exercises truncated encode cleanup and decodes CPU-built replies.

## Device API and ownership

Include `client_host.h` for setup and `client.cuh` in CUDA code. Call
`client_create()` with an open object, explicit GPU transport configuration, a
nonblocking owner stream and registered `crt_gpu::bulk_buffer` allocations.
Configuration uses the same native provider interface as the transport smoke.
The factory returns a `device_client` and a host teardown handle. Keep pool,
container, object and payload allocations alive until `client_destroy()` succeeds.

Use `object_io(*client.requests, lane, opcode::update /* or fetch */, 0, ...)`
from one producer per lane. One elected GPU thread owns `progress(client)`.
Poll and release queue tickets after completion. Successful completion waits for
SEND completion, reply validation and remote bulk-release acknowledgment.
Cancellation before SEND publication rolls back the draft export. After SEND,
cancellation waits for the real result; it never promises to undo an update.
The owner stream must finish before host teardown. Destroy revokes both QPs
before freeing queues or registrations. A failed destroy retains ownership.

The host calibrates `%globaltimer` to DAOS HLC during setup. Clock validity is
bounded by `options.clock_lifetime_ns` (default 300 seconds, maximum one hour).
Device timestamps are monotonic and observe server HLCs. Expiration, a clock
outside the allowed skew, malformed replies, backend errors or pool-map changes
stop new submissions and require explicit recovery. A quiescent session must be
recreated to refresh placement and clock calibration.

`result.flags & needs_recovery` marks a completed result requiring recovery.
`may_have_committed` marks an update whose error does not prove it was undone;
never blindly replay it. A timeout or transport failure with accepted DMA does
**not** publish a queue completion or release its payload. Stop producers, let
the kernel return on `status::recovery`, synchronize the stream, and revoke the
session before reusing buffers. No automatic reconnect, map refresh, transaction
restart, redundancy repair or ambiguous-update reconciliation is implemented.

## Build and run on the GPU node

Use the proprietary GPUNetIO SDK/CUDA requirements in
`src/cart/native/GPUNETIO.md`. Keep the server on the CPU native provider:
`provider: doca+rc`. Use a disposable test container with redundancy factor zero
and no checksums or other unsupported properties.

```sh
scons -j8 --build-deps=yes CART_NATIVE_GPUNETIO=yes install
./install/bin/gpu_object_schema_test
./install/bin/native_gpu_object_smoke POOL CONTAINER eth1 LOCAL_IPV4
```

The storage smoke selects GPU 0. It allocates a new SX object, runs 32 update/fetch
cycles of one MiB with different keys and patterns entirely on the GPU, then
independently verifies the final value through the CPU object API. It punches
only its newly allocated object during cleanup. The CPU waits for the kernel;
it does not progress device requests. Errors return nonzero.

Portable state-machine regression tests need no CUDA SDK:

```sh
make -C src/client/gpu test BUILD=/tmp/daos-gpu-client-tests
```

These tests cover bounds, cancellation, early replies, SEND/ACK ownership,
read-only bindings, registration permissions, clock expiration, map changes and
ambiguous update errors. They cannot validate GPU/NIC DMA ordering or firmware.
Development validation on macOS includes real CPU serializer comparisons and
SDK-header CUDA host/device syntax checks. Linux NVCC compilation/linking and
the real storage smoke remain required on a supported GPU/RDMA node.
