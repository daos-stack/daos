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
 * Device progress performs lookup, exclusive create, mkdir and close. Root's
 * generation-tagged handle is 1<<16. Existing container/pool/DFS handles must
 * remain open. No CPU thread services device requests. Returns errno/DER like
 * client_create. A cleanup failure preserves *out for explicit teardown retry.
 */
int
namespace_client_create(dfs_t *, const crt_native_config *, const char *local_ipv4, const options &,
			cudaStream_t, uint32_t handle_capacity, uint32_t oid_count,
			namespace_client **out, namespace_device *);
int
namespace_client_destroy(namespace_client *);
} // namespace daos_gpu
#endif
