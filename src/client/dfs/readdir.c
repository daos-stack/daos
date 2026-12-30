/**
 * (C) Copyright 2018-2024 Intel Corporation.
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */

/** DFS object metadata ops */

#define D_LOGFAC DD_FAC(dfs)

#include <daos/common.h>

#include <daos/object.h>
#include <daos/event.h>
#include <daos/task.h>

#include "dfs_internal.h"

int
readdir_int(dfs_t *dfs, dfs_obj_t *obj, daos_anchor_t *anchor, uint32_t *nr, struct dirent *dirs,
	    struct stat *stbufs)
{
	daos_key_desc_t *kds;
	char            *enum_buf;
	uint32_t         number, key_nr, i;
	d_sg_list_t      sgl;
	int              rc = 0;

	if (dfs == NULL || !dfs->mounted)
		return EINVAL;
	if (obj == NULL || !S_ISDIR(obj->mode))
		return ENOTDIR;
	if (*nr == 0)
		return 0;
	if (dirs == NULL || anchor == NULL)
		return EINVAL;

	D_ALLOC_ARRAY(kds, *nr);
	if (kds == NULL)
		return ENOMEM;

	D_ALLOC_ARRAY(enum_buf, *nr * DFS_MAX_NAME);
	if (enum_buf == NULL) {
		D_FREE(kds);
		return ENOMEM;
	}

	key_nr = 0;
	number = *nr;
	while (!daos_anchor_is_eof(anchor)) {
		d_iov_t iov;
		char   *ptr;

		memset(enum_buf, 0, (*nr) * DFS_MAX_NAME);

		sgl.sg_nr     = 1;
		sgl.sg_nr_out = 0;
		d_iov_set(&iov, enum_buf, (*nr) * DFS_MAX_NAME);
		sgl.sg_iovs = &iov;

		rc = daos_obj_list_dkey(obj->oh, dfs->th, &number, kds, &sgl, anchor, NULL);
		if (rc)
			D_GOTO(out, rc = daos_der2errno(rc));

		for (ptr = enum_buf, i = 0; i < number; i++) {
			memcpy(dirs[key_nr].d_name, ptr, kds[i].kd_key_len);
			dirs[key_nr].d_name[kds[i].kd_key_len] = '\0';
			ptr += kds[i].kd_key_len;

			/** stat the entry if requested */
			if (stbufs) {
				rc = entry_stat(dfs, dfs->th, obj->oh, dirs[key_nr].d_name,
						kds[i].kd_key_len, NULL, true, &stbufs[key_nr],
						NULL);
				if (rc) {
					D_ERROR("Failed to stat entry '%s': %d (%s)\n",
						dirs[key_nr].d_name, rc, strerror(rc));
					D_GOTO(out, rc);
				}
			}
			key_nr++;
		}
		number = *nr - key_nr;
		if (number == 0)
			break;
	}
	*nr = key_nr;
	DFS_OP_STAT_INCR(dfs, DOS_READDIR);

out:
	D_FREE(enum_buf);
	D_FREE(kds);
	return rc;
}

int
dfs_readdir(dfs_t *dfs, dfs_obj_t *obj, daos_anchor_t *anchor, uint32_t *nr, struct dirent *dirs)
{
	return readdir_int(dfs, obj, anchor, nr, dirs, NULL);
}

int
dfs_readdirplus(dfs_t *dfs, dfs_obj_t *obj, daos_anchor_t *anchor, uint32_t *nr,
		struct dirent *dirs, struct stat *stbufs)
{
	return readdir_int(dfs, obj, anchor, nr, dirs, stbufs);
}

