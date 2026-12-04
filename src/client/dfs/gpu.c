/*
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define D_LOGFAC DD_FAC(dfs)
#include "dfs_internal.h"
#include "../gpu/dfs_host.h"
int
daos_gpu_dfs_oid_reserve(dfs_t *dfs, uint32_t count, daos_oclass_id_t file_class,
			 daos_oclass_id_t directory_class, struct dg_oid_lease *out)
{
	if (!out)
		return EINVAL;
	memset(out, 0, sizeof(*out));
	if (!dfs || !dfs->mounted || !count)
		return EINVAL;
	if (dfs->amode != O_RDWR)
		return EACCES;
	if (daos_handle_is_valid(dfs->th))
		return ENOTSUP;
	daos_obj_id_t file = {0}, directory = {0};
	int           rc = daos_obj_generate_oid(dfs->coh, &file, DAOS_OT_ARRAY_BYTE, file_class,
						 dfs->file_oclass_hint, 0);
	if (!rc)
		rc = daos_obj_generate_oid(dfs->coh, &directory, DAOS_OT_MULTI_HASHED,
					   directory_class, dfs->dir_oclass_hint, 0);
	if (rc)
		return daos_der2errno(rc);
	uint64_t lo = 0;
	rc          = daos_cont_alloc_oids(dfs->coh, 1, &lo, NULL);
	if (rc)
		return daos_der2errno(rc);
	/* Prefix zero contains the DFS superblock/root. Do not hand it to the
	 * GPU even if a damaged/legacy allocator returns it. */
	if (!lo)
		return EIO;
	*out = (struct dg_oid_lease){DG_OID_LEASE_ABI, count, lo, file.hi, directory.hi};
	return 0;
}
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
