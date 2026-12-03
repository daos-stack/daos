/*
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "../gpu_state.h"
#include <assert.h>
#include <stdio.h>
int
main(void)
{
	struct gpu_operation o = {.length = 4096, .state = CRT_GPU_QUEUED};
	assert(crt_gpu_retire(&o) == EBUSY);
	assert(crt_gpu_cancel(&o, false) == EBUSY && o.state == CRT_GPU_QUEUED);
	assert(crt_gpu_finish(&o, 4096) == EINVAL);
	o.state = CRT_GPU_POSTED;
	assert(crt_gpu_finish(&o, 4097) == EINVAL && o.state == CRT_GPU_POSTED);
	assert(crt_gpu_retire(&o) == EBUSY);
	assert(crt_gpu_finish(&o, 4096) == 0 && o.state == CRT_GPU_DONE);
	assert(o.bytes == 4096 && crt_gpu_retire(&o) == 0 && o.state == CRT_GPU_FREE);
	assert(crt_gpu_retire(&o) == EBUSY);
	o.state = CRT_GPU_POSTED;
	assert(crt_gpu_cancel(&o, false) == EBUSY && o.state == CRT_GPU_POSTED);
	assert(crt_gpu_cancel(&o, true) == 0 && crt_gpu_retire(&o) == 0);
	assert(crt_gpu_cancel(&o, true) == 0 && o.state == CRT_GPU_FREE);
	assert(crt_gpu_admit(true, 0, 256, false, 0, 16) == EAGAIN);
	assert(crt_gpu_admit(false, 256, 256, false, 0, 16) == EAGAIN);
	assert(crt_gpu_admit(false, 16, 256, true, 16, 16) == EAGAIN);
	assert(crt_gpu_admit(false, 16, 256, false, 16, 16) == 0);
	assert(crt_gpu_admit(false, 16, 256, true, 15, 16) == 0);
	puts("GPU ownership: stream exclusion, bounds, RDMA credits and quiescence passed");
	return 0;
}