int
dfs_iterate(dfs_t *dfs, dfs_obj_t *obj, daos_anchor_t *anchor, uint32_t *nr, size_t size,
	    dfs_filler_cb_t op, void *udata)
{
	daos_key_desc_t *kds;
	d_sg_list_t      sgl;
	d_iov_t          iov;
	uint32_t         num, keys_nr;
	char            *enum_buf, *ptr;
	int              rc = 0;

	if (dfs == NULL || !dfs->mounted)
		return EINVAL;
	if (obj == NULL || !S_ISDIR(obj->mode))
		return ENOTDIR;
	if (size == 0 || *nr == 0)
		return 0;
	if (anchor == NULL)
		return EINVAL;

	num = *nr;
	D_ALLOC_ARRAY(kds, num);
	if (kds == NULL)
		return ENOMEM;

	/** Allocate a buffer to store the entry keys */
	D_ALLOC_ARRAY(enum_buf, size);
	if (enum_buf == NULL) {
		D_FREE(kds);
		return ENOMEM;
	}

	sgl.sg_nr     = 1;
	sgl.sg_nr_out = 0;
	d_iov_set(&iov, enum_buf, size);
	sgl.sg_iovs = &iov;
	keys_nr     = 0;
	ptr         = enum_buf;

	while (!daos_anchor_is_eof(anchor)) {
		uint32_t i;

		/*
		 * list num or less entries, but not more than we can fit in
		 * enum_buf
		 */
		rc = daos_obj_list_dkey(obj->oh, dfs->th, &num, kds, &sgl, anchor, NULL);
		if (rc)
			D_GOTO(out, rc = daos_der2errno(rc));

		/** for every entry, issue the filler cb */
		for (i = 0; i < num; i++) {
			if (op) {
				char name[DFS_MAX_NAME + 1];

				memcpy(name, ptr, kds[i].kd_key_len);
				name[kds[i].kd_key_len] = '\0';
				rc                      = op(dfs, obj, name, udata);
				if (rc)
					D_GOTO(out, rc);
			}

			/** advance pointer to next entry */
			ptr += kds[i].kd_key_len;
			/** adjust size of buffer data remaining */
			size -= kds[i].kd_key_len;
			keys_nr++;
		}
		num = *nr - keys_nr;
		/** stop if no more size or entries available to fill */
		if (size == 0 || num == 0)
			break;
		/** adjust iov for iteration */
		d_iov_set(&iov, ptr, size);
	}

	*nr = keys_nr;
	DFS_OP_STAT_INCR(dfs, DOS_READDIR);
out:
	D_FREE(kds);
	D_FREE(enum_buf);
	return rc;
}

/*
 * dfs_readdir_x(): readdir with each entry's mode and oid carried in the enumeration.
 *
 * Uses the object enumeration RPC (dkey + akey + recx), asking the server with DIOF_ENUM_INLINE to
 * inline the DFS_INODE array data.  The reply is a sequence of key descriptors: OBJ (the oid), DKEY
 * (the entry name), AKEY, and RECX records each followed by its inline data.  A dkey can be split
 * across replies when the buffer fills, so the parser state lives in the iterator.
 */

#define XITER_KDS_NR   512
#define XITER_BUF_INIT (128 * 1024)
/* Bytes of the DFS_INODE array needed: mode and oid */
#define XINODE_NEED    (OID_IDX + sizeof(daos_obj_id_t))

struct dfs_xiter {
	daos_anchor_t        xi_anchor;
	daos_anchor_t        xi_dkey_anchor;
	daos_anchor_t        xi_akey_anchor;
	/** entries parsed and not yet handed out */
	struct dfs_dirent_x *xi_ready;
	uint32_t             xi_nready;
	uint32_t             xi_cap;
	uint32_t             xi_head;
	/** entry being assembled; the inode bytes seen so far and which of them are valid */
	struct dfs_dirent_x  xi_cur;
	bool                 xi_has_cur;
	bool                 xi_akey_inode;
	uint8_t              xi_img[XINODE_NEED];
	bool                 xi_have[XINODE_NEED];
	bool                 xi_eof;
	/** reply buffer, grown on -DER_KEY2BIG */
	char                *xi_buf;
	size_t               xi_buf_len;
	/** key descriptors for the reply; kept here, too big for the stack */
	daos_key_desc_t      xi_kds[XITER_KDS_NR];
};

