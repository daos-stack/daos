# Native CaRT provider interface

`provider.h` is the private, build-time boundary between CaRT's shared native
RPC runtime and a concrete host transport. It is versioned independently of
the native wire protocol and is not an installed application ABI.

## Responsibilities

CaRT dispatches native providers through `nad_native` in its provider table.
RPC submission, completion, cancellation, bulk transfer, and context teardown
use the same bridge for every native provider. No provider-specific enum tests
belong in those paths. Mercury providers retain their existing dispatch.

A static `crt_native_provider` descriptor supplies:

* An ABI version, provider URI scheme, class name, and protocol name.
* Local device discovery, reporting borrowed names through an emit callback.
* Per-context configuration using the agent/server interface and domain hints.
* A `crt_native_ops` transport implementation from `transport.h`.

The runtime validates mandatory callbacks before accessing hardware. Shared
polling is optional, but its create/progress/destroy callbacks are all-or-none.
Batch submission and statistics remain optional. Descriptors live for the
process lifetime. There is no registration mutation or lookup on the hot path.

All provider callbacks return positive errno values. Only the CaRT bridge
converts these to negative DER errors. Configure returns a heap-owned device
name, retained until final context cleanup even if initialization fails.
Providers must not mutate process-wide environment variables.

`transport.h` defines accepted-prefix batch ownership, completion delivery,
registration lifetime, and remote DMA quiescence. A failed post generates no
completion. An accepted post retains ownership until completion, including
cancellation and QP failure. Quiescence must revoke remote DMA before memory
can be released. Provider implementations must preserve these guarantees.

## Adding a provider

1. Implement a static descriptor and transport operations; keep SDK headers
   inside the implementation. Add it to the immutable list in `provider.c`.
2. Add its provider enum and `nad_native = true` table entry in CaRT.
3. Add an optional build dependency and source selection. Enable the common
   `CRT_HAVE_NATIVE` runtime when that provider is built.
4. Test failure cleanup, partial posts, completion ownership, cancellation,
   remote quiescence, configuration, and grouped/standalone progress.

`CART_NATIVE=yes` builds the common runtime without requiring libibverbs.
With no registered provider, native discovery returns an empty list. Explicit
selection of a disabled provider fails; it never falls back to Mercury.
The portable mock network tests use a distinct `mock+rc` URI scheme.

## Current transport contract

The shared bootstrap currently describes host RDMA endpoints (QPN, PSN,
LID/GID, MTU, and read limits), and remote memory uses an address/length/key.
Its fixed wire representation remains version 3, with the negotiated inner
hello unchanged. This supports transports implementing those semantics; it
is not a claim that arbitrary transports or GPU execution already work.
A transport with another address format or GPU execution requires an explicit,
versioned bootstrap/capability extension, with rejection of incompatible peers.

The first implementation is `doca+rc`, built with `CART_NATIVE_RC=yes`.
This option also enables the common runtime. `doca.c` owns device selection,
configuration, and enumeration; `verbs.c` owns the host RC data path using
open-source libibverbs. It does not require the proprietary DOCA SDK.
Existing `CRT_NATIVE_*` settings and defaults remain supported.

## Preserved implementation behavior

The provider split retains the existing payload serializers and versioned CaRT
headers; receive leases and early-reply retention; bounded RPC deadlines;
bulk registration caching, export leases, publication and release ACKs;
context lifetime and failed-peer reclamation; automatic local HCA/port/GID
selection; shared CQs and fair runnable-peer scheduling; batched socket checks,
SENDs and receive reposts; selectively signaled completions and scalar fast
paths; hardware-inline SENDs; negotiated RDMA READ concurrency; and counters.

Run `make test` for all portable suites, or `make test-native` for the common
runtime without the verbs implementation or RDMA headers. Hardware validation
still requires Linux and an RDMA device; mock/sanitizer passes do not replace it.

See [GPUNETIO.md](GPUNETIO.md) for optional proprietary DOCA GPU execution,
its current host-control boundary, and CPU/GPU interoperability tests.
