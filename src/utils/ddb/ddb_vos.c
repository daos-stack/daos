/**
 * (C) Copyright 2022-2025 Intel Corporation.
 * (C) Copyright 2025 Vdura Inc.
 * (C) Copyright 2025-2026 Hewlett Packard Enterprise Development LP.
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define D_LOGFAC DD_FAC(ddb)

#include <sys/mount.h>
#include <string.h>
#include <sys/vfs.h>

#include <libpmemobj.h>
#include <daos_srv/vos.h>
#include <daos_srv/smd.h>
#include <vos_internal.h>
#include <bio_wal.h>

#include "ddb_common.h"
#include "ddb_parse.h"
#include "ddb_mgmt.h"
#include "ddb_vos.h"
#include "ddb_spdk.h"
#include "ddb_spdk_reinit_wa.h"

#define DF_CSUM_LOC                  DF_UOID " dkey " DF_KEY " akey " DF_KEY
#define DP_CSUM_LOC(oid, dkey, akey) DP_UOID(*(oid)), DP_KEY(dkey), DP_KEY(akey)

#define ddb_vos_iterate(param, iter_type, recursive, anchors, cb, args) \
				vos_iterate(param, iter_type, recursive, \
						anchors, cb, NULL, args, NULL)

static int
create_vos_file_parts(const char *path, const char *db_path, struct vos_file_parts **vf_ptr)
{
	struct vos_file_parts *vf;
	int                    rc;

	D_ALLOC_PTR(vf);
	if (vf == NULL) {
		D_ERROR("Unable to allocate memory for pool path\n");
		rc = -DER_NOMEM;
		goto out;
	}

	rc = ddb_parse_vos_file_parts(path, db_path, vf);
	if (SUCCESS(rc)) {
		*vf_ptr = vf;
	} else {
		D_ERROR("Unable to parse VOS pool path '%s' and DB path '%s'\n", path,
			db_path ? db_path : "(null)");
		D_FREE(vf);
	}

out:
	return rc;
}

int
dv_pool_open(const char *path, const char *db_path, struct ddb_ctx *ctx, daos_handle_t *poh,
	     uint32_t flags, bool write_mode)
{
	int                    rc;
	struct vos_file_parts *vf;
	bool                   can_proceed;

	rc = create_vos_file_parts(path, db_path, &vf);
	if (!SUCCESS(rc))
		return rc;

	rc = dwa_can_proceed(ctx, vf->vf_db_path, &can_proceed);
	if (!SUCCESS(rc))
		goto out_vf;
	if (!can_proceed)
		D_GOTO(out_vf, rc = -DER_ALREADY);

	/**
	 * When the user requests read-only mode (write_mode == false), DDB itself will not attempt
	 * to modify the pool. However, PMEMOBJ performs several operations that do modify the pool
	 * during open and/or close, for example:
	 * - Internal bookkeeping required to ensure resilience in case of an ADR failure (SDS).
	 * - ULOG replay, which restores the pool to a consistent state.
	 * These mechanisms cannot be disabled because they are essential for PMEMOBJ to maintain
	 * the consistency of the pool.
	 *
	 * However, since none of these changes need to be persisted when the pool is opened in
	 * read-only mode (write_mode == false), we can work around this by mapping the pool using
	 * copy-on-write. Copy-on-write allows pages to be read normally, but when a page is
	 * modified, a new private copy is allocated. As a result, any changes made to
	 * the mapped memory do not propagate to the persistent medium.
	 */
	if (!write_mode) {
		int cow_val = 1;
		rc          = pmemobj_ctl_set(NULL, "copy_on_write.at_open", &cow_val);
		if (rc != 0)
			D_GOTO(out_vf, rc = daos_errno2der(errno));
	}

	rc = vos_self_init(vf->vf_db_path, true, vf->vf_target_idx);
	if (!SUCCESS(rc)) {
		D_ERROR("Failed to initialize VOS with DB path '%s': " DF_RC "\n", vf->vf_db_path,
			DP_RC(rc));
		goto out_cow;
	}

	rc = vos_pool_open(vf->vf_vos_file_path, vf->vf_pool_uuid, flags | VOS_POF_FOR_CHECK, poh);
	if (!SUCCESS(rc)) {
		D_ERROR("Failed to open pool: "DF_RC"\n", DP_RC(rc));
		vos_self_fini();
	}

out_cow:
	if (!write_mode) {
		/** Restore the default value. */
		int cow_val = 0;
		pmemobj_ctl_set(NULL, "copy_on_write.at_open", &cow_val);
	}
out_vf:
	D_FREE(vf);
	return rc;
}

int
dv_pool_destroy(const char *path, const char *db_path, struct ddb_ctx *ctx)
{
	struct vos_file_parts *vf;
	int                    flags = 0;
	int                    rc;
	bool                   can_proceed;

	rc = create_vos_file_parts(path, db_path, &vf);
	if (!SUCCESS(rc))
		return rc;

	rc = dwa_can_proceed(ctx, vf->vf_db_path, &can_proceed);
	if (!SUCCESS(rc))
		goto out_vf;
	if (!can_proceed)
		D_GOTO(out_vf, rc = -DER_ALREADY);

	rc = vos_self_init(vf->vf_db_path, true, vf->vf_target_idx);
	if (!SUCCESS(rc)) {
		D_ERROR("Failed to initialize VOS with DB path '%s': " DF_RC "\n", vf->vf_db_path,
			DP_RC(rc));
		goto out_vf;
	}

	if (strncmp(vf->vf_vos_file_name, "rdb", 3) == 0)
		flags |= VOS_POF_RDB;

	rc = vos_pool_destroy_ex(vf->vf_vos_file_path, vf->vf_pool_uuid, flags);
	if (!SUCCESS(rc))
		D_ERROR("Failed to destroy pool: " DF_RC "\n", DP_RC(rc));
	vos_self_fini();

out_vf:
	D_FREE(vf);
	return rc;
}

int
dv_pool_close(daos_handle_t poh)
{
	int rc;

	rc = vos_pool_close(poh);
	vos_self_fini();

	return rc;
}

int
dv_cont_open(daos_handle_t poh, uuid_t uuid, daos_handle_t *coh)
{
	return vos_cont_open(poh, uuid, coh);
}

int
dv_cont_close(daos_handle_t *coh)
{
	int rc;

	D_ASSERT(coh);
	if (daos_handle_is_inval(*coh))
		return 0;

	rc = vos_cont_close(*coh);

	*coh = DAOS_HDL_INVAL;

	return rc;
}

struct search_args {
	uint32_t	sa_idx;
	uint32_t	sa_current;
	uuid_t		sa_uuid;
	daos_unit_oid_t	sa_uoid;
	daos_key_t	sa_key;
	daos_recx_t	sa_recx;
};

static int
get_by_idx_cb(daos_handle_t ih, vos_iter_entry_t *entry, vos_iter_type_t type,
	      vos_iter_param_t *param, void *cb_arg, unsigned int *acts)
{
	struct search_args *args = cb_arg;

	/* not found yet */
	if (args->sa_idx != args->sa_current) {
		args->sa_current++;
		return 0;
	}

	switch (type) {
	case VOS_ITER_COUUID:
		uuid_copy(args->sa_uuid, entry->ie_couuid);
		break;
	case VOS_ITER_OBJ:
		args->sa_uoid = entry->ie_oid;
		break;
	case VOS_ITER_DKEY:
		args->sa_key = entry->ie_key;
		break;
	case VOS_ITER_AKEY:
		args->sa_key = entry->ie_key;
		break;
	case VOS_ITER_SINGLE:
		break;
	case VOS_ITER_RECX:
		args->sa_recx = entry->ie_orig_recx;
		break;
	case VOS_ITER_DTX:
		break;
	case VOS_ITER_NONE:
		break;
	}

	return 1;
}

static int
get_by_idx(daos_handle_t hdl, uint32_t idx, struct search_args *args, daos_unit_oid_t *uoid,
	   daos_key_t *dkey, daos_key_t *akey, vos_iter_type_t type)
{
	vos_iter_param_t	param = {0};
	struct vos_iter_anchors anchors = {0};
	int			rc;
	bool			found;

	args->sa_idx = idx;

	param.ip_hdl = hdl;
	param.ip_epr.epr_hi = DAOS_EPOCH_MAX;
	if (uoid)
		param.ip_oid = *uoid;
	if (dkey)
		param.ip_dkey = *dkey;
	if (akey)
		param.ip_akey = *akey;
	rc = vos_iterate(&param, type, false, &anchors, get_by_idx_cb, NULL, args, NULL);
	if (rc < 0)
		return rc;

	found = rc == 1;
	if (!found)
		return -DER_NONEXIST;

	return 0;
}

int
dv_get_cont_uuid(daos_handle_t poh, uint32_t idx, uuid_t uuid)
{
	struct search_args args = {0};
	int rc;

	rc = get_by_idx(poh, idx, &args, NULL, NULL, NULL, VOS_ITER_COUUID);
	if (SUCCESS(rc))
		uuid_copy(uuid, args.sa_uuid);
	return rc;
}

static int
get_cont_idx_cb(daos_handle_t ih, vos_iter_entry_t *entry, vos_iter_type_t type,
		vos_iter_param_t *param, void *cb_arg, unsigned int *acts)
{
	struct search_args *args = cb_arg;

	D_ASSERT(type == VOS_ITER_COUUID);
	if (uuid_compare(args->sa_uuid, entry->ie_couuid) == 0) {
		/* found */
		return 1;
	}
	args->sa_idx++;

	return 0;
}

int
dv_get_cont_idx(daos_handle_t poh, uuid_t uuid)
{
	struct search_args args = {0};
	vos_iter_param_t param = {0};
	struct vos_iter_anchors anchors = {0};
	int found;

	uuid_copy(args.sa_uuid, uuid);
	param.ip_hdl = poh;
	param.ip_epr.epr_hi = DAOS_EPOCH_MAX;
	found = vos_iterate(&param, VOS_ITER_COUUID, false, &anchors, get_cont_idx_cb, NULL,
			    &args, NULL);
	if (found)
		return args.sa_idx;
	return -DDBER_INVALID_CONT;
}

int
dv_get_object_oid(daos_handle_t coh, uint32_t idx, daos_unit_oid_t *uoid)
{
	struct search_args args = {0};
	int rc;

	D_ASSERT(uoid != NULL);
	if (daos_handle_is_inval(coh))
		return -DER_INVAL;

	rc = get_by_idx(coh, idx, &args, NULL, NULL, NULL, VOS_ITER_OBJ);
	if (SUCCESS(rc))
		*uoid = args.sa_uoid;

	return rc;
}

int
dv_get_dkey(daos_handle_t coh, daos_unit_oid_t uoid, uint32_t idx, daos_key_t *dkey)
{
	struct search_args args = {0};
	int rc;

	D_ASSERT(dkey != NULL);
	if (daos_handle_is_inval(coh) || daos_unit_oid_is_null(uoid))
		return -DER_INVAL;

	rc = get_by_idx(coh, idx, &args, &uoid, NULL, NULL, VOS_ITER_DKEY);
	if (SUCCESS(rc))
		daos_iov_copy(dkey, &args.sa_key);

	return rc;
}

int
dv_get_akey(daos_handle_t coh, daos_unit_oid_t uoid, daos_key_t *dkey, uint32_t idx,
	    daos_key_t *akey)
{
	struct search_args args = {0};
	int rc;

	D_ASSERT(dkey != NULL);
	D_ASSERT(akey != NULL);
	if (daos_handle_is_inval(coh) || daos_unit_oid_is_null(uoid))
		return -DER_INVAL;

	rc = get_by_idx(coh, idx, &args, &uoid, dkey, NULL, VOS_ITER_AKEY);
	if (SUCCESS(rc))
		daos_iov_copy(akey, &args.sa_key);

	return rc;
}

int
dv_get_recx(daos_handle_t coh, daos_unit_oid_t uoid, daos_key_t *dkey, daos_key_t *akey,
	    uint32_t idx, daos_recx_t *recx)
{
	struct search_args args = {0};
	int rc;

	D_ASSERT(dkey != NULL);
	D_ASSERT(akey != NULL);
	D_ASSERT(recx != NULL);
	if (daos_handle_is_inval(coh) || daos_unit_oid_is_null(uoid))
		return -DER_INVAL;

	rc = get_by_idx(coh, idx, &args, &uoid, dkey, akey, VOS_ITER_RECX);
	if (SUCCESS(rc))
		*recx = args.sa_recx;

	return rc;
}

#define daos_recx_match(a, b) ((a).rx_idx == (b.rx_idx) && (a).rx_nr == (b).rx_nr)

struct path_verify_args {
	struct dv_indexed_tree_path	*pva_itp;
	uint32_t                         pva_current_idx;
	uint32_t                         pva_current_idxs[PATH_PART_END];
};

static bool
compare_oid(vos_iter_entry_t *entry, union itp_part_type *part)
{
	return daos_unit_oid_compare(part->itp_oid, entry->ie_oid) == 0;
}

static bool
compare_key(vos_iter_entry_t *entry, union itp_part_type *part)
{
	return daos_key_match(&part->itp_key, &entry->ie_key);
}

static bool
compare_recx(vos_iter_entry_t *entry, union itp_part_type *part)
{
	return daos_recx_match(part->itp_recx, entry->ie_orig_recx);
}

static bool
vos_vtp_compare(struct dv_indexed_tree_path *vtp, vos_iter_entry_t *entry, enum path_parts part_key)
{
	bool (*cmp_fn[PATH_PART_END])(vos_iter_entry_t *entry, union itp_part_type *part) = {
	    NULL, /* Won't be comparing containers */
	    compare_oid,
	    compare_key,
	    compare_key,
	    compare_recx,
	};

	D_ASSERT(part_key < PATH_PART_END);
	D_ASSERT(cmp_fn[part_key] != NULL);

	return cmp_fn[part_key](entry, &vtp->itp_parts[part_key].itp_part_value);
}

