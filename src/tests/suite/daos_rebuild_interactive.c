/**
 * (C) Copyright 2025-2026 Hewlett Packard Enterprise Development LP
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
/**
 * This file is for interactive rebuild stop|start testing based on pool exclude, drain, extend,
 * and reintegrate.
 *
 * tests/suite/daos_rebuild_interactive.c
 *
 */
#define D_LOGFAC DD_FAC(tests)

#include "daos_test.h"
#include "daos_iotest.h"
#include "dfs_test.h"
#include <daos/tests_lib.h>
#include <daos/pool.h>
#include <daos/mgmt.h>
#include <daos/container.h>

#define DEFAULT_FAIL_TGT 0
#define DRAIN_KEY_NR     50
#define KEY_NR           10
#define OBJ_NR           10
#define DATA_SIZE        (1048576 * 2 + 512)

static void
reintegrate_with_inflight_io(test_arg_t *arg, daos_obj_id_t *oid, d_rank_t rank, int tgt)
{
	daos_obj_id_t inflight_oid;

	if (oid != NULL) {
		inflight_oid = *oid;
	} else {
		inflight_oid =
		    daos_test_oid_gen(arg->coh, DAOS_OC_R3S_SPEC_RANK, 0, 0, arg->myrank);
		inflight_oid = dts_oid_set_rank(inflight_oid, rank);
	}

	arg->rebuild_cb     = reintegrate_inflight_io;
	arg->rebuild_cb_arg = &inflight_oid;

	/* To make sure the IO will be done before reintegration is done */
	if (arg->myrank == 0)
		daos_debug_set_params(arg->group, -1, DMG_KEY_FAIL_LOC,
				      DAOS_REBUILD_TGT_REBUILD_HANG, 0, NULL);
	reintegrate_single_pool_target(arg, rank, tgt);
	arg->rebuild_cb     = NULL;
	arg->rebuild_cb_arg = NULL;

	if (oid == NULL) {
		int rc;

		rc = daos_obj_verify(arg->coh, inflight_oid, DAOS_EPOCH_MAX);
		assert_rc_equal(rc, 0);
	}
}

#define SNAP_CNT 5
static void
int_rebuild_snap_update_recs(void **state)
{
	test_arg_t   *arg = *state;
	daos_obj_id_t oid;
	struct ioreq  req;
	daos_recx_t   recx;
	int           tgt                    = DEFAULT_FAIL_TGT;
	char          string[100 * SNAP_CNT] = {0};
	daos_epoch_t  snap_epoch[SNAP_CNT];
	int           i;
	int           rc;

	test_runnable_or_skip(arg, 4);

	T_BEGIN();
	oid = daos_test_oid_gen(arg->coh, arg->obj_class, 0, 0, arg->myrank);
	oid = dts_oid_set_rank(oid, ranks_to_kill[0]);
	oid = dts_oid_set_tgt(oid, tgt);
	ioreq_init(&req, arg->coh, oid, DAOS_IOD_ARRAY, arg);
	for (i = 0; i < SNAP_CNT; i++)
		sprintf(string + strlen(string), "old-snap%d", i);

	recx.rx_idx = 0;
	recx.rx_nr  = strlen(string);
	insert_recxs("d_key", "a_key", 1, DAOS_TX_NONE, &recx, 1, string, strlen(string) + 1, &req);

	for (i = 0; i < SNAP_CNT; i++) {
		char data[100] = {0};

		/* Update string for each snapshot */
		daos_cont_create_snap(arg->coh, &snap_epoch[i], NULL, NULL);
		sprintf(data, "new-snap%d", i);
		recx.rx_idx = i * strlen(data);
		recx.rx_nr  = strlen(data);
		insert_recxs("d_key", "a_key", 1, DAOS_TX_NONE, &recx, 1, data, strlen(data) + 1,
			     &req);
	}
	ioreq_fini(&req);

	/* insert rebuild stop|start into the exclude rebuild execution */
	arg->rebuild_cb          = rebuild_stop_with_dmg;
	arg->rebuild_post_cb     = rebuild_resume_wait;
	rebuild_single_pool_target(arg, ranks_to_kill[0], tgt, false);
	arg->rebuild_cb      = NULL;
	arg->rebuild_post_cb = NULL;

	for (i = 0; i < SNAP_CNT; i++) {
		rc = daos_obj_verify(arg->coh, oid, snap_epoch[i]);
		assert_rc_equal(rc, 0);
	}
	rc = daos_obj_verify(arg->coh, oid, DAOS_EPOCH_MAX);
	assert_rc_equal(rc, 0);

	arg->interactive_rebuild = 0;
	reintegrate_with_inflight_io(arg, &oid, ranks_to_kill[0], tgt);
	for (i = 0; i < SNAP_CNT; i++) {
		rc = daos_obj_verify(arg->coh, oid, snap_epoch[i]);
		assert_rc_equal(rc, 0);
	}
	rc = daos_obj_verify(arg->coh, oid, DAOS_EPOCH_MAX);
	assert_rc_equal(rc, 0);
	T_END();
}

static void
int_rebuild_snap_punch_recs(void **state)
{
	test_arg_t   *arg = *state;
	daos_obj_id_t oid;
	struct ioreq  req;
	daos_recx_t   recx;
	int           tgt = DEFAULT_FAIL_TGT;
	char          string[200];
	daos_epoch_t  snap_epoch[SNAP_CNT];
	int           i;
	int           rc;

	test_runnable_or_skip(arg, 4);

	T_BEGIN();
	oid = daos_test_oid_gen(arg->coh, arg->obj_class, 0, 0, arg->myrank);
	oid = dts_oid_set_rank(oid, ranks_to_kill[0]);
	oid = dts_oid_set_tgt(oid, tgt);
	ioreq_init(&req, arg->coh, oid, DAOS_IOD_ARRAY, arg);
	for (i = 0; i < SNAP_CNT; i++)
		sprintf(string + strlen(string), "old-snap%d", i);

	recx.rx_idx = 0;
	recx.rx_nr  = strlen(string);
	insert_recxs("d_key", "a_key", 1, DAOS_TX_NONE, &recx, 1, string, strlen(string) + 1, &req);

	for (i = 0; i < SNAP_CNT; i++) {
		/* punch string */
		daos_cont_create_snap(arg->coh, &snap_epoch[i], NULL, NULL);
		recx.rx_idx = i * 9; /* strlen("old-snap%d") */
		recx.rx_nr  = 9;
		punch_recxs("d_key", "a_key", &recx, 1, DAOS_TX_NONE, &req);
	}
	ioreq_fini(&req);

	rebuild_single_pool_target(arg, ranks_to_kill[0], tgt, false);

	for (i = 0; i < SNAP_CNT; i++) {
		rc = daos_obj_verify(arg->coh, oid, snap_epoch[i]);
		assert_rc_equal(rc, 0);
	}
	rc = daos_obj_verify(arg->coh, oid, DAOS_EPOCH_MAX);
	assert_rc_equal(rc, 0);

	/* insert rebuild stop|start into the reintegrate rebuild execution */
	arg->interactive_rebuild = 1;
	reintegrate_with_inflight_io(arg, &oid, ranks_to_kill[0], tgt);
	for (i = 0; i < SNAP_CNT; i++) {
		rc = daos_obj_verify(arg->coh, oid, snap_epoch[i]);
		assert_rc_equal(rc, 0);
	}
	rc = daos_obj_verify(arg->coh, oid, DAOS_EPOCH_MAX);
	assert_rc_equal(rc, 0);
	T_END();
}

static int
rebuild_wait_error_reset_fail_cb(void *data)
{
	test_arg_t *arg = data;
	int         rc;

	print_message("wait until rebuild starts erroring\n");
	test_rebuild_wait_to_error(&arg, 1);
	print_message("rebuild version %u erroring, check rs_errno=%d (expecting -DER_IO=%d)\n",
		      arg->pool.pool_info.pi_rebuild_st.rs_version,
		      arg->pool.pool_info.pi_rebuild_st.rs_errno, -DER_IO);
	assert_int_equal(arg->pool.pool_info.pi_rebuild_st.rs_errno, -DER_IO);

	print_message("clearing fault injection on all engines\n");
	daos_debug_set_params(arg->group, -1, DMG_KEY_FAIL_LOC, 0, 0, NULL);
	daos_debug_set_params(arg->group, -1, DMG_KEY_FAIL_VALUE, 0, 0, NULL);
	daos_debug_set_params(arg->group, -1, DMG_KEY_FAIL_NUM, 0, 0, NULL);

	print_message("wait until Fail_reclaim starts\n");
	test_rebuild_wait_to_start_lower(&arg, 1);

	print_message(
	    "send rebuild stop --force request during first/only Fail_reclaim operation\n");
	rc = rebuild_force_stop_with_dmg(data);
	assert_rc_equal(rc, 0);

	/* Wait for stop, verify rs_state/rs_errno happens in rebuild_post_cb rebuild_resume_wait()
	 */

	return rc;
}

