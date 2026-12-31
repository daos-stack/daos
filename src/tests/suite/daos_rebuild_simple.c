/**
 * (C) Copyright 2016-2024 Intel Corporation.
 * (C) Copyright 2025-2026 Hewlett Packard Enterprise Development LP
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
/**
 * This file is for simple tests of rebuild, which does not need to kill the
 * rank, and only used to verify the consistency after different data model
 * rebuild.
 *
 * tests/suite/daos_rebuild_simple.c
 *
 *
 */
#define D_LOGFAC	DD_FAC(tests)

#include "daos_test.h"
#include "daos_iotest.h"
#include "dfs_test.h"
#include <daos/pool.h>
#include <daos/mgmt.h>
#include <daos/container.h>

#define KEY_NR		10
#define OBJ_NR		10
#define OBJ_CLS		OC_RP_3G1
#define OBJ_REPLICAS	3
#define DEFAULT_FAIL_TGT 0
#define REBUILD_POOL_SIZE	(4ULL << 30)

#define DATA_SIZE	(1048576 * 2 + 512)

static void
reintegrate_with_inflight_io(test_arg_t *arg, daos_obj_id_t *oid,
			     d_rank_t rank, int tgt)
{
	daos_obj_id_t inflight_oid;

	if (oid != NULL) {
		inflight_oid = *oid;
	} else {
		inflight_oid = daos_test_oid_gen(arg->coh,
					 DAOS_OC_R3S_SPEC_RANK, 0,
					 0, arg->myrank);
		inflight_oid = dts_oid_set_rank(inflight_oid, rank);
	}

	arg->rebuild_cb = reintegrate_inflight_io;
	arg->rebuild_cb_arg = &inflight_oid;

	/* To make sure the IO will be done before reintegration is done */
	if (arg->myrank == 0)
		daos_debug_set_params(arg->group, -1, DMG_KEY_FAIL_LOC,
				      DAOS_REBUILD_TGT_REBUILD_HANG, 0, NULL);
	reintegrate_single_pool_target(arg, rank, tgt);
	arg->rebuild_cb = NULL;
	arg->rebuild_cb_arg = NULL;

	if (oid == NULL) {
		int rc;

		rc = daos_obj_verify(arg->coh, inflight_oid, DAOS_EPOCH_MAX);
		if (rc != 0)
			assert_rc_equal(rc, -DER_NOSYS);
	}
}

static void
rebuild_dkeys(void **state)
{
	test_arg_t		*arg = *state;
	daos_obj_id_t		oid;
	struct ioreq		req;
	d_rank_t		kill_rank = 0;
	int			kill_rank_nr;
	int			i;
	int			rc;

	test_runnable_or_skip(arg, 4);

	T_BEGIN();
	oid = daos_test_oid_gen(arg->coh, arg->obj_class, 0, 0, arg->myrank);
	ioreq_init(&req, arg->coh, oid, DAOS_IOD_ARRAY, arg);

	/** Insert 1000 records */
	print_message("Insert %d kv record in object "DF_OID"\n",
		      KEY_NR, DP_OID(oid));
	for (i = 0; i < 5; i++) {
		char	key[32] = {0};
		daos_recx_t recx;
		char	data[DATA_SIZE];

		sprintf(key, "dkey_0_%d", i);
		insert_single(key, "a_key", 0, "data", strlen("data") + 1,
			      DAOS_TX_NONE, &req);

		sprintf(key, "dkey_0_1M_%d", i);
		recx.rx_idx = 0;
		recx.rx_nr = DATA_SIZE;

		memset(data, 'a', DATA_SIZE);
		insert_recxs(key, "a_key_1M", 1, DAOS_TX_NONE, &recx, 1,
			     data, DATA_SIZE, &req);
	}

	get_killing_rank_by_oid(arg, oid, 1, 0, &kill_rank, &kill_rank_nr);
	ioreq_fini(&req);

	rebuild_single_pool_target(arg, kill_rank, -1, false);

	rc = daos_obj_verify(arg->coh, oid, DAOS_EPOCH_MAX);
	if (rc != 0)
		assert_rc_equal(rc, -DER_NOSYS);

	reintegrate_with_inflight_io(arg, &oid, kill_rank, -1);
	rc = daos_obj_verify(arg->coh, oid, DAOS_EPOCH_MAX);
	if (rc != 0)
		assert_rc_equal(rc, -DER_NOSYS);
	T_END();
}

static void
rebuild_akeys(void **state)
{
	test_arg_t		*arg = *state;
	daos_obj_id_t		oid;
	struct ioreq		req;
	d_rank_t		kill_rank = 0;
	int			kill_rank_nr;
	int			tgt = -1;
	int			i;
	int			rc;

	test_runnable_or_skip(arg, 4);

	T_BEGIN();
	oid = daos_test_oid_gen(arg->coh, arg->obj_class, 0, 0, arg->myrank);
	ioreq_init(&req, arg->coh, oid, DAOS_IOD_ARRAY, arg);

	/** Insert 1000 records */
	print_message("Insert %d kv record in object "DF_OID"\n",
		      KEY_NR, DP_OID(oid));
	for (i = 0; i < KEY_NR; i++) {
		char		key[32] = {0};
		daos_recx_t	recx;
		char		data[DATA_SIZE];

		sprintf(key, "%d", i);
		insert_single("dkey_1_0", key, 0, "data", strlen("data") + 1,
			      DAOS_TX_NONE, &req);

		sprintf(key, "dkey_1_1M_%d", i);
		recx.rx_idx = 0;
		recx.rx_nr = DATA_SIZE;

		memset(data, 'a', DATA_SIZE);
		insert_recxs(key, "a_key_1M", 1, DAOS_TX_NONE, &recx, 1,
			     data, DATA_SIZE, &req);

	}

	get_killing_rank_by_oid(arg, oid, 1, 0, &kill_rank, &kill_rank_nr);
	ioreq_fini(&req);

	rebuild_single_pool_target(arg, kill_rank, tgt, false);

	rc = daos_obj_verify(arg->coh, oid, DAOS_EPOCH_MAX);
	if (rc != 0)
		assert_rc_equal(rc, -DER_NOSYS);

	reintegrate_with_inflight_io(arg, &oid, kill_rank, tgt);
	rc = daos_obj_verify(arg->coh, oid, DAOS_EPOCH_MAX);
	if (rc != 0)
		assert_rc_equal(rc, -DER_NOSYS);
	T_END();
}

static void
rebuild_indexes(void **state)
{
	test_arg_t		*arg = *state;
	daos_obj_id_t		oid;
	struct ioreq		req;
	int			tgt = DEFAULT_FAIL_TGT;
	int			i;
	int			j;
	int			rc;

	test_runnable_or_skip(arg, 4);

	T_BEGIN();
	oid = daos_test_oid_gen(arg->coh, arg->obj_class, 0, 0, arg->myrank);
	oid = dts_oid_set_rank(oid, ranks_to_kill[0]);
	oid = dts_oid_set_tgt(oid, tgt);
	ioreq_init(&req, arg->coh, oid, DAOS_IOD_ARRAY, arg);

	/** Insert 2000 records */
	print_message("Insert %d kv record in object "DF_OID"\n",
		      2000, DP_OID(oid));
	for (i = 0; i < KEY_NR; i++) {
		char	key[32] = {0};

		sprintf(key, "dkey_2_%d", i);
		for (j = 0; j < 20; j++)
			insert_single(key, "a_key", j, "data",
				      strlen("data") + 1, DAOS_TX_NONE, &req);
	}
	ioreq_fini(&req);

	/* Rebuild rank 1 */
	rebuild_single_pool_target(arg, ranks_to_kill[0], tgt, false);

	rc = daos_obj_verify(arg->coh, oid, DAOS_EPOCH_MAX);
	if (rc != 0)
		assert_rc_equal(rc, -DER_NOSYS);

	reintegrate_with_inflight_io(arg, &oid, ranks_to_kill[0], tgt);
	rc = daos_obj_verify(arg->coh, oid, DAOS_EPOCH_MAX);
	if (rc != 0)
		assert_rc_equal(rc, -DER_NOSYS);
	T_END();
}

#define SNAP_CNT	20
static void
rebuild_snap_update_recs(void **state)
{
	test_arg_t	*arg = *state;
	daos_obj_id_t	oid;
	struct ioreq	req;
	daos_recx_t	recx;
	int		tgt = DEFAULT_FAIL_TGT;
	char		string[100 * SNAP_CNT] = { 0 };
	daos_epoch_t	snap_epoch[SNAP_CNT];
	int		i;
	int		rc;

	test_runnable_or_skip(arg, 4);

	T_BEGIN();
	oid = daos_test_oid_gen(arg->coh, arg->obj_class, 0, 0, arg->myrank);
	oid = dts_oid_set_rank(oid, ranks_to_kill[0]);
	oid = dts_oid_set_tgt(oid, tgt);
	ioreq_init(&req, arg->coh, oid, DAOS_IOD_ARRAY, arg);
	for (i = 0; i < SNAP_CNT; i++)
		sprintf(string + strlen(string), "old-snap%d", i);

	recx.rx_idx = 0;
	recx.rx_nr = strlen(string);
	insert_recxs("d_key", "a_key", 1, DAOS_TX_NONE, &recx, 1, string,
		     strlen(string) + 1, &req);

	for (i = 0; i < SNAP_CNT; i++) {
		char data[100] = { 0 };

		/* Update string for each snapshot */
		daos_cont_create_snap(arg->coh, &snap_epoch[i], NULL, NULL);
		sprintf(data, "new-snap%d", i);
		recx.rx_idx = i * strlen(data);
		recx.rx_nr = strlen(data);
		insert_recxs("d_key", "a_key", 1, DAOS_TX_NONE, &recx, 1, data,
			      strlen(data) + 1, &req);
	}
	ioreq_fini(&req);

	rebuild_single_pool_target(arg, ranks_to_kill[0], tgt, false);

	for (i = 0; i < SNAP_CNT; i++) {
		rc = daos_obj_verify(arg->coh, oid, snap_epoch[i]);
		if (rc != 0)
			assert_rc_equal(rc, -DER_NOSYS);
	}
	rc = daos_obj_verify(arg->coh, oid, DAOS_EPOCH_MAX);
	if (rc != 0)
		assert_rc_equal(rc, -DER_NOSYS);

	reintegrate_with_inflight_io(arg, &oid, ranks_to_kill[0], tgt);
	for (i = 0; i < SNAP_CNT; i++) {
		rc = daos_obj_verify(arg->coh, oid, snap_epoch[i]);
		if (rc != 0)
			assert_rc_equal(rc, -DER_NOSYS);
	}
	rc = daos_obj_verify(arg->coh, oid, DAOS_EPOCH_MAX);
	if (rc != 0)
		assert_rc_equal(rc, -DER_NOSYS);
	T_END();
}

static void
rebuild_snap_punch_recs(void **state)
{
	test_arg_t	*arg = *state;
	daos_obj_id_t	oid;
	struct ioreq	req;
	daos_recx_t	recx;
	int		tgt = DEFAULT_FAIL_TGT;
	char		string[200];
	daos_epoch_t	snap_epoch[SNAP_CNT];
	int		i;
	int		rc;

	test_runnable_or_skip(arg, 4);

	T_BEGIN();
	oid = daos_test_oid_gen(arg->coh, arg->obj_class, 0, 0, arg->myrank);
	oid = dts_oid_set_rank(oid, ranks_to_kill[0]);
	oid = dts_oid_set_tgt(oid, tgt);
	ioreq_init(&req, arg->coh, oid, DAOS_IOD_ARRAY, arg);
	for (i = 0; i < SNAP_CNT; i++)
		sprintf(string + strlen(string), "old-snap%d", i);

	recx.rx_idx = 0;
	recx.rx_nr = strlen(string);
	insert_recxs("d_key", "a_key", 1, DAOS_TX_NONE, &recx, 1, string,
		     strlen(string) + 1, &req);

	for (i = 0; i < SNAP_CNT; i++) {
		/* punch string */
		daos_cont_create_snap(arg->coh, &snap_epoch[i], NULL, NULL);
		recx.rx_idx = i * 9; /* strlen("old-snap%d") */
		recx.rx_nr = 9;
		punch_recxs("d_key", "a_key", &recx, 1, DAOS_TX_NONE, &req);
	}
	ioreq_fini(&req);

	rebuild_single_pool_target(arg, ranks_to_kill[0], tgt, false);

	for (i = 0; i < SNAP_CNT; i++) {
		rc = daos_obj_verify(arg->coh, oid, snap_epoch[i]);
		if (rc != 0)
			assert_rc_equal(rc, -DER_NOSYS);
	}
	rc = daos_obj_verify(arg->coh, oid, DAOS_EPOCH_MAX);
	if (rc != 0)
		assert_rc_equal(rc, -DER_NOSYS);

	reintegrate_with_inflight_io(arg, &oid, ranks_to_kill[0], tgt);
	for (i = 0; i < SNAP_CNT; i++) {
		rc = daos_obj_verify(arg->coh, oid, snap_epoch[i]);
		if (rc != 0)
			assert_rc_equal(rc, -DER_NOSYS);
	}
	rc = daos_obj_verify(arg->coh, oid, DAOS_EPOCH_MAX);
	if (rc != 0)
		assert_rc_equal(rc, -DER_NOSYS);
	T_END();
}