static void
set_oid(vos_iter_entry_t *entry, struct indexed_tree_path_part *part)
{
	itp_part_set_obj(part, &entry->ie_oid);
}

static void
set_key(vos_iter_entry_t *entry, struct indexed_tree_path_part *part)
{
	itp_part_set_key(part, &entry->ie_key);
}

static void
set_recx(vos_iter_entry_t *entry, struct indexed_tree_path_part *part)
{
	itp_part_set_recx(part, &entry->ie_orig_recx);
}

static void
vos_itp_set(struct dv_indexed_tree_path *itp, vos_iter_entry_t *entry, enum path_parts part_key)
{
	void (*set_fn[PATH_PART_END])(vos_iter_entry_t              *entry,
				      struct indexed_tree_path_part *part) = {
	    NULL, /* Won't set containers */
	    set_oid, set_key, set_key, set_recx,
	};

	D_ASSERT(part_key < PATH_PART_END);
	D_ASSERT(set_fn[part_key] != NULL);

	set_fn[part_key](entry, &itp->itp_parts[part_key]);
	itp->itp_parts[part_key].itp_has_part_value = true;
}

#define VOS_ITER_LARGEST VOS_ITER_DTX

static enum path_parts
vos_iterator_type_to_path_part(vos_iter_type_t type)
{
	int map[VOS_ITER_LARGEST] = {0};

	map[VOS_ITER_COUUID] = PATH_PART_CONT;
	map[VOS_ITER_OBJ] = PATH_PART_OBJ;
	map[VOS_ITER_DKEY] = PATH_PART_DKEY;
	map[VOS_ITER_AKEY] = PATH_PART_AKEY;
	map[VOS_ITER_RECX] = PATH_PART_RECX;
	map[VOS_ITER_SINGLE] = PATH_PART_SV;

	return map[type];
}

static enum path_parts
vos_enum_to_path_part(vos_iter_type_t t)
{
	enum path_parts map[VOS_ITER_LARGEST] = {0};

	map[VOS_ITER_OBJ] = PATH_PART_OBJ;
	map[VOS_ITER_DKEY] = PATH_PART_DKEY;
	map[VOS_ITER_AKEY] = PATH_PART_AKEY;
	map[VOS_ITER_RECX] = PATH_PART_RECX;
	map[VOS_ITER_SINGLE] = PATH_PART_END; /* nothing for single value */

	return map[t];
}

static enum path_parts
vos_enum_to_parent_path_part(vos_iter_type_t t)
{
	int map[VOS_ITER_LARGEST] = {0};

	map[VOS_ITER_OBJ] = PATH_PART_CONT;
	map[VOS_ITER_DKEY] = PATH_PART_OBJ;
	map[VOS_ITER_AKEY] = PATH_PART_DKEY;
	map[VOS_ITER_RECX] = PATH_PART_AKEY;
	map[VOS_ITER_SINGLE] = PATH_PART_AKEY;

	return map[t];
}

static int
verify_path_pre_cb(daos_handle_t ih, vos_iter_entry_t *entry, vos_iter_type_t type,
		   vos_iter_param_t *param, void *cb_arg, unsigned int *acts)
{
	struct path_verify_args *args = cb_arg;
	struct dv_indexed_tree_path *itp = args->pva_itp;

	if (!(type == VOS_ITER_OBJ ||
	      type == VOS_ITER_DKEY ||
	      type == VOS_ITER_AKEY ||
	      type == VOS_ITER_RECX))
		return 0; /* these are the only parts of the path */

	if (itp_has_complete(itp, vos_enum_to_parent_path_part(type))) {
		enum path_parts part_key = vos_enum_to_path_part(type);

		if (itp_has_idx(itp, part_key)) {
			if (itp_idx(itp, part_key) == args->pva_current_idxs[part_key]) {
				/* set the part */
				vos_itp_set(itp, entry, part_key);
				itp->itp_child_type =
				    vos_iterator_type_to_path_part(entry->ie_child_type);

				args->pva_current_idx = 0;
			} else {
				/* looking for index, but not found yet */
				args->pva_current_idxs[part_key]++;
				args->pva_current_idx++;
				*acts = VOS_ITER_CB_SKIP;
			}
		} else if (itp_has_part_value(itp, part_key)) {
			if (vos_vtp_compare(itp, entry, part_key)) {
				/* need to verify part and capture index */
				itp_idx_set(itp, part_key, args->pva_current_idxs[part_key]);
				itp->itp_child_type =
				    vos_iterator_type_to_path_part(entry->ie_child_type);
				args->pva_current_idx = 0;

			} else {
				*acts = VOS_ITER_CB_SKIP;
				args->pva_current_idx++;
				args->pva_current_idxs[part_key]++;
			}
		}
	}
	return 0;
}

static int
verify_path_post_cb(daos_handle_t ih, vos_iter_entry_t *entry, vos_iter_type_t type,
		    vos_iter_param_t *param, void *cb_arg, unsigned int *acts)
{
	struct path_verify_args		*args = cb_arg;
	struct dv_indexed_tree_path	*itp = args->pva_itp;

	switch (type) {
	case VOS_ITER_NONE:
		break;
	case VOS_ITER_COUUID:
		break;
	case VOS_ITER_OBJ:
		if (itp_has_obj_complete(itp))
			*acts = VOS_ITER_CB_ABORT;
		break;
	case VOS_ITER_DKEY:
		if (itp_has_dkey_complete(itp))
			*acts = VOS_ITER_CB_ABORT;
		break;
	case VOS_ITER_AKEY:
		if (itp_has_akey_complete(itp))
			*acts = VOS_ITER_CB_ABORT;
		break;
	case VOS_ITER_SINGLE:
		break;
	case VOS_ITER_RECX:
		if (itp_has_recx_complete(itp))
			*acts = VOS_ITER_CB_ABORT;
		break;
	case VOS_ITER_DTX:
		break;
	}
	return 0;
}

int
dv_path_verify(daos_handle_t poh, struct dv_indexed_tree_path *itp)
{
	vos_iter_param_t	 param = {0};
	struct vos_iter_anchors	 anchors = {0};
	struct path_verify_args	 args = {0};
	daos_handle_t		 coh = {0};
	int			 rc = 0;

	/* empty path is fine */
	if (!itp_has_cont(itp))
		return 0;

	if (itp_has_idx(itp, PATH_PART_CONT)) {
		uuid_t uuid;

		rc = dv_get_cont_uuid(poh, itp_idx(itp, PATH_PART_CONT), uuid);
		if (!SUCCESS(rc)) {
			D_ERROR("Unable to get container index %d\n", itp_idx(itp, PATH_PART_CONT));
			if (rc == -DER_NONEXIST)
				rc = -DDBER_INVALID_CONT;
			return rc;
		}
		itp_set_cont_part_value(itp, uuid);
	} else {
		rc = dv_get_cont_idx(poh, itp_cont(itp));
		if (rc < 0)
			return rc;
		itp_set_cont_idx(itp, rc);
	}

	rc = dv_cont_open(poh, itp_cont(itp), &coh);
	if (!SUCCESS(rc)) {
		D_ERROR("Unable to open container "DF_UUIDF"\n",
			itp->itp_parts[PATH_PART_CONT].itp_part_value.itp_uuid);
		if (rc == -DER_NONEXIST)
			rc = -DDBER_INVALID_CONT;
		return rc;
	}

	args.pva_current_idx = 0;
	args.pva_itp = itp;

	param.ip_hdl        = coh;
	param.ip_epr.epr_hi = DAOS_EPOCH_MAX;
	param.ip_flags      = VOS_IT_FOR_CHECK;

	rc = vos_iterate(&param, VOS_ITER_OBJ, true, &anchors,
			 verify_path_pre_cb, verify_path_post_cb, &args, NULL);
	dv_cont_close(&coh);
	if (!SUCCESS(rc)) {
		D_ERROR("Issue verifying path: "DF_RC"\n", DP_RC(rc));
		return rc;
	}

	return itp_verify(itp);
}

struct ddb_iter_ctx {
	struct dv_indexed_tree_path	 itp;
	daos_handle_t			 poh;
	struct vos_tree_handlers	*handlers;
	void				*handler_args;
	uuid_t				 current_cont;
	uint32_t			 cont_seen;
	daos_unit_oid_t			 current_obj;
	uint32_t			 obj_seen;
	daos_key_t			 current_dkey;
	uint32_t			 dkey_seen;
	daos_key_t			 current_akey;
	uint32_t			 akey_seen;
	uint32_t			 value_seen;
};

static int
handle_cont(struct ddb_iter_ctx *ctx, vos_iter_entry_t *entry, vos_iter_param_t *param)
{
	struct ddb_cont	cont = {0};

	D_ASSERT(ctx && ctx->handlers && ctx->handlers->ddb_cont_handler);

	itp_set_cont(&ctx->itp, entry->ie_couuid, ctx->cont_seen);
	cont.ddbc_path = &ctx->itp;
	itp_unset_obj(&ctx->itp);

	uuid_copy(ctx->current_cont, entry->ie_couuid);
	uuid_copy(cont.ddbc_cont_uuid, entry->ie_couuid);
	cont.ddbc_idx = ctx->cont_seen++;

	/* Restart object count for container */
	ctx->obj_seen = 0;

	return ctx->handlers->ddb_cont_handler(&cont, ctx->handler_args);
}

static void
get_object_type(enum daos_otype_t type, char *type_str)
{
	switch (type) {
	case DAOS_OT_MULTI_HASHED:
		strcpy(type_str, "DAOS_OT_MULTI_HASHED");
		break;
	case DAOS_OT_OIT:
		strcpy(type_str, "DAOS_OT_OIT");
		break;
	case DAOS_OT_DKEY_UINT64:
		strcpy(type_str, "DAOS_OT_DKEY_UINT64");
		break;
	case DAOS_OT_AKEY_UINT64:
		strcpy(type_str, "DAOS_OT_AKEY_UINT64");
		break;
	case DAOS_OT_MULTI_UINT64:
		strcpy(type_str, "DAOS_OT_MULTI_UINT64");
		break;
	case DAOS_OT_DKEY_LEXICAL:
		strcpy(type_str, "DAOS_OT_DKEY_LEXICAL");
		break;
	case DAOS_OT_AKEY_LEXICAL:
		strcpy(type_str, "DAOS_OT_AKEY_LEXICAL");
		break;
	case DAOS_OT_MULTI_LEXICAL:
		strcpy(type_str, "DAOS_OT_MULTI_LEXICAL");
		break;
	case DAOS_OT_KV_HASHED:
		strcpy(type_str, "DAOS_OT_KV_HASHED");
		break;
	case DAOS_OT_KV_UINT64:
		strcpy(type_str, "DAOS_OT_KV_UINT64");
		break;
	case DAOS_OT_KV_LEXICAL:
		strcpy(type_str, "DAOS_OT_KV_LEXICAL");
		break;
	case DAOS_OT_ARRAY:
		strcpy(type_str, "DAOS_OT_ARRAY");
		break;
	case DAOS_OT_ARRAY_ATTR:
		strcpy(type_str, "DAOS_OT_ARRAY_ATTR");
		break;
	case DAOS_OT_ARRAY_BYTE:
		strcpy(type_str, "DAOS_OT_ARRAY_BYTE");
		break;
	default:
		strcpy(type_str, "UNKNOWN");
		break;
	}
}

void
dv_oid_to_obj(daos_obj_id_t oid, struct ddb_obj *obj)
{
	obj->ddbo_oid = oid;
	obj->ddbo_nr_grps = daos_obj_id2grp_nr(oid);

	/*
	 * It would be nice to get the object class name, but currently that is client
	 * functionality and this tool is being installed as a server binary. If that changes, the
	 * following code might be used ...
	 * char			 obj_class_name[32];
	 * int rc = obj_class_init();
	 * daos_oclass_id_t	 oclass;
	 * oclass = daos_obj_id2class(obj->ddbo_oid);
	 * if (!SUCCESS(rc))
	 *	return rc;
	 * daos_oclass_id2name(oclass, obj_class_name);
	 * obj_class_fini();
	*/

	get_object_type(daos_obj_id2type(oid), obj->ddbo_otype_str);
}

static int
handle_obj(struct ddb_iter_ctx *ctx, vos_iter_entry_t *entry)
{
	struct ddb_obj		obj = {0};

	D_ASSERT(ctx && ctx->handlers && ctx->handlers->ddb_obj_handler);

	dv_oid_to_obj(entry->ie_oid.id_pub, &obj);
	itp_set_obj(&ctx->itp, entry->ie_oid, ctx->obj_seen);
	itp_unset_dkey(&ctx->itp);
	obj.ddbo_path = &ctx->itp;

	obj.ddbo_idx = ctx->obj_seen++;

	ctx->current_obj = entry->ie_oid;

	/* Restart dkey count for the object */
	ctx->dkey_seen = 0;
	itp_unset_dkey(&ctx->itp);

	return ctx->handlers->ddb_obj_handler(&obj, ctx->handler_args);
}

static int
handle_dkey(struct ddb_iter_ctx *ctx, vos_iter_entry_t *entry)
{
	struct ddb_key	dkey = {0};
	int		rc;

	D_ASSERT(ctx && ctx->handlers && ctx->handlers->ddb_dkey_handler);
	itp_unset_dkey(&ctx->itp); /* make sure dkey is freed from any previous handle */
	itp_set_dkey(&ctx->itp, &entry->ie_key, ctx->dkey_seen);

	dkey.ddbk_path       = &ctx->itp;
	dkey.ddbk_idx        = ctx->dkey_seen++;
	dkey.ddbk_key        = entry->ie_key;
	dkey.ddbk_otype      = daos_obj_id2type(ctx->current_obj.id_pub);
	dkey.ddbk_child_type = entry->ie_child_type;

	ctx->current_dkey = entry->ie_key;

	/* Restart the akey count for the dkey */
	ctx->akey_seen = 0;
	itp_unset_akey(&ctx->itp);

	rc = ctx->handlers->ddb_dkey_handler(&dkey, ctx->handler_args);
	return rc;
}