static void
int_rebuild_many_objects_with_failure(void **state)
{
	test_arg_t    *arg = *state;
	daos_obj_id_t *oids;
	const int      NUM_OBJS = 500;
	int            rc;
	int            i;

	FAULT_INJECTION_REQUIRED();

	test_runnable_or_skip(arg, 6);

	T_BEGIN();
	D_ALLOC_ARRAY(oids, NUM_OBJS);
	for (i = 0; i < NUM_OBJS; i++) {
		char         buffer[256];
		daos_recx_t  recx;
		struct ioreq req;

		oids[i] = daos_test_oid_gen(arg->coh, OC_RP_3G1, 0, 0, arg->myrank);
		ioreq_init(&req, arg->coh, oids[i], DAOS_IOD_ARRAY, arg);
		memset(buffer, 'a', 256);
		recx.rx_idx = 0;
		recx.rx_nr  = 256;
		insert_recxs("d_key", "a_key", 1, DAOS_TX_NONE, &recx, 1, buffer, 256, &req);

		ioreq_fini(&req);
	}

	/* Inject faults on engines. Special handling for interactive_rebuild case */
	if (arg->myrank == 0) {
		print_message("inject fault DAOS_REBUILD_OBJ_FAIL on all engines\n");
		daos_debug_set_params(arg->group, -1, DMG_KEY_FAIL_LOC,
				      DAOS_REBUILD_OBJ_FAIL | DAOS_FAIL_ALWAYS, 0, NULL);
		daos_debug_set_params(arg->group, -1, DMG_KEY_FAIL_VALUE, 3, 0, NULL);
	}

	/* For interactive rebuild, we need:
	 * 1. trigger rebuild (which will fail), wait until op:Fail_reclaim begins.
	 * 2. During op:Fail_reclaim, issue dmg system stop (test that stop does not interrupt
	 *    reclaim, but takes effect by deferring the rebuild retry rather than running it -
	 *    the retry is re-queued with delay=-1 and only runs if a later same-pool rebuild
	 *    merges it).
	 */
	arg->rebuild_cb      = rebuild_wait_error_reset_fail_cb;
	arg->rebuild_post_cb = rebuild_resume_wait;
	rebuild_single_pool_target(arg, 3, -1, false);

	for (i = 0; i < NUM_OBJS; i++) {
		rc = daos_obj_verify(arg->coh, oids[i], DAOS_EPOCH_MAX);
		assert_rc_equal(rc, 0);
	}
	D_FREE(oids);
	T_END();
}

static int
cont_open_and_inflight_io(void *data)
{
	test_arg_t *arg = data;
	int         rc;

	assert_int_equal(arg->setup_state, SETUP_CONT_CREATE);
	rc = test_setup_next_step((void **)&arg, NULL, NULL, NULL);
	assert_success(rc);
	assert_int_equal(arg->setup_state, SETUP_CONT_CONNECT);

	return reintegrate_inflight_io(data);
}

static void
int_cont_open_in_drain(void **state)
{
	test_arg_t   *arg = *state;
	daos_obj_id_t oid;
	struct ioreq  req;
	int           tgt = DEFAULT_FAIL_TGT;
	int           i;

	FAULT_INJECTION_REQUIRED();

	test_runnable_or_skip(arg, 4);

	T_BEGIN();
	oid = daos_test_oid_gen(arg->coh, DAOS_OC_R1S_SPEC_RANK, 0, 0, arg->myrank);
	oid = dts_oid_set_rank(oid, ranks_to_kill[0]);
	oid = dts_oid_set_tgt(oid, tgt);
	ioreq_init(&req, arg->coh, oid, DAOS_IOD_ARRAY, arg);

	/** Insert records */
	print_message("Insert %d kv record in object " DF_OID "\n", DRAIN_KEY_NR, DP_OID(oid));
	for (i = 0; i < DRAIN_KEY_NR; i++) {
		char key[32] = {0};

		sprintf(key, "dkey_0_%d", i);
		insert_single(key, "a_key", 0, "data", strlen("data") + 1, DAOS_TX_NONE, &req);
	}
	ioreq_fini(&req);

	test_teardown_cont_hdl(arg);
	arg->interactive_rebuild = 1;
	arg->rebuild_cb          = cont_open_and_inflight_io;
	arg->rebuild_cb_arg      = &oid;
	drain_single_pool_target(arg, ranks_to_kill[0], tgt, false);

	ioreq_init(&req, arg->coh, oid, DAOS_IOD_ARRAY, arg);
	for (i = 0; i < DRAIN_KEY_NR; i++) {
		char key[32] = {0};
		char buf[16] = {0};

		sprintf(key, "dkey_0_%d", i);
		/** Lookup */
		memset(buf, 0, 10);
		lookup_single(key, "a_key", 0, buf, 10, DAOS_TX_NONE, &req);
		assert_int_equal(req.iod[0].iod_size, strlen("data") + 1);

		/** Verify data consistency */
		assert_string_equal(buf, "data");
	}

	reintegrate_inflight_io_verify(arg);
	ioreq_fini(&req);
	T_END();
}

static void
int_drain_fail_and_retry_objects(void **state)
{
	test_arg_t   *arg = *state;
	daos_obj_id_t oids[OBJ_NR];
	int           i;

	FAULT_INJECTION_REQUIRED();

	test_runnable_or_skip(arg, 4);

	T_BEGIN();
	for (i = 0; i < OBJ_NR; i++) {
		oids[i] = daos_test_oid_gen(arg->coh, DAOS_OC_R1S_SPEC_RANK, 0, 0, arg->myrank);
		oids[i] = dts_oid_set_rank(oids[i], ranks_to_kill[0]);
		oids[i] = dts_oid_set_tgt(oids[i], DEFAULT_FAIL_TGT);
	}

	rebuild_io(arg, oids, OBJ_NR);
	daos_debug_set_params(arg->group, -1, DMG_KEY_FAIL_LOC,
			      DAOS_REBUILD_OBJ_FAIL | DAOS_FAIL_ALWAYS, 0, NULL);

	arg->no_rebuild = 1;
	drain_single_pool_rank(arg, ranks_to_kill[0], false);
	arg->no_rebuild = 0;
	print_message("wait drain to fail and exit\n");
	/* NB: could be better to wait (in drain_single_pool_rank or test_rebuild_wait), but that
	 *  requires new logic in rebuild_task_complete_schedule() to update state after
	 * Fail_reclaim
	 */
	print_message("wait for drain reubild to get -DER_IO\n");
	test_rebuild_wait_to_error(&arg, 1);
	print_message("wait for op:Fail_reclaim to start\n");
	test_rebuild_wait_to_start_lower(&arg, 1);

	print_message("clear fault injection on all engines and wait for retry rebuild\n");
	daos_debug_set_params(arg->group, -1, DMG_KEY_FAIL_LOC, 0, 0, NULL);
	test_rebuild_wait_to_start_next(&arg, 1);
	print_message("drain rebuild retry started, version=%u\n",
		      arg->pool.pool_info.pi_rebuild_st.rs_version);
	rebuild_io_validate(arg, oids, OBJ_NR);

	arg->interactive_rebuild = 1;
	arg->rebuild_cb          = reintegrate_inflight_io;
	arg->rebuild_cb_arg      = &oids[OBJ_NR - 1];
	print_message("inflight IO during drain (that will be stopped/restarted)\n");
	drain_single_pool_rank(arg, ranks_to_kill[0], false);
	print_message("final data verification\n");
	rebuild_io_validate(arg, oids, OBJ_NR);
	reintegrate_inflight_io_verify(arg);
	T_END();
}

/* FIXME: rename a few things - most of this code is performing drain + kill/exclude, NOT extend */

