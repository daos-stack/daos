/**
 * (C) Copyright 2019-2024 Intel Corporation.
 * (C) Copyright 2025-2026 Hewlett Packard Enterprise Development LP
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
/**
 * This file is part of vos/tests/
 *
 * vos/tests/vts_dtx.c
 */
#define D_LOGFAC	DD_FAC(tests)

#include <daos/common.h>
#include <daos_srv/dtx_srv.h>
#include <daos_srv/vos_types.h>
#include "vts_io.h"
#include "vos_internal.h"

#define VTS_DTX_VER 3

static void
vts_init_dte(struct dtx_entry *dte)
{
	struct dtx_memberships	*mbs;
	size_t			 size;

	size = sizeof(struct dtx_memberships) + sizeof(struct dtx_daos_target);

	D_ALLOC(mbs, size);
	assert_non_null(mbs);

	mbs->dm_tgt_cnt = 1;
	mbs->dm_grp_cnt = 1;
	mbs->dm_data_size = sizeof(struct dtx_daos_target);
	mbs->dm_tgts[0].ddt_id = 1;

	/** Use unique API so new UUID is generated even on same thread */
	daos_dti_gen_unique(&dte->dte_xid);
	dte->dte_ver  = VTS_DTX_VER;
	dte->dte_refs = 1;
	dte->dte_mbs = mbs;
}

static int
vts_dtx_begin_int(const daos_unit_oid_t *oid, daos_handle_t coh, daos_epoch_t epoch,
		  uint64_t dkey_hash, uint32_t ver, bool dist, bool solo, struct dtx_handle **dthp)
{
	struct dtx_handle	*dth;
	int			 rc;

	D_ALLOC_PTR(dth);
	assert_non_null(dth);

	vts_init_dte(&dth->dth_dte);

	dth->dth_ver              = ver;
	dth->dth_dist             = dist ? 1 : 0;
	dth->dth_solo             = solo ? 1 : 0;
	dth->dth_coh              = coh;
	dth->dth_epoch            = epoch;
	dth->dth_leader_oid       = *oid;
	dth->dth_flags            = DTE_LEADER;
	dth->dth_modification_cnt = 1;
	dth->dth_op_seq           = 1;
	dth->dth_dkey_hash        = dkey_hash;

	D_INIT_LIST_HEAD(&dth->dth_share_cmt_list);
	D_INIT_LIST_HEAD(&dth->dth_share_abt_list);
	D_INIT_LIST_HEAD(&dth->dth_share_act_list);
	D_INIT_LIST_HEAD(&dth->dth_share_tbd_list);
	dth->dth_share_tbd_count = 0;
	dth->dth_shares_inited = 1;

	vos_set_dtx_resync_version(coh, VTS_DTX_VER, true);

	vos_dtx_rsrvd_init(dth);
	rc = vos_dtx_attach(dth, false, false);
	if (rc != 0) {
		vos_dtx_rsrvd_fini(dth);
		D_FREE(dth->dth_dte.dte_mbs);
		D_FREE(dth);
	}

	*dthp = dth;
	return rc;
}

int
vts_dtx_begin_ver(const daos_unit_oid_t *oid, daos_handle_t coh, daos_epoch_t epoch,
		  uint64_t dkey_hash, uint32_t ver, bool dist, struct dtx_handle **dthp)
{
	return vts_dtx_begin_int(oid, coh, epoch, dkey_hash, ver, dist, false, dthp);
}

void
vts_dtx_begin(const daos_unit_oid_t *oid, daos_handle_t coh, daos_epoch_t epoch, uint64_t dkey_hash,
	      struct dtx_handle **dthp)
{
	int rc;

	rc = vts_dtx_begin_ver(oid, coh, epoch, dkey_hash, VTS_DTX_VER, false, dthp);
	assert_rc_equal(rc, 0);
}

bool
vts_dtx_act_empty(daos_handle_t coh)
{
	return d_list_empty(&vos_hdl2cont(coh)->vc_dtx_act_list);
}

void
vts_dtx_end(struct dtx_handle *dth)
{
	struct dtx_share_peer	*dsp;

	if (dth->dth_shares_inited) {
		while ((dsp = d_list_pop_entry(&dth->dth_share_cmt_list,
					       struct dtx_share_peer,
					       dsp_link)) != NULL)
			dtx_dsp_free(dsp);

		while ((dsp = d_list_pop_entry(&dth->dth_share_abt_list,
					       struct dtx_share_peer,
					       dsp_link)) != NULL)
			dtx_dsp_free(dsp);

		while ((dsp = d_list_pop_entry(&dth->dth_share_act_list,
					       struct dtx_share_peer,
					       dsp_link)) != NULL)
			dtx_dsp_free(dsp);

		while ((dsp = d_list_pop_entry(&dth->dth_share_tbd_list,
					       struct dtx_share_peer,
					       dsp_link)) != NULL)
			dtx_dsp_free(dsp);

		dth->dth_share_tbd_count = 0;
	}

	vos_dtx_rsrvd_fini(dth);
	vos_dtx_detach(dth);
	D_FREE(dth->dth_dte.dte_mbs);
	D_FREE(dth);
}

static void
vts_dtx_prep_update(struct io_test_args *args,
		    d_iov_t *val_iov, d_iov_t *dkey_iov,
		    daos_key_t *dkey, char *dkey_buf,
		    daos_key_t *akey, char *akey_buf,
		    daos_iod_t *iod, d_sg_list_t *sgl, daos_recx_t *rex,
		    void *update_buf, int buf_size, int rec_size,
		    uint64_t *dkey_hash, uint64_t *epoch, bool ext)
{
	memset(iod, 0, sizeof(*iod));
	memset(sgl, 0, sizeof(*sgl));
	memset(rex, 0, sizeof(*rex));

	args->ta_flags = TF_ZERO_COPY;
	args->otype = DAOS_OT_MULTI_UINT64;

	*epoch = d_hlc_get();

	vts_key_gen(dkey_buf, args->dkey_size, true, args);
	set_iov(dkey, dkey_buf, is_daos_obj_type_set(args->otype, DAOS_OT_DKEY_UINT64));
	*dkey_hash = d_hash_murmur64((const unsigned char *)dkey_buf,
				      args->dkey_size, 5731);

	dts_buf_render(update_buf, buf_size);
	d_iov_set(val_iov, update_buf, buf_size);

	sgl->sg_iovs = val_iov;
	sgl->sg_nr = 1;

	d_iov_set(dkey_iov, dkey_buf, args->dkey_size);
	rex->rx_idx = hash_key(dkey_iov, is_daos_obj_type_set(args->otype, DAOS_OT_DKEY_UINT64));

	vts_key_gen(akey_buf, args->akey_size, false, args);
	set_iov(akey, akey_buf, is_daos_obj_type_set(args->otype, DAOS_OT_AKEY_UINT64));

	iod->iod_name = *akey;
	if (ext) {
		rex->rx_nr = buf_size / rec_size;
		iod->iod_type = DAOS_IOD_ARRAY;
		iod->iod_size = rec_size;
	} else {
		rex->rx_nr = 1;
		iod->iod_type = DAOS_IOD_SINGLE;
		iod->iod_size = buf_size;
	}
	iod->iod_recxs = rex;
	iod->iod_nr = 1;
}

