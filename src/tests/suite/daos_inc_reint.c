/**
 * (C) Copyright 2025-2026 Hewlett Packard Enterprise Development LP
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
/**
 * This file is for incremental reintegration test.
 *
 * tests/suite/daos_inc_reint.c
 *
 *
 */
#define D_LOGFAC DD_FAC(tests)

#include <unistd.h>
#include <pthread.h>

#include "daos_test.h"
#include <daos_prop.h>
#include <daos/pool.h>
#include <daos/mgmt.h>
#include <daos/container.h>

/*
 * Whether the pools of this suite are enabled for the incremental reintegration. Only a pool
 * which is enabled is reintegrated in the mode incremental, and nothing enables a pool yet:
 * the cases which reintegrate in that mode are skipped until the tests can enable their pool.
 */
static bool ir_pool_enabled;

#define IR_ENABLED_OR_SKIP()                                                                       \
	do {                                                                                       \
		if (!ir_pool_enabled) {                                                            \
			print_message("IR: the pool is not enabled for the incremental "           \
				      "reintegration: skipping\n");                                \
			skip();                                                                    \
		}                                                                                  \
	} while (0)

static void
ir_cont_create(test_arg_t *arg, struct test_cont *cont)
{
	struct test_pool *pool = &arg->pool;
	int               rc;

	print_message("IR: creating container ...\n");

	rc = daos_cont_create(pool->poh, &cont->uuid, NULL, NULL);
	assert_rc_equal(rc, 0);

	uuid_unparse_upper(cont->uuid, cont->label);

	rc = daos_cont_open(pool->poh, cont->label, DAOS_COO_RW, &cont->coh, NULL, NULL);
	assert_rc_equal(rc, 0);

	print_message("IR: created container " DF_UUID "\n", DP_UUID(cont->uuid));
}

static void
ir_cont_destroy(test_arg_t *arg, struct test_cont *cont)
{
	int rc;

	print_message("IR: destroying container " DF_UUID "\n", DP_UUID(cont->uuid));

	if (daos_handle_is_valid(cont->coh)) {
		rc = daos_cont_close(cont->coh, NULL);
		assert_rc_equal(rc, 0);
		cont->coh = DAOS_HDL_INVAL;
	}

	rc = daos_cont_destroy(arg->pool.poh, cont->label, 0, NULL);
	assert_rc_equal(rc, 0);

	print_message("IR: destroyed container " DF_UUID "\n", DP_UUID(cont->uuid));
}

static void
ir_rank_exclude(test_arg_t *arg, d_rank_t rank)
{
	/* Sleep for a while for cont IV before excluding the rank. */
	sleep(5);

	print_message("IR: excluding rank %d\n", rank);

	rebuild_single_pool_rank(arg, rank, true);

	print_message("IR: excluded rank %d\n", rank);
}

static int
ir_rank_restart(test_arg_t *arg, d_rank_t rank, uint64_t fail_loc)
{
	int rc;
	int i;

	/* Sleep for a while for cont IV before restarting the rank. */
	sleep(5);

	print_message("IR: restarting rank %d\n", rank);

	rc = ctl_system_start_rank(arg->dmg_config, rank);
	if (rc != 0) {
		print_message("IR: fail to restart rank %d: " DF_RC "\n", rank, DP_RC(rc));
		return rc;
	}

	sleep(10);

	if (fail_loc != 0) {
		for (i = 0; i < 10; i++) {
			rc = daos_debug_set_params(arg->group, -1, DMG_KEY_FAIL_LOC, fail_loc, 0,
						   NULL);
			if (rc == 0 || (rc != -DER_TIMEDOUT && rc != -DER_CANCELED))
				break;

			sleep(2);
		}
	}

	print_message("IR: restarted rank %d\n", rank);

	return rc;
}

static int
ir_rank_reint(test_arg_t *arg, d_rank_t rank)
{
	int rc;

	rc = ir_rank_restart(arg, rank, 0);
	if (rc != 0)
		return rc;

	print_message("IR: reintegrating rank %d\n", rank);

	rc = ctl_pool_reintegrate(arg->dmg_config, arg->pool.pool_uuid, arg->group, rank, -1);
	if (rc != 0) {
		print_message("IR: fail to reintegrate rank %d: " DF_RC "\n", rank, DP_RC(rc));
		return rc;
	}

	test_rebuild_wait(&arg, 1);
	print_message("IR: reintegrated rank %d\n", rank);

	return 0;
}

struct ir_reint_args {
	test_arg_t *ira_arg;
	d_rank_t    ira_rank;
	int         ira_rc;
};

/*
 * Only run the dmg command (as external process) in the thread, then the caller thread can
 * trigger RPC in parallel without the restriction of sending RPC from forked child process.
 */
static void *
ir_reint_thread(void *data)
{
	struct ir_reint_args *ira = data;
	test_arg_t           *arg = ira->ira_arg;

	ira->ira_rc = ctl_pool_reintegrate(arg->dmg_config, arg->pool.pool_uuid, arg->group,
					   ira->ira_rank, -1);

	return NULL;
}

static void
inc_reint1(void **state)
{
	test_arg_t       *arg      = *state;
	struct test_pool *pool     = &arg->pool;
	struct test_cont  conts[7] = {0};
	int               rc;
	int               i;

	FAULT_INJECTION_REQUIRED();
	IR_ENABLED_OR_SKIP();

	print_message("INC_REINT1: verify container recovery for incremental reintegration\n");

	for (i = 0; i < 5; i++)
		ir_cont_create(arg, &conts[i]);

	ir_rank_exclude(arg, 1);

	for (i = 5; i < 7; i++)
		ir_cont_create(arg, &conts[i]);

	for (i = 1; i < 5; i += 2)
		ir_cont_destroy(arg, &conts[i]);

	/*
	 * Now, the left containers are: 0, 2, 4, 5, 6. When we incrementally reintegrate former
	 * excluded rank, it is expected to create cont_5 & cont_6, then destroy cont_1 & cont_3.
	 */
	print_message("Incrementally reintegrate rank 1 for pool " DF_UUID "\n",
		      DP_UUID(pool->pool_uuid));

	rc = ir_rank_reint(arg, 1);
	assert_rc_equal(rc, 0);

	test_verify_cont(arg, pool, conts, 7);
}

static void
inc_reint2(void **state)
{
	test_arg_t       *arg      = *state;
	struct test_pool *pool     = &arg->pool;
	struct test_cont  conts[5] = {0};
	int               rc;
	int               i;

	FAULT_INJECTION_REQUIRED();
	IR_ENABLED_OR_SKIP();

	print_message("INC_REINT2: container recovery for empty pool\n");

	for (i = 0; i < 5; i++)
		ir_cont_create(arg, &conts[i]);

	ir_rank_exclude(arg, 1);

	for (i = 0; i < 5; i++)
		ir_cont_destroy(arg, &conts[i]);

	print_message("Incrementally reintegrate rank 1 for pool " DF_UUID "\n",
		      DP_UUID(pool->pool_uuid));

	rc = ir_rank_reint(arg, 1);
	assert_rc_equal(rc, 0);

	test_verify_cont(arg, pool, conts, 5);
}

static void
inc_reint3(void **state)
{
	test_arg_t       *arg   = *state;
	struct test_pool *pool  = &arg->pool;
	struct test_cont *conts = NULL;
	int               rc;
	int               i;

	FAULT_INJECTION_REQUIRED();
	IR_ENABLED_OR_SKIP();

	print_message("INC_REINT3: recovery for the pool with huge amount of containers\n");

	D_ALLOC_ARRAY(conts, 256);
	assert_non_null(conts);

	ir_cont_create(arg, &conts[0]);

	ir_rank_exclude(arg, 1);

	for (i = 1; i < 256; i++)
		ir_cont_create(arg, &conts[i]);

	print_message("Incrementally reintegrate rank 1 for pool " DF_UUID "\n",
		      DP_UUID(pool->pool_uuid));

	rc = ir_rank_reint(arg, 1);
	assert_rc_equal(rc, 0);

	test_verify_cont(arg, pool, conts, 256);
	D_FREE(conts);
}

static void
ir_race(test_arg_t *arg, bool create)
{
	struct test_pool    *pool     = &arg->pool;
	struct test_cont     conts[3] = {0};
	struct ir_reint_args ira      = {.ira_arg = arg, .ira_rank = 1};
	pthread_t            thread;
	int                  rc;
	int                  i;

	for (i = 0; i < 2; i++)
		ir_cont_create(arg, &conts[i]);

	ir_rank_exclude(arg, 1);

	/*
	 * With DAOS_POOL_REINT_SLOW, the container recovery on the rank to be reintegrated will
	 * be blocked for about 6 seconds after the PS leader collected the containers list.
	 */
	rc = ir_rank_restart(arg, 1, DAOS_POOL_REINT_SLOW | DAOS_FAIL_ALWAYS);
	assert_rc_equal(rc, 0);

	print_message("IR: async reintegrating rank 1\n");

	rc = pthread_create(&thread, NULL, ir_reint_thread, &ira);
	assert_int_equal(rc, 0);

	/* Wait for the reintegration to be blocked inside above time window. */
	sleep(3);

	/*
	 * Create or destroy container to race with the inflight container recovery. That makes
	 * the containers list on the rank to be reintegrated to be stale, then the incremental
	 * reintegration will internally repeat to handle the race.
	 */
	if (create)
		ir_cont_create(arg, &conts[2]);
	else
		ir_cont_destroy(arg, &conts[1]);

	rc = pthread_join(thread, NULL);
	assert_int_equal(rc, 0);
	assert_rc_equal(ira.ira_rc, 0);

	rc = daos_debug_set_params(arg->group, -1, DMG_KEY_FAIL_LOC, 0, 0, NULL);
	assert_rc_equal(rc, 0);

	test_rebuild_wait(&arg, 1);
	print_message("IR: reintegrated rank 1\n");

	test_verify_cont(arg, pool, conts, 3);
}

static void
inc_reint4(void **state)
{
	test_arg_t *arg = *state;

	FAULT_INJECTION_REQUIRED();
	IR_ENABLED_OR_SKIP();

	print_message("INC_REINT4: race between container recovery and container create\n");

	ir_race(arg, true);
}

static void
inc_reint5(void **state)
{
	test_arg_t *arg = *state;

	FAULT_INJECTION_REQUIRED();
	IR_ENABLED_OR_SKIP();

	print_message("INC_REINT5: race between container recovery and container destroy\n");

	ir_race(arg, false);
}

/*
 * Data tests of the incremental reintegration: replicated objects with one single value per
 * dkey, verified on every replica.
 */
#define IR_OBJ_NR      32
/* Seconds for the global stable epoch of a container to pass what was just written. */
#define IR_STABLE_WAIT 50

/*
 * The data tests are for one client: only client rank 0 runs the tests of this suite, while
 * the setup of a data test creates its pool together with the other clients, and
 * test_runnable_or_skip() talks to them. With more than one client the data tests are
 * skipped, before a pool is created.
 */
static int ir_client_nr = 1;

#define IR_ONE_CLIENT_OR_SKIP()                                                                    \
	do {                                                                                       \
		if (ir_client_nr > 1) {                                                            \
			print_message("IR: a test for one client, %d clients: skipping\n",         \
				      ir_client_nr);                                               \
			skip();                                                                    \
		}                                                                                  \
	} while (0)

struct ir_objs {
	daos_handle_t io_coh;
	daos_obj_id_t io_oids[IR_OBJ_NR];
	/* 0 for none */
	daos_epoch_t  io_snap;
};

static void
ir_iod_set(char *key, char *val, d_iov_t *dkey, daos_iod_t *iod, d_iov_t *sg_iov, d_sg_list_t *sgl)
{
	memset(iod, 0, sizeof(*iod));
	d_iov_set(dkey, key, 1);
	d_iov_set(&iod->iod_name, "k", 1);
	iod->iod_nr   = 1;
	iod->iod_type = DAOS_IOD_SINGLE;
	d_iov_set(sg_iov, val, 1);
	sgl->sg_nr     = 1;
	sgl->sg_nr_out = 0;
	sgl->sg_iovs   = sg_iov;
}

