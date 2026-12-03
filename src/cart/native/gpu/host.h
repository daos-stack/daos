/*
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef CRT_NATIVE_GPU_HOST_H
#define CRT_NATIVE_GPU_HOST_H
#include <cuda_runtime_api.h>
struct crt_native_ep;
struct crt_native_mr;
namespace crt_gpu
{
struct verbs_transport;
}
/* Private GPUNetIO setup API. Lease only a freshly opened/connected endpoint
 * without a host channel or accepted operations. This is exclusive ownership:
 * host posting, progress and teardown return EBUSY until lease_end succeeds.
 * All MRs are retained for the lease, including bulk buffers exposed to peers.
 * Do not launch work on a stream other than owner_stream. Do not destroy that
 * stream or the allocations until lease_end has revoked remote DMA.
 */
int
crt_native_gpu_lease_begin(crt_native_ep *, crt_native_mr *const *, unsigned,
			   cudaStream_t owner_stream, crt_gpu::verbs_transport **device);
/* Nonblocking: EBUSY while owner_stream is running. On success both device
 * execution and remote DMA are stopped, endpoint is permanently closing, and
 * device view is invalid. No timeout or kernel return alone proves remote
 * quiescence. Retry cleanup errors while preserving this handle and all MRs.
 */
int
crt_native_gpu_lease_end(crt_native_ep *);
#endif