static int
int_extend_drain_cb_internal(void *arg)
{
	test_arg_t                 *test_arg = arg;
	struct extend_drain_cb_arg *cb_arg   = test_arg->rebuild_cb_arg;
	dfs_t                      *dfs_mt   = cb_arg->dfs_mt;
	daos_obj_id_t              *oids     = cb_arg->oids;
	dfs_obj_t                  *dir      = cb_arg->dir;
	uint32_t                    objclass = cb_arg->objclass;
	struct dirent               ents[10];
	int                         opc           = cb_arg->opc;
	int                         total_entries = 0;
	uint32_t                    num_ents      = 10;
	daos_anchor_t               anchor        = {0};
	int                         rc;
	int                         i;

	if (opc != EXTEND_DRAIN_WRITELOOP) {
		print_message("sleep 5 seconds first\n");
		sleep(5);
	}

	print_message("%sstart op %d (%s)\n",
		      test_arg->interactive_rebuild ? "stop rebuild before " : "", opc,
		      extend_drain_opstrs[opc]);

	if (test_arg->interactive_rebuild) {
		rc = rebuild_stop_with_dmg(arg);
		assert_rc_equal(rc, 0);
	}

	/* Kill another rank during extend */
	switch (opc) {
	case EXTEND_DRAIN_PUNCH:
		print_message("punch objects during extend & drain%s\n",
			      test_arg->interactive_rebuild ? " during stopped rebuild" : "");
		for (i = 0; i < EXTEND_DRAIN_OBJ_NR; i++) {
			char filename[32];

			sprintf(filename, "file%d", i);
			rc = dfs_remove(dfs_mt, dir, filename, true, &oids[i]);
			assert_int_equal(rc, 0);
		}
		break;
	case EXTEND_DRAIN_STAT:
		print_message("stat objects during extend & drain%s\n",
			      test_arg->interactive_rebuild ? " during stopped rebuild" : "");
		for (i = 0; i < EXTEND_DRAIN_OBJ_NR; i++) {
			char        filename[32];
			struct stat stbuf;

			sprintf(filename, "file%d", i);
			rc = dfs_stat(dfs_mt, dir, filename, &stbuf);
			assert_int_equal(rc, 0);
		}
		break;
	case EXTEND_DRAIN_ENUMERATE:
		print_message("enumerate objects during extend & drain%s]n",
			      test_arg->interactive_rebuild ? " during stopped rebuild" : "");
		while (!daos_anchor_is_eof(&anchor)) {
			num_ents = 10;
			rc       = dfs_readdir(dfs_mt, dir, &anchor, &num_ents, ents);
			assert_int_equal(rc, 0);
			total_entries += num_ents;
		}
		assert_int_equal(total_entries, EXTEND_DRAIN_OBJ_NR);
		break;
	case EXTEND_DRAIN_FETCH:
		print_message("fetch objects during extend & drain%s\n",
			      test_arg->interactive_rebuild ? " during stopped rebuild" : "");
		extend_drain_read_check(dfs_mt, dir, objclass, EXTEND_DRAIN_OBJ_NR, WRITE_SIZE,
					'a');
		break;
	case EXTEND_DRAIN_UPDATE:
		print_message("update objects during extend & drain%s\n",
			      test_arg->interactive_rebuild ? " during stopped rebuild" : "");
		extend_drain_write(dfs_mt, dir, objclass, EXTEND_DRAIN_OBJ_NR, WRITE_SIZE, 'a',
				   NULL);
		break;
	case EXTEND_DRAIN_OVERWRITE:
		print_message("overwrite objects during extend & drain%s\n",
			      test_arg->interactive_rebuild ? " during stopped rebuild" : "");
		extend_drain_write(dfs_mt, dir, objclass, EXTEND_DRAIN_OBJ_NR, WRITE_SIZE, 'b',
				   NULL);
		break;
	case EXTEND_DRAIN_WRITELOOP:
		print_message("keepwrite objects during extend & drain%s\n",
			      test_arg->interactive_rebuild ? " during stopped rebuild" : "");
		extend_drain_write(dfs_mt, dir, objclass, 1, 512 * 1048576, 'a', NULL);
		break;
	default:
		break;
	}

	daos_debug_set_params(test_arg->group, -1, DMG_KEY_FAIL_LOC, 0, 0, NULL);

	print_message("%sdone op %d (%s)\n",
		      test_arg->interactive_rebuild ? "resume rebuild after " : "", opc,
		      extend_drain_opstrs[opc]);

	if (test_arg->interactive_rebuild)
		rebuild_resume_wait_to_start(arg);

	return 0;
}

static void
int_dfs_drain_overwrite(void **state)
{
	test_arg_t *arg = *state;

	arg->interactive_rebuild = 1;
	print_message("=== Begin EXTEND_DRAIN_OVERWRITE, oclass OC_EC_4P2GX\n");
	dfs_extend_drain_common(state, EXTEND_DRAIN_OVERWRITE, OC_EC_4P2GX,
				int_extend_drain_cb_internal);
	T_END();
}

static int
int_extend_cb_internal(void *arg)
{
	test_arg_t           *test_arg = arg;
	struct extend_cb_arg *cb_arg   = test_arg->rebuild_cb_arg;
	dfs_t                *dfs_mt   = cb_arg->dfs_mt;
	daos_obj_id_t        *oids     = cb_arg->oids;
	dfs_obj_t            *dir      = cb_arg->dir;
	struct dirent         ents[10];
	int                   opc           = cb_arg->opc;
	int                   total_entries = 0;
	uint32_t              num_ents      = 10;
	daos_anchor_t         anchor        = {0};
	bool                  do_stop       = (!cb_arg->kill && test_arg->interactive_rebuild);
	const char           *pre_op        = (cb_arg->kill ? "kill" : "extend");
	int                   rc;
	int                   i;

	/* wait for first extend, and (as post-effect) get rebuild version so we can wait for
	 * the second rebuild to start (by waiting for a rebuild with version > first rs_version)
	 */
	print_message("before waiting for rebuild to start, pmap_ver=%u, rs_version=%u\n",
		      test_arg->pool.pool_info.pi_map_ver,
		      test_arg->pool.pool_info.pi_rebuild_st.rs_version);
	test_rebuild_wait_to_start_next(&test_arg, 1);
	print_message("Extending (rs_version=%u), sleep 10, %s rank %u, %sand start op %d (%s)\n",
		      test_arg->pool.pool_info.pi_rebuild_st.rs_version, pre_op, cb_arg->rank,
		      do_stop ? "stop rebuild, " : "", opc, extend_opstrs[opc]);

	sleep(5);

	if (cb_arg->kill) {
		/* Kill another rank during extend */
		daos_kill_server(test_arg, test_arg->pool.pool_uuid, test_arg->group,
				 test_arg->pool.alive_svc, cb_arg->rank);
	} else {
		/* Extend another rank during extend */
		print_message("extend pool " DF_UUID " rank %u\n",
			      DP_UUID(test_arg->pool.pool_uuid), cb_arg->rank);
		rc = ctl_pool_extend(test_arg->dmg_config, test_arg->pool.pool_uuid,
				     test_arg->group, &cb_arg->rank, 1);
		assert_int_equal(rc, 0);
	}

	if (do_stop) {
		daos_debug_set_params(test_arg->group, -1, DMG_KEY_FAIL_LOC, 0, 0, NULL);
		print_message("before waiting for rebuild to start, pmap_ver=%u, rs_version=%u\n",
			      test_arg->pool.pool_info.pi_map_ver,
			      test_arg->pool.pool_info.pi_rebuild_st.rs_version);
		test_rebuild_wait_to_start_next(&test_arg, 1);
		print_message("second rebuild version=%u running\n",
			      test_arg->pool.pool_info.pi_rebuild_st.rs_version);
		rc = rebuild_stop_with_dmg(arg);
		assert_rc_equal(rc, 0);
		test_rebuild_wait_to_error(&test_arg, 1);
	}

	switch (opc) {
	case EXTEND_PUNCH:
		print_message("punch objects during extend one rank%s, %s rank %u\n",
			      do_stop ? ", stop rebuild" : "", pre_op, cb_arg->rank);
		for (i = 0; i < EXTEND_OBJ_NR; i++) {
			char filename[32];

			sprintf(filename, "file%d", i);
			rc = dfs_remove(dfs_mt, dir, filename, true, &oids[i]);
			assert_int_equal(rc, 0);
		}
		break;
	case EXTEND_STAT:
		print_message("stat objects during extend one rank%s, %s rank %u\n",
			      do_stop ? ", stop rebuild" : "", pre_op, cb_arg->rank);
		for (i = 0; i < EXTEND_OBJ_NR; i++) {
			char        filename[32];
			struct stat stbuf;

			sprintf(filename, "file%d", i);
			rc = dfs_stat(dfs_mt, dir, filename, &stbuf);
			assert_int_equal(rc, 0);
		}
		break;
	case EXTEND_ENUMERATE:
		print_message("enumerate objects during extend one rank%s, %s rank %u\n",
			      do_stop ? ", stop rebuild" : "", pre_op, cb_arg->rank);
		while (!daos_anchor_is_eof(&anchor)) {
			num_ents = 10;
			rc       = dfs_readdir(dfs_mt, dir, &anchor, &num_ents, ents);
			assert_int_equal(rc, 0);
			total_entries += num_ents;
		}
		assert_int_equal(total_entries, 1000);
		break;
	case EXTEND_FETCH:
		print_message("fetch objects during extend one rank%s, %s rank %u\n",
			      do_stop ? ", stop rebuild" : "", pre_op, cb_arg->rank);
		extend_read_check(dfs_mt, dir);
		break;
	case EXTEND_UPDATE:
		print_message("update objects during extend one rank%s, %s rank %u\n",
			      do_stop ? ", stop rebuild" : "", pre_op, cb_arg->rank);
		extend_write(dfs_mt, dir);
		break;
	default:
		break;
	}

	daos_debug_set_params(test_arg->group, -1, DMG_KEY_FAIL_LOC, 0, 0, NULL);

	if (do_stop)
		rebuild_resume_wait_to_start(arg);

	return 0;
}

