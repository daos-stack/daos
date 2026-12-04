/*
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef DAOS_GPU_DFS_HOST_H
#define DAOS_GPU_DFS_HOST_H
#include <daos_fs.h>
#include "oid_types.h"
#include "namespace_types.h"
#ifdef __cplusplus
extern "C" {
#endif
/* Setup-only snapshot of a pre-opened regular file. Opens an independent raw
 * object handle; caller owns it until daos_obj_close. DFS/namespace handles
 * must remain open. No append, snapshot mounts or implicit transactions. */
int
daos_gpu_dfs_open(dfs_t *, dfs_obj_t *, daos_handle_t *, uint64_t *chunk, uint32_t *readable,
		  uint32_t *writable);
/* Setup only. Reserve a new container prefix, independent of the CPU DFS
 * mount's OID allocator. A failed setup may burn a prefix but never reuses it.
 * The caller must not duplicate/reinitialize the returned live lease.
 * Returns positive errno, consistently with libdfs.
 */
int
daos_gpu_dfs_namespace_open(dfs_t *, daos_handle_t *, struct dg_namespace_mount *);
int
daos_gpu_dfs_oid_reserve(dfs_t *, uint32_t count, daos_oclass_id_t file_class,
			 daos_oclass_id_t directory_class, struct dg_oid_lease *);
#ifdef __cplusplus
}
#endif
#endif
