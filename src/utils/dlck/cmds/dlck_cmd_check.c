/**
 * (C) Copyright 2025-2027 Hewlett Packard Enterprise Development LP
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */

#include <stdlib.h>

#define DAOS_PMEM_BUILD  /** required by mem.h to get the definitions required for vos_internal.h  \
			  */
#include <daos/mem.h>
#include <daos_srv/mgmt_tgt_common.h>
#include <daos_srv/vos.h>

#include "../../../vos/vos_internal.h"

#include "../dlck_args.h"
#include "../dlck_bitmap.h"
#include "../dlck_checker.h"
#include "../dlck_engine.h"
#include "../dlck_pool.h"
#include "../dlck_report.h"

#define DLCK_CHECK_RESULT_PREFIX_FMT(TYPE_STR) "[%d] " TYPE_STR " " DF_UUIDF " check result"
#define DLCK_WARNINGS_NUM_FMT                  " (%u warning(s))"

#define REPORT_RESULT(CK, PREFIX_FMT, TGT_ID, UUID, RC, WARN_NUM)                                  \
	do {                                                                                       \
		if (RC == DER_SUCCESS && WARN_NUM > 0) {                                           \
			CK_PRINTF(CK,                                                              \
				  PREFIX_FMT ": " CHECKER_OK_INFIX DLCK_WARNINGS_NUM_FMT ".\n",    \
				  TGT_ID, DP_UUID(UUID), WARN_NUM);                                \
		} else {                                                                           \
			CK_PRINTFL_RC(CK, RC, PREFIX_FMT, TGT_ID, DP_UUID(UUID));                  \
		}                                                                                  \
	} while (0)

#define POOL_REPORT_RESULT(CK, TGT_ID, UUID, RC, WARN_NUM)                                         \
	REPORT_RESULT(CK, DLCK_CHECK_RESULT_PREFIX_FMT("pool     "), TGT_ID, UUID, RC, WARN_NUM)

#define CONT_REPORT_RESULT(CK, TGT_ID, UUID, RC, WARN_NUM)                                         \
	REPORT_RESULT(CK, DLCK_CHECK_RESULT_PREFIX_FMT("container"), TGT_ID, UUID, RC, WARN_NUM)

/** Types of records. */
enum record_type {
	RT_DKEY     = 0,
	RT_AKEY     = 1,
	RT_SV       = 2,
	RT_EV       = 3,
	RT_NONE     = 4,
	RT_NUM      = 5,
	RT_KEYS_NUM = 2,
};

const char kt_str[RT_NUM][5] = {
    [RT_DKEY] = "DKEY", [RT_AKEY] = "AKEY", [RT_SV] = "SV", [RT_EV] = "EV", [RT_NONE] = "NONE",
};

struct bundle {
	struct xstream_arg *xa;
	struct checker     *ck;
	daos_handle_t       poh;
	/** indices for tracking the current position in the iteration */
	uint64_t            cont_idx;
	uint64_t            obj_idx;
	uint64_t            key_idx[RT_KEYS_NUM];
};

typedef void (*iterate_cb_t)(d_iov_t *key, d_iov_t *value, struct bundle *bndl);

/**
 * Iterate over all entries in a dbtree and call the provided callback for each entry.
 *
 * \note Key and value iovs have to be populated as the fetch for the provided btree requires.
 *
 * \param[in]	th		Tree handle.
 * \param[in]	key		Pointer to the key iov.
 * \param[in]	value		Pointer to the value iov.
 * \param[in]	callback	Callback function to call for each entry.
 * \param[in]	bndl		Bundle of arguments.
 *
 * \retval DER_SUCCESS	On success.
 * \retval -DER_*	On error. Except for -DER_NONEXIST.
 */
