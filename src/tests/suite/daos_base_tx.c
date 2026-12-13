/**
 * (C) Copyright 2019-2024 Intel Corporation.
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
/**
 * This file is part of daos
 *
 * tests/suite/daos_base_tx.c
 */
#define D_LOGFAC	DD_FAC(tests)

#include "daos_test.h"
#include "daos_iotest.h"
#include <daos/dtx.h>

static int dts_dtx_class	= OC_RP_3G1;
static int dts_dtx_replica_cnt	= 3;
static int dts_dtx_iosize	= 64;
static const char *dts_dtx_dkey	= "dtx_io dkey";
static const char *dts_dtx_akey	= "dtx_io akey";

static void
dtx_set_fail_loc(test_arg_t *arg, uint64_t fail_loc)
{
	par_barrier(PAR_COMM_WORLD);
	if (arg->myrank == 0)
		daos_debug_set_params(arg->group, -1, DMG_KEY_FAIL_LOC,
				     fail_loc, 0, NULL);
	par_barrier(PAR_COMM_WORLD);
}

static void
dtx_check_replicas(const char *dkey, const char *akey, const char *msg,
		   const char *update_buf, daos_size_t size, struct ioreq *req)
{
	char	*fetch_buf = NULL;
	int	 i;

	if (size != 0) {
		assert_non_null(update_buf);
		D_ALLOC(fetch_buf, size);
		assert_non_null(fetch_buf);
	}

	/* Require to fetch from specified replica. */
	daos_fail_loc_set(DAOS_OBJ_SPECIAL_SHARD | DAOS_FAIL_ALWAYS);

	for (i = 0; i < dts_dtx_replica_cnt; i++) {
		memset(fetch_buf, 0, size);

		/* Fetch from the replica_i. */
		daos_fail_value_set(i);
		lookup_single(dkey, akey, 0, fetch_buf, size,
			      DAOS_TX_NONE, req);
		print_message("%s: rep %d, result %d, size %lu/%lu\n",
			      msg, i, req->result, size, req->iod[0].iod_size);

		assert_int_equal(req->iod[0].iod_size, size);
		if (fetch_buf != NULL)
			assert_memory_equal(update_buf, fetch_buf, size);
	}

	daos_fail_loc_set(0);

	if (fetch_buf != NULL)
		D_FREE(fetch_buf);
}

static void
dtx_io_test_succ(void **state, daos_iod_type_t iod_type)
{
	test_arg_t	*arg = *state;
	char		*update_buf;
	const char	*dkey = dts_dtx_dkey;
	const char	*akey = dts_dtx_akey;
	daos_obj_id_t	 oid;
	struct ioreq	 req;

	test_runnable_or_skip(arg, dts_dtx_replica_cnt);

	D_ALLOC(update_buf, dts_dtx_iosize);
	assert_non_null(update_buf);
	dts_buf_render(update_buf, dts_dtx_iosize);

	oid = daos_test_oid_gen(arg->coh, dts_dtx_class, 0, 0, arg->myrank);

	/* Synchronously commit the update. */
	arg->fail_loc = DAOS_DTX_COMMIT_SYNC | DAOS_FAIL_ALWAYS;
	arg->async = 0;
	ioreq_init(&req, arg->coh, oid, iod_type, arg);

	/** Insert */
	insert_single(dkey, akey, 0, update_buf, dts_dtx_iosize,
		      DAOS_TX_NONE, &req);
	dtx_check_replicas(dkey, akey, "update_succ", update_buf,
			   dts_dtx_iosize, &req);

	/* Synchronously commit the punch. */
	daos_fail_loc_set(DAOS_DTX_COMMIT_SYNC | DAOS_FAIL_ALWAYS);

	punch_dkey(dkey, DAOS_TX_NONE, &req);
	dtx_check_replicas(dkey, akey, "punch_succ", NULL, 0, &req);

	D_FREE(update_buf);
	ioreq_fini(&req);
}

static void
dtx_1(void **state)
{
	print_message("update/punch single value successfully\n");
	dtx_io_test_succ(state, DAOS_IOD_SINGLE);
}

static void
dtx_2(void **state)
{
	print_message("update/punch array value successfully\n");
	dtx_io_test_succ(state, DAOS_IOD_ARRAY);
}

static void
dtx_io_test_fail(void **state, uint64_t fail_loc)
{
	test_arg_t	*arg = *state;
	char		*update_buf1;
	char		*update_buf2;
	const char	*dkey = dts_dtx_dkey;
	const char	*akey = dts_dtx_akey;
	daos_obj_id_t	 oid;
	struct ioreq	 req;

	test_runnable_or_skip(arg, dts_dtx_replica_cnt);

	D_ALLOC(update_buf1, dts_dtx_iosize);
	assert_non_null(update_buf1);
	dts_buf_render(update_buf1, dts_dtx_iosize);

	D_ALLOC(update_buf2, dts_dtx_iosize / 2);
	assert_non_null(update_buf2);
	dts_buf_render(update_buf2, dts_dtx_iosize / 2);

	oid = daos_test_oid_gen(arg->coh, dts_dtx_class, 0, 0, arg->myrank);

	/* Synchronously commit the update_1. */
	arg->fail_loc = DAOS_DTX_COMMIT_SYNC | DAOS_FAIL_ALWAYS;
	arg->async = 0;
	ioreq_init(&req, arg->coh, oid, DAOS_IOD_SINGLE, arg);

	insert_single(dkey, akey, 0, update_buf1, dts_dtx_iosize,
		      DAOS_TX_NONE, &req);

	/* Fail the following update_2 on some replica(s). */
	dtx_set_fail_loc(arg, fail_loc);

	arg->expect_result = -DER_IO;
	insert_single(dkey, akey, 0, update_buf2, dts_dtx_iosize / 2,
		      DAOS_TX_NONE, &req);
	arg->expect_result = 0;
	dtx_check_replicas(dkey, akey, "update_fail", update_buf1,
			   dts_dtx_iosize, &req);

	arg->expect_result = -DER_IO;
	/* Fail the following punch on some replica(s). */
	punch_dkey(dkey, DAOS_TX_NONE, &req);
	arg->expect_result = 0;
	dtx_check_replicas(dkey, akey, "punch_fail", update_buf1,
			   dts_dtx_iosize, &req);

	dtx_set_fail_loc(arg, 0);

	D_FREE(update_buf1);
	D_FREE(update_buf2);
	ioreq_fini(&req);
}

static void
dtx_3(void **state)
{
	FAULT_INJECTION_REQUIRED();
	print_message("failed to update/punch on leader\n");
	dtx_io_test_fail(state, DAOS_DTX_LEADER_ERROR | DAOS_FAIL_ALWAYS);
}