static void
vts_dtx_commit_visibility(struct io_test_args *args, bool ext, bool punch_obj)
{
	struct dtx_handle		*dth = NULL;
	struct dtx_id			 xid;
	daos_iod_t			 iod = { 0 };
	d_sg_list_t			 sgl = { 0 };
	daos_recx_t			 rex = { 0 };
	daos_key_t			 dkey;
	daos_key_t			 akey;
	d_iov_t				 val_iov;
	d_iov_t				 dkey_iov;
	uint64_t			 epoch;
	uint64_t			 dkey_hash;
	char				 dkey_buf[UPDATE_DKEY_SIZE];
	char				 akey_buf[UPDATE_AKEY_SIZE];
	char				 update_buf[UPDATE_BUF_SIZE];
	char				 fetch_buf[UPDATE_BUF_SIZE];
	int				 rc;

	vts_dtx_prep_update(args, &val_iov, &dkey_iov, &dkey, dkey_buf,
			    &akey, akey_buf, &iod, &sgl, &rex, update_buf,
			    UPDATE_BUF_SIZE, UPDATE_REC_SIZE, &dkey_hash,
			    &epoch, ext);

	/* Assume I am the leader. */
	vts_dtx_begin(&args->oid, args->ctx.tc_co_hdl, epoch, dkey_hash, &dth);

	rc = io_test_obj_update(args, epoch, 0, &dkey, &iod, &sgl, dth, true);
	assert_rc_equal(rc, 0);

	xid = dth->dth_xid;

	/* The update DTX is 'prepared'. */
	vts_dtx_end(dth);

	memset(fetch_buf, 0, UPDATE_BUF_SIZE);
	d_iov_set(&val_iov, fetch_buf, UPDATE_BUF_SIZE);
	iod.iod_size = DAOS_REC_ANY;

	rc = io_test_obj_fetch(args, epoch, 0, &dkey, &iod, &sgl, true);
	assert_rc_equal(rc, 0);

	/* Data record with update DTX is invisible before commit. */
	assert_memory_not_equal(update_buf, fetch_buf, UPDATE_BUF_SIZE);

	/* Commit the update DTX. */
	rc = vos_dtx_commit(args->ctx.tc_co_hdl, &xid, 1, false, NULL);
	assert_rc_equal(rc, 1);

	memset(fetch_buf, 0, UPDATE_BUF_SIZE);
	d_iov_set(&val_iov, fetch_buf, UPDATE_BUF_SIZE);
	iod.iod_size = DAOS_REC_ANY;

	/* Fetch again. */
	rc = io_test_obj_fetch(args, epoch, 0, &dkey, &iod, &sgl, true);
	assert_rc_equal(rc, 0);

	/* Data record with update DTX is readable after commit. */
	assert_memory_equal(update_buf, fetch_buf, UPDATE_BUF_SIZE);

	/* Generate the punch DTX. */
	vts_dtx_begin(&args->oid, args->ctx.tc_co_hdl, ++epoch, dkey_hash,
		      &dth);

	if (punch_obj)
		rc = vos_obj_punch(args->ctx.tc_co_hdl, args->oid, epoch,
				   1, 0, NULL, 0, NULL, dth);
	else
		rc = vos_obj_punch(args->ctx.tc_co_hdl, args->oid, epoch,
				   1, 0, &dkey, 1, &akey, dth);
	assert_rc_equal(rc, 0);

	xid = dth->dth_xid;

	/* The punch DTX is 'prepared'. */
	vts_dtx_end(dth);

	memset(fetch_buf, 0, UPDATE_BUF_SIZE);
	d_iov_set(&val_iov, fetch_buf, UPDATE_BUF_SIZE);
	iod.iod_size = DAOS_REC_ANY;

	rc = io_test_obj_fetch(args, ++epoch, 0, &dkey, &iod, &sgl, true);
	/* Punch is not yet visible */
	assert_rc_equal(rc, 0);

	assert_memory_equal(update_buf, fetch_buf, UPDATE_BUF_SIZE);

	/* Commit the punch DTX. */
	rc = vos_dtx_commit(args->ctx.tc_co_hdl, &xid, 1, false, NULL);
	assert_rc_equal(rc, 1);

	memset(fetch_buf, 0, UPDATE_BUF_SIZE);
	d_iov_set(&val_iov, fetch_buf, UPDATE_BUF_SIZE);
	iod.iod_size = DAOS_REC_ANY;

	/* Fetch again. */
	rc = io_test_obj_fetch(args, ++epoch, 0, &dkey, &iod, &sgl, true);
	assert_rc_equal(rc, 0);

	/* Data record with punch DTX is invisible after commit. */
	assert_memory_not_equal(update_buf, fetch_buf, UPDATE_BUF_SIZE);
}

/* DTX commit and related data record visibility (single value, punch key) */
static void
dtx_6(void **state)
{
	vts_dtx_commit_visibility(*state, false, false);
}

/* DTX commit and related data record visibility (extent value, punch key) */
static void
dtx_7(void **state)
{
	vts_dtx_commit_visibility(*state, true, false);
}

/* DTX commit and related data record visibility (single value, punch obj) */
static void
dtx_8(void **state)
{
	vts_dtx_commit_visibility(*state, false, true);
}

/* DTX commit and related data record visibility (extent value, punch obj) */
static void
dtx_9(void **state)
{
	vts_dtx_commit_visibility(*state, true, true);
}

static void
vts_dtx_abort_visibility(struct io_test_args *args, bool ext, bool punch_obj)
{
	struct dtx_handle		*dth = NULL;
	struct dtx_id			 xid;
	daos_iod_t			 iod = { 0 };
	d_sg_list_t			 sgl = { 0 };
	daos_recx_t			 rex = { 0 };
	daos_key_t			 dkey;
	daos_key_t			 akey;
	d_iov_t				 val_iov;
	d_iov_t				 dkey_iov;
	uint64_t			 epoch;
	uint64_t			 dkey_hash;
	uint32_t                         recovery_version = VTS_DTX_VER + 1;
	char				 dkey_buf[UPDATE_DKEY_SIZE];
	char				 akey_buf[UPDATE_AKEY_SIZE];
	char				 update_buf1[UPDATE_BUF_SIZE];
	char				 update_buf2[UPDATE_BUF_SIZE];
	char				 fetch_buf[UPDATE_BUF_SIZE];
	int				 rc;

	vts_dtx_prep_update(args, &val_iov, &dkey_iov, &dkey, dkey_buf,
			    &akey, akey_buf, &iod, &sgl, &rex, update_buf1,
			    UPDATE_BUF_SIZE, UPDATE_REC_SIZE, &dkey_hash,
			    &epoch, ext);

	/* initial update. */
	rc = io_test_obj_update(args, epoch, 0, &dkey, &iod, &sgl, dth, true);
	assert_rc_equal(rc, 0);

	dts_buf_render(update_buf2, UPDATE_BUF_SIZE);
	d_iov_set(&val_iov, update_buf2, UPDATE_BUF_SIZE);

	/* Assume I am the leader. */
	vts_dtx_begin(&args->oid, args->ctx.tc_co_hdl, ++epoch, dkey_hash,
		      &dth);

	rc = io_test_obj_update(args, epoch, 0, &dkey, &iod, &sgl, dth, true);
	assert_rc_equal(rc, 0);

	xid = dth->dth_xid;

	rc = vos_dtx_check(args->ctx.tc_co_hdl, &xid, NULL, &recovery_version, NULL,
			   DCI_RESYNC_FOLLOWER);
	assert_rc_equal(rc, -DER_INPROGRESS);

	/* The update DTX is 'prepared'. */
	vts_dtx_end(dth);

	/* Abort with old epoch should fail. */
	rc = vos_dtx_abort(args->ctx.tc_co_hdl, &xid, epoch - 1, VTS_DTX_VER);
	assert_rc_equal(rc, -DER_NONEXIST);

	/* Abort with old version should fail. */
	rc = vos_dtx_abort(args->ctx.tc_co_hdl, &xid, epoch, VTS_DTX_VER - 1);
	assert_rc_equal(rc, -DER_NONEXIST);

	/* An older check must not lower the recovery fence installed while the DTX was busy. */
	recovery_version = VTS_DTX_VER;

	rc = vos_dtx_check(args->ctx.tc_co_hdl, &xid, NULL, &recovery_version, NULL,
			   DCI_RESYNC_FOLLOWER);
	assert_int_equal(rc, DTX_ST_PREPARED);
	rc = vos_dtx_abort(args->ctx.tc_co_hdl, &xid, epoch, VTS_DTX_VER);
	assert_rc_equal(rc, -DER_NO_PERM);

	/* Aborted the update DTX. */
	rc = vos_dtx_abort(args->ctx.tc_co_hdl, &xid, epoch, VTS_DTX_VER + 1);
	assert_rc_equal(rc, 0);

	memset(fetch_buf, 0, UPDATE_BUF_SIZE);
	d_iov_set(&val_iov, fetch_buf, UPDATE_BUF_SIZE);
	iod.iod_size = DAOS_REC_ANY;

	rc = io_test_obj_fetch(args, epoch, 0, &dkey, &iod, &sgl, true);
	assert_rc_equal(rc, 0);

	assert_memory_not_equal(update_buf2, fetch_buf, UPDATE_BUF_SIZE);
	/* The fetched result is the data written via the initial update. */
	assert_memory_equal(update_buf1, fetch_buf, UPDATE_BUF_SIZE);

	/* Generate the punch DTX. */
	vts_dtx_begin(&args->oid, args->ctx.tc_co_hdl, ++epoch, dkey_hash,
		      &dth);

	if (punch_obj)
		rc = vos_obj_punch(args->ctx.tc_co_hdl, args->oid, epoch,
				   1, 0, NULL, 0, NULL, dth);
	else
		rc = vos_obj_punch(args->ctx.tc_co_hdl, args->oid, epoch,
				   1, 0, &dkey, 1, &akey, dth);
	assert_rc_equal(rc, 0);

	xid = dth->dth_xid;

	/* The punch DTX is 'prepared'. */
	vts_dtx_end(dth);

	/* Aborted the punch DTX. */
	rc = vos_dtx_abort(args->ctx.tc_co_hdl, &xid, epoch, VTS_DTX_VER);
	assert_rc_equal(rc, 0);

	memset(fetch_buf, 0, UPDATE_BUF_SIZE);
	d_iov_set(&val_iov, fetch_buf, UPDATE_BUF_SIZE);
	iod.iod_size = DAOS_REC_ANY;

	rc = io_test_obj_fetch(args, ++epoch, 0, &dkey, &iod, &sgl, true);
	assert_rc_equal(rc, 0);

	/* The fetched result is the data written via the initial update. */
	assert_memory_equal(update_buf1, fetch_buf, UPDATE_BUF_SIZE);
}