static int
iterate(daos_handle_t th, d_iov_t *key, d_iov_t *value, iterate_cb_t callback, struct bundle *bndl)
{
	daos_handle_t ih;
	int           rc;

	D_ASSERT(value != NULL);

	rc = dbtree_iter_prepare(th, 0, &ih);
	if (rc != 0) {
		return rc;
	}

	rc = dbtree_iter_probe(ih, BTR_PROBE_FIRST, DAOS_INTENT_CHECK, NULL, NULL);
	if (rc != 0) {
		if (rc == -DER_NONEXIST) {
			rc = DER_SUCCESS;
		}
		goto exit_finish;
	}

	do {
		rc = dbtree_iter_fetch(ih, key, value, NULL);
		if (rc != 0) {
			break;
		}
		callback(key, value, bndl);
		rc = dbtree_iter_next(ih);
		if (rc == -DER_NONEXIST) {
			rc = DER_SUCCESS;
			break;
		}
	} while (rc == 0);

exit_finish:
	(void)dbtree_iter_finish(ih);
	return rc;
}

static bool
dbtree_exists(struct btr_root *root)
{
	return (root->tr_class != 0);
}

static int
check_no_tree(struct vos_krec_df *krec, struct checker *ck)
{
	CK_PRINTF(ck, "Btree class... ");
	if (krec->kr_btr.tr_class != 0) {
		CK_APPENDFL_ERR(ck,
				"error: %" PRIu32 " != 0 (expected)"
				"\n",
				krec->kr_btr.tr_class);
		return -DER_DF_INVAL;
	}
	CK_APPENDL_OK(ck);

	return DER_SUCCESS;
}

#define DKEY_WITHOUT_NOAKEY_BF_VALID (KREC_BF_BTR | KREC_BF_DKEY)
#define DKEY_WITH_NOAKEY_BF_VALID    (KREC_BF_EVT | KREC_BF_BTR | KREC_BF_DKEY | KREC_BF_NO_AKEY)
#define AKEY_BF_VALID                (KREC_BF_EVT | KREC_BF_BTR)
#define VALUE_TYPE_BF                AKEY_BF_VALID

#define RECORD_BMAP_STR              "Record bitmap... "
#define BMAP_FMT                     " %#" PRIx8
#define UNEXP_BITS_SET_STR           "unexpected bits set"
#define EVT_AND_BTR_SET_STR          "both KREC_BF_EVT and KREC_BF_BTR set"

static int
akey_bmap_check(uint8_t bmap, enum record_type *child_type, struct checker *ck)
{
	uint8_t type = bmap & VALUE_TYPE_BF;

	D_ASSERT(child_type != NULL);

	CK_PRINTF(ck, RECORD_BMAP_STR);
	if ((bmap & ~AKEY_BF_VALID) != 0 || DAOS_FAIL_CHECK(DLCK_FAULT_AKEY_INV_RECORD_BITMAP)) {
		CK_APPENDFL_ERR(ck, UNEXP_BITS_SET_STR BMAP_FMT, bmap);
		return -DER_DF_INVAL;
	}
	/** both bits cannot be set at the same time; none of them set is ok. */
	if (bmap == (KREC_BF_EVT | KREC_BF_BTR) ||
	    DAOS_FAIL_CHECK(DLCK_FAULT_AKEY_WRONG_RECORD_TYPE)) {
		CK_APPENDFL_ERR(ck, EVT_AND_BTR_SET_STR BMAP_FMT, bmap);
		return -DER_DF_INVAL;
	}
	CK_APPENDL_OK(ck);

	switch (type) {
	case KREC_BF_EVT:
		*child_type = RT_EV;
		break;
	case KREC_BF_BTR:
		*child_type = RT_SV;
		break;
	case 0:
		*child_type = RT_NONE;
		break;
	default:
		/** Internal error; not a result of data corruption */
		D_ASSERTF(0, "Unexpected type value: %#" PRIx8 "\n", type);
		break;
	}

	return DER_SUCCESS;
}

