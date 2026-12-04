/*
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef DAOS_GPU_CLIENT_CUH
#define DAOS_GPU_CLIENT_CUH
#include "dfs.cuh"
#include "../../cart/native/gpu/progress.cuh"
namespace daos_gpu
{
struct device_client {
	context                *requests;
	object_engine          *objects;
	crt_gpu::session_device transport;
	dfs_engine             *files = nullptr;
};
#if defined(__CUDACC__) || defined(__CUDA__)
__device__ inline uint64_t
timer_ns()
{
	uint64_t value;
	asm volatile("mov.u64 %0, %%globaltimer;" : "=l"(value));
	return value;
}
__device__ inline status
progress(device_client &c, unsigned budget = 32)
{
	if (!c.objects || !c.requests)
		return status::invalid;
	auto rc = c.files ? dfs_drive(*c.files, timer_ns(), budget)
			  : object_drive(*c.objects, timer_ns(), budget);
	if (rc != status::ok && rc != status::again) {
		store(c.requests->accepting, 0);
		return rc;
	}
	auto network = crt_gpu::progress(c.transport, budget);
	if (network == crt_gpu::error::recovery) {
		store(c.requests->accepting, 0);
		return object_fail(*c.objects, status::recovery);
	}
	if (network != crt_gpu::error::ok && network != crt_gpu::error::again) {
		store(c.requests->accepting, 0);
		return object_fail(*c.objects, status::protocol);
	}
	return c.files ? dfs_drive(*c.files, timer_ns(), budget)
		       : object_drive(*c.objects, timer_ns(), budget);
}
__device__ inline bool
idle(const device_client &c)
{
	if (!c.objects || c.objects->fault != status::ok || c.objects->pending)
		return false;
	if (c.files && c.files->active)
		return false;
	for (uint32_t i = 0; i < c.objects->rpc->depth; i++)
		if (c.objects->calls[i].request_slot)
			return false;
	for (uint32_t l = 0; l < c.requests->lane_count; l++)
		for (uint32_t i = 0; i < c.requests->depth; i++) {
			auto    &s = c.requests->slots[size_t(l) * c.requests->depth + i];
			uint32_t p = load(s.phase);
			if (p == uint32_t(state::ready) || p == uint32_t(state::active))
				return false;
		}
	return crt_gpu::idle(c.transport);
}
#endif
} // namespace daos_gpu
#endif
