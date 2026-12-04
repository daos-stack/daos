/*
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define D_LOGFAC DD_FAC(dfs)
#include "dfs_internal.h"
#include "../gpu/dfs_host.h"
int
daos_gpu_dfs_open(dfs_t *dfs, dfs_obj_t *obj, daos_handle_t *out, uint64_t *chunk,
		  uint32_t *readable, uint32_t *writable)
{
	if (!dfs || !obj || !out || !chunk || !readable || !writable || !dfs->mounted ||
	    obj->dfs != dfs || !S_ISREG(obj->mode))
		return EINVAL;
	*out = DAOS_HDL_INVAL;
	if (daos_handle_is_valid(dfs->th) || (obj->flags & O_APPEND))
		return ENOTSUP;
	int rc = dfs_get_chunk_size(obj, chunk);
	if (rc)
		return rc;
	if (!*chunk || daos_obj_id2type(obj->oid) != DAOS_OT_ARRAY_BYTE)
		return ENOTSUP;
	*readable = (obj->flags & O_ACCMODE) != O_WRONLY;
	*writable = (obj->flags & O_ACCMODE) != O_RDONLY && dfs->amode == O_RDWR;
	rc = daos_obj_open(dfs->coh, obj->oid, *writable ? DAOS_OO_RW : DAOS_OO_RO, out, NULL);
	return daos_der2errno(rc);
}
