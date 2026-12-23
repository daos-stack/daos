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

#define RPP_OBJ_NR 8

/*
 * Update (\a val not 0, \a len bytes of it) or punch single value akey \a akey_c of dkey
 * \a dkey_c of \a oid, in the transaction \a th or DAOS_TX_NONE.
 */
static void
rpp_key_op_th(daos_handle_t coh, daos_obj_id_t oid, char dkey_c, char akey_c, char val, int len,
	      daos_handle_t th)
{
	static char   buf[4096];
	daos_handle_t oh;
	d_iov_t       dkey;
	d_iov_t       akey;
	d_iov_t       sg_iov;
	d_sg_list_t   sgl;
	daos_iod_t    iod = {0};
	int           rc;

	assert_true(len <= sizeof(buf));
	rc = daos_obj_open(coh, oid, DAOS_OO_RW, &oh, NULL);
	assert_rc_equal(rc, 0);
	d_iov_set(&dkey, &dkey_c, 1);
	d_iov_set(&akey, &akey_c, 1);
	if (val == 0) {
		rc = daos_obj_punch_akeys(oh, th, 0, &dkey, 1, &akey, NULL);
	} else {
		memset(buf, val, len);
		iod.iod_name = akey;
		iod.iod_type = DAOS_IOD_SINGLE;
		iod.iod_size = len;
		iod.iod_nr   = 1;
		d_iov_set(&sg_iov, buf, len);
		sgl.sg_nr     = 1;
		sgl.sg_nr_out = 0;
		sgl.sg_iovs   = &sg_iov;
		rc            = daos_obj_update(oh, th, 0, &dkey, 1, &iod, &sgl, NULL);
	}
	assert_rc_equal(rc, 0);
	rc = daos_obj_close(oh, NULL);
	assert_rc_equal(rc, 0);
}

static void
rpp_key_op(daos_handle_t coh, daos_obj_id_t oid, char dkey_c, char akey_c, char val)
{
	rpp_key_op_th(coh, oid, dkey_c, akey_c, val, 1, DAOS_TX_NONE);
}

/* The size of the value which the last rpp_fetch() read, 0 if there was none. */
static daos_size_t rpp_fetch_size;

/*
 * Fetch single value akey \a akey_c of dkey \a dkey_c of \a oid from shard \a shard, with
 * the fetch condition \a flags. The first byte of the value is returned in \a got, 0 if
 * there is none.
 */
static int
rpp_fetch(daos_handle_t coh, daos_obj_id_t oid, char dkey_c, char akey_c, int shard, uint64_t flags,
	  char *got)
{
	daos_handle_t oh;
	d_iov_t       dkey;
	d_iov_t       sg_iov;
	d_sg_list_t   sgl;
	daos_iod_t    iod = {0};
	static char   buf[4096];
	int           rc;
	int           rc2;

	*got           = 0;
	rpp_fetch_size = 0;
	rc             = daos_obj_open(coh, oid, DAOS_OO_RO, &oh, NULL);
	assert_rc_equal(rc, 0);
	d_iov_set(&dkey, &dkey_c, 1);
	d_iov_set(&iod.iod_name, &akey_c, 1);
	iod.iod_type = DAOS_IOD_SINGLE;
	iod.iod_size = DAOS_REC_ANY;
	iod.iod_nr   = 1;
	buf[0]       = 0;
	d_iov_set(&sg_iov, buf, sizeof(buf));
	sgl.sg_nr     = 1;
	sgl.sg_nr_out = 0;
	sgl.sg_iovs   = &sg_iov;
	daos_fail_value_set(shard);
	daos_fail_loc_set(DAOS_OBJ_SPECIAL_SHARD | DAOS_FAIL_ALWAYS);
	rc = daos_obj_fetch(oh, DAOS_TX_NONE, flags, &dkey, 1, &iod, &sgl, NULL, NULL);
	daos_fail_loc_set(0);
	daos_fail_value_set(0);
	rc2 = daos_obj_close(oh, NULL);
	assert_rc_equal(rc2, 0);
	if (rc == 0 && iod.iod_size != 0) {
		*got           = buf[0];
		rpp_fetch_size = iod.iod_size;
	}
	return rc;
}