static void
rebuild_snap_update_keys(void **state)
{
	test_arg_t	*arg = *state;
	daos_obj_id_t	oid;
	struct ioreq	req;
	int		tgt = DEFAULT_FAIL_TGT;
	daos_epoch_t	snap_epoch[SNAP_CNT];
	int		i;
	int		rc;

	test_runnable_or_skip(arg, 4);

	T_BEGIN();
	oid = daos_test_oid_gen(arg->coh, arg->obj_class, 0, 0, arg->myrank);
	oid = dts_oid_set_rank(oid, ranks_to_kill[0]);
	oid = dts_oid_set_tgt(oid, tgt);
	ioreq_init(&req, arg->coh, oid, DAOS_IOD_ARRAY, arg);
	/* Insert dkey/akey by different snapshot */
	for (i = 0; i < SNAP_CNT; i++) {
		char dkey[20] = { 0 };
		char akey[20] = { 0 };

		/* Update string for each snapshot */
		daos_cont_create_snap(arg->coh, &snap_epoch[i], NULL, NULL);
		sprintf(dkey, "dkey_%d", i);
		sprintf(akey, "akey_%d", i);
		insert_single(dkey, "a_key", 0, "data", 1, DAOS_TX_NONE, &req);
		insert_single("dkey", akey, 0, "data", 1, DAOS_TX_NONE, &req);
	}

	rebuild_single_pool_target(arg, ranks_to_kill[0], tgt, false);

	daos_fail_loc_set(DAOS_OBJ_SPECIAL_SHARD);
	for (i = 0; i < OBJ_REPLICAS; i++) {
		uint32_t	number;
		daos_key_desc_t kds[SNAP_CNT];
		daos_anchor_t	anchor = { 0 };
		char		buf[256];
		int		buf_len = 256;
		int		j;

		daos_fail_value_set(i);
		for (j = 0; j < SNAP_CNT; j++) {
			daos_handle_t	th_open;

			memset(&anchor, 0, sizeof(anchor));
			daos_tx_open_snap(arg->coh, snap_epoch[j], &th_open,
					  NULL);
			number = SNAP_CNT;
			enumerate_dkey(th_open, &number, kds, &anchor, buf,
				       buf_len, &req);

			assert_int_equal(number, j > 0 ? j+1 : 0);

			number = SNAP_CNT;
			memset(&anchor, 0, sizeof(anchor));
			enumerate_akey(th_open, "dkey", &number, kds, &anchor,
				       buf, buf_len, &req);

			assert_int_equal(number, j);
			daos_tx_close(th_open, NULL);
		}
		number = SNAP_CNT;
		memset(&anchor, 0, sizeof(anchor));
		enumerate_dkey(DAOS_TX_NONE, &number, kds, &anchor, buf,
			       buf_len, &req);
		assert_int_equal(number, SNAP_CNT);

		number = SNAP_CNT;
		memset(&anchor, 0, sizeof(anchor));
		enumerate_akey(DAOS_TX_NONE, "dkey", &number, kds, &anchor,
			       buf, buf_len, &req);
		assert_int_equal(number, SNAP_CNT);
	}

	reintegrate_with_inflight_io(arg, &oid, ranks_to_kill[0], tgt);
	rc = daos_obj_verify(arg->coh, oid, DAOS_EPOCH_MAX);
	if (rc != 0)
		assert_rc_equal(rc, -DER_NOSYS);
	ioreq_fini(&req);
	T_END();
}

static void
rebuild_snap_punch_keys(void **state)
{
	test_arg_t	*arg = *state;
	daos_obj_id_t	oid;
	struct ioreq	req;
	int		tgt = DEFAULT_FAIL_TGT;
	daos_epoch_t	snap_epoch[SNAP_CNT];
	int		i;
	int		rc;

	test_runnable_or_skip(arg, 4);

	T_BEGIN();
	oid = daos_test_oid_gen(arg->coh, arg->obj_class, 0, 0, arg->myrank);
	oid = dts_oid_set_rank(oid, ranks_to_kill[0]);
	oid = dts_oid_set_tgt(oid, tgt);
	ioreq_init(&req, arg->coh, oid, DAOS_IOD_ARRAY, arg);
	/* Insert dkey/akey */
	for (i = 0; i < SNAP_CNT; i++) {
		char dkey[20] = { 0 };
		char akey[20] = { 0 };
		char akey2[20] = { 0 };

		/* Update string for each snapshot */
		sprintf(dkey, "dkey_%d", i);
		sprintf(akey, "akey_%d", i);
		sprintf(akey2, "akey_%d", i + 100);
		insert_single(dkey, "a_key", 0, "data", 1, DAOS_TX_NONE, &req);
		insert_single("dkey", akey, 0, "data", 1, DAOS_TX_NONE, &req);
		/* Add an extra akey so punch propagation doesn't get rid of
		 * the dkey on the punch below
		 */
		insert_single("dkey", akey2, 0, "data", 1, DAOS_TX_NONE, &req);
	}

	/* punch dkey/akey by different epoch */
	for (i = 0; i < SNAP_CNT; i++) {
		char dkey[20] = { 0 };
		char akey[20] = { 0 };

		daos_cont_create_snap(arg->coh, &snap_epoch[i], NULL, NULL);

		sprintf(dkey, "dkey_%d", i);
		sprintf(akey, "akey_%d", i);
		punch_dkey(dkey, DAOS_TX_NONE, &req);
		punch_akey("dkey", akey, DAOS_TX_NONE, &req);
	}

	rebuild_single_pool_target(arg, ranks_to_kill[0], tgt, false);

	daos_fail_loc_set(DAOS_OBJ_SPECIAL_SHARD);
	for (i = 0; i < OBJ_REPLICAS; i++) {
		daos_key_desc_t  kds[2 * SNAP_CNT];
		daos_anchor_t	 anchor;
		char		 buf[512];
		int		 buf_len = 512;
		uint32_t	 number;
		int		 j;

		daos_fail_value_set(i);
		for (j = 0; j < SNAP_CNT; j++) {
			daos_handle_t th_open;

			rc = daos_tx_open_snap(arg->coh, snap_epoch[j],
					       &th_open, NULL);
			assert_success(rc);
			number = 2 * SNAP_CNT;
			memset(&anchor, 0, sizeof(anchor));
			enumerate_dkey(th_open, &number, kds, &anchor, buf,
				       buf_len, &req);
			assert_int_equal(number, 21 - j);

			number = 2 * SNAP_CNT;
			memset(&anchor, 0, sizeof(anchor));
			enumerate_akey(th_open, "dkey", &number, kds,
				       &anchor, buf, buf_len, &req);
			assert_int_equal(number, 2 * SNAP_CNT - j);

			daos_tx_close(th_open, NULL);
		}

		number =  2 * SNAP_CNT;
		memset(&anchor, 0, sizeof(anchor));
		enumerate_dkey(DAOS_TX_NONE, &number, kds, &anchor, buf,
			       buf_len, &req);
		assert_int_equal(number, 1);

		number = 2 * SNAP_CNT;
		memset(&anchor, 0, sizeof(anchor));
		enumerate_akey(DAOS_TX_NONE, "dkey", &number, kds, &anchor,
			       buf, buf_len, &req);
		assert_int_equal(number, SNAP_CNT);
	}

	reintegrate_with_inflight_io(arg, &oid, ranks_to_kill[0], tgt);
	rc = daos_obj_verify(arg->coh, oid, DAOS_EPOCH_MAX);
	if (rc != 0)
		assert_rc_equal(rc, -DER_NOSYS);
	ioreq_fini(&req);
	T_END();
}

static void
rebuild_snap_punch_empty(void **state)
{
	test_arg_t	*arg = *state;
	daos_obj_id_t	oid;
	struct ioreq	req;
	int		tgt = DEFAULT_FAIL_TGT;
	daos_epoch_t	snap_epoch;
	int		i;
	int		rc;

	test_runnable_or_skip(arg, 4);

	T_BEGIN();
	oid = daos_test_oid_gen(arg->coh, DAOS_OC_R3S_SPEC_RANK, 0, 0,
				arg->myrank);
	oid = dts_oid_set_rank(oid, ranks_to_kill[0]);
	oid = dts_oid_set_tgt(oid, tgt);
	ioreq_init(&req, arg->coh, oid, DAOS_IOD_ARRAY, arg);

	/* insert a record */
	insert_single("d_key", "a_key", 0, "data", 1, DAOS_TX_NONE, &req);

	daos_cont_create_snap(arg->coh, &snap_epoch, NULL, NULL);

	punch_obj(DAOS_TX_NONE, &req);

	rebuild_single_pool_target(arg, ranks_to_kill[0], tgt, false);

	daos_fail_loc_set(DAOS_OBJ_SPECIAL_SHARD);
	for (i = 0; i < OBJ_REPLICAS; i++) {
		daos_key_desc_t  kds[10];
		daos_anchor_t	 anchor;
		daos_handle_t	 th_open;
		char		 buf[256];
		int		 buf_len = 256;
		uint32_t	 number;

		daos_fail_value_set(i);
		daos_tx_open_snap(arg->coh, snap_epoch, &th_open, NULL);
		number = 10;
		memset(&anchor, 0, sizeof(anchor));
		enumerate_dkey(th_open, &number, kds, &anchor, buf, buf_len,
			       &req);
		assert_int_equal(number, 1);

		number = 10;
		memset(&anchor, 0, sizeof(anchor));
		enumerate_akey(th_open, "d_key", &number, kds, &anchor, buf,
			       buf_len, &req);
		assert_int_equal(number, 1);

		daos_tx_close(th_open, NULL);

		number = 10;
		memset(&anchor, 0, sizeof(anchor));
		enumerate_dkey(DAOS_TX_NONE, &number, kds, &anchor, buf,
			       buf_len, &req);
		assert_int_equal(number, 0);

		number = 10;
		memset(&anchor, 0, sizeof(anchor));
		enumerate_akey(DAOS_TX_NONE, "d_key", &number, kds, &anchor,
			       buf, buf_len, &req);
		assert_int_equal(number, 0);
	}

	reintegrate_single_pool_target(arg, ranks_to_kill[0], tgt);
	rc = daos_obj_verify(arg->coh, oid, DAOS_EPOCH_MAX);
	if (rc != 0)
		assert_rc_equal(rc, -DER_NOSYS);
	ioreq_fini(&req);
	T_END();
}

static void
rebuild_multiple(void **state)
{
	test_arg_t	*arg = *state;
	daos_obj_id_t	oid;
	struct ioreq	req;
	int		tgt = DEFAULT_FAIL_TGT;
	int		i;
	int		j;
	int		k;
	int		rc;

	test_runnable_or_skip(arg, 4);

	T_BEGIN();
	oid = daos_test_oid_gen(arg->coh, arg->obj_class, 0, 0, arg->myrank);
	oid = dts_oid_set_rank(oid, ranks_to_kill[0]);
	oid = dts_oid_set_tgt(oid, tgt);
	ioreq_init(&req, arg->coh, oid, DAOS_IOD_ARRAY, arg);

	/** Insert 1000 records */
	print_message("Insert %d kv record in object "DF_OID"\n",
		      1000, DP_OID(oid));
	for (i = 0; i < 10; i++) {
		char	dkey[32] = {0};

		sprintf(dkey, "dkey_3_%d", i);
		for (j = 0; j < 10; j++) {
			char	akey[32] = {0};

			sprintf(akey, "akey_%d", j);
			for (k = 0; k < 10; k++)
				insert_single(dkey, akey, k, "data",
					      strlen("data") + 1,
					      DAOS_TX_NONE, &req);
		}
	}

	rebuild_single_pool_target(arg, ranks_to_kill[0], tgt, false);

	rc = daos_obj_verify(arg->coh, oid, DAOS_EPOCH_MAX);
	if (rc != 0)
		assert_rc_equal(rc, -DER_NOSYS);
	ioreq_fini(&req);
	T_END();
}

#define LARGE_BUFFER_SIZE	(32 * 1024 * 4)
static void
rebuild_large_rec(void **state)
{
	test_arg_t		*arg = *state;
	daos_obj_id_t		oid;
	struct ioreq		req;
	int			tgt = DEFAULT_FAIL_TGT;
	int			i;
	char			buffer[LARGE_BUFFER_SIZE];
	int			rc;

	test_runnable_or_skip(arg, 4);

	T_BEGIN();
	oid = daos_test_oid_gen(arg->coh, arg->obj_class, 0, 0, arg->myrank);
	oid = dts_oid_set_rank(oid, ranks_to_kill[0]);
	oid = dts_oid_set_tgt(oid, tgt);
	ioreq_init(&req, arg->coh, oid, DAOS_IOD_ARRAY, arg);

	/** Insert 1000 records */
	print_message("Insert %d kv record in object "DF_OID"\n",
		      KEY_NR, DP_OID(oid));
	memset(buffer, 'a', LARGE_BUFFER_SIZE);
	for (i = 0; i < KEY_NR; i++) {
		char	key[32] = {0};
		const char *lakey = "a_key_L";
		daos_size_t iod_size = 1;
		int	rx_nr = LARGE_BUFFER_SIZE;
		uint64_t offset = 0;
		void	*data = buffer;

		sprintf(key, "dkey_4_%d", i);

		insert_single(key, "a_key", 0, buffer, 5000, DAOS_TX_NONE,
			      &req);

		insert(key, 1, &lakey, &iod_size, &rx_nr,
		       &offset, &data, DAOS_TX_NONE, &req, 0);
	}

	ioreq_fini(&req);

	rebuild_single_pool_target(arg, ranks_to_kill[0], tgt, false);

	rc = daos_obj_verify(arg->coh, oid, DAOS_EPOCH_MAX);
	if (rc != 0)
		assert_rc_equal(rc, -DER_NOSYS);

	reintegrate_with_inflight_io(arg, &oid, ranks_to_kill[0], tgt);
	rc = daos_obj_verify(arg->coh, oid, DAOS_EPOCH_MAX);
	if (rc != 0)
		assert_rc_equal(rc, -DER_NOSYS);
	T_END();
}

