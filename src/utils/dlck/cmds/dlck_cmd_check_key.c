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

static const char kt_str[RT_NUM][8] = {
    [RT_DKEY] = "DKEY", [RT_AKEY] = "AKEY", [RT_INVALID] = "INVALID",
};

#define RECORD_BF_VALID (KREC_BF_EVT | KREC_BF_BTR | KREC_BF_DKEY | KREC_BF_NO_AKEY)
#define DKEY_BF_VALID   (KREC_BF_BTR | KREC_BF_DKEY | KREC_BF_NO_AKEY)
#define AKEY_BF_VALID   (KREC_BF_EVT | KREC_BF_BTR)
#define DBTREE_DOES_NOT_EXIST_FMT " does not exist (tr_class=%" PRIu32 ").\n"
#define CK_AKEY_TREE_STR "Akey tree"
#define DLCK_KEY_FMT "Check %s" CK_IDX_FMT

static int
bmap_to_record_type(uint8_t bmap, bool no_akey, enum record_type *rtype)
{
	D_ASSERT(rtype != NULL);

	if ((bmap & ~RECORD_BF_VALID) != 0)
		goto error;
	if ((bmap & KREC_BF_DKEY) != 0) {
		if ((bmap & ~DKEY_BF_VALID) != 0)
			goto error;
		*rtype = RT_DKEY;
	} else if (!no_akey) {
		if ((bmap & ~AKEY_BF_VALID) != 0)
			goto error;
		if ((bmap & KREC_BF_EVT) != 0 && (bmap & KREC_BF_BTR) != 0)
			goto error;
		*rtype = RT_AKEY;
	} else {
		*rtype = RT_INVALID;
		return -DER_NOSYS;
	}
	return DER_SUCCESS;

error:
	*rtype = RT_INVALID;
	return -DER_DF_INVAL;
}

bool
dbtree_exists(struct btr_root *root)
{
	return root->tr_class != 0;
}

static int
key_check(struct vos_krec_df *krec, enum record_type ktype, struct bundle *bndl)
{
	struct vos_pool *pool = vos_hdl2pool(bndl->poh);
	umem_off_t rec_off = umem_ptr2off(&pool->vp_umm, krec);
	struct checker *ck = bndl->ck;
	enum record_type record_type;
	int rc;

	CK_PRINTF(ck, "Record (off=%#lx)... ", rec_off);
	if (krec == NULL) {
		CK_APPENDFL_ERR(ck, "Invalid: buffer is NULL\n");
		return -DER_IO_INVAL;
	}
	CK_APPENDL_OK(ck);
	rc = ilog_root_is_valid(&krec->kr_ilog, ck);
	if (rc != DER_SUCCESS)
		return rc;
	CK_PRINTF(ck, "Record type... ");
	rc = bmap_to_record_type(krec->kr_bmap, false, &record_type);
	if (rc == DER_SUCCESS && DAOS_FAIL_CHECK(DAOS_FAULT_KEY_INV_RECORD_TYPE))
		rc = -DER_DF_INVAL;
	if (rc != DER_SUCCESS) {
		CK_APPENDFL_ERR(ck, "invalid bitmap %#" PRIx8 ": " DF_RC, krec->kr_bmap, DP_RC(rc));
		return rc;
	}
	if (ktype != record_type || DAOS_FAIL_CHECK(DAOS_FAULT_KEY_WRONG_RECORD_TYPE)) {
		CK_APPENDFL_ERR(ck, "%s != %s (expected).", kt_str[record_type], kt_str[ktype]);
		return -DER_DF_INVAL;
	}
	CK_APPENDL_OK(ck);
	if (ktype == RT_DKEY) {
		if (krec->kr_bmap & KREC_BF_NO_AKEY) {
			CK_PRINTF_ERR(ck, "KREC_BF_NO_AKEY is not supported\n");
			return -DER_DF_INVAL;
		}
		if (dbtree_exists(&krec->kr_btr)) {
			CK_PRINTF(ck, CK_AKEY_TREE_STR "...\n");
			CK_INDENT(ck, rc = dbtree_check_inplace(&krec->kr_btr, &pool->vp_uma,
								NULL, VOS_BTR_AKEY, ck));
			CK_PRINTFL_RC(ck, rc, CK_AKEY_TREE_STR);
		} else {
			CK_PRINTF(ck, CK_AKEY_TREE_STR DBTREE_DOES_NOT_EXIST_FMT,
				  krec->kr_btr.tr_class);
		}
	}
	return rc;
}