/* Whether dkey \a dkey_c of \a oid is there on shard \a shard. */
static bool
rpp_dkey_exists(daos_handle_t coh, daos_obj_id_t oid, char dkey_c, int shard)
{
	char got;
	int  rc;

	rc = rpp_fetch(coh, oid, dkey_c, 'z', shard, DAOS_COND_DKEY_FETCH, &got);
	assert_true(rc == 0 || rc == -DER_NONEXIST);
	return rc == 0;
}

static void
rpp_fail_loc_set_val(test_arg_t *arg, d_rank_t rank, uint64_t fail_loc, uint64_t fail_value)
{
	int rc;

	rc = daos_debug_set_params(arg->group, rank, DMG_KEY_FAIL_LOC, fail_loc, fail_value, NULL);
	assert_rc_equal(rc, 0);
}

static void
rpp_fail_loc_set(test_arg_t *arg, d_rank_t rank, uint64_t fail_loc)
{
	rpp_fail_loc_set_val(arg, rank, fail_loc, 0);
}

#define RPP_GRP_NR 4

/* A fetch which asks whether dkey \a dkey_c of \a oid is there on shard \a shard. */
static int
rpp_dkey_rc(daos_handle_t coh, daos_obj_id_t oid, char dkey_c, int shard)
{
	char got;

	return rpp_fetch(coh, oid, dkey_c, 'z', shard, DAOS_COND_DKEY_FETCH, &got);
}

/* The number of targets of \a rank which are in \a state; \a total is the number it has. */
static int
rpp_tgt_state_nr(test_arg_t *arg, d_rank_t rank, daos_target_state_t state, int *total)
{
	daos_pool_info_t   pinfo = {0};
	daos_target_info_t info;
	int                nr = 0;
	int                t;
	int                rc;

	rc = daos_pool_query(arg->pool.poh, NULL, &pinfo, NULL, NULL);
	assert_rc_equal(rc, 0);
	*total = pinfo.pi_ntargets / pinfo.pi_nnodes;
	for (t = 0; t < *total; t++) {
		memset(&info, 0, sizeof(info));
		rc = daos_pool_query_target(arg->pool.poh, t, rank, &info, NULL);
		assert_rc_equal(rc, 0);
		if (info.ta_state == state)
			nr++;
	}
	return nr;
}

/* Wait until every target of \a rank is in \a state; false after \a secs seconds. */
static bool
rpp_wait_tgt_state(test_arg_t *arg, d_rank_t rank, daos_target_state_t state, int secs)
{
	int total;
	int i;

	for (i = 0; i < secs; i++) {
		if (rpp_tgt_state_nr(arg, rank, state, &total) == total)
			return true;
		sleep(1);
	}
	return false;
}

/* The version of the pool map. */
static uint32_t
rpp_map_ver(test_arg_t *arg)
{
	daos_pool_info_t pinfo = {0};
	int              rc;

	rc = daos_pool_query(arg->pool.poh, NULL, &pinfo, NULL, NULL);
	assert_rc_equal(rc, 0);
	return pinfo.pi_map_ver;
}

/*
 * The rebuild which was started above pool map version \a ver ended: it is done, without an
 * error, for a pool map version above \a ver, and every target of rank 1 is in \a state.
 * The waits are a back-off, this is what is asserted.
 */
static void
rpp_rebuild_done(test_arg_t *arg, const char *what, uint32_t ver, daos_target_state_t state)
{
	daos_pool_info_t pinfo = {0};
	int              total;
	int              nr;
	int              i;
	int              rc;

	sleep(5);
	test_rebuild_wait(&arg, 1);
	/* The cleanup of that rebuild. */
	sleep(25);
	test_rebuild_wait(&arg, 1);

	for (i = 0; i < 60; i++) {
		pinfo.pi_bits = DPI_REBUILD_STATUS;
		rc            = daos_pool_query(arg->pool.poh, NULL, &pinfo, NULL, NULL);
		assert_rc_equal(rc, 0);
		nr = rpp_tgt_state_nr(arg, 1, state, &total);
		if (pinfo.pi_rebuild_st.rs_state == DRS_COMPLETED && nr == total)
			break;
		sleep(1);
	}
	print_message("%s: rebuild of version %u (started above %u): state %d, error %d; %d of "
		      "%d targets of rank 1 in state %d\n",
		      what, pinfo.pi_rebuild_st.rs_version, ver, pinfo.pi_rebuild_st.rs_state,
		      pinfo.pi_rebuild_st.rs_errno, nr, total, state);
	if (pinfo.pi_rebuild_st.rs_state != DRS_COMPLETED)
		fail_msg("%s: the rebuild is not done", what);
	if (pinfo.pi_rebuild_st.rs_errno != 0)
		fail_msg("%s: the rebuild failed: %d", what, pinfo.pi_rebuild_st.rs_errno);
	if (pinfo.pi_rebuild_st.rs_version <= ver)
		fail_msg("%s: the rebuild which is done is of version %u, not above %u", what,
			 pinfo.pi_rebuild_st.rs_version, ver);
	if (nr != total)
		fail_msg("%s: %d of %d targets of rank 1 are in state %d", what, nr, total, state);
}

