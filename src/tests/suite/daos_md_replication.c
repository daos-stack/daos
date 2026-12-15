/**
 * (C) Copyright 2017-2022 Intel Corporation.
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
/**
 * DAOS Metadata Replication Tests
 */
#define D_LOGFAC	DD_FAC(tests)

#include <daos/pool.h>
#include "daos_test.h"

/*
 * Given the 128MB default blobstore cluster size, the minimal pool scm_size for
 * an 8 targets engine would be 128MB * 8 = 1GB.
 */
#define MIN_SCM_SIZE (1ULL << 30)

static void
mdr_stop_pool_svc(void **argv)
{
	test_arg_t	       *arg = *argv;
	uuid_t			uuid;
	daos_handle_t		poh;
	daos_pool_info_t	info = {0};
	bool			skip = false;
	int			rc;

	/* Create the pool. */
	if (arg->myrank == 0) {
		print_message("creating pool\n");
		rc = dmg_pool_create(dmg_config_file, geteuid(), getegid(), arg->group, NULL,
				     MIN_SCM_SIZE, 0, NULL, arg->pool.svc, uuid);
	}
	par_bcast(PAR_COMM_WORLD, &rc, 1, PAR_INT, 0);
	assert_rc_equal(rc, 0);
	par_bcast(PAR_COMM_WORLD, uuid, 16, PAR_CHAR, 0);
	par_bcast(PAR_COMM_WORLD, &arg->pool.svc->rl_nr, sizeof(arg->pool.svc->rl_nr), PAR_CHAR, 0);
	par_bcast(PAR_COMM_WORLD, arg->pool.ranks,
		  sizeof(arg->pool.ranks[0]) * arg->pool.svc->rl_nr, PAR_CHAR, 0);

	/* Check the number of pool service replicas. */
	if (arg->pool.svc->rl_nr < 3) {
		if (arg->myrank == 0)
			print_message(">= 3 pool service replicas needed; ");
		skip = true;
		goto destroy;
	}

	/* Connect to the pool. */
	if (arg->myrank == 0) {
		char	str[37];

		uuid_unparse(uuid, str);
		print_message("connecting to pool\n");
		rc = daos_pool_connect(str, arg->group,
				       DAOS_PC_RW, &poh, NULL /* info */,
				       NULL /* ev */);
	}
	par_bcast(PAR_COMM_WORLD, &rc, 1, PAR_INT, 0);
	assert_rc_equal(rc, 0);
	handle_share(&poh, HANDLE_POOL, arg->myrank, DAOS_HDL_INVAL, 0);

	if (arg->myrank == 0) {
		/* Let other ranks get started. */
		sleep(1);

		print_message("stopping pool service leader\n");
		rc = daos_pool_stop_svc(poh, NULL /* ev */);
		assert_rc_equal(rc, 0);

		/* Verify the connection is still usable. */
		print_message("querying pool info\n");
		memset(&info, 'D', sizeof(info));
		rc = daos_pool_query(poh, NULL /* tgts */, &info,
				     NULL /* properties */,
				     NULL /* ev */);
		assert_rc_equal(rc, 0);
	} else {
		int n = 10000 / arg->rank_size;
		int i;
		uint64_t t_start, t_end, duration = 0;

		t_start = daos_get_ntime();
		/* Generate some concurrent requests. */
		print_message("repeating %d queries: begin\n", n);
		for (i = 0; i < n; i++) {
			memset(&info, 'D', sizeof(info));
			rc = daos_pool_query(poh, NULL /* tgts */, &info,
					     NULL /* properties */,
					     NULL /* ev */);
			assert_rc_equal(rc, 0);
			if (i % 10 == 0) {
				t_end = daos_get_ntime();
				duration = (t_end - t_start) / NSEC_PER_SEC;
				if (duration >= 15)
					break;
			}
		}
		if (duration == 0) {
			t_end = daos_get_ntime();
			duration = (t_end - t_start) / NSEC_PER_SEC;
		}
		print_message("repeating %d queries, duration: %lu seconds end\n",
			      i, duration);
	}

	par_barrier(PAR_COMM_WORLD);

	print_message("disconnecting from pool\n");
	rc = daos_pool_disconnect(poh, NULL /* ev */);
	assert_rc_equal(rc, 0);

destroy:
	if (arg->myrank == 0) {
		if (skip)
			print_message("skipping\n");
		print_message("destroying pool\n");
		rc = dmg_pool_destroy(dmg_config_file,
				      uuid, arg->group, 1);
		assert_rc_equal(rc, 0);
	}
	if (skip)
		skip();
}