/* DTX abort and related data record visibility (single value, punch key) */
static void
dtx_10(void **state)
{
	vts_dtx_abort_visibility(*state, false, false);
}

/* DTX abort and related data record visibility (extent value, punch key) */
static void
dtx_11(void **state)
{
	vts_dtx_abort_visibility(*state, true, false);
}

/* DTX abort and related data record visibility (single value, punch obj) */
static void
dtx_12(void **state)
{
	vts_dtx_abort_visibility(*state, false, true);
}

/* DTX abort and related data record visibility (extent value, punch obj) */
static void
dtx_13(void **state)
{
	vts_dtx_abort_visibility(*state, true, true);
}

/* DTX ops against committed DTX */
static void
dtx_14(void **state)
{
	struct io_test_args		*args = *state;
	struct dtx_handle		*dth = NULL;
	struct dtx_id			 xid;
	daos_iod_t			 iod = { 0 };
	d_sg_list_t			 sgl = { 0 };
	daos_recx_t			 rex = { 0 };
	daos_key_t			 dkey;
	daos_key_t			 akey;
	d_iov_t				 val_iov;
	d_iov_t				 dkey_iov;
	uint64_t			 epoch;
	uint64_t			 dkey_hash;
	char				 dkey_buf[UPDATE_DKEY_SIZE];
	char				 akey_buf[UPDATE_AKEY_SIZE];
	char				 update_buf[UPDATE_BUF_SIZE];
	char				 fetch_buf[UPDATE_BUF_SIZE];
	int				 rc;

	vts_dtx_prep_update(args, &val_iov, &dkey_iov, &dkey, dkey_buf,
			    &akey, akey_buf, &iod, &sgl, &rex, update_buf,
			    UPDATE_BUF_SIZE, UPDATE_REC_SIZE, &dkey_hash,
			    &epoch, false);

	/* Assume I am the leader. */
	vts_dtx_begin(&args->oid, args->ctx.tc_co_hdl, epoch, dkey_hash, &dth);

	rc = io_test_obj_update(args, epoch, 0, &dkey, &iod, &sgl, dth, true);
	assert_rc_equal(rc, 0);

	xid = dth->dth_xid;

	/* The DTX is 'prepared'. */
	vts_dtx_end(dth);

	/* Commit the DTX. */
	rc = vos_dtx_commit(args->ctx.tc_co_hdl, &xid, 1, false, NULL);
	assert_rc_equal(rc, 1);

	/* Double commit the DTX is harmless. */
	rc = vos_dtx_commit(args->ctx.tc_co_hdl, &xid, 1, false, NULL);
	assert(rc >= 0);

	memset(fetch_buf, 0, UPDATE_BUF_SIZE);
	d_iov_set(&val_iov, fetch_buf, UPDATE_BUF_SIZE);
	iod.iod_size = DAOS_REC_ANY;

	rc = io_test_obj_fetch(args, epoch, 0, &dkey, &iod, &sgl, true);
	assert_rc_equal(rc, 0);

	/* Data record is not affected by double commit. */
	assert_memory_equal(update_buf, fetch_buf, UPDATE_BUF_SIZE);

	/* Committed DTX cannot be aborted. */
	rc = vos_dtx_abort(args->ctx.tc_co_hdl, &xid, epoch, VTS_DTX_VER);
	assert_int_not_equal(rc, 0);

	memset(fetch_buf, 0, UPDATE_BUF_SIZE);
	d_iov_set(&val_iov, fetch_buf, UPDATE_BUF_SIZE);
	iod.iod_size = DAOS_REC_ANY;

	rc = io_test_obj_fetch(args, epoch, 0, &dkey, &iod, &sgl, true);
	assert_rc_equal(rc, 0);

	/* Data record is not affected by failed abort. */
	assert_memory_equal(update_buf, fetch_buf, UPDATE_BUF_SIZE);
}

/* DTX ops against aborted DTX */
static void
dtx_15(void **state)
{
	struct io_test_args		*args = *state;
	struct dtx_handle		*dth = NULL;
	struct dtx_id			 xid;
	daos_iod_t			 iod = { 0 };
	d_sg_list_t			 sgl = { 0 };
	daos_recx_t			 rex = { 0 };
	daos_key_t			 dkey;
	daos_key_t			 akey;
	d_iov_t				 val_iov;
	d_iov_t				 dkey_iov;
	uint64_t			 epoch;
	uint64_t			 dkey_hash;
	char				 dkey_buf[UPDATE_DKEY_SIZE];
	char				 akey_buf[UPDATE_AKEY_SIZE];
	char				 update_buf1[UPDATE_BUF_SIZE];
	char				 update_buf2[UPDATE_BUF_SIZE];
	char				 fetch_buf[UPDATE_BUF_SIZE];
	int				 rc;

	vts_dtx_prep_update(args, &val_iov, &dkey_iov, &dkey, dkey_buf,
			    &akey, akey_buf, &iod, &sgl, &rex, update_buf1,
			    UPDATE_BUF_SIZE, UPDATE_REC_SIZE, &dkey_hash,
			    &epoch, false);

	/* initial update. */
	rc = io_test_obj_update(args, epoch, 0, &dkey, &iod, &sgl, dth, true);
	assert_rc_equal(rc, 0);

	dts_buf_render(update_buf2, UPDATE_BUF_SIZE);
	d_iov_set(&val_iov, update_buf2, UPDATE_BUF_SIZE);

	/* Assume I am the leader. */
	vts_dtx_begin(&args->oid, args->ctx.tc_co_hdl, ++epoch, dkey_hash,
		      &dth);

	rc = io_test_obj_update(args, epoch, 0, &dkey, &iod, &sgl, dth, true);
	assert_rc_equal(rc, 0);

	xid = dth->dth_xid;

	/* The update DTX is 'prepared'. */
	vts_dtx_end(dth);

	/* Aborted the update DTX. */
	rc = vos_dtx_abort(args->ctx.tc_co_hdl, &xid, epoch, VTS_DTX_VER);
	assert_rc_equal(rc, 0);

	/* Double aborted the DTX is harmless. */
	rc = vos_dtx_abort(args->ctx.tc_co_hdl, &xid, epoch, VTS_DTX_VER);
	assert_int_not_equal(rc, 0);

	memset(fetch_buf, 0, UPDATE_BUF_SIZE);
	d_iov_set(&val_iov, fetch_buf, UPDATE_BUF_SIZE);
	iod.iod_size = DAOS_REC_ANY;

	rc = io_test_obj_fetch(args, epoch, 0, &dkey, &iod, &sgl, true);
	assert_rc_equal(rc, 0);

	assert_memory_not_equal(update_buf2, fetch_buf, UPDATE_BUF_SIZE);
	/* The fetched result is the data written via the initial update. */
	assert_memory_equal(update_buf1, fetch_buf, UPDATE_BUF_SIZE);

	/* Aborted DTX cannot be committed. */
	rc = vos_dtx_commit(args->ctx.tc_co_hdl, &xid, 1, false, NULL);
	assert(rc >= 0);

	memset(fetch_buf, 0, UPDATE_BUF_SIZE);
	d_iov_set(&val_iov, fetch_buf, UPDATE_BUF_SIZE);
	iod.iod_size = DAOS_REC_ANY;

	rc = io_test_obj_fetch(args, epoch, 0, &dkey, &iod, &sgl, true);
	assert_rc_equal(rc, 0);

	assert_memory_not_equal(update_buf2, fetch_buf, UPDATE_BUF_SIZE);
	/* The fetched result is the data written via the initial update. */
	assert_memory_equal(update_buf1, fetch_buf, UPDATE_BUF_SIZE);
}

