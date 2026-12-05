/*
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef DAOS_GPU_CLIENT_HOST_H
#define DAOS_GPU_CLIENT_HOST_H
#include "object_host.h"
#include "dfs_host.h"
#include "../../cart/native/gpu/session.h"
namespace daos_gpu
{
struct device_client;
struct client;
struct options {
	unsigned dkey_length = 16, akey_length = 16;
	unsigned depth = 8, lanes = 1, queue_depth = 8, timeout_seconds = 30;
	/* Namespace rename value-byte limit, 0..65536; zero allows empty values. */
	uint32_t rename_xattr_budget = DG_XATTR_DEFAULT_BUDGET;
	uint64_t clock_lifetime_ns   = 300ULL * 1000000000;
};
/* Setup may execute CPU DAOS APIs, then CPU involvement ends until teardown or
 * explicit recovery. One pre-opened MULTI_HASHED object with up to DG_MAX_SHARDS
 * non-replicated shards per client. Keep pool/container handles and CUDA payload allocations
 * alive until destroy succeeds. The stream exclusively owns client progress.
 * Returns positive errno (transport/CUDA setup) or negative DER (DAOS setup).
 * On partial cleanup error, *out retains a handle even on a failed create.
 */
int
client_create(daos_handle_t, const crt_native_config *, const char *local_ipv4, const options &,
	      cudaStream_t, const crt_gpu::bulk_buffer *, unsigned count, client **out,
	      device_client *device);
/* Pre-opened regular byte-array file. CPU setup only; positional read/write
 * dispatch runs on GPU. Keep dfs/file handles open until destroy succeeds.
 * A control-only DFS client may pass nullptr buffers with count zero. */
int
dfs_client_create(dfs_t *, dfs_obj_t *, const crt_native_config *, const char          *local_ipv4,
		  const options &, cudaStream_t, const crt_gpu::bulk_buffer *, unsigned count,
		  client **out, device_client *device);
/* Stop all queue producers and kernels before calling; EBUSY while owner
 * stream is live. Revokes both QPs before freeing any queue, binding or buffer
 * registration. Failure preserves the handle and all still-owned resources.
 */
int
client_destroy(client *);
} // namespace daos_gpu
#endif
