/**
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
/**
 * DTX tests for the VOS modification fence, see vos_pool_mod_fence_set()
 */
#define D_LOGFAC DD_FAC(tests)

#include <stddef.h>
#include <stdbool.h>
#include <uuid/uuid.h>
#include <daos_types.h>
#include <daos/object.h>

#include "vts_io.h"
#include "dts_utils.h"
#include "dtx_internal.h"

#define FENCE_VER_OLD 9
#define FENCE_VER     10

static void
fence_epoch(struct dtx_epoch *epoch)
{
	epoch->oe_value = d_hlc_get();
	epoch->oe_first = epoch->oe_value;
	epoch->oe_flags = 0;
}

/*
 * A DTX with an older pool map cannot start behind the fence. With more than one modification
 * the handle has allocated arrays by then: run with memcheck to see that they are freed.
 */
static void
ut_fence_begin(void **state)
{
	struct io_test_args      *arg = *state;
	struct dts_local_args    *la  = arg->custom;
	daos_handle_t             coh = arg->ctx.tc_co_hdl;
	struct dtx_leader_handle *dlh = NULL;
	struct dtx_handle        *dth = NULL;
	struct dtx_epoch          epoch;
	struct dtx_id             dti;
	int                       i;
	int                       rc;

	dts_print_start_message();

	vos_pool_mod_fence_set(arg->ctx.tc_po_hdl, FENCE_VER);

	for (i = 0; i < 3; i++) {
		daos_dti_gen_unique(&dti);
		fence_epoch(&epoch);

		rc = dtx_begin(coh, &dti, &epoch, 2, FENCE_VER_OLD, &la->oid, NULL, 0, 0, NULL,
			       &dth);
		assert_rc_equal(rc, -DER_STALE);

		rc = dtx_begin(coh, &dti, &epoch, 2, FENCE_VER_OLD, &la->oid, NULL, 0, DTX_DIST,
			       NULL, &dth);
		assert_rc_equal(rc, -DER_TX_RESTART);

		rc = dtx_leader_begin(coh, &dti, &epoch, 2, FENCE_VER_OLD, &la->oid, NULL, 0, NULL,
				      0, 0, NULL, NULL, &dlh);
		assert_rc_equal(rc, -DER_STALE);

		assert_false(vos_dtx_has_epoch_le(coh, DAOS_EPOCH_MAX, NULL));
	}

	daos_dti_gen_unique(&dti);
	fence_epoch(&epoch);
	rc = dtx_begin(coh, &dti, &epoch, 2, FENCE_VER, &la->oid, NULL, 0, 0, NULL, &dth);
	assert_rc_equal(rc, 0);
	assert_true(vos_dtx_has_epoch_le(coh, epoch.oe_value, NULL));
	rc = dtx_end(dth, NULL, -DER_CANCELED);
	assert_rc_equal(rc, -DER_CANCELED);
	assert_false(vos_dtx_has_epoch_le(coh, DAOS_EPOCH_MAX, NULL));
}

/*
 * A DTX with pool map version \a ver renews its epoch behind the fence (ver + 1): it is
 * rejected and stores nothing, also when its handle is reused. Only a solo DTX renews its
 * epoch for real. The update which succeeds afterwards is never solo here: a solo DTX has to
 * be ended by dtx_leader_end(), which this fixture cannot do. VOS523 covers that.
 */
static void
fence_renew(void **state, bool solo, uint32_t ver, unsigned int dkey_id)
{
	struct io_test_args   *arg   = *state;
	struct dts_local_args *la    = arg->custom;
	daos_handle_t          coh   = arg->ctx.tc_co_hdl;
	struct dtx_handle     *dth   = NULL;
	uint32_t               flags = solo ? DTX_SOLO : 0;
	struct dtx_epoch       epoch;
	struct dtx_id          dti;
	char                   buf[BUF_SIZE] = "fence";
	int                    rc;

	dts_print_start_message();

	la->iod.iod_size = strlen(buf);
	d_iov_set(&la->sgl.sg_iovs[0], buf, la->iod.iod_size);

	daos_dti_gen_unique(&dti);
	fence_epoch(&epoch);
	rc = dtx_begin(coh, &dti, &epoch, 1, ver, &la->oid, NULL, 0, flags, NULL, &dth);
	assert_rc_equal(rc, 0);

	vos_pool_mod_fence_set(arg->ctx.tc_po_hdl, ver + 1);

	fence_epoch(&epoch);
	dtx_renew_epoch(&epoch, dth);
	assert_int_equal(dth->dth_epoch, epoch.oe_value);
	assert_int_equal(dth->dth_fence_rejected, 1);

	rc = dtx_handle_reinit(dth);
	assert_rc_equal(rc, 0);
	assert_int_equal(dth->dth_fence_rejected, 1);

	rc = dtx_sub_init(dth, &la->oid, 0);
	assert_rc_equal(rc, 0);
	rc = vos_obj_update_ex(coh, la->oid, 0 /* epoch comes from dth */, 0, 0, &la->dkey[dkey_id],
			       1, &la->iod, NULL, &la->sgl, dth);
	assert_rc_equal(rc, -DER_STALE);
	rc = dtx_end(dth, NULL, rc);
	assert_rc_equal(rc, -DER_STALE);
	assert_false(vos_dtx_has_epoch_le(coh, DAOS_EPOCH_MAX, NULL));
	/* read at an epoch after the rejected update */
	la->epoch = d_hlc_get();
	DTS_FETCH_NON_EXISTING(coh, la, dkey_id);

	/* a new DTX with the new pool map stores the same update */
	daos_dti_gen_unique(&dti);
	fence_epoch(&epoch);
	rc = dtx_begin(coh, &dti, &epoch, 1, ver + 1, &la->oid, NULL, 0, 0, NULL, &dth);
	assert_rc_equal(rc, 0);
	assert_int_equal(dth->dth_fence_rejected, 0);
	/* the fetch above set the size to zero */
	la->iod.iod_size = strlen(buf);

	rc = dtx_sub_init(dth, &la->oid, 0);
	assert_rc_equal(rc, 0);
	rc = vos_obj_update_ex(coh, la->oid, 0 /* epoch comes from dth */, 0, 0, &la->dkey[dkey_id],
			       1, &la->iod, NULL, &la->sgl, dth);
	assert_rc_equal(rc, 0);
	rc = dtx_end(dth, NULL, 0);
	assert_rc_equal(rc, 0);
	/* the DTX is prepared */
	rc = vos_dtx_commit(coh, &dti, 1, false, NULL);
	assert_rc_equal(rc, 1);
	assert_false(vos_dtx_has_epoch_le(coh, DAOS_EPOCH_MAX, NULL));
	la->epoch = d_hlc_get();
	DTS_FETCH_EXISTING(coh, la, dkey_id, buf);
}

static void
ut_fence_renew(void **state)
{
	fence_renew(state, false, FENCE_VER_OLD, DKEY_ID0);
	/* the fence is at FENCE_VER now */
	fence_renew(state, true, FENCE_VER, DKEY_ID1);
}

static const struct CMUnitTest fence_tests_all[] = {
    BASIC_UT(700, "DTX is not started behind the modification fence", ut_fence_begin),
    BASIC_UT(701, "DTX renews its epoch behind the modification fence", ut_fence_renew),
};

int
run_fence_tests(const char *cfg)
{
	const char *test_name = "Modification fence";

	dts_global_init();

	return cmocka_run_group_tests_name(test_name, fence_tests_all, setup_io, teardown_io);
}