int
dfs_xiter_create(struct dfs_xiter **it)
{
	struct dfs_xiter *xi;

	D_ALLOC_PTR(xi);
	if (xi == NULL)
		return ENOMEM;
	*it = xi;
	return 0;
}

void
dfs_xiter_destroy(struct dfs_xiter *it)
{
	if (it == NULL)
		return;
	D_FREE(it->xi_ready);
	D_FREE(it->xi_buf);
	D_FREE(it);
}

bool
dfs_xiter_eof(struct dfs_xiter *it)
{
	return it->xi_eof && it->xi_head == it->xi_nready;
}

/* Hand the entry being assembled to the ready list */
static int
xiter_flush(struct dfs_xiter *it)
{
	size_t i;

	if (!it->xi_has_cur)
		return 0;

	it->xi_cur.dx_inline = true;
	for (i = 0; i < XINODE_NEED; i++)
		if (!it->xi_have[i])
			it->xi_cur.dx_inline = false;
	if (it->xi_cur.dx_inline) {
		memcpy(&it->xi_cur.dx_mode, &it->xi_img[MODE_IDX], sizeof(mode_t));
		memcpy(&it->xi_cur.dx_oid, &it->xi_img[OID_IDX], sizeof(daos_obj_id_t));
		/* A symlink has no object, the caller has to look it up */
		if (S_ISLNK(it->xi_cur.dx_mode))
			it->xi_cur.dx_inline = false;
	}

	if (it->xi_nready == it->xi_cap) {
		uint32_t             ncap = it->xi_cap ? it->xi_cap * 2 : 256;
		struct dfs_dirent_x *n;

		D_REALLOC_ARRAY(n, it->xi_ready, it->xi_cap, ncap);
		if (n == NULL)
			return ENOMEM;
		it->xi_ready = n;
		it->xi_cap   = ncap;
	}
	it->xi_ready[it->xi_nready++] = it->xi_cur;
	it->xi_has_cur                = false;
	return 0;
}

static int
xiter_new_dkey(struct dfs_xiter *it, const char *name, size_t len)
{
	int rc;

	if (len > DFS_MAX_NAME)
		return EINVAL;
	/* The server may repeat the dkey when it resumes inside one */
	if (it->xi_has_cur && strlen(it->xi_cur.dx_name) == len &&
	    memcmp(it->xi_cur.dx_name, name, len) == 0)
		return 0;

	rc = xiter_flush(it);
	if (rc)
		return rc;
	memset(&it->xi_cur, 0, sizeof(it->xi_cur));
	memcpy(it->xi_cur.dx_name, name, len);
	memset(it->xi_have, 0, sizeof(it->xi_have));
	it->xi_has_cur   = true;
	it->xi_akey_inode = false;
	return 0;
}

/* One kds entry of type RECX holds consecutive records, each followed by its inline data */
static void
xiter_recxs(struct dfs_xiter *it, const char *ptr, size_t len)
{
	size_t off = 0;

	while (off + sizeof(struct obj_enum_rec) <= len) {
		const struct obj_enum_rec *rec = (const void *)(ptr + off);
		size_t                     dlen = rec->rec_recx.rx_nr * rec->rec_size;
		const uint8_t             *data;
		uint64_t                   i, idx = rec->rec_recx.rx_idx;

		off += sizeof(*rec);
		if (!(rec->rec_flags & RECX_INLINE))
			continue;
		if (off + dlen > len)
			return;
		data = (const uint8_t *)(ptr + off);
		off += dlen;

		if (!it->xi_akey_inode || rec->rec_size != 1)
			continue;
		/* Visible extents of the inode do not overlap; copy the part we need */
		for (i = 0; i < dlen && idx + i < XINODE_NEED; i++) {
			it->xi_img[idx + i]  = data[i];
			it->xi_have[idx + i] = true;
		}
	}
}