/* Write the value key - 'A' + 'a' to dkey \a key (one byte) of all the objects. */
static void
ir_objs_update(struct ir_objs *objs, char key)
{
	char          val = key - 'A' + 'a';
	daos_handle_t oh;
	d_iov_t       dkey;
	d_iov_t       sg_iov;
	d_sg_list_t   sgl;
	daos_iod_t    iod;
	int           i;
	int           rc;

	for (i = 0; i < IR_OBJ_NR; i++) {
		rc = daos_obj_open(objs->io_coh, objs->io_oids[i], DAOS_OO_RW, &oh, NULL);
		assert_rc_equal(rc, 0);
		ir_iod_set(&key, &val, &dkey, &iod, &sg_iov, &sgl);
		iod.iod_size = 1;
		rc           = daos_obj_update(oh, DAOS_TX_NONE, 0, &dkey, 1, &iod, &sgl, NULL);
		assert_rc_equal(rc, 0);
		rc = daos_obj_close(oh, NULL);
		assert_rc_equal(rc, 0);
	}
}

/* Set (or clear, with 0) a fail_loc and its value on \a rank, -1 for all the ranks. */
static void
ir_fail_loc_set(test_arg_t *arg, d_rank_t rank, uint64_t fail_loc, uint64_t fail_value)
{
	int rc;

	/* The fail value is set together with the fail_loc, as its extra value. */
	rc = daos_debug_set_params(arg->group, rank, DMG_KEY_FAIL_LOC, fail_loc, fail_value, NULL);
	assert_rc_equal(rc, 0);
}

/* Exclude \a rank from the pool, its engine keeps running. */
static void
ir_pool_exclude(test_arg_t *arg, d_rank_t rank)
{
	int rc;

	print_message("IR: excluding rank %u from the pool\n", rank);
	rc = ctl_pool_exclude(arg->dmg_config, arg->pool.pool_uuid, arg->group, rank, -1);
	assert_rc_equal(rc, 0);
}

static void
ir_pool_reint(test_arg_t *arg, d_rank_t rank)
{
	int rc;

	print_message("IR: reintegrating rank %u\n", rank);
	rc = ctl_pool_reintegrate(arg->dmg_config, arg->pool.pool_uuid, arg->group, rank, -1);
	assert_rc_equal(rc, 0);
}

/* The index of the array record which the helpers below read and write. */
static uint64_t ir_rx_idx;

/* An akey of one byte of dkey \a dkey: a single value of one byte, or one record at ir_rx_idx. */
static void
ir_ak_iod_set(char *dkey_c, char *akey_c, bool array, char *val, d_iov_t *dkey, daos_iod_t *iod,
	      daos_recx_t *recx, d_iov_t *sg_iov, d_sg_list_t *sgl)
{
	memset(iod, 0, sizeof(*iod));
	d_iov_set(dkey, dkey_c, 1);
	d_iov_set(&iod->iod_name, akey_c, 1);
	iod->iod_nr = 1;
	if (array) {
		recx->rx_idx   = ir_rx_idx;
		recx->rx_nr    = 1;
		iod->iod_type  = DAOS_IOD_ARRAY;
		iod->iod_recxs = recx;
	} else {
		iod->iod_type = DAOS_IOD_SINGLE;
	}
	d_iov_set(sg_iov, val, 1);
	sgl->sg_nr     = 1;
	sgl->sg_nr_out = 0;
	sgl->sg_iovs   = sg_iov;
}

/* Write \a val to akey \a akey of dkey \a dkey of all the objects. */
static void
ir_ak_update(struct ir_objs *objs, char dkey_c, char akey_c, bool array, char val)
{
	daos_handle_t oh;
	d_iov_t       dkey;
	d_iov_t       sg_iov;
	d_sg_list_t   sgl;
	daos_iod_t    iod;
	daos_recx_t   recx;
	int           i;
	int           rc;

	for (i = 0; i < IR_OBJ_NR; i++) {
		rc = daos_obj_open(objs->io_coh, objs->io_oids[i], DAOS_OO_RW, &oh, NULL);
		assert_rc_equal(rc, 0);
		ir_ak_iod_set(&dkey_c, &akey_c, array, &val, &dkey, &iod, &recx, &sg_iov, &sgl);
		iod.iod_size = 1;
		rc           = daos_obj_update(oh, DAOS_TX_NONE, 0, &dkey, 1, &iod, &sgl, NULL);
		assert_rc_equal(rc, 0);
		rc = daos_obj_close(oh, NULL);
		assert_rc_equal(rc, 0);
	}
}

/*
 * Read akey \a akey of dkey \a dkey of all the objects from each of their replicas at the
 * head. Return the number of reads from \a rank which are not \a val, and in \a others the
 * number of those from the other ranks.
 */
static int
ir_ak_verify(struct ir_objs *objs, char dkey_c, char akey_c, bool array, char val, d_rank_t rank,
	     int *others, daos_epoch_t epoch)
{
	daos_handle_t           th = DAOS_TX_NONE;
	struct daos_obj_layout *layout;
	daos_handle_t           oh;
	d_iov_t                 dkey;
	d_iov_t                 sg_iov;
	d_sg_list_t             sgl;
	daos_iod_t              iod;
	daos_recx_t             recx;
	int                     bad = 0;
	int                     i, s;
	int                     rc;

	*others = 0;
	if (epoch != 0) {
		rc = daos_tx_open_snap(objs->io_coh, epoch, &th, NULL);
		assert_rc_equal(rc, 0);
	}
	for (i = 0; i < IR_OBJ_NR; i++) {
		rc = daos_obj_layout_get(objs->io_coh, objs->io_oids[i], &layout);
		assert_rc_equal(rc, 0);
		rc = daos_obj_open(objs->io_coh, objs->io_oids[i], DAOS_OO_RO, &oh, NULL);
		assert_rc_equal(rc, 0);

		for (s = 0; s < layout->ol_shards[0]->os_replica_nr; s++) {
			d_rank_t r   = layout->ol_shards[0]->os_shard_loc[s].sd_rank;
			char     got = 0;

			/* At an epoch: only what the rank has there is of interest. */
			if (epoch != 0 && r != rank)
				continue;

			daos_fail_value_set(s);
			daos_fail_loc_set(DAOS_OBJ_SPECIAL_SHARD | DAOS_FAIL_ALWAYS);
			ir_ak_iod_set(&dkey_c, &akey_c, array, &got, &dkey, &iod, &recx, &sg_iov,
				      &sgl);
			iod.iod_size = array ? 1 : DAOS_REC_ANY;
			rc           = daos_obj_fetch(oh, th, 0, &dkey, 1, &iod, &sgl, NULL, NULL);
			daos_fail_loc_set(0);
			if (rc == 0 && got == val)
				continue;

			if (r == rank)
				bad++;
			else
				(*others)++;
			if (epoch != 0)
				continue;
			print_message("IR: " DF_OID " shard %d rank %u dkey %c akey %c: value "
				      "'%c' (%d) for '%c', " DF_RC "\n",
				      DP_OID(objs->io_oids[i]), s, r, dkey_c, akey_c,
				      got != 0 ? got : '-', got, val, DP_RC(rc));
		}

		rc = daos_obj_close(oh, NULL);
		assert_rc_equal(rc, 0);
		daos_obj_layout_free(layout);
	}
	if (epoch != 0) {
		rc = daos_tx_close(th, NULL);
		assert_rc_equal(rc, 0);
	}

	return bad;
}

/* The index of the replica of \a oid on \a rank, -1 if it has none. */
static int
ir_oid_shard_of_rank(daos_handle_t coh, daos_obj_id_t oid, d_rank_t rank)
{
	struct daos_obj_layout *layout;
	int                     shard = -1;
	int                     i;
	int                     rc;

	rc = daos_obj_layout_get(coh, oid, &layout);
	assert_rc_equal(rc, 0);
	for (i = 0; i < layout->ol_shards[0]->os_replica_nr; i++) {
		if (layout->ol_shards[0]->os_shard_loc[i].sd_rank == rank)
			shard = i;
	}
	daos_obj_layout_free(layout);

	return shard;
}

/* Count what \a rank returns for akey b of dkey \a dkey_c, at \a epoch (0 for the head). */
static void
ir_ak_count(struct ir_objs *objs, char dkey_c, bool array, d_rank_t rank, daos_epoch_t epoch,
	    const char *what, int *n_p, int *o_p)
{
	int others;
	int n;
	int o;

	n = IR_OBJ_NR - ir_ak_verify(objs, dkey_c, 'b', array, 'n', rank, &others, epoch);
	o = IR_OBJ_NR - ir_ak_verify(objs, dkey_c, 'b', array, 'o', rank, &others, epoch);
	print_message("IR: %s: dkey %c akey b from rank %u %s: 'n' %d, 'o' %d, of %d objects\n",
		      what, dkey_c, rank, epoch != 0 ? "at the mark" : "at the head", n, o,
		      IR_OBJ_NR);
	if (n_p != NULL)
		*n_p = n;
	if (o_p != NULL)
		*o_p = o;
}

/* The records of a big array: more than the migration handles inline. */
#define IR_BIG_NR 3000

static void
ir_ak_update_ext(struct ir_objs *objs, char dkey_c, char akey_c, uint64_t idx, int nr, char val);

enum ir_read_res {
	IR_RD_VAL,   /* the value which is asked for */
	IR_RD_EMPTY, /* no value */
	IR_RD_OTHER, /* another value */
	IR_RD_ERR,   /* the fetch failed */
	IR_RD_NR,
};

static enum ir_read_res
ir_read1(struct ir_objs *objs, int i, char dkey_c, char akey_c, bool array, int shard,
	 daos_epoch_t epoch, char val);

/*
 * Read akey \a akey_c of every object from shard 1 at \a epoch and sort the reads: the
 * value \a val, nothing (with success), another value, an error.
 */
static void
ir_rd_count(struct ir_objs *objs, char dkey_c, char akey_c, bool array, daos_epoch_t epoch,
	    char val, const char *what, int *cnt)
{
	int i;

	memset(cnt, 0, sizeof(*cnt) * IR_RD_NR);
	for (i = 0; i < IR_OBJ_NR; i++)
		cnt[ir_read1(objs, i, dkey_c, akey_c, array, 1, epoch, val)]++;
	print_message("IR: %s: dkey %c akey %c from shard 1 at " DF_X64 ": '%c' %d, nothing %d, "
		      "another value %d, error %d\n",
		      what, dkey_c, akey_c, epoch, val, cnt[IR_RD_VAL], cnt[IR_RD_EMPTY],
		      cnt[IR_RD_OTHER], cnt[IR_RD_ERR]);
}

static void
ir_sr_update(struct ir_objs *objs, char dkey_c, char akey_c, bool array, char val, bool big)
{
	if (array && big)
		ir_ak_update_ext(objs, dkey_c, akey_c, 0, IR_BIG_NR, val);
	else
		ir_ak_update(objs, dkey_c, akey_c, array, val);
}

/* The objects of which rank 1 has replica 1: that shard index is its spare when it is excluded. */
static void
ir_objs_select_r1(test_arg_t *arg, struct ir_objs *objs)
{
	daos_obj_id_t oid;
	int           tried = 0;
	int           nr    = 0;

	memset(objs, 0, sizeof(*objs));
	objs->io_coh = arg->coh;
	while (nr < IR_OBJ_NR) {
		assert_true(++tried <= IR_OBJ_NR * 512);
		oid = daos_test_oid_gen(arg->coh, OC_RP_3G1, 0, 0, arg->myrank);
		if (ir_oid_shard_of_rank(arg->coh, oid, 1) != 1)
			continue;
		objs->io_oids[nr++] = oid;
	}
}

/* Punch akey \a akey_c of dkey \a dkey_c of all the objects. */
static void
ir_ak_punch(struct ir_objs *objs, char dkey_c, char akey_c)
{
	daos_handle_t oh;
	d_iov_t       dkey;
	d_iov_t       akey;
	int           i;
	int           rc;

	d_iov_set(&dkey, &dkey_c, 1);
	d_iov_set(&akey, &akey_c, 1);
	for (i = 0; i < IR_OBJ_NR; i++) {
		rc = daos_obj_open(objs->io_coh, objs->io_oids[i], DAOS_OO_RW, &oh, NULL);
		assert_rc_equal(rc, 0);
		rc = daos_obj_punch_akeys(oh, DAOS_TX_NONE, 0, &dkey, 1, &akey, NULL);
		assert_rc_equal(rc, 0);
		rc = daos_obj_close(oh, NULL);
		assert_rc_equal(rc, 0);
	}
}

/* What every replica is to return: \a ie_val of an akey at \a ie_epoch, 0 for no value / the head.
 */
struct ir_expect {
	char         ie_dkey;
	char         ie_akey;
	bool         ie_array;
	uint64_t     ie_idx;
	daos_epoch_t ie_epoch;
	char         ie_val;
};

/*
 * Read what \a exp tells from every replica of all the objects. Return the number of wrong
 * reads, in \a on_r1 those of them from rank 1.
 */