static void
rebuild_objects(void **state)
{
	test_arg_t	*arg = *state;
	daos_obj_id_t	oids[OBJ_NR];
	int		tgt = DEFAULT_FAIL_TGT;
	int		i;
	int		rc;

	test_runnable_or_skip(arg, 4);

	T_BEGIN();
	for (i = 0; i < OBJ_NR; i++) {
		oids[i] = daos_test_oid_gen(arg->coh, arg->obj_class, 0, 0,
				      arg->myrank);
		oids[i] = dts_oid_set_rank(oids[i], ranks_to_kill[0]);
		oids[i] = dts_oid_set_tgt(oids[i], DEFAULT_FAIL_TGT);
	}

	rebuild_io(arg, oids, OBJ_NR);

	rebuild_single_pool_target(arg, ranks_to_kill[0], tgt, false);

	for (i = 0; i < OBJ_NR; i++) {
		rc = daos_obj_verify(arg->coh, oids[i], DAOS_EPOCH_MAX);
		if (rc != 0)
			assert_rc_equal(rc, -DER_NOSYS);
	}

	reintegrate_with_inflight_io(arg, NULL, ranks_to_kill[0], tgt);
	for (i = 0; i < OBJ_NR; i++) {
		rc = daos_obj_verify(arg->coh, oids[i], DAOS_EPOCH_MAX);
		if (rc != 0)
			assert_rc_equal(rc, -DER_NOSYS);
	}
	T_END();
}

/* Update one record of an array akey and return the result instead of asserting on it. */
static int
update_single_rc(const char *dkey, const char *akey, const char *rec, struct ioreq *req)
{
	d_iov_t     dkey_iov;
	d_iov_t     val_iov;
	d_sg_list_t sgl  = {0};
	daos_iod_t  iod  = {0};
	daos_recx_t recx = {.rx_idx = 0, .rx_nr = 1};

	d_iov_set(&dkey_iov, (void *)dkey, strlen(dkey));
	d_iov_set(&iod.iod_name, (void *)akey, strlen(akey));
	iod.iod_type  = DAOS_IOD_ARRAY;
	iod.iod_size  = strlen(rec);
	iod.iod_nr    = 1;
	iod.iod_recxs = &recx;

	d_iov_set(&val_iov, (void *)rec, strlen(rec));
	sgl.sg_nr   = 1;
	sgl.sg_iovs = &val_iov;

	return daos_obj_update(req->oh, DAOS_TX_NONE, 0, &dkey_iov, 1, &iod, &sgl, NULL);
}

static void
rebuild_sx_object_internal(void **state, daos_oclass_id_t oclass,
			   bool verify, bool wait_rebuild)
{
	test_arg_t	*arg = *state;
	daos_obj_id_t	oid;
	struct ioreq	req;
	char		dkey[32];
	const char	akey[] = "test_update akey";
	const char	rec[]  = "test_update record";
	d_rank_t	rank = 2;
	int		rank_nr = 1;
	int		i;
	int		rc = 0;
	char		buffer[32];

	test_runnable_or_skip(arg, 4);

	oid = daos_test_oid_gen(arg->coh, oclass, 0, 0, arg->myrank);
	ioreq_init(&req, arg->coh, oid, DAOS_IOD_ARRAY, arg);
	print_message("insert 100 dkeys\n");
	for (i = 0; i < 100; i++) {
		sprintf(dkey, "dkey_%d\n", i);
		insert_single(dkey, akey, 0, (void *)rec, strlen(rec),
			      DAOS_TX_NONE, &req);
	}

	if (!wait_rebuild) {
		rc = daos_pool_set_prop(arg->pool.pool_uuid, "reintegration",
					"no_data_sync");
		assert_success(rc);
		print_message("lookup 100 dkeys with RO containers\n");
		for (i = 0; i < 100 && verify; i++) {
			memset(buffer, 0, 32);
			sprintf(dkey, "dkey_%d\n", i);
			lookup_single(dkey, akey, 0, buffer, 32, DAOS_TX_NONE, &req);
			assert_string_equal(buffer, rec);
		}
		/*
		 * The pool property reaches the targets asynchronously: an update may still be
		 * accepted right after it is set. Wait until updates are refused.
		 */
		sprintf(dkey, "dkey_101\n");
		for (i = 0; i < 30; i++) {
			rc = update_single_rc(dkey, akey, rec, &req);
			if (rc == -DER_NO_PERM)
				break;
			assert_rc_equal(rc, 0);
			sleep(1);
		}
		assert_rc_equal(rc, -DER_NO_PERM);
	}

	get_killing_rank_by_oid(arg, oid, 1, 0, &rank, &rank_nr);

	/** exclude the target of this obj's replicas */
	print_message("dmg pool exclude rank %u " DF_UUID "\n", rank, DP_UUID(arg->pool.pool_uuid));
	rc = ctl_pool_exclude(arg->dmg_config, arg->pool.pool_uuid, arg->group, rank, -1);
	assert_success(rc);

	/* wait until exclude rebuild done */
	if (wait_rebuild)
		test_rebuild_wait(&arg, 1);

	print_message("dmg pool reintegrate rank %u " DF_UUID "\n", rank,
		      DP_UUID(arg->pool.pool_uuid));
	rc = ctl_pool_reintegrate(arg->dmg_config, arg->pool.pool_uuid, arg->group, rank, -1);
	assert_success(rc);

	/* wait until reintegration rebuild is done */
	if (wait_rebuild)
		test_rebuild_wait(&arg, 1);

	print_message("lookup 100 dkeys\n");
	for (i = 0; i < 100 && verify; i++) {
		memset(buffer, 0, 32);
		sprintf(dkey, "dkey_%d\n", i);
		lookup_single(dkey, akey, 0, buffer, 32, DAOS_TX_NONE, &req);
		/* SX only has one replica, and reintegration will delete the "stale"
		 * data anyway, so it may lose data here, so do not need verify data
		 * for SX object. Incremental reintegration might fix this.
		 */
		assert_string_equal(buffer, rec);
	}
	ioreq_fini(&req);
}

static void
rebuild_sx_object(void **state)
{
	T_BEGIN();
	rebuild_sx_object_internal(state, OC_SX, false, true);
	T_END();
}

static void
rebuild_xsf_object(void **state)
{
	T_BEGIN();
	rebuild_sx_object_internal(state, OC_RP_XSF, true, true);
	T_END();
}

static void
rebuild_sx_object_no_data_sync(void **state)
{
	T_BEGIN();
	rebuild_sx_object_internal(state, OC_SX, false, false);
	T_END();
}

static int
reintegration_no_data_sync_teardown(void **state)
{
	test_arg_t	*arg = *state;
	int		 rc;

	rc = daos_pool_set_prop(arg->pool.pool_uuid, "reintegration",
				"data_sync");
	assert_success(rc);
	test_teardown(state);

	return rc;
}


static void
rebuild_large_object(void **state)
{
	test_arg_t	*arg = *state;
	daos_obj_id_t	oid;
	struct ioreq	req;
	char		dkey[32];
	const char	akey[] = "test_update akey";
	const char	rec[]  = "test_update record";
	d_rank_t	rank = 2;
	int		i;
	int		j;
	int		rc = 0;

	test_runnable_or_skip(arg, 4);

	T_BEGIN();
	for (i = 0; i < 5; i++) {
		oid = daos_test_oid_gen(arg->coh, OC_RP_2G8, 0, 0, arg->myrank);
		ioreq_init(&req, arg->coh, oid, DAOS_IOD_ARRAY, arg);
		for (j = 0; j < 10; j++) {
			sprintf(dkey, "dkey_%d\n", j);
			insert_single(dkey, akey, 0, (void *)rec, strlen(rec),
				      DAOS_TX_NONE, &req);
		}
		ioreq_fini(&req);
	}

	print_message("dmg pool exclude rank %u " DF_UUID "\n", rank, DP_UUID(arg->pool.pool_uuid));
	rc = ctl_pool_exclude(arg->dmg_config, arg->pool.pool_uuid, arg->group, rank, -1);
	assert_success(rc);

	/* wait until exclude rebuild done */
	test_rebuild_wait(&arg, 1);

	print_message("dmg pool reintegrate rank %u " DF_UUID "\n", rank,
		      DP_UUID(arg->pool.pool_uuid));
	rc = ctl_pool_reintegrate(arg->dmg_config, arg->pool.pool_uuid, arg->group, rank, -1);
	assert_success(rc);

	/* wait until reintegration rebuild is done */
	test_rebuild_wait(&arg, 1);

	T_END();
}

/* A target that fails to prepare for the reintegration must fail it, without any map change. */
static void
reint_fail_on_target_prepare(void **state)
{
	test_arg_t      *arg  = *state;
	daos_pool_info_t info = {0};
	d_rank_t         rank;
	uint32_t         map_ver;
	int              rc_reint;
	int              rc;

	FAULT_INJECTION_REQUIRED();

	test_runnable_or_skip(arg, 4);

	/*
	 * The pool map changes and the engine fail_loc are global: one client drives them. The
	 * other clients wait for it in the teardown, which is reached whether it passes or not.
	 */
	if (arg->myrank != 0)
		return;

	T_BEGIN();
	rank = test_get_last_svr_rank(arg);

	print_message("dmg pool exclude rank %u " DF_UUID "\n", rank, DP_UUID(arg->pool.pool_uuid));
	rc = ctl_pool_exclude(arg->dmg_config, arg->pool.pool_uuid, arg->group, rank, -1);
	assert_success(rc);
	test_rebuild_wait(&arg, 1);

	rc = daos_pool_query(arg->pool.poh, NULL, &info, NULL, NULL);
	assert_success(rc);
	map_ver = info.pi_map_ver;
	assert_true(info.pi_ndisabled > 0);

	/* The rank to reintegrate fails its container recovery. */
	rc = daos_debug_set_params(arg->group, rank, DMG_KEY_FAIL_LOC,
				   DAOS_POOL_RECOV_CONT_FAIL | DAOS_FAIL_ALWAYS, 0, NULL);
	assert_success(rc);

	print_message("dmg pool reintegrate rank %u " DF_UUID ", shall fail\n", rank,
		      DP_UUID(arg->pool.pool_uuid));
	rc_reint = ctl_pool_reintegrate(arg->dmg_config, arg->pool.pool_uuid, arg->group, rank, -1);

	/* Clear the fault before any assertion, not to leave it to the following tests. */
	rc = daos_debug_set_params(arg->group, rank, DMG_KEY_FAIL_LOC, 0, 0, NULL);
	assert_success(rc);
	assert_int_not_equal(rc_reint, 0);

	memset(&info, 0, sizeof(info));
	rc = daos_pool_query(arg->pool.poh, NULL, &info, NULL, NULL);
	assert_success(rc);
	assert_int_equal(info.pi_map_ver, map_ver);

	print_message("dmg pool reintegrate rank %u " DF_UUID "\n", rank,
		      DP_UUID(arg->pool.pool_uuid));
	rc = ctl_pool_reintegrate(arg->dmg_config, arg->pool.pool_uuid, arg->group, rank, -1);
	assert_success(rc);
	test_rebuild_wait(&arg, 1);

	T_END();
}

int
rebuild_small_pool_n4_rf1_setup(void **state)
{
	test_arg_t	*arg;
	int rc;

	save_group_state(state);
	rc = rebuild_sub_setup_common(state, REBUILD_SMALL_POOL_SIZE, 4, DAOS_PROP_CO_REDUN_RF1);
	if (rc) {
		/* Let's skip for this case, since it is possible there
		 * is not enough ranks here.
		 */
		print_message("It can not create the pool with 4 ranks"
			      " probably due to not enough ranks %d\n", rc);
		return 0;
	}
	rc = test_setup(state, SETUP_CONT_CONNECT, true, REBUILD_SMALL_POOL_SIZE, 4, NULL);
	if (rc) {
		/* Let's skip for this case, since it is possible there
		 * is not enough ranks here.
		 */
		print_message("container create failed, rc=%d\n", rc);
		return rc;
	}

	arg = *state;
	if (dt_obj_class != DAOS_OC_UNKNOWN)
		arg->obj_class = dt_obj_class;
	else
		arg->obj_class = DAOS_OC_R3S_SPEC_RANK;

	print_message("%s(): setup done\n", __FUNCTION__);
	return 0;
}