/* DTX in CoS cache makes related data record as readable */
static void
dtx_16(void **state)
{
	struct io_test_args		*args = *state;
	struct dtx_handle		*dth = NULL;
	daos_iod_t			 iod = { 0 };
	d_sg_list_t			 sgl = { 0 };
	daos_recx_t			 rex = { 0 };
	daos_handle_t			 ioh;
	daos_key_t			 dkey;
	daos_key_t			 akey;
	d_iov_t				 val_iov;
	d_iov_t				 dkey_iov;
	uint64_t			 epoch;
	uint64_t			 dkey_hash;
	char				 dkey_buf[UPDATE_DKEY_SIZE];
	char				 akey_buf[UPDATE_AKEY_SIZE];
	char				 update_buf[UPDATE_BUF_SIZE];
	char				 fetch_buf[UPDATE_BUF_SIZE];
	int				 rc;

	FAULT_INJECTION_REQUIRED();

	vts_dtx_prep_update(args, &val_iov, &dkey_iov, &dkey, dkey_buf,
			    &akey, akey_buf, &iod, &sgl, &rex, update_buf,
			    UPDATE_BUF_SIZE, UPDATE_REC_SIZE, &dkey_hash,
			    &epoch, false);

	vts_dtx_begin(&args->oid, args->ctx.tc_co_hdl, epoch, dkey_hash, &dth);

	rc = io_test_obj_update(args, epoch, 0, &dkey, &iod, &sgl, dth, true);
	assert_rc_equal(rc, 0);

	daos_fail_loc_set(DAOS_VOS_NON_LEADER | DAOS_FAIL_ALWAYS);

	memset(fetch_buf, 0, UPDATE_BUF_SIZE);
	d_iov_set(&val_iov, fetch_buf, UPDATE_BUF_SIZE);
	iod.iod_size = DAOS_REC_ANY;

	rc = vos_fetch_begin(args->ctx.tc_co_hdl, args->oid, epoch,
			     &dkey_iov, 1, &iod, 0, NULL, &ioh, NULL);
	/* The former DTX is not committed, so need to retry with leader. */
	assert_rc_equal(rc, -DER_INPROGRESS);

	daos_fail_loc_reset();

	rc = io_test_obj_fetch(args, epoch, 0, &dkey, &iod, &sgl, true);
	assert_rc_equal(rc, 0);

	/* Former DTX is not committed, so nothing can be fetched. */
	assert_memory_not_equal(update_buf, fetch_buf, UPDATE_BUF_SIZE);

	/* Mark the DTX as committable. */
	vos_dtx_mark_committable(dth);

	/* Fetch again. */
	rc = io_test_obj_fetch(args, epoch, 0, &dkey, &iod, &sgl, true);
	assert_rc_equal(rc, 0);

	/* The DTX in CoS cache will make related data record as readable. */
	assert_memory_equal(update_buf, fetch_buf, UPDATE_BUF_SIZE);

	/* Commit the DTX. */
	rc = vos_dtx_commit(args->ctx.tc_co_hdl, &dth->dth_xid, 1, false, NULL);
	assert_rc_equal(rc, 1);

	vts_dtx_end(dth);
}

struct vts_dtx_iter_data {
	void	**dkeys;
	bool	 *found;
	int	  count;
};

static int
vts_dtx_iter_cb(daos_handle_t ih, vos_iter_entry_t *entry, vos_iter_type_t type,
		vos_iter_param_t *param, void *cb_arg, unsigned int *acts)
{
	struct vts_dtx_iter_data	*vdid = cb_arg;
	int				 rc = -DER_INVAL;
	int				 i;

	D_ASSERT(type == VOS_ITER_DKEY);

	assert_true(entry->ie_key.iov_buf != NULL);
	assert_true(entry->ie_key.iov_len > 0);

	for (i = 0; i < vdid->count; i++) {
		if (memcmp(entry->ie_key.iov_buf, vdid->dkeys[i],
			   entry->ie_key.iov_len) == 0) {
			assert_true(!vdid->found[i]);

			vdid->found[i] = true;
			rc = 0;
			break;
		}
	}

	assert_true(i < vdid->count);
	return rc;
}

/* list dkey with DTX */
static void
dtx_17(void **state)
{
	struct io_test_args		*args = *state;
	struct dtx_id			 xid[10];
	daos_iod_t			 iod = { 0 };
	d_sg_list_t			 sgl = { 0 };
	daos_recx_t			 rex = { 0 };
	daos_key_t			 dkey;
	daos_key_t			 akey;
	d_iov_t				 val_iov;
	uint64_t			 epoch[10];
	char				*dkey_buf[10];
	char				 akey_buf[UPDATE_AKEY_SIZE];
	char				 update_buf[UPDATE_BUF_SIZE];
	vos_iter_param_t		 param = { 0 };
	struct vos_iter_anchors		 anchors = { 0 };
	struct vts_dtx_iter_data	 vdid = { 0 };
	bool				 found[10];
	int				 rc;
	int				 i;

	/* Assume I am the leader. */
	for (i = 0; i < 10; i++) {
		struct dtx_handle		*dth = NULL;
		d_iov_t				 dkey_iov;
		uint64_t			 dkey_hash;

		dkey_buf[i] = malloc(UPDATE_DKEY_SIZE);
		assert_true(dkey_buf[i] != NULL);

		vts_dtx_prep_update(args, &val_iov, &dkey_iov, &dkey,
				    dkey_buf[i], &akey, akey_buf, &iod, &sgl,
				    &rex, update_buf, UPDATE_BUF_SIZE,
				    UPDATE_REC_SIZE, &dkey_hash, &epoch[i],
				    false);

		vts_dtx_begin(&args->oid, args->ctx.tc_co_hdl, epoch[i],
			      dkey_hash, &dth);

		rc = io_test_obj_update(args, epoch[i], 0, &dkey, &iod, &sgl,
					dth, true);
		assert_rc_equal(rc, 0);

		xid[i] = dth->dth_xid;

		vts_dtx_end(dth);
	}

	/* Commit the first 4 DTXs. */
	rc = vos_dtx_commit(args->ctx.tc_co_hdl, xid, 4, false, NULL);
	assert_rc_equal(rc, 4);

	param.ip_hdl = args->ctx.tc_co_hdl;
	param.ip_ih = DAOS_HDL_INVAL;
	param.ip_oid = args->oid;
	param.ip_epr.epr_lo = epoch[0];
	param.ip_epr.epr_hi = epoch[9];
	param.ip_epc_expr = VOS_IT_EPC_RE;

	for (i = 0; i < 10; i++)
		found[i] = false;

	vdid.dkeys = (void **)dkey_buf;
	vdid.found = found;
	vdid.count = 4;

	rc = vos_iterate(&param, VOS_ITER_DKEY, false, &anchors,
			 vts_dtx_iter_cb, NULL, &vdid, NULL);
	assert_rc_equal(rc, 0);

	for (i = 0; i < 4; i++) {
		assert_true(found[i]);
		found[i] = false;
	}

	/* Commit the others. */
	rc = vos_dtx_commit(args->ctx.tc_co_hdl, &xid[4], 6, false, NULL);
	assert_rc_equal(rc, 6);

	memset(&anchors, 0, sizeof(anchors));
	vdid.count = 10;

	rc = vos_iterate(&param, VOS_ITER_DKEY, false, &anchors,
			 vts_dtx_iter_cb, NULL, &vdid, NULL);
	assert_rc_equal(rc, 0);

	for (i = 0; i < 10; i++) {
		assert_true(found[i]);
		free(dkey_buf[i]);
	}
}

/* DTX aggregation */
static void
dtx_18(void **state)
{
	struct io_test_args *args = *state;
	struct dtx_id        xid[10];
	daos_iod_t           iod = {0};
	d_sg_list_t          sgl = {0};
	daos_recx_t          rex = {0};
	daos_key_t           dkey;
	daos_key_t           akey;
	d_iov_t              val_iov;
	uint64_t             epoch;
	uint64_t             cnt;
	char                 dkey_buf[UPDATE_DKEY_SIZE];
	char                 akey_buf[UPDATE_AKEY_SIZE];
	char                 update_buf[UPDATE_BUF_SIZE];
	char                 fetch_buf[UPDATE_BUF_SIZE];
	int                  rc;
	int                  i;

	/* Assume I am the leader. */
	for (i = 0; i < 10; i++) {
		struct dtx_handle		*dth = NULL;
		d_iov_t				 dkey_iov;
		uint64_t			 dkey_hash;

		vts_dtx_prep_update(args, &val_iov, &dkey_iov, &dkey,
				    dkey_buf, &akey, akey_buf, &iod, &sgl,
				    &rex, update_buf, UPDATE_BUF_SIZE,
				    UPDATE_REC_SIZE, &dkey_hash, &epoch, false);

		vts_dtx_begin(&args->oid, args->ctx.tc_co_hdl, epoch, dkey_hash,
			      &dth);

		rc = io_test_obj_update(args, epoch, 0, &dkey, &iod, &sgl,
					dth, true);
		assert_rc_equal(rc, 0);

		xid[i] = dth->dth_xid;

		vts_dtx_end(dth);
	}

	/* Commit all DTXs. */
	rc = vos_dtx_commit(args->ctx.tc_co_hdl, xid, 10, false, NULL);
	assert_rc_equal(rc, 10);

	for (i = 0; i < 10; i++) {
		rc = vos_dtx_check(args->ctx.tc_co_hdl, &xid[i], NULL, NULL, NULL, DCI_DEFAULT);
		assert_int_equal(rc, DTX_ST_COMMITTED);
	}

	sleep(3);

	rc = vos_dtx_get_cmt_stat(args->ctx.tc_co_hdl, &cnt, NULL);
	assert_rc_equal(rc, 0);
	assert_int_equal(cnt, 10);

	/* Aggregate the DTXs. */
	rc = vos_dtx_aggregate(args->ctx.tc_co_hdl, NULL);
	assert_rc_equal(rc, 0);

	rc = vos_dtx_get_cmt_stat(args->ctx.tc_co_hdl, &cnt, NULL);
	assert_rc_equal(rc, 0);
	assert_int_equal(cnt, 0);

	for (i = 0; i < 10; i++) {
		rc = vos_dtx_check(args->ctx.tc_co_hdl, &xid[i], NULL, NULL, NULL, DCI_DEFAULT);
		assert_rc_equal(rc, -DER_NONEXIST);
	}

	memset(fetch_buf, 0, UPDATE_BUF_SIZE);
	d_iov_set(&val_iov, fetch_buf, UPDATE_BUF_SIZE);
	iod.iod_size = DAOS_REC_ANY;

	rc = io_test_obj_fetch(args, epoch, 0, &dkey, &iod, &sgl, true);
	assert_rc_equal(rc, 0);

	/* Related data record is still readable after DTX aggregation. */
	assert_memory_equal(update_buf, fetch_buf, UPDATE_BUF_SIZE);
}