static int
ir_expect_check(struct ir_objs *objs, struct ir_expect *exp, int nr, const char *what, int *on_r1)
{
	struct daos_obj_layout *layout;
	daos_handle_t           oh;
	daos_handle_t           th;
	d_iov_t                 dkey;
	d_iov_t                 sg_iov;
	d_sg_list_t             sgl;
	daos_iod_t              iod;
	daos_recx_t             recx;
	int                     bad = 0;
	int                     shown;
	int                     e, i, s;
	int                     rc;

	*on_r1 = 0;
	for (e = 0; e < nr; e++) {
		int bad_e = 0;
		int r1_e  = 0;

		shown = 0;
		th    = DAOS_TX_NONE;
		if (exp[e].ie_epoch != 0) {
			rc = daos_tx_open_snap(objs->io_coh, exp[e].ie_epoch, &th, NULL);
			assert_rc_equal(rc, 0);
		}
		for (i = 0; i < IR_OBJ_NR; i++) {
			rc = daos_obj_layout_get(objs->io_coh, objs->io_oids[i], &layout);
			assert_rc_equal(rc, 0);
			rc = daos_obj_open(objs->io_coh, objs->io_oids[i], DAOS_OO_RO, &oh, NULL);
			assert_rc_equal(rc, 0);
			for (s = 0; s < layout->ol_shards[0]->os_replica_nr; s++) {
				d_rank_t r   = layout->ol_shards[0]->os_shard_loc[s].sd_rank;
				char     got = 0;

				ir_rx_idx = exp[e].ie_idx;
				ir_ak_iod_set(&exp[e].ie_dkey, &exp[e].ie_akey, exp[e].ie_array,
					      &got, &dkey, &iod, &recx, &sg_iov, &sgl);
				ir_rx_idx    = 0;
				iod.iod_size = DAOS_REC_ANY;
				daos_fail_value_set(s);
				daos_fail_loc_set(DAOS_OBJ_SPECIAL_SHARD | DAOS_FAIL_ALWAYS);
				rc = daos_obj_fetch(oh, th, 0, &dkey, 1, &iod, &sgl, NULL, NULL);
				daos_fail_loc_set(0);
				if (rc == 0 && iod.iod_size == 0)
					got = 0;
				if (rc == 0 && got == exp[e].ie_val)
					continue;

				bad_e++;
				if (r == 1)
					r1_e++;
				if (shown++ < 3)
					print_message(
					    "IR: %s: " DF_OID " shard %d rank %u dkey %c "
					    "akey %c[" DF_U64 "] at " DF_X64 ": '%c' (%d) "
					    "for '%c', " DF_RC "\n",
					    what, DP_OID(objs->io_oids[i]), s, r, exp[e].ie_dkey,
					    exp[e].ie_akey, exp[e].ie_idx, exp[e].ie_epoch,
					    got != 0 ? got : '-', got,
					    exp[e].ie_val != 0 ? exp[e].ie_val : '-', DP_RC(rc));
			}
			rc = daos_obj_close(oh, NULL);
			assert_rc_equal(rc, 0);
			daos_obj_layout_free(layout);
		}
		if (exp[e].ie_epoch != 0) {
			rc = daos_tx_close(th, NULL);
			assert_rc_equal(rc, 0);
		}
		if (bad_e != 0)
			print_message("IR: %s: dkey %c akey %c[" DF_U64 "] at " DF_X64 " for '%c': "
				      "%d wrong reads, %d of them from rank 1\n",
				      what, exp[e].ie_dkey, exp[e].ie_akey, exp[e].ie_idx,
				      exp[e].ie_epoch, exp[e].ie_val != 0 ? exp[e].ie_val : '-',
				      bad_e, r1_e);
		bad += bad_e;
		*on_r1 += r1_e;
	}
	print_message("IR: RESULT: %s: %d wrong reads, %d of them from rank 1\n", what, bad,
		      *on_r1);

	return bad;
}

/* Write \a val to \a nr records from index \a idx of an array akey of all the objects. */
static void
ir_ak_update_ext(struct ir_objs *objs, char dkey_c, char akey_c, uint64_t idx, int nr, char val)
{
	daos_handle_t oh;
	d_iov_t       dkey;
	d_iov_t       sg_iov;
	d_sg_list_t   sgl;
	daos_iod_t    iod;
	daos_recx_t   recx;
	char         *buf;
	int           i;
	int           rc;

	D_ALLOC(buf, nr);
	assert_non_null(buf);
	memset(buf, val, nr);
	for (i = 0; i < IR_OBJ_NR; i++) {
		rc = daos_obj_open(objs->io_coh, objs->io_oids[i], DAOS_OO_RW, &oh, NULL);
		assert_rc_equal(rc, 0);
		ir_ak_iod_set(&dkey_c, &akey_c, true, buf, &dkey, &iod, &recx, &sg_iov, &sgl);
		recx.rx_idx  = idx;
		recx.rx_nr   = nr;
		iod.iod_size = 1;
		d_iov_set(&sg_iov, buf, nr);
		rc = daos_obj_update(oh, DAOS_TX_NONE, 0, &dkey, 1, &iod, &sgl, NULL);
		assert_rc_equal(rc, 0);
		rc = daos_obj_close(oh, NULL);
		assert_rc_equal(rc, 0);
	}
	D_FREE(buf);
}

/* Punch all the objects. */
static void
ir_objs_punch(struct ir_objs *objs)
{
	daos_handle_t oh;
	int           i;
	int           rc;

	for (i = 0; i < IR_OBJ_NR; i++) {
		rc = daos_obj_open(objs->io_coh, objs->io_oids[i], DAOS_OO_RW, &oh, NULL);
		assert_rc_equal(rc, 0);
		rc = daos_obj_punch(oh, DAOS_TX_NONE, 0, NULL);
		assert_rc_equal(rc, 0);
		rc = daos_obj_close(oh, NULL);
		assert_rc_equal(rc, 0);
	}
}

/* Akey \a akey_c of dkey K (single values) and L (arrays) is \a val at \a epoch. */
static void
ir_kl_expect(struct ir_expect *exp, int *nr, daos_epoch_t epoch, char akey_c, char val)
{
	exp[(*nr)++] = (struct ir_expect){'K', akey_c, false, 0, epoch, val};
	exp[(*nr)++] = (struct ir_expect){'L', akey_c, true, 0, epoch, val};
}

static void
ir_kl_update(struct ir_objs *objs, char akey_c, char val)
{
	ir_ak_update(objs, 'K', akey_c, false, val);
	ir_ak_update(objs, 'L', akey_c, true, val);
}

/* The version of the pool map. */
static uint32_t
ir_map_ver(test_arg_t *arg)
{
	daos_pool_info_t info = {0};
	int              rc;

	rc = test_pool_get_info(arg, &info, NULL);
	assert_rc_equal(rc, 0);
	return info.pi_map_ver;
}

/*
 * Wait for the rebuild of pool map version \a ver, or of a later one, to end, with or without
 * an error. Return its error.
 */
static int
ir_rebuild_wait_ver(test_arg_t *arg, uint32_t ver)
{
	daos_pool_info_t info = {.pi_bits = DPI_REBUILD_STATUS};
	int              i;
	int              rc;

	for (i = 0; i < 300; i++) {
		rc = test_pool_get_info(arg, &info, NULL);
		assert_rc_equal(rc, 0);
		if (info.pi_rebuild_st.rs_version >= ver &&
		    (info.pi_rebuild_st.rs_errno != 0 ||
		     info.pi_rebuild_st.rs_state == DRS_COMPLETED)) {
			print_message("IR: the rebuild of version %u (asked for %u) ended after %d "
				      "seconds: state %d, " DF_RC "\n",
				      info.pi_rebuild_st.rs_version, ver, i,
				      info.pi_rebuild_st.rs_state,
				      DP_RC(info.pi_rebuild_st.rs_errno));
			return info.pi_rebuild_st.rs_errno;
		}
		sleep(1);
	}
	fail_msg("no rebuild of version %u in 300 seconds", ver);
	return 0;
}

/* Wait until no rebuild runs and the pool map does not change any more. */
static void
ir_rebuild_quiesce(test_arg_t *arg)
{
	uint32_t ver;
	int      i;

	/* At most ten rounds: what follows from a failed rebuild is a few tasks. */
	for (i = 0; i < 10; i++) {
		ver = ir_map_ver(arg);
		test_rebuild_wait(&arg, 1);
		sleep(15);
		test_rebuild_wait(&arg, 1);
		if (ver == ir_map_ver(arg))
			return;
	}
	fail_msg("the pool map still changes after %d rounds of rebuild", i);
}

/* The number of targets of \a rank which are UPIN, and in \a total the number it has. */
static int
ir_rank_upin(test_arg_t *arg, d_rank_t rank, int *total)
{
	daos_pool_info_t   info = {0};
	daos_target_info_t tinfo;
	int                upin = 0;
	int                t;
	int                rc;

	rc = test_pool_get_info(arg, &info, NULL);
	assert_rc_equal(rc, 0);
	*total = info.pi_ntargets / info.pi_nnodes;
	for (t = 0; t < *total; t++) {
		rc = daos_pool_query_target(arg->pool.poh, t, rank, &tinfo, NULL);
		assert_rc_equal(rc, 0);
		if (tinfo.ta_state == DAOS_TS_UP_IN)
			upin++;
	}
	return upin;
}

/* The number of the objects of which \a rank has shard \a shard. */
static int
ir_objs_on_rank(struct ir_objs *objs, d_rank_t rank, int shard)
{
	int nr = 0;
	int i;

	for (i = 0; i < IR_OBJ_NR; i++) {
		if (ir_oid_shard_of_rank(objs->io_coh, objs->io_oids[i], rank) == shard)
			nr++;
	}
	return nr;
}

/* Write akey \a akey_c of object \a i in a transaction: return the epoch of its commit. */
static daos_epoch_t
ir_tx_write(struct ir_objs *objs, int i, char dkey_c, char akey_c, bool array, char val)
{
	daos_handle_t oh;
	daos_handle_t th;
	daos_epoch_t  epoch;
	d_iov_t       dkey;
	d_iov_t       sg_iov;
	d_sg_list_t   sgl;
	daos_iod_t    iod;
	daos_recx_t   recx;
	int           rc;

	rc = daos_tx_open(objs->io_coh, &th, 0, NULL);
	assert_rc_equal(rc, 0);
	rc = daos_obj_open(objs->io_coh, objs->io_oids[i], DAOS_OO_RW, &oh, NULL);
	assert_rc_equal(rc, 0);
	ir_ak_iod_set(&dkey_c, &akey_c, array, &val, &dkey, &iod, &recx, &sg_iov, &sgl);
	iod.iod_size = 1;
	rc           = daos_obj_update(oh, th, 0, &dkey, 1, &iod, &sgl, NULL);
	assert_rc_equal(rc, 0);
	rc = daos_tx_commit(th, NULL);
	assert_rc_equal(rc, 0);
	rc = dc_tx_hdl2epoch(th, &epoch);
	assert_rc_equal(rc, 0);
	rc = daos_obj_close(oh, NULL);
	assert_rc_equal(rc, 0);
	rc = daos_tx_close(th, NULL);
	assert_rc_equal(rc, 0);

	return epoch;
}

/*
 * Fetch akey \a akey_c of object \a i at \a epoch (0 for the head), from shard \a shard or
 * by an ordinary fetch if it is -1, and compare with \a val.
 */
static enum ir_read_res
ir_read1(struct ir_objs *objs, int i, char dkey_c, char akey_c, bool array, int shard,
	 daos_epoch_t epoch, char val)
{
	daos_handle_t oh;
	daos_handle_t th = DAOS_TX_NONE;
	d_iov_t       dkey;
	d_iov_t       sg_iov;
	d_sg_list_t   sgl;
	daos_iod_t    iod;
	daos_recx_t   recx;
	char          got = 0;
	int           rc;
	int           rc2;

	if (epoch != 0) {
		rc = daos_tx_open_snap(objs->io_coh, epoch, &th, NULL);
		assert_rc_equal(rc, 0);
	}
	rc = daos_obj_open(objs->io_coh, objs->io_oids[i], DAOS_OO_RO, &oh, NULL);
	assert_rc_equal(rc, 0);
	ir_ak_iod_set(&dkey_c, &akey_c, array, &got, &dkey, &iod, &recx, &sg_iov, &sgl);
	iod.iod_size = DAOS_REC_ANY;
	if (shard != -1) {
		daos_fail_value_set(shard);
		daos_fail_loc_set(DAOS_OBJ_SPECIAL_SHARD | DAOS_FAIL_ALWAYS);
	}
	rc = daos_obj_fetch(oh, th, 0, &dkey, 1, &iod, &sgl, NULL, NULL);
	daos_fail_loc_set(0);
	rc2 = daos_obj_close(oh, NULL);
	assert_rc_equal(rc2, 0);
	if (epoch != 0) {
		rc2 = daos_tx_close(th, NULL);
		assert_rc_equal(rc2, 0);
	}

	if (rc != 0)
		return IR_RD_ERR;
	if (iod.iod_size == 0 || got == 0)
		return IR_RD_EMPTY;
	return got == val ? IR_RD_VAL : IR_RD_OTHER;
}

