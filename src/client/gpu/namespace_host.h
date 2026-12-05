/*
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef DAOS_GPU_NAMESPACE_HOST_H
#define DAOS_GPU_NAMESPACE_HOST_H
#include "client_host.h"
namespace daos_gpu
{
struct namespace_client;
struct namespace_device;
/* Setup creates all target connections and registers the private inode buffer.
 * Device progress performs namespace, directory-enumeration and positional file operations. Up to
 * 63 application buffers may be registered; one additional registration stays private. Root's
 * generation-tagged handle is 1<<16. Existing container/pool/DFS handles must remain open. The
 * optional buffers/count list supplies registered GPU payloads for I/O through GPU-opened handles.
 * Keep these allocations alive until destruction succeeds. No CPU thread services device requests.
 * Rename/unlink/rmdir execute native CPD transactions and invalidate handles to removed or
 * replaced objects. Writable sessions negotiate space for full-map mutations and the configured
 * xattr budget. Writable namespaces register a private bounded xattr arena in addition to
 * application buffers. Returns errno/DER like client_create. Cleanup failure preserves *out for
 * explicit teardown retry.
 */
int
namespace_client_create(dfs_t *, const crt_native_config *, const char *local_ipv4, const options &,
			cudaStream_t, uint32_t handle_capacity, uint32_t oid_count,
			namespace_client          **out, namespace_device *,
			const crt_gpu::bulk_buffer *buffers = nullptr, unsigned count = 0);
int
namespace_client_destroy(namespace_client *);
} // namespace daos_gpu
#endif