static int
dkey_bmap_check(uint8_t bmap, enum record_type *child_type, struct checker *ck)
{
	uint8_t type = bmap & VALUE_TYPE_BF;

	D_ASSERT(child_type != NULL);

	CK_PRINTF(ck, RECORD_BMAP_STR);
	if ((bmap & KREC_BF_DKEY) == 0) {
		CK_APPENDFL_ERR(ck, "KREC_BF_DKEY bit not set" BMAP_FMT, bmap);
		return -DER_DF_INVAL;
	}

	if ((bmap & KREC_BF_NO_AKEY) == 0) {
		if ((bmap & ~DKEY_WITHOUT_NOAKEY_BF_VALID) != 0 ||
		    DAOS_FAIL_CHECK(DLCK_FAULT_DKEY_INV_RECORD_BITMAP)) {
			CK_APPENDFL_ERR(ck, UNEXP_BITS_SET_STR BMAP_FMT, bmap);
			return -DER_DF_INVAL;
		}

		switch (type) {
		case KREC_BF_BTR:
			*child_type = RT_AKEY;
			break;
		case 0:
			*child_type = RT_NONE;
			break;
		default:
			/** Internal error; not a result of data corruption */
			D_ASSERTF(0, "Unexpected type value: %#" PRIx8 "\n", type);
			break;
		}
	} else {
		if ((bmap & ~DKEY_WITH_NOAKEY_BF_VALID) != 0 ||
		    DAOS_FAIL_CHECK(DLCK_FAULT_DKEY_INV_RECORD_BITMAP)) {
			CK_APPENDFL_ERR(ck, UNEXP_BITS_SET_STR BMAP_FMT, bmap);
			return -DER_DF_INVAL;
		}
		/** exactly one value type bit must be set */
		if ((type != KREC_BF_EVT && type != KREC_BF_BTR) ||
		    DAOS_FAIL_CHECK(DLCK_FAULT_DKEY_WRONG_RECORD_TYPE)) {
			CK_APPENDFL_ERR(ck,
					"exactly one of KREC_BF_EVT or "
					"KREC_BF_BTR must be set" BMAP_FMT,
					bmap);
			return -DER_DF_INVAL;
		}

		switch (type) {
		case KREC_BF_EVT:
			*child_type = RT_EV;
			break;
		case KREC_BF_BTR:
			*child_type = RT_SV;
			break;
		default:
			/** Internal error; not a result of data corruption */
			D_ASSERTF(0, "Unexpected type value: %#" PRIx8 "\n", type);
			break;
		}
	}

	CK_APPENDL_OK(ck);

	return DER_SUCCESS;
}

static int (*key_bmap_check[RT_KEYS_NUM])(uint8_t, enum record_type *, struct checker *) = {
    [RT_DKEY] = dkey_bmap_check,
    [RT_AKEY] = akey_bmap_check,
};

#define CK_AKEY_TREE_STR "Akey tree"
#define CK_NO_CHILD_TREE_STR "No child tree"

static int
key_check(struct vos_krec_df *krec, enum record_type ktype, enum record_type *child_type,
	  struct bundle *bndl)
{
	struct vos_pool *pool    = vos_hdl2pool(bndl->poh);
	umem_off_t       rec_off = umem_ptr2off(&pool->vp_umm, krec);
	struct checker  *ck      = bndl->ck;
	int              rc;

	CK_PRINTF(ck, "Record (off=%#lx)... ", rec_off);
	if (krec == NULL) {
		CK_APPENDFL_ERR(ck, "Invalid: buffer is NULL\n");
		return -DER_IO_INVAL;
	}
	CK_APPENDL_OK(ck);

	rc = ilog_root_is_valid(&krec->kr_ilog, ck);
	if (rc != DER_SUCCESS) {
		return rc;
	}

	rc = key_bmap_check[ktype](krec->kr_bmap, child_type, ck);
	if (rc != DER_SUCCESS) {
		return rc;
	}

	/** TODO: The result of the existence check ought the get cross-referenced against the ILOG.
	 */
	switch (*child_type) {
	case RT_AKEY:
		CK_PRINTF(ck, CK_AKEY_TREE_STR "...\n");
		CK_INDENT(ck, rc = dbtree_check_inplace(&krec->kr_btr, &pool->vp_uma, NULL,
							VOS_BTR_AKEY, ck));
		CK_PRINTFL_RC(ck, rc, CK_AKEY_TREE_STR);
		break;
	case RT_SV:
	case RT_EV:
		break; /** TODO: Not implemented yet. */
	case RT_NONE:
		CK_PRINTF(ck, CK_NO_CHILD_TREE_STR "...\n");
		CK_INDENT(ck, rc = check_no_tree(krec, ck););
		CK_PRINTFL_RC(ck, rc, CK_NO_CHILD_TREE_STR);
		break;
	default:
		/** internal error; not a result of data corruption */
		D_ASSERTF(0, "Unexpected child type: %d\n", *child_type);
	}

