/**
 * (C) Copyright 2025-2026 Hewlett Packard Enterprise Development LP
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */

#define DAOS_PMEM_BUILD /** required by mem.h to get the definitions required by vos_internal.h */
#include <daos/mem.h>
#include <daos_srv/vos.h>

#include "../../../vos/vos_internal.h"

#include "../dlck_checker.h"
#include "../dlck_engine.h"

#include "dlck_cmd_check_internal.h"

#define CK_DKEY_TREE_STR "Dkey tree"
#define DBTREE_DOES_NOT_EXIST_FMT " does not exist (tr_class=%" PRIu32 ").\n"

static int
obj_check(struct vos_obj_df *obj, size_t iov_len, struct bundle *bndl)
{
	struct vos_pool *pool    = vos_hdl2pool(bndl->poh);
	umem_off_t       rec_off = umem_ptr2off(&pool->vp_umm, obj);
	struct checker  *ck      = bndl->ck;
	int              rc;

	CK_PRINTF(ck, "Record (off=%#lx)... ", rec_off);
	if (obj == NULL) {
		CK_APPENDFL_ERR(ck, "Invalid: buffer is NULL");
		return -DER_IO_INVAL;
	}
	if (iov_len != vos_obj_df_size(pool)) {
		CK_APPENDFL_ERR(ck, "Invalid size: expected %zu, got %zu", vos_obj_df_size(pool),
				iov_len);
		return -DER_IO_INVAL;
	}
	CK_APPENDL_OK(ck);

	CK_PRINTF(ck, "Oid: " DF_UOID "\n", DP_UOID(obj->vo_id));

	rc = ilog_root_is_valid(&obj->vo_ilog, ck);
	if (rc != DER_SUCCESS) {
		return rc;
	}

	if (dbtree_exists(&obj->vo_tree)) {
		CK_PRINTF(ck, CK_DKEY_TREE_STR "...\n");
		CK_INDENT(ck, rc = dbtree_check_inplace(&obj->vo_tree, &pool->vp_uma, NULL,
							VOS_BTR_DKEY, ck));
		CK_PRINTFL_RC(ck, rc, CK_DKEY_TREE_STR);
	} else {
		CK_PRINTF(ck, CK_DKEY_TREE_STR DBTREE_DOES_NOT_EXIST_FMT, obj->vo_tree.tr_class);
	}

	return rc;
}

#define DLCK_OBJ_FMT "Check object" CK_IDX_FMT

/**
 * Target thread (worker). Process a single object.
 *
 * \param[in]	key	Empty IOV, not used.
 * \param[in]	value	Value of the object.
 * \param[in]	bndl	Bundle of arguments.
 */
static void
obj_process(d_iov_t *key, d_iov_t *value, struct bundle *bndl)
{
	const uint64_t exp_fail_locs[] = {
	    DLCK_FAULT_OBJ_ILOG_MAGIC,      DLCK_FAULT_DKEY_TREE_UNEXP_CLASS,
	    DLCK_FAULT_DKEY_TREE_INV_CLASS, DLCK_FAULT_DKEY_TREE_UNREG_CLASS,
	    DLCK_FAULT_DKEY_TREE_FEATURES,  0};
	bool               fi_reenable;
	struct vos_obj_df *obj;
	struct checker    *ck = bndl->ck;
	int                rc = DER_SUCCESS;

	obj = value->iov_buf;

	CK_PRINTF(ck, DLCK_OBJ_FMT "...\n", bndl->obj_idx);
	checker_fi_entry(exp_fail_locs, &fi_reenable);
	CK_INDENT(ck, rc = obj_check(obj, value->iov_len, bndl));
	checker_fi_exit(fi_reenable);
	CK_PRINTFL_RC(ck, rc, DLCK_OBJ_FMT, bndl->obj_idx);
	/** obj_check() is fully instrumented, so rc is already accounted for in the
	 * checker's status. */
	dlck_status_set(&bndl->xa->status, &ck->ck_status);
	if (rc == DER_SUCCESS && dbtree_exists(&obj->vo_tree)) {
		dkeys_process(&obj->vo_tree, bndl);
	}

	++bndl->obj_idx;
}

void
objs_process(daos_handle_t coh, struct bundle *bndl)
{
	struct vos_container *cont = vos_hdl2cont(coh);
	d_iov_t               key;
	d_iov_t               value;
	int                   rc;

	/** reset the object index for the container */
	bndl->obj_idx = 0;

	d_iov_set(&key, NULL, 0);
	d_iov_set(&value, NULL, 0);

	rc = iterate(cont->vc_btr_hdl, &key, &value, obj_process, bndl);

	/** Just in case there is a problem with the iterator. Most of the issues are accounted for
	 * in the callback. */
	dlck_status_set_rc(&bndl->xa->status, rc);
}