/*
 * What a dkey of an affected group must be after the migration, on each shard of its group
 * (\a base is the first shard of the group, \a r1 the one which was on rank 1 when the
 * object was selected, the shard which is migrated to):
 * - akey a, which was punched, is not there, on any shard;
 * - with \a has_b: akey b, which was never punched, has its value on every shard;
 * - without: the dkey has no akey left. It is there on the shards which were not migrated
 *   to: this punch does not infer the punch of the parent. Whether the shard which was
 *   migrated to has it is not guaranteed (a migration does not carry a dkey without akeys):
 *   that is counted in \a on_r1, not asserted.
 */
static void
rpp_dkey_check(daos_handle_t coh, const char *what, daos_obj_id_t oid, char dkey_c, int base,
	       int r1, bool has_b, int *on_r1)
{
	char got;
	int  s;
	int  rc;

	for (s = 0; s < 3; s++) {
		rc = rpp_fetch(coh, oid, dkey_c, 'a', base + s, 0, &got);
		if (rc != 0 || got != 0)
			fail_msg("%s: " DF_OID " dkey %c: akey a, which was punched, is read from "
				 "shard %d: rc %d, value %d",
				 what, DP_OID(oid), dkey_c, base + s, rc, got);
		if (has_b) {
			rc = rpp_fetch(coh, oid, dkey_c, 'b', base + s, 0, &got);
			if (rc != 0 || got != '2')
				fail_msg("%s: " DF_OID " dkey %c: akey b, which was never punched, "
					 "is not read from shard %d: rc %d, value %d",
					 what, DP_OID(oid), dkey_c, base + s, rc, got);
			continue;
		}
		if (s == r1) {
			if (on_r1 != NULL && rpp_dkey_exists(coh, oid, dkey_c, base + s))
				(*on_r1)++;
			continue;
		}
		if (!rpp_dkey_exists(coh, oid, dkey_c, base + s))
			fail_msg("%s: " DF_OID " dkey %c, without akeys, is punched on shard %d, "
				 "which was not migrated to",
				 what, DP_OID(oid), dkey_c, base + s);
	}
}

/* A dkey of a healthy group whose only akey was punched is punched, on every shard. */
static void
rpp_dkey_gone(daos_handle_t coh, const char *what, daos_obj_id_t oid, char dkey_c, int base)
{
	int s;

	for (s = 0; s < 3; s++)
		if (rpp_dkey_exists(coh, oid, dkey_c, base + s))
			fail_msg("%s: " DF_OID " dkey %c of a healthy group is not punched on "
				 "shard %d",
				 what, DP_OID(oid), dkey_c, base + s);
}

/* The objects and keys of one phase of rebuild_punch_while_migrated(). */
struct rpp_phase {
	const char *name;
	/* of the single-group objects: dkey with akeys a and b, dkey with akey a only */
	char        d;
	char        e;
	/* of the multi-group object: as d and e, in a group with a shard on rank 1 */
	char        x1;
	char        x2;
	int         xg1;
	int         xg2;
	/* of the multi-group object: with akey a only, in a group without a shard on rank 1 */
	char        y;
	int         yg;
};

struct rpp_objs {
	daos_obj_id_t oids[RPP_OBJ_NR];
	/* the shard of each which was on rank 1 when it was selected */
	int           r1[RPP_OBJ_NR];
	daos_obj_id_t moid;
	bool          on[RPP_GRP_NR];
	/* of each group of moid: the shard which was on rank 1, -1 if none */
	int           mr1[RPP_GRP_NR];
	char          next;
};