static void
int_dfs_extend_enumerate_extend(void **state)
{
	test_arg_t *arg = *state;

	FAULT_INJECTION_REQUIRED();

	T_BEGIN();
	arg->interactive_rebuild = 1;
	dfs_extend_internal(state, EXTEND_ENUMERATE, int_extend_cb_internal, false);
	T_END();
}

static void
int_rebuild_dkeys_stop_failing(void **state)
{
	test_arg_t      *arg       = *state;
	d_rank_t         kill_rank = 0;
	int              kill_rank_nr;
	daos_obj_id_t    oid;
	struct ioreq     req;
	int              i;
	int              rc;

	FAULT_INJECTION_REQUIRED();

	test_runnable_or_skip(arg, 4);

	T_BEGIN();

	oid = daos_test_oid_gen(arg->coh, arg->obj_class, 0, 0, arg->myrank);
	ioreq_init(&req, arg->coh, oid, DAOS_IOD_ARRAY, arg);

	/** Insert records */
	print_message("Insert %d kv record in object " DF_OID "\n", KEY_NR, DP_OID(oid));
	for (i = 0; i < KEY_NR; i++) {
		char        key[32] = {0};
		daos_recx_t recx;
		char        data[DATA_SIZE];

		sprintf(key, "dkey_0_%d", i);
		insert_single(key, "a_key", 0, "data", strlen("data") + 1, DAOS_TX_NONE, &req);

		sprintf(key, "dkey_0_1M_%d", i);
		recx.rx_idx = 0;
		recx.rx_nr  = DATA_SIZE;

		memset(data, 'a', DATA_SIZE);
		insert_recxs(key, "a_key_1M", 1, DAOS_TX_NONE, &recx, 1, data, DATA_SIZE, &req);
	}

	/* Quick check that rebuild stop will return -DER_NONEXIST if nothing is rebuilding */
	rc = ctl_pool_rebuild_stop(arg->dmg_config, arg->pool.pool_uuid, arg->group,
				   false /* force */);
	assert_int_equal(rc, -DER_NONEXIST);

	get_killing_rank_by_oid(arg, oid, 1, 0, &kill_rank, &kill_rank_nr);
	ioreq_fini(&req);

	/* Cause first (and subsequent) rebuild attempts to fail with -DER_IO */
	if (arg->myrank == 0) {
		print_message("inject fault DAOS_REBUILD_OBJ_FAIL on all engines\n");
		daos_debug_set_params(arg->group, -1, DMG_KEY_FAIL_LOC,
				      DAOS_REBUILD_OBJ_FAIL | DAOS_FAIL_ALWAYS, 0, NULL);
	}

	/* Trigger exclude and rebuild, fail twice, force-stop command during second Fail_reclaim
	 * NB: stop will be deferred until after Fail_reclaim (since it did not fail); the stopped
	 *     rebuild's retry is then parked (delay=-1) and merges into the reintegrate below.
	 */
	arg->no_rebuild = 1;
	rebuild_single_pool_target(arg, kill_rank, -1, false);
	arg->no_rebuild = 0;
	print_message("before waiting for rebuild to start, pmap_ver=%u, rs_version=%u\n",
		      arg->pool.pool_info.pi_map_ver, arg->pool.pool_info.pi_rebuild_st.rs_version);
	test_rebuild_wait_to_start(&arg, 1);

	print_message("Wait for exclude rebuild ver %u to fail (and start Fail_reclaim)\n",
		      arg->pool.pool_info.pi_rebuild_st.rs_version);
	test_rebuild_wait_to_start_lower(&arg, 1);
	print_message("Wait for Fail_reclaim to finish (and start retry of exclude rebuild)\n");
	test_rebuild_wait_to_start_next(&arg, 1);
	print_message("Wait for second exclude rebuild to fail (and start Fail_reclaim)\n");
	test_rebuild_wait_to_start_lower(&arg, 1);

	print_message("Force-stop runaway failing exclude rebuild retries\n");
	rc = rebuild_force_stop_with_dmg(arg);
	assert_rc_equal(rc, 0);
	print_message("Waiting for exclude rebuild to stop\n");
	test_rebuild_wait(&arg, 1);
	assert_int_equal(arg->pool.pool_info.pi_rebuild_st.rs_state, DRS_NOT_STARTED);
	assert_int_equal(arg->pool.pool_info.pi_rebuild_st.rs_errno, -DER_OP_CANCELED);
	print_message("Exclude rebuild stopped\n");

	daos_debug_set_params(arg->group, -1, DMG_KEY_FAIL_LOC, 0, 0, NULL);

	/* Do not explicitly restart the rebuild; the parked (deferred) retry of the stopped
	 * rebuild merges into this reintegrate of the same rank.
	 */
	reintegrate_with_inflight_io(arg, &oid, kill_rank, -1);
	rc = daos_obj_verify(arg->coh, oid, DAOS_EPOCH_MAX);
	assert_rc_equal(rc, 0);
	T_END();
}

/*
 * Reproducer for DAOS-19381: engine assertion in determine_valid_spares() caused by a
 * failure-sequence (fseq) inversion between two rebuild lineages.
 *
 * Flow (mirrors the Aurora PS-leader log for pool f43bb1b7) is narrated inline in steps
 * (1)-(7) below; this header only records the non-obvious constraints that make it reproduce.
 *
 * CRITICAL #1 (kill, not exclude): the leader's cancel-on-new-DOWN path
 *      (rebuild_leader_status_check()) tests the RANK DOMAIN status (PO_COMP_ST_DOWN).  "dmg
 *      pool exclude" only marks the TARGETS down (domain stays UPIN), so the cancel never fires
 *      and rebuild-1 is never converted into a Fail_reclaim (the test hangs).  We KILL the
 *      engine so the rank domain itself goes DOWN.
 *
 * CRITICAL #2 (merge window): rank_A's rebuild must leave the ~5s scheduler-delay queue before
 *      rank_B is killed, else rebuild_try_merge_tgts() coalesces both failures into ONE task and
 *      the separate lower-fseq lineage never forms.  The pull-phase hang lets rebuild-1's scan
 *      finish (task moves to rg_running_list); we wait via test_rebuild_wait_to_scanning_next()
 *      before killing rank_B.
 *
 * WHY MANY OBJECTS: the assert only fires when the spare walk for a rank_A shard lands on
 *      rank_B.  get_target() skips domains the object already uses, so a single object with
 *      shards on both ranks always heals; across many objects some rank_A shard does not occupy
 *      rank_B and trips the assert.
 *
 * EXPECTED: WITHOUT the fix an engine aborts; WITH the fix rank_A's rebuild is re-queued and
 *      merged into the still-queued rebuild-2, so the run completes cleanly (test passes).
 *
 * NB (timing): race-sensitive; the hang/clear points may need tuning on faster/slower rigs.
 * NB: this test drives the real incident's REJECTED stop (-DER_NO_PERM), which without the fix
 *      still latched rgt_stop_admin and suppressed rebuild-1's retry, stranding rank_A.
 */