static int
xiter_parse(struct dfs_xiter *it, daos_key_desc_t *kds, uint32_t nr, const char *buf)
{
	const char *ptr = buf;
	uint32_t    i;
	int         rc = 0;

	for (i = 0; i < nr && rc == 0; i++) {
		size_t len = kds[i].kd_key_len;

		switch (kds[i].kd_val_type) {
		case OBJ_ITER_DKEY:
			rc = xiter_new_dkey(it, ptr, len);
			break;
		case OBJ_ITER_AKEY:
			it->xi_akey_inode = (len == sizeof(INODE_AKEY_NAME) - 1 &&
					     memcmp(ptr, INODE_AKEY_NAME, len) == 0);
			break;
		case OBJ_ITER_RECX:
			if (it->xi_has_cur)
				xiter_recxs(it, ptr, len);
			break;
		default: /* object id, punch epochs, single values: nothing for us */
			break;
		}
		ptr += len;
	}
	return rc;
}

static int
xiter_fetch(dfs_t *dfs, dfs_obj_t *obj, struct dfs_xiter *it)
{
	daos_key_desc_t *kds = it->xi_kds;
	d_sg_list_t     sgl;
	d_iov_t         iov;
	tse_task_t     *task;
	daos_size_t     size = 0;
	uint32_t        nr;
	int             rc;

	if (it->xi_buf == NULL) {
		D_ALLOC(it->xi_buf, XITER_BUF_INIT);
		if (it->xi_buf == NULL)
			return ENOMEM;
		it->xi_buf_len = XITER_BUF_INIT;
	}

again:
	memset(kds, 0, sizeof(it->xi_kds));
	nr             = XITER_KDS_NR;
	sgl.sg_nr      = 1;
	sgl.sg_nr_out  = 0;
	sgl.sg_iovs    = &iov;
	d_iov_set(&iov, it->xi_buf, it->xi_buf_len);

	daos_anchor_set_flags(&it->xi_dkey_anchor, DIOF_ENUM_INLINE);
	rc = dc_obj_list_obj_task_create(obj->oh, dfs->th, NULL, NULL, NULL, &size, &nr, kds, &sgl,
					 &it->xi_anchor, &it->xi_dkey_anchor, &it->xi_akey_anchor, true,
					 NULL, NULL, NULL, &task);
	if (rc)
		return daos_der2errno(rc);
	rc = dc_task_schedule(task, true);
	if (rc == -DER_KEY2BIG) {
		char  *nb;
		size_t nl = roundup(kds[0].kd_key_len * 2, 8);

		if (nl <= it->xi_buf_len)
			nl = it->xi_buf_len * 2;
		D_REALLOC(nb, it->xi_buf, it->xi_buf_len, nl);
		if (nb == NULL)
			return ENOMEM;
		it->xi_buf     = nb;
		it->xi_buf_len = nl;
		goto again;
	}
	if (rc)
		return daos_der2errno(rc);

	rc = xiter_parse(it, kds, nr, it->xi_buf);
	if (rc)
		return rc;

	if (daos_anchor_is_eof(&it->xi_dkey_anchor)) {
		rc = xiter_flush(it);
		if (rc)
			return rc;
		it->xi_eof = true;
	}
	return 0;
}

int
dfs_readdir_x(dfs_t *dfs, dfs_obj_t *obj, struct dfs_xiter *it, uint32_t *nr,
	      struct dfs_dirent_x *out)
{
	uint32_t n = 0;
	int      rc;

	if (dfs == NULL || !dfs->mounted)
		return EINVAL;
	if (obj == NULL || !S_ISDIR(obj->mode))
		return ENOTDIR;
	if (it == NULL || out == NULL || nr == NULL)
		return EINVAL;

	/* Refill until something is ready or the directory is done */
	while (it->xi_head == it->xi_nready && !it->xi_eof) {
		it->xi_head = it->xi_nready = 0;
		rc = xiter_fetch(dfs, obj, it);
		if (rc)
			return rc;
	}

	while (n < *nr && it->xi_head < it->xi_nready)
		out[n++] = it->xi_ready[it->xi_head++];
	*nr = n;
	DFS_OP_STAT_INCR(dfs, DOS_READDIR);
	return 0;
}