/* Write the keys of \a ph: akey a of every dkey, and akey b of the dkeys d and x1. */
static void
rpp_phase_write(test_arg_t *arg, struct rpp_objs *objs, struct rpp_phase *ph)
{
	bool x1 = false;
	bool x2 = false;
	bool y  = false;
	int  g;
	int  i;

	for (i = 0; i < RPP_OBJ_NR; i++) {
		rpp_key_op(arg->coh, objs->oids[i], ph->d, 'a', '1');
		rpp_key_op(arg->coh, objs->oids[i], ph->d, 'b', '2');
		rpp_key_op(arg->coh, objs->oids[i], ph->e, 'a', '1');
	}
	/* The group of a dkey is the one whose shards have it; another one answers an error. */
	while (!(x1 && x2 && y)) {
		char c = objs->next++;

		if (c > 'z')
			fail_msg("phase %s: no dkey found for each kind of group", ph->name);
		rpp_key_op(arg->coh, objs->moid, c, 'a', '1');
		for (g = 0; g < RPP_GRP_NR; g++)
			if (rpp_dkey_rc(arg->coh, objs->moid, c, g * 3) == 0)
				break;
		if (g == RPP_GRP_NR)
			fail_msg("phase %s: dkey %c is on no group", ph->name, c);
		if (objs->on[g] && !x1) {
			ph->x1  = c;
			ph->xg1 = g;
			x1      = true;
			rpp_key_op(arg->coh, objs->moid, c, 'b', '2');
		} else if (objs->on[g] && !x2) {
			ph->x2  = c;
			ph->xg2 = g;
			x2      = true;
		} else if (!objs->on[g] && !y) {
			ph->y  = c;
			ph->yg = g;
			y      = true;
		}
	}
}

/* Punch akey a of every dkey of \a ph. */
static void
rpp_phase_punch(test_arg_t *arg, struct rpp_objs *objs, struct rpp_phase *ph)
{
	int i;

	print_message("phase %s: punching akey a of every dkey\n", ph->name);
	for (i = 0; i < RPP_OBJ_NR; i++) {
		rpp_key_op(arg->coh, objs->oids[i], ph->d, 'a', 0);
		rpp_key_op(arg->coh, objs->oids[i], ph->e, 'a', 0);
	}
	rpp_key_op(arg->coh, objs->moid, ph->x1, 'a', 0);
	rpp_key_op(arg->coh, objs->moid, ph->x2, 'a', 0);
	rpp_key_op(arg->coh, objs->moid, ph->y, 'a', 0);
}

/*
 * After the migration, for each object and each shard, see rpp_dkey_check(): on the
 * single-group objects dkey d (akeys a and b) and dkey e (akey a only), on the multi-group
 * object x1 and x2, which are as d and e, and y, of a healthy group, which is punched.
 */
static void
rpp_phase_verify(test_arg_t *arg, struct rpp_objs *objs, struct rpp_phase *ph)
{
	int on_r1 = 0;
	int i;

	for (i = 0; i < RPP_OBJ_NR; i++) {
		rpp_dkey_check(arg->coh, ph->name, objs->oids[i], ph->d, 0, objs->r1[i], true,
			       NULL);
		rpp_dkey_check(arg->coh, ph->name, objs->oids[i], ph->e, 0, objs->r1[i], false,
			       &on_r1);
	}
	rpp_dkey_check(arg->coh, ph->name, objs->moid, ph->x1, ph->xg1 * 3, objs->mr1[ph->xg1],
		       true, NULL);
	rpp_dkey_check(arg->coh, ph->name, objs->moid, ph->x2, ph->xg2 * 3, objs->mr1[ph->xg2],
		       false, &on_r1);
	rpp_dkey_gone(arg->coh, ph->name, objs->moid, ph->y, ph->yg * 3);
	print_message("phase %s: every shard checked; the dkey without akeys is there on %d of "
		      "the %d shards which were migrated to (not asserted)\n",
		      ph->name, on_r1, RPP_OBJ_NR + 1);
}