/*
 * The DTX is aborted by race when its sponsor is committing the local TX for DTX prepare.
 * The former prepared DTX is piggybacked via the CoS list to be committed in the same local TX.
 */
static void
vts_dtx_delay_abort(struct io_test_args *args, bool fail_tx)
{
	struct dtx_handle *dth = NULL;
	struct dtx_id      cos_xid;
	struct dtx_id      xid;
	daos_iod_t         iod = {0};
	d_sg_list_t        sgl = {0};
	daos_recx_t        rex = {0};
	daos_key_t         dkey;
	daos_key_t         akey;
	d_iov_t            val_iov;
	d_iov_t            dkey_iov;
	uint64_t           epoch;
	uint64_t           dkey_hash;
	char               dkey_buf[UPDATE_DKEY_SIZE];
	char               akey_buf[UPDATE_AKEY_SIZE];
	char               update_buf1[UPDATE_BUF_SIZE];
	char               update_buf2[UPDATE_BUF_SIZE];
	char               fetch_buf[UPDATE_BUF_SIZE];
	int                rc;

	vts_dtx_prep_update(args, &val_iov, &dkey_iov, &dkey, dkey_buf, &akey, akey_buf, &iod, &sgl,
			    &rex, update_buf1, UPDATE_BUF_SIZE, UPDATE_REC_SIZE, &dkey_hash, &epoch,
			    false);

	vts_dtx_begin(&args->oid, args->ctx.tc_co_hdl, epoch, dkey_hash, &dth);

	rc = io_test_obj_update(args, epoch, 0, &dkey, &iod, &sgl, dth, true);
	assert_rc_equal(rc, 0);

	cos_xid = dth->dth_xid;

	/* The 1st DTX is 'prepared'. */
	vts_dtx_end(dth);

	dts_buf_render(update_buf2, UPDATE_BUF_SIZE);
	d_iov_set(&val_iov, update_buf2, UPDATE_BUF_SIZE);

	vts_dtx_begin(&args->oid, args->ctx.tc_co_hdl, ++epoch, dkey_hash, &dth);

	xid                    = dth->dth_xid;
	dth->dth_dti_cos       = &cos_xid;
	dth->dth_dti_cos_count = 1;

	daos_fail_value_set(fail_tx ? 1 : 0);
	daos_fail_loc_set(DAOS_DTX_DELAY_ABORT | DAOS_FAIL_ONCE);
	rc = io_test_obj_update(args, epoch, 0, &dkey, &iod, &sgl, dth, false);
	daos_fail_loc_reset();
	daos_fail_value_set(0);

	if (fail_tx) {
		/* Nothing to be aborted, the CoS DTX commit is rolled back with the local TX. */
		assert_rc_equal(rc, -DER_IO);
		assert_int_equal(dth->dth_delay_aborted, 0);
		assert_int_equal(dth->dth_cos_done, 0);
	} else {
		/* The 2nd DTX is aborted, but the CoS DTX has been committed. */
		assert_rc_equal(rc, -DER_INPROGRESS);
		assert_int_equal(dth->dth_delay_aborted, 1);
		assert_int_equal(dth->dth_aborted, 1);
		assert_int_equal(dth->dth_cos_done, 1);
		assert_null(dth->dth_ent);
	}

	vts_dtx_end(dth);

	rc = vos_dtx_check(args->ctx.tc_co_hdl, &xid, NULL, NULL, NULL, DCI_DEFAULT);
	assert_rc_equal(rc, -DER_NONEXIST);

	rc = vos_dtx_check(args->ctx.tc_co_hdl, &cos_xid, NULL, NULL, NULL, DCI_DEFAULT);
	assert_int_equal(rc, fail_tx ? DTX_ST_PREPARED : DTX_ST_COMMITTED);

	/* The leader may commit the CoS DTX again. */
	rc = vos_dtx_commit(args->ctx.tc_co_hdl, &cos_xid, 1, false, NULL);
	assert_rc_equal(rc, fail_tx ? 1 : 0);

	memset(fetch_buf, 0, UPDATE_BUF_SIZE);
	d_iov_set(&val_iov, fetch_buf, UPDATE_BUF_SIZE);
	iod.iod_size = DAOS_REC_ANY;

	rc = io_test_obj_fetch(args, epoch, 0, &dkey, &iod, &sgl, true);
	assert_rc_equal(rc, 0);

	/* Only the data written via the 1st DTX is visible. */
	assert_memory_equal(update_buf1, fetch_buf, UPDATE_BUF_SIZE);
}

/* Delayed DTX abort after the local TX for DTX prepare being committed */
static void
dtx_19(void **state)
{
	FAULT_INJECTION_REQUIRED();

	vts_dtx_delay_abort(*state, false);
}

/* Delayed DTX abort with the local TX for DTX prepare failed */
static void
dtx_20(void **state)
{
	FAULT_INJECTION_REQUIRED();

	vts_dtx_delay_abort(*state, true);
}

/* Check whether the single value update is visible */
static void
vts_fence_check_data(struct io_test_args *args, daos_key_t *dkey, daos_iod_t *iod, d_sg_list_t *sgl,
		     d_iov_t *val_iov, char *update_buf, bool exist)
{
	char fetch_buf[UPDATE_BUF_SIZE];
	int  rc;

	memset(fetch_buf, 0, UPDATE_BUF_SIZE);
	d_iov_set(val_iov, fetch_buf, UPDATE_BUF_SIZE);
	iod->iod_size = DAOS_REC_ANY;
	rc            = io_test_obj_fetch(args, d_hlc_get(), 0, dkey, iod, sgl, true);
	assert_rc_equal(rc, 0);
	if (exist) {
		assert_int_equal(iod->iod_size, UPDATE_BUF_SIZE);
		assert_memory_equal(update_buf, fetch_buf, UPDATE_BUF_SIZE);
	} else {
		/* no value at all */
		assert_int_equal(iod->iod_size, 0);
	}
	/* restore the IOD for the next update */
	d_iov_set(val_iov, update_buf, UPDATE_BUF_SIZE);
	iod->iod_size = UPDATE_BUF_SIZE;
}

/* The fence, at version 12, applies to all containers of the pool, and to that pool only */
static void
vts_fence_scope(struct io_test_args *args)
{
	struct vos_test_ctx ctx2 = {0};
	struct dtx_handle  *dth  = NULL;
	daos_handle_t       coh2;
	uuid_t              co_uuid2;
	uint64_t            epoch;
	int                 rc;

	uuid_generate(co_uuid2);
	rc = vos_cont_create(args->ctx.tc_po_hdl, co_uuid2);
	assert_rc_equal(rc, 0);
	rc = vos_cont_open(args->ctx.tc_po_hdl, co_uuid2, &coh2);
	assert_rc_equal(rc, 0);
	rc = vts_ctx_init(&ctx2, VPOOL_256M, 0, 0, 0);
	assert_rc_equal(rc, 0);

	vos_pool_mod_fence_set(args->ctx.tc_po_hdl, 12);

	epoch = d_hlc_get();
	rc    = vts_dtx_begin_ver(&args->oid, args->ctx.tc_co_hdl, epoch, 0, 11, false, &dth);
	assert_rc_equal(rc, -DER_STALE);
	rc = vts_dtx_begin_ver(&args->oid, coh2, epoch, 0, 11, false, &dth);
	assert_rc_equal(rc, -DER_STALE);
	rc = vts_dtx_begin_ver(&args->oid, ctx2.tc_co_hdl, epoch, 0, 11, false, &dth);
	assert_rc_equal(rc, 0);
	vts_dtx_end(dth);

	vts_ctx_fini(&ctx2);
	rc = vos_cont_close(coh2);
	assert_rc_equal(rc, 0);
	rc = vos_cont_destroy(args->ctx.tc_po_hdl, co_uuid2);
	assert_rc_equal(rc, 0);
}