int
rebuild_small_pool_n4_setup(void **state)
{
	test_arg_t	*arg;
	int rc;

	save_group_state(state);
	rc = test_setup(state, SETUP_CONT_CONNECT, true,
			REBUILD_SMALL_POOL_SIZE, 4, NULL);
	if (rc) {
		print_message("It can not create the pool with 4 ranks"
			      " probably due to not enough ranks %d\n", rc);
		return rc;
	}

	arg = *state;
	if (dt_obj_class != DAOS_OC_UNKNOWN)
		arg->obj_class = dt_obj_class;
	else
		arg->obj_class = DAOS_OC_R3S_SPEC_RANK;

	return 0;
}

static void
rebuild_large_snap(void **state)
{
	test_arg_t	*arg = *state;
	daos_obj_id_t	oid;
	struct ioreq	req;
	int		tgt = DEFAULT_FAIL_TGT;
	daos_epoch_t	snap_epoch[100];
	int		i;

	test_runnable_or_skip(arg, 4);

	T_BEGIN();
	oid = daos_test_oid_gen(arg->coh, arg->obj_class, 0, 0, arg->myrank);
	oid = dts_oid_set_rank(oid, ranks_to_kill[0]);
	oid = dts_oid_set_tgt(oid, tgt);
	ioreq_init(&req, arg->coh, oid, DAOS_IOD_ARRAY, arg);
	/* Insert dkey/akey by different snapshot */
	for (i = 0; i < 100; i++) {
		char dkey[20] = { 0 };
		char akey[20] = { 0 };

		/* Update string for each snapshot */
		daos_cont_create_snap(arg->coh, &snap_epoch[i], NULL, NULL);
		sprintf(dkey, "dkey_%d", i);
		sprintf(akey, "akey_%d", i);
		insert_single(dkey, "a_key", 0, "data", 1, DAOS_TX_NONE, &req);
		insert_single("dkey", akey, 0, "data", 1, DAOS_TX_NONE, &req);
	}

	rebuild_single_pool_target(arg, ranks_to_kill[0], tgt, false);
	ioreq_fini(&req);

	reintegrate_single_pool_target(arg, ranks_to_kill[0], tgt);
	T_END();
}

static void
rebuild_full_shards(void **state)
{
	test_arg_t	*arg = *state;
	daos_obj_id_t	oid;
	struct ioreq	req;
	int		i;

	test_runnable_or_skip(arg, 4);

	T_BEGIN();
	/* require 4 nodes and 8 targets per node */
	if (arg->myrank == 0 && arg->srv_ntgts / arg->srv_nnodes != 8) {
		print_message("skip - require 4 nodes and 8 targets/node\n");
		return;
	}

	oid = daos_test_oid_gen(arg->coh, OC_RP_2G8, 0, 0, arg->myrank);
	ioreq_init(&req, arg->coh, oid, DAOS_IOD_ARRAY, arg);
	/* Insert dkey/akey by different snapshot */
	for (i = 0; i < 100; i++) {
		char dkey[20] = { 0 };
		char akey[20] = { 0 };

		/* Update string for each snapshot */
		sprintf(dkey, "dkey_%d", i);
		sprintf(akey, "akey_%d", i);
		insert_single(dkey, "a_key", 0, "data", 1, DAOS_TX_NONE, &req);
		insert_single("dkey", akey, 0, "data", 1, DAOS_TX_NONE, &req);
	}

	ioreq_fini(&req);

	/* rebuild and reintegration to use full shards */
	rebuild_single_pool_target(arg, 0, -1, false);
	rebuild_single_pool_target(arg, 3, -1, false);

	reintegrate_single_pool_target(arg, 0, -1);
	reintegrate_single_pool_target(arg, 3, -1);
	T_END();
}

static void
rebuild_punch_recs(void **state)
{
	test_arg_t	*arg = *state;
	daos_obj_id_t	oid;
	struct ioreq	req;
	daos_recx_t	recx;
	char		buffer[1001] = { 0 };
	int		i;
	int		rc;

	test_runnable_or_skip(arg, 4);

	T_BEGIN();
	oid = daos_test_oid_gen(arg->coh, arg->obj_class, 0, 0, arg->myrank);
	oid = dts_oid_set_rank(oid, ranks_to_kill[0]);
	ioreq_init(&req, arg->coh, oid, DAOS_IOD_ARRAY, arg);

	memset(buffer, 'a', 1000);
	recx.rx_idx = 0;
	recx.rx_nr = 1000;
	insert_recxs("d_key", "a_key", 1, DAOS_TX_NONE, &recx, 1, buffer,
		     1000, &req);

	for (i = 0; i < 5; i++) {
		/* punch string */
		recx.rx_idx = i * 100;
		recx.rx_nr = 50;
		punch_recxs("d_key", "a_key", &recx, 1, DAOS_TX_NONE, &req);
	}
	ioreq_fini(&req);

	rebuild_single_pool_target(arg, ranks_to_kill[0], -1, false);

	rc = daos_obj_verify(arg->coh, oid, DAOS_EPOCH_MAX);
	if (rc != 0)
		assert_rc_equal(rc, -DER_NOSYS);
	T_END();
}

static void
rebuild_multiple_group(void **state)
{
	test_arg_t		*arg = *state;
	daos_obj_id_t		oid;
	struct ioreq		req;
	d_rank_t		kill_rank = 0;
	int			kill_rank_nr;
	int			i;
	int			rc;

	test_runnable_or_skip(arg, 7);

	T_BEGIN();
	oid = daos_test_oid_gen(arg->coh, OC_RP_2G4, 0, 0, arg->myrank);
	ioreq_init(&req, arg->coh, oid, DAOS_IOD_ARRAY, arg);

	print_message("Insert %d kv record in object "DF_OID"\n",
		      KEY_NR, DP_OID(oid));
	for (i = 0; i < 50; i++) {
		char	key[32] = {0};
		daos_recx_t recx;
		char	data[10];
		char	akey[32] = {0};
		int	j;

		sprintf(key, "dkey_0_%d", i);
		recx.rx_idx = 0;
		recx.rx_nr = 10;
		memset(data, 'a', 10);
		for (j = 0; j < 10; j++) {
			sprintf(akey, "a_key_s_%d", j);
			insert_single(key, akey, 0, "data", strlen("data") + 1,
				      DAOS_TX_NONE, &req);
			sprintf(akey, "a_key_a_%d", j);
			insert_recxs(key, akey, 1, DAOS_TX_NONE, &recx, 1,
				     data, 10, &req);
		}
	}

	get_killing_rank_by_oid(arg, oid, 1, 0, &kill_rank, &kill_rank_nr);
	ioreq_fini(&req);

	rebuild_single_pool_target(arg, kill_rank, -1, false);

	rc = daos_obj_verify(arg->coh, oid, DAOS_EPOCH_MAX);
	if (rc != 0)
		assert_rc_equal(rc, -DER_NOSYS);

	reintegrate_with_inflight_io(arg, &oid, kill_rank, -1);

	rc = daos_obj_verify(arg->coh, oid, DAOS_EPOCH_MAX);
	if (rc != 0)
		assert_rc_equal(rc, -DER_NOSYS);
	T_END();
}

/** i/o to variable idx offset */
static void
rebuild_with_large_offset(void **state)
{
	test_arg_t	*arg = *state;
	daos_obj_id_t	oid;
	struct ioreq	req;
	daos_off_t	offset;
	d_rank_t	kill_rank = 0;
	int		kill_rank_nr;
	daos_recx_t	recxs[IOREQ_IOD_NR] = { 0 };
	char		data[128];
	int		i;
	int		rc;

	test_runnable_or_skip(arg, 4);

	T_BEGIN();
	oid = daos_test_oid_gen(arg->coh, arg->obj_class, 0, 0, arg->myrank);
	ioreq_init(&req, arg->coh, oid, DAOS_IOD_ARRAY, arg);
	memset(data, 'a', 128);
	for (offset = (UINT64_MAX >> 1), i = 0;
	     offset > 0 && i < IOREQ_IOD_NR;
	     offset >>= 16, i++) {
		recxs[i].rx_idx = offset;
		recxs[i].rx_nr = 5;
	}

	insert_recxs("large_idx_dkey", "large_idx_akey", 1, DAOS_TX_NONE,
		     recxs, i, data, i * 5, &req);

	get_killing_rank_by_oid(arg, oid, 1, 0, &kill_rank, &kill_rank_nr);
	ioreq_fini(&req);

	rebuild_single_pool_target(arg, kill_rank, -1, false);

	rc = daos_obj_verify(arg->coh, oid, DAOS_EPOCH_MAX);
	if (rc != 0)
		assert_rc_equal(rc, -DER_NOSYS);

	reintegrate_with_inflight_io(arg, &oid, kill_rank, -1);

	rc = daos_obj_verify(arg->coh, oid, DAOS_EPOCH_MAX);
	if (rc != 0)
		assert_rc_equal(rc, -DER_NOSYS);
	T_END();
}

#define LARGE_KEY_SIZE	1048576
/** i/o to variable idx offset */
static void
rebuild_with_large_key(void **state)
{
	test_arg_t	*arg = *state;
	daos_obj_id_t	oid;
	struct ioreq	req;
	char		*dkey;
	char		*akey;
	d_rank_t	kill_rank = 0;
	int		kill_rank_nr;
	int		i;
	int		rc;

	test_runnable_or_skip(arg, 4);

	T_BEGIN();
	oid = daos_test_oid_gen(arg->coh, arg->obj_class, 0, 0, arg->myrank);
	ioreq_init(&req, arg->coh, oid, DAOS_IOD_ARRAY, arg);
	dkey = calloc(LARGE_KEY_SIZE, 1);
	akey = calloc(LARGE_KEY_SIZE, 1);
	memset(dkey, 'd', LARGE_KEY_SIZE - 1);
	for (i = 0; i < 10; i++) {
		memset(akey, 'a' + i, LARGE_KEY_SIZE - 1);
		insert_single(dkey, akey, 0, "data", strlen("data") + 1,
			      DAOS_TX_NONE, &req);
	}

	get_killing_rank_by_oid(arg, oid, 1, 0, &kill_rank, &kill_rank_nr);
	ioreq_fini(&req);

	rebuild_single_pool_target(arg, kill_rank, -1, false);

	rc = daos_obj_verify(arg->coh, oid, DAOS_EPOCH_MAX);
	if (rc != 0)
		assert_rc_equal(rc, -DER_NOSYS);

	reintegrate_with_inflight_io(arg, &oid, kill_rank, -1);
	rc = daos_obj_verify(arg->coh, oid, DAOS_EPOCH_MAX);
	if (rc != 0)
		assert_rc_equal(rc, -DER_NOSYS);
	free(dkey);
	free(akey);
	T_END();
}

void
rebuild_with_dfs_open_create_punch(void **state)
{
	dfs_t		*dfs_mt;
	daos_handle_t	co_hdl;
	test_arg_t	*arg = *state;
	dfs_obj_t	*obj;
	dfs_obj_t	*dir;
	uuid_t		co_uuid;
	char		str[37];
	char		filename[32];
	d_rank_t	rank;
	daos_obj_id_t	oid;
	int		i;
	daos_size_t	chunk_size = 1048576;
	int		rc;

	test_runnable_or_skip(arg, 6);

	T_BEGIN();
	dfs_attr_t attr = {};

	attr.da_props = daos_prop_alloc(1);
	assert_non_null(attr.da_props);
	attr.da_props->dpp_entries[0].dpe_type = DAOS_PROP_CO_REDUN_LVL;
	attr.da_props->dpp_entries[0].dpe_val = DAOS_PROP_CO_REDUN_RANK;

	rc = dfs_cont_create(arg->pool.poh, &co_uuid, &attr, &co_hdl, &dfs_mt);
	daos_prop_free(attr.da_props);
	assert_int_equal(rc, 0);
	printf("Created DFS Container "DF_UUIDF"\n", DP_UUID(co_uuid));

	rc = dfs_open(dfs_mt, NULL, "dir1", S_IWUSR | S_IRUSR | S_IFDIR,
		      O_RDWR | O_CREAT, OC_RP_2G1, 0, NULL, &dir);
	assert_int_equal(rc, 0);

	for (i = 0; i < 20; i++) {
		sprintf(filename, "degrade_file_%d", i);
		rc = dfs_open(dfs_mt, dir, filename, S_IFREG | S_IWUSR | S_IRUSR,
			      O_RDWR | O_CREAT | O_EXCL, OC_RP_3G6, chunk_size, NULL, &obj);
		assert_int_equal(rc, 0);

		rc = dfs_release(obj);
		assert_int_equal(rc, 0);
	}

	dfs_obj2id(dir, &oid);

	rank = get_rank_by_oid_shard(arg, oid, 0);
	rebuild_single_pool_rank(arg, rank, false);

	reintegrate_single_pool_rank(arg, rank, false);
	daos_cont_status_clear(co_hdl, NULL);

	for (i = 0; i < 20; i++) {
		sprintf(filename, "degrade_file_%d", i);
		rc = dfs_remove(dfs_mt, dir, filename, 0, NULL);
		assert_int_equal(rc, 0);

		rc = dfs_open(dfs_mt, dir, filename, S_IFREG | S_IWUSR | S_IRUSR,
			      O_RDWR | O_CREAT | O_EXCL, OC_RP_3G6, chunk_size, NULL, &obj);
		assert_int_equal(rc, 0);
		rc = dfs_release(obj);
		assert_int_equal(rc, 0);
	}

	rc = dfs_release(dir);
	assert_int_equal(rc, 0);

	rc = dfs_umount(dfs_mt);
	assert_int_equal(rc, 0);

	rc = daos_cont_close(co_hdl, NULL);
	assert_rc_equal(rc, 0);

	uuid_unparse(co_uuid, str);
	rc = daos_cont_destroy(arg->pool.poh, str, 1, NULL);
	assert_rc_equal(rc, 0);
	T_END();
}