static void
dtx_4(void **state)
{
	FAULT_INJECTION_REQUIRED();
	print_message("failed to update/punch on non-leader\n");
	dtx_io_test_fail(state, DAOS_DTX_NONLEADER_ERROR | DAOS_FAIL_ALWAYS);
}

static int
dtx_check_replicas_v2(const char *dkey, const char *akey, const char *msg,
		      const char *update_buf, daos_size_t size,
		      bool punch, struct ioreq *req)
{
	char	*fetch_buf = NULL;
	int	 count = 0;
	int	 i;

	assert_non_null(update_buf);
	D_ALLOC(fetch_buf, size);
	assert_non_null(fetch_buf);

	for (i = 0; i < dts_dtx_replica_cnt; i++) {
		memset(fetch_buf, 0, size);

		/* Fetch from the replica_i. */
		daos_fail_value_set(i);
		lookup_single(dkey, akey, 0, fetch_buf, size,
			      DAOS_TX_NONE, req);
		print_message("%s: rep %d, %d, size %lu/%lu\n",
			      msg, i, req->result, size, req->iod[0].iod_size);

		/* Leader replica will return the latest data. Non-leader may
		 * return -DER_INPROGRESS if not committed, or the latest data
		 * if related DTX has been committed asynchronously for retry.
		 */
		if (req->result == 0) {
			count++;
			assert_true(req->iod[0].iod_size == punch ? 0 : size);
			assert_memory_equal(update_buf, fetch_buf, size);
		} else {
			assert_rc_equal(req->result, -DER_INPROGRESS);
		}
	}

	daos_fail_value_set(0);

	if (fetch_buf != NULL)
		D_FREE(fetch_buf);

	return count;
}

static void
dtx_fetch_committable(void **state, bool punch)
{
	test_arg_t	*arg = *state;
	char		*update_buf1;
	char		*zero_buf;
	char		*update_buf2;
	const char	*dkey = dts_dtx_dkey;
	const char	*akey = dts_dtx_akey;
	daos_obj_id_t	 oid;
	struct ioreq	 req;
	int		 rc;

	test_runnable_or_skip(arg, dts_dtx_replica_cnt);

	D_ALLOC(update_buf1, dts_dtx_iosize);
	assert_non_null(update_buf1);
	dts_buf_render(update_buf1, dts_dtx_iosize);

	D_ALLOC(update_buf2, dts_dtx_iosize / 2);
	assert_non_null(update_buf2);
	dts_buf_render(update_buf2, dts_dtx_iosize / 2);

	D_ALLOC(zero_buf, dts_dtx_iosize);
	assert_non_null(zero_buf);

	oid = daos_test_oid_gen(arg->coh, dts_dtx_class, 0, 0, arg->myrank);

	/* Synchronously commit the 1st update. */
	arg->fail_loc = DAOS_DTX_COMMIT_SYNC | DAOS_FAIL_ALWAYS;
	arg->async = 0;
	ioreq_init(&req, arg->coh, oid, DAOS_IOD_SINGLE, arg);

	insert_single(dkey, akey, 0, update_buf1, dts_dtx_iosize,
		      DAOS_TX_NONE, &req);

	/* Asynchronously commit the 2nd modification. */
	daos_fail_loc_set(0);

	if (punch)
		punch_dkey(dkey, DAOS_TX_NONE, &req);
	else
		insert_single(dkey, akey, 0, update_buf2, dts_dtx_iosize / 2,
			      DAOS_TX_NONE, &req);

	/* Require to fetch from specified replica. */
	daos_fail_loc_set(DAOS_OBJ_SPECIAL_SHARD | DAOS_FAIL_ALWAYS);

	rc = dtx_check_replicas_v2(dkey, akey, "fetch_committable_1",
				   punch ? zero_buf : update_buf2,
				   dts_dtx_iosize / 2, punch, &req);
	/* At least leader will return the latest data. */
	assert_true(rc >= 1);

	/* Reset fail_loc, repeat fetch from any replica. If without specifying
	 * the replica, and if fetch from non-leader hits non-committed DTX, it
	 * will retry with leader, finally, the expected data will be returned
	 * from the leader replica.
	 */
	daos_fail_loc_set(0);

	rc = dtx_check_replicas_v2(dkey, akey, "fetch_committable_2",
				   punch ? zero_buf : update_buf2,
				   dts_dtx_iosize / 2, punch, &req);
	assert_int_equal(rc, dts_dtx_replica_cnt);

	D_FREE(zero_buf);
	D_FREE(update_buf1);
	D_FREE(update_buf2);
	ioreq_fini(&req);
}

static void
dtx_5(void **state)
{
	print_message("fetch with committable update\n");
	dtx_fetch_committable(state, false);
}

static void
dtx_6(void **state)
{
	print_message("fetch with committable punch\n");
	dtx_fetch_committable(state, true);
}

static void
dtx_modify_committable(void **state, bool committable_punch, bool sync_update)
{
	test_arg_t	*arg = *state;
	char		*update_buf1;
	char		*update_buf2;
	const char	*dkey = dts_dtx_dkey;
	const char	*akey = dts_dtx_akey;
	daos_obj_id_t	 oid;
	struct ioreq	 req;

	test_runnable_or_skip(arg, dts_dtx_replica_cnt);

	D_ALLOC(update_buf1, dts_dtx_iosize);
	assert_non_null(update_buf1);
	dts_buf_render(update_buf1, dts_dtx_iosize);

	D_ALLOC(update_buf2, dts_dtx_iosize / 2);
	assert_non_null(update_buf2);
	dts_buf_render(update_buf2, dts_dtx_iosize / 2);

	oid = daos_test_oid_gen(arg->coh, dts_dtx_class, 0, 0, arg->myrank);

	/* Synchronously commit the 1st update. */
	arg->fail_loc = DAOS_DTX_COMMIT_SYNC | DAOS_FAIL_ALWAYS;
	arg->async = 0;
	ioreq_init(&req, arg->coh, oid, DAOS_IOD_SINGLE, arg);

	insert_single(dkey, akey, 0, update_buf1, dts_dtx_iosize,
		      DAOS_TX_NONE, &req);

	/* Asynchronously commit the 2nd modification. */
	daos_fail_loc_set(0);

	if (committable_punch)
		punch_dkey(dkey, DAOS_TX_NONE, &req);
	else
		insert_single(dkey, akey, 0, update_buf2, dts_dtx_iosize / 2,
			      DAOS_TX_NONE, &req);

	/* Synchronously commit the 3rd modification. */
	daos_fail_loc_set(DAOS_DTX_COMMIT_SYNC | DAOS_FAIL_ALWAYS);

	if (sync_update) {
		dts_buf_render(update_buf1, dts_dtx_iosize / 4);
		insert_single(dkey, akey, 0, update_buf1, dts_dtx_iosize / 4,
			      DAOS_TX_NONE, &req);
		dtx_check_replicas(dkey, akey, "update_committable",
				   update_buf1, dts_dtx_iosize / 4, &req);
	} else {
		punch_dkey(dkey, DAOS_TX_NONE, &req);
		dtx_check_replicas(dkey, akey, "punch_committable", NULL,
				   0, &req);
	}

	D_FREE(update_buf1);
	D_FREE(update_buf2);
	ioreq_fini(&req);
}