static int
handle_akey(struct ddb_iter_ctx *ctx, vos_iter_entry_t *entry)
{
	struct ddb_key	akey = {0};
	int		rc;

	D_ASSERT(ctx && ctx->handlers && ctx->handlers->ddb_akey_handler);
	itp_unset_akey(&ctx->itp); /* make sure akey is freed from any previous handle */
	itp_set_akey(&ctx->itp, &entry->ie_key, ctx->akey_seen);
	itp_unset_recx(&ctx->itp);

	akey.ddbk_path       = &ctx->itp;
	akey.ddbk_idx        = ctx->akey_seen++;
	akey.ddbk_key        = entry->ie_key;
	akey.ddbk_otype      = daos_obj_id2type(ctx->current_obj.id_pub);
	akey.ddbk_child_type = entry->ie_child_type;

	ctx->current_akey = entry->ie_key;

	/* Restart the values seen for the akey */
	ctx->value_seen = 0;

	rc = ctx->handlers->ddb_akey_handler(&akey, ctx->handler_args);
	return rc;
}

static int
handle_sv(struct ddb_iter_ctx *ctx, vos_iter_entry_t *entry)
{
	struct ddb_sv value = {0};

	D_ASSERT(ctx && ctx->handlers && ctx->handlers->ddb_sv_handler);
	value.ddbs_record_size = entry->ie_rsize;
	value.ddbs_epoch       = entry->ie_epoch;
	value.ddbs_idx         = ctx->value_seen++;
	value.ddbs_path        = &ctx->itp;

	return ctx->handlers->ddb_sv_handler(&value, ctx->handler_args);
}

static int
handle_array(struct ddb_iter_ctx *ctx, vos_iter_entry_t *entry)
{
	struct ddb_array value = {0};

	D_ASSERT(ctx && ctx->handlers && ctx->handlers->ddb_array_handler);
	itp_set_recx(&ctx->itp, &entry->ie_orig_recx, ctx->value_seen);
	value.ddba_path        = &ctx->itp;
	value.ddba_record_size = entry->ie_rsize;
	value.ddba_recx        = entry->ie_orig_recx;
	value.ddba_epoch       = entry->ie_epoch;
	value.ddba_idx         = ctx->value_seen++;

	return ctx->handlers->ddb_array_handler(&value, ctx->handler_args);
}

static int
handle_iter_cb(daos_handle_t ih, vos_iter_entry_t *entry, vos_iter_type_t type,
	       vos_iter_param_t *param, void *cb_arg, unsigned int *acts)
{
	switch (type) {
	case VOS_ITER_COUUID:
		return handle_cont(cb_arg, entry, param);
	case VOS_ITER_OBJ:
		return handle_obj(cb_arg, entry);
	case VOS_ITER_DKEY:
		return handle_dkey(cb_arg, entry);
	case VOS_ITER_AKEY:
		return handle_akey(cb_arg, entry);
	case VOS_ITER_SINGLE:
		return handle_sv(cb_arg, entry);
	case VOS_ITER_RECX:
		return handle_array(cb_arg, entry);
	case VOS_ITER_DTX:
		D_ASSERT(1); /* shouldn't get here */
		break;
	case VOS_ITER_NONE:
		break;
	}

	return 0;
}

static int
iter_cont_recurse_cb(daos_handle_t ih, vos_iter_entry_t *entry, vos_iter_type_t type,
		     vos_iter_param_t *param, void *cb_arg, unsigned int *acts)
{
	vos_iter_param_t	 cont_param = {0};
	struct vos_iter_anchors	 anchors = {0};
	daos_handle_t		 coh;
	int			 rc;

	D_ASSERT(type == VOS_ITER_COUUID);

	rc = handle_cont(cb_arg, entry, param);
	if (!SUCCESS(rc))
		return rc;

	/* recursively iterate the objects in the container */
	rc = vos_cont_open(param->ip_hdl, entry->ie_couuid, &coh);
	if (!SUCCESS(rc))
		return rc;

	cont_param.ip_hdl = coh;
	cont_param.ip_epr.epr_hi = DAOS_EPOCH_MAX;
	rc = ddb_vos_iterate(&cont_param, VOS_ITER_OBJ, true, &anchors, handle_iter_cb, cb_arg);

	if (rc != 0)
		D_ERROR("vos_iterate error: "DF_RC"\n", DP_RC(rc));

	rc = vos_cont_close(coh);

	return rc;
}

static int
iter_cont_recurse(vos_iter_param_t *param, struct ddb_iter_ctx *ctx)
{
	struct vos_iter_anchors	anchors = {0};

	return ddb_vos_iterate(param, VOS_ITER_COUUID, false, &anchors, iter_cont_recurse_cb, ctx);
}

int
dv_iterate(daos_handle_t poh, struct dv_tree_path *path, bool recursive,
	   struct vos_tree_handlers *handlers, void *handler_args,
	   struct dv_indexed_tree_path *itp)
{
	vos_iter_param_t	param = {0};
	struct vos_iter_anchors	anchors = {0};
	int			rc;
	daos_handle_t		coh = DAOS_HDL_INVAL;
	vos_iter_type_t		type;
	struct ddb_iter_ctx	ctx = {0};

	ctx.handlers     = handlers;
	ctx.handler_args = handler_args;
	ctx.poh          = poh;
	ctx.current_obj  = path->vtp_oid;
	itp_copy(&ctx.itp, itp);

	param.ip_epr.epr_hi = DAOS_EPOCH_MAX;

	if (uuid_is_null(path->vtp_cont)) {
		param.ip_hdl = poh;

		if (recursive) {
			/*
			 * currently vos_iterate doesn't handle recursive iteration starting with a
			 * container. This works around that limitation.
			 */
			rc = iter_cont_recurse(&param, &ctx);
			itp_free(&ctx.itp);
			return rc;
		}
		rc =
		    ddb_vos_iterate(&param, VOS_ITER_COUUID, false, &anchors, handle_iter_cb, &ctx);
		itp_free(&ctx.itp);
		return rc;
	}

	rc = vos_cont_open(poh, path->vtp_cont, &coh);
	if (!SUCCESS(rc)) {
		itp_free(&ctx.itp);
		return rc;
	}

	param.ip_hdl = coh;
	param.ip_oid = path->vtp_oid;
	param.ip_dkey = path->vtp_dkey;
	param.ip_akey = path->vtp_akey;

	if (!dv_has_obj(path))
		type = VOS_ITER_OBJ;
	else if (!dv_has_dkey(path))
		type = VOS_ITER_DKEY;
	else if (!dv_has_akey(path))
		type = VOS_ITER_AKEY;
	else if (path->vtp_is_recx)
		type = VOS_ITER_RECX;
	else
		type = VOS_ITER_SINGLE;

	rc = ddb_vos_iterate(&param, type, recursive, &anchors, handle_iter_cb, &ctx);
	itp_free(&ctx.itp);
	if (!daos_handle_is_inval(coh))
		vos_cont_close(coh);

	return rc;
}

int
dv_superblock(daos_handle_t poh, dv_dump_superblock_cb cb, void *cb_args)
{
	struct ddb_superblock    sb = {0};
	struct vos_pool		*pool;
	struct vos_pool_df	*pool_df;

	D_ASSERT(cb);

	pool = vos_hdl2pool(poh);

	if (pool == NULL)
		return -DER_INVAL;

	pool_df = pool->vp_pool_df;

	if (pool_df == NULL || pool_df->pd_magic != POOL_DF_MAGIC)
		return -DER_DF_INVAL;

	uuid_copy(sb.dsb_id, pool_df->pd_id);
	sb.dsb_durable_format_version = pool_df->pd_version;
	sb.dsb_cont_nr = pool_df->pd_cont_nr;
	sb.dsb_nvme_sz = pool_df->pd_nvme_sz;
	sb.dsb_scm_sz = pool_df->pd_scm_sz;

	sb.dsb_blk_sz = pool_df->pd_vea_df.vsd_blk_sz;
	sb.dsb_hdr_blks = pool_df->pd_vea_df.vsd_hdr_blks;
	sb.dsb_tot_blks = pool_df->pd_vea_df.vsd_tot_blks;
	sb.dsb_compat_flags   = pool_df->pd_compat_flags;
	sb.dsb_incompat_flags = pool_df->pd_incompat_flags;

	cb(cb_args, &sb);

	return 0;
}

int
dv_dump_value(daos_handle_t poh, struct dv_tree_path *path, dv_dump_value_cb dump_cb, void *cb_arg)
{
	daos_iod_t	iod = {0};
	d_sg_list_t	sgl;
	daos_handle_t	coh;
	size_t		data_size;
	int		rc;

	d_sgl_init(&sgl, 1);

	rc = vos_cont_open(poh, path->vtp_cont, &coh);
	if (!SUCCESS(rc))
		return rc;

	iod.iod_name = path->vtp_akey;
	iod.iod_recxs = &path->vtp_recx;
	iod.iod_nr = 1;
	iod.iod_size = 0;
	iod.iod_type = path->vtp_recx.rx_nr == 0 ? DAOS_IOD_SINGLE : DAOS_IOD_ARRAY;

	/* First, get record size */
	rc = vos_obj_fetch(coh, path->vtp_oid, DAOS_EPOCH_MAX, 0, &path->vtp_dkey, 1, &iod, NULL);
	if (!SUCCESS(rc)) {
		d_sgl_fini(&sgl, true);
		vos_cont_close(coh);

		return rc;
	}

	data_size = iod.iod_size;

	if (path->vtp_recx.rx_nr > 0)
		data_size *= path->vtp_recx.rx_nr;

	D_ALLOC(sgl.sg_iovs[0].iov_buf, data_size);
	if (sgl.sg_iovs[0].iov_buf == NULL)
		return -DER_NOMEM;
	sgl.sg_iovs[0].iov_buf_len = data_size;

	rc = vos_obj_fetch(coh, path->vtp_oid, DAOS_EPOCH_MAX, 0, &path->vtp_dkey, 1, &iod, &sgl);
	if (!SUCCESS(rc)) {
		D_ERROR("Unable to fetch object: "DF_RC"\n", DP_RC(rc));
		d_sgl_fini(&sgl, true);
		vos_cont_close(coh);

		return rc;
	}

	if (dump_cb)
		rc = dump_cb(cb_arg, &sgl.sg_iovs[0]);

	d_sgl_fini(&sgl, true);
	vos_cont_close(coh);

	return rc;
}

/*
 * Sanity checks of a checksum info fetched from the pool before it is handed to a callback or a
 * csummer.  ci_is_valid() covers the sizes, the count and the buffer.  However, the checksum type,
 * also read from the pool, is not covered by it and must be known to the checksum library.
 */
static int
csum_info_check(daos_unit_oid_t *oid, daos_key_t *dkey, daos_key_t *akey, struct dcs_csum_info *ci)
{
	uint32_t type;

	if (!ci_is_valid(ci)) {
		D_ERROR("Checksum metadata of " DF_CSUM_LOC " is inconsistent: "
			"invalid checksum info\n",
			DP_CSUM_LOC(oid, dkey, akey));
		return -DER_CSUM;
	}

	type = ci->cs_type;
	/* fault injection: forge a checksum type unknown to the checksum library */
	if (DAOS_FAIL_CHECK(DDB_CSUM_TYPE_INJECT))
		type = daos_fail_value_get();

	if (daos_mhash_type2algo(type) == NULL) {
		D_ERROR("Checksum metadata of " DF_CSUM_LOC " is inconsistent: "
			"unknown checksum type %" PRIu32 "\n",
			DP_CSUM_LOC(oid, dkey, akey), type);
		return -DER_CSUM;
	}

	return -DER_SUCCESS;
}

static int
dump_csum_sv(daos_handle_t coh, daos_key_t *dkey, daos_unit_oid_t *oid, daos_iod_t *iod,
	     daos_epoch_t epoch, dv_dump_csum_cb dump_cb, void *cb_arg)
{
	daos_key_t         *akey;
	daos_handle_t       ioh;
	struct dcs_ci_list *cil;
	uint32_t            csum_nr;
	int                 rc;

	D_ASSERT(iod != NULL);
	akey = &iod->iod_name;

	rc = vos_fetch_begin(coh, *oid, epoch, dkey, 1, iod, VOS_OF_FETCH_CSUM, NULL, &ioh, NULL);
	if (!SUCCESS(rc)) {
		D_ERROR("vos_fetch_begin for csum dump of " DF_CSUM_LOC " failed: " DF_RC "\n",
			DP_CSUM_LOC(oid, dkey, akey), DP_RC(rc));
		goto out;
	}

	cil     = vos_ioh2ci(ioh);
	csum_nr = cil->dcl_csum_infos_nr;

	/* fault injection: forge an inconsistent checksum-info count */
	if (DAOS_FAIL_CHECK(DDB_CSUM_NR_INJECT))
		csum_nr = daos_fail_value_get();

	/* For a single value, the checksum-info list is either empty or has exactly one entry by
	 * construction. */
	if (csum_nr != 0 && csum_nr != 1) {
		D_ERROR("Checksum dump of SV entry " DF_CSUM_LOC " failed: "
			"inconsistent checksum metadata (expected 0 or 1, got %" PRIu32 ")\n",
			DP_CSUM_LOC(oid, dkey, akey), csum_nr);
		D_GOTO(out_fetch_end, rc = -DER_CSUM);
	}
	if (csum_nr == 1) {
		rc = csum_info_check(oid, dkey, akey, dcs_csum_info_get(cil, 0));
		if (!SUCCESS(rc))
			goto out_fetch_end;
	}

	rc = dump_cb(cb_arg, NULL, vos_ioh2sv_epoch(ioh), cil);
	if (!SUCCESS(rc))
		D_ERROR("Csum dump callback for " DF_CSUM_LOC " returned: " DF_RC "\n",
			DP_CSUM_LOC(oid, dkey, akey), DP_RC(rc));

out_fetch_end:
	rc = vos_fetch_end(ioh, NULL, rc);
out:
	return rc;
}