static int
rebuild_wait_reset_fail_cb(void *data)
{
	test_arg_t	*arg = data;

	print_message("wait 60 seconds for rebuild/reclaim\n");
	sleep(60);

	print_message("clearing fault injection on all engines\n");
	daos_debug_set_params(arg->group, -1, DMG_KEY_FAIL_LOC, 0, 0, NULL);
	daos_debug_set_params(arg->group, -1, DMG_KEY_FAIL_VALUE, 0, 0, NULL);
	daos_debug_set_params(arg->group, -1, DMG_KEY_FAIL_NUM, 0, 0, NULL);

	return 0;
}

static void
rebuild_many_objects_with_failure(void **state)
{
	test_arg_t	*arg = *state;
	daos_obj_id_t	*oids;
	int		rc;
	int		i;

	FAULT_INJECTION_REQUIRED();

	test_runnable_or_skip(arg, 6);

	T_BEGIN();
	D_ALLOC_ARRAY(oids, 8000);
	for (i = 0; i < 8000; i++) {
		char buffer[256];
		daos_recx_t recx;
		struct ioreq req;

		oids[i] = daos_test_oid_gen(arg->coh, OC_RP_3G1, 0, 0, arg->myrank);
		ioreq_init(&req, arg->coh, oids[i], DAOS_IOD_ARRAY, arg);
		memset(buffer, 'a', 256);
		recx.rx_idx = 0;
		recx.rx_nr = 256;
		insert_recxs("d_key", "a_key", 1, DAOS_TX_NONE, &recx, 1, buffer, 256, &req);

		ioreq_fini(&req);
	}

	/* Inject faults on engines */
	if (arg->myrank == 0) {
		print_message("inject fault DAOS_REBUILD_OBJ_FAIL on all engines\n");
		daos_debug_set_params(arg->group, -1, DMG_KEY_FAIL_LOC,
				      DAOS_REBUILD_OBJ_FAIL | DAOS_FAIL_ALWAYS, 0, NULL);
		daos_debug_set_params(arg->group, -1, DMG_KEY_FAIL_VALUE, 50, 0, NULL);
	}

	arg->rebuild_cb = rebuild_wait_reset_fail_cb;
	rebuild_single_pool_target(arg, 3, -1, false);

	for (i = 0; i < 8000; i++) {
		rc = daos_obj_verify(arg->coh, oids[i], DAOS_EPOCH_MAX);
		if (rc != 0)
			assert_rc_equal(rc, -DER_NOSYS);
	}
	D_FREE(oids);
	T_END();
}

#define KB 1024
#define MB (KB * 1024)
#define GB (MB * 1024)

static void
inject_corruption(const int my_rank, const int injection_rank, const char *injection_group,
		  const int injection_count)
{
	int	fault_injection = DAOS_CSUM_CORRUPT_DISK | DAOS_FAIL_SOME;

	if (my_rank == 0) {
		daos_debug_set_params(injection_group, injection_rank, DMG_KEY_FAIL_NUM,
				      injection_count, 0, NULL);
		daos_debug_set_params(injection_group, injection_rank, DMG_KEY_FAIL_LOC,
				      fault_injection, 0, NULL);
	}
}

/*
 * This test was introduced to troubleshoot hitting an assert in rpc_csum.c "csum->cs_csum != NULL".
 * It tests that nothing breaks while the checksum scrubber detects data corruption and
 * initiates a drain on multiple targets due to the corruption threshold being hit.
 */
static void
rebuild_object_with_csum_error(void **state)
{
	test_arg_t	*arg = *state;
	d_sg_list_t	 sgl = {0};
	int		 rc = 0;
	int		 i, j;
	daos_handle_t	 poh = arg->pool.poh;
	/* only injection to rank 0, increase to 3 when rebuild could handle checksum error */
	daos_key_t	 dkey, akey;
	uint64_t	 dkey_val;
	char		*akey_val = "0";
	daos_prop_t	*cont_props;
	uuid_t		 cont_uuid;
	char		 uuid_cont_str[DAOS_UUID_STR_SIZE];
	daos_handle_t	 coh;
	daos_handle_t	 oh;
	daos_obj_id_t	 oid;
	daos_recx_t	 recx;
	daos_iod_t	 iod;
	uint8_t		*pool_uuid = arg->pool.pool_uuid;

	/* test params */
	daos_size_t	transfer_size = 1 * MB;
	daos_size_t      block_size    = 200L * MB;
	daos_size_t	io_count = block_size / transfer_size;
	uint32_t	iterations = 2;

	FAULT_INJECTION_REQUIRED();

	test_runnable_or_skip(arg, 3);

	T_BEGIN();

	/* setup pool to have scrubbing turned on */
	assert_success(ctl_pool_set_prop(dmg_config_file, "scrub", "timed", pool_uuid));
	assert_success(ctl_pool_set_prop(dmg_config_file, "scrub_freq", "1", pool_uuid));
	assert_success(ctl_pool_set_prop(dmg_config_file, "scrub_thresh", "2", pool_uuid));

	/* setup container */
	cont_props = daos_prop_alloc(3);
	assert_non_null(cont_props);
	cont_props->dpp_entries[0].dpe_type = DAOS_PROP_CO_REDUN_LVL;
	cont_props->dpp_entries[0].dpe_val = DAOS_PROP_CO_REDUN_RANK;
	cont_props->dpp_entries[1].dpe_type = DAOS_PROP_CO_REDUN_FAC;
	cont_props->dpp_entries[1].dpe_val = 1;
	cont_props->dpp_entries[2].dpe_type = DAOS_PROP_CO_CSUM;
	cont_props->dpp_entries[2].dpe_val = DAOS_PROP_CO_CSUM_CRC16;

	if (arg->myrank == 0) {
		/* make sure corruption is disabled while creating cont ... */
		daos_debug_set_params(arg->group, -1, DMG_KEY_FAIL_LOC, 0, 0, NULL);
		daos_debug_set_params(arg->group, -1, DMG_KEY_FAIL_NUM, 0, 0, NULL);
	}

	assert_success(daos_cont_create(poh, &cont_uuid, cont_props, NULL));
	uuid_unparse(cont_uuid, uuid_cont_str);
	assert_success(daos_cont_open(poh, uuid_cont_str, DAOS_COO_RW, &coh, NULL, NULL));

	/* setup object */
	oid = daos_test_oid_gen(coh, OC_RP_2GX, 0, 0, 0);
	assert_success(daos_obj_open(coh, oid, DAOS_OO_RW, &oh, NULL));

	/* setup keys */
	d_iov_set(&dkey, &dkey_val, sizeof(dkey_val));
	d_iov_set(&akey, akey_val, strlen(akey_val));

	/* setup IOD and SGL */
	recx.rx_idx = 0;
	recx.rx_nr = transfer_size;

	iod.iod_nr = 1;
	iod.iod_type = DAOS_IOD_ARRAY;
	iod.iod_size = 1;
	iod.iod_name = akey;
	iod.iod_recxs = &recx;

	assert_success(d_sgl_init(&sgl, 1));
	assert_success(daos_iov_alloc(&sgl.sg_iovs[0], transfer_size, true));
	memset(sgl.sg_iovs[0].iov_buf, 0xa, transfer_size);

	for (j = 0; j < iterations && rc == 0; j++) {
		print_message("iteration: %d\n", j);
		for (i = 0; i < io_count && rc == 0; i++) {
			if (i % 10 == 0)
				inject_corruption(arg->myrank, 0, arg->group, 2);
			dkey_val = i;
			rc = daos_obj_update(oh, DAOS_TX_NONE, 0, &dkey, 1, &iod, &sgl, NULL);
			if (rc != 0)
				print_message("Error updating object: "DF_RC"\n", DP_RC(rc));
		}
		for (i = 0; i < io_count && rc == 0; i++) {
			dkey_val = i;
			rc = daos_obj_fetch(oh, DAOS_TX_NONE, 0, &dkey, 1, &iod, &sgl, NULL, NULL);
			if (rc != 0)
				print_message("Error fetching object: "DF_RC"\n", DP_RC(rc));
		}
	}

	if (arg->myrank == 0) {
		/* reset fault injection */
		daos_debug_set_params(arg->group, -1, DMG_KEY_FAIL_LOC, 0, 0, NULL);
		daos_debug_set_params(arg->group, -1, DMG_KEY_FAIL_NUM, 0, 0, NULL);
	}

	test_rebuild_wait_to_start(&arg, 1);
	test_rebuild_wait(&arg, 1);

	/* clean up */
	assert_success(daos_cont_close(coh, NULL));
	assert_success(daos_cont_destroy(poh, uuid_cont_str, false, NULL));
	assert_success(ctl_pool_set_prop(dmg_config_file, "scrub", "off", arg->pool.pool_uuid));
	T_END();
}

struct rebuild_cb_arg {
	dfs_t		*dfs_mt;
	dfs_obj_t	*dir;
	daos_off_t	offset;
	daos_size_t	size;
};


static int
rebuild_dfs_read_check(dfs_t *dfs_mt, dfs_obj_t *dir, daos_off_t offset,
		       daos_size_t size)
{
	d_iov_t		iov;
	d_sg_list_t	sgl;
	char		*buf;
	char		*verify_buf;
	char		filename[32];
	dfs_obj_t	*obj;
	daos_size_t	read_size = size;
	int		i;
	int		rc;

	buf = malloc(size);
	assert_non_null(buf);
	verify_buf = malloc(size);
	assert_non_null(verify_buf);
	memset(verify_buf, 'a', size);

	d_iov_set(&iov, buf, size);
	sgl.sg_nr = 1;
	sgl.sg_iovs = &iov;
	for (i = 0; i < 20; i++) {
		sprintf(filename, "rebuild_file_%d", i);
		rc = dfs_open(dfs_mt, dir, filename, S_IFREG | S_IWUSR | S_IRUSR,
			      O_RDONLY | O_EXCL, OC_RP_3G6, 1048576, NULL, &obj);
		assert_int_equal(rc, 0);

		rc = dfs_read(dfs_mt, obj, &sgl, 0, &read_size, NULL);
		assert_int_equal(rc, 0);

		assert_int_equal(read_size, size);
		assert_memory_equal(buf, verify_buf, size);
		rc = dfs_release(obj);
		assert_int_equal(rc, 0);
	}

	free(buf);
	return 0;
}

static int
rebuild_dfs_write(dfs_t *dfs_mt, dfs_obj_t *dir, daos_off_t offset,
		  daos_size_t size, uint32_t flags)
{
	d_iov_t		iov;
	d_sg_list_t	sgl;
	char		*buf;
	char		filename[32];
	dfs_obj_t	*obj;
	int		i;
	int		rc;

	buf = malloc(size);
	assert_non_null(buf);
	memset(buf, 'a', size);
	d_iov_set(&iov, buf, size);
	sgl.sg_nr = 1;
	sgl.sg_iovs = &iov;
	for (i = 0; i < 20; i++) {
		sprintf(filename, "rebuild_file_%d", i);
		rc = dfs_open(dfs_mt, dir, filename, S_IFREG | S_IWUSR | S_IRUSR,
			      flags, OC_RP_3G6, 1048576, NULL, &obj);
		assert_int_equal(rc, 0);

		rc = dfs_write(dfs_mt, obj, &sgl, offset, NULL);
		assert_int_equal(rc, 0);

		rc = dfs_release(obj);
		assert_int_equal(rc, 0);
	}

	free(buf);
	return 0;
}

static int
rebuild_dfs_remove(dfs_t *dfs_mt, dfs_obj_t *dir)
{
	char	filename[32];
	int	i;
	int	rc;

	for (i = 0; i < 20; i++) {
		sprintf(filename, "rebuild_file_%d", i);
		rc = dfs_remove(dfs_mt, dir, filename, 0, NULL);
		assert_int_equal(rc, 0);
	}
	return 0;
}