static void
dtx_7(void **state)
{
	print_message("update with committable update DTX\n");
	dtx_modify_committable(state, false, true);
}

static void
dtx_8(void **state)
{
	print_message("punch with committable update DTX\n");
	dtx_modify_committable(state, false, false);
}

static void
dtx_9(void **state)
{
	print_message("update with committable punch DTX\n");
	dtx_modify_committable(state, true, true);
}

static void
dtx_batched_commit(void **state, int count)
{
	test_arg_t	*arg = *state;
	char		*update_buf;
	char		*ptr;
	const char	*dkey = dts_dtx_dkey;
	daos_obj_id_t	 oid;
	struct ioreq	 req;
	int		 size = count * 8;
	int		 rc;
	int		 i;

	test_runnable_or_skip(arg, dts_dtx_replica_cnt);

	D_ALLOC(update_buf, size);
	assert_non_null(update_buf);

	oid = daos_test_oid_gen(arg->coh, dts_dtx_class, 0, 0, arg->myrank);
	ioreq_init(&req, arg->coh, oid, DAOS_IOD_SINGLE, arg);

	for (i = 0; i < count; i++) {
		ptr = &update_buf[i * 8];
		dts_buf_render(ptr, 8);

		insert_single(dkey, ptr, 0, ptr, 8, DAOS_TX_NONE, &req);
	}

	if (count < DTX_THRESHOLD_COUNT) {
		print_message("Sleep %d seconds for DTX async batched commit\n",
			      DTX_COMMIT_THRESHOLD_AGE + 3);
		sleep(DTX_COMMIT_THRESHOLD_AGE + 3);
	}

	/* The beginning DTX_THRESHOLD_COUNT DTXs should has been committed.
	 * So fetching from any replica should get the same. Let's try some.
	 */
	for (i = 0; i < DTX_THRESHOLD_COUNT && i < count; i += 30) {
		ptr = &update_buf[i * 8];
		rc = dtx_check_replicas_v2(dkey, ptr, "batched_commit",
					   ptr, 8, false, &req);
		assert_int_equal(rc, dts_dtx_replica_cnt);
	}

	D_FREE(update_buf);
	ioreq_fini(&req);
}

static void
dtx_10(void **state)
{
	print_message("DTX batched commit with over conut threshold\n");
	dtx_batched_commit(state, DTX_THRESHOLD_COUNT + 8);
}

static void
dtx_11(void **state)
{
	print_message("DTX batched commit with over time threshold\n");
	dtx_batched_commit(state, DTX_THRESHOLD_COUNT / 8);
}

static void
dtx_handle_resend(void **state, uint64_t fail_loc, daos_oclass_id_t oclass)
{
	test_arg_t	*arg = *state;
	char		*update_buf;
	char		*fetch_buf;
	const char	*dkey = dts_dtx_dkey;
	const char	*akey = dts_dtx_akey;
	daos_obj_id_t	 oid;
	struct ioreq	 req;

	D_ALLOC(update_buf, dts_dtx_iosize);
	assert_non_null(update_buf);
	dts_buf_render(update_buf, dts_dtx_iosize);

	D_ALLOC(fetch_buf, dts_dtx_iosize);
	assert_non_null(fetch_buf);

	oid = daos_test_oid_gen(arg->coh, oclass, 0, 0, arg->myrank);

	ioreq_init(&req, arg->coh, oid, DAOS_IOD_ARRAY, arg);

	dtx_set_fail_loc(arg, fail_loc);

	/* verify update resend */
	insert_single(dkey, akey, 0, update_buf, dts_dtx_iosize,
		      DAOS_TX_NONE, &req);

	lookup_single(dkey, akey, 0, fetch_buf, dts_dtx_iosize, DAOS_TX_NONE,
		      &req);
	assert_int_equal(req.iod[0].iod_size, dts_dtx_iosize);
	assert_memory_equal(update_buf, fetch_buf, dts_dtx_iosize);

	/* verify punch resend */
	punch_dkey(dkey, DAOS_TX_NONE, &req);

	lookup_single(dkey, akey, 0, fetch_buf, dts_dtx_iosize, DAOS_TX_NONE,
		      &req);
	assert_int_equal(req.iod[0].iod_size, 0);

	dtx_set_fail_loc(arg, 0);

	D_FREE(update_buf);
	D_FREE(fetch_buf);
	ioreq_fini(&req);
}

static void
dtx_12(void **state)
{
	print_message("Resend with lost single replicated obj request\n");
	dtx_handle_resend(state, DAOS_DTX_LOST_RPC_REQUEST | DAOS_FAIL_ALWAYS,
			  OC_S1);
}

static void
dtx_13(void **state)
{
	print_message("Resend with lost single replicated obj reply\n");
	dtx_handle_resend(state, DAOS_DTX_LOST_RPC_REPLY | DAOS_FAIL_ALWAYS,
			  OC_S1);
}

static void
dtx_14(void **state)
{
	test_arg_t	*arg = *state;

	print_message("Resend with lost multiple replicated obj request\n");

	test_runnable_or_skip(arg, dts_dtx_replica_cnt);

	dtx_handle_resend(state, DAOS_DTX_LOST_RPC_REQUEST | DAOS_FAIL_ALWAYS,
			  dts_dtx_class);
}

static void
dtx_15(void **state)
{
	test_arg_t	*arg = *state;

	print_message("Resend with lost multiple replicated obj reply\n");

	test_runnable_or_skip(arg, dts_dtx_replica_cnt);

	dtx_handle_resend(state, DAOS_DTX_LOST_RPC_REPLY | DAOS_FAIL_ALWAYS,
			  dts_dtx_class);
}