	return rc;
}

/** Proxy faults as expected while checking a specific key type. */
const uint64_t key_exp_fail_locs[RT_KEYS_NUM][8] = {
    [RT_DKEY] = {DLCK_FAULT_DKEY_ILOG_MAGIC, DLCK_FAULT_AKEY_TREE_INV_CLASS,
		 DLCK_FAULT_AKEY_TREE_UNEXP_CLASS, DLCK_FAULT_AKEY_TREE_UNREG_CLASS,
		 DLCK_FAULT_AKEY_TREE_FEATURES, 0},
    [RT_AKEY] = {DLCK_FAULT_AKEY_ILOG_MAGIC, 0},
};

static void
akeys_process(struct vos_krec_df *krec, struct bundle *bndl);

#define DLCK_KEY_FMT "Check %s" CK_IDX_FMT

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
	enum record_type       child_type;

	D_ASSERT(value->iov_buf != NULL);
	D_ASSERT(value->iov_len == sizeof(struct vos_rec_bundle));

	rbund = value->iov_buf;

	CK_PRINTF(ck, DLCK_KEY_FMT "...\n", kt_str[ktype], bndl->key_idx[ktype]);
	checker_fi_entry(key_exp_fail_locs[ktype], &fi_reenable);
	CK_INDENT(ck, rc = key_check(rbund->rb_krec, ktype, &child_type, bndl));
	checker_fi_exit(fi_reenable);
	CK_PRINTFL_RC(ck, rc, DLCK_KEY_FMT, kt_str[ktype], bndl->key_idx[ktype]);
	/** key_check() is fully instrumented, so rc is already accounted for in the
	 * checker's status. */
	dlck_status_set(&bndl->xa->status, &ck->ck_status);

	++bndl->key_idx[ktype];
	if (rc != DER_SUCCESS) {
		return;
	}

	switch (child_type) {
	case RT_AKEY:
		akeys_process(rbund->rb_krec, bndl);
		break;
	case RT_SV:
	case RT_EV:
		// TODO: Not implemented yet.
		break;
	case RT_NONE:
	default:
		break;
	}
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

iterate_cb_t key_process_level[RT_KEYS_NUM] = {
    dkey_process,
    akey_process,
};

/**
 * Target thread (worker). Check keys belonging to a single parent.
 *
 * \param[in]	tree	Tree of the key to check.
 * \param[in]	ktype	Type of the key.
 * \param[in]	bndl	Bundle of arguments.
 */
static void
keys_process(struct btr_root *tree, enum record_type ktype, struct bundle *bndl)
{
	struct vos_pool      *pool = vos_hdl2pool(bndl->poh);
	daos_handle_t         toh;
	struct vos_rec_bundle rbund;
	d_iov_t               value;
	int                   rc;

	/** reset the key index for the parent */
	bndl->key_idx[ktype] = 0;

	rc = dbtree_open_inplace(tree, &pool->vp_uma, &toh);
	if (rc != 0) {
		dlck_status_set_rc(&bndl->xa->status, rc);
		return;
	}

	d_iov_set(&value, &rbund, sizeof(rbund));

	/** A NULL key IOV is required to prevent the fetch from reading the object for the key
	 * before DLCK validates it. */
	rc = iterate(toh, NULL, &value, key_process_level[ktype], bndl);

	(void)dbtree_close(toh);

	/** Just in case there is a problem with the iterator. Most of the issues are accounted for
	 * in the callback. */
	dlck_status_set_rc(&bndl->xa->status, rc);
}

/** Entry point for processing DKEYs. */
static void
dkeys_process(struct btr_root *tree, struct bundle *bndl)
{
	keys_process(tree, RT_DKEY, bndl);
}

/** Entry point for processing AKEYs. */
static void
akeys_process(struct vos_krec_df *krec, struct bundle *bndl)
{
	keys_process(&krec->kr_btr, RT_AKEY, bndl);
}

#define CK_DKEY_TREE_STR "Dkey tree"

