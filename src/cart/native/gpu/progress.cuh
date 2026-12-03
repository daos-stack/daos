/*
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef CRT_NATIVE_GPU_PROGRESS_CUH
#define CRT_NATIVE_GPU_PROGRESS_CUH
#include "session.h"
#include "verbs.cuh"
namespace crt_gpu
{
#if defined(__CUDACC__) || defined(__CUDA__)
/* Call from the elected connection owner, including while waiting for an RPC
 * reply: the server can be waiting for our bulk transfer or RELEASE ACK.
 * Return to host recovery on a connection fault, retaining all buffer owners.
 * No CPU fallback or unverified synthetic completion is performed here. */
__device__ inline error
progress(session_device &d, unsigned budget = 32)
{
	if (!d.requests || !d.control || !d.bulk || !d.leases || !d.transfers)
		return error::invalid;
	if (d.requests->fault != error::ok || d.transfers->fault != error::ok ||
	    d.leases->closing) {
		fail(*d.requests, error::recovery);
		d.transfers->fault = error::recovery;
		d.leases->closing  = true;
		return error::recovery;
	}

	auto rc = transfer_progress(*d.transfers, *d.bulk, budget);
	if (rc == error::recovery) {
		fail(*d.requests, error::transport);
		return rc;
	}
	if (rc != error::ok && rc != error::again)
		return rc;
	rc = progress(*d.requests, *d.control, budget);
	if (rc == error::recovery) {
		d.leases->closing  = true;
		d.transfers->fault = error::recovery;
	}
	return rc;
}
/* No live logical requests/leases, including ACK SEND ownership. Posted RQ
 * buffers still belong to the endpoint; only host teardown revokes its DMA. */
__device__ inline bool
idle(const session_device &d)
{
	if (!d.requests || !d.transfers || !d.leases || d.requests->fault != error::ok ||
	    d.transfers->fault != error::ok || d.requests->ack_sending || !bulk_idle(*d.leases))
		return false;
	for (uint32_t i = 0; i < d.requests->depth; i++)
		if (d.requests->calls[i].state != call_state::free)
			return false;
	for (uint32_t i = 0; i < d.transfers->capacity; i++)
		if (d.transfers->transfers[i].active)
			return false;
	return true;
}

#endif
} // namespace crt_gpu
#endif
