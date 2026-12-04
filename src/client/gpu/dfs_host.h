/*
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef DAOS_GPU_DFS_HOST_H
#define DAOS_GPU_DFS_HOST_H
#include <daos_fs.h>
#ifdef __cplusplus
extern "C" {
#endif
/* Setup-only snapshot of a pre-opened regular file. Opens an independent raw
 * object handle; caller owns it until daos_obj_close. DFS/namespace handles
 * must remain open. No append, snapshot mounts or implicit transactions. */
int
daos_gpu_dfs_open(dfs_t *, dfs_obj_t *, daos_handle_t *, uint64_t *chunk, uint32_t *readable,
		  uint32_t *writable);
#ifdef __cplusplus
}
#endif
#endif