/*
 * Wait, for 10 minutes at most, for a rebuild of version \a ver or later which completed
 * without error. An error which is reported before that is not the end: the rebuild may be
 * tried again.
 */
static void
ir_rebuild_wait_ok(test_arg_t *arg, uint32_t ver)
{
	daos_pool_info_t info;
	int              i;
	int              rc;

	for (i = 0; i < 600; i++) {
		memset(&info, 0, sizeof(info));
		info.pi_bits = DPI_REBUILD_STATUS;
		rc           = test_pool_get_info(arg, &info, NULL);
		if (rc == 0 && info.pi_rebuild_st.rs_version >= ver &&
		    info.pi_rebuild_st.rs_state == DRS_COMPLETED &&
		    info.pi_rebuild_st.rs_errno == 0) {
			print_message("IR: the rebuild of version %u (asked for %u) completed "
				      "without error after %d seconds\n",
				      info.pi_rebuild_st.rs_version, ver, i);
			return;
		}
		sleep(1);
	}
	fail_msg("no rebuild of version %u completed without error in 600 seconds", ver);
}

/* The number of targets of \a rank which are DOWNOUT; \a total is the number it has. */
static int
ir_rank_downout(test_arg_t *arg, d_rank_t rank, int *total)
{
	daos_pool_info_t   info = {0};
	daos_target_info_t tinfo;
	int                nr = 0;
	int                t;
	int                rc;

	rc = test_pool_get_info(arg, &info, NULL);
	assert_rc_equal(rc, 0);
	*total = info.pi_ntargets / info.pi_nnodes;
	for (t = 0; t < *total; t++) {
		rc = daos_pool_query_target(arg->pool.poh, t, rank, &tinfo, NULL);
		assert_rc_equal(rc, 0);
		if (tinfo.ta_state == DAOS_TS_DOWN_OUT)
			nr++;
	}
	return nr;
}
/* One set of objects of the stale read test */
struct ir_sr_set {
	struct ir_objs objs;
	/* dkey P has the arrays and dkey Q the single values; else the other way */
	bool           p_array;
	/* the arrays have IR_BIG_NR records, more than the migration handles inline */
	bool           big;
};

/* The spares of rank 1 after its rebuild: what they have at the head and before the new value. */
static void
ir_sr_check_rebuilt(struct ir_sr_set *set, daos_epoch_t mark)
{
	const char *dkeys = "PQ";
	int         cnt[IR_RD_NR];
	int         others;
	int         i;

	/* Replica 1 is now on the spare, of whatever rank: -2 is no rank of an object. */
	for (i = 0; dkeys[i] != '\0'; i++) {
		bool array = (dkeys[i] == 'Q') != set->p_array;

		ir_ak_verify(&set->objs, dkeys[i], 'b', array, 'n', -2, &others, 0);
		print_message("IR: rebuilt: dkey %c akey b at the head, replicas which are not "
			      "'n': %d\n",
			      dkeys[i], others);
		assert_int_equal(others, 0);
		/*
		 * The mark is before the new value: the spare, which got the new value at the
		 * highest epoch of its batch, has nothing there, and every read of it succeeds.
		 * The rebuild did not lower it.
		 */
		ir_rd_count(&set->objs, dkeys[i], 'b', array, mark, 'n', "rebuilt, the spares",
			    cnt);
		assert_int_equal(cnt[IR_RD_EMPTY], IR_OBJ_NR);
		/*
		 * The spare got the whole dkey in one batch: akey a, older than the mark, is
		 * there at the epoch of the new value. The lowest epoch of the batch was not
		 * its highest, and the batch was written at the highest.
		 */
		ir_rd_count(&set->objs, dkeys[i], 'a', array, mark, '1', "rebuilt, the spares",
			    cnt);
		assert_int_equal(cnt[IR_RD_EMPTY], IR_OBJ_NR);
	}
}

/* Rank 1 after its reintegration; returns the number of wrong reads. */
static int
ir_sr_check_reint(struct ir_sr_set *set, daos_epoch_t mark)
{
	const char *dkeys = "PQ";
	int         cnt[IR_RD_NR];
	int         bad[2];
	int         others;
	int         total = 0;
	int         i;

	for (i = 0; dkeys[i] != '\0'; i++) {
		bool array = (dkeys[i] == 'Q') != set->p_array;
		int  bad_a;

		/*
		 * The new value was not lowered to before the mark on rank 1 either: akey b
		 * is the old value there, or nothing; no other value, no error.
		 */
		ir_rd_count(&set->objs, dkeys[i], 'b', array, mark, 'o', "reintegrated, rank 1",
			    cnt);
		assert_int_equal(cnt[IR_RD_OTHER], 0);
		assert_int_equal(cnt[IR_RD_ERR], 0);
		/*
		 * Akey a is older than the mark. An incremental reintegration discards nothing
		 * which is committed: rank 1 keeps its own record of it, pulled again or not.
		 */
		ir_rd_count(&set->objs, dkeys[i], 'a', array, mark, '1', "reintegrated, rank 1",
			    cnt);
		assert_int_equal(cnt[IR_RD_VAL], IR_OBJ_NR);
		bad_a = ir_ak_verify(&set->objs, dkeys[i], 'a', array, '1', 1, &others, 0);
		total += others;
		bad[i] = ir_ak_verify(&set->objs, dkeys[i], 'b', array, 'n', 1, &others, 0);
		total += others;
		print_message("IR: dkey %c (%s): on rank 1, %d wrong reads of akey a, %d of "
			      "akey b\n",
			      dkeys[i], array ? "array" : "single value", bad_a, bad[i]);
		total += bad_a + bad[i];
	}
	if (set->big) {
		const uint64_t pos[] = {IR_BIG_NR / 2, IR_BIG_NR - 1};
		int            b;

		/* The arrays were read at their first record: also in the middle and at the end. */
		for (i = 0; i < ARRAY_SIZE(pos); i++) {
			ir_rx_idx = pos[i];
			b = ir_ak_verify(&set->objs, set->p_array ? 'P' : 'Q', 'b', true, 'n', 1,
					 &others, 0);
			ir_rx_idx = 0;
			print_message("IR: record " DF_U64 " of akey b: %d wrong reads on rank 1, "
				      "%d on the others\n",
				      pos[i], b, others);
			total += b + others;
		}
	}
	print_message("IR: RESULT (%s%s): old value read from rank 1: P %d, Q %d; %d wrong reads "
		      "in all\n",
		      set->p_array ? "types swapped" : "types not swapped",
		      set->big ? ", big arrays" : "", bad[0], bad[1], total);

	return total;
}

/*
 * The migration writes at the highest epoch of a batch: a stale read after an incremental
 * reintegration.
 *
 * Dkey P (single values) and Q (arrays), all written with one pool map version, later than
 * the stable epoch of rank 1: akey a, akey b = 'o', then akey b = 'n' while rank 1 ignores
 * the commit of its transactions: rank 1 has b = 'o', and b = 'n' only prepared. The other
 * replicas commit b = 'n'. Rank 1 is excluded and its replicas are rebuilt on spares, then it
 * is reintegrated: its prepared entry is aborted, and b = 'n' is pulled together with akey a.
 * Rank 1 must return b = 'n'.
 *
 * Rank 1 is the DTX leader of one of the two dkeys and commits what it leads: only the other
 * dkey shows the stale read. So three sets of objects go through it together: single values
 * in that dkey; arrays in it; and arrays of IR_BIG_NR records, which the migration does not
 * handle inline.
 */
static void
inc_reint6(void **state)
{
	test_arg_t        *arg    = *state;
	struct ir_sr_set   sets[] = {{.p_array = false, .big = false},
				     {.p_array = true, .big = false},
				     {.p_array = true, .big = true}};
	struct ir_sr_set  *set;
	daos_epoch_t       mark;
	daos_epoch_range_t epr;
	int                total = 0;
	int                tgts;
	int                upin;
	int                n;
	int                o;
	int                s;
	int                rc;

	FAULT_INJECTION_REQUIRED();
	IR_ENABLED_OR_SKIP();
	IR_ONE_CLIENT_OR_SKIP();
	test_runnable_or_skip(arg, 6);

	for (s = 0; s < ARRAY_SIZE(sets); s++) {
		ir_objs_select_r1(arg, &sets[s].objs);
		ir_objs_update(&sets[s].objs, 'A');
	}
	print_message("IR: wait %d seconds for the stable epoch\n", IR_STABLE_WAIT);
	sleep(IR_STABLE_WAIT);

	for (s = 0; s < ARRAY_SIZE(sets); s++) {
		set = &sets[s];
		ir_sr_update(&set->objs, 'P', 'a', set->p_array, '1', set->big);
		ir_sr_update(&set->objs, 'Q', 'a', !set->p_array, '1', set->big);
		ir_sr_update(&set->objs, 'P', 'b', set->p_array, 'o', set->big);
		ir_sr_update(&set->objs, 'Q', 'b', !set->p_array, 'o', set->big);
	}
	/* Only to have an epoch between the two values of akey b. */
	rc = daos_cont_create_snap(arg->coh, &mark, NULL, NULL);
	assert_rc_equal(rc, 0);
	epr.epr_lo = epr.epr_hi = mark;
	rc                      = daos_cont_destroy_snap(arg->coh, epr, NULL);
	assert_rc_equal(rc, 0);

	ir_fail_loc_set(arg, 1, DAOS_DTX_MISS_COMMIT | DAOS_FAIL_ALWAYS, 0);
	for (s = 0; s < ARRAY_SIZE(sets); s++) {
		set = &sets[s];
		ir_sr_update(&set->objs, 'P', 'b', set->p_array, 'n', set->big);
		ir_sr_update(&set->objs, 'Q', 'b', !set->p_array, 'n', set->big);
		/*
		 * Rank 1 missed the commit of the dkey it does not lead: it still returns the
		 * old value of all the objects, whatever the type of that dkey is.
		 */
		ir_ak_count(&set->objs, 'P', set->p_array, 1, 0, "commit missed", &n, &o);
		assert_int_equal(o, IR_OBJ_NR);
		assert_int_equal(n, 0);
	}

	ir_pool_exclude(arg, 1);
	test_rebuild_wait(&arg, 1);
	print_message("IR: mark " DF_X64 "\n", mark);
	for (s = 0; s < ARRAY_SIZE(sets); s++)
		ir_sr_check_rebuilt(&sets[s], mark);

	/*
	 * The mark is the epoch of a snapshot which is gone: nothing keeps the aggregation of
	 * rank 1 from merging what it has below the mark with what it pulls above it, once it
	 * is reintegrated, and the reads at the mark below would find nothing. The pool does
	 * not aggregate from here on.
	 */
	rc = daos_pool_set_prop(arg->pool.pool_uuid, "reclaim", "disabled");
	assert_rc_equal(rc, 0);
	ir_fail_loc_set(arg, 1, 0, 0);
	ir_pool_reint(arg, 1);
	test_rebuild_wait(&arg, 1);
	/* Rank 1 has its shards again: the reads below are from it, not from its spares. */
	upin = ir_rank_upin(arg, 1, &tgts);
	assert_int_equal(upin, tgts);
	for (s = 0; s < ARRAY_SIZE(sets); s++)
		assert_int_equal(ir_objs_on_rank(&sets[s].objs, 1, 1), IR_OBJ_NR);

	for (s = 0; s < ARRAY_SIZE(sets); s++)
		total += ir_sr_check_reint(&sets[s], mark);
	assert_int_equal(total, 0);
}

/* The EC objects of inc_reint7() and what was written to them */
struct ir_ec_set {
	struct ir_objs objs;
	/* a dkey for single values and one for arrays, their first data cell on the same shard */
	char           dk[2];
	int            shard;
	/* the epochs of akey a to e, by dkey and object */
	daos_epoch_t   ep[2][IR_OBJ_NR][5];
};

/*
 * EC 2+2 objects of which rank 1 has the shard with the first data cell of two dkeys: an
 * ordinary fetch of them reads the shard of rank 1.
 */
