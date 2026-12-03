# Proprietary DOCA GPUNetIO execution

The optional GPU execution backend uses NVIDIA's proprietary DOCA Verbs and
GPUNetIO SDK. CPU execution remains the default. Both execution paths use the
same `doca+rc` provider string, bootstrap, RPC envelopes and bulk descriptors.
The server does not select its transport from the client's execution mode.

## Requirements and build

The implementation targets the public APIs in DOCA **3.5.0098**. SDK headers,
including the proprietary `doca_gpunetio_dev_verbs_twosided.cuh`, must be present.
The limited open-source GPUNetIO distribution cannot build this backend.
Proprietary SDK sources/headers are not vendored in DAOS.

Use Linux, CUDA with Hopper support, a Hopper-or-newer GPU, and a supported
ConnectX/BlueField device with GPU doorbell access. The initial implementation
requires a directly accessible noncached UAR; it does not fall back to a CPU
proxy or BlueFlame. GPU-memory MRs currently use libibverbs peer registration;
configure the supported GPUDirect RDMA peer-memory mechanism on the test node.
DMA-BUF GPU allocation registration is not implemented here.

With the installed SDK pkg-config directory and CUDA bin directory on their
normal search paths:

```sh
pkg-config --modversion doca-gpunetio doca-verbs doca-common
nvcc --version
scons -j8 --build-deps=yes CART_NATIVE_GPUNETIO=yes install
```

This option implies `CART_NATIVE_RC=yes` and the shared native runtime. CPU-only
builds still require neither CUDA nor proprietary DOCA. The build emits
compute_90 PTX for forward JIT compatibility on newer GPUs. No separate device
link is needed: the backend and its bounded worker kernel share one CUDA TU.

## Explicit per-process selection

On the CPU server, keep the existing configuration:

```sh
export CRT_NATIVE_EXECUTION=cpu
```

On the GPU client:

```sh
export CRT_NATIVE_EXECUTION=gpu
export CRT_NATIVE_GPU_DEVICE=0
```

These are local execution options, not different wire providers. Set them in
an engine's `env_vars` only when that engine should execute on the GPU. They
are otherwise normal client environment settings. The existing automatic
HCA/port/GID discovery and explicit `CRT_NATIVE_*` overrides still apply.
Unknown modes, unavailable GPU builds, unsupported GPUs, and device setup
failures are errors; execution never silently switches to the CPU backend.
GPU queue depth must be a power of two (the default depth 256 satisfies this).

## What runs where

CPU control establishes RC connections, registrations, leases and teardown.
For the existing CaRT API, it also continues to encode/decode RPC payloads and
run application callbacks. CUDA kernels post SEND, RECV, RDMA READ and RDMA
WRITE WQEs through GPUNetIO and poll GPU-resident CQs. There is no host NIC
posting/polling fallback in this backend. Host and GPU allocations can be
registered as bulk memory when supported by the configured GPUDirect driver.

This is a GPU execution backend for the current host CaRT runtime, **not a
complete GPU DAOS client**. A future device-facing request API, device RPC
encoding/matching, placement/transaction logic and client APIs remain separate
work. No raw device-QP handle is exposed to uncontrolled external kernels.

The initial host adapter launches bounded, asynchronous kernels when progress
is called. It uses separate SQ/RQ CQs per endpoint, signals every operation,
and retains the existing CPU backend's shared-CQ/batched fast paths unchanged.
CPU-only tuning options for shared CQ bursts, hardware-inline SEND and selective
signaling do not currently tune the GPU worker; RDMA READ depth does apply.
`CRT_NATIVE_STATS=1` prints GPU posting and completion counters at endpoint close.
It is intended for interoperability and correctness first. Kernel launch and
host scheduling overhead remain; no throughput improvement is claimed.

## Ownership and errors

Each endpoint has one CUDA stream and private PD. The host cannot mutate work
records while a kernel owns them. It returns backpressure instead. The stream
completion releases CPU access to records, but accepted operations retain their
MR references until their completion is delivered. READ credits are capped by
hardware and the remote hello, as with CPU execution. A post is limited to one
SDK transfer/WQE so completion tickets have an unambiguous owner.

GPU polling consumes SQ and RQ completions separately and in order. Oversized
receive completions and error CQEs fail the endpoint. Kernels never wait on a
remote peer. Shutdown first waits for local device work, unexports the QP, and
destroys the QP to revoke remote DMA. Only then may cancellation completions be
synthesized. GPU/CUDA or SDK cleanup failures retain reachable resources and
return busy/error; they do not justify freeing buffers or registrations.

The initial GPU path rejects pre-Hopper GPUs rather than disabling the required
MCST/dump protocol on hardware with weaker GPUDirect ordering.

## Validation

Portable ownership tests exercise stream exclusion, completion bounds, credit
limits, and cancellation only after remote quiescence. Selection tests exercise
both compiled and missing GPU implementations, with explicit mode selection.
These tests do not simulate GPU DMA or prove runtime SDK compatibility.

On a configured Linux node, the existing CaRT smoke test verifies 1024 RPCs,
512 bulk GET/PUT round trips, and error replies. Test both directions: the CPU
server initiates bulk operations in the first case, and the GPU server does so
in the second case. The baseline uses host payload buffers; add GPU-buffer
application tests before claiming GPU-resident payload validation.

```sh
export D_PROVIDER=doca+rc
export D_INTERFACE=eth1
export D_PORT=31416

# Terminal 1: leave the CPU server running.
CRT_NATIVE_EXECUTION=cpu ./install/bin/native_cart_smoke server

# Terminal 2: replace IP:PORT with its printed URI.
CRT_NATIVE_EXECUTION=gpu CRT_NATIVE_GPU_DEVICE=0 \
  ./install/bin/native_cart_smoke client doca+rc://IP:PORT

# Stop the server, then reverse roles and repeat:
CRT_NATIVE_EXECUTION=gpu CRT_NATIVE_GPU_DEVICE=0 \
  ./install/bin/native_cart_smoke server
# In terminal 2, using the new server URI:
CRT_NATIVE_EXECUTION=cpu ./install/bin/native_cart_smoke client doca+rc://IP:PORT
```

On a single configured node, `tests/gpunetio_smoke.py` automates both cases and
records separate server/client logs. It has finite startup/client/teardown
budgets. The proprietary SDK and CUDA APIs must still be built and exercised
on the actual target; macOS header syntax checks are not a Linux NVCC build.

```sh
python3 src/cart/native/tests/gpunetio_smoke.py --interface eth1 --gpu 0
```

The helper requires nonzero GPU SEND/RECV counters and, in the GPU-server case,
nonzero GPU READ/WRITE counters. An old binary ignoring execution options cannot
silently pass as a GPU implementation. Use `--cpu-binary /path/to/older/smoke`
to test against the previous CPU implementation (with its matching loader paths).

## GPU-owned RPC development

The `jlo/daos-gpu-client` branch adds a separate owner-stream session API and
GPU RPC engine under `src/cart/native/gpu/`. Host setup leases fresh endpoints
and all registrations exclusively to the GPU stream. This is separate from
the original host-progress adapter above. See `src/client/gpu/README.md` for
the no-host-progress transport smoke test and the implemented bulk-lease layer and remaining DAOS
object, recovery and DFS work. No device DAOS storage API is
advertised by that transport test.