static int
csum_recx_check_chunks(daos_unit_oid_t *oid, daos_key_t *dkey, daos_key_t *akey,
		       struct daos_recx_ep *rep, struct dcs_csum_info *ci)
{
	uint32_t csum_nr = ci->cs_nr;
	uint32_t chunk_nr;

	chunk_nr = daos_recx_calc_chunks(rep->re_recx, rep->re_rec_size, ci->cs_chunksize);

	/* fault injection: forge a checksum not covering exactly the chunks of its extent */
	if (DAOS_FAIL_CHECK(DDB_CSUM_CHUNK_NR_INJECT))
		csum_nr = daos_fail_value_get();

	if (csum_nr != chunk_nr) {
		D_ERROR("Checksum metadata of RECX " DF_CSUM_LOC " " DF_RECX " is inconsistent: "
			"checksum covers %" PRIu32 " chunks, extent has %" PRIu32 "\n",
			DP_CSUM_LOC(oid, dkey, akey), DP_RECX(rep->re_recx), csum_nr, chunk_nr);
		return -DER_CSUM;
	}

	return -DER_SUCCESS;
}

static int
dump_csum_recx(daos_handle_t coh, daos_key_t *dkey, daos_unit_oid_t *oid, daos_iod_t *iod,
	       daos_epoch_t epoch, dv_dump_csum_cb dump_cb, void *cb_arg)
{
	daos_key_t               *akey;
	daos_handle_t             ioh;
	struct dcs_ci_list       *cil;
	struct daos_recx_ep_list *rel;
	uint32_t                  csum_nr;
	int                       i;
	int                       rc;

	D_ASSERT(iod != NULL);
	akey = &iod->iod_name;

	rc = vos_fetch_begin(coh, *oid, epoch, dkey, 1, iod, VOS_OF_FETCH_CSUM, NULL, &ioh, NULL);
	if (!SUCCESS(rc)) {
		D_ERROR("vos_fetch_begin for csum dump of " DF_CSUM_LOC " failed: " DF_RC "\n",
			DP_CSUM_LOC(oid, dkey, akey), DP_RC(rc));
		goto out;
	}

	cil     = vos_ioh2ci(ioh);
	csum_nr = cil->dcl_csum_infos_nr;
	rel     = vos_ioh2recx_list(ioh); /* NULL when no extent is stored in the range/epoch */

	/* fault injection: forge an inconsistent checksum-info count */
	if (DAOS_FAIL_CHECK(DDB_CSUM_NR_INJECT))
		csum_nr = daos_fail_value_get();

	if (csum_nr == 0) {
		/* no checksum stored: report the stored extents, if any, without checksum info */
		rc = dump_cb(cb_arg, rel, 0, cil);
		goto out_rel;
	}

	/* For an array value, if the checksum-info list is not empty, it can only have the same
	 * number of entries as the recx list by construction: the checksum configuration is stored
	 * at the root of the evtree, so evt_entry_csum_fill() reports a checksum info for every
	 * non-hole extent of a checksummed akey, while akey_fetch_recx() records one recx per such
	 * extent.  A mismatch can only come from corrupted metadata or a broken VOS invariant. */
	if (rel == NULL || csum_nr != rel->re_nr) {
		D_ERROR("Checksum dump of RECX " DF_CSUM_LOC " failed: "
			"inconsistent checksum metadata (expected %" PRIu32 ", got %" PRIu32 ")\n",
			DP_CSUM_LOC(oid, dkey, akey), rel != NULL ? rel->re_nr : 0, csum_nr);
		D_GOTO(out_rel, rc = -DER_CSUM);
	}

	/* Likewise, each checksum info must be valid and cover exactly the chunks of its extent. */
	for (i = 0; i < csum_nr; i++) {
		struct dcs_csum_info *ci  = dcs_csum_info_get(cil, i);
		struct daos_recx_ep  *rep = &rel->re_items[i];

		rc = csum_info_check(oid, dkey, akey, ci);
		if (!SUCCESS(rc))
			goto out_rel;
		rc = csum_recx_check_chunks(oid, dkey, akey, rep, ci);
		if (!SUCCESS(rc))
			goto out_rel;
	}

	rc = dump_cb(cb_arg, rel, 0, cil);
	if (!SUCCESS(rc))
		D_ERROR("Csum dump callback for " DF_CSUM_LOC " returned: " DF_RC "\n",
			DP_CSUM_LOC(oid, dkey, akey), DP_RC(rc));

out_rel:
	/* rel ownership is transferred by vos_ioh2recx_list(); free before vos_fetch_end. */
	daos_recx_ep_list_free(rel, iod->iod_nr);
	rc = vos_fetch_end(ioh, NULL, rc);
out:
	return rc;
}

int
dv_dump_csum(daos_handle_t poh, struct dv_tree_path *path, daos_epoch_t epoch,
	     dv_dump_csum_cb dump_cb, void *cb_arg)
{
	daos_handle_t coh;
	daos_iod_t    iod = {0};
	int           rc  = 0;

	/* No-op when no callback is provided; the caller controls whether to consume results. */
	if (dump_cb == NULL)
		goto out;

	rc = vos_cont_open(poh, path->vtp_cont, &coh);
	if (!SUCCESS(rc)) {
		D_ERROR("Opening container for csum dump of " DF_UOID " failed: " DF_RC "\n",
			DP_UOID(path->vtp_oid), DP_RC(rc));
		goto out;
	}

	iod.iod_name  = path->vtp_akey;
	iod.iod_recxs = &path->vtp_recx;
	iod.iod_nr    = 1;
	iod.iod_size  = 0;
	if (path->vtp_is_recx) {
		iod.iod_type = DAOS_IOD_ARRAY;
		rc = dump_csum_recx(coh, &path->vtp_dkey, &path->vtp_oid, &iod, epoch, dump_cb,
				    cb_arg);
	} else {
		iod.iod_type = DAOS_IOD_SINGLE;
		rc = dump_csum_sv(coh, &path->vtp_dkey, &path->vtp_oid, &iod, epoch, dump_cb,
				  cb_arg);
	}

	vos_cont_close(coh);

out:
	return rc;
}

/*
 * Check that the data behind a checksum is not empty, \a data_size being its size in bytes.
 *
 * Returns -DER_CSUM if the checksummed value or extent has no data behind it.
 */
static int
csum_data_size_check(daos_unit_oid_t *oid, daos_key_t *dkey, daos_key_t *akey, daos_epoch_t epoch,
		     size_t data_size)
{
	/* fault injection: forge a checksummed value without data behind it */
	if (DAOS_FAIL_CHECK(DDB_CSUM_NO_DATA_INJECT))
		data_size = 0;

	if (data_size == 0) {
		D_ERROR("Checksum check of " DF_CSUM_LOC " failed: inconsistent checksum metadata "
			"(no data stored at epoch " DF_X64 " for a checksummed value)\n",
			DP_CSUM_LOC(oid, dkey, akey), epoch);
		return -DER_CSUM;
	}

	return 0;
}

/*
 * Create an independent copy of \a src (metadata + checksum bytes).
 * On success, the caller must release the copy with D_FREE(). On failure, nothing is allocated
 * and \a snapshot is left untouched.
 */
static int
snapshot_csum_info(struct dcs_csum_info *src, struct dcs_csum_info **snapshot)
{
	struct dcs_csum_info *dst;
	uint8_t              *buf;

	/* fault injection: fail the allocation of the snapshot */
	if (DAOS_FAIL_CHECK(DDB_CSUM_SNAPSHOT_NOMEM_INJECT))
		return -DER_NOMEM;

	D_ALLOC(dst, sizeof(*dst) + src->cs_buf_len);
	if (dst == NULL)
		return -DER_NOMEM;

	/* &dst[1] is "one past the struct", i.e. the start of the trailing buffer allocated
	 * above (struct dcs_csum_info has no flexible array member of its own). */
	buf = (uint8_t *)&dst[1];
	memcpy(buf, ci_idx2csum(src, 0), src->cs_buf_len);
	ci_set(dst, buf, src->cs_buf_len, src->cs_len, src->cs_nr, src->cs_chunksize, src->cs_type);

	*snapshot = dst;
	return -DER_SUCCESS;
}

/*
 * Verify that the checksum of the data in \a sgl matches \a ci. \a iod describes the data: a whole
 * single value or a whole extent (all its chunks) of an array value, held in the single buffer of
 * \a sgl.
 *
 * Returns:
 *   0           The checksums match.
 *   -DER_CSUM   The checksums differ. *got_csum is set to a copy of the recomputed checksum,
 *               which the caller must release with D_FREE(). It stays NULL if the copy could not
 *               be allocated.
 *   other < 0   System error. *got_csum is NULL.
 */
static int
verify_data_csum(daos_unit_oid_t *oid, daos_key_t *dkey, daos_iod_t *iod, d_sg_list_t *sgl,
		 struct dcs_csum_info *ci, struct dcs_csum_info **got_csum)
{
	struct daos_csummer  *csummer       = NULL;
	struct dcs_iod_csums *got_iod_csums = NULL;
	daos_key_t           *akey          = &iod->iod_name;
	int                   rc;

	*got_csum = NULL;

	rc = daos_csummer_init_with_type(&csummer, ci->cs_type, ci->cs_chunksize, 0);
	if (!SUCCESS(rc)) {
		D_ERROR("daos_csummer_init_with_type failed: " DF_RC "\n", DP_RC(rc));
		return rc;
	}
	/* csummer is local to this call and destroyed below, so no save/restore is needed.
	 * Only dcs_skip_key_calc is set: it's the only flag daos_csummer_calc_iods() (below)
	 * consults -- dcs_skip_key_verify/dcs_skip_data_verify belong to other, unused-here
	 * helpers. */
	csummer->dcs_skip_key_calc = true;

	rc = daos_csummer_calc_iods(csummer, sgl, iod, NULL, 1, false, NULL, 0, &got_iod_csums);
	if (!SUCCESS(rc)) {
		D_ERROR("daos_csummer_calc_iods failed: " DF_RC "\n", DP_RC(rc));
		goto out_csummer;
	}

	if (!daos_csummer_compare_csum_info(csummer, &got_iod_csums->ic_data[0], ci)) {
		rc = snapshot_csum_info(&got_iod_csums->ic_data[0], got_csum);
		if (!SUCCESS(rc))
			/* the mismatch cannot be reported through got_csum: log it instead */
			D_ERROR("Checksum mismatch of " DF_CSUM_LOC " detected, but its recomputed "
				"checksum cannot be reported: " DF_RC "\n",
				DP_CSUM_LOC(oid, dkey, akey), DP_RC(rc));
		rc = -DER_CSUM;
	}

	daos_csummer_free_ic(csummer, &got_iod_csums);
out_csummer:
	daos_csummer_destroy(&csummer);
	return rc;
}

/*
 * Verify that the checksum of the single value stored at \a epoch matches \a ci.
 *
 * Returns:
 *   0           The checksums match.
 *   -DER_CSUM   The checksums differ, or no data is stored behind \a ci. On a mismatch,
 *               *got_csum is set to a copy of the recomputed checksum, which the caller must
 *               release with D_FREE(). It stays NULL if the copy could not be allocated.
 *   other < 0   I/O or system error. *got_csum is NULL.
 */
static int
verify_sv_csum(daos_handle_t coh, daos_key_t *dkey, daos_unit_oid_t *oid, daos_iod_t *iod,
	       daos_epoch_t epoch, struct dcs_csum_info *ci, struct dcs_csum_info **got_csum)
{
	d_sg_list_t sgl  = {0};
	daos_key_t *akey = &iod->iod_name;
	int         rc;

	D_ASSERT(iod->iod_type == DAOS_IOD_SINGLE);

	*got_csum = NULL;

	rc = d_sgl_init(&sgl, 1);
	if (!SUCCESS(rc))
		return rc;

	iod->iod_size = 0;
	rc            = vos_obj_fetch(coh, *oid, epoch, 0, dkey, 1, iod, NULL);
	if (!SUCCESS(rc)) {
		D_ERROR("vos_obj_fetch (size) for csum check of " DF_CSUM_LOC " failed: " DF_RC
			"\n",
			DP_CSUM_LOC(oid, dkey, akey), DP_RC(rc));
		goto out;
	}

	rc = csum_data_size_check(oid, dkey, akey, epoch, iod->iod_size);
	if (!SUCCESS(rc))
		goto out;

	D_ALLOC(sgl.sg_iovs[0].iov_buf, iod->iod_size);
	if (sgl.sg_iovs[0].iov_buf == NULL)
		D_GOTO(out, rc = -DER_NOMEM);
	sgl.sg_iovs[0].iov_buf_len = iod->iod_size;

	rc = vos_obj_fetch(coh, *oid, epoch, 0, dkey, 1, iod, &sgl);
	if (!SUCCESS(rc)) {
		D_ERROR("vos_obj_fetch (data) for csum check of " DF_CSUM_LOC " failed: " DF_RC
			"\n",
			DP_CSUM_LOC(oid, dkey, akey), DP_RC(rc));
		goto out;
	}

	rc = verify_data_csum(oid, dkey, iod, &sgl, ci, got_csum);
out:
	d_sgl_fini(&sgl, true);
	return rc;
}