static void
ir_ec_select(test_arg_t *arg, struct ir_ec_set *ec)
{
	daos_obj_id_t oid;
	int           tried = 0;
	int           nr    = 0;
	char          c;

	memset(ec, 0, sizeof(*ec));
	ec->shard = -1;
	/*
	 * The first data cell of a dkey is on the shard its hash gives, see daos_obj_ec.c.
	 * Not dkey D and N, which the test uses for the objects which are not EC.
	 */
	for (c = 'B'; c <= 'Z' && ec->dk[1] == 0; c++) {
		int sh = d_hash_murmur64((unsigned char *)&c, 1, 5731) % 4;

		if (c == 'D' || c == 'N')
			continue;
		if (ec->dk[0] == 0) {
			ec->dk[0] = c;
			ec->shard = sh;
		} else if (sh == ec->shard) {
			ec->dk[1] = c;
		}
	}
	assert_true(ec->dk[1] != 0);
	print_message("IR: EC: single values in dkey %c, arrays in dkey %c, both on shard %d\n",
		      ec->dk[0], ec->dk[1], ec->shard);

	ec->objs.io_coh = arg->coh;
	while (nr < IR_OBJ_NR) {
		assert_true(++tried <= IR_OBJ_NR * 1024);
		oid = daos_test_oid_gen(arg->coh, OC_EC_2P2G1, 0, 0, arg->myrank);
		if (ir_oid_shard_of_rank(arg->coh, oid, 1) != ec->shard)
			continue;
		ec->objs.io_oids[nr++] = oid;
	}
	ir_objs_update(&ec->objs, 'A');
}

/*
 * The migration of EC objects is not changed. Akey a, b, c, d, e were written while rank 1
 * was excluded, each by a transaction of which the epoch is kept. After the reintegration,
 * for every object:
 * - everything is there at the head;
 * - single values: akey e appears at the epoch of akey a, the lowest of the batch, and not one
 *   epoch earlier. The single value path is shared with the objects which are not EC, and
 *   keeps the lowest epoch for EC;
 * - arrays: akey e appears at its own epoch, and not one epoch earlier; and at least one of
 *   akey b, c, d, e appears at the epoch of akey a: the inline path, shared as well, writes
 *   the akeys which are batched with akey a at the lowest epoch of that batch.
 * The reads are not at snapshots.
 */
static void
ir_ec_check(struct ir_ec_set *ec)
{
	const char *ak                 = "abcde";
	int         head[2][IR_RD_NR]  = {{0}};
	int         e_low[2][IR_RD_NR] = {{0}};
	int         e_pre[2][IR_RD_NR] = {{0}};
	int         e_own[2][IR_RD_NR] = {{0}};
	int         e_bfr[2][IR_RD_NR] = {{0}};
	int         lowered            = 0;
	int         low[IR_RD_NR]      = {0};
	int         n;
	int         rc;
	int         d;
	int         i;
	int         k;

	for (d = 0; d < 2; d++) {
		bool array = (d == 1);
		char dk    = ec->dk[d];

		for (i = 0; i < IR_OBJ_NR; i++) {
			daos_epoch_t *ep = ec->ep[d][i];

			for (k = 0; k < 5; k++)
				head[d][ir_read1(&ec->objs, i, dk, ak[k], array, -1, 0, '1' + k)]++;
			/* Akey e: at the epoch of akey a and before it, at its own and before. */
			e_low[d][ir_read1(&ec->objs, i, dk, 'e', array, -1, ep[0], '5')]++;
			e_pre[d][ir_read1(&ec->objs, i, dk, 'e', array, -1, ep[0] - 1, '5')]++;
			e_own[d][ir_read1(&ec->objs, i, dk, 'e', array, -1, ep[4], '5')]++;
			e_bfr[d][ir_read1(&ec->objs, i, dk, 'e', array, -1, ep[4] - 1, '5')]++;
			if (!array)
				continue;
			/* Which of akey b to e are there at the epoch of akey a already. */
			for (k = 1, n = 0; k < 5; k++) {
				rc = ir_read1(&ec->objs, i, dk, ak[k], true, -1, ep[0], '1' + k);
				low[rc]++;
				n += (rc == IR_RD_VAL);
			}
			lowered += (n > 0);
		}
		print_message("IR: RESULT: EC %s (value / empty / other value / error): at the "
			      "head %d/%d/%d/%d; akey e at the epoch of akey a %d/%d/%d/%d, one "
			      "before %d/%d/%d/%d, at its own epoch %d/%d/%d/%d, one before "
			      "%d/%d/%d/%d\n",
			      array ? "arrays" : "single values", head[d][0], head[d][1],
			      head[d][2], head[d][3], e_low[d][0], e_low[d][1], e_low[d][2],
			      e_low[d][3], e_pre[d][0], e_pre[d][1], e_pre[d][2], e_pre[d][3],
			      e_own[d][0], e_own[d][1], e_own[d][2], e_own[d][3], e_bfr[d][0],
			      e_bfr[d][1], e_bfr[d][2], e_bfr[d][3]);
	}
	for (d = 0; d < 2; d++) {
		assert_int_equal(head[d][IR_RD_VAL], 5 * IR_OBJ_NR);
		assert_int_equal(e_own[d][IR_RD_VAL], IR_OBJ_NR);
	}
	/* Single values: at the lowest epoch of the batch. */
	assert_int_equal(e_low[0][IR_RD_VAL], IR_OBJ_NR);
	assert_int_equal(e_pre[0][IR_RD_EMPTY], IR_OBJ_NR);
	/* Arrays: akey e at its own epoch, the batch of akey a at the epoch of akey a. */
	print_message("IR: RESULT: EC arrays: objects with another akey at the epoch of akey a: "
		      "%d of %d; akey b to e there (value / empty / other value / error): "
		      "%d/%d/%d/%d\n",
		      lowered, IR_OBJ_NR, low[0], low[1], low[2], low[3]);
	/* Each of them is there or is not: no other value, no error. */
	assert_int_equal(low[IR_RD_OTHER], 0);
	assert_int_equal(low[IR_RD_ERR], 0);
	assert_int_equal(low[IR_RD_VAL] + low[IR_RD_EMPTY], 4 * IR_OBJ_NR);
	assert_int_equal(e_bfr[1][IR_RD_EMPTY], IR_OBJ_NR);
	assert_int_equal(lowered, IR_OBJ_NR);
}

/*
 * One exclusion and reintegration of rank 1 for two things which the migration at the
 * highest epoch of a batch has to get right:
 *
 * - An extent written while rank 1 is excluded, next to an older extent of the same akey, and
 *   enumerated together with it under the pool map version of the older one. Dkey D, arrays,
 *   later than the stable epoch of rank 1: akey a, akey b record 0 = 'x', record 1 = 'o'.
 *   Rank 1 is excluded, and before the rebuild scans, record 1 of akey b is written 'n'.
 * - EC objects, which keep the lowest epoch, see ir_ec_check().
 */
static void
inc_reint7(void **state)
{
	test_arg_t       *arg = *state;
	struct ir_objs    objs;
	struct ir_ec_set *ec;
	struct ir_expect  exp[] = {
            {'D', 'a', true, 0, 0, '1'},
            {'D', 'b', true, 0, 0, 'x'},
            {'D', 'b', true, 1, 0, 'n'},
        };
	const char  *ak = "abcde";
	int          total;
	int          upin;
	int          on_r1;
	int          bad;
	int          d;
	int          i;
	int          k;

	FAULT_INJECTION_REQUIRED();
	IR_ENABLED_OR_SKIP();
	IR_ONE_CLIENT_OR_SKIP();
	test_runnable_or_skip(arg, 6);

	D_ALLOC_PTR(ec);
	assert_non_null(ec);
	ir_objs_select_r1(arg, &objs);
	ir_objs_update(&objs, 'A');
	ir_ec_select(arg, ec);
	print_message("IR: wait %d seconds for the stable epoch\n", IR_STABLE_WAIT);
	sleep(IR_STABLE_WAIT);

	ir_ak_update(&objs, 'D', 'a', true, '1');
	ir_ak_update(&objs, 'D', 'b', true, 'x');
	ir_rx_idx = 1;
	ir_ak_update(&objs, 'D', 'b', true, 'o');
	ir_rx_idx = 0;

	/* Hold the scan of the rebuild: its epoch is later than the write below. */
	ir_fail_loc_set(arg, -1, DAOS_REBUILD_TGT_SCAN_HANG | DAOS_FAIL_ALWAYS, 0);
	ir_pool_exclude(arg, 1);
	ir_rx_idx = 1;
	ir_ak_update(&objs, 'D', 'b', true, 'n');
	ir_rx_idx = 0;
	print_message("IR: record 1 of akey b is written again, rank 1 is excluded\n");
	sleep(5);
	ir_fail_loc_set(arg, -1, 0, 0);
	test_rebuild_wait(&arg, 1);

	bad = ir_expect_check(&objs, exp, ARRAY_SIZE(exp), "rebuilt", &on_r1);
	assert_int_equal(bad, 0);

	for (i = 0; i < IR_OBJ_NR; i++) {
		for (d = 0; d < 2; d++) {
			for (k = 0; k < 5; k++)
				ec->ep[d][i][k] =
				    ir_tx_write(&ec->objs, i, ec->dk[d], ak[k], d == 1, '1' + k);
			assert_true(ec->ep[d][i][0] < ec->ep[d][i][4]);
		}
	}

	ir_pool_reint(arg, 1);
	test_rebuild_wait(&arg, 1);
	upin = ir_rank_upin(arg, 1, &total);
	assert_int_equal(upin, total);
	assert_int_equal(ir_objs_on_rank(&objs, 1, 1), IR_OBJ_NR);
	assert_int_equal(ir_objs_on_rank(&ec->objs, 1, ec->shard), IR_OBJ_NR);

	bad = ir_expect_check(&objs, exp, ARRAY_SIZE(exp), "reintegrated", &on_r1);
	assert_int_equal(bad, 0);
	ir_ec_check(ec);
	D_FREE(ec);
}

/*
 * The migration refuses to write a batch of a replicated object whose epoch is not above 0
 * (dkey V, single values) or is above its epoch range (dkey W, arrays): each of these two
 * reintegrations fails, with the error of the check, and rank 1 is not left UPIN. With the
 * injection removed the reintegration is started again and completes: rank 1 has its shards
 * again and returns what was written.
 *
 * Akey p, which rank 1 has, is punched while rank 1 is excluded. Without a snapshot between
 * its value and its punch, no batch carries that punch.
 */
static void
inc_reint8(void **state)
{
	test_arg_t      *arg = *state;
	struct ir_objs   objs;
	struct ir_expect exp[3];
	const char      *dks = "VW";
	uint32_t         ver;
	int              total;
	int              upin;
	int              on_r1;
	int              bad;
	int              m;
	int              i;
	int              rc;

	FAULT_INJECTION_REQUIRED();
	IR_ENABLED_OR_SKIP();
	IR_ONE_CLIENT_OR_SKIP();
	test_runnable_or_skip(arg, 6);

	ir_objs_select_r1(arg, &objs);
	ir_objs_update(&objs, 'A');
	print_message("IR: wait %d seconds for the stable epoch\n", IR_STABLE_WAIT);
	sleep(IR_STABLE_WAIT);

	/* Dkey V has single values, dkey W arrays. */
	for (m = 0; m < 2; m++) {
		ir_ak_update(&objs, dks[m], 'a', m == 1, '1');
		ir_ak_update(&objs, dks[m], 'p', m == 1, '1');
	}
	ir_pool_exclude(arg, 1);
	test_rebuild_wait(&arg, 1);
	for (m = 0; m < 2; m++) {
		ir_ak_update(&objs, dks[m], 'b', m == 1, '2');
		ir_ak_punch(&objs, dks[m], 'p');
	}

	/* The second byte of the fail value: 1 for no epoch, 2 for an epoch above the range. */
	for (m = 0; m < 2; m++) {
		ir_fail_loc_set(arg, 1, DAOS_REBUILD_WR_EPOCH | DAOS_FAIL_ALWAYS,
				dks[m] | ((m + 1) << 8));
		ver = ir_map_ver(arg);
		ir_pool_reint(arg, 1);
		/* The error of this reintegration, not one which an earlier rebuild left. */
		rc = ir_rebuild_wait_ver(arg, ver + 1);
		assert_rc_equal(rc, -DER_INVAL);

		/* It is not retried: rank 1 is taken back, and what follows from that completes. */
		ir_rebuild_quiesce(arg);
		upin = ir_rank_upin(arg, 1, &total);
		print_message("IR: after the refused batch of dkey %c (%s): %d of the %d targets "
			      "of rank 1 are UPIN, rank 1 has shard 1 of %d objects\n",
			      dks[m], m == 0 ? "no epoch" : "epoch above the range", upin, total,
			      ir_objs_on_rank(&objs, 1, 1));
		assert_int_equal(upin, 0);
	}

	ir_fail_loc_set(arg, 1, 0, 0);
	ver = ir_map_ver(arg);
	ir_pool_reint(arg, 1);
	rc = ir_rebuild_wait_ver(arg, ver + 1);
	assert_rc_equal(rc, 0);
	ir_rebuild_quiesce(arg);
	upin = ir_rank_upin(arg, 1, &total);
	print_message("IR: reintegrated again: %d of the %d targets of rank 1 are UPIN, rank 1 "
		      "has shard 1 of %d objects\n",
		      upin, total, ir_objs_on_rank(&objs, 1, 1));
	assert_int_equal(upin, total);
	assert_int_equal(ir_objs_on_rank(&objs, 1, 1), IR_OBJ_NR);

	for (m = 0; m < 2; m++) {
		bool array = (m == 1);

		exp[0] = (struct ir_expect){dks[m], 'a', array, 0, 0, '1'};
		exp[1] = (struct ir_expect){dks[m], 'b', array, 0, 0, '2'};
		exp[2] = (struct ir_expect){dks[m], 'p', array, 0, 0, 0};
		bad    = ir_expect_check(&objs, exp, ARRAY_SIZE(exp),
                                      m == 0 ? "no epoch" : "epoch above the range", &on_r1);
		assert_int_equal(bad, 0);
		/* And rank 1 itself returns them. */
		for (i = 0; i < IR_OBJ_NR; i++) {
			assert_int_equal(ir_read1(&objs, i, dks[m], 'a', array, 1, 0, '1'),
					 IR_RD_VAL);
			assert_int_equal(ir_read1(&objs, i, dks[m], 'b', array, 1, 0, '2'),
					 IR_RD_VAL);
			assert_int_equal(ir_read1(&objs, i, dks[m], 'p', array, 1, 0, '1'),
					 IR_RD_EMPTY);
		}
	}
}