static void
mdr_stop_cont_svc(void **argv)
{
	test_arg_t	       *arg = *argv;
	uuid_t			pool_uuid;
	uuid_t			uuid;
	daos_handle_t		poh;
	daos_handle_t		coh;
	char			str[37];
	bool			skip = false;
	int			rc;

	print_message("creating pool\n");
	rc = dmg_pool_create(dmg_config_file, geteuid(), getegid(), arg->group, NULL, MIN_SCM_SIZE,
			     0, NULL, arg->pool.svc, pool_uuid);
	assert_rc_equal(rc, 0);

	if (arg->pool.svc->rl_nr < 3) {
		if (arg->myrank == 0)
			print_message(">= 3 pool service replicas needed; ");
		skip = true;
		goto destroy;
	}

	print_message("connecting to pool\n");
	uuid_unparse(pool_uuid, str);
	rc = daos_pool_connect(str, arg->group,
			       DAOS_PC_RW, &poh, NULL, NULL /* ev */);
	assert_rc_equal(rc, 0);
	print_message("creating container\n");
	rc = daos_cont_create(poh, &uuid, NULL, NULL);
	assert_rc_equal(rc, 0);
	print_message("opening container\n");
	uuid_unparse(uuid, str);
	rc = daos_cont_open(poh, str, DAOS_COO_RW, &coh, NULL, NULL);
	assert_rc_equal(rc, 0);

	print_message("stopping container service leader\n");
	/* Currently, the pool and container services are combined. */
	rc = daos_pool_stop_svc(poh, NULL /* ev */);
	assert_rc_equal(rc, 0);

	print_message("closing container\n");
	rc = daos_cont_close(coh, NULL);
	assert_rc_equal(rc, 0);
	print_message("destroying container\n");
	rc = daos_cont_destroy(poh, str, 1 /* force */, NULL);
	assert_rc_equal(rc, 0);
	print_message("disconnecting from pool\n");
	rc = daos_pool_disconnect(poh, NULL /* ev */);
	assert_rc_equal(rc, 0);

destroy:
	if (arg->myrank == 0) {
		if (skip)
			print_message("skipping\n");
		print_message("destroying pool\n");
		rc = dmg_pool_destroy(dmg_config_file,
				      pool_uuid, arg->group, 1);
		assert_rc_equal(rc, 0);
	}
	if (skip)
		skip();
}

#define MDR_STALE_NSVC    3
#define MDR_STALE_WAIT    150 /* seconds, for a pool service replica to be replaced */
#define MDR_STALE_JOIN    60  /* seconds, for a started rank to join */
#define MDR_STALE_TIMEOUT 120 /* seconds, for the pool query */

/* Get the pool service replicas the MS knows, NULL if that fails. */
static d_rank_list_t *
mdr_get_svc(test_arg_t *arg, uuid_t uuid)
{
	daos_mgmt_pool_info_t *pools;
	d_rank_list_t         *svc    = NULL;
	daos_size_t            npools = 0;
	daos_size_t            i;
	int                    rc;

	rc = dmg_pool_list(dmg_config_file, arg->group, &npools, NULL);
	if (rc != 0 || npools == 0)
		return NULL;
	D_ALLOC_ARRAY(pools, npools);
	if (pools == NULL)
		return NULL;
	rc = dmg_pool_list(dmg_config_file, arg->group, &npools, pools);
	if (rc != 0) {
		D_FREE(pools);
		return NULL;
	}
	for (i = 0; i < npools; i++) {
		if (uuid_compare(pools[i].mgpi_uuid, uuid) != 0)
			continue;
		rc = d_rank_list_dup(&svc, pools[i].mgpi_svc);
		if (rc != 0)
			svc = NULL;
		break;
	}
	clean_pool_info(npools, pools);
	D_FREE(pools);
	return svc;
}