/*
 * Verify that the checksum of the extent listed at index \a idx of the checksum-only fetch \a ioh
 * matches \a ci, the checksum info listed at the same index. \a rep is the entry of the recx list.
 *
 * Returns:
 *   0           The checksums match.
 *   -DER_CSUM   The checksums differ, or no data is stored behind \a ci. On a mismatch,
 *               *got_csum is set to a copy of the recomputed checksum, which the caller must
 *               release with D_FREE(). It stays NULL if the copy could not be allocated.
 *   other < 0   I/O or system error. *got_csum is NULL.
 */
static int
verify_extent_csum(daos_handle_t ioh, unsigned int idx, daos_key_t *dkey, daos_unit_oid_t *oid,
		   daos_iod_t *iod, struct daos_recx_ep *rep, struct dcs_csum_info *ci,
		   struct dcs_csum_info **got_csum)
{
	daos_iod_t  seg_iod = *iod;
	d_sg_list_t sgl     = {0};
	size_t      data_size;
	int         rc;

	D_ASSERT(iod->iod_type == DAOS_IOD_ARRAY);

	*got_csum = NULL;

	seg_iod.iod_recxs = &rep->re_recx;
	seg_iod.iod_size  = rep->re_rec_size;
	data_size         = rep->re_recx.rx_nr * rep->re_rec_size;

	rc = csum_data_size_check(oid, dkey, &iod->iod_name, rep->re_ep, data_size);
	if (!SUCCESS(rc))
		return rc;

	rc = d_sgl_init(&sgl, 1);
	if (!SUCCESS(rc))
		return rc;

	D_ALLOC(sgl.sg_iovs[0].iov_buf, data_size);
	if (sgl.sg_iovs[0].iov_buf == NULL)
		D_GOTO(out, rc = -DER_NOMEM);
	sgl.sg_iovs[0].iov_buf_len = data_size;

	/* Copy the extent as stored, hidden chunks included: a fetch by epoch and range cannot
	 * tell apart extents written at the same major epoch, as in a distributed transaction. */
	rc = vos_ioh_recx_copy(ioh, idx, &sgl.sg_iovs[0]);
	if (!SUCCESS(rc)) {
		D_ERROR("vos_ioh_recx_copy for csum check of " DF_CSUM_LOC " " DF_RECX
			" failed: " DF_RC "\n",
			DP_CSUM_LOC(oid, dkey, &iod->iod_name), DP_RECX(rep->re_recx), DP_RC(rc));
		goto out;
	}

	rc = verify_data_csum(oid, dkey, &seg_iod, &sgl, ci, got_csum);
out:
	d_sgl_fini(&sgl, true);
	return rc;
}

/*
 * Verify the checksum of a single value and report the result through \a check_cb.
 *
 * The callback is invoked after the value has been verified, whether its checksum matches or not
 * (with the recomputed checksum on a mismatch), or straight away when the value has no checksum.
 * It is not invoked if the fetch or the verification fails, the checksum metadata is inconsistent
 * or a detected mismatch cannot be reported.
 *
 * Returns:
 *   0           The checksum matches, or the value has no checksum.
 *   -DER_CSUM   The checksum is mismatched or its metadata is inconsistent.
 *   other < 0   I/O or system error, or error returned by the callback (it takes precedence
 *               over -DER_CSUM).
 */
static int
check_csum_sv(daos_handle_t coh, daos_key_t *dkey, daos_unit_oid_t *oid, daos_iod_t *iod,
	      daos_epoch_t epoch, dv_check_csum_cb check_cb, void *cb_arg)
{
	daos_key_t           *akey;
	daos_handle_t         ioh;
	struct dcs_ci_list   *cil;
	struct dcs_csum_info *ci;
	struct dcs_csum_info *got_csum = NULL;
	daos_epoch_t          sv_epoch;
	uint32_t              csum_nr;
	int                   rc;

	D_ASSERT(iod != NULL);
	akey = &iod->iod_name;

	rc = vos_fetch_begin(coh, *oid, epoch, dkey, 1, iod, VOS_OF_FETCH_CSUM, NULL, &ioh, NULL);
	if (!SUCCESS(rc)) {
		D_ERROR("vos_fetch_begin for csum check of " DF_CSUM_LOC " failed: " DF_RC "\n",
			DP_CSUM_LOC(oid, dkey, akey), DP_RC(rc));
		goto out;
	}

	cil      = vos_ioh2ci(ioh);
	csum_nr  = cil->dcl_csum_infos_nr;
	sv_epoch = vos_ioh2sv_epoch(ioh);

	/* fault injection: forge an inconsistent checksum-info count */
	if (DAOS_FAIL_CHECK(DDB_CSUM_NR_INJECT))
		csum_nr = daos_fail_value_get();

	if (csum_nr == 0) {
		rc = check_cb(cb_arg, NULL, sv_epoch, cil, NULL);
		goto out_fetch_end;
	}

	/* For a single value, if the checksum-info list is not empty, it can only have one entry
	 * by construction. */
	if (csum_nr != 1) {
		D_ERROR("Checksum check of SV entry " DF_CSUM_LOC " failed: "
			"inconsistent checksum metadata (expected 1, got %" PRIu32 ")\n",
			DP_CSUM_LOC(oid, dkey, akey), csum_nr);
		D_GOTO(out_fetch_end, rc = -DER_CSUM);
	}
	ci = dcs_csum_info_get(cil, 0);
	rc = csum_info_check(oid, dkey, akey, ci);
	if (!SUCCESS(rc))
		goto out_fetch_end;

	rc = verify_sv_csum(coh, dkey, oid, iod, sv_epoch, ci, &got_csum);
	if (rc == -DER_CSUM) {
		D_DEBUG(DB_IO, "Checksum mismatch of " DF_CSUM_LOC "\n",
			DP_CSUM_LOC(oid, dkey, akey));
		/* got_csum != NULL is the mismatch signal of the callback: without it, the
		 * mismatch is only reported by the return code and the callback is not invoked. */
		if (got_csum == NULL)
			goto out_fetch_end;
		rc = -DER_SUCCESS;
	}
	if (!SUCCESS(rc)) {
		D_ERROR("Checksum verification of " DF_CSUM_LOC " failed: " DF_RC "\n",
			DP_CSUM_LOC(oid, dkey, akey), DP_RC(rc));
		goto out_fetch_end;
	}

	rc = check_cb(cb_arg, NULL, sv_epoch, cil, &got_csum);
	if (!SUCCESS(rc))
		D_ERROR("Csum check callback for " DF_CSUM_LOC " returned: " DF_RC "\n",
			DP_CSUM_LOC(oid, dkey, akey), DP_RC(rc));

out_fetch_end:
	rc = vos_fetch_end(ioh, NULL, rc);
out:
	/* got_csum != NULL is the mismatch signal; check before D_FREE() clears the pointer. */
	if (SUCCESS(rc) && got_csum != NULL)
		rc = -DER_CSUM;
	D_FREE(got_csum);
	return rc;
}

/*
 * Verify the checksums of all the extents of an array value and report the result through
 * \a check_cb.
 *
 * The callback is invoked once, after all the extents have been verified, whether their checksums
 * match or not (with the recomputed checksum of each mismatched extent), or straight away when the
 * array has no checksum. It is not invoked if the fetch or a verification fails, the checksum
 * metadata is inconsistent or a detected mismatch cannot be reported.
 *
 * Returns:
 *   0           All the checksums match, or the array has no checksum.
 *   -DER_CSUM   At least one extent has a mismatched checksum, or the checksum metadata is
 *               inconsistent.
 *   other < 0   I/O or system error, or error returned by the callback (it takes precedence
 *               over -DER_CSUM).
 */
static int
check_csum_recx(daos_handle_t coh, daos_key_t *dkey, daos_unit_oid_t *oid, daos_iod_t *iod,
		daos_epoch_t epoch, dv_check_csum_cb check_cb, void *cb_arg)
{
	daos_key_t               *akey;
	daos_handle_t             ioh;
	struct dcs_ci_list       *cil;
	struct daos_recx_ep_list *rel;
	struct dcs_csum_info    **got_csums = NULL;
	uint32_t                  csum_nr;
	bool                      csum_error = false;
	int                       i;
	int                       rc;

	D_ASSERT(iod != NULL);
	akey = &iod->iod_name;

	rc = vos_fetch_begin(coh, *oid, epoch, dkey, 1, iod, VOS_OF_FETCH_CSUM, NULL, &ioh, NULL);
	if (!SUCCESS(rc)) {
		D_ERROR("vos_fetch_begin for csum check of " DF_CSUM_LOC " failed: " DF_RC "\n",
			DP_CSUM_LOC(oid, dkey, akey), DP_RC(rc));
		goto out;
	}

	cil     = vos_ioh2ci(ioh);
	csum_nr = cil->dcl_csum_infos_nr;
	rel     = vos_ioh2recx_list(ioh); /* NULL when no extent is stored in the range/epoch */

	/* fault injection: forge an inconsistent checksum-info count */
	if (DAOS_FAIL_CHECK(DDB_CSUM_NR_INJECT))
		csum_nr = daos_fail_value_get();

	if (csum_nr == 0) {
		/* no checksum stored: got_csums is left NULL, never allocated below */
		rc = check_cb(cb_arg, rel, 0, cil, got_csums);
		goto out_rel;
	}

	/* For an array value, if the checksum-info list is not empty, it can only have the same
	 * number of entries as the recx list by construction: the checksum configuration is stored
	 * at the root of the evtree, so evt_entry_csum_fill() reports a checksum info for every
	 * non-hole extent of a checksummed akey, while akey_fetch_recx() records one recx per such
	 * extent.  A mismatch can only come from corrupted metadata or a broken VOS invariant. */
	if (rel == NULL || csum_nr != rel->re_nr) {
		D_ERROR("Checksum check of RECX " DF_CSUM_LOC " failed: "
			"inconsistent checksum metadata (expected %" PRIu32 ", got %" PRIu32 ")\n",
			DP_CSUM_LOC(oid, dkey, akey), rel != NULL ? rel->re_nr : 0, csum_nr);
		D_GOTO(out_rel, rc = -DER_CSUM);
	}

	D_ALLOC_ARRAY(got_csums, csum_nr);
	if (got_csums == NULL)
		D_GOTO(out_rel, rc = -DER_NOMEM);

	for (i = 0; i < csum_nr; i++) {
		struct dcs_csum_info *ci;
		struct daos_recx_ep  *rep;

		rep = &rel->re_items[i];
		ci  = dcs_csum_info_get(cil, i);
		rc  = csum_info_check(oid, dkey, akey, ci);
		if (!SUCCESS(rc))
			goto out_got_csums;

		rc = csum_recx_check_chunks(oid, dkey, akey, rep, ci);
		if (!SUCCESS(rc))
			goto out_got_csums;

		rc = verify_extent_csum(ioh, i, dkey, oid, iod, rep, ci, &got_csums[i]);
		if (rc == -DER_CSUM) {
			D_DEBUG(DB_IO, "Checksum mismatch of " DF_CSUM_LOC " " DF_RECX "\n",
				DP_CSUM_LOC(oid, dkey, akey), DP_RECX(rep->re_recx));
			/* got_csums[i] != NULL is the mismatch signal of the callback: without it,
			 * the mismatch is only reported by the return code and the callback is not
			 * invoked. */
			if (got_csums[i] == NULL)
				goto out_got_csums;
			csum_error = true;
			rc         = -DER_SUCCESS; /* continue checking other segments */
			continue;
		}
		if (!SUCCESS(rc)) {
			D_ERROR("Checksum verification of " DF_CSUM_LOC " " DF_RECX
				" failed: " DF_RC "\n",
				DP_CSUM_LOC(oid, dkey, akey), DP_RECX(rep->re_recx), DP_RC(rc));
			goto out_got_csums;
		}
	}

	rc = check_cb(cb_arg, rel, 0, cil, got_csums);
	if (!SUCCESS(rc))
		D_ERROR("Csum check callback for " DF_CSUM_LOC " returned: " DF_RC "\n",
			DP_CSUM_LOC(oid, dkey, akey), DP_RC(rc));

out_got_csums:
	for (i = 0; i < csum_nr; i++)
		D_FREE(got_csums[i]);
	D_FREE(got_csums);
out_rel:
	/* rel ownership is transferred by vos_ioh2recx_list(); free before vos_fetch_end. */
	daos_recx_ep_list_free(rel, iod->iod_nr);
	rc = vos_fetch_end(ioh, NULL, rc);
out:
	if (SUCCESS(rc) && csum_error)
		rc = -DER_CSUM;
	return rc;
}

int
dv_check_csum(daos_handle_t poh, struct dv_tree_path *path, daos_epoch_t epoch,
	      dv_check_csum_cb check_cb, void *cb_arg)
{
	daos_handle_t coh;
	daos_iod_t    iod = {0};
	int           rc  = 0;

	/* No-op when no callback is provided; the caller controls whether to consume results. */
	if (check_cb == NULL)
		goto out;

	rc = vos_cont_open(poh, path->vtp_cont, &coh);
	if (!SUCCESS(rc)) {
		D_ERROR("Opening container for csum check of " DF_UOID " failed: " DF_RC "\n",
			DP_UOID(path->vtp_oid), DP_RC(rc));
		goto out;
	}

	iod.iod_name  = path->vtp_akey;
	iod.iod_recxs = &path->vtp_recx;
	iod.iod_nr    = 1;
	iod.iod_size  = 0;
	if (path->vtp_is_recx) {
		iod.iod_type = DAOS_IOD_ARRAY;
		rc = check_csum_recx(coh, &path->vtp_dkey, &path->vtp_oid, &iod, epoch, check_cb,
				     cb_arg);
	} else {
		iod.iod_type = DAOS_IOD_SINGLE;
		rc = check_csum_sv(coh, &path->vtp_dkey, &path->vtp_oid, &iod, epoch, check_cb,
				   cb_arg);
	}

	vos_cont_close(coh);
out:
	return rc;
}