static const uint64_t key_exp_fail_locs[RT_KEYS_NUM][8] = {
    [RT_DKEY] = {DLCK_FAULT_DKEY_ILOG_MAGIC, DLCK_FAULT_DKEY_INV_RECORD_TYPE,
		 DLCK_FAULT_DKEY_WRONG_RECORD_TYPE, DLCK_FAULT_AKEY_TREE_INV_CLASS,
		 DLCK_FAULT_AKEY_TREE_UNEXP_CLASS, DLCK_FAULT_AKEY_TREE_UNREG_CLASS,
		 DLCK_FAULT_AKEY_TREE_FEATURES, 0},
    [RT_AKEY] = {DLCK_FAULT_AKEY_ILOG_MAGIC, DLCK_FAULT_AKEY_INV_RECORD_TYPE,
		 DLCK_FAULT_AKEY_WRONG_RECORD_TYPE, 0},
};

static void
akeys_process(struct vos_krec_df *krec, struct bundle *bndl);

/**
 * Target thread (worker). Process a single key.
 *
 * \param[in]	key	NULL pointer, not used.
 * \param[in]	value	Value of the key.
 * \param[in]	ktype	Type of the key.
 * \param[in]	bndl	Bundle of arguments.
 */
static void
key_process(d_iov_t *key, d_iov_t *value, enum record_type ktype, struct bundle *bndl)
{
	bool                   fi_reenable;
	struct checker        *ck = bndl->ck;
	int                    rc = DER_SUCCESS;
	struct vos_rec_bundle *rbund;

	D_ASSERT(value->iov_buf != NULL);
	D_ASSERT(value->iov_len == sizeof(struct vos_rec_bundle));

	rbund = value->iov_buf;

	CK_PRINTF(ck, DLCK_KEY_FMT "...\n", kt_str[ktype], bndl->key_idx[ktype]);
	checker_fi_entry(key_exp_fail_locs[ktype], &fi_reenable);
	CK_INDENT(ck, rc = key_check(rbund->rb_krec, ktype, bndl));
	checker_fi_exit(fi_reenable);
	CK_PRINTFL_RC(ck, rc, DLCK_KEY_FMT, kt_str[ktype], bndl->key_idx[ktype]);
	/** key_check() is fully instrumented, so rc is already accounted for in the
	 * checker's status. */
	dlck_status_set(&bndl->xa->status, &ck->ck_status);

	/** The check does not go beyond the AKEY level for now. */
	if (rc == DER_SUCCESS && ktype == RT_DKEY) {
		if (!(rbund->rb_krec->kr_bmap & KREC_BF_NO_AKEY)) {
			if (dbtree_exists(&rbund->rb_krec->kr_btr)) {
				akeys_process(rbund->rb_krec, bndl);
			}
		} else {
			/** Handle value if stored directly in DKEY here. */
		}
	}

	++bndl->key_idx[ktype];
}

static void
akey_process(d_iov_t *key, d_iov_t *value, struct bundle *bndl)
{
	key_process(key, value, RT_AKEY, bndl);
}

static void
dkey_process(d_iov_t *key, d_iov_t *value, struct bundle *bndl)
{
	key_process(key, value, RT_DKEY, bndl);
}

static iterate_cb_t key_process_level[RT_KEYS_NUM] = {dkey_process, akey_process};

static void
keys_process(struct btr_root *tree, enum record_type ktype, struct bundle *bndl)
{
	struct vos_pool *pool = vos_hdl2pool(bndl->poh);
	daos_handle_t toh;
	struct vos_rec_bundle rbund;
	d_iov_t value;
	int rc;

	bndl->key_idx[ktype] = 0;
	rc = dbtree_open_inplace(tree, &pool->vp_uma, &toh);
	if (rc != 0) {
		dlck_status_set_rc(&bndl->xa->status, rc);
		return;
	}
	d_iov_set(&value, &rbund, sizeof(rbund));
	rc = iterate(toh, NULL, &value, key_process_level[ktype], bndl);
	(void)dbtree_close(toh);
	dlck_status_set_rc(&bndl->xa->status, rc);
}

void
dkeys_process(struct btr_root *tree, struct bundle *bndl)
{
	keys_process(tree, RT_DKEY, bndl);
}

static void
akeys_process(struct vos_krec_df *krec, struct bundle *bndl)
{
	keys_process(&krec->kr_btr, RT_AKEY, bndl);
}
