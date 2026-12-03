# GPU-owned bulk protocol

The GPU client can now export registered GPU slices, import CPU descriptors,
issue RDMA READ/WRITE transfers, and exchange key-release acknowledgments using
the existing native CaRT wire protocol. All steady-state operations execute on
the elected GPU connection owner. Host setup and explicit teardown remain in
`session.cu`; there is no host request-service thread.

This completes the bulk transport dependency. It does **not** implement DAOS
object fetch/update or DFS read/write request schemas, placement or transactions.

## Ownership

`bulk.cuh` manages connection-local imports and exports. `transfer.cuh` owns
accepted RDMA chunks. `rpc.cuh` binds draft exports to their publishing RPCs.
`progress.cuh` drives both QPs and stops new work on connection failure.

An export moves through these states:

```
FREE -> DRAFT -> PUBLISHED -> ACKNOWLEDGED -> FREE
          |          |
          |          +-> retain until peer ACK or host QP revocation
          +-> abort only before an accepted SEND
```

Attach every serialized bulk field with `attach_export()` while encoding the
RPC. Its exports are published immediately before posting SEND. A rejected
post restores the draft state; `abandon()` rolls back a call whose SEND was
never accepted. After acceptance, an RPC becomes complete only when its SEND
CQE, reply, and all export acknowledgments have arrived. `release()` retires
those acknowledgments and the call together. No automatic update replay occurs.

A received descriptor owns one import reference. `transfer_begin()` acquires
another reference; application code may drop the descriptor's initial reference
with `import_put()` after starting the transfer. Each transfer keeps its reference
until every accepted chunk has a CQE and `transfer_fini()` is called. Cancellation
and partial submission errors stop new chunks but preserve outstanding ownership.
Status reports successful byte count as an aggregate, not a contiguous prefix.

The last import reference queues RELEASE. Independent ACK SEND storage allows
releases to progress even when all RPC request slots are occupied. Import slots
can accept a newer generation after the ACK SEND is accepted; the carrier slab
remains immutable through its own SEND CQE. ACK batches rotate fairly across
imports and contain up to 32 IDs, bounded by the negotiated frame size. Stale or
duplicate export ACKs are harmless; future IDs and ACKs for drafts are errors.

`progress(device)` must run while waiting for either RPC or bulk completion.
Driving only the control QP can deadlock a peer waiting for a bulk operation or
its release acknowledgment. `idle(device)` includes logical request, transfer,
lease and ACK-carrier ownership; it does not revoke posted receives or remote
DMA. Stop launching work and use `session_destroy()` for that proof.

## Limits and failure handling

- Host setup supplies at most 64 registered allocations. Slice offsets and
  access permissions are checked before encoding descriptors or posting RDMA.
- Descriptors contain at most 64 segments. Transfers are planned before posting
  and contain at most 128 chunks. Larger plans return an explicit error.
- The chunk limit comes from the actual GPUNetIO transport. The negotiated
  READ-credit limit and queue capacity apply to each accepted WQE.
- A CQ/connection fault returns `error::recovery` with references still pinned.
  Return from device work and perform host recovery; do not recycle buffers on
  that status. Teardown must stop the owner stream and revoke both QPs first.
- Generation exhaustion requires a fresh session. There is no ID wraparound.

## Validation

```sh
make -C src/client/gpu test BUILD=/tmp/daos-gpu-client-tests
```

The tests compare descriptors with the actual CPU codec and exercise malformed
fields, multiple SGL boundaries, backpressure, ACK generations/batching, early
replies, cancellation, partial posting failures and fatal CQ errors. A separate
interoperability test runs 128 complete export/import/GET/PUT/ACK cycles against
the real CPU bulk-session and RPC engines. Its transport uses host-memory copies;
it tests the protocol and ownership state machines, not GPUDirect DMA.

CUDA SDK header checks cover the device implementation. Linux NVCC compilation,
GPU memory visibility, NIC error handling and sustained RDMA runs still require
hardware validation. The existing GPU RPC smoke now drives the combined control
and bulk progress helper, but its echo workload does not exercise bulk DMA.