#define STRANDED_OBJ_NR 300
static void
int_rebuild_stranded_lower_fseq_target(void **state)
{
	test_arg_t   *arg = *state;
	daos_obj_id_t oids[STRANDED_OBJ_NR];
	struct ioreq  req;
	d_rank_t      leader;
	d_rank_t      shard_ranks[3];
	d_rank_t      stop_ranks[2];
	int           n;
	int           i;
	int           j;
	int           rc;

	FAULT_INJECTION_REQUIRED();

	/* Need >= 2 survivable rank failures: rebuild_sub_setup uses RF2 / 3-replica objects.
	 * We KILL two engines, so the pool service must have enough replicas to keep quorum
	 * (same constraint the rebuild_kill_multiple test uses).
	 */
	if (!test_runnable(arg, 6) || arg->pool.alive_svc->rl_nr < 5)
		skip();

	T_BEGIN();

	/* Create MANY 3-replica objects (see "why MANY objects" above). Two ranks are failed in
	 * sequence; across this many objects, at least one has a rank_A shard whose spare lands on
	 * rank_B.
	 */
	for (i = 0; i < STRANDED_OBJ_NR; i++) {
		oids[i] = daos_test_oid_gen(arg->coh, OC_RP_3G1, 0, 0, arg->myrank);
		ioreq_init(&req, arg->coh, oids[i], DAOS_IOD_ARRAY, arg);
		for (j = 0; j < KEY_NR; j++) {
			char key[32] = {0};

			sprintf(key, "dkey_%d", j);
			insert_single(key, "a_key", 0, "data", strlen("data") + 1, DAOS_TX_NONE,
				      &req);
		}
		ioreq_fini(&req);
	}

	/* Neither killed rank may be the PS service leader. Killing the leader forces a raft term
	 * change; the new leader discards the in-flight lower-fseq rebuild as "stale IV after PS
	 * leader switch" and heals the current map with a single consolidated rebuild, so the
	 * single-leader lower-version Fail_reclaim lineage this test polls for does not occur under
	 * the new term (the test would hang to timeout).
	 * OC_RP_3G1 gives 3 shard ranks; pick two that avoid the leader.
	 */
	rc = test_get_leader(arg, &leader);
	assert_rc_equal(rc, 0);
	for (i = 0; i < 3; i++)
		shard_ranks[i] = get_rank_by_oid_shard(arg, oids[0], i);
	/* stop_ranks[0] = "rank A" (killed 1st, low fseq); stop_ranks[1] = "rank B" (killed 2nd).
	 */
	for (n = 0, i = 0; i < 3 && n < 2; i++) {
		if (shard_ranks[i] == leader)
			continue;
		stop_ranks[n++] = shard_ranks[i];
	}
	assert_int_equal(n, 2);
	assert_int_not_equal(stop_ranks[0], stop_ranks[1]);

	print_message("DAOS-19381 repro: leader=%u, stop order: rank A(1st, low fseq)=%u, "
		      "rank B(2nd, high fseq)=%u\n",
		      leader, stop_ranks[0], stop_ranks[1]);

	/* (1) Hang the rebuild PULL phase (after scan) so rebuild-1 (rank_A) completes its scan,
	 *     leaves rg_queue_list, and stays running (cancellable) but does not finish. Using the
	 *     pull-phase hang (not the scan hang) is what lets the task leave the mergeable queue
	 *     window so the later rank_B exclude forms a SEPARATE lineage instead of merging.
	 */
	if (arg->myrank == 0) {
		print_message("inject DAOS_REBUILD_TGT_REBUILD_HANG on all engines\n");
		daos_debug_set_params(arg->group, -1, DMG_KEY_FAIL_LOC,
				      DAOS_REBUILD_TGT_REBUILD_HANG | DAOS_FAIL_ALWAYS, 0, NULL);
	}

	/* (2) Kill engine rank_A -> rebuild-1 (lower fseq). Do not wait for completion.
	 *     NB: KILL (not exclude) so the rank DOMAIN goes DOWN - required for the leader's
	 *     cancel-on-new-DOWN check in step (3).
	 */
	arg->no_rebuild = 1;
	rebuild_single_pool_rank(arg, stop_ranks[0], true);
	arg->no_rebuild = 0;
	/* Wait until rebuild-1 is actually SCANNING (in-progress, out of the queue), NOT merely
	 * queued -- otherwise the rank_B failure below would be merged into rebuild-1's task.
	 */
	print_message("wait for rebuild-1 (rank A %u) to leave the queue and start scanning\n",
		      stop_ranks[0]);
	test_rebuild_wait_to_scanning_next(&arg, 1);

	/* (3) Kill engine rank_B while rebuild-1 is running -> leader cancels rebuild-1 (new DOWN
	 *     rank, fseq > rebuild-1 ver) -> op:Fail_reclaim for rebuild-1; rebuild-2 (rank_B,
	 *     higher fseq) queued.
	 */
	arg->no_rebuild = 1;
	rebuild_single_pool_rank(arg, stop_ranks[1], true);
	arg->no_rebuild = 0;
	print_message("wait for rebuild-1 Fail_reclaim (lower version) to start\n");
	test_rebuild_wait_to_start_lower(&arg, 1);

	/* (4) Stop during Fail_reclaim -> suppresses rebuild-1 auto-retry, strands rank_A DOWN. */
	print_message("issue dmg pool rebuild stop during Fail_reclaim\n");
	rc = rebuild_stop_with_dmg(arg);
	assert_rc_equal(rc, -DER_NO_PERM);

	/* (5) Release the hang so rebuild-2 (rank_B, higher fseq) can run. Clear the fault on each
	 *     surviving engine directly rather than via a rank=-1 broadcast: the broadcast is
	 *     always routed through rank 0, which may itself be a killed victim (rank_A/rank_B).
	 */
	if (arg->myrank == 0) {
		d_rank_t r;

		print_message("clear rebuild pull hang; let rebuild-2 (rank B %u) run\n",
			      stop_ranks[1]);
		for (r = 0; r < (d_rank_t)arg->srv_nnodes; r++) {
			if (r == stop_ranks[0] || r == stop_ranks[1])
				continue;
			daos_debug_set_params(arg->group, r, DMG_KEY_FAIL_LOC, 0, 0, NULL);
		}
	}

	/* (6) As soon as rebuild-2 (rank_B, higher version) is detected RUNNING, issue
	 *     "dmg pool rebuild start" to re-queue rank_A's stranded rebuild -- faithful to the
	 *     observed incident order (start issued WHILE rebuild-2 is still in flight, not after
	 * it finished). Either order reproduces the fseq inversion.
	 */
	print_message("wait for rebuild-2 (rank B %u, higher version) to start\n", stop_ranks[1]);
	test_rebuild_wait_to_start_next(&arg, 1);
	print_message("issue dmg pool rebuild start to re-queue stranded rank_A rebuild\n");
	rc = rebuild_start_with_dmg(arg);
	assert_rc_equal(rc, 0);

	/* (7) Wait for all rebuild activity to settle. As rebuild-2 completes, rank_B reaches
	 *     DOWNOUT (high fseq) while rank_A's re-queued rebuild is still DOWN (low fseq).
	 *     Bug: DOWN(rank_A, low fseq) vs DOWNOUT(rank_B, high fseq) -> engine assert.
	 *     Fixed: completes cleanly.
	 */
	test_rebuild_wait(&arg, 1);

	/* If the engine did not assert, all objects must still verify. */
	for (i = 0; i < STRANDED_OBJ_NR; i++) {
		rc = daos_obj_verify(arg->coh, oids[i], DAOS_EPOCH_MAX);
		assert_rc_equal(rc, 0);
	}

	/* Restart the killed engines so teardown's pool destroy can broadcast to every rank and
	 * reclaim their storage instead of stranding it.
	 */
	print_message("restart killed engines rank A=%u, rank B=%u before teardown\n",
		      stop_ranks[0], stop_ranks[1]);
	daos_start_server(arg, arg->pool.pool_uuid, arg->group, arg->pool.alive_svc, stop_ranks[0]);
	daos_start_server(arg, arg->pool.pool_uuid, arg->group, arg->pool.alive_svc, stop_ranks[1]);
	sleep(10);
	T_END();
}

/*
 * IREBUILD7's pool spans only 3 ranks, so it can host at most 3 (odd) service replicas. Clamp
 * svc_nreplicas around setup so a larger global -s (e.g. the -s 5 that IREBUILD9 requires) does
 * not make this 3-node pool-create fail ("replicas number should be an odd number between 1 and
 * 3"). Scoped to this file to leave the shared rebuild_sub_3nodes_rf0_setup callers untouched.
 */
static int
int_rebuild_3nodes_rf0_setup(void **state)
{
	unsigned int saved = svc_nreplicas;
	int          rc;

	if (svc_nreplicas > 3)
		svc_nreplicas = 3;
	rc            = rebuild_sub_3nodes_rf0_setup(state);
	svc_nreplicas = saved;
	return rc;
}

/*
 * Completion and revert of a rebuild by its version: which targets a rebuild task completes or
 * reverts in the pool map, and what it does while that cannot be done.
 */
#define SCOPE_OBJ_NR   20
#define SCOPE_REPLICAS 3

static void
int_scope_write(test_arg_t *arg, daos_obj_id_t *oids)
{
	struct ioreq req;
	int          i;
	int          j;

	for (i = 0; i < SCOPE_OBJ_NR; i++) {
		oids[i] = daos_test_oid_gen(arg->coh, OC_RP_3G1, 0, 0, arg->myrank);
		ioreq_init(&req, arg->coh, oids[i], DAOS_IOD_ARRAY, arg);
		for (j = 0; j < KEY_NR; j++) {
			char key[32] = {0};

			sprintf(key, "dkey_%d", j);
			insert_single(key, "a_key", 0, "data", strlen("data") + 1, DAOS_TX_NONE,
				      &req);
		}
		ioreq_fini(&req);
	}
}