static void
ilog_entry_status(enum ilog_status status, char *status_str, uint32_t status_str_len)
{
	switch (status) {

	case ILOG_INVALID:
		snprintf(status_str, status_str_len, "INVALID");
		break;
	case ILOG_COMMITTED:
		snprintf(status_str, status_str_len, "COMMITTED");
		break;
	case ILOG_UNCOMMITTED:
		snprintf(status_str, status_str_len, "UNCOMMITTED");
		break;
	case ILOG_REMOVED:
		snprintf(status_str, status_str_len, "REMOVED");
		break;
	}
}


static int
cb_foreach_entry(dv_dump_ilog_entry cb, void *cb_args, struct ilog_entries *entries)
{
	struct ilog_entry	 e;
	struct ddb_ilog_entry	 ent = {0};
	int			 rc;

	ilog_foreach_entry(entries, &e) {
		ent.die_idx = e.ie_idx;
		ent.die_status = e.ie_status;
		ilog_entry_status(e.ie_status, ent.die_status_str, ARRAY_SIZE(ent.die_status_str));
		ent.die_epoch = e.ie_id.id_epoch;
		ent.die_tx_id = e.ie_id.id_tx_id;
		ent.die_update_minor_eph = e.ie_id.id_update_minor_eph;
		ent.die_punch_minor_eph = e.ie_id.id_punch_minor_eph;

		rc = cb(cb_args, &ent);
		if (!SUCCESS(rc))
			return rc;
	}

	return 0;
}

int
dv_get_obj_ilog_entries(daos_handle_t coh, daos_unit_oid_t oid, dv_dump_ilog_entry cb,
			void *cb_args)
{
	struct ilog_entries	 entries = {0};
	struct ilog_desc_cbs	 cbs = {0};
	struct vos_container	*cont = NULL;
	struct vos_obj_df	*obj_df = NULL;
	struct umem_instance	*umm;
	int			 rc;

	D_ASSERT(cb);
	if (daos_handle_is_inval(coh) || daos_unit_oid_is_null(oid))
		return -DER_INVAL;

	ilog_fetch_init(&entries);
	cont = vos_hdl2cont(coh);

	rc = vos_oi_find(cont, oid, &obj_df, NULL);
	if (!SUCCESS(rc)) {
		if (rc == -DER_NONEXIST)
			return -DER_INVAL;
		return rc;
	}

	umm = vos_cont2umm(cont);

	vos_ilog_desc_cbs_init(&cbs, coh);
	rc = ilog_fetch(umm, &obj_df->vo_ilog, &cbs, DAOS_INTENT_DEFAULT, false, &entries);
	if (rc == -DER_NONEXIST) /* no entries exist ... not an error */
		return 0;
	if (!SUCCESS(rc))
		return rc;

	rc = cb_foreach_entry(cb, cb_args, &entries);
	return rc;
}

static int
process_ilog_entries(daos_handle_t coh, struct umem_instance *umm, struct ilog_df *ilog,
		     enum ddb_ilog_op op)
{
	struct ilog_entries	entries = {0};
	struct ilog_desc_cbs	cbs = {0};
	daos_handle_t		loh;
	struct ilog_entry	e;
	int			rc;

	vos_ilog_desc_cbs_init(&cbs, coh);
	ilog_fetch_init(&entries);

	rc = ilog_fetch(umm, ilog, &cbs, DAOS_INTENT_DEFAULT, false, &entries);
	if (!SUCCESS(rc))
		return rc;

	rc = ilog_open(umm, ilog, &cbs, false, &loh);
	if (rc != 0)
		return rc;
	ilog_foreach_entry(&entries, &e) {
		if (op == DDB_ILOG_OP_ABORT)
			rc = ilog_abort(loh, &e.ie_id);
		else if (op == DDB_ILOG_OP_PERSIST)
			rc = ilog_persist(loh, &e.ie_id);

		if (!SUCCESS(rc)) {
			ilog_close(loh);
			return rc;
		}
	}

	ilog_close(loh);

	return 0;
}

int
dv_process_obj_ilog_entries(daos_handle_t coh, daos_unit_oid_t oid, enum ddb_ilog_op op)
{
	struct vos_container	*cont = NULL;
	struct vos_obj_df	*obj_df = NULL;
	int			 rc;

	if (daos_handle_is_inval(coh) || daos_unit_oid_is_null(oid))
		return -DER_INVAL;

	cont = vos_hdl2cont(coh);

	rc = vos_oi_find(cont, oid, &obj_df, NULL);
	if (!SUCCESS(rc)) {
		if (rc == -DER_NONEXIST)
			return -DER_INVAL;
		return rc;
	}

	return process_ilog_entries(coh, vos_cont2umm(cont), &obj_df->vo_ilog, op);
}

static inline int
ddb_key_iter_fetch_helper(struct vos_obj_iter *oiter, struct vos_rec_bundle *rbund)
{
	d_iov_t			 kiov;
	d_iov_t			 riov;
	struct dcs_csum_info	 csum = {0};
	d_iov_t			 key = {0};

	tree_rec_bundle2iov(rbund, &riov);

	rbund->rb_iov	= &key;
	rbund->rb_csum	= &csum;

	d_iov_set(rbund->rb_iov, NULL, 0); /* no copy */
	ci_set_null(rbund->rb_csum);

	return dbtree_iter_fetch(oiter->it_hdl, &kiov, &riov, NULL);
}

struct ilog_cb_args {
	daos_key_t		*key;
	dv_dump_ilog_entry	 cb;
	void			*cb_args;
	enum ddb_ilog_op	 op;
};

static int
key_ilog_cb(daos_handle_t ih, vos_iter_entry_t *entry, vos_iter_type_t type,
	    vos_iter_param_t *param, void *cb_arg, unsigned int *acts)
{
	struct vos_iterator	*iter = vos_hdl2iter(ih);
	struct vos_obj_iter	*oiter = vos_iter2oiter(iter);
	struct umem_instance	*umm;
	struct vos_rec_bundle	 rbund;
	struct ilog_cb_args	*args = cb_arg;
	struct vos_krec_df	*krec;
	int			 rc;
	struct ilog_desc_cbs	 cbs = {0};
	daos_handle_t		 coh = param->ip_hdl;
	struct ilog_entries	 entries = {0};

	D_ASSERT(type == VOS_ITER_DKEY || type == VOS_ITER_AKEY);
	if (!daos_key_match(&entry->ie_key, args->key))
		return 0;

	ilog_fetch_init(&entries);

	rc = ddb_key_iter_fetch_helper(oiter, &rbund);
	if (!SUCCESS(rc))
		return rc;

	krec = rbund.rb_krec;
	umm = vos_obj2umm(oiter->it_obj);

	vos_ilog_desc_cbs_init(&cbs, coh);

	rc = ilog_fetch(umm, &krec->kr_ilog, &cbs, DAOS_INTENT_DEFAULT, false, &entries);
	if (!SUCCESS(rc))
		return rc;

	rc = cb_foreach_entry(args->cb, args->cb_args, &entries);

	return rc;
}

int
dv_get_key_ilog_entries(daos_handle_t coh, daos_unit_oid_t oid, daos_key_t *dkey, daos_key_t *akey,
			dv_dump_ilog_entry cb, void *cb_args)
{
	vos_iter_param_t	param = {0};
	struct vos_iter_anchors anchors = {0};
	struct ilog_cb_args	args = {0};
	vos_iter_type_t		type = VOS_ITER_DKEY;

	D_ASSERT(cb);

	if (daos_handle_is_inval(coh) || daos_unit_oid_is_null(oid) ||
	    dkey == NULL || dkey->iov_len == 0)
		return -DER_INVAL;

	param.ip_hdl = coh;
	param.ip_oid = oid;
	param.ip_epr.epr_hi = DAOS_EPOCH_MAX;
	param.ip_dkey = *dkey;
	args.key = dkey;
	args.cb = cb;
	args.cb_args = cb_args;

	if (akey != NULL) {
		param.ip_akey = *akey;
		args.key = akey;
		type = VOS_ITER_AKEY;
	}

	return ddb_vos_iterate(&param, type, false, &anchors, key_ilog_cb, &args);
}

static int
process_key_ilog_cb(daos_handle_t ih, vos_iter_entry_t *entry, vos_iter_type_t type,
		    vos_iter_param_t *param, void *cb_arg, unsigned int *acts)
{
	struct vos_iterator	*iter = vos_hdl2iter(ih);
	struct vos_obj_iter	*oiter = vos_iter2oiter(iter);
	struct ilog_cb_args	*args = cb_arg;
	struct vos_rec_bundle	 rbund;
	daos_handle_t		 coh = param->ip_hdl;
	int			 rc;

	D_ASSERT(type == VOS_ITER_DKEY || type == VOS_ITER_AKEY);
	if (!daos_key_match(&entry->ie_key, args->key))
		return 0;

	rc = ddb_key_iter_fetch_helper(oiter, &rbund);
	if (!SUCCESS(rc))
		return rc;

	return process_ilog_entries(coh, vos_obj2umm(oiter->it_obj), &rbund.rb_krec->kr_ilog,
				    args->op);
}

int
dv_process_key_ilog_entries(daos_handle_t coh, daos_unit_oid_t oid, daos_key_t *dkey,
			    daos_key_t *akey, enum ddb_ilog_op op)
{
	vos_iter_param_t	param = {0};
	struct vos_iter_anchors anchors = {0};
	struct ilog_cb_args	args = {0};
	vos_iter_type_t		type = VOS_ITER_DKEY;

	if (daos_handle_is_inval(coh) || daos_unit_oid_is_null(oid) ||
	    dkey == NULL || dkey->iov_len == 0 || (op != DDB_ILOG_OP_ABORT &&
						   op != DDB_ILOG_OP_PERSIST))
		return -DER_INVAL;

	if (daos_handle_is_inval(coh) || daos_unit_oid_is_null(oid) ||
	    dkey == NULL || dkey->iov_len == 0)
		return -DER_INVAL;

	param.ip_hdl = coh;
	param.ip_oid = oid;
	param.ip_epr.epr_hi = DAOS_EPOCH_MAX;
	param.ip_dkey = *dkey;
	args.key = dkey;
	args.op = op;
	if (akey != NULL) {
		args.key = akey;
		type = VOS_ITER_AKEY;
		param.ip_akey = *akey;
	}

	return ddb_vos_iterate(&param, type, false, &anchors, process_key_ilog_cb, &args);

	return 0;
}

struct committed_dtx_cb_arg {
	dv_dtx_cmt_handler handler;
	void *handler_arg;
};

struct active_dtx_cb_arg {
	dv_dtx_act_handler handler;
	void *handler_arg;
};

static int
committed_dtx_cb(daos_handle_t ih, d_iov_t *key, d_iov_t *val, void *cb_arg)
{
	struct committed_dtx_cb_arg  *arg = cb_arg;
	struct dv_dtx_committed_entry entry;
	int                           rc;

	memcpy(&entry.ddtx_id, key->iov_buf, sizeof(struct dtx_id));
	rc = arg->handler(&entry, arg->handler_arg);

	return rc;
}

static int
active_dtx_cb(daos_handle_t ih, d_iov_t *key, d_iov_t *val, void *cb_arg)
{
	struct dv_dtx_active_entry	 entry = {0};
	struct active_dtx_cb_arg	*arg = cb_arg;
	struct vos_dtx_act_ent		*ent = val->iov_buf;
	int				 rc;

	entry.ddtx_id = ent->dae_base.dae_xid;
	entry.ddtx_epoch = ent->dae_base.dae_epoch;
	entry.ddtx_grp_cnt = ent->dae_base.dae_grp_cnt;
	entry.ddtx_ver = ent->dae_base.dae_ver;
	entry.ddtx_rec_cnt = ent->dae_base.dae_rec_cnt;
	entry.ddtx_mbs_flags = ent->dae_base.dae_mbs_flags;
	entry.ddtx_flags = ent->dae_base.dae_flags;
	entry.ddtx_oid = ent->dae_base.dae_oid;

	rc = arg->handler(&entry, arg->handler_arg);

	return rc;
}

int
dv_dtx_get_cmt_table(daos_handle_t coh, dv_dtx_cmt_handler handler_cb, void *handler_arg)
{
	struct vos_container		*cont;
	int				 rc;
	struct committed_dtx_cb_arg	 cb_arg = {0};

	if (daos_handle_is_inval(coh))
		return -DER_INVAL;

	cb_arg.handler = handler_cb;
	cb_arg.handler_arg = handler_arg;

	cont = vos_hdl2cont(coh);

	/*
	 * Must reindex before can iterate the committed table. Each reindex only reindex entries
	 * within one block, so must loop until all are done (rc == 1)
	 */
	do {
		rc = vos_dtx_cmt_reindex(coh);
	} while (rc >= 0 && rc != 1);
	if (rc < 0)
		return rc;

	rc = dbtree_iterate(cont->vc_dtx_committed_hdl, DAOS_INTENT_DEFAULT, false,
			    committed_dtx_cb, &cb_arg);
	return rc;
}

int
dv_dtx_get_act_table(daos_handle_t coh, dv_dtx_act_handler handler_cb, void *handler_arg)
{
	struct vos_container	*cont;
	int			 rc;
	struct active_dtx_cb_arg cb_arg = {0};

	if (daos_handle_is_inval(coh))
		return -DER_INVAL;

	cb_arg.handler = handler_cb;
	cb_arg.handler_arg = handler_arg;

	cont = vos_hdl2cont(coh);

	rc = dbtree_iterate(cont->vc_dtx_active_hdl, DAOS_INTENT_DEFAULT, false,
			    active_dtx_cb, &cb_arg);

	return rc;
}