/* Modification fence: a new DTX with an older pool map version is rejected, in this pool */
static void
dtx_21(void **state)
{
	struct io_test_args *args = *state;
	struct dtx_handle   *dth  = NULL;
	struct dtx_id        xid;
	daos_iod_t           iod = {0};
	d_sg_list_t          sgl = {0};
	daos_recx_t          rex = {0};
	daos_key_t           dkey;
	daos_key_t           akey;
	d_iov_t              val_iov;
	d_iov_t              dkey_iov;
	uint64_t             epoch;
	uint64_t             dkey_hash;
	char                 dkey_buf[UPDATE_DKEY_SIZE];
	char                 akey_buf[UPDATE_AKEY_SIZE];
	char                 update_buf[UPDATE_BUF_SIZE];
	daos_handle_t        coh = args->ctx.tc_co_hdl;
	int                  rc;

	vts_dtx_prep_update(args, &val_iov, &dkey_iov, &dkey, dkey_buf, &akey, akey_buf, &iod, &sgl,
			    &rex, update_buf, UPDATE_BUF_SIZE, UPDATE_REC_SIZE, &dkey_hash, &epoch,
			    false);

	/* No fence: any version is accepted, a too old epoch gets -DER_TX_RESTART. */
	rc = vts_dtx_begin_ver(&args->oid, coh, epoch, dkey_hash, 9, false, &dth);
	assert_rc_equal(rc, 0);
	vts_dtx_end(dth);
	rc = vts_dtx_begin_ver(&args->oid, coh, 1, dkey_hash, 9, false, &dth);
	assert_rc_equal(rc, -DER_TX_RESTART);

	vos_pool_mod_fence_set(args->ctx.tc_po_hdl, 10);

	/* The epoch accepted above is rejected now, for the version. */
	rc = vts_dtx_begin_ver(&args->oid, coh, epoch, dkey_hash, 9, false, &dth);
	assert_rc_equal(rc, -DER_STALE);
	rc = vts_dtx_begin_ver(&args->oid, coh, epoch, dkey_hash, 9, true, &dth);
	assert_rc_equal(rc, -DER_TX_RESTART);
	/* The version is checked before the epoch. */
	rc = vts_dtx_begin_ver(&args->oid, coh, 1, dkey_hash, 9, false, &dth);
	assert_rc_equal(rc, -DER_STALE);
	/* The rejected DTXs left nothing in the table. */
	assert_true(vts_dtx_act_empty(coh));

	/* The fence version itself is accepted. */
	rc = vts_dtx_begin_ver(&args->oid, coh, epoch, dkey_hash, 10, false, &dth);
	assert_rc_equal(rc, 0);
	rc = io_test_obj_update(args, epoch, 0, &dkey, &iod, &sgl, dth, true);
	assert_rc_equal(rc, 0);
	xid = dth->dth_xid;
	vts_dtx_end(dth);
	rc = vos_dtx_commit(coh, &xid, 1, false, NULL);
	assert_rc_equal(rc, 1);
	vts_fence_check_data(args, &dkey, &iod, &sgl, &val_iov, update_buf, true);

	/* The fence only moves forward. */
	vos_pool_mod_fence_set(args->ctx.tc_po_hdl, 12);
	epoch = d_hlc_get();
	rc    = vts_dtx_begin_ver(&args->oid, coh, epoch, dkey_hash, 11, false, &dth);
	assert_rc_equal(rc, -DER_STALE);
	vos_pool_mod_fence_set(args->ctx.tc_po_hdl, 11);
	rc = vts_dtx_begin_ver(&args->oid, coh, epoch, dkey_hash, 11, false, &dth);
	assert_rc_equal(rc, -DER_STALE);
	/* Setting the same version again changes nothing. */
	vos_pool_mod_fence_set(args->ctx.tc_po_hdl, 12);
	rc = vts_dtx_begin_ver(&args->oid, coh, epoch, dkey_hash, 11, false, &dth);
	assert_rc_equal(rc, -DER_STALE);
	rc = vts_dtx_begin_ver(&args->oid, coh, epoch, dkey_hash, 12, false, &dth);
	assert_rc_equal(rc, 0);
	vts_dtx_end(dth);

	vts_fence_scope(args);
}

/*
 * A DTX which is prepared, then re-indexed when its VOS pool is opened again, is ahead of the
 * fence, also if the fence is set before any new entry is added. A new entry is not.
 */
static void
vts_fence_reindex(struct io_test_args *args)
{
	struct vos_test_ctx   *ctx     = &args->ctx;
	struct dtx_handle     *dth     = NULL;
	struct vos_dtx_blocker blocker = {0};
	struct dtx_id          xid;
	daos_iod_t             iod = {0};
	d_sg_list_t            sgl = {0};
	daos_recx_t            rex = {0};
	daos_key_t             dkey;
	daos_key_t             akey;
	d_iov_t                val_iov;
	d_iov_t                dkey_iov;
	uint64_t               epoch;
	uint64_t               dkey_hash;
	char                   dkey_buf[UPDATE_DKEY_SIZE];
	char                   akey_buf[UPDATE_AKEY_SIZE];
	char                   update_buf[UPDATE_BUF_SIZE];
	int                    rc;

	vts_dtx_prep_update(args, &val_iov, &dkey_iov, &dkey, dkey_buf, &akey, akey_buf, &iod, &sgl,
			    &rex, update_buf, UPDATE_BUF_SIZE, UPDATE_REC_SIZE, &dkey_hash, &epoch,
			    false);

	/* the fence of the pool is at version 11 */
	rc = vts_dtx_begin_ver(&args->oid, ctx->tc_co_hdl, epoch, dkey_hash, 11, false, &dth);
	assert_rc_equal(rc, 0);
	xid = dth->dth_xid;
	rc  = io_test_obj_update(args, epoch, 0, &dkey, &iod, &sgl, dth, true);
	assert_rc_equal(rc, 0);
	/* The update DTX is 'prepared'. */
	vts_dtx_end(dth);

	/* Open the pool again: its fence and sequence are gone, the DTX is re-indexed. */
	rc = vts_ctx_reopen(ctx);
	assert_rc_equal(rc, 0);

	assert_false(vts_dtx_act_empty(ctx->tc_co_hdl));
	assert_false(vos_dtx_fence_busy(ctx->tc_co_hdl, NULL));

	/* The fence is set before any entry is added in this pool. */
	vos_pool_mod_fence_set(ctx->tc_po_hdl, 12);
	assert_true(vos_dtx_fence_busy(ctx->tc_co_hdl, &blocker));
	assert_memory_equal(&blocker.vdb_xid, &xid, sizeof(xid));

	rc = vts_dtx_begin_ver(&args->oid, ctx->tc_co_hdl, d_hlc_get(), dkey_hash, 12, false, &dth);
	assert_rc_equal(rc, 0);
	memset(&blocker, 0, sizeof(blocker));
	assert_true(vos_dtx_fence_busy(ctx->tc_co_hdl, &blocker));
	assert_memory_equal(&blocker.vdb_xid, &xid, sizeof(xid));

	/* The re-indexed DTX is committed: the new entry is not waited for. */
	rc = vos_dtx_commit(ctx->tc_co_hdl, &xid, 1, false, NULL);
	assert_rc_equal(rc, 1);
	assert_false(vos_dtx_fence_busy(ctx->tc_co_hdl, NULL));
	vts_dtx_end(dth);
	assert_true(vts_dtx_act_empty(ctx->tc_co_hdl));
	vts_fence_check_data(args, &dkey, &iod, &sgl, &val_iov, update_buf, true);
}

/*
 * Modification fence: the DTXs which are in the active table when the fence is moved go on,
 * and vos_dtx_fence_busy() reports them until they are resolved.
 */