static void
rebuild_dfs_prep(test_arg_t *arg, dfs_t **dfs_mt, dfs_obj_t **dir,
		 daos_handle_t *co_hdl, uuid_t *co_uuid)
{
	dfs_attr_t	attr = {};
	int		rc;

	attr.da_props = daos_prop_alloc(2);
	assert_non_null(attr.da_props);
	attr.da_props->dpp_entries[0].dpe_type = DAOS_PROP_CO_REDUN_LVL;
	attr.da_props->dpp_entries[0].dpe_val = DAOS_PROP_CO_REDUN_RANK;
	attr.da_props->dpp_entries[1].dpe_type = DAOS_PROP_CO_REDUN_FAC;
	attr.da_props->dpp_entries[1].dpe_val = DAOS_PROP_CO_REDUN_RF1;

	rc = dfs_cont_create(arg->pool.poh, co_uuid, &attr, co_hdl, dfs_mt);
	daos_prop_free(attr.da_props);
	assert_int_equal(rc, 0);

	printf("Created DFS Container "DF_UUIDF"\n", DP_UUID(*co_uuid));

	rc = dfs_open(*dfs_mt, NULL, "dir1", S_IWUSR | S_IRUSR | S_IFDIR,
		      O_RDWR | O_CREAT, OC_RP_3G6, 0, NULL, dir);
	assert_int_equal(rc, 0);

	rc = rebuild_dfs_write(*dfs_mt, *dir, 0, 1048576, O_RDWR | O_CREAT | O_EXCL);
	assert_int_equal(rc, 0);
}

static void
rebuild_dfs_fini(test_arg_t *arg, dfs_t *dfs_mt, dfs_obj_t *dir,
		 daos_handle_t co_hdl, uuid_t co_uuid)
{
	char str[37];
	int rc;

	rc = dfs_release(dir);
	assert_int_equal(rc, 0);

	rc = dfs_umount(dfs_mt);
	assert_int_equal(rc, 0);

	rc = daos_cont_close(co_hdl, NULL);
	assert_rc_equal(rc, 0);

	uuid_unparse(co_uuid, str);
	rc = daos_cont_destroy(arg->pool.poh, str, 1, NULL);
	assert_rc_equal(rc, 0);
}

static int
rebuild_dfs_append_cb(void *data)
{
	test_arg_t	*arg = data;
	struct rebuild_cb_arg *cb_arg = arg->rebuild_cb_arg;

	rebuild_dfs_write(cb_arg->dfs_mt, cb_arg->dir, cb_arg->offset,
			  cb_arg->size, O_RDWR | O_EXCL);
	print_message("%s(): completed rebuild_dfs_write()\n", __FUNCTION__);
	if (arg->myrank == 0) {
		daos_debug_set_params(arg->group, -1, DMG_KEY_FAIL_LOC,
				      0, 0, NULL);
		daos_debug_set_params(arg->group, -1, DMG_KEY_FAIL_VALUE,
				      0, 0, NULL);
	}

	return 0;
}

static int
rebuild_dfs_punch_cb(void *data)
{
	test_arg_t	*arg = data;
	struct rebuild_cb_arg *cb_arg = arg->rebuild_cb_arg;

	rebuild_dfs_remove(cb_arg->dfs_mt, cb_arg->dir);
	print_message("%s(): completed rebuild_dfs_remove()\n", __FUNCTION__);
	if (arg->myrank == 0) {
		daos_debug_set_params(arg->group, -1, DMG_KEY_FAIL_LOC,
				      0, 0, NULL);
		daos_debug_set_params(arg->group, -1, DMG_KEY_FAIL_VALUE,
				      0, 0, NULL);
	}

	return 0;
}

void
rebuild_with_dfs_inflight_append(void **state)
{
	test_arg_t	*arg = *state;
	dfs_t		*dfs_mt;
	daos_handle_t	co_hdl;
	dfs_obj_t	*dir;
	uuid_t		co_uuid;
	d_rank_t	rank;
	daos_obj_id_t	oid;
	struct rebuild_cb_arg cb_arg;

	FAULT_INJECTION_REQUIRED();

	test_runnable_or_skip(arg, 6);

	T_BEGIN();
	daos_pool_set_prop(arg->pool.pool_uuid, "reclaim", "disabled");
	rebuild_dfs_prep(arg, &dfs_mt, &dir, &co_hdl, &co_uuid);

	arg->rebuild_cb = rebuild_dfs_append_cb;
	cb_arg.dfs_mt = dfs_mt;
	cb_arg.dir = dir;
	cb_arg.offset = 1048576;
	cb_arg.size = 1048576;
	arg->rebuild_cb_arg = &cb_arg;

	dfs_obj2id(dir, &oid);
	rank = get_rank_by_oid_shard(arg, oid, 0);
	if (arg->myrank == 0) {
		daos_debug_set_params(arg->group, -1, DMG_KEY_FAIL_LOC,
				      DAOS_REBUILD_TGT_REBUILD_HANG, 0, NULL);
		daos_debug_set_params(arg->group, -1, DMG_KEY_FAIL_VALUE,
				      2, 0, NULL);
	}

	rebuild_single_pool_rank(arg, rank, false);

	arg->rebuild_cb = rebuild_dfs_append_cb;
	cb_arg.dfs_mt = dfs_mt;
	cb_arg.dir = dir;
	cb_arg.offset = 1048576 * 2;
	cb_arg.size = 1048576;
	arg->rebuild_cb_arg = &cb_arg;
	if (arg->myrank == 0) {
		daos_debug_set_params(arg->group, -1, DMG_KEY_FAIL_LOC,
				      DAOS_REBUILD_TGT_REBUILD_HANG, 0, NULL);
		daos_debug_set_params(arg->group, -1, DMG_KEY_FAIL_VALUE,
				      2, 0, NULL);
	}
	reintegrate_single_pool_rank(arg, rank, false);

	rebuild_dfs_read_check(dfs_mt, dir, 0, 1048576 * 3);

	rebuild_dfs_fini(arg, dfs_mt, dir, co_hdl, co_uuid);
	T_END();
}

void
rebuild_with_dfs_inflight_punch(void **state)
{
	test_arg_t	*arg = *state;
	dfs_t		*dfs_mt;
	daos_handle_t	co_hdl;
	dfs_obj_t	*dir;
	uuid_t		co_uuid;
	d_rank_t	rank;
	daos_obj_id_t	oid;
	char		filename[32];
	int		i;
	struct rebuild_cb_arg cb_arg;
	struct stat	st;
	int		rc;

	FAULT_INJECTION_REQUIRED();

	test_runnable_or_skip(arg, 6);

	T_BEGIN();
	daos_pool_set_prop(arg->pool.pool_uuid, "reclaim", "disabled");
	rebuild_dfs_prep(arg, &dfs_mt, &dir, &co_hdl, &co_uuid);

	arg->rebuild_cb = rebuild_dfs_punch_cb;
	cb_arg.dfs_mt = dfs_mt;
	cb_arg.dir = dir;
	arg->rebuild_cb_arg = &cb_arg;

	if (arg->myrank == 0) {
		daos_debug_set_params(arg->group, -1, DMG_KEY_FAIL_LOC,
				      DAOS_REBUILD_TGT_REBUILD_HANG, 0, NULL);
		daos_debug_set_params(arg->group, -1, DMG_KEY_FAIL_VALUE,
				      2, 0, NULL);
	}
	dfs_obj2id(dir, &oid);
	rank = get_rank_by_oid_shard(arg, oid, 0);
	rebuild_single_pool_rank(arg, rank, false);
	for (i = 0; i < 20; i++) {
		sprintf(filename, "rebuild_file_%d", i);
		rc = dfs_stat(dfs_mt, dir, filename, &st);
		assert_int_not_equal(rc, 0);
	}

	/* recreate the file */
	rebuild_dfs_write(dfs_mt, dir, 0, 1048576, O_RDWR | O_CREAT | O_EXCL);
	arg->rebuild_cb = rebuild_dfs_punch_cb;
	arg->rebuild_cb_arg = &cb_arg;

	if (arg->myrank == 0) {
		daos_debug_set_params(arg->group, -1, DMG_KEY_FAIL_LOC,
				      DAOS_REBUILD_TGT_REBUILD_HANG, 0, NULL);
		daos_debug_set_params(arg->group, -1, DMG_KEY_FAIL_VALUE,
				      2, 0, NULL);
	}
	reintegrate_single_pool_rank(arg, rank, false);
	for (i = 0; i < 20; i++) {
		sprintf(filename, "rebuild_file_%d", i);
		rc = dfs_stat(dfs_mt, dir, filename, &st);
		assert_int_not_equal(rc, 0);
	}

	rebuild_dfs_fini(arg, dfs_mt, dir, co_hdl, co_uuid);
	T_END();
}

static int
rebuild_dfs_create_append_cb(void *data)
{
	test_arg_t		*arg = data;
	struct rebuild_cb_arg	*cb_arg = arg->rebuild_cb_arg;

	rebuild_dfs_write(cb_arg->dfs_mt, cb_arg->dir, cb_arg->offset,
			  cb_arg->size, O_RDWR | O_CREAT | O_EXCL);
	print_message("%s(): completed rebuild_dfs_write()\n", __FUNCTION__);
	if (arg->myrank == 0) {
		daos_debug_set_params(arg->group, -1, DMG_KEY_FAIL_LOC,
				      0, 0, NULL);
		daos_debug_set_params(arg->group, -1, DMG_KEY_FAIL_VALUE,
				      0, 0, NULL);
	}

	return 0;
}

void
rebuild_with_dfs_inflight_append_punch(void **state)
{
	test_arg_t	*arg = *state;
	dfs_t		*dfs_mt;
	daos_handle_t	co_hdl;
	dfs_obj_t	*dir;
	uuid_t		co_uuid;
	d_rank_t	rank;
	daos_obj_id_t	oid;
	char		filename[32];
	int		i;
	struct rebuild_cb_arg cb_arg;
	struct stat	st;
	int		rc;

	FAULT_INJECTION_REQUIRED();

	test_runnable_or_skip(arg, 6);

	T_BEGIN();
	daos_pool_set_prop(arg->pool.pool_uuid, "reclaim", "disabled");
	rebuild_dfs_prep(arg, &dfs_mt, &dir, &co_hdl, &co_uuid);

	arg->rebuild_cb = rebuild_dfs_punch_cb;
	cb_arg.dfs_mt = dfs_mt;
	cb_arg.dir = dir;
	arg->rebuild_cb_arg = &cb_arg;
	if (arg->myrank == 0)
		daos_debug_set_params(arg->group, -1, DMG_KEY_FAIL_LOC,
				      DAOS_REBUILD_TGT_REBUILD_HANG, 0, NULL);
	dfs_obj2id(dir, &oid);
	rank = get_rank_by_oid_shard(arg, oid, 0);
	rebuild_single_pool_rank(arg, rank, false);
	for (i = 0; i < 20; i++) {
		sprintf(filename, "rebuild_file_%d", i);
		rc = dfs_stat(dfs_mt, dir, filename, &st);
		assert_int_not_equal(rc, 0);
	}

	if (arg->myrank == 0) {
		daos_debug_set_params(arg->group, -1, DMG_KEY_FAIL_LOC,
				      DAOS_REBUILD_TGT_REBUILD_HANG | DAOS_FAIL_ALWAYS,
				      0, NULL);
		daos_debug_set_params(arg->group, -1, DMG_KEY_FAIL_VALUE,
				      2, 0, NULL);
	}
	/* recreate the file */
	print_message("create append continue\n");
	arg->rebuild_cb = rebuild_dfs_create_append_cb;
	cb_arg.dfs_mt = dfs_mt;
	cb_arg.dir = dir;
	cb_arg.offset = 0;
	cb_arg.size = 1048576 + 10;
	arg->rebuild_cb_arg = &cb_arg;
	reintegrate_single_pool_rank(arg, rank, false);

	rebuild_dfs_read_check(dfs_mt, dir, 0, 1048576 + 10);
	rebuild_dfs_fini(arg, dfs_mt, dir, co_hdl, co_uuid);
	T_END();
}

static int
rebuild_dfs_punch_create_cb(void *data)
{
	test_arg_t		*arg = data;
	struct rebuild_cb_arg	*cb_arg = arg->rebuild_cb_arg;
	int			i;

	print_message("%s(): start remove/update loop\n", __FUNCTION__);
	for (i = 0; i < 100; i++) {
		rebuild_dfs_remove(cb_arg->dfs_mt, cb_arg->dir);
		rebuild_dfs_write(cb_arg->dfs_mt, cb_arg->dir, cb_arg->offset,
				  cb_arg->size, O_RDWR | O_CREAT | O_EXCL);
	}
	print_message("%s() end remove/update loop\n", __FUNCTION__);

	return 0;
}

void
rebuild_with_dfs_inflight_punch_create(void **state)
{
	test_arg_t	*arg = *state;
	dfs_t		*dfs_mt;
	daos_handle_t	co_hdl;
	dfs_obj_t	*dir;
	uuid_t		co_uuid;
	d_rank_t	rank;
	daos_obj_id_t	oid;
	char		filename[32];
	int		i;
	struct rebuild_cb_arg cb_arg;
	struct stat	st;
	int		rc;

	test_runnable_or_skip(arg, 6);

	T_BEGIN();
	daos_pool_set_prop(arg->pool.pool_uuid, "reclaim", "disabled");
	rebuild_dfs_prep(arg, &dfs_mt, &dir, &co_hdl, &co_uuid);

	dfs_obj2id(dir, &oid);
	rank = get_rank_by_oid_shard(arg, oid, 0);
	rebuild_single_pool_rank(arg, rank, false);
	for (i = 0; i < 20; i++) {
		sprintf(filename, "rebuild_file_%d", i);
		rc = dfs_stat(dfs_mt, dir, filename, &st);
		assert_int_equal(rc, 0);
	}

	/* recreate the file */
	arg->rebuild_cb = rebuild_dfs_punch_create_cb;
	cb_arg.dfs_mt = dfs_mt;
	cb_arg.dir = dir;
	cb_arg.offset = 0;
	cb_arg.size = 1048576 + 10;
	arg->rebuild_cb_arg = &cb_arg;
	reintegrate_single_pool_rank(arg, rank, false);

	rebuild_dfs_read_check(dfs_mt, dir, 0, 1048576 + 10);
	rebuild_dfs_fini(arg, dfs_mt, dir, co_hdl, co_uuid);
	T_END();
}