static int
obj_check(struct vos_obj_df *obj, size_t iov_len, struct bundle *bndl)
{
	struct vos_pool *pool = vos_hdl2pool(bndl->poh);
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

	/** TODO: The result of the existence check ought the get cross-referenced against the ILOG.
	 */
	if (dbtree_exists(&obj->vo_tree)) {
		CK_PRINTF(ck, CK_DKEY_TREE_STR "...\n");
		CK_INDENT(ck, rc = dbtree_check_inplace(&obj->vo_tree, &pool->vp_uma, NULL,
							VOS_BTR_DKEY, ck));
		CK_PRINTFL_RC(ck, rc, CK_DKEY_TREE_STR);
	} else {
		CK_PRINTF(ck, "Child tree does not exist.\n");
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
	bool           fi_reenable;
	struct vos_obj_df *obj;
	struct checker *ck   = bndl->ck;
	int                rc   = DER_SUCCESS;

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

/**
 * Target thread (worker). Check objects of a single container.
 *
 * \param[in]	coh	Container open handle.
 * \param[in]	bndl	Bundle of arguments.
 */
static void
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

#define DLCK_CONT_FMT "Check container" CK_IDX_FMT

/**
 * Target thread (worker). Check a single container.
 *
 * \param[in]	key	Empty.
 * \param[in]	value	Value of the container.
 * \param[in]	bndl	Bundle of arguments.
 */
static void
cont_process(d_iov_t *key, d_iov_t *value, struct bundle *bndl)
{
	struct cont_df_args *args;
	unsigned char       *co_uuid;
	struct xstream_arg *xa      = bndl->xa;
	struct checker     *main_ck = &xa->ctrl->checker;
	struct checker      *ck      = bndl->ck;
	bool                fi_reenable;
	const uint64_t       exp_fail_locs[] = {DLCK_FAULT_CONT_DOES_NOT_EXIST, 0};
	daos_handle_t       coh;
	int                 rc;

	D_ASSERT(value->iov_buf != NULL);
	D_ASSERT(value->iov_len == sizeof(struct cont_df_args));

	args = value->iov_buf;

	/**
	 * Fetch of the VOS_BTR_CONT_TABLE tree does not set the key part, so the container's UUID
	 * has to be read from the value part. It makes the UUID check in the vos_cont_open_ex
	 * function looks a little silly.
	 */
	co_uuid = args->ca_cont_df->cd_id;

	CK_PRINTF(ck, DLCK_CONT_FMT "...\n\tuuid: " DF_UUIDF "\n", bndl->cont_idx,
		  DP_UUID(co_uuid));
	checker_fi_entry(exp_fail_locs, &fi_reenable);
	CK_INDENT(ck, rc = vos_cont_open_ex(bndl->poh, co_uuid, ck, &coh));
	checker_fi_exit(fi_reenable);
	CK_PRINTFL_RC(ck, rc, DLCK_CONT_FMT, bndl->cont_idx);
	CONT_REPORT_RESULT(main_ck, xa->xs->tgt_id, co_uuid, rc, ck->ck_status.warnings_num);
	/** vos_cont_open_ex() is fully instrumented, so rc is already accounted for in the
	 * checker's status if provided. */
	dlck_status_set(&xa->status, &ck->ck_status);
	if (rc == DER_SUCCESS) {
		objs_process(coh, bndl);
		(void)vos_cont_close(coh);
	}
	++bndl->cont_idx;
}

/**
 * Target thread (worker). Check all containers of a single pool.
 *
 * \param[in]	poh	Pool handle.
 * \param[in]	ck	Checker.
 */
static void
conts_process(struct xstream_arg *xa, daos_handle_t poh, struct checker *ck)
{
	struct vos_pool    *pool = vos_hdl2pool(poh);
	struct bundle       bndl = {.xa = xa, .ck = ck, .poh = poh};
	struct d_uuid       ukey = {0};
	struct cont_df_args args;
	d_iov_t             key;
	d_iov_t             value;
	int                 rc;

	d_iov_set(&key, &ukey, sizeof(struct d_uuid));
	d_iov_set(&value, &args, sizeof(struct cont_df_args));

	rc = iterate(pool->vp_cont_th, &key, &value, cont_process, &bndl);

	/** Just in case there is a problem with the iterator. Most of the issues are accounted for
	 * in the callback. */
	dlck_status_set_rc(&xa->status, rc);
}

/**
 * Target thread (worker). Check a single pool.
 *
 * \param[in]	xa	Target's arguments.
 * \param[in]	file	File to process.
 * \param[in]	ck	Checker.
 */
static void
pool_process(struct xstream_arg *xa, struct dlck_file *file, struct checker *ck)
{
	struct checker *main_ck = &xa->ctrl->checker;
	char           *path    = NULL;
	bool            fi_reenable;
	const uint64_t  exp_fail_locs[] = {DLCK_FAULT_POOL_NVME_HEALTH,
					   DLCK_FAULT_POOL_OPEN_BIO,
					   DLCK_FAULT_POOL_OPEN_UMEM,
					   DLCK_FAULT_POOL_OPEN_MAGIC,
					   DLCK_FAULT_POOL_OPEN_VERSION,
					   DLCK_FAULT_POOL_OPEN_UUID,
					   0};
	daos_handle_t   poh;
	int             rc;

	if (DAOS_FAIL_CHECK(DLCK_FAULT_POOL_PREALLOCATE)) { /** fault injection */
		rc = daos_errno2der(daos_fail_value_get());
	} else {
		rc = dlck_pool_file_preallocate(xa->ctrl->engine.storage_path, file->po_uuid,
						xa->xs->tgt_id);
	}
	CK_PRINTFL_RC(ck, rc, "VOS file allocation");
	if (rc != DER_SUCCESS) {
		dlck_status_set_rc(&xa->status, rc);
		goto report;
	}

	/** generate a VOS file path */
	if (DAOS_FAIL_CHECK(DLCK_FAULT_POOL_PATH_ALLOC)) { /** fault injection */
		rc = daos_errno2der(daos_fail_value_get());
	} else {
		rc = ds_mgmt_file(xa->ctrl->engine.storage_path, file->po_uuid, VOS_FILE,
				  &xa->xs->tgt_id, &path);
	}
	if (rc != DER_SUCCESS) {
		CK_PRINTFL_RC(ck, rc, "VOS file path allocation failed");
		dlck_status_set_rc(&xa->status, rc);
		goto report;
	}

	CK_PRINTF(ck, "Check pool...\n\tpath: %s\n\tuuid: " DF_UUIDF "\n", path,
		  DP_UUID(file->po_uuid));
	checker_fi_entry(exp_fail_locs, &fi_reenable);
	CK_INDENT(ck, rc = vos_pool_open_metrics(path, file->po_uuid, DLCK_POOL_OPEN_FLAGS, NULL,
						 ck, &poh));
	checker_fi_exit(fi_reenable);
	CK_PRINTFL_RC(ck, rc, "Check pool");
	POOL_REPORT_RESULT(main_ck, xa->xs->tgt_id, file->po_uuid, rc, ck->ck_status.warnings_num);
	/** vos_pool_open_metrics() is fully instrumented, so rc is already accounted for in the
	 * checker's status if provided. */
	dlck_status_set(&xa->status, &ck->ck_status);
	if (rc == DER_SUCCESS) {
		conts_process(xa, poh, ck);
		(void)vos_pool_close(poh);
	}
	if (path != NULL) {
		D_FREE(path);
	}
	return;

report:
	POOL_REPORT_RESULT(main_ck, xa->xs->tgt_id, file->po_uuid, rc, ck->ck_status.warnings_num);
}

/**
 * Target thread (worker).
 */
static void
exec_one(void *arg)
{
	struct xstream_arg *xa = arg;
	struct dlck_file   *file;
	struct checker     *main_ck = &xa->ctrl->checker;
	struct checker      ck;
	int                 rc;

	d_list_for_each_entry(file, &xa->ctrl->files.list, link) {
		/** do not process the given file if the target is not requested */
		if (dlck_bitmap_isclr32(file->targets_bitmap, xa->xs->tgt_id)) {
			continue;
		}

		/** initialize the logfile and its print utility */
		rc = dlck_checker_worker_init(&xa->ctrl->common.options, xa->ctrl->log_dir,
					      file->po_uuid, xa->xs->tgt_id, main_ck, &ck);
		if (rc != DER_SUCCESS) {
			/** There is no point continuing without a logfile. */
			dlck_status_set_rc(&xa->status, rc);
			break;
		}

		/** check the pool */
		pool_process(xa, file, &ck);
		/** Continue to the next pool regardless of the result. */

		/** close the logfile */
		dlck_checker_worker_fini(&ck);
	}
}

/**
 * The main thread spawns and waits for other threads to complete their tasks.
 */
int
dlck_cmd_check(struct dlck_control *ctrl)
{
	D_ASSERT(ctrl != NULL);

	struct checker        *ck               = &ctrl->checker;
	char                  *log_dir_template = NULL;
	struct dlck_engine    *engine           = NULL;
	struct checker_status *sts;
	int                    rc;

	/** generate the log directory path template */
	D_ASPRINTF(log_dir_template, "%s/dlck_check_XXXXXX", ctrl->common.log_dir);
	if (log_dir_template == NULL) {
		rc = -DER_NOMEM;
		CK_PRINTFL_RC(ck, rc, "Cannot allocate log directory path");
		return rc;
	}
	/** create a log directory */
	if (DAOS_FAIL_CHECK(DLCK_FAULT_CREATE_LOG_DIR)) { /** fault injection */
		ctrl->log_dir = NULL;
		errno         = daos_fail_value_get();
	} else {
		ctrl->log_dir = mkdtemp(log_dir_template);
	}
	if (ctrl->log_dir == NULL) {
		rc = daos_errno2der(errno);
		CK_PRINTFL_RC(ck, rc, "Cannot create log directory");
		goto err_free_template;
	}
	CK_PRINTF(ck, "Log directory: %s\n", ctrl->log_dir);

	CK_PRINTF(ck, "Start the engine... ");
	rc = dlck_engine_init(&ctrl->engine, &engine);
	if (rc != DER_SUCCESS) {
		CK_APPENDL_RC(ck, rc);
		goto err_free_template;
	}
	rc = dlck_engine_start(engine);
	CK_APPENDL_RC(ck, rc);
	if (rc != DER_SUCCESS) {
		goto err_engine_fini;
	}

	if (d_list_empty(&ctrl->files.list)) {
		/** no files specified means all files are requested */
		CK_PRINTF(ck, "Read the list of pools... ");
		rc = dlck_pool_list(&ctrl->files.list);
		CK_APPENDL_RC(ck, rc);
		if (rc != DER_SUCCESS) {
			goto err_engine_stop;
		}
		/** no files exist */
		if (d_list_empty(&ctrl->files.list)) {
			CK_PRINTF(ck, "No pools exist. Exiting...\n");
			goto err_engine_stop;
		}
	}

	CK_PRINTF(ck, "Create pools directories... ");
	rc = dlck_pool_mkdir_all(ctrl->engine.storage_path, &ctrl->files.list, ck);
	CK_APPENDL_RC(ck, rc);
	if (rc != DER_SUCCESS) {
		goto err_engine_stop;
	}

	/** allocate an array of return statuses for targets */
	D_ALLOC_ARRAY(sts, ctrl->engine.targets);
	if (sts == NULL) {
		rc = -DER_NOMEM;
		CK_PRINTFL_RC(ck, rc, "");
		goto err_engine_stop;
	}

	rc = dlck_engine_exec_all(engine, dlck_xstream_arg_alloc, ctrl, dlck_xstream_arg_free, sts,
				  exec_one, ck);
	if (rc != DER_SUCCESS) {
		goto err_free_sts;
	}

	CK_PRINTF(ck, "Stop the engine... ");
	rc = dlck_engine_stop(engine);
	if (rc == DER_SUCCESS) {
		rc = dlck_engine_fini(engine);
	}
	CK_APPENDL_RC(ck, rc);

	/** Ignore an error for now to print the collected results. */
	dlck_report_results(sts, ctrl->engine.targets, ck);
	D_FREE(sts);
	D_FREE(log_dir_template);

	/** Return the first encountered error. */
	return rc;

err_free_sts:
	D_FREE(sts);
err_engine_stop:
	if (dlck_engine_stop(engine) == DER_SUCCESS) {
		(void)dlck_engine_fini(engine);
	}
	goto err_free_template;
err_engine_fini:
	(void)dlck_engine_fini(engine);
err_free_template:
	D_FREE(log_dir_template);

	return rc;
}