static void
dtx_16(void **state)
{
	test_arg_t	*arg = *state;
	char		*update_buf;
	const char	*dkey = dts_dtx_dkey;
	const char	*akey = dts_dtx_akey;
	daos_obj_id_t	 oid;
	struct ioreq	 req;

	FAULT_INJECTION_REQUIRED();

	print_message("Resend after DTX aggregation\n");

	test_runnable_or_skip(arg, dts_dtx_replica_cnt);

	D_ALLOC(update_buf, dts_dtx_iosize);
	assert_non_null(update_buf);
	dts_buf_render(update_buf, dts_dtx_iosize);

	oid = daos_test_oid_gen(arg->coh, dts_dtx_class, 0, 0, arg->myrank);

	/* Synchronously commit the modification. */
	arg->fail_loc = DAOS_DTX_COMMIT_SYNC | DAOS_FAIL_ALWAYS;
	arg->async = 0;
	ioreq_init(&req, arg->coh, oid, DAOS_IOD_SINGLE, arg);

	insert_single(dkey, akey, 0, update_buf, dts_dtx_iosize,
		      DAOS_TX_NONE, &req);

	par_barrier(PAR_COMM_WORLD);
	if (arg->myrank == 0) {
		daos_debug_set_params(arg->group, -1, DMG_KEY_FAIL_NUM, 4, 0, NULL);
		daos_debug_set_params(arg->group, -1, DMG_KEY_FAIL_LOC,
				      DAOS_DTX_LONG_TIME_RESEND | DAOS_FAIL_SOME, 0, NULL);
	}
	par_barrier(PAR_COMM_WORLD);

	arg->expect_result = -DER_EP_OLD;
	punch_akey_with_flags(dkey, akey, DAOS_TX_NONE, &req, DAOS_COND_PUNCH);

	arg->expect_result = 0;
	punch_akey(dkey, "akey_non", DAOS_TX_NONE, &req);

	par_barrier(PAR_COMM_WORLD);
	if (arg->myrank == 0) {
		daos_debug_set_params(arg->group, -1, DMG_KEY_FAIL_LOC, 0, 0, NULL);
		daos_debug_set_params(arg->group, -1, DMG_KEY_FAIL_NUM, 0, 0, NULL);
	}
	par_barrier(PAR_COMM_WORLD);

	D_FREE(update_buf);
	ioreq_fini(&req);
}

static void
dtx_17(void **state)
{
	test_arg_t	*arg = *state;
	char		*update_buf;
	char		*fetch_buf;
	const char	*dkey = dts_dtx_dkey;
	const char	*akey1 = "akey-1";
	const char	*akey2 = "akey-2";
	daos_obj_id_t	 oid;
	struct ioreq	 req;

	print_message("DTX resync during open-close\n");

	test_runnable_or_skip(arg, dts_dtx_replica_cnt);

	D_ALLOC(update_buf, dts_dtx_iosize);
	assert_non_null(update_buf);
	dts_buf_render(update_buf, dts_dtx_iosize);

	D_ALLOC(fetch_buf, dts_dtx_iosize);
	assert_non_null(fetch_buf);

	oid = daos_test_oid_gen(arg->coh, dts_dtx_class, 0, 0, arg->myrank);

	ioreq_init(&req, arg->coh, oid, DAOS_IOD_ARRAY, arg);

	insert_single(dkey, akey1, 0, update_buf, dts_dtx_iosize,
		      DAOS_TX_NONE, &req);
	insert_single(dkey, akey2, 0, update_buf, dts_dtx_iosize,
		      DAOS_TX_NONE, &req);
	punch_akey(dkey, akey1, DAOS_TX_NONE, &req);

	par_barrier(PAR_COMM_WORLD);
	close_reopen_coh_oh(arg, &req, oid);

	lookup_single(dkey, akey1, 0, fetch_buf, dts_dtx_iosize, DAOS_TX_NONE,
		      &req);
	assert_int_equal(req.iod[0].iod_size, 0);

	lookup_single(dkey, akey2, 0, fetch_buf, dts_dtx_iosize, DAOS_TX_NONE,
		      &req);
	assert_int_equal(req.iod[0].iod_size, dts_dtx_iosize);
	assert_memory_equal(update_buf, fetch_buf, dts_dtx_iosize);

	D_FREE(update_buf);
	D_FREE(fetch_buf);
	ioreq_fini(&req);
}

static void
dtx_resend_delay(test_arg_t *arg, daos_oclass_id_t oclass)
{
	char		*update_buf;
	char		*fetch_buf;
	size_t		 size = 1 << 20; /* 1MB */
	daos_obj_id_t	 oid;
	struct ioreq	 req;

	D_ALLOC(update_buf, size);
	assert_non_null(update_buf);
	dts_buf_render(update_buf, size);

	D_ALLOC(fetch_buf, size);
	assert_non_null(fetch_buf);

	oid = daos_test_oid_gen(arg->coh, oclass, 0, 0, arg->myrank);
	arg->async = 0;
	ioreq_init(&req, arg->coh, oid, DAOS_IOD_SINGLE, arg);

	daos_fail_loc_set(DAOS_DTX_RESEND_DELAY1 | DAOS_FAIL_ALWAYS);
	dtx_set_fail_loc(arg, DAOS_DTX_RESEND_DELAY1 | DAOS_FAIL_ALWAYS);

	/* The update RPC will be resent because of RPC timeout. */
	insert_single(dts_dtx_dkey, dts_dtx_akey, 0, update_buf, size,
		      DAOS_TX_NONE, &req);

	lookup_single(dts_dtx_dkey, dts_dtx_akey, 0, fetch_buf, size,
		      DAOS_TX_NONE, &req);

	/* The data correctness should NOT be affected by RPC resent. */
	assert_int_equal(req.iod[0].iod_size, size);
	assert_memory_equal(update_buf, fetch_buf, size);

	par_barrier(PAR_COMM_WORLD);
	daos_fail_loc_set(0);
	dtx_set_fail_loc(arg, 0);

	/* Wait for the former delayed RPC before destroying the container to avoid DER_BUSY. */
	sleep(2);

	D_FREE(update_buf);
	D_FREE(fetch_buf);
	ioreq_fini(&req);
}

static void
dtx_18(void **state)
{
	test_arg_t	*arg = *state;

	FAULT_INJECTION_REQUIRED();

	print_message("DTX resend during bulk data transfer - single rep\n");

	dtx_resend_delay(arg, OC_SX);
}

static void
dtx_19(void **state)
{
	test_arg_t	*arg = *state;

	FAULT_INJECTION_REQUIRED();

	print_message("DTX resend during bulk data transfer - multiple reps\n");

	test_runnable_or_skip(arg, 2);

	dtx_resend_delay(arg, OC_RP_2G1);
}