int
dv_dtx_commit_active_entry(daos_handle_t coh, struct dtx_id *dti)
{
	return vos_dtx_commit(coh, dti, 1, false, NULL);
}

int
dv_dtx_abort_active_entry(daos_handle_t coh, struct dtx_id *dti)
{
	return vos_dtx_abort(coh, dti, DAOS_EPOCH_MAX, 0);
}

int
dv_dtx_active_entry_discard_invalid(daos_handle_t coh, struct dtx_id *dti, int *discarded)
{
	return vos_dtx_discard_invalid(coh, dti, discarded);
}

int
dv_delete(daos_handle_t poh, struct dv_tree_path *vtp)
{
	daos_handle_t	coh;
	int		rc;

	/* Don't allow deleting all contents ... must specify at least a container */
	if (dvp_is_empty(vtp))
		return -DER_INVAL;

	if (!SUCCESS(ddb_vtp_verify(poh, vtp)))
		return -DER_NONEXIST;

	if (!dv_has_obj(vtp))
		return vos_cont_destroy(poh, vtp->vtp_cont);

	rc = dv_cont_open(poh, vtp->vtp_cont, &coh);
	if (!SUCCESS(rc))
		return rc;

	if (dv_has_akey(vtp))
		rc = vos_obj_del_key(coh, vtp->vtp_oid, &vtp->vtp_dkey, &vtp->vtp_akey);
	else if (dv_has_dkey(vtp))
		rc = vos_obj_del_key(coh, vtp->vtp_oid, &vtp->vtp_dkey, NULL);
	else /* delete object */
		rc = vos_obj_delete(coh, vtp->vtp_oid);

	dv_cont_close(&coh);

	return rc;
}

int
dv_update(daos_handle_t poh, struct dv_tree_path *vtp, d_iov_t *iov)
{
	daos_iod_t	iod = {0};
	d_sg_list_t	sgl = {0};
	uint64_t	flags = 0;
	daos_handle_t	coh;
	daos_epoch_t	epoch = 0;
	uint32_t	pool_ver = 0;
	int		rc;

	if (!dvp_is_complete(vtp) || iov->iov_len == 0)
		return -DER_INVAL;

	rc = dv_cont_open(poh, vtp->vtp_cont, &coh);
	if (!SUCCESS(rc))
		return rc;

	d_sgl_init(&sgl, 1);
	sgl.sg_nr_out = 1;
	sgl.sg_iovs[0] = *iov;

	iod.iod_name = vtp->vtp_akey;
	iod.iod_nr = 1;
	if (vtp->vtp_recx.rx_nr == 0) {
		iod.iod_type = DAOS_IOD_SINGLE;
		iod.iod_size = iov->iov_len;
	} else {
		iod.iod_type = DAOS_IOD_ARRAY;
		iod.iod_recxs = &vtp->vtp_recx;
		iod.iod_size = 1;
	}

	epoch = d_hlc_get();
	rc = vos_obj_update(coh, vtp->vtp_oid, epoch, pool_ver, flags,
			    &vtp->vtp_dkey, 1, &iod, NULL, &sgl);
	if (rc == -DER_NO_PERM)
		D_ERROR("Unable to update. Trying to update with the wrong value type? "
			"(Array vs SV)\n");
	if (rc == -DER_REC2BIG)
		D_ERROR("Unable to update. Data value might not be large enough to fill the "
			"supplied recx\n");
	d_sgl_fini(&sgl, false);
	dv_cont_close(&coh);

	return rc;
}

static int
find_cb(daos_handle_t ih, vos_iter_entry_t *entry, vos_iter_type_t type, vos_iter_param_t *param,
	void *cb_arg, unsigned int *acts)
{
	struct dv_tree_path *path = cb_arg;

	switch (type) {

	case VOS_ITER_NONE:
		break;
	case VOS_ITER_COUUID:
		break;
	case VOS_ITER_OBJ:
		if (daos_oid_cmp(path->vtp_oid.id_pub, entry->ie_oid.id_pub) == 0)
			return 1;
		break;
	case VOS_ITER_DKEY:
		if (daos_key_match(&path->vtp_dkey, &entry->ie_key))
			return 1;
		break;
	case VOS_ITER_AKEY:
		if (daos_key_match(&path->vtp_akey, &entry->ie_key))
			return 1;
		break;
	case VOS_ITER_SINGLE:
		break;
	case VOS_ITER_RECX:
		if (daos_recx_match(path->vtp_recx, entry->ie_orig_recx))
			return 1;
		break;
	case VOS_ITER_DTX:
		break;
	}
	return 0;
}

/*
 * Note: This can be improved by verifying the path in a single vos_iterate ... instead of 1 for
 * path part.
 */
static bool
part_is_valid(daos_handle_t coh, struct dv_tree_path *path, vos_iter_type_t type)
{
	vos_iter_param_t param = {0};
	struct vos_iter_anchors anchors = {0};

	param.ip_hdl = coh;
	param.ip_oid = path->vtp_oid;
	param.ip_dkey = path->vtp_dkey;
	if (type == VOS_ITER_RECX)
		param.ip_akey = path->vtp_akey;

	param.ip_epr.epr_hi = DAOS_EPOCH_MAX;

	return vos_iterate(&param, type, false, &anchors, find_cb, NULL, path, NULL) == 1;
}

int
ddb_vtp_verify(daos_handle_t poh, struct dv_tree_path *vtp)
{
	daos_handle_t coh;
	int rc = 0;

	if (uuid_is_null(vtp->vtp_cont)) /* empty path is fine */
		return 0;

	rc = dv_cont_open(poh, vtp->vtp_cont, &coh);
	if (!SUCCESS(rc))
		return rc;

	if (!daos_oid_is_null(vtp->vtp_oid.id_pub) && !part_is_valid(coh, vtp, VOS_ITER_OBJ))
		D_GOTO(done, rc = -DER_NONEXIST);

	if (vtp->vtp_dkey.iov_len > 0 && !part_is_valid(coh, vtp, VOS_ITER_DKEY))
		D_GOTO(done, rc = -DER_NONEXIST);

	if (vtp->vtp_akey.iov_len > 0 && !part_is_valid(coh, vtp, VOS_ITER_AKEY))
		D_GOTO(done, rc = -DER_NONEXIST);

	if (vtp->vtp_recx.rx_nr > 0 && !part_is_valid(coh, vtp, VOS_ITER_RECX))
		D_GOTO(done, rc = -DER_NONEXIST);

done:
	dv_cont_close(&coh);

	return rc;
}

/*
 * Delete dtx committed entries. Returns number of entries deleted.
 * On error will return value < 0
 */
static int
dtx_cmt_entry_delete(daos_handle_t coh)
{
	struct vos_container		*cont;
	struct vos_cont_df		*cont_df;
	struct umem_instance		*umm;
	struct vos_dtx_blob_df		*dbd;
	struct vos_dtx_blob_df		*next;
	uint64_t			 epoch;
	umem_off_t			 dbd_off;
	uint32_t			 delete_count = 0;
	int				 rc;
	int				 i;

	cont = vos_hdl2cont(coh);
	D_ASSERT(cont != NULL);

	cont_df = cont->vc_cont_df;
	dbd_off = cont_df->cd_dtx_committed_head;
	umm = vos_cont2umm(cont);
	epoch = cont_df->cd_newest_aggregated;

	dbd = umem_off2ptr(umm, dbd_off);
	if (dbd == NULL || dbd->dbd_count == 0)
		return 0;

	rc = umem_tx_begin(umm, NULL);
	if (rc != 0) {
		D_ERROR("Failed to TX begin "UMOFF_PF": "DF_RC"\n", UMOFF_P(dbd_off), DP_RC(rc));
		return rc;
	}

	for (i = 0; i < dbd->dbd_count; i++) {
		struct vos_dtx_cmt_ent_df	*dce_df;
		d_iov_t				 kiov;

		dce_df = &dbd->dbd_committed_data[i];
		if (epoch < dce_df->dce_epoch)
			epoch = dce_df->dce_epoch;
		d_iov_set(&kiov, &dce_df->dce_xid, sizeof(dce_df->dce_xid));
		rc = dbtree_delete(cont->vc_dtx_committed_hdl, BTR_PROBE_EQ,
				   &kiov, NULL);
		if (rc != 0 && rc != -DER_NONEXIST) {
			D_ERROR("Failed to remove entry "UMOFF_PF": "DF_RC"\n",
				UMOFF_P(dbd_off), DP_RC(rc));
			goto out;
		}
	}
	delete_count = i;

	if (epoch != cont_df->cd_newest_aggregated) {
		rc = umem_tx_add_ptr(umm, &cont_df->cd_newest_aggregated,
				     sizeof(cont_df->cd_newest_aggregated));
		if (rc != 0) {
			D_ERROR("Failed to refresh epoch "UMOFF_PF": "DF_RC"\n",
				UMOFF_P(dbd_off), DP_RC(rc));
			goto out;
		}

		cont_df->cd_newest_aggregated = epoch;
	}

	next = umem_off2ptr(umm, dbd->dbd_next);
	if (next == NULL) {
		/* The last blob for committed DTX blob. */
		D_ASSERT(cont_df->cd_dtx_committed_tail == cont_df->cd_dtx_committed_head);

		rc = umem_tx_add_ptr(umm, &cont_df->cd_dtx_committed_tail,
				     sizeof(cont_df->cd_dtx_committed_tail));
		if (rc != 0) {
			D_ERROR("Failed to update tail "UMOFF_PF": "DF_RC"\n",
				UMOFF_P(dbd_off), DP_RC(rc));
			goto out;
		}

		cont_df->cd_dtx_committed_tail = UMOFF_NULL;
	} else {
		rc = umem_tx_add_ptr(umm, &next->dbd_prev,
				     sizeof(next->dbd_prev));
		if (rc != 0) {
			D_ERROR("Failed to update prev "UMOFF_PF": "DF_RC"\n",
				UMOFF_P(dbd_off), DP_RC(rc));
			goto out;
		}

		next->dbd_prev = UMOFF_NULL;
	}

	rc = umem_tx_add_ptr(umm, &cont_df->cd_dtx_committed_head,
			     sizeof(cont_df->cd_dtx_committed_head));
	if (rc != 0) {
		D_ERROR("Failed to update head "UMOFF_PF": "DF_RC"\n", UMOFF_P(dbd_off), DP_RC(rc));
		goto out;
	}

	cont_df->cd_dtx_committed_head = dbd->dbd_next;
	rc = umem_free(umm, dbd_off);

out:
	rc = umem_tx_end(umm, rc);
	if (rc != 0) {
		D_ERROR("Failed to delete DTX committed entries "UMOFF_PF": "
				DF_RC"\n", UMOFF_P(dbd_off), DP_RC(rc));
		return rc;
	}

	return delete_count;
}

int
dv_dtx_clear_cmt_table(daos_handle_t coh)
{
	uint32_t	delete_count = 0;
	int		rc;

	do {
		rc = dtx_cmt_entry_delete(coh);
		if (rc > 0)
			delete_count += rc;
	} while (rc > 0);

	if (rc < 0)
		return rc;
	return delete_count;
}

struct dv_sync_cb_args {
	dv_smd_sync_complete	 sync_complete_cb;
	void			*sync_cb_args;
	int			 sync_rc;
	d_list_t                 pool_list;
	int                      pool_list_cnt;
};

static void
do_sync_cb(uuid_t pool_id, int tgt_id, uint64_t blob_id, enum smd_dev_type st,
	   struct smd_pool_info *pool_info, struct ddbs_sync_info *info, void *cb_args)
{
	struct smd_pool_info    *pinfo = NULL;
	daos_size_t		 blob_size;
	struct dv_sync_cb_args  *args = cb_args;
	int			 rc;

	D_ASSERT(args != NULL);

	rc = smd_dev_add_tgt(info->dsi_dev_id, tgt_id, st, NULL);
	smd_dev_set_state(info->dsi_dev_id, SMD_DEV_NORMAL);
	if (rc == -DER_EXIST)
		D_INFO("tgt_id(%d) already mapped to dev_id(" DF_UUID ")", tgt_id,
		       DP_UUID(info->dsi_dev_id));
	else if (rc != 0)
		D_ERROR("Error mapping tgt_id(%d) to dev_id(" DF_UUID ")", tgt_id,
			DP_UUID(info->dsi_dev_id));

	rc = 0;
	if (pool_info == NULL)
		rc = smd_pool_get_info(pool_id, &pinfo);
	else
		pinfo = pool_info;
	if (!SUCCESS(rc)) {
		D_ERROR("Failed to get smd pool info. Going to continue rebuilding smd_pool "
			"table with spdk cluster size and cluster count: "DF_RC". \n", DP_RC(rc));
		/*
		 * This could be larger than how the pool was originally configured, but it will
		 * not be smaller
		 */
		blob_size = info->dsi_cluster_nr * info->dsi_cluster_size;
	} else {
		blob_size = pinfo->spi_blob_sz[st];
		if (pool_info == NULL)
			smd_pool_free_info(pinfo);
	}

	/* Try to delete the target first */
	rc = smd_pool_del_tgt(pool_id, tgt_id, st);
	if (!SUCCESS(rc))
		/* Ignore error for now ... might not exist*/
		D_WARN("delete target failed: " DF_RC "\n", DP_RC(rc));

	rc = smd_pool_add_tgt(pool_id, tgt_id, blob_id, st, blob_size, 0, true);
	if (!SUCCESS(rc)) {
		D_ERROR("add target failed: "DF_RC"\n", DP_RC(rc));
		args->sync_rc = rc;
		return;
	}

	if (args->sync_complete_cb) {
		rc = args->sync_complete_cb(args->sync_cb_args, pool_id, tgt_id, blob_id, blob_size,
					    info->dsi_dev_id, st);
	}
}

