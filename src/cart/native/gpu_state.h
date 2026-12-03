/*
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef CRT_NATIVE_GPU_STATE_H
#define CRT_NATIVE_GPU_STATE_H
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#if defined(__CUDACC__) || defined(__CUDA__)
#define CRT_GPU_HD __host__ __device__
#else
#define CRT_GPU_HD
#endif

enum crt_gpu_state { CRT_GPU_FREE, CRT_GPU_QUEUED, CRT_GPU_POSTED, CRT_GPU_DONE };
/* CPU and device ownership is separated by CUDA stream completion, not by
 * volatile accesses. The CPU cannot change/read records while a kernel owns
 * them, and no record or associated MR is reused before retirement.
 */
struct gpu_operation {
	uint64_t address, remote, length, ticket;
	uint32_t lkey, rkey, opcode, state, bytes;
};
CRT_GPU_HD static inline int
crt_gpu_finish(struct gpu_operation *o, uint32_t bytes)
{
	if (o->state != CRT_GPU_POSTED || bytes > o->length)
		return EINVAL;
	o->bytes = bytes;
	o->state = CRT_GPU_DONE;
	return 0;
}
CRT_GPU_HD static inline int
crt_gpu_retire(struct gpu_operation *o)
{
	if (o->state != CRT_GPU_DONE)
		return EBUSY;
	o->state = CRT_GPU_FREE;
	return 0;
}
static inline int
crt_gpu_cancel(struct gpu_operation *o, bool remotely_quiesced)
{
	if (!remotely_quiesced)
		return EBUSY;
	if (o->state != CRT_GPU_FREE)
		o->state = CRT_GPU_DONE;
	return 0;
}
static inline int
crt_gpu_admit(bool kernel_running, unsigned used, unsigned depth, bool is_read, unsigned reads,
	      unsigned read_limit)
{
	if (kernel_running || used >= depth || (is_read && reads >= read_limit))
		return EAGAIN;
	return 0;
}
#undef CRT_GPU_HD
#endif