static void
dtx_20(void **state)
{
	test_arg_t	*arg = *state;
	char		*update_buf;
	char		*fetch_buf;
	const char	*dkey = dts_dtx_dkey;
	const char	*akey = dts_dtx_akey;
	daos_obj_id_t	 oid;
	struct ioreq	 req;
	d_rank_t	 rank;

	FAULT_INJECTION_REQUIRED();

	print_message("race between DTX refresh and DTX resync\n");

	test_runnable_or_skip(arg, dts_dtx_replica_cnt);

	D_ALLOC(update_buf, dts_dtx_iosize);
	assert_non_null(update_buf);
	D_ALLOC(fetch_buf, dts_dtx_iosize);
	assert_non_null(fetch_buf);

	oid = daos_test_oid_gen(arg->coh, dts_dtx_class, 0, 0, arg->myrank);
	ioreq_init(&req, arg->coh, oid, DAOS_IOD_ARRAY, arg);

	/* The DTX that create the object will trigger synchronous commit. */
	dts_buf_render(update_buf, dts_dtx_iosize);
	insert_single(dkey, akey, 0, update_buf, dts_dtx_iosize, DAOS_TX_NONE, &req);
	rank = get_rank_by_oid_shard(arg, oid, 0);

	par_barrier(PAR_COMM_WORLD);
	if (arg->myrank == 0) {
		/* Elect the shard_0 as the leader with DAOS_DTX_SPEC_LEADER set. */
		daos_fail_loc_set(DAOS_DTX_SPEC_LEADER | DAOS_FAIL_ALWAYS);
		/*
		 * Some shard may be skipped on server because of the side-effect of
		 * DAOS_DTX_SPEC_LEADER. Set it as 4 to avoid such case since we only
		 * have 3 replicas in the test.
		 */
		daos_debug_set_params(arg->group, -1, DMG_KEY_FAIL_VALUE, 4, 0, NULL);
	}
	par_barrier(PAR_COMM_WORLD);

	/* Reset the data and write again. */
	dts_buf_render(update_buf, dts_dtx_iosize);
	insert_single(dkey, akey, 0, update_buf, dts_dtx_iosize, DAOS_TX_NONE, &req);

	if (arg->myrank == 0)
		print_message("Rewrite object "DF_OID" with specified leader %u\n",
			      DP_OID(oid), rank);

	par_barrier(PAR_COMM_WORLD);
	if (arg->myrank == 0) {
		daos_debug_set_params(arg->group, -1, DMG_KEY_FAIL_VALUE, 0, 0, NULL);
		/* Delay DTX resync (5 seconds) when change pool map. */
		daos_debug_set_params(arg->group, -1, DMG_KEY_FAIL_LOC,
				      DAOS_DTX_RESYNC_DELAY | DAOS_FAIL_ALWAYS, 0, NULL);
		/* Set client RPC timeout as 3 seconds if set DAOS_DTX_RESYNC_DELAY. */
		daos_fail_loc_set(DAOS_DTX_RESYNC_DELAY | DAOS_FAIL_ALWAYS);
	}
	par_barrier(PAR_COMM_WORLD);

	if (arg->myrank == 0)
		print_message("Exclude rank %u with DTX resync delayed\n", rank);

	/* Do not wait the rebuild to complete. */
	arg->no_rebuild = 1;
	rebuild_single_pool_rank(arg, rank, false);

	/*
	 * After excluding the old leader, the 2nd shard becomes the new leader.
	 * At that time, the DTX resync on the new leader is delayed because of
	 * DAOS_DTX_RESYNC_DELAY. Under such case, if we read related data from
	 * the 3rd shard (non-leader), it will trigger DTX refresh to new leader.
	 */

	if (arg->myrank == 0)
		print_message("Read "DF_OID" from the 3rd shard before or during DTX resync\n",
			      DP_OID(oid));

	lookup_single(dkey, akey, 0, fetch_buf, dts_dtx_iosize, DAOS_TX_NONE, &req);
	assert_int_equal(req.iod[0].iod_size, dts_dtx_iosize);
	assert_memory_equal(update_buf, fetch_buf, dts_dtx_iosize);

	par_barrier(PAR_COMM_WORLD);
	arg->no_rebuild = 0;
	if (arg->myrank == 0) {
		daos_fail_loc_set(0);
		daos_debug_set_params(arg->group, -1, DMG_KEY_FAIL_LOC, 0, 0, NULL);

		print_message("Waiting for rebuild to be done\n");
		/* Wait for rebuild to complete. */
		test_rebuild_wait(&arg, 1);
	}
	par_barrier(PAR_COMM_WORLD);

	reintegrate_single_pool_rank(arg, rank, false);

	D_FREE(fetch_buf);
	D_FREE(update_buf);
	ioreq_fini(&req);
}

static void
dtx_21(void **state)
{
	test_arg_t	*arg = *state;
	char		*update_buf;
	const char	*dkey = dts_dtx_dkey;
	const char	*akey = dts_dtx_akey;
	daos_obj_id_t	 oid;
	struct ioreq	 req;

	FAULT_INJECTION_REQUIRED();

	print_message("do not abort partially committed DTX\n");

	test_runnable_or_skip(arg, dts_dtx_replica_cnt);

	D_ALLOC(update_buf, dts_dtx_iosize);
	assert_non_null(update_buf);
	dts_buf_render(update_buf, dts_dtx_iosize);

	oid = daos_test_oid_gen(arg->coh, dts_dtx_class, 0, 0, arg->myrank);
	ioreq_init(&req, arg->coh, oid, DAOS_IOD_ARRAY, arg);

	dtx_set_fail_loc(arg, DAOS_DTX_FAIL_COMMIT);
	/*
	 * The DTX that create the object will trigger synchronous commit. One of
	 * the replicas will fail commit locally because of DAOS_DTX_FAIL_COMMIT.
	 * But the other replicas will commit successfully, then related data can
	 * be accessed.
	 */
	insert_single(dkey, akey, 0, update_buf, dts_dtx_iosize, DAOS_TX_NONE, &req);
	dtx_set_fail_loc(arg, 0);

	dtx_check_replicas(dkey, akey, "update_succ", update_buf, dts_dtx_iosize, &req);

	D_FREE(update_buf);
	ioreq_fini(&req);
}