/* Read every record from replica @shard only; returns how many did not come back as written. */
static int
int_scope_read_shard(test_arg_t *arg, daos_obj_id_t *oids, uint32_t shard, const char *when)
{
	struct ioreq req;
	int          failed = 0;
	int          wrong  = 0;
	int          i;
	int          j;

	arg->not_check_result = 1;
	for (i = 0; i < SCOPE_OBJ_NR; i++) {
		ioreq_init(&req, arg->coh, oids[i], DAOS_IOD_ARRAY, arg);
		/* ioreq_init() resets the fail_loc: set it afterwards */
		daos_fail_loc_set(DAOS_OBJ_SPECIAL_SHARD | DAOS_FAIL_ALWAYS);
		daos_fail_value_set(shard);
		for (j = 0; j < KEY_NR; j++) {
			char key[32] = {0};
			char buf[16] = {0};

			sprintf(key, "dkey_%d", j);
			lookup_single(key, "a_key", 0, buf, sizeof(buf), DAOS_TX_NONE, &req);
			if (req.result != 0)
				failed++;
			else if (strcmp(buf, "data") != 0)
				wrong++;
		}
		ioreq_fini(&req);
	}
	daos_fail_loc_set(0);
	daos_fail_value_set(0);
	arg->not_check_result = 0;

	print_message("SCOPE %s: replica %u: %d of %d records failed, %d empty or wrong\n", when,
		      shard, failed, SCOPE_OBJ_NR * KEY_NR, wrong);

	return failed + wrong;
}

/* every replica has every record */
static void
int_scope_verify(test_arg_t *arg, daos_obj_id_t *oids, const char *when)
{
	uint32_t s;
	int      bad = 0;

	for (s = 0; s < SCOPE_REPLICAS; s++)
		bad += int_scope_read_shard(arg, oids, s, when);
	assert_int_equal(bad, 0);
}

static daos_pool_info_t
int_scope_state(test_arg_t *arg, d_rank_t rank, int tgt, const char *when)
{
	daos_target_info_t          tgt_info = {0};
	daos_pool_info_t            pinfo    = {0};
	struct daos_rebuild_status *rst      = &pinfo.pi_rebuild_st;
	int                         rc;

	rc = daos_pool_query_target(arg->pool.poh, tgt, rank, &tgt_info, NULL);
	assert_rc_equal(rc, 0);
	pinfo.pi_bits = DPI_REBUILD_STATUS;
	rc            = daos_pool_query(arg->pool.poh, NULL, &pinfo, NULL, NULL);
	assert_rc_equal(rc, 0);
	print_message("SCOPE %s: rank %u tgt %d is %s, map ver %u, rebuild ver %u state %d "
		      "errno %d\n",
		      when, rank, tgt, daos_target_state_enum_to_str(tgt_info.ta_state),
		      pinfo.pi_map_ver, rst->rs_version, rst->rs_state, rst->rs_errno);
	return pinfo;
}

/* pick a replica of the first object which is not on the pool service leader */
static void
int_scope_pick(test_arg_t *arg, daos_obj_id_t oid, uint32_t *shard, d_rank_t *rank, int *tgt)
{
	d_rank_t leader;
	uint32_t s;
	int      rc;

	rc = test_get_leader(arg, &leader);
	assert_rc_equal(rc, 0);
	for (s = 0; s < SCOPE_REPLICAS; s++) {
		*rank = get_rank_by_oid_shard(arg, oid, s);
		if (*rank != leader)
			break;
	}
	assert_true(s < SCOPE_REPLICAS);
	*shard = s;
	*tgt   = get_tgt_idx_by_oid_shard(arg, oid, s);
	print_message("SCOPE leader %u, use replica %u on rank %u tgt %d\n", leader, s, *rank,
		      *tgt);
}

static daos_target_state_t
int_scope_tgt_state(test_arg_t *arg, d_rank_t rank, int tgt)
{
	daos_target_info_t tgt_info = {0};
	int                rc;

	rc = daos_pool_query_target(arg->pool.poh, tgt, rank, &tgt_info, NULL);
	assert_rc_equal(rc, 0);

	return tgt_info.ta_state;
}

/* set @fail_loc on every engine but @rank, and @rank_loc on that one */
static void
int_scope_fail_loc(test_arg_t *arg, d_rank_t rank, uint64_t rank_loc, uint64_t fail_loc)
{
	d_rank_t r;

	for (r = 0; r < (d_rank_t)arg->srv_nnodes; r++)
		daos_debug_set_params(arg->group, r, DMG_KEY_FAIL_LOC,
				      r == rank ? rank_loc : fail_loc, 0, NULL);
}

/*
 * These tests set fail_loc on the engines with DAOS_FAIL_ALWAYS, and a failed assertion skips
 * the reset in the test. Reset them here: otherwise the pool may not be destroyed, see
 * pool_destroy_safe(), and the next test would inherit them.
 */
static int
int_scope_teardown(void **state)
{
	test_arg_t *arg = *state;
	int         rc  = 0;

	daos_fail_loc_set(0);
	daos_fail_value_set(0);
	if (arg != NULL && arg->myrank == 0) {
		rc = daos_debug_set_params(arg->group, -1, DMG_KEY_FAIL_LOC, 0, 0, NULL);
		if (rc != 0)
			print_message("failed to reset the fail_loc of the engines: %d\n", rc);
	}

	return test_teardown(state) ?: rc;
}

/*
 * Revert of a failed rebuild:
 *
 * - the reintegration of a target fails with an error which is not retried: the leader
 *   reverts the target, retrying the revert if it fails, and the reintegration does not come
 *   back;
 * - a stop is refused while the target is being reverted;
 * - a second target, excluded while rebuilds were disabled, is in no task list. The failed
 *   rebuild covers it by version: its retry takes the target and completes it once the
 *   migration works, without any other event.
 */