static void
sync_cb_data(struct ddbs_sync_info *info, void *cb_args)
{
	do_sync_cb(info->dsi_hdr->bbh_pool, info->dsi_hdr->bbh_vos_id, info->dsi_hdr->bbh_blob_id,
		   info->st, NULL, info, cb_args);
}

static void
sync_cb_meta(struct ddbs_sync_info *info, void *cb_args)
{
	struct dv_sync_cb_args *args = cb_args;
	struct meta_header     *hdr  = info->dsi_meta_hdr;

	if (hdr->mh_version == 1) {
		/* For Phase 1, No pool id in meta blob. get from Data Blob */
		D_ERROR("unsupported old meta header.\n");
		args->sync_rc = -DER_NOTSUPPORTED;
		return;
	}

	D_ASSERT(hdr->mh_meta_blobid == info->dsi_blob_id);

	/* Sync Meta Blob */
	do_sync_cb(hdr->mh_pool_id, hdr->mh_vos_id, hdr->mh_meta_blobid, SMD_DEV_TYPE_META, NULL,
		   info, cb_args);

	return;
}

static void
sync_cb_wal(struct ddbs_sync_info *info, void *cb_args)
{
	struct dv_sync_cb_args *args = cb_args;
	struct wal_header      *hdr  = info->dsi_wal_hdr;

	if (hdr->wh_version == 1) {
		/* For Phase 1, No pool id in meta blob. get from Data Blob */
		D_ERROR("unsupported old wal header.\n");
		args->sync_rc = -DER_NOTSUPPORTED;
		return;
	}

	/* Sync Wal Blob */
	do_sync_cb(hdr->wh_pool_id, hdr->wh_vos_id, info->dsi_blob_id, SMD_DEV_TYPE_WAL, NULL, info,
		   cb_args);

	return;
}

static void
sync_cb(struct ddbs_sync_info *info, void *cb_args)
{
	switch (info->st) {
	case SMD_DEV_TYPE_DATA:
		sync_cb_data(info, cb_args);
		break;
	case SMD_DEV_TYPE_META:
		sync_cb_meta(info, cb_args);
		break;
	case SMD_DEV_TYPE_WAL:
		sync_cb_wal(info, cb_args);
		break;
	default:
		D_ERROR("unexpected smd_dev_type %d\n", info->st);
		break;
	}
}

int
dv_sync_smd(const char *nvme_conf, const char *db_path, struct ddb_ctx *ctx,
	    dv_smd_sync_complete complete_cb, void *cb_args)
{
	struct dv_sync_cb_args sync_cb_args = {0};
	int                    rc;
	bool                   can_proceed;

	/*
	 * vos_self_init_ext() below deliberately skips SPDK init (see the comment on that call).
	 * ddbs_for_each_bio_blob_hdr() is the call that actually starts an SPDK app
	 * (spdk_app_start()), initialized from nvme_conf -- not db_path (used only for VOS's own
	 * sys db below) -- so the guard is checked unconditionally (NULL) here rather than by
	 * probing <db_path>/daos_nvme.conf, which may have no relationship to nvme_conf.
	 */
	rc = dwa_can_proceed(ctx, NULL, &can_proceed);
	if (!SUCCESS(rc))
		return rc;
	if (!can_proceed)
		return -DER_ALREADY;

	/* don't initialize NVMe(spdk) within VOS. Will happen in ddb_spdk module */
	rc = vos_self_init_ext(db_path, true, 0, false);
	if (!SUCCESS(rc)) {
		D_ERROR("VOS failed to initialize: " DF_RC "\n", DP_RC(rc));
		return rc;
	}

	rc = smd_init(vos_db_get());
	if (!SUCCESS(rc)) {
		D_ERROR("SMD failed to initialize: " DF_RC "\n", DP_RC(rc));
		goto out_self_fini;
	}

	sync_cb_args.sync_complete_cb = complete_cb;
	sync_cb_args.sync_cb_args     = cb_args;
	rc = ddbs_for_each_bio_blob_hdr(nvme_conf, sync_cb, &sync_cb_args);
	if (rc == 0 && sync_cb_args.sync_rc != 0)
		rc = sync_cb_args.sync_rc;

	smd_fini();
out_self_fini:
	vos_self_fini();
	return rc;
}

struct vea_cb_args {
	dv_vea_extent_handler	 vca_cb;
	void			*vca_cb_args;
};

static int
vea_free_extent_cb(void *cb_arg, struct vea_free_extent *vfe)
{
	struct vea_cb_args	*args = cb_arg;

	if (args->vca_cb)
		return args->vca_cb(args->vca_cb_args, vfe);

	return 0;
}

int
dv_enumerate_vea(daos_handle_t poh, dv_vea_extent_handler cb, void *cb_arg)
{
	struct vea_cb_args	 args = {.vca_cb = cb, .vca_cb_args = cb_arg};
	struct vos_pool		*pool;
	struct vea_space_info	*vsi;
	int			 rc;

	pool = vos_hdl2pool(poh);
	vsi = pool->vp_vea_info;
	if (vsi == NULL)
		return -DER_NONEXIST;

	rc = vea_enumerate_free(vsi, vea_free_extent_cb, &args);
	if (!SUCCESS(rc))
		D_ERROR("vea_enumerate_free failed: "DF_RC"\n", DP_RC(rc));
	return rc;
}

int
dv_vea_free_region(daos_handle_t poh, uint32_t offset, uint32_t blk_cnt)
{
	struct vos_pool		*pool;
	struct vea_space_info	*vsi;
	int			 rc;

	if (offset == 0)
		return -DER_INVAL;

	pool = vos_hdl2pool(poh);
	vsi = pool->vp_vea_info;
	if (vsi == NULL)
		return -DER_NONEXIST;

	rc = vea_free(vsi, offset, blk_cnt);
	if (!SUCCESS(rc))
		D_ERROR("vea_free error: "DF_RC"\n", DP_RC(rc));

	return rc;
}

int
dv_pool_update_flags(daos_handle_t poh, uint64_t compat_flags, uint64_t incompat_flags)
{
	struct vos_pool    *pool;
	struct vos_pool_df *pool_df;
	int                 rc;

	pool = vos_hdl2pool(poh);
	if (pool == NULL)
		return -DER_INVAL;

	pool_df = pool->vp_pool_df;

	rc = umem_tx_begin(&pool->vp_umm, NULL);
	if (rc != 0)
		return rc;

	rc = umem_tx_add_ptr(&pool->vp_umm, &pool_df->pd_compat_flags,
			     sizeof(pool_df->pd_compat_flags));
	if (rc != 0)
		goto end;

	pool_df->pd_compat_flags = compat_flags;
	rc                       = umem_tx_add_ptr(&pool->vp_umm, &pool_df->pd_incompat_flags,
						   sizeof(pool_df->pd_incompat_flags));
	if (rc != 0)
		goto end;
	pool_df->pd_incompat_flags = incompat_flags;

end:
	rc = umem_tx_end(&pool->vp_umm, rc);
	return rc;
}

struct vos_pool_feature_flags {
	uint64_t compat_flags;
	uint64_t incompat_flags;
};

static int
get_flags_cb(void *cb_arg, struct ddb_superblock *sb)
{
	struct vos_pool_feature_flags *pff = cb_arg;

	pff->compat_flags   = sb->dsb_compat_flags;
	pff->incompat_flags = sb->dsb_incompat_flags;

	return 0;
}
int
dv_pool_get_flags(daos_handle_t poh, uint64_t *compat_flags, uint64_t *incompat_flags)
{
	int                           rc;
	struct vos_pool_feature_flags pff;

	rc = dv_superblock(poh, get_flags_cb, &pff);
	if (rc == -DER_DF_INVAL)
		return rc;

	if (compat_flags)
		*compat_flags = pff.compat_flags;
	if (incompat_flags)
		*incompat_flags = pff.incompat_flags;

	return 0;
}

int
dv_dev_list(const char *db_path, struct ddb_ctx *ctx, d_list_t *dev_list, int *dev_cnt)
{
	int  rc;
	bool can_proceed;

	rc = dwa_can_proceed(ctx, db_path, &can_proceed);
	if (!SUCCESS(rc))
		return rc;
	if (!can_proceed)
		return -DER_ALREADY;

	rc = vos_self_init(db_path, true, 0);
	if (rc) {
		DL_ERROR(rc, "Initialize standalone VOS failed.");
		return rc;
	}

	D_ASSERT(d_list_empty(dev_list));
	rc = bio_dev_list(vos_xsctxt_get(), dev_list, dev_cnt);
	if (rc)
		DL_ERROR(rc, "Failed to list devices.");

	vos_self_fini();
	return rc;
}

static inline struct bio_dev_info *
find_dev_info(d_list_t *dev_list, uuid_t dev_id)
{
	struct bio_dev_info *dev_info;

	d_list_for_each_entry(dev_info, dev_list, bdi_link) {
		if (uuid_compare(dev_id, dev_info->bdi_dev_id) == 0)
			return dev_info;
	}

	return NULL;
}

int
dv_dev_replace(const char *db_path, struct ddb_ctx *ctx, uuid_t old_devid, uuid_t new_devid)
{
	struct bio_dev_info *old_dev_info, *new_dev_info, *dev_info, *tmp;
	d_list_t             dev_list;
	int                  rc, dev_cnt = 0;
	bool                 can_proceed;

	rc = dwa_can_proceed(ctx, db_path, &can_proceed);
	if (!SUCCESS(rc))
		return rc;
	if (!can_proceed)
		return -DER_ALREADY;

	rc = vos_self_init(db_path, true, 0);
	if (rc) {
		DL_ERROR(rc, "Initialize standalone VOS failed.");
		return rc;
	}

	D_INIT_LIST_HEAD(&dev_list);
	rc = bio_dev_list(vos_xsctxt_get(), &dev_list, &dev_cnt);
	if (rc) {
		DL_ERROR(rc, "Failed to list devices.");
		goto out;
	}

	rc           = -DER_INVAL;
	old_dev_info = find_dev_info(&dev_list, old_devid);
	if (old_dev_info == NULL) {
		D_ERROR("Old dev " DF_UUID " isn't found\n", DP_UUID(old_devid));
		goto out;
	} else if (!(old_dev_info->bdi_flags & NVME_DEV_FL_INUSE)) {
		D_ERROR("Old dev " DF_UUID " isn't inuse\n", DP_UUID(old_devid));
		goto out;
	}

	new_dev_info = find_dev_info(&dev_list, new_devid);
	if (new_dev_info == NULL) {
		D_ERROR("New dev " DF_UUID " isn't found\n", DP_UUID(new_devid));
		goto out;
	} else if (new_dev_info->bdi_flags & NVME_DEV_FL_INUSE) {
		D_ERROR("New dev " DF_UUID " is inuse\n", DP_UUID(new_devid));
		goto out;
	}

	/* Specify 'roles' as 0 */
	rc = smd_dev_replace(old_devid, new_devid, 0, new_dev_info->bdi_ctrlr);
	if (rc)
		DL_ERROR(rc, "Failed to replace device in SMD");
out:
	d_list_for_each_entry_safe(dev_info, tmp, &dev_list, bdi_link) {
		d_list_del_init(&dev_info->bdi_link);
		bio_free_dev_info(dev_info);
	}

	vos_self_fini();
	return rc;
}

int
dv_run_prov_mem(const char *db_path, struct ddb_ctx *ctx, const char *tmpfs_mount,
		unsigned int tmpfs_mount_size)
{
	int          rc;
	bool         md_on_ssd;
	bool         can_proceed;
	unsigned int sz = tmpfs_mount_size;

	rc = dwa_can_proceed(ctx, db_path, &can_proceed);
	if (!SUCCESS(rc))
		return rc;
	if (!can_proceed)
		return -DER_ALREADY;

	rc = vos_self_init(db_path, true, 0);
	if (rc) {
		D_ERROR("Initialize standalone VOS failed. " DF_RC "", DP_RC(rc));
		return rc;
	}

	md_on_ssd = bio_nvme_configured(SMD_DEV_TYPE_META);
	if (!md_on_ssd) {
		D_ERROR("Provided db_path is not configured in MD-on-SSD mode.");
		rc = -DER_INVAL;
		goto out;
	}

	/* Fetch tmpfs_mount_size */
	if (sz == 0) {
		rc = ddb_auto_calculate_tmpfs_mount_size(&sz);
		if (rc) {
			D_ERROR("Failed to calculate tmpfs size. " DF_RC "", DP_RC(rc));
			goto out;
		}
		D_INFO("SCM size not specified; automatically calculated as %u GiB.", sz);
	}

	rc = ddb_is_mountpoint(tmpfs_mount);
	if (rc < 0) {
		D_ERROR("Failed to check mountpoint of %s. " DF_RC "", tmpfs_mount, DP_RC(rc));
		goto out;
	}

	if (rc == 0) {
		rc = ddb_mount(tmpfs_mount, sz);
		if (rc) {
			goto out;
		}
	} else {
		D_INFO("tmpfs_mount %s is already a mountpoint, refuse to prov_mem.", tmpfs_mount);
		rc = -DER_BUSY;
		goto out;
	}

	/* Create the directory architecture */
	rc = ddb_dirs_prepare(tmpfs_mount);
	if (rc != 0) {
		D_ERROR("Failed to prepare directory " DF_RC "", DP_RC(rc));
		goto out2;
	}

	/*  Create VOS files  */
	rc = ddb_recreate_pooltgts(tmpfs_mount);
	if (rc != 0) {
		D_ERROR("Failed to recreate vos files. " DF_RC "", DP_RC(rc));
	}
out2:
	if (rc) {
		umount(tmpfs_mount);
	}
out:
	vos_self_fini();
	return rc;
}
