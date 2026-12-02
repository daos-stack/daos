/**
 * (C) Copyright 2018-2024 Intel Corporation.
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */

/** DFS file ops */

#define D_LOGFAC DD_FAC(dfs)

#include <daos/array.h>
#include <daos/common.h>
#include <daos/object.h>
#include "dfs_internal.h"

int
dfs_get_file_oh(dfs_obj_t *obj, daos_handle_t *oh)
{
	if (obj == NULL || !S_ISREG(obj->mode))
		return EINVAL;
	if (oh == NULL)
		return EINVAL;

	oh->cookie = obj->oh.cookie;
	return 0;
}

int
dfs_get_chunk_size(dfs_obj_t *obj, daos_size_t *chunk_size)
{
	daos_size_t cell_size;
	int         rc;

	if (obj == NULL || !S_ISREG(obj->mode))
		return EINVAL;
	if (chunk_size == NULL)
		return EINVAL;

	rc = daos_array_get_attr(obj->oh, chunk_size, &cell_size);
	if (rc)
		return daos_der2errno(rc);

	D_ASSERT(cell_size == 1);
	return 0;
}

/** write the chunk size field of the inode stored under @dkey in object @oh */
static int
update_inode_csize(daos_handle_t oh, daos_key_t *dkey, daos_size_t csize)
{
	d_sg_list_t sgl;
	d_iov_t     sg_iov;
	daos_iod_t  iod;
	daos_recx_t recx;
	int         rc;

	/** set akey as the inode name */
	d_iov_set(&iod.iod_name, INODE_AKEY_NAME, sizeof(INODE_AKEY_NAME) - 1);
	iod.iod_nr    = 1;
	iod.iod_size  = 1;
	recx.rx_idx   = CSIZE_IDX;
	recx.rx_nr    = sizeof(daos_size_t);
	iod.iod_recxs = &recx;
	iod.iod_type  = DAOS_IOD_ARRAY;

	/** set sgl for update */
	d_iov_set(&sg_iov, &csize, sizeof(daos_size_t));
	sgl.sg_nr     = 1;
	sgl.sg_nr_out = 0;
	sgl.sg_iovs   = &sg_iov;

	rc = daos_obj_update(oh, DAOS_TX_NONE, DAOS_COND_DKEY_UPDATE, dkey, 1, &iod, &sgl, NULL);
	if (rc) {
		D_ERROR("Failed to update chunk size: " DF_RC "\n", DP_RC(rc));
		return daos_der2errno(rc);
	}
	return 0;
}

/** update the chunk size in the entry of obj */
static int
set_chunk_size(dfs_t *dfs, dfs_obj_t *obj, daos_size_t csize)
{
	daos_handle_t oh;
	daos_key_t    dkey;
	int           rc, rc2;

	/** Open parent object and fetch entry of obj from it */
	rc = daos_obj_open(dfs->coh, obj->parent_oid, DAOS_OO_RW, &oh, NULL);
	if (rc)
		return daos_der2errno(rc);

	/** set dkey as the entry name */
	d_iov_set(&dkey, (void *)obj->name, strlen(obj->name));
	rc = update_inode_csize(oh, &dkey, csize);

	rc2 = daos_obj_close(oh, NULL);
	if (rc == 0)
		rc = daos_der2errno(rc2);
	return rc;
}

/*
 * Update the chunk size in the GIT inode of a hardlinked file. Its other names keep the old chunk
 * size in their entries until the DFS checker fixes hardlinks, which copies the GIT chunk size to
 * every name.
 */
static int
set_git_chunk_size(dfs_t *dfs, dfs_obj_t *obj, daos_size_t csize)
{
	struct dfs_entry entry = {0};
	daos_key_t       dkey;
	int              rc;

	if (!daos_handle_is_valid(dfs->git_oh))
		return ENOTSUP;

	rc = git_fetch_entry(dfs->git_oh, DAOS_TX_NONE, &obj->oid, &entry, 0, NULL, NULL, NULL);
	if (rc)
		return rc;

	d_iov_set(&dkey, &obj->oid, sizeof(obj->oid));
	rc = update_inode_csize(dfs->git_oh, &dkey, csize);
	if (rc)
		return rc;

	if (entry.link_cnt > 1)
		D_PRINT("%s is one of " DF_U64 " names of the same file. Use daos fs check "
			"--flags=fix-hl so that all names use the new chunk size\n",
			obj->name, entry.link_cnt);
	return 0;
}

int
dfs_obj_set_chunk_size(dfs_t *dfs, dfs_obj_t *obj, int flags, daos_size_t csize)
{
	int rc;

	if (dfs == NULL || !dfs->mounted)
		return EINVAL;
	if (obj == NULL)
		return EINVAL;
	if (!S_ISDIR(obj->mode))
		return ENOTSUP;
	if (csize == 0)
		csize = dfs->attr.da_chunk_size;

	rc = set_chunk_size(dfs, obj, csize);
	if (rc)
		return rc;

	/** if this is the root dir, we need to update the cached handle csize */
	if (daos_oid_cmp(obj->oid, dfs->root.oid) == 0)
		dfs->root.d.chunk_size = csize;

	return 0;
}

int
dfs_file_update_chunk_size(dfs_t *dfs, dfs_obj_t *obj, daos_size_t csize)
{
	int rc;

	if (dfs == NULL || !dfs->mounted)
		return EINVAL;
	if (obj == NULL)
		return EINVAL;
	if (!S_ISREG(obj->mode))
		return EINVAL;
	if (csize == 0)
		csize = dfs->attr.da_chunk_size;

	rc = set_chunk_size(dfs, obj, csize);
	if (rc)
		return rc;

	/*
	 * If the file is a hardlink, update its GIT entry too, so that its other names pick up the
	 * new chunk size when the DFS checker fixes hardlinks or new hardlinks are created later by
	 * dfs.
	 */
	if (DFS_IS_HARDLINK(obj->mode)) {
		rc = set_git_chunk_size(dfs, obj, csize);
		if (rc)
			return rc;
	}

	/* need to update the array handle chunk size */
	rc = daos_array_update_chunk_size(obj->oh, csize);
	if (rc)
		return daos_der2errno(rc);

	return 0;
}

int
dfs_get_size(dfs_t *dfs, dfs_obj_t *obj, daos_size_t *size)
{
	int rc;

	if (dfs == NULL || !dfs->mounted)
		return EINVAL;
	if (obj == NULL || !S_ISREG(obj->mode))
		return EINVAL;
	if (size == NULL)
		return EINVAL;

	rc = daos_array_get_size(obj->oh, dfs->th, size, NULL);
	return daos_der2errno(rc);
}
