/*
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define D_LOGFAC DD_FAC(dfs)
#include "dfs_internal.h"
#include "../gpu/dfs_host.h"
#include "../gpu/xattr_types.h"
_Static_assert(DFS_MAX_XATTR_NAME + 2 == DG_XATTR_KEY && DFS_MAX_XATTR_LEN == DG_XATTR_VALUE,
	       "GPU DFS xattr limits must match libdfs");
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

int
daos_gpu_dfs_namespace_open(dfs_t *dfs, daos_handle_t *oh, struct dg_namespace_mount *out)
{
	if (!oh || !out)
		return EINVAL;
	*oh = DAOS_HDL_INVAL;
	memset(out, 0, sizeof(*out));
	if (!dfs || !dfs->mounted)
		return EINVAL;
	const uint16_t endian = 1;
	if (END_IDX != 88 || sizeof(mode_t) != 4 || sizeof(daos_oclass_id_t) != 4 ||
	    sizeof(uid_t) != 4 || sizeof(gid_t) != 4 || *(const uint8_t *)&endian != 1)
		return ENOTSUP;
	if (dfs->layout_v != DFS_LAYOUT_VERSION || dfs->use_dtx || daos_handle_is_valid(dfs->th))
		return ENOTSUP;
	int rc = daos_obj_open(dfs->coh, dfs->root.oid,
			       dfs->amode == O_RDWR ? DAOS_OO_RW : DAOS_OO_RO, oh, NULL);
	if (rc)
		return daos_der2errno(rc);
	out->root              = (struct dg_oid){dfs->root.oid.lo, dfs->root.oid.hi};
	out->root_mode         = dfs->root.mode;
	out->root_object_class = dfs->root.d.oclass;
	out->root_uid          = dfs->root_stbuf.st_uid;
	out->root_gid          = dfs->root_stbuf.st_gid;
	out->uid               = geteuid();
	out->gid               = getegid();
	out->chunk_size = dfs->root.d.chunk_size ? dfs->root.d.chunk_size : dfs->attr.da_chunk_size;
	out->writable   = dfs->amode == O_RDWR;
	return 0;
}