/*
 * The punch epoch which the scan of a rebuild reports for a covered object, through one
 * exclusion and reintegration of rank 1, with three sets of objects; dkey K (single values)
 * and L (arrays) of each:
 *
 * - set 0 and 1, punched more than once with snapshots between: akey x = '1', snapshot 1, the
 *   objects are punched, snapshot 2, akey y = '2' only, snapshot 3, the objects are punched
 *   again; set 1 gets akey x = '5' after that. Every replica has at each snapshot and at the
 *   head what the objects had there: the first punch is not lost behind the second one.
 * - set 2, punched while rank 1 is excluded: its data and a snapshot of it are written
 *   before the wait for the stable epoch of rank 1 and nothing is written to it later. The
 *   case is meant for objects of which the incremental reintegration has no new record to
 *   pull, so that rank 1 learns of the punch, and of its time, from the report of the scan;
 *   that no other path carries the punch here is not verified. Rank 1 must have the objects
 *   at the snapshots and not at the head.
 *
 * The exclusion: a report which says that an object is punched at DAOS_EPOCH_MAX, as an
 * engine of an older version sends it (DAOS_REBUILD_SCAN_MAX_PUNCH), is refused: with it
 * the object would get nothing later than its last snapshot. The rebuild fails with
 * -DER_STALE and is tried again; once the scans report the time of the punch it completes.
 */
static void
inc_reint9(void **state)
{
	test_arg_t      *arg = *state;
	struct ir_objs   objs[3];
	struct ir_expect exp[2][16];
	struct ir_expect exp2[8];
	daos_epoch_t     snap;
	daos_epoch_t     snaps[3];
	int              nr[2] = {0};
	int              nr2   = 0;
	uint32_t         ver;
	int              total;
	int              upin;
	int              on_r1;
	int              bad = 0;
	int              s;
	int              i;
	int              k;
	int              rc;

	FAULT_INJECTION_REQUIRED();
	IR_ENABLED_OR_SKIP();
	IR_ONE_CLIENT_OR_SKIP();
	test_runnable_or_skip(arg, 6);

	for (s = 0; s < 3; s++) {
		ir_objs_select_r1(arg, &objs[s]);
		ir_objs_update(&objs[s], 'A');
	}
	ir_kl_update(&objs[2], 'x', '1');
	rc = daos_cont_create_snap(arg->coh, &snap, NULL, NULL);
	assert_rc_equal(rc, 0);
	print_message("IR: wait %d seconds for the stable epoch\n", IR_STABLE_WAIT);
	sleep(IR_STABLE_WAIT);

	/* Set 0 and 1 are later than the stable epoch of rank 1: it pulls them again. */
	for (s = 0; s < 2; s++)
		ir_kl_update(&objs[s], 'x', '1');
	rc = daos_cont_create_snap(arg->coh, &snaps[0], NULL, NULL);
	assert_rc_equal(rc, 0);
	for (s = 0; s < 2; s++)
		ir_objs_punch(&objs[s]);
	rc = daos_cont_create_snap(arg->coh, &snaps[1], NULL, NULL);
	assert_rc_equal(rc, 0);
	for (s = 0; s < 2; s++)
		ir_kl_update(&objs[s], 'y', '2');
	rc = daos_cont_create_snap(arg->coh, &snaps[2], NULL, NULL);
	assert_rc_equal(rc, 0);
	for (s = 0; s < 2; s++)
		ir_objs_punch(&objs[s]);
	ir_kl_update(&objs[1], 'x', '5');

	for (s = 0; s < 2; s++) {
		ir_kl_expect(exp[s], &nr[s], snaps[0], 'x', '1');
		ir_kl_expect(exp[s], &nr[s], snaps[0], 'y', 0);
		ir_kl_expect(exp[s], &nr[s], snaps[1], 'x', 0);
		ir_kl_expect(exp[s], &nr[s], snaps[1], 'y', 0);
		ir_kl_expect(exp[s], &nr[s], snaps[2], 'x', 0);
		ir_kl_expect(exp[s], &nr[s], snaps[2], 'y', '2');
		ir_kl_expect(exp[s], &nr[s], 0, 'x', s == 1 ? '5' : 0);
		ir_kl_expect(exp[s], &nr[s], 0, 'y', 0);
	}

	ir_fail_loc_set(arg, -1, DAOS_REBUILD_SCAN_MAX_PUNCH | DAOS_FAIL_ALWAYS, 0);
	ver = ir_map_ver(arg);
	ir_pool_exclude(arg, 1);
	rc = ir_rebuild_wait_ver(arg, ver + 1);
	assert_rc_equal(rc, -DER_STALE);
	/* It is tried again, and refused again as long as the reports are the old ones. */
	sleep(10);
	ir_fail_loc_set(arg, -1, 0, 0);
	/*
	 * One of the next tries completes: only then the targets of rank 1 go from DOWN to
	 * DOWNOUT, and the spares of rank 1 have its shards.
	 */
	ir_rebuild_wait_ok(arg, ver + 1);
	test_rebuild_wait(&arg, 1);
	for (k = 0; k < 120 && ir_rank_downout(arg, 1, &total) < total; k++)
		sleep(1);
	assert_int_equal(ir_rank_downout(arg, 1, &total), total);
	for (s = 0; s < 3; s++)
		assert_int_equal(ir_objs_on_rank(&objs[s], 1, 1), 0);
	bad += ir_expect_check(&objs[0], exp[0], nr[0], "punched twice, refused, then rebuilt",
			       &on_r1);
	bad += ir_expect_check(&objs[1], exp[1], nr[1],
			       "punched twice and written again, refused, then rebuilt", &on_r1);
	assert_int_equal(bad, 0);

	ir_objs_punch(&objs[2]);
	ver = ir_map_ver(arg);
	ir_pool_reint(arg, 1);
	/* Not a rebuild which failed and was reverted: the layout would read right. */
	ir_rebuild_wait_ok(arg, ver + 1);
	test_rebuild_wait(&arg, 1);
	/* The targets of rank 1 are UPIN again only after a success. */
	for (k = 0; k < 120; k++) {
		upin = ir_rank_upin(arg, 1, &total);
		if (upin == total)
			break;
		sleep(1);
	}
	assert_int_equal(upin, total);
	for (s = 0; s < 3; s++)
		assert_int_equal(ir_objs_on_rank(&objs[s], 1, 1), IR_OBJ_NR);

	bad += ir_expect_check(&objs[0], exp[0], nr[0], "punched twice, reintegrated", &on_r1);
	bad += ir_expect_check(&objs[1], exp[1], nr[1],
			       "punched twice and written again, reintegrated", &on_r1);
	ir_kl_expect(exp2, &nr2, snap, 'x', '1');
	ir_kl_expect(exp2, &nr2, snaps[2], 'x', '1');
	ir_kl_expect(exp2, &nr2, 0, 'x', 0);
	bad += ir_expect_check(&objs[2], exp2, nr2, "punched while rank 1 was excluded", &on_r1);
	assert_int_equal(bad, 0);
	for (i = 0; i < IR_OBJ_NR; i++) {
		assert_int_equal(ir_read1(&objs[2], i, 'K', 'x', false, 1, 0, '1'), IR_RD_EMPTY);
		assert_int_equal(ir_read1(&objs[2], i, 'L', 'x', true, 1, 0, '1'), IR_RD_EMPTY);
		assert_int_equal(ir_read1(&objs[2], i, 'K', 'x', false, 1, snap, '1'), IR_RD_VAL);
		assert_int_equal(ir_read1(&objs[2], i, 'L', 'x', true, 1, snap, '1'), IR_RD_VAL);
	}
}

/*
 * Exclude rank \a rank, or reintegrate it (\a reint), and wait for a rebuild of the new pool
 * map version which completed without error, not one which failed and was reverted: the
 * layout would read right then as well. Only after a success all the targets of the rank are
 * DOWNOUT, or UPIN again.
 */
static void
ir_rank_change(test_arg_t *arg, d_rank_t rank, bool reint)
{
	uint32_t ver = ir_map_ver(arg);
	int      total;
	int      nr = 0;
	int      k;

	if (reint)
		ir_pool_reint(arg, rank);
	else
		ir_pool_exclude(arg, rank);
	ir_rebuild_wait_ok(arg, ver + 1);
	test_rebuild_wait(&arg, 1);
	for (k = 0; k < 120; k++) {
		nr = reint ? ir_rank_upin(arg, rank, &total) : ir_rank_downout(arg, rank, &total);
		if (nr == total)
			break;
		sleep(1);
	}
	assert_int_equal(nr, total);
}

/*
 * An object which is written again after a rebuild replayed its punch.
 *
 * Dkey K (single values) and L (arrays), akey x = '1', a snapshot, and the objects are punched.
 * Rank 1 is excluded and rebuilt: its spares get the objects at the snapshot and the punch.
 * The objects are written again, x = '9' and akey y, a second snapshot, and x = '7' after it:
 * only the head of the objects has that. Rank 2 is excluded, rebuilt and reintegrated, and
 * rank 1 is reintegrated: those scans are also done by the spares of rank 1. Every replica
 * has at each snapshot and at the head what the objects had there.
 *
 * No aggregation in this pool: the second snapshot is created while rank 1 is excluded, and an
 * aggregation which runs on rank 1 before it has that snapshot could merge away what the
 * snapshot holds.
 */