static void
dtx_22(void **state)
{
	test_arg_t	*arg = *state;
	daos_obj_id_t	 oid;
	daos_handle_t	 oh;
	daos_iod_t	 iod = { 0 };
	d_sg_list_t	 sgl = { 0 };
	daos_recx_t	 recx[2];
	d_iov_t		 val_iov[2];
	d_iov_t		 dkey;
	d_iov_t		 akey;
	uint64_t	 dkey_val = 100;
	uint64_t	 akey_val = 200;
	uint32_t	 update_var0 = 0x1234;
	uint32_t	 update_var1 = 0x6789;
	uint32_t	 update_var2 = 0xbcdf;
	uint32_t	 flags = DAOS_GET_DKEY | DAOS_GET_AKEY | DAOS_GET_RECX | DAOS_GET_MAX;
	int		 rc;

	FAULT_INJECTION_REQUIRED();

	print_message("iteration does not return aborted DTX\n");

	test_runnable_or_skip(arg, dts_dtx_replica_cnt);

	oid = daos_test_oid_gen(arg->coh, dts_dtx_class, DAOS_OT_MULTI_UINT64, 0, arg->myrank);
	rc = daos_obj_open(arg->coh, oid, DAOS_OO_RW, &oh, NULL);
	assert_rc_equal(rc, 0);

	d_iov_set(&dkey, &dkey_val, sizeof(uint64_t));
	d_iov_set(&akey, &akey_val, sizeof(uint64_t));
	iod.iod_name = akey;
	iod.iod_type = DAOS_IOD_ARRAY;
	iod.iod_size = sizeof(update_var0);

	d_iov_set(&val_iov[0], &update_var0, sizeof(update_var0));
	d_iov_set(&val_iov[1], &update_var1, sizeof(update_var1));
	sgl.sg_nr = 2;
	sgl.sg_iovs = val_iov;
	recx[0].rx_idx = 30;
	recx[0].rx_nr = 1;
	recx[1].rx_idx = 50;
	recx[1].rx_nr = 1;
	iod.iod_nr = 2;
	iod.iod_recxs = recx;

	rc = daos_obj_update(oh, DAOS_TX_NONE, 0, &dkey, 1, &iod, &sgl, NULL);
	assert_rc_equal(rc, 0);

	dkey_val = 0;
	akey_val = 0;
	rc = daos_obj_query_key(oh, DAOS_TX_NONE, flags, &dkey, &akey, &recx[0], NULL);
	assert_rc_equal(rc, 0);

	assert_int_equal(*(uint64_t *)dkey.iov_buf, 100);
	assert_int_equal(*(uint64_t *)akey.iov_buf, 200);
	assert_int_equal(recx[0].rx_idx, 50);
	assert_int_equal(recx[0].rx_nr, 1);

	par_barrier(PAR_COMM_WORLD);
	if (arg->myrank == 0)
		/* Simulate the case of TX IO error on the shard_1. */
		daos_debug_set_params(arg->group, -1, DMG_KEY_FAIL_LOC,
				      DAOS_DTX_FAIL_IO | DAOS_FAIL_ALWAYS, 0, NULL);
	par_barrier(PAR_COMM_WORLD);

	d_iov_set(&val_iov[0], &update_var2, sizeof(update_var2));
	sgl.sg_nr = 1;
	sgl.sg_iovs = &val_iov[0];
	recx[0].rx_idx = 70;
	recx[0].rx_nr = 1;
	iod.iod_nr = 1;
	iod.iod_recxs = &recx[0];

	/* Update the same dkey & akey with higher index. */
	dkey_val = 100;
	akey_val = 200;
	rc = daos_obj_update(oh, DAOS_TX_NONE, 0, &dkey, 1, &iod, &sgl, NULL);
	assert_rc_equal(rc, -DER_IO);

	dkey_val = 0;
	akey_val = 0;
	rc = daos_obj_query_key(oh, DAOS_TX_NONE, flags, &dkey, &akey, &recx[0], NULL);
	assert_rc_equal(rc, 0);

	/* Since the 2nd update failed, query should return old value. */
	assert_int_equal(*(uint64_t *)dkey.iov_buf, 100);
	assert_int_equal(*(uint64_t *)akey.iov_buf, 200);
	assert_int_equal(recx[0].rx_idx, 50);
	assert_int_equal(recx[0].rx_nr, 1);

	rc = daos_obj_close(oh, NULL);
	assert_rc_equal(rc, 0);

	par_barrier(PAR_COMM_WORLD);
	if (arg->myrank == 0)
		daos_debug_set_params(arg->group, -1, DMG_KEY_FAIL_LOC, 0, 0, NULL);
	par_barrier(PAR_COMM_WORLD);
}

static void
dtx_23(void **state)
{
	test_arg_t   *arg = *state;
	char         *update_buf;
	const char   *dkey = dts_dtx_dkey;
	const char   *akey = dts_dtx_akey;
	daos_obj_id_t oid;
	struct ioreq  req;

	FAULT_INJECTION_REQUIRED();

	print_message("DTX23: Resend with lost reply from non-leader\n");

	test_runnable_or_skip(arg, dts_dtx_replica_cnt);

	D_ALLOC(update_buf, dts_dtx_iosize);
	assert_non_null(update_buf);
	dts_buf_render(update_buf, dts_dtx_iosize);

	oid = daos_test_oid_gen(arg->coh, dts_dtx_class, 0, 0, arg->myrank);
	ioreq_init(&req, arg->coh, oid, DAOS_IOD_SINGLE, arg);

	dtx_set_fail_loc(arg, DAOS_DTX_RESEND_NONLEADER | DAOS_FAIL_ALWAYS);

	insert_single(dkey, akey, 0, update_buf, dts_dtx_iosize, DAOS_TX_NONE, &req);

	dtx_set_fail_loc(arg, 0);

	dtx_check_replicas(dkey, akey, "update_succ", update_buf, dts_dtx_iosize, &req);

	D_FREE(update_buf);
	ioreq_fini(&req);
}

#define TSIZE 8
#define CONTS 5

static void
dtx_24(void **state)
{
	test_arg_t   *arg         = *state;
	const char   *dkey        = dts_dtx_dkey;
	char          akey[TSIZE] = {0};
	char          wbuf[TSIZE];
	char          rbuf[TSIZE];
	daos_obj_id_t oid;
	struct ioreq  req;
	char          i;
	char          j;

	FAULT_INJECTION_REQUIRED();

	print_message("DTX24: DTX commit under space pressure with single container\n");

	test_runnable_or_skip(arg, dts_dtx_replica_cnt);

	oid = daos_test_oid_gen(arg->coh, dts_dtx_class, 0, 0, arg->myrank);
	ioreq_init(&req, arg->coh, oid, DAOS_IOD_ARRAY, arg);

	print_message("Filling DTX committed table...\n");

	for (i = 'a'; i <= 'z'; i++) {
		snprintf(akey, TSIZE, "akey-%c", i);
		for (j = 'A'; j <= 'Z'; j++) {
			memset(wbuf, j, TSIZE);
			insert_single(dkey, akey, (j - 'A') * TSIZE, wbuf, TSIZE, DAOS_TX_NONE,
				      &req);
		}
	}

	/* Wait for batched commit. */
	sleep(DTX_COMMIT_THRESHOLD_AGE + 3);

	/* Simulate DER_NOSPACE when DTX commit via DAOS_DTX_NOSPACE_NOREFRESH. */
	dtx_set_fail_loc(arg, DAOS_DTX_NOSPACE_NOREFRESH | DAOS_FAIL_ALWAYS);

	print_message("Writing more after space pressure...\n");

	for (i = 'N'; i <= 'Z'; i++) {
		snprintf(akey, TSIZE, "akey-%c", i);
		for (j = 'a'; j <= 'm'; j++) {
			memset(wbuf, j, TSIZE);
			insert_single(dkey, akey, (j - 'a') * TSIZE, wbuf, TSIZE, DAOS_TX_NONE,
				      &req);
		}
	}

	/* Wait for batched commit. */
	sleep(DTX_COMMIT_THRESHOLD_AGE + 3);

	print_message("Verifying all written data...\n");

	/*
	 * DAOS_DTX_NOSPACE_NOREFRESH will prevent DTX refresh. If former batched commit failed
	 * to commit some DTX because of simulated space exhaustion, then related lookup will
	 * return IO failure and the fetch result will be different from former write one.
	 */
	for (i = 'N'; i <= 'Z'; i++) {
		snprintf(akey, TSIZE, "akey-%c", i);
		for (j = 'a'; j <= 'm'; j++) {
			memset(wbuf, j, TSIZE);
			lookup_single(dkey, akey, (j - 'a') * TSIZE, rbuf, TSIZE, DAOS_TX_NONE,
				      &req);
			assert_memory_equal(wbuf, rbuf, TSIZE);
		}
	}

	dtx_set_fail_loc(arg, 0);
	ioreq_fini(&req);
}