/** create a new pool/container for each test */
#define RSR_OBJ_NR    4
#define RSR_DKEY_NR   2
#define RSR_REC_SIZE  (256 * 1024)
#define RSR_EC_SIZE   4096
/* How long the rebuild may take after its source is back, in seconds. */
#define RSR_WAIT_SECS 480

/*
 * What rebuild_source_restart() and its callback and teardown share. Whatever is to be put
 * back or freed is recorded here, for the teardown: a case which is skipped or which fails
 * leaves it at any point.
 */
static struct {
	/* the rank which is only a source, and is restarted */
	d_rank_t      rsr_src;
	/* the rank which is excluded from the pool */
	d_rank_t      rsr_excl;
	d_rank_t      rsr_leader;
	/* a rank which this case stopped and which is not known to be joined again */
	d_rank_t      rsr_stopped;
	/* fail_locs are set on the engines */
	bool          rsr_injected;
	daos_obj_id_t rsr_oids[RSR_OBJ_NR];
	/* the shard of each object which is on rsr_excl */
	int           rsr_excl_shard[RSR_OBJ_NR];
	/* an object which is rebuilt on a rank which holds its migration, -1 if none */
	int           rsr_held;
	daos_obj_id_t rsr_ec_oid;
	struct ioreq  rsr_ec_req;
	bool          rsr_ec_open;
	char         *rsr_ec_buf;
} rsr = {.rsr_stopped = CRT_NO_RANK, .rsr_held = -1};

static void
rsr_reset(void)
{
	memset(&rsr, 0, sizeof(rsr));
	rsr.rsr_stopped = CRT_NO_RANK;
	rsr.rsr_held    = -1;
}

/* The ranks of the first \a nr shards of \a oid. */
static void
rsr_oid_ranks(test_arg_t *arg, daos_obj_id_t oid, d_rank_t *ranks, int nr)
{
	struct daos_obj_layout *layout;
	int                     i;
	int                     rc;

	rc = daos_obj_layout_get(arg->coh, oid, &layout);
	assert_rc_equal(rc, 0);
	assert_true(layout->ol_shards[0]->os_replica_nr >= nr);
	for (i = 0; i < nr; i++)
		ranks[i] = layout->ol_shards[0]->os_shard_loc[i].sd_rank;
	rc = daos_obj_layout_free(layout);
	assert_rc_equal(rc, 0);
}

/* Whether the control plane tells that \a rank is in state \a expected within \a timeout. */
static bool
rsr_rank_state_is(d_rank_t rank, const char *expected, int timeout)
{
	char state[32];
	int  rc = 0;
	int  i;

	for (i = 0; i <= timeout; i++) {
		rc = ctl_system_query_rank_state(dmg_config_file, rank, state, sizeof(state));
		if (rc == 0 && strcmp(state, expected) == 0) {
			print_message("rank %u is %s after %d seconds\n", rank, expected, i);
			return true;
		}
		if (i < timeout)
			sleep(1);
	}
	print_message("rank %u is not %s after %d seconds: rc %d, state %s\n", rank, expected,
		      timeout, rc, rc == 0 ? state : "unknown");
	return false;
}

/*
 * Best effort, for the callback and for the teardown: start the rank which this case stopped,
 * and clear the fail_locs. After a failed assertion in between nothing else does that.
 */
static void
rsr_cleanup(test_arg_t *arg)
{
	int i;
	int rc;
	int rc2;

	if (rsr.rsr_stopped != CRT_NO_RANK) {
		rc = ctl_system_start_rank(dmg_config_file, rsr.rsr_stopped);
		print_message("start rank %u again: %d\n", rsr.rsr_stopped, rc);
		if (rsr_rank_state_is(rsr.rsr_stopped, "joined", 60))
			rsr.rsr_stopped = CRT_NO_RANK;
	}
	if (rsr.rsr_injected) {
		/* An engine which was just started may not answer at once. */
		for (i = 0; i < 10; i++) {
			rc = daos_debug_set_params(arg->group, -1, DMG_KEY_FAIL_LOC, 0, 0, NULL);
			if (rc == 0)
				break;
			sleep(2);
		}
		rc2 = daos_debug_set_params(arg->group, -1, DMG_KEY_FAIL_VALUE, 0, 0, NULL);
		print_message("clear the fail_loc and the fail value on all engines: %d, %d\n", rc,
			      rc2);
		if (rc == 0 && rc2 == 0)
			rsr.rsr_injected = false;
	}
}

/* What the case allocated and opened. */
static void
rsr_fini(void)
{
	if (rsr.rsr_ec_open) {
		ioreq_fini(&rsr.rsr_ec_req);
		rsr.rsr_ec_open = false;
	}
	D_FREE(rsr.rsr_ec_buf);
}

/* Read the values of replicated object \a i and compare them with what was written. */
static void
rsr_read_check(test_arg_t *arg, int i)
{
	struct ioreq req;
	char         dkey[16];
	char        *buf;
	char        *rbuf;
	int          j;

	D_ALLOC(buf, RSR_REC_SIZE);
	assert_non_null(buf);
	D_ALLOC(rbuf, RSR_REC_SIZE);
	assert_non_null(rbuf);
	ioreq_init(&req, arg->coh, rsr.rsr_oids[i], DAOS_IOD_SINGLE, arg);
	for (j = 0; j < RSR_DKEY_NR; j++) {
		sprintf(dkey, "dkey_%d", j);
		memset(buf, 'a' + i * RSR_DKEY_NR + j, RSR_REC_SIZE);
		memset(rbuf, 0, RSR_REC_SIZE);
		lookup_single(dkey, "a_key", 0, rbuf, RSR_REC_SIZE, DAOS_TX_NONE, &req);
		assert_int_equal(req.iod[0].iod_size, RSR_REC_SIZE);
		assert_memory_equal(buf, rbuf, RSR_REC_SIZE);
	}
	ioreq_fini(&req);
	D_FREE(buf);
	D_FREE(rbuf);
}

static void
rsr_rebuild_status(test_arg_t *arg, struct daos_rebuild_status *st, uint32_t *map_ver)
{
	daos_pool_info_t pinfo = {.pi_bits = DPI_REBUILD_STATUS};
	int              rc;

	rc = daos_pool_query(arg->pool.poh, NULL, &pinfo, NULL, NULL);
	assert_rc_equal(rc, 0);
	*st = pinfo.pi_rebuild_st;
	if (map_ver != NULL)
		*map_ver = pinfo.pi_map_ver;
}

/*
 * The rebuild runs, and the migration is held on every engine but the pool service leader.
 * The rank which is only a source has nothing to pull: once the leader has recorded its pull
 * done, its engine is stopped and started again, without being excluded from the pool, and
 * the migration is released when that engine serves a read again. The engine which was
 * started again knows nothing of the rebuild and refuses its reads; it sends no status update
 * of the rebuild any more, so after a while the leader gives the rebuild up and tries again.
 */
static int
rebuild_source_restart_cb(void *data)
{
	test_arg_t                *arg = data;
	struct daos_rebuild_status st;
	daos_recx_t                recx;
	const char                *err = NULL;
	d_rank_t                   ranks[2];
	d_rank_t                   leader;
	uint32_t                   rb_ver  = 0;
	uint32_t                   ver     = 0;
	uint32_t                   ver2    = 0;
	bool                       skipped = false;
	bool                       done    = false;
	int                        held    = 0;
	int                        i;
	int                        rc;

	/* The leader does not hold its migration: it has the fail_loc of the observation. */
	for (i = 0; i < RSR_OBJ_NR; i++) {
		rsr_oid_ranks(arg, rsr.rsr_oids[i], ranks, 2);
		if (ranks[rsr.rsr_excl_shard[i]] == rsr.rsr_leader)
			continue;
		if (rsr.rsr_held < 0)
			rsr.rsr_held = i;
		held++;
	}
	print_message("%d of %d objects are rebuilt on a rank which holds its migration\n", held,
		      RSR_OBJ_NR);
	if (held == 0) {
		skipped = true;
		D_GOTO(out, err = "every object is rebuilt on the pool service leader");
	}

	/*
	 * Not by waiting: the leader tells whether it recorded the pull done of the source, for
	 * a rebuild which is in progress without error. Any other value is not that answer:
	 * the task is still queued, or it is another status.
	 */
	for (i = 0; i < 120 && !done; i += 2) {
		rsr_rebuild_status(arg, &st, &ver);
		if (st.rs_fail_rank != DAOS_REBUILD_QUERY_PD_PENDING &&
		    st.rs_fail_rank != DAOS_REBUILD_QUERY_PD_DONE) {
			if (rb_ver != 0)
				D_GOTO(out,
				       err = "the rebuild did not stay in progress while held");
		} else if (rb_ver != 0 && st.rs_version != rb_ver) {
			D_GOTO(out, err = "another rebuild is in progress");
		} else {
			rb_ver = st.rs_version;
			done   = st.rs_fail_rank == DAOS_REBUILD_QUERY_PD_DONE;
		}
		if (!done)
			sleep(2);
	}
	if (rb_ver == 0)
		D_GOTO(out, err = "the leader does not tell whether the source is pull done");
	if (!done)
		D_GOTO(out, err = "the source did not report pull done while the rebuild is held");
	rc = test_get_leader(arg, &leader);
	if (rc != 0 || leader != rsr.rsr_leader)
		D_GOTO(out, err = "the pool service leader changed");
	print_message("rank %u, a source only, reported pull done after %d seconds; rebuild of "
		      "version %u is in progress\n",
		      rsr.rsr_src, i, rb_ver);

	/*
	 * That rebuild has its epoch, and its scans are over: the other cell of the stripe is
	 * written above that epoch.
	 */
	recx.rx_idx = DAOS_EC_CELL_DEF;
	recx.rx_nr  = RSR_EC_SIZE;
	memset(rsr.rsr_ec_buf, 'B', RSR_EC_SIZE);
	insert_recxs("ec_dkey", "a_key", 1, DAOS_TX_NONE, &recx, 1, rsr.rsr_ec_buf, RSR_EC_SIZE,
		     &rsr.rsr_ec_req);

	print_message("stop rank %u (pool map version %u)\n", rsr.rsr_src, ver);
	rc = ctl_system_stop_rank(dmg_config_file, rsr.rsr_src, true);
	if (rc != 0)
		D_GOTO(out, err = "the source rank cannot be stopped");
	rsr.rsr_stopped = rsr.rsr_src;
	if (!rsr_rank_state_is(rsr.rsr_src, "stopped", 60))
		D_GOTO(out, err = "the source rank is not stopped");
	print_message("start rank %u again\n", rsr.rsr_src);
	rc = ctl_system_start_rank(dmg_config_file, rsr.rsr_src);
	if (rc != 0)
		D_GOTO(out, err = "the source rank cannot be started again");
	/* Still to be put back until it is known to be joined. */
	if (!rsr_rank_state_is(rsr.rsr_src, "joined", 120))
		D_GOTO(out, err = "the source rank did not join again");
	rsr.rsr_stopped = CRT_NO_RANK;

	/*
	 * The engine which was started again serves the pool: this object is not rebuilt yet,
	 * its one replica which can be read is on that rank. Otherwise a read of the migration
	 * fails there with an error for which the rebuild is tried again anyway, and nothing
	 * of this case is tested.
	 */
	rsr_read_check(arg, rsr.rsr_held);
	print_message("rank %u serves a read again\n", rsr.rsr_src);

	print_message("release the migration\n");
	rsr_cleanup(arg);
	if (rsr.rsr_injected)
		D_GOTO(out, err = "the fail_loc cannot be cleared");
	/* It was not excluded meanwhile. */
	rsr_rebuild_status(arg, &st, &ver2);
	if (ver2 != ver)
		D_GOTO(out, err = "the pool map changed while the source was restarted");

	for (i = 0; i < RSR_WAIT_SECS; i += 2) {
		if (test_rebuild_query(&arg, 1))
			break;
		sleep(2);
	}
	if (i >= RSR_WAIT_SECS)
		D_GOTO(out, err = "the rebuild did not complete after its source was restarted");
	print_message("the rebuild completed %d seconds after the release\n", i);
out:
	rsr_cleanup(arg);
	if (skipped) {
		print_message("%s: skipping\n", err);
		skip();
	}
	if (err != NULL)
		fail_msg("%s (source rank %u)", err, rsr.rsr_src);
	return 0;
}

