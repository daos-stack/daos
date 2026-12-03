/*
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef CRT_NATIVE_GPU_STATUS_CUH
#define CRT_NATIVE_GPU_STATUS_CUH
#include <stdint.h>
namespace crt_gpu
{
enum class error : uint32_t {
	ok,
	again,
	invalid,
	stale,
	busy,
	protocol,
	transport,
	recovery,
	canceled
};
struct completion {
	bool     receive;
	uint32_t index, bytes;
	error    result;
};
} // namespace crt_gpu
#endif