static void
dtx_25(void **state)
{
	test_arg_t      *arg          = *state;
	struct test_cont conts[CONTS] = {0};
	daos_obj_id_t    oids[CONTS]  = {0};
	struct ioreq     reqs[CONTS]  = {0};
	char             dkey[TSIZE]  = {0};
	char             akey[TSIZE]  = {0};
	char             wbuf[TSIZE];
	char             rbuf[TSIZE];
	daos_prop_t     *redun_prop;
	int              rc;
	int              m;
	char             n;
	char             i;
	char             j;

	FAULT_INJECTION_REQUIRED();

	print_message("DTX25: DTX commit under space pressure with multiple containers\n");

	test_runnable_or_skip(arg, 3);

	redun_prop = daos_prop_alloc(1);
	assert_non_null(redun_prop);

	redun_prop->dpp_entries[0].dpe_type = DAOS_PROP_CO_REDUN_LVL;
	redun_prop->dpp_entries[0].dpe_val  = DAOS_PROP_CO_REDUN_RANK;

	for (m = 0; m < CONTS; m++) {
		rc = daos_cont_create(arg->pool.poh, &conts[m].uuid, redun_prop, NULL);
		assert_rc_equal(rc, 0);

		uuid_unparse_lower(conts[m].uuid, conts[m].label);
		rc = daos_cont_open(arg->pool.poh, conts[m].label, DAOS_COO_RW, &conts[m].coh, NULL,
				    NULL);
		assert_rc_equal(rc, 0);

		oids[m] = daos_test_oid_gen(conts[m].coh, OC_RP_3GX, 0, 0, arg->myrank);
		ioreq_init(&reqs[m], conts[m].coh, oids[m], DAOS_IOD_ARRAY, arg);

		print_message("Filling DTX committed table for the container " DF_UUID "\n",
			      DP_UUID(conts[m].uuid));

		for (n = '0'; n < '4'; n++) {
			snprintf(dkey, TSIZE, "dkey-%c", n);
			for (i = 'a'; i <= 'm'; i++) {
				snprintf(akey, TSIZE, "akey-%c", i);
				for (j = 'A'; j <= 'Z'; j++) {
					memset(wbuf, j, TSIZE);
					insert_single(dkey, akey, (j - 'A') * TSIZE, wbuf, TSIZE,
						      DAOS_TX_NONE, &reqs[m]);
				}
			}
		}
	}

	/* Wait for batched commit. */
	sleep(DTX_COMMIT_THRESHOLD_AGE + 3);

	/* Simulate DER_NOSPACE when DTX commit via DAOS_DTX_NOSPACE_NOREFRESH. */
	dtx_set_fail_loc(arg, DAOS_DTX_NOSPACE_NOREFRESH | DAOS_FAIL_ALWAYS);

	for (m = 0; m < CONTS; m++) {
		print_message("Writing more to cont " DF_UUID " after space pressure...\n",
			      DP_UUID(conts[m].uuid));

		for (i = 'N'; i <= 'Z'; i++) {
			snprintf(akey, TSIZE, "akey-%c", i);
			for (j = 'a'; j <= 'm'; j++) {
				memset(wbuf, j, TSIZE);
				insert_single(dkey, akey, (j - 'a') * TSIZE, wbuf, TSIZE,
					      DAOS_TX_NONE, &reqs[m]);
			}
		}
	}

	/* Wait for batched commit. */
	sleep(DTX_COMMIT_THRESHOLD_AGE + 3);

	print_message("Verifying all written data...\n");

	/*
	 * DAOS_DTX_NOSPACE_NOREFRESH will prevent DTX refresh. If former batched commit failed
	 * to commit some DTX because of simulated space exhaustion, then related lookup will
	 * return IO failure and the fetch result will be different from former write one.
	 */
	for (m = 0; m < CONTS; m++) {
		for (i = 'N'; i <= 'Z'; i++) {
			snprintf(akey, TSIZE, "akey-%c", i);
			for (j = 'a'; j <= 'm'; j++) {
				memset(wbuf, j, TSIZE);
				lookup_single(dkey, akey, (j - 'a') * TSIZE, rbuf, TSIZE,
					      DAOS_TX_NONE, &reqs[m]);
				assert_memory_equal(wbuf, rbuf, TSIZE);
			}
		}
	}

	daos_prop_free(redun_prop);
	dtx_set_fail_loc(arg, 0);

	for (m = 0; m < CONTS; m++) {
		ioreq_fini(&reqs[m]);
		if (daos_handle_is_valid(conts[m].coh))
			daos_cont_close(conts[m].coh, NULL);
		if (daos_is_valid_uuid_string(conts[m].label, UUID_SST_NONE))
			daos_cont_destroy(arg->pool.poh, conts[m].label, 0, NULL);
	}
}