static void
dtx_22(void **state)
{
	struct io_test_args    *args = *state;
	struct dtx_handle      *dth  = NULL;
	struct dtx_handle      *dth2 = NULL;
	struct vos_dtx_act_ent *dae;
	struct vos_dtx_blocker  blocker = {0};
	struct dtx_id           xid;
	struct dtx_id           xid2;
	uint64_t                seq;
	uint32_t                flags;
	daos_iod_t              iod = {0};
	d_sg_list_t             sgl = {0};
	daos_recx_t             rex = {0};
	daos_key_t              dkey;
	daos_key_t              akey;
	d_iov_t                 val_iov;
	d_iov_t                 dkey_iov;
	uint64_t                epoch;
	uint64_t                dkey_hash;
	char                    dkey_buf[UPDATE_DKEY_SIZE];
	char                    akey_buf[UPDATE_AKEY_SIZE];
	char                    update_buf[UPDATE_BUF_SIZE];
	daos_handle_t           coh = args->ctx.tc_co_hdl;
	daos_handle_t           poh = args->ctx.tc_po_hdl;
	int                     rc;

	vts_dtx_prep_update(args, &val_iov, &dkey_iov, &dkey, dkey_buf, &akey, akey_buf, &iod, &sgl,
			    &rex, update_buf, UPDATE_BUF_SIZE, UPDATE_REC_SIZE, &dkey_hash, &epoch,
			    false);

	assert_true(vts_dtx_act_empty(coh));
	rc = vts_dtx_begin_ver(&args->oid, coh, epoch, dkey_hash, 9, false, &dth);
	assert_rc_equal(rc, 0);
	xid = dth->dth_xid;
	dae = dth->dth_ent;

	/* No fence: nothing is waited for, not even a re-indexed entry (sequence zero). */
	assert_false(vos_dtx_fence_busy(coh, NULL));
	seq          = dae->dae_seq;
	dae->dae_seq = 0;
	assert_false(vos_dtx_fence_busy(coh, NULL));
	dae->dae_seq = seq;

	vos_pool_mod_fence_set(poh, 10);
	assert_true(vos_dtx_fence_busy(coh, &blocker));
	assert_memory_equal(&blocker.vdb_xid, &xid, sizeof(xid));
	assert_int_equal(blocker.vdb_epoch, epoch);
	assert_int_equal(blocker.vdb_ver, 9);

	/* An entry added behind the fence is not waited for, the one ahead of it still is. */
	rc = vts_dtx_begin_ver(&args->oid, coh, d_hlc_get(), dkey_hash, 10, false, &dth2);
	assert_rc_equal(rc, 0);
	xid2 = dth2->dth_xid;
	memset(&blocker, 0, sizeof(blocker));
	assert_true(vos_dtx_fence_busy(coh, &blocker));
	assert_memory_equal(&blocker.vdb_xid, &xid, sizeof(xid));

	/* The DTX ahead of the fence goes on, and is 'prepared'. */
	rc = io_test_obj_update(args, epoch, 0, &dkey, &iod, &sgl, dth, true);
	assert_rc_equal(rc, 0);
	vts_dtx_end(dth);
	assert_true(vos_dtx_fence_busy(coh, &blocker));
	assert_int_equal(blocker.vdb_state, VOS_DTX_BLOCKER_PREPARED);

	/*
	 * Every unresolved entry is reported, whatever its flags and state. An entry left in
	 * the table as committed or aborted, as vos_dtx_post_handle() may do, is skipped.
	 */
	flags = DAE_FLAGS(dae);
	DAE_FLAGS(dae) |= DTE_CORRUPTED;
	assert_true(vos_dtx_fence_busy(coh, NULL));
	DAE_FLAGS(dae) = flags | DTE_ORPHAN;
	assert_true(vos_dtx_fence_busy(coh, NULL));
	DAE_FLAGS(dae) = flags | DTE_PARTIAL_COMMITTED;
	assert_true(vos_dtx_fence_busy(coh, NULL));
	DAE_FLAGS(dae)       = flags;
	dae->dae_committable = 1;
	assert_true(vos_dtx_fence_busy(coh, &blocker));
	assert_int_equal(blocker.vdb_state, VOS_DTX_BLOCKER_PREPARED | VOS_DTX_BLOCKER_COMMITTABLE);
	dae->dae_committable = 0;
	dae->dae_committing  = 1;
	assert_true(vos_dtx_fence_busy(coh, NULL));
	dae->dae_committing = 0;
	dae->dae_aborting   = 1;
	assert_true(vos_dtx_fence_busy(coh, NULL));
	dae->dae_aborting  = 0;
	dae->dae_committed = 1;
	assert_false(vos_dtx_fence_busy(coh, NULL));
	dae->dae_committed = 0;
	dae->dae_aborted   = 1;
	assert_false(vos_dtx_fence_busy(coh, NULL));
	dae->dae_aborted = 0;
	assert_true(vos_dtx_fence_busy(coh, NULL));

	rc = vos_dtx_commit(coh, &xid, 1, false, NULL);
	assert_rc_equal(rc, 1);
	assert_false(vos_dtx_fence_busy(coh, NULL));
	vts_fence_check_data(args, &dkey, &iod, &sgl, &val_iov, update_buf, true);

	/* The same or an older version does not move the fence: the 2nd DTX stays behind it. */
	vos_pool_mod_fence_set(poh, 10);
	assert_false(vos_dtx_fence_busy(coh, NULL));
	vos_pool_mod_fence_set(poh, 9);
	assert_false(vos_dtx_fence_busy(coh, NULL));

	/* A newer version does, then the 2nd DTX is ahead of it. */
	vos_pool_mod_fence_set(poh, 11);
	assert_true(vos_dtx_fence_busy(coh, &blocker));
	assert_memory_equal(&blocker.vdb_xid, &xid2, sizeof(xid2));
	vts_dtx_end(dth2);
	assert_false(vos_dtx_fence_busy(coh, NULL));
	assert_true(vts_dtx_act_empty(coh));

	/* A re-indexed entry (sequence zero) is ahead of any fence. */
	rc = vts_dtx_begin_ver(&args->oid, coh, d_hlc_get(), dkey_hash, 11, false, &dth);
	assert_rc_equal(rc, 0);
	assert_false(vos_dtx_fence_busy(coh, NULL));
	dae          = dth->dth_ent;
	dae->dae_seq = 0;
	assert_true(vos_dtx_fence_busy(coh, NULL));
	vts_dtx_end(dth);
	assert_false(vos_dtx_fence_busy(coh, NULL));
	assert_true(vts_dtx_act_empty(coh));

	vts_fence_reindex(args);
}

/*
 * A DTX with pool map version \a ver renews its epoch behind the fence, and is rejected before
 * it modifies anything, even if the fence moves again later. Leaves the fence at ver + 3.
 */
static void
vts_fence_renew(struct io_test_args *args, uint32_t ver)
{
	struct dtx_handle *dth = NULL;
	struct dtx_id      xid;
	daos_iod_t         iod = {0};
	d_sg_list_t        sgl = {0};
	daos_recx_t        rex = {0};
	daos_key_t         dkey;
	daos_key_t         akey;
	d_iov_t            val_iov;
	d_iov_t            dkey_iov;
	uint64_t           epoch;
	uint64_t           epoch2;
	uint64_t           bound;
	uint64_t           bound2;
	uint64_t           dkey_hash;
	char               dkey_buf[UPDATE_DKEY_SIZE];
	char               akey_buf[UPDATE_AKEY_SIZE];
	char               update_buf[UPDATE_BUF_SIZE];
	daos_handle_t      coh = args->ctx.tc_co_hdl;
	int                rc;

	vts_dtx_prep_update(args, &val_iov, &dkey_iov, &dkey, dkey_buf, &akey, akey_buf, &iod, &sgl,
			    &rex, update_buf, UPDATE_BUF_SIZE, UPDATE_REC_SIZE, &dkey_hash, &epoch,
			    false);

	rc = vts_dtx_begin_ver(&args->oid, coh, epoch, dkey_hash, ver, false, &dth);
	assert_rc_equal(rc, 0);
	xid = dth->dth_xid;

	bound = d_hlc_get();
	vos_pool_mod_fence_set(args->ctx.tc_po_hdl, ver + 1);
	assert_true(vos_dtx_fence_busy(coh, NULL));

	epoch2         = d_hlc_get();
	dth->dth_epoch = epoch2;
	vos_dtx_renew_epoch(dth);
	assert_int_equal(dth->dth_fence_rejected, 1);
	/* It is waited for until it is gone. */
	assert_true(vos_dtx_fence_busy(coh, NULL));

	/* A later fence, set after the new epoch, does not let it through. */
	bound2 = d_hlc_get();
	vos_pool_mod_fence_set(args->ctx.tc_po_hdl, ver + 3);
	assert_true(epoch < bound && bound < epoch2 && epoch2 < bound2);
	assert_true(vos_dtx_fence_busy(coh, NULL));
	assert_int_equal(dth->dth_fence_rejected, 1);

	rc = io_test_obj_update(args, epoch2, 0, &dkey, &iod, &sgl, dth, false);
	assert_rc_equal(rc, -DER_STALE);
	/* Rejected before the local TX. Remove the DTX entry as dtx_end() does. */
	assert_int_equal(dth->dth_local_tx_started, 0);
	vos_dtx_cleanup(dth, true);
	assert_null(dth->dth_ent);
	vts_dtx_end(dth);

	rc = vos_dtx_check(coh, &xid, NULL, NULL, NULL, DCI_DEFAULT);
	assert_rc_equal(rc, -DER_NONEXIST);
	assert_true(vts_dtx_act_empty(coh));
	vts_fence_check_data(args, &dkey, &iod, &sgl, &val_iov, update_buf, false);

	/* The same update with the new pool map version succeeds. */
	epoch = d_hlc_get();
	rc    = vts_dtx_begin_ver(&args->oid, coh, epoch, dkey_hash, ver + 3, false, &dth);
	assert_rc_equal(rc, 0);
	assert_int_equal(dth->dth_fence_rejected, 0);
	rc = io_test_obj_update(args, epoch, 0, &dkey, &iod, &sgl, dth, true);
	assert_rc_equal(rc, 0);
	xid = dth->dth_xid;
	vts_dtx_end(dth);
	rc = vos_dtx_commit(coh, &xid, 1, false, NULL);
	assert_rc_equal(rc, 1);
	vts_fence_check_data(args, &dkey, &iod, &sgl, &val_iov, update_buf, true);
}

/*
 * The check at the local commit, for a DTX marked as rejected after its local TX was started
 * by an earlier modification. All its modifications are aborted. The mark is set directly,
 * as a real DTX only renews its epoch before its local TX starts. Leaves the fence at ver + 1.
 */