/* Select RP_3G1 objects with a shard on rank 1, and an RP_3G4 one with and without. */
static void
rpp_objs_select(test_arg_t *arg, struct rpp_objs *objs)
{
	struct daos_obj_layout *layout;
	daos_obj_id_t           oid;
	bool                    multi = false;
	int                     nr    = 0;
	int                     tried;
	int                     g;
	int                     s;
	int                     rc;

	objs->next = 'A';
	for (tried = 0; tried < 100000 && (nr < RPP_OBJ_NR || !multi); tried++) {
		int mr1[RPP_GRP_NR];
		int nr_on = 0;

		oid = daos_test_oid_gen(arg->coh, nr < RPP_OBJ_NR ? OC_RP_3G1 : OC_RP_3G4, 0, 0,
					arg->myrank);
		rc  = daos_obj_layout_get(arg->coh, oid, &layout);
		assert_rc_equal(rc, 0);
		for (g = 0; g < layout->ol_nr && g < RPP_GRP_NR; g++) {
			mr1[g] = -1;
			for (s = 0; s < 3; s++)
				if (layout->ol_shards[g]->os_shard_loc[s].sd_rank == 1)
					mr1[g] = s;
			nr_on += mr1[g] >= 0;
		}
		g = layout->ol_nr;
		daos_obj_layout_free(layout);
		if (nr < RPP_OBJ_NR) {
			if (nr_on > 0) {
				objs->r1[nr]     = mr1[0];
				objs->oids[nr++] = oid;
			}
		} else if (g == RPP_GRP_NR && nr_on > 0 && nr_on < RPP_GRP_NR) {
			objs->moid = oid;
			for (g = 0; g < RPP_GRP_NR; g++) {
				objs->mr1[g] = mr1[g];
				objs->on[g]  = mr1[g] >= 0;
			}
			multi = true;
		}
	}
	assert_true(nr == RPP_OBJ_NR && multi);
}

/* The fail_loc of the engines is global: nothing of a test which failed is left set. */
static int
rebuild_punch_teardown(void **state)
{
	test_arg_t *arg = *state;

	if (arg->myrank == 0)
		daos_debug_set_params(arg->group, -1, DMG_KEY_FAIL_LOC, 0, 0, NULL);
	return test_teardown(state);
}

/* The updates of the transaction: more than 2 * RPP_OBJ_NR, and too large for the request. */
#define RPP_TX_UPD_NR  24
#define RPP_TX_UPD_LEN 1500

/* The objects of the transaction of rebuild_punch_while_migrated(). */
struct rpp_tx {
	/* with a shard on rank 1, and which one it is */
	daos_obj_id_t oids[RPP_OBJ_NR];
	int           r1[RPP_OBJ_NR];
	/* without a shard on rank 1 */
	daos_obj_id_t free_oids[RPP_OBJ_NR];
};

static void
rpp_tx_select(test_arg_t *arg, struct rpp_tx *tx)
{
	struct daos_obj_layout *layout;
	daos_obj_id_t           oid;
	int                     nr      = 0;
	int                     free_nr = 0;
	int                     tried   = 0;
	int                     s;
	int                     rc;

	while ((nr < RPP_OBJ_NR || free_nr < RPP_OBJ_NR) && tried < 100000) {
		int on_rank = -1;

		tried++;
		oid = daos_test_oid_gen(arg->coh, OC_RP_3G1, 0, 0, arg->myrank);
		rc  = daos_obj_layout_get(arg->coh, oid, &layout);
		assert_rc_equal(rc, 0);
		for (s = 0; s < 3; s++)
			if (layout->ol_shards[0]->os_shard_loc[s].sd_rank == 1)
				on_rank = s;
		daos_obj_layout_free(layout);
		if (on_rank >= 0 && nr < RPP_OBJ_NR) {
			tx->r1[nr]     = on_rank;
			tx->oids[nr++] = oid;
		} else if (on_rank < 0 && free_nr < RPP_OBJ_NR) {
			tx->free_oids[free_nr++] = oid;
		}
	}
	assert_true(nr == RPP_OBJ_NR && free_nr == RPP_OBJ_NR);
}

/*
 * One transaction: updates of an object without a shard on rank 1 which make the
 * sub-requests too large for the request, so that they are sent by bulk, the punch of akey a of
 * dkey d (which has b as well) and of dkey e (which has only a) of the objects with a shard on rank
 * 1, and of dkey e of those without.
 */