static void
dtx_26(void **state)
{
	test_arg_t   *arg = *state;
	char         *buf;
	char          dkey[TSIZE];
	const char   *akey = dts_dtx_akey;
	daos_obj_id_t oid;
	struct ioreq  req;
	d_rank_t      rank;
	int           rc;
	int           i;
	int           j;

	FAULT_INJECTION_REQUIRED();

	print_message("DTX26: DTX resync for collective transaction\n");

	test_runnable_or_skip(arg, 4);

	D_ALLOC(buf, dts_dtx_iosize);
	assert_non_null(buf);

	oid = daos_test_oid_gen(arg->coh, OC_RP_2GX, 0, 0, arg->myrank);
	ioreq_init(&req, arg->coh, oid, DAOS_IOD_ARRAY, arg);

	daos_fail_loc_set(DAOS_DTX_COMMIT_SYNC | DAOS_FAIL_ALWAYS);

	print_message("Generate base data synchronously\n");

	for (i = 0; i < 32; i++) {
		snprintf(dkey, TSIZE, "dkey-%d", i);
		memset(buf, 'a' + i, dts_dtx_iosize);
		insert_single(dkey, akey, 0, buf, dts_dtx_iosize, DAOS_TX_NONE, &req);
	}

	rank = get_rank_by_oid_shard(arg, oid, 0);

	par_barrier(PAR_COMM_WORLD);
	/* Choose shard_0 as DTX leader for collective punch_obj via set DAOS_DTX_NO_COMMITTABLE. */
	daos_fail_loc_set(DAOS_DTX_NO_COMMITTABLE | DAOS_FAIL_ALWAYS);
	if (arg->myrank == 0)
		daos_debug_set_params(arg->group, -1, DMG_KEY_FAIL_LOC,
				      DAOS_DTX_NO_COMMITTABLE | DAOS_FAIL_ALWAYS, 0, NULL);
	par_barrier(PAR_COMM_WORLD);

	print_message("Asynchronously punch object\n");

	rc = daos_obj_punch(req.oh, DAOS_TX_NONE, 0, NULL);
	assert_success(rc);

	par_barrier(PAR_COMM_WORLD);
	daos_fail_loc_set(0);
	if (arg->myrank == 0) {
		daos_debug_set_params(arg->group, -1, DMG_KEY_FAIL_LOC,
				      DAOS_COLL_DTX_RESYNC_NONEXIST | DAOS_FAIL_ALWAYS, 0, NULL);

		print_message("Exclude rank %u to trigger DTX resync and rebuild\n", rank);

		rebuild_single_pool_rank(arg, rank, false);
	}
	par_barrier(PAR_COMM_WORLD);

	print_message("Verify object after rebuild\n");

	arg->expect_result = -DER_NONEXIST;
	for (i = 0; i < 32; i++) {
		snprintf(dkey, TSIZE, "dkey-%d", i);

		for (j = 0; j < 30; j++) {
			lookup_empty_single(dkey, akey, 0, buf, dts_dtx_iosize, DAOS_TX_NONE, &req);
			if (req.result != -DER_INPROGRESS)
				break;
			sleep(1);
		}
		assert_rc_equal(req.result, -DER_NONEXIST);
	}

	par_barrier(PAR_COMM_WORLD);
	arg->expect_result = 0;
	if (arg->myrank == 0) {
		daos_debug_set_params(arg->group, -1, DMG_KEY_FAIL_LOC, 0, 0, NULL);
		print_message("Reintegrate rank %u after test\n", rank);
		reintegrate_single_pool_rank(arg, rank, false);
	}
	par_barrier(PAR_COMM_WORLD);

	D_FREE(buf);
	ioreq_fini(&req);
}

static int
dtx_base_rf0_setup(void **state)
{
	int	rc;

	rc = rebuild_sub_setup_common(state, DEFAULT_POOL_SIZE,
				      0, DAOS_PROP_CO_REDUN_RF0);
	return rc;
}

static int
dtx_base_rf1_setup(void **state)
{
	int	rc;

	rc = rebuild_sub_setup_common(state, DEFAULT_POOL_SIZE,
				      0, DAOS_PROP_CO_REDUN_RF1);
	return rc;
}

static inline int
dtx_base_teardown(void **state)
{
	test_arg_t *arg = *state;

	dtx_set_fail_loc(arg, 0);
	assert_rc_equal(daos_event_priv_reset(), 0);
	return 0;
}

/* clang-format off */
static const struct CMUnitTest dtx_tests[] = {
	{"DTX1: update/punch single value with DTX successfully",
	 dtx_1, NULL, test_case_teardown},
	{"DTX2: update/punch array value with DTX successfully",
	 dtx_2, NULL, test_case_teardown},
	{"DTX3: update/punch with DTX failed on leader",
	 dtx_3, NULL, test_case_teardown},
	{"DTX4: update/punch with DTX failed on non-leader",
	 dtx_4, NULL, test_case_teardown},
	{"DTX5: fetch with non-committed update DTX",
	 dtx_5, NULL, test_case_teardown},
	{"DTX6: fetch with non-committed punch DTX",
	 dtx_6, NULL, test_case_teardown},
	{"DTX7: update with committable update DTX ",
	 dtx_7, NULL, test_case_teardown},
	{"DTX8: punch with committable update DTX ",
	 dtx_8, NULL, test_case_teardown},
	{"DTX9: update with committable punch DTX ",
	 dtx_9, NULL, test_case_teardown},
	{"DTX10: DTX batched commit with over count threshold",
	 dtx_10, NULL, test_case_teardown},
	{"DTX11: DTX batched commit with over time threshold",
	 dtx_11, NULL, test_case_teardown},
	{"DTX12: Resend with lost single replicated obj request",
	 dtx_12, NULL, test_case_teardown},
	{"DTX13: Resend with lost single replicated obj reply",
	 dtx_13, NULL, test_case_teardown},
	{"DTX14: Resend with lost multiple replicated obj request",
	 dtx_14, NULL, test_case_teardown},
	{"DTX15: Resend with lost multiple replicated obj reply",
	 dtx_15, NULL, test_case_teardown},
	{"DTX16: Resend after DTX aggregation",
	 dtx_16, NULL, test_case_teardown},
	{"DTX17: DTX resync during open-close",
	 dtx_17, NULL, test_case_teardown},
	{"DTX18: DTX resend during bulk data transfer - single rep",
	 dtx_18, NULL, test_case_teardown},
	{"DTX19: DTX resend during bulk data transfer - multiple reps",
	 dtx_19, NULL, test_case_teardown},
	{"DTX20: race between DTX refresh and DTX resync",
	 dtx_20, dtx_base_rf1_setup, rebuild_sub_teardown},
	{"DTX21: do not abort partially committed DTX",
	 dtx_21, dtx_base_rf0_setup, rebuild_sub_teardown},
	{"DTX22: iteration does not return aborted DTX",
	 dtx_22, NULL, test_case_teardown},
	{"DTX23: Resend with lost reply from non-leader",
	 dtx_23, NULL, test_case_teardown},
	{"DTX24: DTX under space pressure with single container",
	 dtx_24, NULL, dtx_base_teardown},
	{"DTX25: DTX under space pressure with multiple containers",
	 dtx_25, NULL, dtx_base_teardown},

	{"DTX26: DTX resync for collective transaction", dtx_26, dtx_base_rf1_setup,
	 rebuild_sub_teardown},
};
/* clang-format on */

static int
dtx_test_setup(void **state)
{
	int     rc;

	rc = test_setup(state, SETUP_CONT_CONNECT, true, DEFAULT_POOL_SIZE,
			0, NULL);

	return rc;
}

int
run_daos_base_tx_test(int rank, int size, int *sub_tests, int sub_tests_size)
{
	int rc = 0;

	par_barrier(PAR_COMM_WORLD);
	if (sub_tests_size == 0) {
		sub_tests_size = ARRAY_SIZE(dtx_tests);
		sub_tests = NULL;
	}

	rc = run_daos_sub_tests("DAOS_Single_RDG_TX", dtx_tests,
				ARRAY_SIZE(dtx_tests), sub_tests,
				sub_tests_size, dtx_test_setup, test_teardown);

	par_barrier(PAR_COMM_WORLD);

	return rc;
}