static void
vts_fence_commit(struct io_test_args *args, uint32_t ver)
{
	struct dtx_handle *dth = NULL;
	struct dtx_id      xid;
	daos_iod_t         iod = {0};
	d_sg_list_t        sgl = {0};
	daos_recx_t        rex = {0};
	daos_key_t         dkey;
	daos_key_t         akey;
	d_iov_t            val_iov;
	d_iov_t            dkey_iov;
	uint64_t           epoch;
	uint64_t           dkey_hash;
	daos_key_t         dkey2;
	char               dkey_buf[UPDATE_DKEY_SIZE];
	char               dkey2_buf[UPDATE_DKEY_SIZE];
	char               akey_buf[UPDATE_AKEY_SIZE];
	char               update_buf[UPDATE_BUF_SIZE];
	daos_handle_t      coh = args->ctx.tc_co_hdl;
	int                rc;

	vts_dtx_prep_update(args, &val_iov, &dkey_iov, &dkey, dkey_buf, &akey, akey_buf, &iod, &sgl,
			    &rex, update_buf, UPDATE_BUF_SIZE, UPDATE_REC_SIZE, &dkey_hash, &epoch,
			    false);

	rc = vts_dtx_begin_ver(&args->oid, coh, epoch, dkey_hash, ver, false, &dth);
	assert_rc_equal(rc, 0);
	xid = dth->dth_xid;
	/* two modifications, as vts_dtx_begin_ex() */
	dth->dth_epoch_bound      = epoch;
	dth->dth_modification_cnt = 2;
	assert_rc_equal(vos_dtx_rsrvd_init(dth), 0);

	rc = vos_obj_update_ex(coh, args->oid, 0 /* epoch comes from dth */, 0, 0, &dkey, 1, &iod,
			       NULL, &sgl, dth);
	assert_rc_equal(rc, 0);
	assert_int_equal(dth->dth_local_tx_started, 1);

	vos_pool_mod_fence_set(args->ctx.tc_po_hdl, ver + 1);
	dth->dth_fence_rejected = 1;

	/* the second modification uses another dkey, not to hide the first one */
	memcpy(dkey2_buf, dkey_buf, sizeof(dkey2_buf));
	dkey2_buf[0] ^= 0x1;
	d_iov_set(&dkey2, dkey2_buf, dkey.iov_len);
	dth->dth_op_seq = 2;
	rc = vos_obj_update_ex(coh, args->oid, 0 /* epoch comes from dth */, 0, 0, &dkey2, 1, &iod,
			       NULL, &sgl, dth);
	assert_rc_equal(rc, -DER_STALE);
	assert_int_equal(dth->dth_local_tx_started, 0);
	/* remove the DTX entry as dtx_end() does */
	vos_dtx_cleanup(dth, true);
	assert_null(dth->dth_ent);
	vts_dtx_end(dth);

	rc = vos_dtx_check(coh, &xid, NULL, NULL, NULL, DCI_DEFAULT);
	assert_rc_equal(rc, -DER_NONEXIST);
	assert_true(vts_dtx_act_empty(coh));
	vts_fence_check_data(args, &dkey, &iod, &sgl, &val_iov, update_buf, false);
	vts_fence_check_data(args, &dkey2, &iod, &sgl, &val_iov, update_buf, false);
}

/*
 * The same for a solo DTX, which is the kind that renews its epoch for real. It is committed
 * with its local TX, or aborted with it when rejected. Leaves the fence at ver + 1.
 */
static void
vts_fence_renew_solo(struct io_test_args *args, uint32_t ver)
{
	struct dtx_handle *dth = NULL;
	struct dtx_id      xid;
	daos_iod_t         iod = {0};
	d_sg_list_t        sgl = {0};
	daos_recx_t        rex = {0};
	daos_key_t         dkey;
	daos_key_t         akey;
	d_iov_t            val_iov;
	d_iov_t            dkey_iov;
	uint64_t           epoch;
	uint64_t           epoch2;
	uint64_t           bound;
	uint64_t           dkey_hash;
	char               dkey_buf[UPDATE_DKEY_SIZE];
	char               akey_buf[UPDATE_AKEY_SIZE];
	char               update_buf[UPDATE_BUF_SIZE];
	daos_handle_t      coh = args->ctx.tc_co_hdl;
	int                rc;

	vts_dtx_prep_update(args, &val_iov, &dkey_iov, &dkey, dkey_buf, &akey, akey_buf, &iod, &sgl,
			    &rex, update_buf, UPDATE_BUF_SIZE, UPDATE_REC_SIZE, &dkey_hash, &epoch,
			    false);

	rc = vts_dtx_begin_int(&args->oid, coh, epoch, dkey_hash, ver, false, true, &dth);
	assert_rc_equal(rc, 0);
	xid = dth->dth_xid;

	bound = d_hlc_get();
	vos_pool_mod_fence_set(args->ctx.tc_po_hdl, ver + 1);
	assert_true(vos_dtx_fence_busy(coh, NULL));

	epoch2         = d_hlc_get();
	dth->dth_epoch = epoch2;
	vos_dtx_renew_epoch(dth);
	assert_int_equal(dth->dth_fence_rejected, 1);
	assert_true(epoch < bound && bound < epoch2);
	assert_true(vos_dtx_fence_busy(coh, NULL));

	rc = io_test_obj_update(args, epoch2, 0, &dkey, &iod, &sgl, dth, false);
	assert_rc_equal(rc, -DER_STALE);
	assert_int_equal(dth->dth_local_tx_started, 0);
	/* remove the DTX entry as dtx_end() does */
	vos_dtx_cleanup(dth, true);
	assert_null(dth->dth_ent);
	vts_dtx_end(dth);

	rc = vos_dtx_check(coh, &xid, NULL, NULL, NULL, DCI_DEFAULT);
	assert_rc_equal(rc, -DER_NONEXIST);
	assert_true(vts_dtx_act_empty(coh));
	vts_fence_check_data(args, &dkey, &iod, &sgl, &val_iov, update_buf, false);

	/* The same update with the new pool map version is stored and committed at once. */
	epoch = d_hlc_get();
	rc    = vts_dtx_begin_int(&args->oid, coh, epoch, dkey_hash, ver + 1, false, true, &dth);
	assert_rc_equal(rc, 0);
	assert_int_equal(dth->dth_fence_rejected, 0);
	rc = io_test_obj_update(args, epoch, 0, &dkey, &iod, &sgl, dth, true);
	assert_rc_equal(rc, 0);
	assert_int_equal(dth->dth_active, 0);
	vts_dtx_end(dth);
	assert_true(vts_dtx_act_empty(coh));
	vts_fence_check_data(args, &dkey, &iod, &sgl, &val_iov, update_buf, true);
}

/* Modification fence: a DTX with an older pool map version which renews its epoch is rejected */
static void
dtx_23(void **state)
{
	struct io_test_args *args = *state;

	vts_fence_renew(args, 9);
	vts_fence_renew_solo(args, 12);
	vts_fence_commit(args, 13);
}

static int
dtx_tst_teardown(void **state)
{
	test_args_reset((struct io_test_args *)*state, VPOOL_SIZE, 0, VPOOL_SIZE, 0);
	return 0;
}

static const struct CMUnitTest dtx_tests[] = {
    {"VOS506: DTX commit visibility (single value, punch key)", dtx_6, NULL, dtx_tst_teardown},
    {"VOS507: DTX commit visibility (extent value, punch key)", dtx_7, NULL, dtx_tst_teardown},
    {"VOS508: DTX commit visibility (single value, punch obj)", dtx_8, NULL, dtx_tst_teardown},
    {"VOS509: DTX commit visibility (extent value, punch obj)", dtx_9, NULL, dtx_tst_teardown},
    {"VOS510: DTX abort visibility (single value, punch key)", dtx_10, NULL, dtx_tst_teardown},
    {"VOS511: DTX abort visibility (extent value, punch key)", dtx_11, NULL, dtx_tst_teardown},
    {"VOS512: DTX abort visibility (single value, punch obj)", dtx_12, NULL, dtx_tst_teardown},
    {"VOS513: DTX abort visibility (extent value, punch obj)", dtx_13, NULL, dtx_tst_teardown},
    {"VOS514: DTX ops against committed DTX", dtx_14, NULL, dtx_tst_teardown},
    {"VOS515: DTX ops against aborted DTX", dtx_15, NULL, dtx_tst_teardown},
    {"VOS516: DTX in CoS cache makes related data record as readable", dtx_16, NULL,
     dtx_tst_teardown},
    {"VOS517: list dkey with DTX", dtx_17, NULL, dtx_tst_teardown},
    {"VOS518: DTX aggregation", dtx_18, NULL, dtx_tst_teardown},
    {"VOS519: Delayed DTX abort with committed local TX", dtx_19, NULL, dtx_tst_teardown},
    {"VOS520: Delayed DTX abort with failed local TX", dtx_20, NULL, dtx_tst_teardown},
    {"VOS521: Modification fence rejects a new DTX of an older pool map", dtx_21, NULL,
     dtx_tst_teardown},
    {"VOS522: Modification fence keeps the DTX which is active", dtx_22, NULL, dtx_tst_teardown},
    {"VOS523: Modification fence rejects a DTX which renews its epoch", dtx_23, NULL,
     dtx_tst_teardown},
};

int
run_dtx_tests(const char *cfg)
{
	char	test_name[DTS_CFG_MAX];

	dts_create_config(test_name, "DTX Test %s", cfg);
	return cmocka_run_group_tests_name(test_name,
					   dtx_tests, setup_io,
					   teardown_io);
}