static void
inc_reint10(void **state)
{
	test_arg_t      *arg = *state;
	struct ir_objs   objs;
	struct ir_expect exp[12];
	daos_epoch_t     snaps[2];
	int              nr = 0;
	int              on_r1;
	int              bad;
	int              rc;

	/* The reads of one replica need the fault injection of the client. */
	FAULT_INJECTION_REQUIRED();
	IR_ENABLED_OR_SKIP();
	IR_ONE_CLIENT_OR_SKIP();
	test_runnable_or_skip(arg, 6);
	rc = daos_pool_set_prop(arg->pool.pool_uuid, "reclaim", "disabled");
	assert_rc_equal(rc, 0);

	ir_objs_select_r1(arg, &objs);
	ir_objs_update(&objs, 'A');
	print_message("IR: wait %d seconds for the stable epoch\n", IR_STABLE_WAIT);
	sleep(IR_STABLE_WAIT);
	ir_kl_update(&objs, 'x', '1');
	rc = daos_cont_create_snap(arg->coh, &snaps[0], NULL, NULL);
	assert_rc_equal(rc, 0);
	ir_objs_punch(&objs);

	ir_rank_change(arg, 1, false);
	assert_int_equal(ir_objs_on_rank(&objs, 1, 1), 0);
	ir_kl_expect(exp, &nr, snaps[0], 'x', '1');
	ir_kl_expect(exp, &nr, 0, 'x', 0);
	bad = ir_expect_check(&objs, exp, nr, "punched and rebuilt", &on_r1);
	assert_int_equal(bad, 0);

	ir_kl_update(&objs, 'x', '9');
	ir_kl_update(&objs, 'y', '1');
	rc = daos_cont_create_snap(arg->coh, &snaps[1], NULL, NULL);
	assert_rc_equal(rc, 0);
	ir_kl_update(&objs, 'x', '7');

	nr = 0;
	ir_kl_expect(exp, &nr, snaps[0], 'x', '1');
	ir_kl_expect(exp, &nr, snaps[0], 'y', 0);
	ir_kl_expect(exp, &nr, snaps[1], 'x', '9');
	ir_kl_expect(exp, &nr, snaps[1], 'y', '1');
	ir_kl_expect(exp, &nr, 0, 'x', '7');
	ir_kl_expect(exp, &nr, 0, 'y', '1');
	bad = ir_expect_check(&objs, exp, nr, "written again", &on_r1);
	assert_int_equal(bad, 0);

	/* Rank 2 does not have a replica of every object: how many it has is not asserted. */
	ir_rank_change(arg, 2, false);
	bad = ir_expect_check(&objs, exp, nr, "rank 2 rebuilt", &on_r1);
	ir_rank_change(arg, 2, true);
	bad += ir_expect_check(&objs, exp, nr, "rank 2 reintegrated", &on_r1);
	ir_rank_change(arg, 1, true);
	/* The reads below are from rank 1 again, not from its spares. */
	assert_int_equal(ir_objs_on_rank(&objs, 1, 1), IR_OBJ_NR);
	bad += ir_expect_check(&objs, exp, nr, "rank 1 reintegrated", &on_r1);
	assert_int_equal(bad, 0);
}

/* The term of the pool service leader, as the last reply of the pool service told this client. */
static uint64_t
ir_leader_term(test_arg_t *arg)
{
	daos_pool_info_t info = {0};
	struct dc_pool  *pool;
	uint64_t         term;
	int              rc;

	rc = daos_pool_query(arg->pool.poh, NULL, &info, NULL, NULL);
	assert_rc_equal(rc, 0);
	pool = dc_hdl2pool(arg->pool.poh);
	assert_non_null(pool);
	assert_true(pool->dp_client.sc_leader_known);
	term = pool->dp_client.sc_leader_term;
	dc_pool_put(pool);
	return term;
}

/*
 * The pool service leader, rank \a leader, resigns when it has served a request, and is the
 * one which is elected again: for a pool service of one replica.
 */
static void
ir_leader_resign_again(test_arg_t *arg, d_rank_t leader)
{
	daos_handle_t coh;
	daos_event_t  ev;
	bool          done;
	int           rc;
	int           i;

	rc = daos_event_init(&ev, arg->eq, NULL);
	assert_rc_equal(rc, 0);
	ir_fail_loc_set(arg, leader, DAOS_MD_OP_PASS_NOREPLY_NEWLDR | DAOS_FAIL_ONCE, 0);
	rc = daos_cont_open(arg->pool.poh, arg->co_str, DAOS_COO_RW, &coh, NULL, &ev);
	assert_rc_equal(rc, 0);
	/* The request is sent, and the leader resigns, when the event is polled. */
	for (i = 0; i < 20; i++) {
		rc = daos_event_test(&ev, DAOS_EQ_NOWAIT, &done);
		assert_rc_equal(rc, 0);
		assert_false(done);
		usleep(100000);
	}
	ir_fail_loc_set(arg, leader, 0, 0);
	rc = daos_event_test(&ev, DAOS_EQ_WAIT, &done);
	assert_rc_equal(rc, 0);
	assert_true(done);
	assert_rc_equal(ev.ev_error, 0);
	rc = daos_event_fini(&ev);
	assert_rc_equal(rc, 0);
	rc = daos_cont_close(coh, NULL);
	assert_rc_equal(rc, 0);
}

/* Rank 1 was drained: every object is read with its value, and none has a replica on rank 1. */
static void
ir_drained_check(struct ir_objs *objs)
{
	int cnt[IR_RD_NR];
	int i;

	memset(cnt, 0, sizeof(cnt));
	for (i = 0; i < IR_OBJ_NR; i++)
		cnt[ir_read1(objs, i, 'A', 'a', false, -1, 0, 'x')]++;
	print_message("IR: drained: value %d, nothing %d, another value %d, error %d; %d objects "
		      "with a replica on rank 1\n",
		      cnt[IR_RD_VAL], cnt[IR_RD_EMPTY], cnt[IR_RD_OTHER], cnt[IR_RD_ERR],
		      IR_OBJ_NR - ir_objs_on_rank(objs, 1, -1));
	assert_int_equal(cnt[IR_RD_VAL], IR_OBJ_NR);
	assert_int_equal(ir_objs_on_rank(objs, 1, -1), IR_OBJ_NR);
}

/*
 * A drain which the administrator asked for is not lost when the pool service leader which
 * queued its rebuild is elected again before the rebuild ran. The pool does not rebuild by
 * itself (self_heal is "exclude"), so the new term makes no rebuild of the draining targets
 * from the pool map: the one which was queued is what there is. Rank 1 is drained with the
 * rebuild queued two minutes ahead (DAOS_REBUILD_DELAY with a fail value), the leader
 * resigns and leads again: the targets of rank 1 are DOWNOUT well before the two minutes
 * are over, with no rebuild started by hand.
 */
static void
inc_reint11(void **state)
{
	test_arg_t    *arg = *state;
	struct ir_objs objs;
	d_rank_t       leader;
	uint64_t       term;
	int            total;
	int            nr = 0;
	int            i;
	int            rc;

	FAULT_INJECTION_REQUIRED();
	IR_ONE_CLIENT_OR_SKIP();
	test_runnable_or_skip(arg, 6);

	rc = test_get_leader(arg, &leader);
	assert_rc_equal(rc, 0);
	/* See ir_sync_one_svc_sub_setup(). */
	assert_int_not_equal(leader, 1);
	ir_objs_select_r1(arg, &objs);
	ir_ak_update(&objs, 'A', 'a', false, 'x');
	rc = daos_pool_set_prop(arg->pool.pool_uuid, "self_heal", "exclude");
	assert_rc_equal(rc, 0);

	ir_fail_loc_set(arg, leader, DAOS_REBUILD_DELAY | DAOS_FAIL_ALWAYS, 120);
	print_message("IR: draining rank 1, its rebuild is queued 120 seconds ahead\n");
	rc = ctl_pool_drain(arg->dmg_config, arg->pool.pool_uuid, arg->group, 1, -1);
	assert_rc_equal(rc, 0);
	term = ir_leader_term(arg);
	print_message("IR: the pool service leader, rank %u, term " DF_U64 ", resigns\n", leader,
		      term);
	ir_leader_resign_again(arg, leader);
	print_message("IR: it leads again, term " DF_U64 "\n", ir_leader_term(arg));
	assert_true(ir_leader_term(arg) > term);

	for (i = 1; i <= 9; i++) {
		sleep(10);
		nr = ir_rank_downout(arg, 1, &total);
		if (nr == total || i == 9)
			break;
	}
	print_message("IR: %d of %d targets of rank 1 are DOWNOUT after %d seconds\n", nr, total,
		      i * 10);
	rc = daos_pool_set_prop(arg->pool.pool_uuid, "self_heal", "exclude;rebuild");
	assert_rc_equal(rc, 0);
	assert_int_equal(nr, total);
	ir_drained_check(&objs);
}

/*
 * The opposite of INC_REINT11: a rebuild which the administrator stopped does not start by
 * itself when the pool service leader which holds it is elected again. Rank 1 is drained in
 * the same pool (self_heal is "exclude"); its rebuild is held on another rank and stopped.
 * The leader resigns and leads again: after a minute rank 1 is not DOWNOUT. The rebuild is
 * started, and rank 1 becomes DOWNOUT.
 */
static void
inc_reint12(void **state)
{
	test_arg_t    *arg = *state;
	struct ir_objs objs;
	d_rank_t       leader;
	d_rank_t       other;
	uint64_t       term;
	int            total;
	int            nr = 0;
	int            i;
	int            rc;

	FAULT_INJECTION_REQUIRED();
	IR_ONE_CLIENT_OR_SKIP();
	test_runnable_or_skip(arg, 6);

	rc = test_get_leader(arg, &leader);
	assert_rc_equal(rc, 0);
	/* See ir_sync_one_svc_sub_setup(). */
	assert_int_not_equal(leader, 1);
	for (other = 2; other == leader; other++)
		;
	ir_objs_select_r1(arg, &objs);
	ir_ak_update(&objs, 'A', 'a', false, 'x');
	rc = daos_pool_set_prop(arg->pool.pool_uuid, "self_heal", "exclude");
	assert_rc_equal(rc, 0);

	ir_fail_loc_set(arg, other, DAOS_REBUILD_TGT_SCAN_HANG | DAOS_FAIL_ALWAYS, 0);
	print_message("IR: draining rank 1, the scan is held on rank %u\n", other);
	rc = ctl_pool_drain(arg->dmg_config, arg->pool.pool_uuid, arg->group, 1, -1);
	assert_rc_equal(rc, 0);
	/* Its task waits in the queue first: there is nothing to stop before it runs. */
	for (i = 0; i < 30; i++) {
		sleep(2);
		rc = ctl_pool_rebuild_stop(arg->dmg_config, arg->pool.pool_uuid, arg->group,
					   false /* force */);
		if (rc != -DER_NONEXIST)
			break;
	}
	print_message("IR: the administrator stops the rebuild: " DF_RC "\n", DP_RC(rc));
	assert_rc_equal(rc, 0);
	ir_fail_loc_set(arg, other, 0, 0);
	/* The rebuild ends as stopped, and what it wrote is cleaned up. */
	sleep(40);
	nr = ir_rank_downout(arg, 1, &total);
	assert_int_equal(nr, 0);

	term = ir_leader_term(arg);
	print_message("IR: the pool service leader, rank %u, term " DF_U64 ", resigns\n", leader,
		      term);
	ir_leader_resign_again(arg, leader);
	print_message("IR: it leads again, term " DF_U64 "\n", ir_leader_term(arg));
	assert_true(ir_leader_term(arg) > term);
	sleep(60);
	nr = ir_rank_downout(arg, 1, &total);
	print_message("IR: stopped, not started: %d of %d targets of rank 1 are DOWNOUT after 60 "
		      "seconds\n",
		      nr, total);
	assert_int_equal(nr, 0);

	rc = ctl_pool_rebuild_start(arg->dmg_config, arg->pool.pool_uuid, arg->group);
	print_message("IR: the rebuild is started: " DF_RC "\n", DP_RC(rc));
	assert_rc_equal(rc, 0);
	for (i = 1; i <= 12; i++) {
		sleep(10);
		nr = ir_rank_downout(arg, 1, &total);
		if (nr == total || i == 12)
			break;
	}
	print_message("IR: %d of %d targets of rank 1 are DOWNOUT after %d seconds\n", nr, total,
		      i * 10);
	rc = daos_pool_set_prop(arg->pool.pool_uuid, "self_heal", "exclude;rebuild");
	assert_rc_equal(rc, 0);
	assert_int_equal(nr, total);
	ir_drained_check(&objs);
}

/*
 * Rank 1 was reintegrated: all its targets are UPIN, it has its shard of every object again,
 * and akey a of dkey A is read with \a val. With fault injection each replica is read by
 * itself as well, see ir_ak_verify(): without it a fetch cannot be directed to a shard.
 */
static void
ir_reint_done_check(test_arg_t *arg, struct ir_objs *objs, char val)
{
	int cnt[IR_RD_NR];
	int others = 0;
	int total;
	int nr;
	int bad;
	int i;

	nr = ir_rank_downout(arg, 1, &total);
	assert_int_equal(nr, 0);
	nr = ir_rank_upin(arg, 1, &total);
	assert_int_equal(nr, total);
	assert_int_equal(ir_objs_on_rank(objs, 1, 1), IR_OBJ_NR);

	memset(cnt, 0, sizeof(cnt));
	for (i = 0; i < IR_OBJ_NR; i++)
		cnt[ir_read1(objs, i, 'A', 'a', false, -1, 0, val)]++;
	print_message("IR: reintegrated: value %d, nothing %d, another value %d, error %d\n",
		      cnt[IR_RD_VAL], cnt[IR_RD_EMPTY], cnt[IR_RD_OTHER], cnt[IR_RD_ERR]);
	assert_int_equal(cnt[IR_RD_VAL], IR_OBJ_NR);

#if FAULT_INJECTION
	bad = ir_ak_verify(objs, 'A', 'a', false, val, 1, &others, 0);
	print_message("IR: %d reads from rank 1 and %d from the other ranks are not the value\n",
		      bad, others);
	assert_int_equal(bad, 0);
	assert_int_equal(others, 0);
#else
	(void)bad;
	(void)others;
#endif
}

