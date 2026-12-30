/**
 * (C) Copyright 2025-2026 Hewlett Packard Enterprise Development LP
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */

#define DAOS_PMEM_BUILD  /** required by mem.h to get the definitions required by vos_internal.h */
#include <daos/mem.h>
#include <daos_srv/vos.h>

#include "../../../vos/vos_internal.h"

#include "../dlck_checker.h"
#include "../dlck_engine.h"

#include "dlck_cmd_check_internal.h"

#define CK_AKEY_TREE_STR "Akey tree"

static int
dkey_check(struct vos_krec_df *krec, struct bundle *bndl)
{
	struct vos_pool *pool    = vos_hdl2pool(bndl->poh);
	umem_off_t       rec_off = umem_ptr2off(&pool->vp_umm, krec);
	struct checker  *ck      = bndl->ck;
	bool             record_is_dkey;
	int              rc;

	CK_PRINTF(ck, "Record (off=%#lx)... ", rec_off);
	if (krec == NULL) {
		CK_APPENDFL_ERR(ck, "Invalid: buffer is NULL\n");
		return -DER_IO_INVAL;
	}
	CK_APPENDL_OK(ck);

	if (krec->kr_bmap & KREC_BF_NO_AKEY) {
		CK_PRINTF_ERR(ck, "KREC_BF_NO_AKEY is not supported\n");
		return -DER_DF_INVAL;
	}

	rc = ilog_root_is_valid(&krec->kr_ilog, ck);
	if (rc != DER_SUCCESS) {
		return rc;
	}

	CK_PRINTF(ck, "Record type... ");
	record_is_dkey = ((krec->kr_bmap & KREC_BF_DKEY) != 0);
	if (!record_is_dkey || (DAOS_FAIL_CHECK(DAOS_FAULT_XKEY_WRONG_RECORD_TYPE))) {
		CK_APPENDFL_ERR(ck, "Record is not a DKEY as expected.");
		return -DER_DF_INVAL;
	}
	CK_APPENDL_OK(ck);

	CK_PRINTF(ck, CK_AKEY_TREE_STR "...\n");
	CK_INDENT(ck,
		  rc = dbtree_check_inplace(&krec->kr_btr, &pool->vp_uma, NULL, VOS_BTR_AKEY, ck));
	CK_PRINTFL_RC(ck, rc, CK_AKEY_TREE_STR);

	return rc;
}

#define DLCK_DKEY_FMT "Check dkey" CK_IDX_FMT

/**
 * Target thread (worker). Process a single DKEY.
 *
 * \param[in]\tkey\tNULL pointer, not used.
 * \param[in]\tvalue\tValue of the DKEY.
 * \param[in]\tbndl\tBundle of arguments.
 */
static void
dkey_process(d_iov_t *key, d_iov_t *value, struct bundle *bndl)
{
	const uint64_t         exp_fail_locs[] = {DLCK_FAULT_DKEY_ILOG_MAGIC,
						  DLCK_FAULT_DKEY_WRONG_RECORD_TYPE,
						  DLCK_FAULT_AKEY_TREE_UNEXP_CLASS,
						  DLCK_FAULT_AKEY_TREE_INV_CLASS,
						  DLCK_FAULT_AKEY_TREE_UNREG_CLASS,
						  DLCK_FAULT_AKEY_TREE_FEATURES,
						  0};
	bool                   fi_reenable;
	struct vos_rec_bundle *rbund;
	struct checker        *ck = bndl->ck;
	int                    rc = DER_SUCCESS;

	D_ASSERT(value->iov_buf != NULL);
	D_ASSERT(value->iov_len == sizeof(struct vos_rec_bundle));

	rbund = value->iov_buf;

	checker_fi_entry(exp_fail_locs, &fi_reenable);
	CK_PRINTF(ck, DLCK_DKEY_FMT "...\n", bndl->dkey_idx);
	CK_INDENT(ck, rc = dkey_check(rbund->rb_krec, bndl));
	CK_PRINTFL_RC(ck, rc, DLCK_DKEY_FMT, bndl->dkey_idx);
	/** dkey_check() is fully instrumented, so rc is already accounted for in the
	 * checker's status. */
	dlck_status_set(&bndl->xa->status, &ck->ck_status);
	checker_fi_exit(fi_reenable);

	++bndl->dkey_idx;
}

/**
 * Target thread (worker). Check DKEYs of a single object.
 *
 * \param[in]\tobj\tObject to check.
 * \param[in]\tbndl\tBundle of arguments.
 */
void
dkeys_process(struct vos_obj_df *obj, struct bundle *bndl)
{
	struct vos_pool      *pool = vos_hdl2pool(bndl->poh);
	daos_handle_t         toh;
	struct vos_rec_bundle rbund;
	d_iov_t               value;
	int                   rc;

	/** reset the DKEY index for the object */
	bndl->dkey_idx = 0;

	rc = dbtree_open_inplace(&obj->vo_tree, &pool->vp_uma, &toh);
	if (rc != 0) {
		dlck_status_set_rc(&bndl->xa->status, rc);
		return;
	}

	d_iov_set(&value, &rbund, sizeof(rbund));

	/** A NULL key IOV is required to prevent the fetch from reading the object for the key
	 * before DLCK validates it. */
	rc = iterate(toh, NULL, &value, dkey_process, bndl);

	(void)dbtree_close(toh);

	/** Just in case there is a problem with the iterator. Most of the issues are accounted for
	 * in the callback. */
	dlck_status_set_rc(&bndl->xa->status, rc);
}