static void
rpp_tx_punch(test_arg_t *arg, struct rpp_tx *tx)
{
	daos_handle_t th;
	bool          committed = false;
	int           restarts  = 0;
	int           i;
	int           s;
	int           rc;

	rc = daos_tx_open(arg->coh, &th, 0, NULL);
	assert_rc_equal(rc, 0);
	while (!committed) {
		/*
		 * The target with the most sub-requests leads the transaction. A target of
		 * rank 1 has at most the two punches of each object with a shard on rank 1:
		 * with more updates than that on an object without one, rank 1 is a
		 * participant, which is what asks for the retry.
		 */
		for (s = 0; s < RPP_TX_UPD_NR; s++)
			rpp_key_op_th(arg->coh, tx->free_oids[0], 'y', 'a' + s, 'x', RPP_TX_UPD_LEN,
				      th);
		for (i = 0; i < RPP_OBJ_NR; i++) {
			rpp_key_op_th(arg->coh, tx->oids[i], 'd', 'a', 0, 1, th);
			rpp_key_op_th(arg->coh, tx->oids[i], 'e', 'a', 0, 1, th);
			rpp_key_op_th(arg->coh, tx->free_oids[i], 'e', 'a', 0, 1, th);
		}
		rc = daos_tx_commit(th, NULL);
		if (rc == 0) {
			committed = true;
		} else {
			assert_rc_equal(rc, -DER_TX_RESTART);
			if (++restarts > 10)
				fail_msg("the transaction is restarted again and again");
			rc = daos_tx_restart(th, NULL);
			assert_rc_equal(rc, 0);
		}
	}
	rc = daos_tx_close(th, NULL);
	assert_rc_equal(rc, 0);
	print_message("the transaction is committed, restarted by the client %d times\n", restarts);
}

static void
rpp_tx_verify(test_arg_t *arg, struct rpp_tx *tx)
{
	int  on_r1 = 0;
	char got;
	int  i;
	int  s;
	int  rc;

	for (i = 0; i < RPP_OBJ_NR; i++) {
		rpp_dkey_check(arg->coh, "bulk", tx->oids[i], 'd', 0, tx->r1[i], true, NULL);
		rpp_dkey_check(arg->coh, "bulk", tx->oids[i], 'e', 0, tx->r1[i], false, &on_r1);
		rpp_dkey_gone(arg->coh, "bulk", tx->free_oids[i], 'e', 0);
	}
	/* The updates of the same transaction, on every shard. */
	for (s = 0; s < 3; s++) {
		for (i = 0; i < RPP_TX_UPD_NR; i++) {
			rc = rpp_fetch(arg->coh, tx->free_oids[0], 'y', 'a' + i, s, 0, &got);
			if (rc != 0 || got != 'x' || rpp_fetch_size != RPP_TX_UPD_LEN)
				fail_msg("akey %c of dkey y, written by the transaction, is not "
					 "read from shard %d: rc %d, value %d, size %zu",
					 'a' + i, s, rc, got, (size_t)rpp_fetch_size);
		}
	}
	print_message("transaction: every shard checked; the dkey without akeys is there on %d "
		      "of the %d shards which were migrated to (not asserted)\n",
		      on_r1, RPP_OBJ_NR);
}

/*
 * A client akey punch while a shard of the redundancy group does not have all its data yet.
 *
 * A shard which punches a parent key from what it has punches a dkey whose other akeys it
 * was not sent yet, at the epoch of the punch, and the migration then writes those akeys
 * below that punch: they are lost on that shard. The leader of each punch decides that no
 * shard of such a group infers the punch of the parent.
 *
 * One exclusion and reintegration of rank 1 has both situations, and each is a phase with
 * keys of its own: the spare shards are rebuilt after the exclusion, and the shards of rank
 * 1 are reintegrated afterwards. In each phase the migration is held, the only akey but one
 * (a, not b) of a dkey is punched, and so is the only akey of other dkeys; then the
 * migration goes on. On RP_3 objects with a shard on rank 1, and on an RP_3G4 object which
 * has groups with and without a shard on rank 1: the dkey of a healthy group is punched as
 * it always was.
 *
 * While rank 1 is reintegrated there is also one transaction with akey punches whose
 * sub-requests are sent by bulk, see rpp_tx_punch(). The other engines read the
 * sub-requests from the bulk: they must get what the leader decided for each punch, not
 * what the client sent, also when rank 1 answers the first request with -DER_AGAIN before it
 * executes anything and the leader tries again in the same RPC.
 */
