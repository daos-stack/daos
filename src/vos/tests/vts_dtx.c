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
		  uint64_t dkey_hash, uint32_t ver, bool dist, bool solo, bool epoch_owner,
		  struct dtx_handle **dthp)
{
	struct dtx_handle	*dth;
	int			 rc;

	D_ALLOC_PTR(dth);
	assert_non_null(dth);

	vts_init_dte(&dth->dth_dte);

	dth->dth_ver              = ver;
	dth->dth_dist             = dist ? 1 : 0;
	dth->dth_solo             = solo ? 1 : 0;
	dth->dth_epoch_owner      = epoch_owner ? 1 : 0;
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
	return vts_dtx_begin_int(oid, coh, epoch, dkey_hash, ver, dist, false, false, dthp);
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

static int
vts_dtx_act_count(daos_handle_t coh)
{
	d_list_t *pos;
	int       nr = 0;

	d_list_for_each(pos, &vos_hdl2cont(coh)->vc_dtx_act_list) nr++;

	return nr;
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

/*
 * An update of a DTX with pool map version \a ver, which is committed if it is stored. A
 * rejected one must not have started its local TX, and leaves nothing in the DTX table.
 */
static int
vts_fence_update(struct io_test_args *args, daos_handle_t coh, uint64_t epoch, uint64_t dkey_hash,
		 uint32_t ver, bool dist, daos_key_t *dkey, daos_iod_t *iod, d_sg_list_t *sgl)
{
	struct dtx_handle *dth = NULL;
	struct dtx_id      xid;
	int                rc;
	int                rc2;

	rc = vts_dtx_begin_ver(&args->oid, coh, epoch, dkey_hash, ver, dist, &dth);
	assert_rc_equal(rc, 0);
	xid = dth->dth_xid;

	rc = vos_obj_update_ex(coh, args->oid, 0 /* epoch comes from dth */, 0, 0, dkey, 1, iod,
			       NULL, sgl, dth);
	if (rc != 0) {
		assert_int_equal(dth->dth_local_tx_started, 0);
		/* remove the DTX entry as dtx_end() does */
		vos_dtx_cleanup(dth, true);
		assert_null(dth->dth_ent);
	}
	vts_dtx_end(dth);

	if (rc == 0) {
		rc2 = vos_dtx_commit(coh, &xid, 1, false, NULL);
		assert_rc_equal(rc2, 1);
	} else {
		rc2 = vos_dtx_check(coh, &xid, NULL, NULL, NULL, DCI_DEFAULT);
		assert_rc_equal(rc2, -DER_NONEXIST);
	}

	return rc;
}

/* The fence, at version 12, applies to all containers of the pool, and to that pool only */
static void
vts_fence_scope(struct io_test_args *args, uint64_t dkey_hash, daos_key_t *dkey, daos_iod_t *iod,
		d_sg_list_t *sgl)
{
	struct vos_test_ctx ctx2 = {0};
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
	rc    = vts_fence_update(args, args->ctx.tc_co_hdl, epoch, dkey_hash, 11, false, dkey, iod,
				 sgl);
	assert_rc_equal(rc, -DER_STALE);
	rc = vts_fence_update(args, coh2, epoch, dkey_hash, 11, false, dkey, iod, sgl);
	assert_rc_equal(rc, -DER_STALE);
	rc = vts_fence_update(args, ctx2.tc_co_hdl, epoch, dkey_hash, 11, false, dkey, iod, sgl);
	assert_rc_equal(rc, 0);

	vts_ctx_fini(&ctx2);
	rc = vos_cont_close(coh2);
	assert_rc_equal(rc, 0);
	rc = vos_cont_destroy(args->ctx.tc_po_hdl, co_uuid2);
	assert_rc_equal(rc, 0);
}

/* An active DTX entry of the local stable epoch tests */
struct vts_lse_ent {
	struct dtx_id le_xid;
	daos_epoch_t  le_epoch;
	bool          le_resolved;
};

/*
 * Add a prepared DTX entry with \a epoch, each on its own object. \a sorted: its epoch was
 * assigned by this target, so it is in the epoch sorted list.
 */
static void
vts_lse_add(struct io_test_args *args, struct vts_lse_ent *ent, daos_epoch_t epoch, bool sorted)
{
	struct dtx_handle *dth   = NULL;
	daos_unit_oid_t    saved = args->oid;
	daos_iod_t         iod   = {0};
	d_sg_list_t        sgl   = {0};
	daos_recx_t        rex   = {0};
	daos_key_t         dkey;
	daos_key_t         akey;
	d_iov_t            val_iov;
	d_iov_t            dkey_iov;
	uint64_t           tmp;
	uint64_t           dkey_hash;
	char               dkey_buf[UPDATE_DKEY_SIZE];
	char               akey_buf[UPDATE_AKEY_SIZE];
	char               update_buf[UPDATE_BUF_SIZE];
	int                rc;

	vts_dtx_prep_update(args, &val_iov, &dkey_iov, &dkey, dkey_buf, &akey, akey_buf, &iod, &sgl,
			    &rex, update_buf, UPDATE_BUF_SIZE, UPDATE_REC_SIZE, &dkey_hash, &tmp,
			    false);

	args->oid = dts_unit_oid_gen(args->otype, 0);
	rc = vts_dtx_begin_int(&args->oid, args->ctx.tc_co_hdl, epoch, dkey_hash, VTS_DTX_VER,
			       false, false, sorted, &dth);
	assert_rc_equal(rc, 0);
	ent->le_xid      = dth->dth_xid;
	ent->le_epoch    = epoch;
	ent->le_resolved = false;
	rc               = io_test_obj_update(args, epoch, 0, &dkey, &iod, &sgl, dth, false);
	assert_rc_equal(rc, 0);
	/* The update DTX is 'prepared'. */
	vts_dtx_end(dth);
	args->oid = saved;
}

/* A DTX with \a epoch, which is not above a local stable epoch that was reported, is rejected. */
static void
vts_lse_reject(struct io_test_args *args, daos_epoch_t epoch)
{
	struct dtx_handle *dth = NULL;
	int                rc;

	rc = vts_dtx_begin_ver(&args->oid, args->ctx.tc_co_hdl, epoch, 0, VTS_DTX_VER, false, &dth);
	assert_rc_equal(rc, -DER_TX_RESTART);
}

/*
 * The local stable epoch is strictly below the epoch of any DTX entry which is not resolved,
 * and nothing can be modified at or below it afterwards. Return it.
 */
static daos_epoch_t
vts_lse_check(struct io_test_args *args, struct vts_lse_ent *ents, int nr)
{
	daos_epoch_t lse = vos_cont_get_local_stable_epoch(args->ctx.tc_co_hdl);
	int          i;

	for (i = 0; i < nr; i++) {
		if (ents[i].le_resolved)
			continue;
		if (lse >= ents[i].le_epoch)
			fail_msg("local stable epoch " DF_X64 " is not below the epoch " DF_X64
				 " of the unresolved DTX %d",
				 lse, ents[i].le_epoch, i);
	}
	vts_lse_reject(args, lse);

	return lse;
}

static void
vts_lse_commit(struct io_test_args *args, struct vts_lse_ent *ent)
{
	int rc;

	rc = vos_dtx_commit(args->ctx.tc_co_hdl, &ent->le_xid, 1, false, NULL);
	assert_rc_equal(rc, 1);
	ent->le_resolved = true;
}

/*
 * Add the DTX entries with the epochs base + offs[i], epoch sorted or not, in this order, and
 * commit them in the order of \a order. The local stable epoch is checked at each step.
 * \a reindex: open the pool again in between, so that the entries are re-indexed, with the
 * epoch difference \a diff.
 */
static void
vts_lse_run(struct io_test_args *args, int nr, const int *offs, const bool *sorted,
	    const int *order, bool reindex, uint64_t diff)
{
	struct vts_lse_ent ents[4];
	daos_epoch_t       base = d_hlc_get();
	daos_epoch_t       lse;
	int                i;
	int                rc;

	D_ASSERT(nr <= ARRAY_SIZE(ents));
	for (i = 0; i < nr; i++)
		vts_lse_add(args, &ents[i], base + offs[i], sorted[i]);

	if (reindex) {
		lse = vts_lse_check(args, ents, nr);
		rc  = vts_ctx_reopen(&args->ctx);
		assert_rc_equal(rc, 0);
		assert_int_equal(vos_hdl2cont(args->ctx.tc_co_hdl)->vc_dtx_reindex_eph_diff, diff);
		/* What was reported before the container was opened again still holds. */
		vts_lse_reject(args, lse);
	}

	/* The entries are older than "now - vos_agg_gap", so the estimates are what counts. */
	sleep(2);
	vts_lse_check(args, ents, nr);
	for (i = 0; i < nr; i++) {
		vts_lse_commit(args, &ents[order[i]]);
		vts_lse_check(args, ents, nr);
	}
	assert_true(vts_dtx_act_empty(args->ctx.tc_co_hdl));
}

static uint32_t vts_lse_agg_gap;

/* Local stable epoch: strictly below the epoch of the DTX entries which are not resolved */
static void
dtx_24(void **state)
{
	struct io_test_args *args = *state;
	/* U: not epoch sorted, S: epoch sorted */
	const int            offs4[]   = {70, 80, 90}; /* S70 S80 S90 */
	const bool           sorted4[] = {true, true, true};
	const int            order4[]  = {1, 0, 2};
	const int            offs1[]   = {100, 80, 90}; /* U100 S80 U90 */
	const bool           sorted1[] = {false, true, false};
	const int            order1[]  = {1, 0, 2};
	const int            offs2[]   = {80, 70, 75}; /* S80 U70 U75 */
	const bool           sorted2[] = {true, false, false};
	const int            order2[]  = {0, 1, 2};
	const int            offs3[]   = {100, 90, 95, 60}; /* U100 U90 U95 U60 */
	const bool           sorted3[] = {false, false, false, false};
	const int            order3[]  = {0, 2, 1, 3};

	/* One second, restored by the teardown: the entries get old enough quickly. */
	vts_lse_agg_gap = vos_agg_gap;
	vos_agg_gap     = 1;

	/* The entries are in the lists of this container handle: sorted, unsorted, both. */
	vts_lse_run(args, 3, offs4, sorted4, order4, false, 0);
	vts_lse_run(args, 4, offs3, sorted3, order3, false, 0);
	vts_lse_run(args, 3, offs1, sorted1, order1, false, 0);

	/*
	 * Re-indexed. An epoch sorted entry between two others: it is in another list, and must
	 * not hide that the entry behind it is older than the one ahead of it.
	 */
	vts_lse_run(args, 3, offs1, sorted1, order1, true, 10);
	/* The first of the reindex list is older than the epoch sorted entry ahead of it. */
	vts_lse_run(args, 3, offs2, sorted2, order2, true, 0);
	/* The difference is to the max epoch of the entries ahead, not to the previous one. */
	vts_lse_run(args, 4, offs3, sorted3, order3, true, 40);
	/* All epoch sorted: none in the reindex list. */
	vts_lse_run(args, 3, offs4, sorted4, order4, true, 0);
}

/*
 * A DTX whose epoch is renewed after its entry is in its list, as a solo DTX is when its
 * handler yielded: A is added first, B behind it with a later epoch; later A gets the epoch
 * of then, which is later than the one of B. The local stable epoch stays below the epoch of
 * B while B is not resolved, and below the one of A.
 */
static void
vts_lse_renew(struct io_test_args *args, bool sorted)
{
	struct vts_lse_ent ents[2];
	struct dtx_handle *dth   = NULL;
	daos_unit_oid_t    saved = args->oid;
	daos_epoch_t       base  = d_hlc_get();
	daos_iod_t         iod   = {0};
	d_sg_list_t        sgl   = {0};
	daos_recx_t        rex   = {0};
	daos_key_t         dkey;
	daos_key_t         akey;
	d_iov_t            val_iov;
	d_iov_t            dkey_iov;
	uint64_t           tmp;
	uint64_t           dkey_hash;
	char               dkey_buf[UPDATE_DKEY_SIZE];
	char               akey_buf[UPDATE_AKEY_SIZE];
	char               update_buf[UPDATE_BUF_SIZE];
	daos_unit_oid_t    oid;
	int                rc;

	vts_dtx_prep_update(args, &val_iov, &dkey_iov, &dkey, dkey_buf, &akey, akey_buf, &iod, &sgl,
			    &rex, update_buf, UPDATE_BUF_SIZE, UPDATE_REC_SIZE, &dkey_hash, &tmp,
			    false);

	/* A: its entry is allocated, it has modified nothing yet. */
	oid = dts_unit_oid_gen(args->otype, 0);
	rc  = vts_dtx_begin_int(&oid, args->ctx.tc_co_hdl, base + 70, dkey_hash, VTS_DTX_VER, false,
				false, sorted, &dth);
	assert_rc_equal(rc, 0);
	ents[0].le_xid      = dth->dth_xid;
	ents[0].le_epoch    = base + 70;
	ents[0].le_resolved = false;
	/* B, behind A. */
	vts_lse_add(args, &ents[1], base + 80, sorted);

	/* Both get older than "now - vos_agg_gap"; then A is renewed to now. */
	sleep(2);
	dth->dth_epoch = d_hlc_get();
	vos_dtx_renew_epoch(dth);
	ents[0].le_epoch = dth->dth_epoch;
	assert_true(ents[0].le_epoch > ents[1].le_epoch);
	vts_lse_check(args, ents, 2);

	/* A modifies with its new epoch, and is prepared. */
	args->oid = oid;
	rc        = io_test_obj_update(args, dth->dth_epoch, 0, &dkey, &iod, &sgl, dth, false);
	assert_rc_equal(rc, 0);
	vts_dtx_end(dth);
	args->oid = saved;
	vts_lse_check(args, ents, 2);

	vts_lse_commit(args, &ents[1]);
	vts_lse_check(args, ents, 2);
	vts_lse_commit(args, &ents[0]);
	vts_lse_check(args, ents, 2);
	assert_true(vts_dtx_act_empty(args->ctx.tc_co_hdl));
}

/* Local stable epoch: a DTX entry whose epoch is renewed is not ahead of older ones */
static void
dtx_27(void **state)
{
	struct io_test_args *args = *state;

	vts_lse_agg_gap = vos_agg_gap;
	vos_agg_gap     = 1;

	vts_lse_renew(args, true);
	vts_lse_renew(args, false);
}

static int
dtx_lse_teardown(void **state)
{
	if (vts_lse_agg_gap != 0) {
		vos_agg_gap     = vts_lse_agg_gap;
		vts_lse_agg_gap = 0;
	}
	test_args_reset((struct io_test_args *)*state, VPOOL_SIZE, 0, VPOOL_SIZE, 0);
	return 0;
}

/* Modification fence: the update of a DTX with an older pool map version is rejected */
static void
dtx_21(void **state)
{
	struct io_test_args *args = *state;
	struct dtx_handle   *dth  = NULL;
	daos_iod_t           iod  = {0};
	d_sg_list_t          sgl  = {0};
	daos_recx_t          rex  = {0};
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

	vos_pool_mod_fence_set(args->ctx.tc_po_hdl, 10);

	/* The DTX itself can start: the fence is checked when it modifies. */
	rc = vts_dtx_begin_ver(&args->oid, coh, epoch, dkey_hash, 9, false, &dth);
	assert_rc_equal(rc, 0);
	vts_dtx_end(dth);
	assert_true(vts_dtx_act_empty(coh));

	rc = vts_fence_update(args, coh, epoch, dkey_hash, 9, false, &dkey, &iod, &sgl);
	assert_rc_equal(rc, -DER_STALE);
	rc = vts_fence_update(args, coh, epoch, dkey_hash, 9, true, &dkey, &iod, &sgl);
	assert_rc_equal(rc, -DER_TX_RESTART);
	assert_true(vts_dtx_act_empty(coh));
	vts_fence_check_data(args, &dkey, &iod, &sgl, &val_iov, update_buf, false);

	/* The fence version itself is accepted. */
	rc = vts_fence_update(args, coh, epoch, dkey_hash, 10, false, &dkey, &iod, &sgl);
	assert_rc_equal(rc, 0);
	vts_fence_check_data(args, &dkey, &iod, &sgl, &val_iov, update_buf, true);

	/* The fence only moves forward. */
	vos_pool_mod_fence_set(args->ctx.tc_po_hdl, 12);
	epoch = d_hlc_get();
	rc    = vts_fence_update(args, coh, epoch, dkey_hash, 11, false, &dkey, &iod, &sgl);
	assert_rc_equal(rc, -DER_STALE);
	vos_pool_mod_fence_set(args->ctx.tc_po_hdl, 11);
	rc = vts_fence_update(args, coh, epoch, dkey_hash, 11, false, &dkey, &iod, &sgl);
	assert_rc_equal(rc, -DER_STALE);
	rc = vts_fence_update(args, coh, epoch, dkey_hash, 12, false, &dkey, &iod, &sgl);
	assert_rc_equal(rc, 0);

	vts_fence_scope(args, dkey_hash, &dkey, &iod, &sgl);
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
 * Modification fence: vos_dtx_fence_busy() reports the DTXs which are in the active table
 * when the fence is moved, until they are resolved.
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

	/* The DTX is 'prepared' when the fence is set. */
	rc = io_test_obj_update(args, epoch, 0, &dkey, &iod, &sgl, dth, true);
	assert_rc_equal(rc, 0);
	vts_dtx_end(dth);

	vos_pool_mod_fence_set(poh, 10);
	assert_true(vos_dtx_fence_busy(coh, &blocker));
	assert_memory_equal(&blocker.vdb_xid, &xid, sizeof(xid));
	assert_int_equal(blocker.vdb_epoch, epoch);
	assert_int_equal(blocker.vdb_ver, 9);
	assert_int_equal(blocker.vdb_state, VOS_DTX_BLOCKER_PREPARED);

	/* An entry added behind the fence is not waited for, the one ahead of it still is. */
	rc = vts_dtx_begin_ver(&args->oid, coh, d_hlc_get(), dkey_hash, 10, false, &dth2);
	assert_rc_equal(rc, 0);
	xid2 = dth2->dth_xid;
	memset(&blocker, 0, sizeof(blocker));
	assert_true(vos_dtx_fence_busy(coh, &blocker));
	assert_memory_equal(&blocker.vdb_xid, &xid, sizeof(xid));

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
 * A DTX with pool map version \a ver is in the active table when the fence is set. It is
 * rejected when it modifies, also after it renewed its epoch as a solo DTX does, and is waited
 * for until it is gone. Leaves the fence at ver + 1.
 */
static void
vts_fence_active(struct io_test_args *args, uint32_t ver, bool solo)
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
	char               dkey_buf[UPDATE_DKEY_SIZE];
	char               akey_buf[UPDATE_AKEY_SIZE];
	char               update_buf[UPDATE_BUF_SIZE];
	daos_handle_t      coh = args->ctx.tc_co_hdl;
	int                rc;

	vts_dtx_prep_update(args, &val_iov, &dkey_iov, &dkey, dkey_buf, &akey, akey_buf, &iod, &sgl,
			    &rex, update_buf, UPDATE_BUF_SIZE, UPDATE_REC_SIZE, &dkey_hash, &epoch,
			    false);

	rc = vts_dtx_begin_int(&args->oid, coh, epoch, dkey_hash, ver, false, solo, false, &dth);
	assert_rc_equal(rc, 0);
	xid = dth->dth_xid;

	vos_pool_mod_fence_set(args->ctx.tc_po_hdl, ver + 1);
	assert_true(vos_dtx_fence_busy(coh, NULL));

	if (solo) {
		epoch          = d_hlc_get();
		dth->dth_epoch = epoch;
		vos_dtx_renew_epoch(dth);
		assert_true(vos_dtx_fence_busy(coh, NULL));
	}

	rc = io_test_obj_update(args, epoch, 0, &dkey, &iod, &sgl, dth, false);
	assert_rc_equal(rc, -DER_STALE);
	/* Rejected before the local TX. Remove the DTX entry as dtx_end() does. */
	assert_int_equal(dth->dth_local_tx_started, 0);
	vos_dtx_cleanup(dth, true);
	assert_null(dth->dth_ent);
	vts_dtx_end(dth);

	rc = vos_dtx_check(coh, &xid, NULL, NULL, NULL, DCI_DEFAULT);
	assert_rc_equal(rc, -DER_NONEXIST);
	assert_false(vos_dtx_fence_busy(coh, NULL));
	assert_true(vts_dtx_act_empty(coh));
	vts_fence_check_data(args, &dkey, &iod, &sgl, &val_iov, update_buf, false);

	/* The same update with the new pool map version succeeds. */
	epoch = d_hlc_get();
	rc =
	    vts_dtx_begin_int(&args->oid, coh, epoch, dkey_hash, ver + 1, false, solo, false, &dth);
	assert_rc_equal(rc, 0);
	rc = io_test_obj_update(args, epoch, 0, &dkey, &iod, &sgl, dth, true);
	assert_rc_equal(rc, 0);
	xid = dth->dth_xid;
	if (solo) {
		/* stored and committed at once */
		assert_int_equal(dth->dth_active, 0);
		vts_dtx_end(dth);
	} else {
		vts_dtx_end(dth);
		rc = vos_dtx_commit(coh, &xid, 1, false, NULL);
		assert_rc_equal(rc, 1);
	}
	assert_true(vts_dtx_act_empty(coh));
	vts_fence_check_data(args, &dkey, &iod, &sgl, &val_iov, update_buf, true);
}

/*
 * A DTX whose local TX has started when the fence is set goes on with its next modification,
 * and is waited for until it is committed. Leaves the fence at ver + 1.
 */
static void
vts_fence_started(struct io_test_args *args, uint32_t ver)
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
	assert_true(vos_dtx_fence_busy(coh, NULL));

	/* the second modification uses another dkey, not to hide the first one */
	memcpy(dkey2_buf, dkey_buf, sizeof(dkey2_buf));
	dkey2_buf[0] ^= 0x1;
	d_iov_set(&dkey2, dkey2_buf, dkey.iov_len);
	dth->dth_op_seq = 2;
	rc = vos_obj_update_ex(coh, args->oid, 0 /* epoch comes from dth */, 0, 0, &dkey2, 1, &iod,
			       NULL, &sgl, dth);
	assert_rc_equal(rc, 0);
	vts_dtx_end(dth);
	/* prepared */
	assert_true(vos_dtx_fence_busy(coh, NULL));

	rc = vos_dtx_commit(coh, &xid, 1, false, NULL);
	assert_rc_equal(rc, 1);
	assert_false(vos_dtx_fence_busy(coh, NULL));
	assert_true(vts_dtx_act_empty(coh));
	vts_fence_check_data(args, &dkey, &iod, &sgl, &val_iov, update_buf, true);
	vts_fence_check_data(args, &dkey2, &iod, &sgl, &val_iov, update_buf, true);
}

#if FAULT_INJECTION
/*
 * The fence is set while a DTX with pool map version \a ver begins its local TX, after the
 * fence was checked (umem_tx_begin() may yield): the DTX is rejected before it modifies
 * anything, and its local TX is ended. Leaves the fence at ver + 2. The fence is moved by
 * DAOS_VOS_TX_BEGIN_FENCE: only with fault injection.
 */
static void
vts_fence_tx_begin(struct io_test_args *args, uint32_t ver)
{
	struct vos_pool *pool = vos_hdl2pool(args->ctx.tc_po_hdl);
	daos_iod_t       iod  = {0};
	d_sg_list_t      sgl  = {0};
	daos_recx_t      rex  = {0};
	daos_key_t       dkey;
	daos_key_t       akey;
	d_iov_t          val_iov;
	d_iov_t          dkey_iov;
	uint64_t         epoch;
	uint64_t         dkey_hash;
	char             dkey_buf[UPDATE_DKEY_SIZE];
	char             akey_buf[UPDATE_AKEY_SIZE];
	char             update_buf[UPDATE_BUF_SIZE];
	daos_handle_t    coh = args->ctx.tc_co_hdl;
	int              i;
	int              rc;

	vts_dtx_prep_update(args, &val_iov, &dkey_iov, &dkey, dkey_buf, &akey, akey_buf, &iod, &sgl,
			    &rex, update_buf, UPDATE_BUF_SIZE, UPDATE_REC_SIZE, &dkey_hash, &epoch,
			    false);

	/* i == 1: a distributed transaction */
	for (i = 0; i < 2; i++) {
		/* The DTX passes the first check of the fence. */
		assert_true(pool->vp_mod_fence_ver <= ver + i);
		daos_fail_value_set(ver + i + 1);
		daos_fail_loc_set(DAOS_VOS_TX_BEGIN_FENCE | DAOS_FAIL_ONCE);
		rc = vts_fence_update(args, coh, epoch, dkey_hash, ver + i, i == 1, &dkey, &iod,
				      &sgl);
		daos_fail_loc_set(0);
		daos_fail_value_set(0);
		assert_rc_equal(rc, i == 1 ? -DER_TX_RESTART : -DER_STALE);
		assert_int_equal(pool->vp_mod_fence_ver, ver + i + 1);
		assert_false(vos_dtx_fence_busy(coh, NULL));
		assert_true(vts_dtx_act_empty(coh));
		vts_fence_check_data(args, &dkey, &iod, &sgl, &val_iov, update_buf, false);
	}

	/* No local TX is left open: the same update with the new pool map version is stored. */
	rc = vts_fence_update(args, coh, d_hlc_get(), dkey_hash, ver + 2, false, &dkey, &iod, &sgl);
	assert_rc_equal(rc, 0);
	vts_fence_check_data(args, &dkey, &iod, &sgl, &val_iov, update_buf, true);
}
#endif /* FAULT_INJECTION */

/* Modification fence: a DTX of an older pool map which is active when the fence is set */
static void
dtx_23(void **state)
{
	struct io_test_args *args = *state;

	vts_fence_active(args, 9, false);
	vts_fence_active(args, 12, true);
	vts_fence_started(args, 13);
#if FAULT_INJECTION
	vts_fence_tx_begin(args, 14);
#endif
}

/*
 * vos_dtx_fence_modifying() against the entries which are active when the fence is set. Uses
 * the pool map versions ver to ver + 3, and leaves the fence at ver + 3.
 */
static void
vts_fence_modifying(struct io_test_args *args, uint32_t ver)
{
	struct vos_dtx_blocker blocker = {0};
	struct dtx_handle     *dth     = NULL;
	struct dtx_id          xid;
	daos_iod_t             iod = {0};
	d_sg_list_t            sgl = {0};
	daos_recx_t            rex = {0};
	daos_key_t             dkey;
	daos_key_t             dkey2;
	daos_key_t             akey;
	d_iov_t                val_iov;
	d_iov_t                dkey_iov;
	uint64_t               epoch;
	uint64_t               dkey_hash;
	char                   dkey_buf[UPDATE_DKEY_SIZE];
	char                   dkey2_buf[UPDATE_DKEY_SIZE];
	char                   akey_buf[UPDATE_AKEY_SIZE];
	char                   update_buf[UPDATE_BUF_SIZE];
	daos_handle_t          coh = args->ctx.tc_co_hdl;
	int                    rc;

	vts_dtx_prep_update(args, &val_iov, &dkey_iov, &dkey, dkey_buf, &akey, akey_buf, &iod, &sgl,
			    &rex, update_buf, UPDATE_BUF_SIZE, UPDATE_REC_SIZE, &dkey_hash, &epoch,
			    false);

	/* 1. An older DTX which has not started its local TX: it will be rejected. */
	rc = vts_dtx_begin_ver(&args->oid, coh, epoch, dkey_hash, ver, false, &dth);
	assert_rc_equal(rc, 0);
	vos_pool_mod_fence_set(args->ctx.tc_po_hdl, ver + 1);
	assert_true(vos_dtx_fence_busy(coh, NULL));
	assert_false(vos_dtx_fence_modifying(coh, NULL));
	rc = io_test_obj_update(args, epoch, 0, &dkey, &iod, &sgl, dth, false);
	assert_rc_equal(rc, -DER_STALE);
	vos_dtx_cleanup(dth, true);
	vts_dtx_end(dth);
	assert_true(vts_dtx_act_empty(coh));

	/* 2. A DTX which the fence does not reject, and has not started its local TX. */
	epoch = d_hlc_get();
	rc    = vts_dtx_begin_ver(&args->oid, coh, epoch, dkey_hash, ver + 2, false, &dth);
	assert_rc_equal(rc, 0);
	xid = dth->dth_xid;
	vos_pool_mod_fence_set(args->ctx.tc_po_hdl, ver + 2);
	assert_true(vos_dtx_fence_modifying(coh, &blocker));
	assert_memory_equal(&blocker.vdb_xid, &xid, sizeof(xid));
	assert_int_equal(blocker.vdb_ver, ver + 2);
	assert_int_equal(blocker.vdb_state, 0);
	rc = io_test_obj_update(args, epoch, 0, &dkey, &iod, &sgl, dth, false);
	assert_rc_equal(rc, 0);
	vts_dtx_end(dth);
	/* Prepared and idle: still to be resolved, but it does not modify anymore. */
	assert_true(vos_dtx_fence_busy(coh, &blocker));
	assert_int_equal(blocker.vdb_state, VOS_DTX_BLOCKER_PREPARED);
	assert_false(vos_dtx_fence_modifying(coh, NULL));
	rc = vos_dtx_commit(coh, &xid, 1, false, NULL);
	assert_rc_equal(rc, 1);
	assert_false(vos_dtx_fence_busy(coh, NULL));
	assert_false(vos_dtx_fence_modifying(coh, NULL));

	/* 3. An older DTX whose local TX has started: it goes on. */
	epoch = d_hlc_get();
	rc    = vts_dtx_begin_ver(&args->oid, coh, epoch, dkey_hash, ver + 2, false, &dth);
	assert_rc_equal(rc, 0);
	xid = dth->dth_xid;
	/* two modifications, as vts_dtx_begin_ex() */
	dth->dth_epoch_bound      = epoch;
	dth->dth_modification_cnt = 2;
	assert_rc_equal(vos_dtx_rsrvd_init(dth), 0);
	memcpy(dkey2_buf, dkey_buf, sizeof(dkey2_buf));
	dkey2_buf[0] ^= 0x1;
	d_iov_set(&dkey2, dkey2_buf, dkey.iov_len);
	rc = vos_obj_update_ex(coh, args->oid, 0 /* epoch comes from dth */, 0, 0, &dkey2, 1, &iod,
			       NULL, &sgl, dth);
	assert_rc_equal(rc, 0);
	assert_int_equal(dth->dth_local_tx_started, 1);
	vos_pool_mod_fence_set(args->ctx.tc_po_hdl, ver + 3);
	assert_true(vos_dtx_fence_modifying(coh, &blocker));
	assert_memory_equal(&blocker.vdb_xid, &xid, sizeof(xid));
	assert_int_equal(blocker.vdb_ver, ver + 2);
	dth->dth_op_seq = 2;
	rc = vos_obj_update_ex(coh, args->oid, 0 /* epoch comes from dth */, 0, 0, &dkey, 1, &iod,
			       NULL, &sgl, dth);
	assert_rc_equal(rc, 0);
	vts_dtx_end(dth);
	assert_true(vos_dtx_fence_busy(coh, NULL));
	assert_false(vos_dtx_fence_modifying(coh, NULL));
	rc = vos_dtx_commit(coh, &xid, 1, false, NULL);
	assert_rc_equal(rc, 1);
	assert_false(vos_dtx_fence_busy(coh, NULL));
	assert_true(vts_dtx_act_empty(coh));
}

/* Modification fence: the active DTXs which still modify the container */
static void
dtx_25(void **state)
{
	struct io_test_args *args = *state;

	/* No fence yet */
	assert_false(vos_dtx_fence_modifying(args->ctx.tc_co_hdl, NULL));
	vts_fence_modifying(args, 20);
}

/* A single value update on its own object, for the tests of the entries ahead of the fence */
struct vts_fupd {
	struct dtx_id   fu_xid;
	daos_unit_oid_t fu_oid;
	daos_iod_t      fu_iod;
	d_sg_list_t     fu_sgl;
	daos_recx_t     fu_rex;
	daos_key_t      fu_dkey;
	daos_key_t      fu_akey;
	d_iov_t         fu_val_iov;
	d_iov_t         fu_dkey_iov;
	uint64_t        fu_epoch;
	uint64_t        fu_dkey_hash;
	char            fu_dkey_buf[UPDATE_DKEY_SIZE];
	char            fu_akey_buf[UPDATE_AKEY_SIZE];
	char            fu_update_buf[UPDATE_BUF_SIZE];
};

/* \a fu points to its own buffers: it must not be copied. */
static void
vts_fupd_init(struct io_test_args *args, struct vts_fupd *fu)
{
	memset(fu, 0, sizeof(*fu));
	vts_dtx_prep_update(args, &fu->fu_val_iov, &fu->fu_dkey_iov, &fu->fu_dkey, fu->fu_dkey_buf,
			    &fu->fu_akey, fu->fu_akey_buf, &fu->fu_iod, &fu->fu_sgl, &fu->fu_rex,
			    fu->fu_update_buf, UPDATE_BUF_SIZE, UPDATE_REC_SIZE, &fu->fu_dkey_hash,
			    &fu->fu_epoch, false);
	fu->fu_oid = dts_unit_oid_gen(args->otype, 0);
}

/* Start the DTX of the update with pool map version \a ver: it is in the active DTX table. */
static struct dtx_handle *
vts_fupd_begin(struct io_test_args *args, struct vts_fupd *fu, uint32_t ver)
{
	struct dtx_handle *dth = NULL;
	int                rc;

	fu->fu_epoch = d_hlc_get();
	rc = vts_dtx_begin_ver(&fu->fu_oid, args->ctx.tc_co_hdl, fu->fu_epoch, fu->fu_dkey_hash,
			       ver, false, &dth);
	assert_rc_equal(rc, 0);
	fu->fu_xid = dth->dth_xid;

	return dth;
}

static int
vts_fupd_update(struct io_test_args *args, struct vts_fupd *fu, struct dtx_handle *dth)
{
	return vos_obj_update_ex(args->ctx.tc_co_hdl, fu->fu_oid, 0 /* epoch comes from dth */, 0,
				 0, &fu->fu_dkey, 1, &fu->fu_iod, NULL, &fu->fu_sgl, dth);
}

/* The update is stored and its DTX is prepared, with nobody handling it anymore. */
static void
vts_fupd_prepared(struct io_test_args *args, struct vts_fupd *fu, uint32_t ver)
{
	struct dtx_handle *dth = vts_fupd_begin(args, fu, ver);
	int                rc;

	rc = vts_fupd_update(args, fu, dth);
	assert_rc_equal(rc, 0);
	vts_dtx_end(dth);
}

/* The DTX of the update is rejected by the fence: end it as dtx_end() does. */
static void
vts_fupd_rejected(struct io_test_args *args, struct vts_fupd *fu, struct dtx_handle *dth)
{
	int rc;

	assert_int_equal(dth->dth_local_tx_started, 0);
	vos_dtx_cleanup(dth, true);
	assert_null(dth->dth_ent);
	vts_dtx_end(dth);
	rc = vos_dtx_check(args->ctx.tc_co_hdl, &fu->fu_xid, NULL, NULL, NULL, DCI_DEFAULT);
	assert_rc_equal(rc, -DER_NONEXIST);
}

static void
vts_fupd_check(struct io_test_args *args, struct vts_fupd *fu, bool exist)
{
	daos_unit_oid_t saved = args->oid;

	args->oid = fu->fu_oid;
	vts_fence_check_data(args, &fu->fu_dkey, &fu->fu_iod, &fu->fu_sgl, &fu->fu_val_iov,
			     fu->fu_update_buf, exist);
	args->oid = saved;
}

/* Discard the object of the update, as the discard of a target to be reintegrated does. */
static void
vts_fupd_discard(struct io_test_args *args, struct vts_fupd *fu)
{
	daos_epoch_range_t epr = {0, DAOS_EPOCH_MAX};
	int                rc;

	rc = vos_discard(args->ctx.tc_co_hdl, &fu->fu_oid, &epr, NULL, NULL);
	assert_rc_equal(rc, 0);
}

enum {
	FU_COMMITTED = 0, /* committed before the fence */
	FU_PREPARED,      /* prepared and idle when the fence is set */
	FU_CHECKED,       /* the same, with an older pool map, checked by a newer leader */
	FU_STARTED,       /* its local TX is running when the fence is set */
	FU_BEGIN,         /* in the table when the fence is set, modifies afterwards */
	FU_LATE,          /* with an older pool map, added to the table behind the fence */
	FU_COMMITTABLE,   /* prepared, the leader has decided to commit it */
	FU_PARTIAL,       /* partially committed, then the container is opened again */
	FU_ORPHAN,        /* prepared and marked as orphan */
	FU_CORRUPTED,     /* prepared and marked as corrupted */
	FU_NEWER,         /* prepared before the fence is set, with the version of the fence */
	FU_NR,
};

/*
 * Modification fence: the DTX entries ahead of the fence in a container whose data is to be
 * discarded, on a target which is excluded: nobody else resolves them there.
 * 1. The fence is set to \a ver + 1.
 * 2. Wait until none of them modifies the container anymore.
 * 3. Commit those which are committable or partially committed, abort the other ones which
 *    are prepared and idle. Fail for one which is corrupted.
 * 4. Discard, once none of them is left.
 * 5. None is there afterwards.
 */
static void
dtx_26(void **state)
{
	struct io_test_args   *args = *state;
	daos_handle_t          coh  = args->ctx.tc_co_hdl;
	const uint32_t         ver  = 30;
	struct vts_fupd        fu[FU_NR];
	struct vts_fupd       *bulk;
	const int              bulk_nr = VOS_DTX_FENCE_RESOLVE_MAX;
	struct dtx_handle     *dth;
	struct dtx_handle     *dth_started;
	struct dtx_handle     *dth_begin;
	struct dtx_handle     *dth_late;
	struct vos_dtx_blocker blocker = {0};
	daos_key_t             dkey2;
	char                   dkey2_buf[UPDATE_DKEY_SIZE];
	uint32_t               fence_ver;
	int                    i;
	int                    rc;

	for (i = 0; i < FU_NR; i++)
		vts_fupd_init(args, &fu[i]);

	/* It is still prepared after the container is opened again, and counts as ahead. */
	vts_fupd_prepared(args, &fu[FU_PARTIAL], ver);
	rc = vos_dtx_commit(coh, &fu[FU_PARTIAL].fu_xid, 1, true /* keep_act */, NULL);
	assert_rc_equal(rc, 0);
	rc = vts_ctx_reopen(&args->ctx);
	assert_rc_equal(rc, 0);
	coh = args->ctx.tc_co_hdl;
	/* As the engine does when it opens the container, for vos_dtx_check() below. */
	do {
		rc = vos_dtx_cmt_reindex(coh);
	} while (rc == 0);
	assert_rc_equal(rc, 1);
	assert_rc_equal(vos_dtx_fence_resolve(coh, NULL), -DER_NO_PERM);

	vts_fupd_prepared(args, &fu[FU_COMMITTED], ver);
	rc = vos_dtx_commit(coh, &fu[FU_COMMITTED].fu_xid, 1, false, NULL);
	assert_rc_equal(rc, 1);
	vts_fupd_check(args, &fu[FU_COMMITTED], true);

	vts_fupd_prepared(args, &fu[FU_PREPARED], ver);

	/* A leader with the pool map of \a ver has checked this one during its DTX resync. */
	dth = vts_fupd_begin(args, &fu[FU_CHECKED], ver - 1);
	rc  = vts_fupd_update(args, &fu[FU_CHECKED], dth);
	assert_rc_equal(rc, 0);
	((struct vos_dtx_act_ent *)dth->dth_ent)->dae_known_max_version = ver;
	vts_dtx_end(dth);

	vts_fupd_prepared(args, &fu[FU_ORPHAN], ver);
	rc = vos_dtx_set_flags(coh, &fu[FU_ORPHAN].fu_xid, 1, DTE_ORPHAN);
	assert_rc_equal(rc, 0);

	dth = vts_fupd_begin(args, &fu[FU_COMMITTABLE], ver);
	rc  = vts_fupd_update(args, &fu[FU_COMMITTABLE], dth);
	assert_rc_equal(rc, 0);
	vos_dtx_mark_committable(dth);
	vts_dtx_end(dth);

	/* As many prepared entries as one call of vos_dtx_fence_resolve() resolves. */
	D_ALLOC_ARRAY(bulk, bulk_nr);
	assert_non_null(bulk);
	for (i = 0; i < bulk_nr; i++) {
		vts_fupd_init(args, &bulk[i]);
		vts_fupd_prepared(args, &bulk[i], ver);
	}

	vts_fupd_prepared(args, &fu[FU_CORRUPTED], ver);
	rc = vos_dtx_set_flags(coh, &fu[FU_CORRUPTED].fu_xid, 1, DTE_CORRUPTED);
	assert_rc_equal(rc, 0);

	/* Its pool map is newer than the one the fence is going to be set for. */
	vts_fupd_prepared(args, &fu[FU_NEWER], ver + 1);

	/* The first of its two modifications is done: as vts_dtx_begin_ex(). */
	dth_started                       = vts_fupd_begin(args, &fu[FU_STARTED], ver);
	dth_started->dth_epoch_bound      = fu[FU_STARTED].fu_epoch;
	dth_started->dth_modification_cnt = 2;
	assert_rc_equal(vos_dtx_rsrvd_init(dth_started), 0);
	rc = vts_fupd_update(args, &fu[FU_STARTED], dth_started);
	assert_rc_equal(rc, 0);
	assert_int_equal(dth_started->dth_local_tx_started, 1);

	/*
	 * 1. Set the fence. This DTX is in the table already and modifies only now: it is
	 * rejected, so step 2 has not to wait for it. The fence being set while the local TX
	 * begins is in VOS523: with pmem that local TX would nest in the one which is running
	 * here.
	 */
	dth_begin = vts_fupd_begin(args, &fu[FU_BEGIN], ver);
	vos_pool_mod_fence_set(args->ctx.tc_po_hdl, ver + 1);
	rc = vts_fupd_update(args, &fu[FU_BEGIN], dth_begin);
	assert_rc_equal(rc, -DER_STALE);

	/* 2. Only the DTX whose local TX is running is waited for; nothing is resolved yet. */
	assert_true(vos_dtx_fence_modifying(coh, &blocker));
	assert_memory_equal(&blocker.vdb_xid, &fu[FU_STARTED].fu_xid, sizeof(blocker.vdb_xid));
	memset(&blocker, 0, sizeof(blocker));
	assert_rc_equal(vos_dtx_fence_resolve(coh, &blocker), -DER_BUSY);
	assert_memory_equal(&blocker.vdb_xid, &fu[FU_STARTED].fu_xid, sizeof(blocker.vdb_xid));
	rc = vos_dtx_check(coh, &fu[FU_PREPARED].fu_xid, NULL, NULL, NULL, DCI_DEFAULT);
	assert_int_equal(rc, DTX_ST_PREPARED);
	memcpy(dkey2_buf, fu[FU_STARTED].fu_dkey_buf, sizeof(dkey2_buf));
	dkey2_buf[0] ^= 0x1;
	d_iov_set(&dkey2, dkey2_buf, fu[FU_STARTED].fu_dkey.iov_len);
	dth_started->dth_op_seq = 2;
	rc                      = vos_obj_update_ex(coh, fu[FU_STARTED].fu_oid, 0, 0, 0, &dkey2, 1,
						    &fu[FU_STARTED].fu_iod, NULL, &fu[FU_STARTED].fu_sgl, dth_started);
	assert_rc_equal(rc, 0);
	vts_dtx_end(dth_started);

	/* The rejected DTX is still in the table: it is not waited for. */
	assert_false(vos_dtx_fence_modifying(coh, NULL));
	vts_fupd_rejected(args, &fu[FU_BEGIN], dth_begin);
	vts_fupd_check(args, &fu[FU_BEGIN], false);

	/*
	 * 3. The entries which are prepared and idle are aborted with the version of the fence:
	 * it is above the pool map version of any DTX ahead of the fence, and of any leader
	 * which has checked one of them. An older version is refused for the entry that was
	 * checked. Those which are committable or partially committed cannot be aborted, with
	 * whatever version: they are committed.
	 */
	fence_ver = vos_hdl2pool(args->ctx.tc_po_hdl)->vp_mod_fence_ver;
	assert_int_equal(fence_ver, ver + 1);
	rc = vos_dtx_abort(coh, &fu[FU_CHECKED].fu_xid, fu[FU_CHECKED].fu_epoch, ver - 1);
	assert_rc_equal(rc, -DER_NO_PERM);
	rc = vos_dtx_abort(coh, &fu[FU_COMMITTABLE].fu_xid, fu[FU_COMMITTABLE].fu_epoch, fence_ver);
	assert_rc_equal(rc, -DER_NO_PERM);
	rc = vos_dtx_abort(coh, &fu[FU_PARTIAL].fu_xid, fu[FU_PARTIAL].fu_epoch, 0);
	assert_rc_equal(rc, -DER_NO_PERM);
	assert_true(vos_dtx_fence_busy(coh, &blocker));
	assert_memory_equal(&blocker.vdb_xid, &fu[FU_PARTIAL].fu_xid, sizeof(blocker.vdb_xid));
	assert_true(blocker.vdb_flags & DTE_PARTIAL_COMMITTED);

	/* One call resolves a bounded number of entries, for its caller to yield in between. */
	assert_int_equal(vts_dtx_act_count(coh), bulk_nr + 8);
	rc = vos_dtx_fence_resolve(coh, &blocker);
	assert_rc_equal(rc, -DER_AGAIN);
	assert_int_equal(vts_dtx_act_count(coh), 8);
	assert_true(vos_dtx_fence_busy(coh, NULL));
	/* The one which is orphan was aborted as the other ones. */
	rc = vos_dtx_check(coh, &fu[FU_ORPHAN].fu_xid, NULL, NULL, NULL, DCI_DEFAULT);
	assert_rc_equal(rc, -DER_NONEXIST);
	vts_fupd_check(args, &fu[FU_ORPHAN], false);

	/* The one which is corrupted is reported and left, with those behind it. */
	for (i = 0; i < 2; i++) {
		memset(&blocker, 0, sizeof(blocker));
		rc = vos_dtx_fence_resolve(coh, &blocker);
		assert_rc_equal(rc, -DER_DATA_LOSS);
		assert_memory_equal(&blocker.vdb_xid, &fu[FU_CORRUPTED].fu_xid,
				    sizeof(blocker.vdb_xid));
		assert_true(blocker.vdb_flags & DTE_CORRUPTED);
		assert_int_equal(vts_dtx_act_count(coh), 3);
	}
	rc = vos_dtx_check(coh, &fu[FU_CORRUPTED].fu_xid, NULL, NULL, NULL, DCI_DEFAULT);
	assert_int_equal(rc, DTX_ST_CORRUPTED);
	/* What to do with it is not decided here: get it out of the way of this test. */
	rc = vos_dtx_abort(coh, &fu[FU_CORRUPTED].fu_xid, fu[FU_CORRUPTED].fu_epoch, fence_ver);
	assert_rc_equal(rc, 0);

	/*
	 * The entry which is ahead of the fence with the version of the fence is not aborted,
	 * however often it is tried: the fence is outdated. Its caller tells that from the
	 * version which is reported, and does not wait for it.
	 */
	for (i = 0; i < 2; i++) {
		memset(&blocker, 0, sizeof(blocker));
		rc = vos_dtx_fence_resolve(coh, &blocker);
		assert_rc_equal(rc, -DER_BUSY);
		assert_memory_equal(&blocker.vdb_xid, &fu[FU_NEWER].fu_xid,
				    sizeof(blocker.vdb_xid));
		assert_int_equal(blocker.vdb_state, VOS_DTX_BLOCKER_PREPARED);
		assert_true(blocker.vdb_ver >= fence_ver);
		assert_int_equal(vts_dtx_act_count(coh), 2);
	}
	assert_false(vos_dtx_fence_modifying(coh, NULL));
	rc = vos_dtx_check(coh, &fu[FU_NEWER].fu_xid, NULL, NULL, NULL, DCI_DEFAULT);
	assert_int_equal(rc, DTX_ST_PREPARED);
	vts_fupd_check(args, &fu[FU_STARTED], false);

	/* With a newer fence, as the next attempt sets it, it is resolved as the other ones. */
	vos_pool_mod_fence_set(args->ctx.tc_po_hdl, fence_ver + 1);
	rc = vos_dtx_fence_resolve(coh, &blocker);
	assert_rc_equal(rc, 0);
	vts_fupd_check(args, &fu[FU_NEWER], false);
	assert_false(vos_dtx_fence_busy(coh, NULL));
	vts_fupd_check(args, &bulk[0], false);
	vts_fupd_check(args, &bulk[bulk_nr - 1], false);
	D_FREE(bulk);
	vts_fupd_check(args, &fu[FU_COMMITTABLE], true);
	vts_fupd_check(args, &fu[FU_PARTIAL], true);
	assert_true(vts_dtx_act_empty(coh));
	vts_fupd_check(args, &fu[FU_PREPARED], false);
	vts_fupd_check(args, &fu[FU_CHECKED], false);
	vts_fupd_check(args, &fu[FU_STARTED], false);

	/*
	 * A DTX with an older pool map can still be added to the table behind the fence. It is
	 * not one of the entries ahead of the fence, and it modifies nothing.
	 */
	dth_late = vts_fupd_begin(args, &fu[FU_LATE], ver);
	assert_false(vts_dtx_act_empty(coh));
	assert_false(vos_dtx_fence_busy(coh, NULL));
	assert_false(vos_dtx_fence_modifying(coh, NULL));

	/* 4. Discard. */
	for (i = 0; i < FU_NR; i++)
		vts_fupd_discard(args, &fu[i]);

	/* 5. Nothing is ahead of the fence, and the late DTX did not get in. */
	assert_rc_equal(vos_dtx_fence_resolve(coh, NULL), 0);
	rc = vts_fupd_update(args, &fu[FU_LATE], dth_late);
	assert_rc_equal(rc, -DER_STALE);
	vts_fupd_rejected(args, &fu[FU_LATE], dth_late);
	assert_true(vts_dtx_act_empty(coh));
	for (i = 0; i < FU_NR; i++)
		vts_fupd_check(args, &fu[i], false);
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
    {"VOS521: Modification fence rejects the update of an older pool map", dtx_21, NULL,
     dtx_tst_teardown},
    {"VOS522: Modification fence waits for the DTX which is active", dtx_22, NULL,
     dtx_tst_teardown},
    {"VOS523: Modification fence and a DTX which is active when it is set", dtx_23, NULL,
     dtx_tst_teardown},
    {"VOS524: Local stable epoch is below the DTX entries which are not resolved", dtx_24, NULL,
     dtx_lse_teardown},
    {"VOS525: Modification fence and the DTXs which still modify", dtx_25, NULL, dtx_tst_teardown},
    {"VOS526: Modification fence and the discard of a container", dtx_26, NULL, dtx_tst_teardown},
    {"VOS527: Local stable epoch and a DTX entry whose epoch is renewed", dtx_27, NULL,
     dtx_lse_teardown},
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