/*
 * A rank which is only a source of a rebuild is restarted after it reported pull done, while
 * other ranks still fetch from it (DAOS-20273). The engine which was started again has no
 * tracker of the rebuild: it refuses the reads of the migration, and its EC aggregation is
 * not paused for the rebuild any more. The leader gives the rebuild up when the rank is
 * alive again and no status update of the rebuild comes from it (REBUILD_ALIVE_GRACE
 * seconds), and the next try completes without error; the objects are read back.
 *
 * The objects: four with two replicas, and one EC 2+1 object which loses its first data shard
 * and has its parity on the source. Of the EC object 4096 bytes are written at the start of
 * each of the two cells of one stripe (with the default cell size), the first before the
 * rebuild and the second above the epoch of its first try. That is a rebuild of partial
 * writes of an EC object through the restart; it is not a full stripe, and no round of the EC
 * aggregation is waited for or observed.
 */
static void
rebuild_source_restart(void **state)
{
	test_arg_t                *arg = *state;
	struct daos_rebuild_status st;
	struct ioreq               req;
	daos_obj_id_t              oid;
	daos_recx_t                recx;
	d_rank_t                   ranks[3];
	char                       dkey[16];
	char                      *buf;
	char                      *rbuf;
	int                        nr = 0;
	int                        i;
	int                        j;
	int                        rc;

	/* Before anything which may skip: the teardown puts back what is recorded. */
	rsr_reset();
	FAULT_INJECTION_REQUIRED();
	/* One client: the callback stops and starts an engine. */
	if (!test_runnable(arg, 4) || arg->rank_size > 1)
		skip();

	rc = test_get_leader(arg, &rsr.rsr_leader);
	assert_rc_equal(rc, 0);

	/*
	 * Objects with two replicas, on the same two ranks, neither of them the pool service
	 * leader: one rank is excluded, the other is the only source and is restarted.
	 */
	for (i = 0; i < 4000 && nr < RSR_OBJ_NR; i++) {
		oid = daos_test_oid_gen(arg->coh, OC_RP_2G1, 0, 0, arg->myrank);
		rsr_oid_ranks(arg, oid, ranks, 2);
		if (ranks[0] == rsr.rsr_leader || ranks[1] == rsr.rsr_leader)
			continue;
		if (nr == 0) {
			rsr.rsr_src  = ranks[0];
			rsr.rsr_excl = ranks[1];
		}
		if (ranks[0] == rsr.rsr_src && ranks[1] == rsr.rsr_excl)
			rsr.rsr_excl_shard[nr] = 1;
		else if (ranks[1] == rsr.rsr_src && ranks[0] == rsr.rsr_excl)
			rsr.rsr_excl_shard[nr] = 0;
		else
			continue;
		rsr.rsr_oids[nr++] = oid;
	}
	/* An EC object which loses its first data shard, with its parity on the source. */
	for (j = 0; j < 4000 && nr == RSR_OBJ_NR; j++) {
		oid = daos_test_oid_gen(arg->coh, OC_EC_2P1G1, 0, 0, arg->myrank);
		rsr_oid_ranks(arg, oid, ranks, 3);
		if (ranks[0] == rsr.rsr_excl && ranks[2] == rsr.rsr_src)
			break;
	}
	if (nr < RSR_OBJ_NR || j == 4000) {
		print_message("no objects for the case: %d replicated ones, leader rank %u\n", nr,
			      rsr.rsr_leader);
		skip();
	}
	rsr.rsr_ec_oid = oid;
	print_message("source rank %u, rank %u is excluded, leader rank %u; EC object " DF_OID
		      " on ranks %u, %u, %u\n",
		      rsr.rsr_src, rsr.rsr_excl, rsr.rsr_leader, DP_OID(oid), ranks[0], ranks[1],
		      ranks[2]);

	/* Too large to come with the enumeration: each dkey is fetched by the migration. */
	D_ALLOC(buf, RSR_REC_SIZE);
	assert_non_null(buf);
	for (i = 0; i < RSR_OBJ_NR; i++) {
		ioreq_init(&req, arg->coh, rsr.rsr_oids[i], DAOS_IOD_SINGLE, arg);
		for (j = 0; j < RSR_DKEY_NR; j++) {
			sprintf(dkey, "dkey_%d", j);
			memset(buf, 'a' + i * RSR_DKEY_NR + j, RSR_REC_SIZE);
			insert_single(dkey, "a_key", 0, buf, RSR_REC_SIZE, DAOS_TX_NONE, &req);
		}
		ioreq_fini(&req);
	}
	D_FREE(buf);
	/* The start of the first cell, the one of the shard which is excluded. */
	D_ALLOC(rsr.rsr_ec_buf, RSR_EC_SIZE);
	assert_non_null(rsr.rsr_ec_buf);
	ioreq_init(&rsr.rsr_ec_req, arg->coh, rsr.rsr_ec_oid, DAOS_IOD_ARRAY, arg);
	rsr.rsr_ec_open = true;
	recx.rx_idx     = 0;
	recx.rx_nr      = RSR_EC_SIZE;
	memset(rsr.rsr_ec_buf, 'A', RSR_EC_SIZE);
	insert_recxs("ec_dkey", "a_key", 1, DAOS_TX_NONE, &recx, 1, rsr.rsr_ec_buf, RSR_EC_SIZE,
		     &rsr.rsr_ec_req);

	/* A rank which is stopped is not excluded by itself. */
	rc = daos_pool_set_prop(arg->pool.pool_uuid, "self_heal", "rebuild");
	assert_rc_equal(rc, 0);

	/*
	 * An engine has one fail_loc: the leader tells the pull done of the source, the
	 * others hold their migration.
	 */
	rsr.rsr_injected = true;
	test_set_engine_fail_loc(arg, CRT_NO_RANK,
				 DAOS_REBUILD_TGT_REBUILD_HANG | DAOS_FAIL_ALWAYS);
	test_set_engine_fail_loc(arg, rsr.rsr_leader,
				 DAOS_REBUILD_QUERY_PULL_DONE | DAOS_FAIL_ALWAYS);
	rc = daos_debug_set_params(arg->group, rsr.rsr_leader, DMG_KEY_FAIL_VALUE, rsr.rsr_src, 0,
				   NULL);
	assert_rc_equal(rc, 0);

	arg->rebuild_cb = rebuild_source_restart_cb;
	rebuild_single_pool_rank(arg, rsr.rsr_excl, false);
	arg->rebuild_cb = NULL;

	/* Not only "no rebuild is running": the last one ended well. */
	rsr_rebuild_status(arg, &st, NULL);
	print_message("rebuild status: state %d, " DF_RC ", version %u\n", st.rs_state,
		      DP_RC(st.rs_errno), st.rs_version);
	assert_int_equal(st.rs_state, DRS_COMPLETED);
	assert_rc_equal(st.rs_errno, 0);

	for (i = 0; i < RSR_OBJ_NR; i++) {
		rsr_read_check(arg, i);
		rc = daos_obj_verify(arg->coh, rsr.rsr_oids[i], DAOS_EPOCH_MAX);
		if (rc != 0)
			assert_rc_equal(rc, -DER_NOSYS);
	}
	/* The cell which was rebuilt, and the other one. */
	D_ALLOC(rbuf, RSR_EC_SIZE);
	assert_non_null(rbuf);
	for (i = 0; i < 2; i++) {
		recx.rx_idx = i * DAOS_EC_CELL_DEF;
		recx.rx_nr  = RSR_EC_SIZE;
		memset(rsr.rsr_ec_buf, i == 0 ? 'A' : 'B', RSR_EC_SIZE);
		memset(rbuf, 0, RSR_EC_SIZE);
		lookup_recxs("ec_dkey", "a_key", 1, DAOS_TX_NONE, &recx, 1, rbuf, RSR_EC_SIZE,
			     &rsr.rsr_ec_req);
		assert_memory_equal(rsr.rsr_ec_buf, rbuf, RSR_EC_SIZE);
	}
	D_FREE(rbuf);
	rc = daos_obj_verify(arg->coh, rsr.rsr_ec_oid, DAOS_EPOCH_MAX);
	if (rc != 0)
		assert_rc_equal(rc, -DER_NOSYS);
}

/* Whatever the case left behind is put back and freed before the pool is destroyed. */
static int
rebuild_source_restart_teardown(void **state)
{
	rsr_cleanup(*state);
	rsr_fini();
	return test_teardown(state);
}

static const struct CMUnitTest rebuild_tests[] = {
    {"REBUILD1: rebuild small rec multiple dkeys", rebuild_dkeys, rebuild_small_sub_setup,
     test_teardown},
    {"REBUILD2: rebuild small rec multiple akeys", rebuild_akeys, rebuild_small_sub_setup,
     test_teardown},
    {"REBUILD3: rebuild small rec multiple indexes", rebuild_indexes, rebuild_small_sub_setup,
     test_teardown},
    {"REBUILD4: rebuild small rec multiple keys/indexes", rebuild_multiple, rebuild_small_sub_setup,
     test_teardown},
    {"REBUILD5: rebuild large rec single index", rebuild_large_rec, rebuild_small_sub_setup,
     test_teardown},
    {"REBUILD6: rebuild records with multiple snapshots", rebuild_snap_update_recs,
     rebuild_small_sub_setup, test_teardown},
    {"REBUILD7: rebuild punch/records with multiple snapshots", rebuild_snap_punch_recs,
     rebuild_small_sub_setup, test_teardown},
    {"REBUILD8: rebuild keys with multiple snapshots", rebuild_snap_update_keys,
     rebuild_small_sub_setup, test_teardown},
    {"REBUILD9: rebuild keys/punch with multiple snapshots", rebuild_snap_punch_keys,
     rebuild_small_sub_setup, test_teardown},
    {"REBUILD10: rebuild multiple objects", rebuild_objects, rebuild_sub_setup, test_teardown},
    {"REBUILD11: rebuild snapshotted punched object", rebuild_snap_punch_empty,
     rebuild_small_sub_setup, test_teardown},
    {"REBUILD12: rebuild sx object", rebuild_sx_object, rebuild_small_sub_rf0_setup, test_teardown},
    {"REBUILD13: rebuild xsf object", rebuild_xsf_object, rebuild_small_sub_setup, test_teardown},
    {"REBUILD14: rebuild large stripe object", rebuild_large_object,
     rebuild_small_pool_n4_rf1_setup, test_teardown},
    {"REBUILD15: rebuild with 100 snapshot", rebuild_large_snap, rebuild_small_sub_setup,
     test_teardown},
    {"REBUILD16: rebuild with full stripe", rebuild_full_shards, rebuild_small_pool_n4_rf1_setup,
     test_teardown},
    {"REBUILD17: rebuild with punch recxs", rebuild_punch_recs, rebuild_small_sub_setup,
     test_teardown},
    {"REBUILD18: rebuild with multiple group", rebuild_multiple_group, rebuild_small_sub_rf1_setup,
     test_teardown},
    {"REBUILD19: rebuild with large offset", rebuild_with_large_offset, rebuild_small_sub_setup,
     test_teardown},
    {"REBUILD20: rebuild with large key", rebuild_with_large_key, rebuild_small_sub_setup,
     test_teardown},
    {"REBUILD21: rebuild with dfs open create punch", rebuild_with_dfs_open_create_punch,
     rebuild_small_sub_rf1_setup, test_teardown},
    {"REBUILD22: rebuild lot of objects with failure", rebuild_many_objects_with_failure,
     rebuild_sub_setup, test_teardown},
    {"REBUILD23: object corrupt rebuild", rebuild_object_with_csum_error,
     rebuild_small_sub_rf1_setup, test_teardown},
    {"REBUILD24: rebuild with dfs in-flight append", rebuild_with_dfs_inflight_append,
     rebuild_small_sub_rf1_setup, test_teardown},
    {"REBUILD25: rebuild with dfs in-flight punch", rebuild_with_dfs_inflight_punch,
     rebuild_small_sub_rf1_setup, test_teardown},
    {"REBUILD26: rebuild with dfs in-flight append punch", rebuild_with_dfs_inflight_append_punch,
     rebuild_small_sub_rf1_setup, test_teardown},
    {"REBUILD27: rebuild with dfs in-flight punch create", rebuild_with_dfs_inflight_punch_create,
     rebuild_small_sub_rf1_setup, test_teardown},
    {"REBUILD28: rebuild sx object with reintegration mode no_data_sync",
     rebuild_sx_object_no_data_sync, rebuild_small_sub_rf0_setup,
     reintegration_no_data_sync_teardown},
    {"REBUILD29: reintegration fails if a target cannot be prepared", reint_fail_on_target_prepare,
     rebuild_small_sub_rf1_setup, test_teardown},
    {"REBUILD30: a source rank restarted after its pull done", rebuild_source_restart,
     rebuild_small_sub_rf1_setup, rebuild_source_restart_teardown},
};

int
run_daos_rebuild_simple_test(int rank, int size, int *sub_tests,
			     int sub_tests_size)
{
	int rc = 0;

	par_barrier(PAR_COMM_WORLD);
	if (sub_tests_size == 0) {
		sub_tests_size = ARRAY_SIZE(rebuild_tests);
		sub_tests = NULL;
	}

	rc = run_daos_sub_tests_only("DAOS_Rebuild_Simple", rebuild_tests,
				     ARRAY_SIZE(rebuild_tests), sub_tests,
				     sub_tests_size);

	par_barrier(PAR_COMM_WORLD);

	return rc;
}
