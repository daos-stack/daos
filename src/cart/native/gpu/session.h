/*
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef CRT_NATIVE_GPU_SESSION_H
#define CRT_NATIVE_GPU_SESSION_H
#include "host.h"
#include <stddef.h>
#include <stdint.h>
struct crt_native_config;
namespace crt_gpu
{
struct rpc;
struct session;
struct bulk_session;
struct transfer_pool;
struct session_device {
	rpc             *requests;
	verbs_transport *control, *bulk;
	bulk_session    *leases;
	transfer_pool   *transfers;
};
struct bulk_buffer {
	void    *address;
	size_t   length;
	unsigned access;
};
/* CPU setup only. config must explicitly select GPU execution. Connections use
 * the existing NRC2 two-QP handshake, so the remote server stays on CPU.
 * Device-facing request metadata/slabs are preallocated. Payload buffers must
 * be peer-registerable CUDA allocations and live through session_destroy().
 * The passed stream has exclusive GPU ownership of this session. No CPU
 * service/progress thread runs after setup. Socket liveness and reconnect are
 * host recovery work, not an implicit request-service fallback.
 * On partial cleanup failure, *out retains a handle even on a nonzero result.
 */
int
session_create(const crt_native_config *, const char *local_ipv4, const char *remote_uri,
	       unsigned depth, unsigned frame_size, unsigned timeout_ms, cudaStream_t,
	       const bulk_buffer *, unsigned count, session **out, session_device *device);
/* Stop launching kernels before destroy. Nonblocking EBUSY while stream runs.
 * The socket, allocation and every MR remain owned until both QPs are revoked.
 */
int
session_destroy(session *);
} // namespace crt_gpu
#endif