/*
 * A pool which is not enabled for the incremental reintegration, as every pool of an earlier
 * version is, is not reintegrated in the mode incremental: the request is refused and the
 * rank stays excluded. With the mode data_sync it is reintegrated, and what was written
 * while the rank was excluded is read from it.
 */
static void
inc_reint13(void **state)
{
	test_arg_t    *arg = *state;
	struct ir_objs objs;
	int            total;
	int            nr;
	int            rc;

	IR_ONE_CLIENT_OR_SKIP();
	test_runnable_or_skip(arg, 6);
	if (ir_pool_enabled) {
		print_message("IR: a test for a pool which is not enabled: skipping\n");
		skip();
	}

	ir_objs_select_r1(arg, &objs);
	ir_ak_update(&objs, 'A', 'a', false, 'x');

	print_message("IR: excluding rank 1\n");
	rebuild_single_pool_rank(arg, 1, false);
	nr = ir_rank_downout(arg, 1, &total);
	assert_int_equal(nr, total);
	ir_ak_update(&objs, 'A', 'a', false, 'y');

	print_message("IR: reintegrating rank 1, the mode is incremental: to be refused\n");
	rc = ctl_pool_reintegrate(arg->dmg_config, arg->pool.pool_uuid, arg->group, 1, -1);
	assert_rc_equal(rc, -DER_NOTSUPPORTED);
	nr = ir_rank_downout(arg, 1, &total);
	assert_int_equal(nr, total);

	rc = daos_pool_set_prop(arg->pool.pool_uuid, "reintegration", "data_sync");
	assert_rc_equal(rc, 0);
	print_message("IR: reintegrating rank 1, the mode is data_sync\n");
	reintegrate_single_pool_rank(arg, 1, false);
	ir_reint_done_check(arg, &objs, 'y');
}

/*
 * A rebuild which would reintegrate targets in a pool which is not enabled while its mode
 * is incremental sends nothing, and its targets are reverted. Rank 1 is excluded and then
 * reintegrated in the mode data_sync, with its rebuild queued 40 seconds ahead
 * (DAOS_REBUILD_DELAY): its targets are UP and wait. The mode is set to incremental
 * meanwhile. When the rebuild runs it is refused, and rank 1 is DOWNOUT again. With the
 * mode data_sync it is reintegrated.
 */
static void
inc_reint14(void **state)
{
	test_arg_t    *arg = *state;
	struct ir_objs objs;
	d_rank_t       leader;
	int            total;
	int            nr = 0;
	int            i;
	int            rc;

	FAULT_INJECTION_REQUIRED();
	IR_ONE_CLIENT_OR_SKIP();
	test_runnable_or_skip(arg, 6);
	if (ir_pool_enabled) {
		print_message("IR: a test for a pool which is not enabled: skipping\n");
		skip();
	}

	rc = test_get_leader(arg, &leader);
	assert_rc_equal(rc, 0);
	/* See ir_sync_one_svc_sub_setup(). */
	assert_int_not_equal(leader, 1);
	ir_objs_select_r1(arg, &objs);
	ir_ak_update(&objs, 'A', 'a', false, 'x');

	print_message("IR: excluding rank 1\n");
	rebuild_single_pool_rank(arg, 1, false);
	nr = ir_rank_downout(arg, 1, &total);
	assert_int_equal(nr, total);
	ir_ak_update(&objs, 'A', 'a', false, 'y');

	ir_fail_loc_set(arg, leader, DAOS_REBUILD_DELAY | DAOS_FAIL_ALWAYS, 40);
	print_message("IR: reintegrating rank 1 in the mode data_sync, its rebuild is queued 40 "
		      "seconds ahead\n");
	rc = ctl_pool_reintegrate(arg->dmg_config, arg->pool.pool_uuid, arg->group, 1, -1);
	assert_rc_equal(rc, 0);
	ir_fail_loc_set(arg, leader, 0, 0);
	/* The targets of rank 1 are UP: neither DOWNOUT nor UPIN. */
	nr = ir_rank_downout(arg, 1, &total);
	assert_int_equal(nr, 0);
	nr = ir_rank_upin(arg, 1, &total);
	assert_int_equal(nr, 0);

	rc = daos_pool_set_prop(arg->pool.pool_uuid, "reintegration", "incremental");
	assert_rc_equal(rc, 0);
	print_message("IR: the mode is incremental: the rebuild is to be refused\n");
	for (i = 1; i <= 30; i++) {
		sleep(5);
		nr = ir_rank_downout(arg, 1, &total);
		if (nr == total)
			break;
	}
	print_message("IR: %d of %d targets of rank 1 are DOWNOUT after %d seconds\n", nr, total,
		      i * 5);
	assert_int_equal(nr, total);
	nr = ir_rank_upin(arg, 1, &total);
	assert_int_equal(nr, 0);

	rc = daos_pool_set_prop(arg->pool.pool_uuid, "reintegration", "data_sync");
	assert_rc_equal(rc, 0);
	print_message("IR: reintegrating rank 1, the mode is data_sync\n");
	reintegrate_single_pool_rank(arg, 1, false);
	ir_reint_done_check(arg, &objs, 'y');
}

static int
ir_sub_setup(void **state)
{
	test_arg_t *arg;
	int         rc;

	save_group_state(state);

	rc = test_setup(state, SETUP_POOL_CONNECT, false, REBUILD_SMALL_POOL_SIZE, 0, NULL);
	if (rc != 0)
		return rc;

	arg = *state;
	rc  = daos_pool_set_prop(arg->pool.pool_uuid, "reintegration", "incremental");

	print_message("SETUP incremental reintegration: " DF_RC "\n", DP_RC(rc));

	return rc;
}

/* A container with the redundancy factor 2 in a pool of the incremental reintegration */
static int
ir_data_sub_setup(void **state)
{
	test_arg_t *arg;
	int         rc;

	/* No pool for a test which is skipped, see ir_client_nr. */
	if (ir_client_nr > 1)
		return 0;

	/*
	 * A data test which failed may have ended the whole run (CMOCKA_TEST_ABORT) without
	 * its teardown, see ir_data_sub_teardown(): clear what it left set on the engines.
	 */
	arg = *state;
	rc  = daos_debug_set_params(arg != NULL ? arg->group : NULL, -1, DMG_KEY_FAIL_LOC, 0, 0,
				   NULL);
	if (rc != 0)
		print_message("IR: clearing the fault injection of the engines: " DF_RC "\n",
			      DP_RC(rc));

	rc = rebuild_small_sub_setup(state);
	if (rc != 0)
		return rc;

	arg = *state;
	rc  = daos_pool_set_prop(arg->pool.pool_uuid, "reintegration", "incremental");

	print_message("SETUP incremental reintegration: " DF_RC "\n", DP_RC(rc));

	return rc;
}

static int
ir_sub_teardown(void **state)
{
	int rc;

	rc = test_teardown(state);
	restore_group_state(state);

	return rc;
}

/*
 * A container with the redundancy factor 2 in a pool whose reintegration mode is the default,
 * with a pool service of one replica which is not on rank 1: the tests drain rank 1, and the
 * leader which resigns is the one which is elected again. The replica is where the pool
 * create put it, so the pool is created again while it is on rank 1.
 */
static int
ir_sync_one_svc_sub_setup(void **state)
{
	unsigned int saved = svc_nreplicas;
	test_arg_t  *arg;
	d_rank_t     leader;
	int          i;
	int          rc;

	/* No pool for a test which is skipped, see ir_client_nr. */
	if (ir_client_nr > 1)
		return 0;

	arg = *state;
	rc  = daos_debug_set_params(arg != NULL ? arg->group : NULL, -1, DMG_KEY_FAIL_LOC, 0, 0,
				   NULL);
	if (rc != 0)
		print_message("IR: clearing the fault injection of the engines: " DF_RC "\n",
			      DP_RC(rc));

	svc_nreplicas = 1;
	for (i = 0; i < 8; i++) {
		rc = rebuild_small_sub_setup(state);
		if (rc != 0)
			break;
		arg = *state;
		rc  = test_get_leader(arg, &leader);
		if (rc != 0 || leader != 1)
			break;
		print_message("IR: the pool service replica is on rank 1: another pool\n");
		rc = ir_sub_teardown(state);
		if (rc != 0)
			break;
		rc = -DER_AGAIN;
	}
	svc_nreplicas = saved;
	print_message("SETUP one pool service replica, not on rank 1: " DF_RC "\n", DP_RC(rc));

	return rc;
}

/*
 * A data test which failed may have left what it set: the fault injection of the engines, and
 * that of this client with which it read one replica. Clear them before the pool is destroyed,
 * so that the next test is not affected; the test itself clears them as soon as it can.
 */
static int
ir_data_sub_teardown(void **state)
{
	test_arg_t *arg = *state;
	int         rc;
	int         rc2;

	if (ir_client_nr > 1)
		return 0;

	ir_rx_idx = 0;
	daos_fail_loc_set(0);
	daos_fail_value_set(0);
	rc = daos_debug_set_params(arg->group, -1, DMG_KEY_FAIL_LOC, 0, 0, NULL);
	if (rc != 0)
		print_message("IR: clearing the fault injection of the engines: " DF_RC "\n",
			      DP_RC(rc));

	rc2 = ir_sub_teardown(state);

	return rc2 != 0 ? rc2 : rc;
}

/* clang-format off */
static const struct CMUnitTest ir_tests[] = {
	{"INC_REINT1: verify container recovery for incremental reintegration",
	 inc_reint1, ir_sub_setup, ir_sub_teardown},
	{"INC_REINT2: container recovery for empty pool",
	 inc_reint2, ir_sub_setup, ir_sub_teardown},
	{"INC_REINT3: recovery for the pool with huge amount of containers",
	 inc_reint3, ir_sub_setup, ir_sub_teardown},
	{"INC_REINT4: race between container recovery and container create",
	 inc_reint4, ir_sub_setup, ir_sub_teardown},
	{"INC_REINT5: race between container recovery and container destroy",
	 inc_reint5, ir_sub_setup, ir_sub_teardown},
	{"INC_REINT6: a prepared update aborted by the reintegration",
	 inc_reint6, ir_data_sub_setup, ir_data_sub_teardown},
	{"INC_REINT7: an extent next to an older one, EC objects",
	 inc_reint7, ir_data_sub_setup, ir_data_sub_teardown},
	{"INC_REINT8: a batch without epoch or above its range is refused",
	 inc_reint8, ir_data_sub_setup, ir_data_sub_teardown},
	{"INC_REINT9: the punch epoch which the scan reports",
	 inc_reint9, ir_data_sub_setup, ir_data_sub_teardown},
	{"INC_REINT10: an object written again after a rebuild replayed its punch",
	 inc_reint10, ir_data_sub_setup, ir_data_sub_teardown},
	{"INC_REINT11: a drain queued by a leader which is elected again is not lost",
	 inc_reint11, ir_sync_one_svc_sub_setup, ir_data_sub_teardown},
	{"INC_REINT12: a rebuild which was stopped is not started by a leader elected again",
	 inc_reint12, ir_sync_one_svc_sub_setup, ir_data_sub_teardown},
	{"INC_REINT13: a pool which is not enabled is not reintegrated in the mode incremental",
	 inc_reint13, ir_data_sub_setup, ir_data_sub_teardown},
	{"INC_REINT14: a rebuild which would reintegrate in the mode incremental is reverted",
	 inc_reint14, ir_sync_one_svc_sub_setup, ir_data_sub_teardown},
};
/* clang-format on */

static int
ir_setup(void **state)
{
	return test_setup(state, SETUP_EQ, false, REBUILD_SMALL_POOL_SIZE, 0, NULL);
}

int
run_daos_inc_reint_test(int rank, int size, int *sub_tests, int sub_tests_size)
{
	int rc = 0;

	ir_client_nr = size;
	if (rank == 0) {
		if (sub_tests_size == 0)
			rc = cmocka_run_group_tests_name("DAOS_Inc_Reint", ir_tests, ir_setup,
							 test_teardown);
		else
			rc = run_daos_sub_tests("DAOS_Inc_Reint", ir_tests, ARRAY_SIZE(ir_tests),
						sub_tests, sub_tests_size, ir_setup, test_teardown);
	}

	par_bcast(PAR_COMM_WORLD, &rc, 1, PAR_INT, 0);

	return rc;
}