static void
int_scope_revert_retry(void **state)
{
	test_arg_t      *arg = *state;
	daos_obj_id_t    oids[SCOPE_OBJ_NR];
	daos_pool_info_t pinfo = {0};
	d_rank_t         leader;
	d_rank_t         rank;
	d_rank_t         rank2 = 0;
	uint32_t         shard;
	uint32_t         s;
	uint32_t         rebuild_ver;
	int              tgt;
	int              tgt2 = -1;
	int              rc;
	int              i;

	FAULT_INJECTION_REQUIRED();

	/* One client picks the targets and drives dmg and the fault injection. */
	if (!test_runnable(arg, 6) || arg->rank_size > 1)
		skip();

	T_BEGIN();
	int_scope_write(arg, oids);
	int_scope_pick(arg, oids[0], &shard, &rank, &tgt);
	/* another replica of the same object, to be excluded without a rebuild */
	for (s = 0; s < SCOPE_REPLICAS; s++) {
		if (s == shard)
			continue;
		rank2 = get_rank_by_oid_shard(arg, oids[0], s);
		tgt2  = get_tgt_idx_by_oid_shard(arg, oids[0], s);
		break;
	}
	assert_true(tgt2 >= 0);
	assert_int_not_equal(rank2, rank);
	rc = test_get_leader(arg, &leader);
	assert_rc_equal(rc, 0);
	assert_int_not_equal(leader, rank);

	rebuild_single_pool_target(arg, rank, tgt, false);
	assert_int_equal(int_scope_tgt_state(arg, rank, tgt), DAOS_TS_DOWN_OUT);

	/* exclude the second target with rebuild disabled: DOWN, in no task list */
	int_scope_fail_loc(arg, leader, DAOS_REBUILD_DISABLE | DAOS_FAIL_ALWAYS,
			   DAOS_REBUILD_DISABLE | DAOS_FAIL_ALWAYS);
	rc = ctl_pool_exclude(arg->dmg_config, arg->pool.pool_uuid, arg->group, rank2, tgt2);
	assert_rc_equal(rc, 0);
	sleep(5);
	int_scope_fail_loc(arg, leader, 0, 0);
	sleep(5);
	int_scope_state(arg, rank2, tgt2, "excluded, rebuild disabled");
	pinfo.pi_bits = DPI_REBUILD_STATUS;
	rc            = daos_pool_query(arg->pool.poh, NULL, &pinfo, NULL, NULL);
	assert_rc_equal(rc, 0);
	assert_int_not_equal(pinfo.pi_rebuild_st.rs_state, DRS_IN_PROGRESS);
	assert_int_equal(int_scope_tgt_state(arg, rank2, tgt2), DAOS_TS_DOWN);

	/* the migration to the target fails, and so does the revert on the leader, for now */
	int_scope_fail_loc(arg, leader, DAOS_REBUILD_REVERT_FAIL | DAOS_FAIL_ALWAYS,
			   DAOS_REBUILD_TGT_NOSPACE | DAOS_FAIL_ALWAYS);
	rc = ctl_pool_reintegrate(arg->dmg_config, arg->pool.pool_uuid, arg->group, rank, tgt);
	assert_rc_equal(rc, 0);
	test_rebuild_wait_to_start_next(&arg, 1);
	int_scope_state(arg, rank, tgt, "reintegrating, no space");
	pinfo.pi_bits = DPI_REBUILD_STATUS;
	rc            = daos_pool_query(arg->pool.poh, NULL, &pinfo, NULL, NULL);
	assert_rc_equal(rc, 0);
	rebuild_ver = pinfo.pi_rebuild_st.rs_version;

	/* The migration failed: give the leader time to reach the revert, which it retries
	 * for longer than this.
	 */
	for (i = 0; i < 60 && pinfo.pi_rebuild_st.rs_errno == 0; i++) {
		sleep(1);
		rc = daos_pool_query(arg->pool.poh, NULL, &pinfo, NULL, NULL);
		assert_rc_equal(rc, 0);
	}
	assert_int_equal(pinfo.pi_rebuild_st.rs_errno, -DER_NOSPACE);
	sleep(8);
	int_scope_state(arg, rank, tgt, "revert fails");
	assert_int_equal(int_scope_tgt_state(arg, rank, tgt), DAOS_TS_UP);
	/* the target is being reverted: a stop is refused */
	rc = rebuild_stop_with_dmg(arg);
	assert_rc_equal(rc, -DER_BUSY);
	assert_int_equal(int_scope_tgt_state(arg, rank, tgt), DAOS_TS_UP);
	/* let the revert work; keep every migration failing, on the leader as well */
	daos_debug_set_params(arg->group, leader, DMG_KEY_FAIL_LOC,
			      DAOS_REBUILD_TGT_NOSPACE | DAOS_FAIL_ALWAYS, 0, NULL);

	/* reverted, by a retry of the revert */
	for (i = 0; i < 90 && int_scope_tgt_state(arg, rank, tgt) != DAOS_TS_DOWN_OUT; i++) {
		if (i % 10 == 0)
			int_scope_state(arg, rank, tgt, "wait for the revert");
		sleep(1);
	}
	int_scope_state(arg, rank, tgt, "reverted");
	assert_int_equal(int_scope_tgt_state(arg, rank, tgt), DAOS_TS_DOWN_OUT);

	/* While the migration keeps failing, the reintegration does not come back and the
	 * second target, which a revert never takes back, stays DOWN.
	 */
	for (i = 0; i < 20; i++) {
		if (i % 10 == 0) {
			int_scope_state(arg, rank, tgt, "after the revert");
			int_scope_state(arg, rank2, tgt2, "after the revert, second target");
		}
		assert_int_equal(int_scope_tgt_state(arg, rank, tgt), DAOS_TS_DOWN_OUT);
		assert_int_equal(int_scope_tgt_state(arg, rank2, tgt2), DAOS_TS_DOWN);
		sleep(1);
	}

	/* The migration works again: the retry has the second target, which was not in the
	 * task list, and completes it. No other event schedules a rebuild for it.
	 */
	int_scope_fail_loc(arg, leader, 0, 0);
	for (i = 0; i < 300 && int_scope_tgt_state(arg, rank2, tgt2) != DAOS_TS_DOWN_OUT; i++) {
		if (i % 20 == 0)
			int_scope_state(arg, rank2, tgt2, "wait for the retry, second target");
		sleep(1);
	}
	int_scope_state(arg, rank2, tgt2, "retried, second target");
	assert_int_equal(int_scope_tgt_state(arg, rank2, tgt2), DAOS_TS_DOWN_OUT);
	assert_int_equal(int_scope_tgt_state(arg, rank, tgt), DAOS_TS_DOWN_OUT);
	test_rebuild_wait(&arg, 1);
	rc = daos_pool_query(arg->pool.poh, NULL, &pinfo, NULL, NULL);
	assert_rc_equal(rc, 0);
	print_message("SCOPE rebuild ver %u of the reintegration, %u at the end\n", rebuild_ver,
		      pinfo.pi_rebuild_st.rs_version);
	assert_int_equal(pinfo.pi_rebuild_st.rs_errno, 0);

	int_scope_verify(arg, oids, "final");
	T_END();
}

/* A stop during migration would cancel it. Wait for the injected map update failure. */
static void
int_scope_wait_for_finish_retry(test_arg_t *arg, d_rank_t leader)
{
	daos_pool_info_t            pinfo = {.pi_bits = DPI_REBUILD_STATUS};
	struct daos_rebuild_status *rst   = &pinfo.pi_rebuild_st;
	int                         i;
	int                         rc;

	for (i = 0; i < 120; i++) {
		rc = daos_pool_query(arg->pool.poh, NULL, &pinfo, NULL, NULL);
		assert_rc_equal(rc, 0);
		if (pinfo.pi_leader == leader && (rst->rs_flags & DAOS_RSF_FINISH_RETRY))
			return;
		sleep(1);
	}
	fail_msg("No completion retry on leader %u: leader %u, rebuild %u state %d errno %d",
		 leader, pinfo.pi_leader, rst->rs_version, rst->rs_state, rst->rs_errno);
}

/*
 * Completion of a rebuild in the pool map:
 *
 * - a target excluded while rebuilds were disabled is in no task list; the rebuild of a later
 *   exclusion covers it by version and completes it as well;
 * - while the targets cannot be completed the rebuild waits: they stay as they are, no reclaim
 *   is scheduled, and only a forced stop can pause the retries;
 * - if the pool service leader changes meanwhile, the old leader gives the rebuild up and the
 *   new one runs it again, and waits as well;
 * - once it is possible the targets are completed and the reclaim runs.
 */