static void
rebuild_punch_while_migrated(void **state)
{
	test_arg_t      *arg   = *state;
	struct rpp_objs  objs  = {0};
	struct rpp_tx    tx    = {0};
	struct rpp_phase spare = {.name = "spare rebuilt", .d = 'd', .e = 'e'};
	struct rpp_phase reint = {.name = "reintegrated", .d = 'f', .e = 'g'};
	uint32_t         ver;
	int              i;
	int              rc;

	FAULT_INJECTION_REQUIRED();
	test_runnable_or_skip(arg, 6);
	/* The pool map and the engine fail_loc are global: one client drives them. */
	if (arg->myrank != 0)
		return;

	rpp_objs_select(arg, &objs);
	rpp_tx_select(arg, &tx);
	for (i = 0; i < RPP_OBJ_NR; i++) {
		rpp_key_op(arg->coh, tx.oids[i], 'd', 'a', '1');
		rpp_key_op(arg->coh, tx.oids[i], 'e', 'a', '1');
		rpp_key_op(arg->coh, tx.free_oids[i], 'e', 'a', '1');
	}

	/* The spare shards of the exclusion. */
	rpp_phase_write(arg, &objs, &spare);
	rpp_fail_loc_set(arg, -1, DAOS_REBUILD_TGT_REBUILD_HANG | DAOS_FAIL_ALWAYS);
	print_message("phase %s: excluding rank 1, the migration is held\n", spare.name);
	ver = rpp_map_ver(arg);
	rc  = ctl_pool_exclude(arg->dmg_config, arg->pool.pool_uuid, arg->group, 1, -1);
	assert_rc_equal(rc, 0);
	if (!rpp_wait_tgt_state(arg, 1, DAOS_TS_DOWN, 60))
		fail_msg("phase %s: rank 1 is not DOWN", spare.name);
	/* The scan, which hands the objects to the migration. */
	sleep(20);
	rpp_phase_punch(arg, &objs, &spare);
	if (!rpp_wait_tgt_state(arg, 1, DAOS_TS_DOWN, 1))
		fail_msg("phase %s: the rebuild did not wait for the punches", spare.name);
	rpp_fail_loc_set(arg, -1, 0);
	rpp_rebuild_done(arg, spare.name, ver, DAOS_TS_DOWN_OUT);
	rpp_phase_verify(arg, &objs, &spare);

	/* The shards of rank 1, which is reintegrated. Written while it is excluded. */
	rpp_phase_write(arg, &objs, &reint);
	for (i = 0; i < RPP_OBJ_NR; i++)
		rpp_key_op(arg->coh, tx.oids[i], 'd', 'b', '2');
	/*
	 * Rank 1 holds its migration and asks once for a request of a transaction to be tried
	 * again; what it gets then must be that request, with what the leader decided in
	 * every akey punch, or it fails the commit: see DAOS_OBJ_CPD_AGAIN_HELD. The punches
	 * which are no transaction are not concerned.
	 */
	rpp_fail_loc_set_val(arg, 1, DAOS_OBJ_CPD_AGAIN_HELD | DAOS_FAIL_ALWAYS, 1);
	print_message("phase %s: reintegrating rank 1, the migration to it is held\n", reint.name);
	ver = rpp_map_ver(arg);
	rc  = ctl_pool_reintegrate(arg->dmg_config, arg->pool.pool_uuid, arg->group, 1, -1);
	assert_rc_equal(rc, 0);
	if (!rpp_wait_tgt_state(arg, 1, DAOS_TS_UP, 60))
		fail_msg("phase %s: rank 1 is not UP", reint.name);
	sleep(20);
	rpp_phase_punch(arg, &objs, &reint);
	rpp_tx_punch(arg, &tx);
	if (!rpp_wait_tgt_state(arg, 1, DAOS_TS_UP, 1))
		fail_msg("phase %s: the rebuild did not wait for the punches", reint.name);
	rpp_fail_loc_set(arg, -1, 0);
	rpp_rebuild_done(arg, reint.name, ver, DAOS_TS_UP_IN);
	rpp_phase_verify(arg, &objs, &reint);
	rpp_tx_verify(arg, &tx);
	/* What the first phase left is as it was. */
	rpp_phase_verify(arg, &objs, &spare);
}

/** create a new pool/container for each test */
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
    {"REBUILD30: akey punch while a shard is rebuilt or reintegrated", rebuild_punch_while_migrated,
     rebuild_sub_rf1_setup, rebuild_punch_teardown},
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