/*
 * The pool service moves to other ranks while a pool handle makes no RPC, and the old
 * replicas come back with the databases they had: they are not replicas any more, and reply
 * -DER_NOTLEADER without a hint. A query on that handle must find the new replicas.
 */
static void
mdr_stale_svc_replicas(void **argv)
{
	test_arg_t       *arg = *argv;
	d_rank_list_t    *svc;
	d_rank_list_t    *svc_new;
	uuid_t            uuid;
	char              str[37];
	char              state[32];
	daos_handle_t     poh;
	daos_pool_info_t *info;
	daos_event_t     *ev;
	const char       *err  = NULL;
	bool              done = false;
	bool              skip = false;
	bool              joined;
	time_t            start;
	int               i;
	int               rc;

	/* the other tests of the group are done in all the processes before ranks are stopped */
	par_barrier(PAR_COMM_WORLD);
	FAULT_INJECTION_REQUIRED();
	if (arg->myrank != 0)
		return;

	/* On the heap: the query is still there if the test gives up waiting for it. */
	D_ALLOC_PTR(info);
	assert_non_null(info);
	D_ALLOC_PTR(ev);
	assert_non_null(ev);
	svc = d_rank_list_alloc(MDR_STALE_NSVC);
	assert_non_null(svc);
	print_message("creating pool\n");
	rc = dmg_pool_create(dmg_config_file, geteuid(), getegid(), arg->group, NULL, MIN_SCM_SIZE,
			     0, NULL, svc, uuid);
	assert_rc_equal(rc, 0);
	uuid_unparse(uuid, str);

	print_message("connecting to pool\n");
	rc = daos_pool_connect(str, arg->group, DAOS_PC_RW, &poh, info, NULL /* ev */);
	assert_rc_equal(rc, 0);

	/* the replicas which are replaced need as many other engines */
	if (svc->rl_nr < MDR_STALE_NSVC || info->pi_nnodes < 2 * MDR_STALE_NSVC) {
		print_message("%d pool service replicas and %d engines needed; ", MDR_STALE_NSVC,
			      2 * MDR_STALE_NSVC);
		skip = true;
		goto destroy;
	}

	/* all the replicas are excluded from the pool, that is more than its RF allows */
	rc = daos_debug_set_params(arg->group, -1, DMG_KEY_FAIL_LOC,
				   DAOS_POOL_TGT_UPDATE_SKIP_RF_CHECK | DAOS_FAIL_ALWAYS, 0, NULL);
	assert_rc_equal(rc, 0);

	for (i = 0; i < svc->rl_nr && err == NULL; i++) {
		d_rank_t rank = svc->rl_ranks[i];

		print_message("stopping rank %u\n", rank);
		rc = dmg_system_stop_rank(dmg_config_file, rank, true /* force */);
		if (rc != 0) {
			err = "failed to stop a rank";
			break;
		}

		/* No assertion while the rank is stopped: it is started again in any case. */
		/*
		 * Only that the rank is gone: the MS may miss the replica which replaces it,
		 * when it gets the two updates of the replicas in the wrong order.
		 */
		svc_new = NULL;
		start   = time(NULL);
		while (time(NULL) - start < MDR_STALE_WAIT) {
			svc_new = mdr_get_svc(arg, uuid);
			if (svc_new != NULL && svc_new->rl_nr > 0 &&
			    !d_rank_in_rank_list(svc_new, rank))
				break;
			d_rank_list_free(svc_new);
			svc_new = NULL;
			sleep(2);
		}
		if (svc_new == NULL)
			err = "pool service replica not replaced";
		else
			print_message("rank %u is not a pool service replica any more (%d s)\n",
				      rank, (int)(time(NULL) - start));
		d_rank_list_free(svc_new);

		print_message("starting rank %u\n", rank);
		rc = dmg_system_start_rank(dmg_config_file, rank);
		if (rc != 0) {
			err = "failed to start a rank";
			break;
		}
		joined = false;
		start  = time(NULL);
		while (!joined && time(NULL) - start < MDR_STALE_JOIN) {
			rc = dmg_system_query_rank_state(dmg_config_file, rank, state,
							 sizeof(state));
			if (rc == 0 && strcasecmp(state, "joined") == 0)
				joined = true;
			else
				sleep(2);
		}
		if (!joined && err == NULL)
			err = "rank did not join";
	}
	if (err != NULL)
		goto destroy;
	/* let the engines started last start the pool service replica they have */
	sleep(10);

	print_message("querying pool info\n");
	rc = daos_event_init(ev, DAOS_HDL_INVAL, NULL);
	assert_rc_equal(rc, 0);
	memset(info, 'D', sizeof(*info));
	rc = daos_pool_query(poh, NULL /* tgts */, info, NULL /* properties */, ev);
	assert_rc_equal(rc, 0);
	for (i = 0; i < MDR_STALE_TIMEOUT && !done; i++) {
		rc = daos_event_test(ev, 1000 * 1000 /* 1 s */, &done);
		assert_rc_equal(rc, 0);
	}
	if (!done) {
		/* The query cannot be cancelled: leave it, with the event, the handle and the
		 * pool it uses.
		 */
		print_message("pool query not done in %d seconds, pool %s is left\n",
			      MDR_STALE_TIMEOUT, str);
		d_rank_list_free(svc);
		fail_msg("pool query hangs with stale pool service replicas");
	}
	print_message("pool query done in %d seconds: %d\n", i, ev->ev_error);
	if (ev->ev_error != 0)
		err = "pool query failed";
	rc = daos_event_fini(ev);
	assert_rc_equal(rc, 0);

destroy:
	print_message("disconnecting from pool\n");
	rc = daos_pool_disconnect(poh, NULL /* ev */);
	if (rc != 0 && err == NULL)
		err = "failed to disconnect from the pool";
	if (skip)
		print_message("skipping\n");
	print_message("destroying pool\n");
	rc = dmg_pool_destroy(dmg_config_file, uuid, arg->group, 1);
	if (rc != 0 && err == NULL)
		err = "failed to destroy the pool";
	d_rank_list_free(svc);
	D_FREE(ev);
	D_FREE(info);
	if (err != NULL)
		fail_msg("%s", err);
	if (skip)
		skip();
}

static int
mdr_fi_teardown(void **argv)
{
	test_arg_t *arg = *argv;
	int         rc  = 0;

	/* only the process which set it */
	if (arg->myrank == 0)
		rc = daos_debug_set_params(arg->group, -1, DMG_KEY_FAIL_LOC, 0, 0, NULL);
	return rc != 0 ? rc : test_case_teardown(argv);
}

static const struct CMUnitTest mdr_tests[] = {
    {"MDR1: stop pool service leader", mdr_stop_pool_svc, NULL, test_case_teardown},
    {"MDR2: stop container service leader", mdr_stop_cont_svc, NULL, test_case_teardown},
    {"MDR3: pool service moved away from its replicas", mdr_stale_svc_replicas, NULL,
     mdr_fi_teardown},
};

static int
setup(void **state)
{
	return test_setup(state, SETUP_EQ, false, DEFAULT_POOL_SIZE, 0, NULL);
}

int
run_daos_md_replication_test(int rank, int size)
{
	int rc;

	rc = cmocka_run_group_tests_name("DAOS_MD_Replication", mdr_tests,
					 setup, test_teardown);
	par_barrier(PAR_COMM_WORLD);
	return rc;
}