static void
int_scope_finish(void **state)
{
	test_arg_t      *arg = *state;
	daos_obj_id_t    oids[SCOPE_OBJ_NR];
	daos_pool_info_t pinfo = {0};
	d_rank_t         leader;
	d_rank_t         new_leader;
	d_rank_t         rank;
	d_rank_t         rank2 = 0;
	uint32_t         shard;
	uint32_t         s;
	uint32_t         rebuild_ver;
	int              tgt;
	int              tgt2       = -1;
	int              queued_tgt = -1;
	int              rc;
	int              i;

	FAULT_INJECTION_REQUIRED();

	/* One client picks the targets and drives dmg and the fault injection. */
	if (!test_runnable(arg, 6) || arg->rank_size > 1)
		skip();

	T_BEGIN();
	int_scope_write(arg, oids);
	int_scope_pick(arg, oids[0], &shard, &rank, &tgt);
	/* another replica of the same object, for the second exclusion */
	for (s = 0; s < SCOPE_REPLICAS; s++) {
		if (s == shard)
			continue;
		rank2 = get_rank_by_oid_shard(arg, oids[0], s);
		tgt2  = get_tgt_idx_by_oid_shard(arg, oids[0], s);
		break;
	}
	assert_true(tgt2 >= 0);
	assert_int_not_equal(rank2, rank);
	rc = test_get_leader(arg, &leader);
	assert_rc_equal(rc, 0);

	/* (1) the first target is excluded without a rebuild */
	int_scope_fail_loc(arg, leader, DAOS_REBUILD_DISABLE | DAOS_FAIL_ALWAYS,
			   DAOS_REBUILD_DISABLE | DAOS_FAIL_ALWAYS);
	rc = ctl_pool_exclude(arg->dmg_config, arg->pool.pool_uuid, arg->group, rank, tgt);
	assert_rc_equal(rc, 0);
	sleep(5);
	int_scope_fail_loc(arg, leader, 0, 0);
	sleep(5);
	/* no rebuild is running and none ran: it would have made the target DOWNOUT */
	pinfo = int_scope_state(arg, rank, tgt, "excluded, rebuild disabled");
	assert_int_not_equal(pinfo.pi_rebuild_st.rs_state, DRS_IN_PROGRESS);
	assert_int_equal(int_scope_tgt_state(arg, rank, tgt), DAOS_TS_DOWN);

	/* (2) the second target is excluded and rebuilt, but the targets can not be completed */
	int_scope_fail_loc(arg, leader, DAOS_REBUILD_FINISH_FAIL | DAOS_FAIL_ALWAYS,
			   DAOS_REBUILD_FINISH_FAIL | DAOS_FAIL_ALWAYS);
	arg->no_rebuild = 1;
	rebuild_single_pool_target(arg, rank2, tgt2, false);
	arg->no_rebuild = 0;
	int_scope_wait_for_finish_retry(arg, leader);
	pinfo       = int_scope_state(arg, rank2, tgt2, "completion fails");
	rebuild_ver = pinfo.pi_rebuild_st.rs_version;
	/* still the rebuild of the exclusion, with nothing wrong, and the targets as they were */
	assert_int_equal(pinfo.pi_rebuild_st.rs_errno, 0);
	assert_int_not_equal(pinfo.pi_rebuild_st.rs_state, DRS_COMPLETED);
	assert_int_equal(int_scope_tgt_state(arg, rank, tgt), DAOS_TS_DOWN);
	assert_int_equal(int_scope_tgt_state(arg, rank2, tgt2), DAOS_TS_DOWN);

	/* (3) effectively done: not to be stopped */
	rc = rebuild_stop_with_dmg(arg);
	assert_rc_equal(rc, -DER_BUSY);
	sleep(3);
	pinfo = int_scope_state(arg, rank2, tgt2, "stop refused");
	assert_int_equal(pinfo.pi_rebuild_st.rs_version, rebuild_ver);
	assert_int_equal(pinfo.pi_rebuild_st.rs_errno, 0);
	assert_int_equal(int_scope_tgt_state(arg, rank2, tgt2), DAOS_TS_DOWN);

	/* (4) a pause belongs to this leader only */
	if (arg->pool.alive_svc->rl_nr >= 3) {
		rc = rebuild_force_stop_with_dmg(arg);
		assert_rc_equal(rc, 0);
		pinfo = int_scope_state(arg, rank2, tgt2, "paused before election");
		assert_int_equal(pinfo.pi_rebuild_st.rs_version, rebuild_ver);
		assert_int_equal(pinfo.pi_rebuild_st.rs_state, DRS_NOT_STARTED);
		assert_int_equal(pinfo.pi_rebuild_st.rs_errno, -DER_OP_CANCELED);
		assert_false(pinfo.pi_rebuild_st.rs_flags & DAOS_RSF_FINISH_RETRY);

		daos_debug_set_params(arg->group, leader, DMG_KEY_FAIL_LOC,
				      DAOS_RDB_SKIP_APPENDENTRIES_FAIL | DAOS_FAIL_ALWAYS, 0, NULL);
		new_leader = leader;
		for (i = 0; i < 60; i++) {
			sleep(2);
			rc = test_get_leader(arg, &new_leader);
			if (rc == 0 && new_leader != leader)
				break;
		}
		print_message("SCOPE leader %u -> %u\n", leader, new_leader);
		assert_int_not_equal(new_leader, leader);
		daos_debug_set_params(arg->group, leader, DMG_KEY_FAIL_LOC,
				      DAOS_REBUILD_FINISH_FAIL | DAOS_FAIL_ALWAYS, 0, NULL);

		/* the new leader runs the rebuild again, and waits as well */
		int_scope_wait_for_finish_retry(arg, new_leader);
		pinfo = int_scope_state(arg, rank2, tgt2, "new leader rebuilding");
		assert_int_equal(pinfo.pi_rebuild_st.rs_version, rebuild_ver);
		assert_int_equal(pinfo.pi_rebuild_st.rs_state, DRS_IN_PROGRESS);
		assert_int_equal(pinfo.pi_rebuild_st.rs_errno, 0);
		assert_int_equal(int_scope_tgt_state(arg, rank, tgt), DAOS_TS_DOWN);
		assert_int_equal(int_scope_tgt_state(arg, rank2, tgt2), DAOS_TS_DOWN);
		rc = rebuild_stop_with_dmg(arg);
		assert_rc_equal(rc, -DER_BUSY);
	} else {
		print_message("SCOPE %d pool service replicas, no leader change\n",
			      arg->pool.alive_svc->rl_nr);
	}

	/* (5) A queued exclusion must neither prevent a pause nor run past it. */
	if (arg->srv_ntgts / arg->srv_nnodes > 1) {
		queued_tgt = tgt2 == 0 ? 1 : 0;
		rc = ctl_pool_exclude(arg->dmg_config, arg->pool.pool_uuid, arg->group, rank2,
				      queued_tgt);
		assert_rc_equal(rc, 0);
	}
	rc = rebuild_force_stop_with_dmg(arg);
	assert_rc_equal(rc, 0);
	int_scope_fail_loc(arg, leader, 0, 0);
	/* Wait longer than the maximum retry interval with the fault removed. */
	sleep(35);
	pinfo = int_scope_state(arg, rank2, tgt2, "paused with fault cleared");
	assert_false(pinfo.pi_rebuild_st.rs_flags & DAOS_RSF_FINISH_RETRY);
	assert_int_equal(pinfo.pi_rebuild_st.rs_version, rebuild_ver);
	assert_int_equal(pinfo.pi_rebuild_st.rs_state, DRS_NOT_STARTED);
	assert_int_equal(pinfo.pi_rebuild_st.rs_errno, -DER_OP_CANCELED);
	assert_int_equal(int_scope_tgt_state(arg, rank, tgt), DAOS_TS_DOWN);
	assert_int_equal(int_scope_tgt_state(arg, rank2, tgt2), DAOS_TS_DOWN);
	if (queued_tgt >= 0)
		assert_int_equal(int_scope_tgt_state(arg, rank2, queued_tgt), DAOS_TS_DOWN);

	/* (6) Resume completion, then run the reclaim and any queued work. */
	rc = rebuild_start_with_dmg(arg);
	assert_rc_equal(rc, 0);
	test_rebuild_wait(&arg, 1);
	int_scope_state(arg, rank, tgt, "all rebuilds done");
	pinfo = int_scope_state(arg, rank2, tgt2, "all rebuilds done");
	assert_false(pinfo.pi_rebuild_st.rs_flags & DAOS_RSF_FINISH_RETRY);
	assert_int_equal(int_scope_tgt_state(arg, rank, tgt), DAOS_TS_DOWN_OUT);
	assert_int_equal(int_scope_tgt_state(arg, rank2, tgt2), DAOS_TS_DOWN_OUT);
	if (queued_tgt >= 0)
		assert_int_equal(int_scope_tgt_state(arg, rank2, queued_tgt), DAOS_TS_DOWN_OUT);
	assert_int_equal(pinfo.pi_rebuild_st.rs_errno, 0);
	assert_true(pinfo.pi_rebuild_st.rs_version > rebuild_ver);
	int_scope_verify(arg, oids, "final");
	T_END();
}

/** create a new pool/container for each test */
static const struct CMUnitTest rebuild_interactive_tests[] = {
    {"IREBUILD1: interactive exclude: records with multiple snapshots",
     int_rebuild_snap_update_recs, rebuild_small_sub_setup, test_teardown},
    {"IREBUILD2: interactive exclude: punch/records with multiple snapshots",
     int_rebuild_snap_punch_recs, rebuild_small_sub_setup, test_teardown},
    {"IREBUILD3: interactive exclude: lot of objects with failure",
     int_rebuild_many_objects_with_failure, rebuild_sub_setup, test_teardown},
    {"IREBUILD4: interactive drain: cont open and update during rebuild", int_cont_open_in_drain,
     rebuild_small_sub_rf0_setup, test_teardown},
    {"IREBUILD5: drain fail and retry", int_drain_fail_and_retry_objects, rebuild_sub_rf0_setup,
     test_teardown},
    {"IREBUILD6: interactive drain: overwrite during rebuild", int_dfs_drain_overwrite,
     rebuild_sub_rf0_setup, test_teardown},
    {"IREBUILD7: interactive extend: enumerate object during two rebuilds",
     int_dfs_extend_enumerate_extend, int_rebuild_3nodes_rf0_setup, test_teardown},
    {"IREBUILD8: interactive exclude: stop repeatedly-failing rebuild",
     int_rebuild_dkeys_stop_failing, rebuild_small_sub_setup, test_teardown},
    {"IREBUILD9: interactive kill: stranded lower-fseq target (DAOS-19381)",
     int_rebuild_stranded_lower_fseq_target, rebuild_sub_setup, test_teardown},
    {"IREBUILD10: complete the targets of a rebuild in the pool map", int_scope_finish,
     rebuild_sub_setup, int_scope_teardown},
    {"IREBUILD11: revert a failed reintegration, with a retry of the revert",
     int_scope_revert_retry, rebuild_sub_setup, int_scope_teardown},
};

int
run_daos_int_rebuild_test(int rank, int size, int *sub_tests, int sub_tests_size)
{
	int rc = 0;

	par_barrier(PAR_COMM_WORLD);
	if (sub_tests_size == 0) {
		sub_tests_size = ARRAY_SIZE(rebuild_interactive_tests);
		sub_tests      = NULL;
	}

	rc = run_daos_sub_tests_only("DAOS_Rebuild_Interactive", rebuild_interactive_tests,
				     ARRAY_SIZE(rebuild_interactive_tests), sub_tests,
				     sub_tests_size);

	par_barrier(PAR_COMM_WORLD);

	return rc;
}
