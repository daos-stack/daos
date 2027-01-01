/**
 * (C) Copyright 2016-2024 Intel Corporation.
 * (C) Copyright 2025-2026 Hewlett Packard Enterprise Development LP
 * (C) Copyright 2027 Gluesys Inc.
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
/**
 * This file is for simple tests of ec object
 *
 * tests/suite/daos_ec_obj.c
 *
 */
#define D_LOGFAC	DD_FAC(tests)

#include "daos_iotest.h"
#include "dfs_test.h"
#include <daos/pool.h>
#include <daos/mgmt.h>
#include <daos/container.h>
#include <daos/event.h>
#include "../../object/obj_ec.h"

unsigned int ec_obj_class = OC_EC_4P2G1;
unsigned int ec_cell_size = 32768;

static int
sort_cmp(void *array, int a, int b)
{
	char	**char_ptr_arr = array;

	return strcmp(char_ptr_arr[a], char_ptr_arr[b]);
}

static void
sort_swap(void *array, int a, int b)
{
	char	**char_ptr_arr = array;
	char	*tmp;

	tmp = char_ptr_arr[a];
	char_ptr_arr[a] = char_ptr_arr[b];
	char_ptr_arr[b] = tmp;
}

daos_sort_ops_t sort_ops = {
	.so_cmp		= sort_cmp,
	.so_swap	= sort_swap,
};

static void
get_dkeys(struct ioreq *req, int *num_dkey, int dkey_arr_len, char **dkey_arr)
{
	daos_anchor_t	anchor = { 0 };
	int		total = 0;
	char		buf[512];
	daos_size_t	buf_len = 512;
	int		rc;

	while (!daos_anchor_is_eof(&anchor)) {
		daos_key_desc_t	kds[10];
		uint32_t	number = 10;
		int		i;
		char		*buf_ptr = buf;

		memset(buf, 0, buf_len);
		memset(kds, 0, sizeof(*kds) * number);
		rc = enumerate_dkey(DAOS_TX_NONE, &number, kds, &anchor, buf, buf_len, req);
		assert_rc_equal(rc, 0);
		for (i = 0; i < number; i++) {
			assert_int_equal(kds[i].kd_val_type, OBJ_ITER_DKEY);
			if (dkey_arr) {
				assert_true(dkey_arr_len >= total + 1);
				D_ALLOC(dkey_arr[total], kds[i].kd_key_len + 1);
				assert_non_null(dkey_arr[total]);
				snprintf(dkey_arr[total], kds[i].kd_key_len + 1, "%s", buf_ptr);
				buf_ptr += kds[i].kd_key_len;
			}
			total++;
		}
	}

	if (dkey_arr)
		daos_array_sort(dkey_arr, total, false, &sort_ops);
	*num_dkey = total;
}

#define EC_CELL_SIZE	DAOS_EC_CELL_DEF

static void
ec_dkey_list_punch(void **state)
{
	test_arg_t	*arg = *state;
	struct ioreq	req;
	daos_obj_id_t	oid;
	int		num_dkey;
	int		num_dkey_create = 10000;
	char		*dkeys[10000];
	int		i;

	test_runnable_or_skip(arg, 6);

	oid = daos_test_oid_gen(arg->coh, ec_obj_class, 0, 0, arg->myrank);
	ioreq_init(&req, arg->coh, oid, DAOS_IOD_ARRAY, arg);
	for (i = 0; i < num_dkey_create; i++) {
		char dkey[32];
		daos_recx_t recx;
		char data[16];

		/* Make dkey on different shards */
		req.iod_type = DAOS_IOD_ARRAY;
		sprintf(dkey, "dkey_%0*d", 5, i);
		recx.rx_nr = 5;
		recx.rx_idx = i * EC_CELL_SIZE;
		memset(data, 'a', 16);
		insert_recxs(dkey, "a_key", 1, DAOS_TX_NONE, &recx, 1, data, 16, &req);
	}

	/* verify total number of dkeys and dkey values */
	get_dkeys(&req, &num_dkey, num_dkey_create, dkeys);
	assert_int_equal(num_dkey, num_dkey_create);
	for (i = 0; i < num_dkey_create; i++) {
		char dkey[32];

		sprintf(dkey, "dkey_%0*d", 5, i);
		assert_string_equal(dkey, dkeys[i]);
		D_FREE(dkeys[i]);
	}

	/* verify just total number of dkeys */
	daos_fail_loc_set(DAOS_OBJ_SKIP_PARITY | DAOS_FAIL_ALWAYS);
	get_dkeys(&req, &num_dkey, 0, NULL);
	assert_int_equal(num_dkey, num_dkey_create);
	daos_fail_loc_set(0);

	/* punch the dkey */
	for (i = 0; i < num_dkey_create; i++) {
		char dkey[32];

		/* Make dkey on different shards */
		sprintf(dkey, "dkey_%0*d", 5, i);
		punch_dkey(dkey, DAOS_TX_NONE, &req);
		if (i % 1000 == 0) {
			get_dkeys(&req, &num_dkey, 0, NULL);
			assert_int_equal(num_dkey, num_dkey_create - i - 1);

			daos_fail_loc_set(DAOS_OBJ_SKIP_PARITY | DAOS_FAIL_ALWAYS);
			get_dkeys(&req, &num_dkey, 0, NULL);
			assert_int_equal(num_dkey, num_dkey_create - i - 1);
			daos_fail_loc_set(0);
		}
	}

	get_dkeys(&req, &num_dkey, 0, NULL);
	assert_int_equal(num_dkey, 0);
	daos_fail_loc_set(DAOS_OBJ_SKIP_PARITY | DAOS_FAIL_ALWAYS);
	get_dkeys(&req, &num_dkey, 0, NULL);
	assert_int_equal(num_dkey, 0);
	daos_fail_loc_set(0);

	ioreq_fini(&req);
}

static int
get_akey_cnt(struct ioreq *req, char *dkey)
{
	daos_anchor_t	anchor = { 0 };
	int		total = 0;
	char		buf[512];
	daos_size_t	buf_len = 512;
	int		rc;

	while (!daos_anchor_is_eof(&anchor)) {
		daos_key_desc_t kds[10];
		uint32_t number = 10;
		int	i;

		memset(buf, 0, buf_len);
		rc = enumerate_akey(DAOS_TX_NONE, dkey, &number, kds,
				    &anchor, buf, buf_len, req);
		assert_rc_equal(rc, 0);
		total += number;
		for (i = 0; i < number; i++)
			assert_int_equal(kds[i].kd_val_type, OBJ_ITER_AKEY);
	}

	return total;
}

static void
ec_akey_list_punch(void **state)
{
	test_arg_t	*arg = *state;
	struct ioreq	req;
	daos_obj_id_t	oid;
	int		num_akey;
	int		i;

	test_runnable_or_skip(arg, 6);

	oid = daos_test_oid_gen(arg->coh, ec_obj_class, 0, 0, arg->myrank);
	ioreq_init(&req, arg->coh, oid, DAOS_IOD_ARRAY, arg);
	for (i = 0; i < 100; i++) {
		char akey[32];
		daos_recx_t recx;
		char data[16];

		/* Make dkey on different shards */
		req.iod_type = DAOS_IOD_ARRAY;
		sprintf(akey, "akey_%d", i);
		recx.rx_nr = 5;
		recx.rx_idx = i * EC_CELL_SIZE;
		memset(data, 'a', 16);
		insert_recxs("d_key", akey, 1, DAOS_TX_NONE, &recx, 1,
			     data, 16, &req);
	}

	num_akey = get_akey_cnt(&req, "d_key");
	assert_int_equal(num_akey, 100);

	daos_fail_loc_set(DAOS_OBJ_SKIP_PARITY | DAOS_FAIL_ALWAYS);
	num_akey = get_akey_cnt(&req, "d_key");
	assert_int_equal(num_akey, 100);

	/* punch the akey */
	for (i = 0; i < 100; i++) {
		char akey[32];

		/* Make dkey on different shards */
		sprintf(akey, "akey_%d", i);
		punch_akey("d_key", akey, DAOS_TX_NONE, &req);
		if (i % 10 == 0) {
			num_akey = get_akey_cnt(&req, "d_key");
			assert_int_equal(num_akey, 100 - i - 1);
			daos_fail_loc_set(DAOS_OBJ_SKIP_PARITY |
					  DAOS_FAIL_ALWAYS);
			num_akey = get_akey_cnt(&req, "d_key");
			assert_int_equal(num_akey, 100 - i - 1);
			daos_fail_loc_set(0);
		}
	}

	num_akey = get_akey_cnt(&req, "d_key");
	assert_int_equal(num_akey, 0);

	daos_fail_loc_set(DAOS_OBJ_SKIP_PARITY | DAOS_FAIL_ALWAYS);
	num_akey = get_akey_cnt(&req, "d_key");
	assert_int_equal(num_akey, 0);
	ioreq_fini(&req);
}

static int
get_rec_cnt(struct ioreq *req, char *dkey, char *akey, int start)
{
	daos_anchor_t	anchor = { 0 };
	int		total = 0;
	daos_size_t	size;
	int		idx = start;

	while (!daos_anchor_is_eof(&anchor)) {
		daos_recx_t	   recxs[10];
		daos_epoch_range_t eprs[10];
		uint32_t	   number = 10;
		int		   i;

		enumerate_rec(DAOS_TX_NONE, dkey, akey, &size,
			      &number, recxs, eprs, &anchor, true, req);
		total += number;
		for (i = 0; i < number; i++, idx++) {
			assert_int_equal((int)recxs[i].rx_idx,
					 idx * EC_CELL_SIZE);
			assert_int_equal((int)recxs[i].rx_nr, 5);
		}

	}

	return total;
}

static void
ec_rec_list_punch(void **state)
{
	test_arg_t	*arg = *state;
	struct ioreq	req;
	daos_obj_id_t	oid;
	int		num_rec;
	int		i;
	daos_recx_t	recx;
	char		data[16];

	test_runnable_or_skip(arg, 6);

	oid = daos_test_oid_gen(arg->coh, ec_obj_class, 0, 0, arg->myrank);
	ioreq_init(&req, arg->coh, oid, DAOS_IOD_ARRAY, arg);
	for (i = 0; i < 100; i++) {
		/* Make dkey on different shards */
		req.iod_type = DAOS_IOD_ARRAY;
		recx.rx_nr = 5;
		recx.rx_idx = i * EC_CELL_SIZE;
		memset(data, 'a', 16);
		insert_recxs("d_key", "a_key", 1, DAOS_TX_NONE, &recx, 1,
			     data, 16, &req);
	}

	num_rec = get_rec_cnt(&req, "d_key", "a_key", 0);
	assert_int_equal(num_rec, 100);

	daos_fail_loc_set(DAOS_OBJ_SKIP_PARITY | DAOS_FAIL_ALWAYS);
	num_rec = get_rec_cnt(&req, "d_key", "a_key", 0);
	assert_int_equal(num_rec, 100);

	/* punch the akey */
	for (i = 0; i < 100; i++) {
		recx.rx_nr = 5;
		recx.rx_idx = i * EC_CELL_SIZE;

		punch_recxs("d_key", "a_key", &recx, 1, DAOS_TX_NONE, &req);
		if (i % 10 == 0) {
			num_rec = get_rec_cnt(&req, "d_key", "a_key", i + 1);
			assert_int_equal(num_rec, 100 - i - 1);

			daos_fail_loc_set(DAOS_OBJ_SKIP_PARITY |
					  DAOS_FAIL_ALWAYS);
			num_rec = get_rec_cnt(&req, "d_key", "a_key", i + 1);
			assert_int_equal(num_rec, 100 - i - 1);
			daos_fail_loc_set(0);
		}
	}

	num_rec = get_rec_cnt(&req, "d_key", "a_key", 100);
	assert_int_equal(num_rec, 0);

	daos_fail_loc_set(DAOS_OBJ_SKIP_PARITY | DAOS_FAIL_ALWAYS);
	num_rec = get_rec_cnt(&req, "d_key", "a_key", 100);
	assert_int_equal(num_rec, 0);

	ioreq_fini(&req);
}

#define ec_parity_rotate	1

uint32_t
test_ec_get_parity_off(daos_key_t *dkey, struct daos_oclass_attr *oca)
{
	uint64_t dkey_hash;
	uint32_t grp_size;

	grp_size = oca->u.ec.e_p + oca->u.ec.e_k;
	if (ec_parity_rotate)
		dkey_hash = d_hash_murmur64((unsigned char *)dkey->iov_buf, dkey->iov_len, 5731);
	else
		dkey_hash = 0;

	return (dkey_hash % grp_size + oca->u.ec.e_k) % grp_size;
}

static void
ec_agg_check_replica_on_parity(test_arg_t *arg, daos_obj_id_t oid, char *dkey,
			       char *akey, daos_off_t offset, daos_size_t size,
			       bool exist)
{
	d_sg_list_t	sgl;
	d_iov_t		sg_iov;
	d_iov_t		dkey_iov;
	daos_iod_t	iod = { 0 };
	daos_recx_t	recx;
	daos_handle_t	oh;
	char		*buf;
	struct daos_oclass_attr *oca;
	uint32_t	shard;
	uint32_t	p_shard_off;
	uint32_t	grp_size;
	int		i;
	int		rc;

	rc = daos_obj_open(arg->coh, oid, DAOS_OO_RW, &oh, NULL);
	assert_rc_equal(rc, 0);

	/** init dkey */
	d_iov_set(&dkey_iov, dkey, strlen(dkey));

	/** init scatter/gather */
	buf = (char *)malloc(size);
	assert_true(buf != NULL);
	d_iov_set(&sg_iov, buf, size);
	sgl.sg_nr = 1;
	sgl.sg_nr_out = 0;
	sgl.sg_iovs = &sg_iov;

	/** init I/O descriptor */
	d_iov_set(&iod.iod_name, akey, strlen(akey));
	iod.iod_nr	= 1;
	iod.iod_size	= 1;
	recx.rx_idx	= offset;
	recx.rx_nr	= size;
	iod.iod_recxs	= &recx;
	iod.iod_type	= DAOS_IOD_ARRAY;

	daos_obj_verify(arg->coh, oid, DAOS_EPOCH_MAX);
	assert_true(oid_is_ec(oid, &oca));

	grp_size = oca->u.ec.e_p + oca->u.ec.e_k;
	p_shard_off = test_ec_get_parity_off(&dkey_iov, oca);
	for (i = 0, shard = p_shard_off; i < oca->u.ec.e_p;
	     shard = (shard + 1) % grp_size, i++) {
		tse_task_t	*task = NULL;

		iod.iod_size = 1;
		rc = dc_obj_fetch_task_create(oh, DAOS_TX_NONE, 0,
					      &dkey_iov, 1, DIOF_TO_SPEC_SHARD,
					      &iod, &sgl, NULL, &shard,
					      NULL, NULL, NULL, &task);
		assert_rc_equal(rc, 0);
		rc = dc_task_schedule(task, true);
		assert_rc_equal(rc, 0);
		if (!exist)
			assert_int_equal(iod.iod_size, 0);
		else
			assert_int_not_equal(iod.iod_size, 0);
	}
	free(buf);
	daos_obj_close(oh, NULL);
}

void
trigger_and_wait_ec_aggreation(test_arg_t *arg, daos_obj_id_t *oids,
			       int oids_nr, char *dkey, char *akey,
			       daos_off_t offset, daos_size_t size,
			       uint64_t fail_loc)
{
	int i;

	daos_debug_set_params(arg->group, -1, DMG_KEY_FAIL_LOC,
			      fail_loc | DAOS_FAIL_ALWAYS, 0, NULL);

	print_message("wait for 30 seconds for EC aggregation.\n");
	sleep(30);

	for (i = 0; i < oids_nr; i++) {
		if (size > 0 && fail_loc == DAOS_FORCE_EC_AGG)
			ec_agg_check_replica_on_parity(arg, oids[i], dkey,
						       akey, offset, size,
						       false);
	}

	daos_debug_set_params(arg->group, -1, DMG_KEY_FAIL_LOC, 0, 0, NULL);
}

void
trigger_and_wait_ec_aggreation_2dkeys(test_arg_t *arg, daos_obj_id_t *oids,
				      int oids_nr, char *dkey, char *dkey2, char *akey,
				      daos_off_t offset, daos_size_t size, bool exist)
{
	int i;

	daos_debug_set_params(arg->group, -1, DMG_KEY_FAIL_LOC,
			      DAOS_OBJ_EC_AGG_LEADER_DIFF | DAOS_FAIL_ALWAYS, 0, NULL);

	print_message("wait for 35 seconds for EC aggregation.\n");
	sleep(35);

	for (i = 0; i < oids_nr; i++) {
		ec_agg_check_replica_on_parity(arg, oids[i], dkey, akey, offset, size, exist);
		ec_agg_check_replica_on_parity(arg, oids[i], dkey2, akey, offset, size, exist);
	}

	daos_debug_set_params(arg->group, -1, DMG_KEY_FAIL_LOC, 0, 0, NULL);
}

void
ec_verify_parity_data(struct ioreq *req, char *dkey, char *akey,
		      daos_off_t offset, daos_size_t size,
		      char *verify_data, daos_handle_t th, bool degraded)
{
	daos_recx_t	recx;
	char		*data;

	data = (char *)malloc(size);
	assert_true(data != NULL);
	memset(data, 0, size);

	req->iod_type = DAOS_IOD_ARRAY;
	recx.rx_nr = size;
	recx.rx_idx = offset;
	if (degraded)
		daos_fail_loc_set(DAOS_OBJ_FORCE_DEGRADE | DAOS_FAIL_ONCE);

	lookup_recxs(dkey, akey, 1, th, &recx, 1, data, size, req);
	assert_memory_equal(data, verify_data, size);
	daos_fail_loc_set(0);
	free(data);
}

void
ec_verify_parity_data_fail2shards(struct ioreq *req, char *dkey, char *akey,
				  daos_off_t offset, daos_size_t size,
				  char *verify_data, daos_handle_t th,
				  uint16_t shard1, uint16_t shard2)
{
	daos_recx_t	 recx;
	char		*data;
	uint16_t	 fail_shards[2];
	uint64_t	 fail_val;

	data = (char *)malloc(size);
	assert_true(data != NULL);
	memset(data, 0, size);

	req->iod_type = DAOS_IOD_ARRAY;
	recx.rx_nr = size;
	recx.rx_idx = offset;

	fail_shards[0] = shard1;
	fail_shards[1] = shard2;
	fail_val = daos_shard_fail_value(fail_shards, 2);
	daos_fail_value_set(fail_val);
	daos_fail_loc_set(DAOS_FAIL_SHARD_OPEN | DAOS_FAIL_ALWAYS);

	lookup_recxs(dkey, akey, 1, th, &recx, 1, data, size, req);
	assert_memory_equal(data, verify_data, size);
	daos_fail_loc_set(0);
	free(data);
}

static void
ec_partial_update_agg(void **state)
{
	test_arg_t	*arg = *state;
	struct ioreq	req;
	daos_obj_id_t	oid;
	int		i;
	char		*data;
	char		*verify_data;

	FAULT_INJECTION_REQUIRED();

	test_runnable_or_skip(arg, 6);

	daos_pool_set_prop(arg->pool.pool_uuid, "reclaim", "time");
	data = (char *)malloc(EC_CELL_SIZE);
	assert_true(data != NULL);
	verify_data = (char *)malloc(EC_CELL_SIZE);
	assert_true(verify_data != NULL);
	oid = daos_test_oid_gen(arg->coh, ec_obj_class, 0, 0, arg->myrank);
	ioreq_init(&req, arg->coh, oid, DAOS_IOD_ARRAY, arg);
	for (i = 0; i < 10; i++) {
		daos_recx_t recx;

		req.iod_type = DAOS_IOD_ARRAY;
		recx.rx_nr = EC_CELL_SIZE;
		recx.rx_idx = i * EC_CELL_SIZE;
		memset(data, 'a' + i, EC_CELL_SIZE);
		insert_recxs("d_key1", "a_key", 1, DAOS_TX_NONE, &recx, 1,
			     data, EC_CELL_SIZE, &req);
		insert_recxs("d_key2", "a_key", 1, DAOS_TX_NONE, &recx, 1,
			     data, EC_CELL_SIZE, &req);
	}

	trigger_and_wait_ec_aggreation_2dkeys(arg, &oid, 1, "d_key1", "d_key2", "a_key", 0,
					      EC_CELL_SIZE * 8, false);

	for (i = 0; i < 10; i++) {
		daos_off_t offset = i * EC_CELL_SIZE;

		memset(verify_data, 'a' + i, EC_CELL_SIZE);
		ec_verify_parity_data_fail2shards(&req, "d_key1", "a_key", offset,
						  (daos_size_t)EC_CELL_SIZE, verify_data,
						  DAOS_TX_NONE, 0, 3);
		ec_verify_parity_data_fail2shards(&req, "d_key1", "a_key", offset,
						  (daos_size_t)EC_CELL_SIZE, verify_data,
						  DAOS_TX_NONE, 0, 2);
		ec_verify_parity_data_fail2shards(&req, "d_key2", "a_key", offset,
						  (daos_size_t)EC_CELL_SIZE, verify_data,
						  DAOS_TX_NONE, 0, 1);
		ec_verify_parity_data_fail2shards(&req, "d_key2", "a_key", offset,
						  (daos_size_t)EC_CELL_SIZE, verify_data,
						  DAOS_TX_NONE, 2, 3);
		ec_verify_parity_data_fail2shards(&req, "d_key2", "a_key", offset,
						  (daos_size_t)EC_CELL_SIZE, verify_data,
						  DAOS_TX_NONE, 4, 5);
	}
	ioreq_fini(&req);
	free(data);
	free(verify_data);
}

static void
ec_cross_cell_partial_update_agg(void **state)
{
	test_arg_t	*arg = *state;
	struct ioreq	req;
	daos_obj_id_t	oid;
	int		i;
	char		*data;
	char		*verify_data;
	daos_size_t	update_size = 500000;

	FAULT_INJECTION_REQUIRED();

	test_runnable_or_skip(arg, 6);

	daos_pool_set_prop(arg->pool.pool_uuid, "reclaim", "time");
	data = (char *)malloc(update_size);
	assert_true(data != NULL);
	verify_data = (char *)malloc(update_size);
	assert_true(verify_data != NULL);
	oid = daos_test_oid_gen(arg->coh, ec_obj_class, 0, 0, arg->myrank);
	ioreq_init(&req, arg->coh, oid, DAOS_IOD_ARRAY, arg);
	for (i = 0; i < 20; i++) {
		char		c = 'a' + i;
		daos_off_t	offset = i * update_size;
		daos_recx_t	recx;

		req.iod_type = DAOS_IOD_ARRAY;
		recx.rx_nr = update_size;
		recx.rx_idx = offset;
		memset(data, c, update_size);
		insert_recxs("d_key", "a_key", 1, DAOS_TX_NONE, &recx, 1,
			     data, update_size, &req);
	}

	trigger_and_wait_ec_aggreation(arg, &oid, 1, "d_key", "a_key", 0,
				       EC_CELL_SIZE * 8, DAOS_FORCE_EC_AGG);
	for (i = 0; i < 20; i++) {
		char		c = 'a' + i;
		daos_off_t offset = i * update_size;

		memset(verify_data, c, update_size);
		ec_verify_parity_data(&req, "d_key", "a_key", offset,
				      update_size, verify_data, DAOS_TX_NONE, true);
	}

	ioreq_fini(&req);
	free(data);
	free(verify_data);
}

static void
ec_full_partial_update_agg(void **state)
{
	test_arg_t	*arg = *state;
	struct ioreq	req;
	daos_obj_id_t	oid;
	daos_recx_t	recx;
	int		i;
	char		*data;
	char		*verify_data;
	int		data_nr;
	daos_size_t	full_update_size;
	daos_size_t	partial_update_size;

	FAULT_INJECTION_REQUIRED();

	test_runnable_or_skip(arg, 6);

	daos_pool_set_prop(arg->pool.pool_uuid, "reclaim", "time");
	oid = daos_test_oid_gen(arg->coh, ec_obj_class, 0, 0, arg->myrank);
	ioreq_init(&req, arg->coh, oid, DAOS_IOD_ARRAY, arg);
	data_nr = ec_data_nr_get(oid);
	full_update_size = 3 * ((daos_size_t)data_nr) * EC_CELL_SIZE;
	partial_update_size = EC_CELL_SIZE / 2;

	data = (char *)malloc(full_update_size);
	assert_true(data != NULL);
	verify_data = (char *)malloc(full_update_size);
	assert_true(verify_data != NULL);

	/* 3 full stripes update */
	req.iod_type = DAOS_IOD_ARRAY;
	recx.rx_nr = full_update_size;
	recx.rx_idx =  0;
	memset(data, 'a', full_update_size);
	memcpy(verify_data, data, full_update_size);
	insert_recxs("d_key1", "a_key", 1, DAOS_TX_NONE, &recx, 1,
		     data, full_update_size, &req);
	insert_recxs("d_key2", "a_key", 1, DAOS_TX_NONE, &recx, 1,
		     data, full_update_size, &req);

	/* then partial stripe update */
	for (i = 0; i < 12; i++) {
		char *buffer = data + i * EC_CELL_SIZE;
		char *verify_buffer = verify_data + i * EC_CELL_SIZE;

		req.iod_type = DAOS_IOD_ARRAY;
		recx.rx_nr = partial_update_size;
		recx.rx_idx = i * EC_CELL_SIZE;

		memset(buffer, 'a' + i, partial_update_size);
		memcpy(verify_buffer, buffer, partial_update_size);

		insert_recxs("d_key1", "a_key", 1, DAOS_TX_NONE, &recx, 1,
			     buffer, partial_update_size, &req);
		insert_recxs("d_key2", "a_key", 1, DAOS_TX_NONE, &recx, 1,
			     buffer, partial_update_size, &req);
	}

	trigger_and_wait_ec_aggreation_2dkeys(arg, &oid, 1, "d_key1", "d_key2", "a_key", 0,
					      full_update_size, false);

	ec_verify_parity_data_fail2shards(&req, "d_key1", "a_key", (daos_size_t)0, full_update_size,
					  verify_data, DAOS_TX_NONE, 0, 2);
	ec_verify_parity_data_fail2shards(&req, "d_key1", "a_key", (daos_size_t)0, full_update_size,
					  verify_data, DAOS_TX_NONE, 3, 4);
	ec_verify_parity_data_fail2shards(&req, "d_key1", "a_key", (daos_size_t)0, full_update_size,
					  verify_data, DAOS_TX_NONE, 4, 5);
	ec_verify_parity_data_fail2shards(&req, "d_key2", "a_key", (daos_size_t)0, full_update_size,
					  verify_data, DAOS_TX_NONE, 0, 3);
	ec_verify_parity_data_fail2shards(&req, "d_key2", "a_key", (daos_size_t)0, full_update_size,
					  verify_data, DAOS_TX_NONE, 3, 4);
	ec_verify_parity_data_fail2shards(&req, "d_key2", "a_key", (daos_size_t)0, full_update_size,
					  verify_data, DAOS_TX_NONE, 4, 5);
	free(data);
	free(verify_data);
}

static void
ec_partial_full_update_agg(void **state)
{
	test_arg_t	*arg = *state;
	struct ioreq	req;
	daos_obj_id_t	oid;
	daos_recx_t	recx;
	int		i;
	char		*data;
	char		*verify_data;
	int		data_nr;
	daos_size_t	full_update_size;
	daos_size_t	partial_update_size;

	FAULT_INJECTION_REQUIRED();

	test_runnable_or_skip(arg, 6);

	daos_pool_set_prop(arg->pool.pool_uuid, "reclaim", "time");
	oid = daos_test_oid_gen(arg->coh, ec_obj_class, 0, 0, arg->myrank);
	ioreq_init(&req, arg->coh, oid, DAOS_IOD_ARRAY, arg);
	data_nr = ec_data_nr_get(oid);
	full_update_size = 3 * ((daos_size_t)data_nr) * EC_CELL_SIZE;
	partial_update_size = EC_CELL_SIZE / 2;

	data = (char *)malloc(full_update_size);
	assert_true(data != NULL);
	verify_data = (char *)malloc(full_update_size);
	assert_true(verify_data != NULL);

	/* partial stripe update */
	for (i = 0; i < 12; i++) {
		char *buffer = data + i * EC_CELL_SIZE;
		char *verify_buffer = verify_data + i * EC_CELL_SIZE;

		req.iod_type = DAOS_IOD_ARRAY;
		recx.rx_nr = partial_update_size;
		recx.rx_idx = i * EC_CELL_SIZE;

		memset(buffer, 'a' + i, partial_update_size);
		memcpy(verify_buffer, buffer, partial_update_size);

		insert_recxs("d_key", "a_key", 1, DAOS_TX_NONE, &recx, 1,
			     buffer, partial_update_size, &req);
	}

	/* then full stripes update */
	req.iod_type = DAOS_IOD_ARRAY;
	recx.rx_nr = full_update_size;
	recx.rx_idx =  0;
	memset(data, 'a', full_update_size);
	memcpy(verify_data, data, full_update_size);
	insert_recxs("d_key", "a_key", 1, DAOS_TX_NONE, &recx, 1,
		     data, full_update_size, &req);

	trigger_and_wait_ec_aggreation(arg, &oid, 1, "d_key", "a_key", 0,
				       full_update_size, DAOS_FORCE_EC_AGG);

	ec_verify_parity_data(&req, "d_key", "a_key", (daos_size_t)0,
			      full_update_size, verify_data, DAOS_TX_NONE, true);

	ioreq_fini(&req);
	free(data);
	free(verify_data);
}

void
dfs_ec_check_size_internal(void **state, unsigned fail_loc)
{
	dfs_t		*dfs_mt;
	daos_handle_t	co_hdl;
	test_arg_t	*arg = *state;
	d_sg_list_t	sgl;
	d_iov_t		iov;
	dfs_obj_t	*obj;
	daos_size_t	buf_size = 10 * 1024;
	daos_size_t	chunk_size = 32 * 1024 * 4;
	uuid_t		co_uuid;
	char		str[37];
	char		filename[32];
	struct stat	st;
	char		*buf;
	int		i;
	daos_obj_id_t	oid;
	int		rc;
	dfs_attr_t	attr = {};

	attr.da_props = daos_prop_alloc(2);
	assert_non_null(attr.da_props);
	attr.da_props->dpp_entries[0].dpe_type = DAOS_PROP_CO_EC_CELL_SZ;
	attr.da_props->dpp_entries[0].dpe_val = 1 << 15;
	attr.da_props->dpp_entries[1].dpe_type = DAOS_PROP_CO_REDUN_LVL;
	attr.da_props->dpp_entries[1].dpe_val = DAOS_PROP_CO_REDUN_RANK;
	rc = dfs_cont_create(arg->pool.poh, &co_uuid, &attr, &co_hdl, &dfs_mt);
	daos_prop_free(attr.da_props);

	assert_int_equal(rc, 0);
	printf("Created DFS Container "DF_UUIDF"\n", DP_UUID(co_uuid));

	D_ALLOC(buf, buf_size);
	assert_true(buf != NULL);

	sprintf(filename, "ec_file");
	rc = dfs_open(dfs_mt, NULL, filename, S_IFREG | S_IWUSR | S_IRUSR,
		      O_RDWR | O_CREAT, OC_EC_4P2G1, chunk_size,
		      NULL, &obj);
	assert_int_equal(rc, 0);

	dfs_obj2id(obj, &oid);
	d_iov_set(&iov, buf, buf_size);
	sgl.sg_nr = 1;
	sgl.sg_nr_out = 1;
	sgl.sg_iovs = &iov;

	for (i = 0; i < 30; i++) {
		rc = dfs_write(dfs_mt, obj, &sgl, i * buf_size, NULL);
		assert_int_equal(rc, 0);
		daos_fail_loc_set(fail_loc);
		/* Size query for EC object actually does client dispatch
		 * if the parity(dtx leader) are gone, so it meet uncommitted
		 * DTX, size query might give incorrect size, and we do not
		 * do retry for this case at the moment. So let's do obj_verify
		 * to do dtx sync to avoid uncommitted DTX for this test case.
		 */
		daos_obj_verify(co_hdl, oid, DAOS_EPOCH_MAX);
		rc = dfs_stat(dfs_mt, NULL, filename, &st);
		assert_int_equal(rc, 0);
		assert_int_equal(st.st_size, (i + 1) * buf_size);
		daos_fail_loc_set(0);
	}

	daos_fail_loc_set(fail_loc);

	rc = dfs_stat(dfs_mt, NULL, filename, &st);
	assert_int_equal(rc, 0);
	assert_int_equal(st.st_size, i * buf_size);
	for (i = 0; i < 10; i++) {
		daos_fail_loc_set(0);
		rc = dfs_punch(dfs_mt, obj, (daos_off_t)(i * buf_size),
			       (daos_size_t)buf_size);
		assert_int_equal(rc, 0);
		daos_fail_loc_set(fail_loc);
		daos_obj_verify(co_hdl, oid, DAOS_EPOCH_MAX);
		rc = dfs_stat(dfs_mt, NULL, filename, &st);
		assert_int_equal(rc, 0);
		assert_int_equal(st.st_size, 30 * buf_size);
	}
	for (i = 30; i > 10; i--) {
		daos_fail_loc_set(0);
		rc = dfs_punch(dfs_mt, obj, (daos_off_t)((i - 1) * buf_size),
			       (daos_size_t)buf_size);
		assert_int_equal(rc, 0);
		daos_fail_loc_set(fail_loc);
		daos_obj_verify(co_hdl, oid, DAOS_EPOCH_MAX);
		rc = dfs_stat(dfs_mt, NULL, filename, &st);
		assert_int_equal(rc, 0);
		assert_int_equal(st.st_size, (i - 1) * buf_size);
	}

	rc = dfs_stat(dfs_mt, NULL, filename, &st);
	assert_int_equal(rc, 0);
	/**
	 * NB: the last dfs_punch will set the file size to 10 * buf_size,
	 * instead of 0
	 **/
	assert_int_equal(st.st_size, 10 * buf_size);

	rc = dfs_stat(dfs_mt, NULL, filename, &st);
	daos_fail_loc_set(0);

	rc = dfs_release(obj);
	assert_int_equal(rc, 0);

	D_FREE(buf);
	rc = dfs_umount(dfs_mt);
	assert_int_equal(rc, 0);

	rc = daos_cont_close(co_hdl, NULL);
	assert_rc_equal(rc, 0);

	uuid_unparse(co_uuid, str);
	rc = daos_cont_destroy(arg->pool.poh, str, 1, NULL);
	assert_rc_equal(rc, 0);
}

static void
dfs_ec_check_size(void **state)
{
	dfs_ec_check_size_internal(state, 0);
}

static void
dfs_ec_check_size_nonparity(void **state)
{
	dfs_ec_check_size_internal(state, DAOS_OBJ_SKIP_PARITY |
					  DAOS_FAIL_ALWAYS);
}

static void
ec_fail_agg_internal(void **state, unsigned fail_loc)
{
	test_arg_t	*arg = *state;
	struct ioreq	req;
	daos_obj_id_t	oid;
	int		i;
	char		*data;
	char		*verify_data;

	test_runnable_or_skip(arg, 6);

	daos_pool_set_prop(arg->pool.pool_uuid, "reclaim", "time");
	data = (char *)malloc(EC_CELL_SIZE);
	assert_true(data != NULL);
	verify_data = (char *)malloc(EC_CELL_SIZE);
	assert_true(verify_data != NULL);
	oid = daos_test_oid_gen(arg->coh, ec_obj_class, 0, 0, arg->myrank);
	ioreq_init(&req, arg->coh, oid, DAOS_IOD_ARRAY, arg);
	for (i = 0; i < 10; i++) {
		daos_recx_t recx;

		req.iod_type = DAOS_IOD_ARRAY;
		recx.rx_nr = EC_CELL_SIZE;
		recx.rx_idx = i * EC_CELL_SIZE;
		memset(data, 'a' + i, EC_CELL_SIZE);
		insert_recxs("d_key", "a_key", 1, DAOS_TX_NONE, &recx, 1,
			     data, EC_CELL_SIZE, &req);
	}

	/* fail the aggregation */
	trigger_and_wait_ec_aggreation(arg, &oid, 1, "d_key", "a_key", 0,
				       EC_CELL_SIZE * 8, fail_loc);

	for (i = 0; i < 10; i++) {
		daos_off_t offset = i * EC_CELL_SIZE;

		memset(verify_data, 'a' + i, EC_CELL_SIZE);
		ec_verify_parity_data(&req, "d_key", "a_key", offset,
				      (daos_size_t)EC_CELL_SIZE, verify_data,
				      DAOS_TX_NONE, true);
	}
	ioreq_fini(&req);
	free(data);
	free(verify_data);
}

static void
ec_agg_fail(void **state)
{
	ec_fail_agg_internal(state, DAOS_FORCE_EC_AGG_FAIL);
}

static void
ec_agg_peer_fail(void **state)
{
	ec_fail_agg_internal(state, DAOS_FORCE_EC_AGG_PEER_FAIL);
}

static void
ec_singv_array_mixed_io(void **state)
{
#define NUM_AKEYS 6
	test_arg_t	*arg = *state;
	daos_obj_id_t	 oid;
	daos_handle_t	 oh;
	d_iov_t		 dkey;
	d_sg_list_t	 sgl[NUM_AKEYS + 1];
	d_iov_t	 sg_iov[NUM_AKEYS];
	daos_iod_t	 iod[NUM_AKEYS + 1];
	daos_recx_t	 recx[NUM_AKEYS];
	char		*buf[NUM_AKEYS];
	char		*akey[NUM_AKEYS];
	const char	*akey_fmt = "akey%d";
	int		 i, rc;
	daos_size_t	 size = 131071;

	test_runnable_or_skip(arg, 6);

	/** open object */
	oid = daos_test_oid_gen(arg->coh, ec_obj_class, 0, 0, arg->myrank);
	rc = daos_obj_open(arg->coh, oid, DAOS_OO_RW, &oh, NULL);
	assert_rc_equal(rc, 0);

	/** init dkey */
	d_iov_set(&dkey, "dkey", strlen("dkey"));

	for (i = 0; i < NUM_AKEYS; i++) {
		D_ALLOC(akey[i], strlen(akey_fmt) + 1);
		sprintf(akey[i], akey_fmt, i);

		D_ALLOC(buf[i], size * (i + 1));
		assert_non_null(buf[i]);

		dts_buf_render(buf[i], size * (i + 1));

		/** init scatter/gather */
		d_iov_set(&sg_iov[i], buf[i], size * (i + 1));
		sgl[i].sg_nr		= 1;
		sgl[i].sg_nr_out	= 0;
		sgl[i].sg_iovs		= &sg_iov[i];

		/** init I/O descriptor */
		d_iov_set(&iod[i].iod_name, akey[i], strlen(akey[i]));
		iod[i].iod_nr		= 1;
		if (i % 2 == 0) {
			if (i == 0)
				iod[i].iod_size = 5;
			else
				iod[i].iod_size	= size * (i + 1);
			iod[i].iod_recxs	= NULL;
			iod[i].iod_type		= DAOS_IOD_SINGLE;
		} else {
			iod[i].iod_size		= 1;
			recx[i].rx_idx		= 0;
			recx[i].rx_nr		= size * (i + 1);
			iod[i].iod_recxs	= &recx[i];
			iod[i].iod_type		= DAOS_IOD_ARRAY;
		}
	}

	/** update record */
	rc = daos_obj_update(oh, DAOS_TX_NONE, 0, &dkey, NUM_AKEYS, iod, sgl,
			     NULL);
	assert_rc_equal(rc, 0);

	/** fetch record size */
	for (i = 0; i < NUM_AKEYS; i++)
		iod[i].iod_size	= DAOS_REC_ANY;

	rc = daos_obj_fetch(oh, DAOS_TX_NONE, 0, &dkey, NUM_AKEYS, iod, NULL,
			    NULL, NULL);
	assert_rc_equal(rc, 0);
	for (i = 0; i < NUM_AKEYS; i++) {
		if (i % 2 == 0) {
			if (i == 0)
				assert_int_equal(iod[i].iod_size, 5);
			else
				assert_int_equal(iod[i].iod_size, size * (i + 1));
		} else {
			assert_int_equal(iod[i].iod_size, 1);
		}
	}

	for (i = 0; i < NUM_AKEYS; i++)
		d_iov_set(&sg_iov[i], buf[i], size * (i + 1));

	/* one more akey fetch for non-exist single-value */
	d_iov_set(&iod[NUM_AKEYS].iod_name, "non_exist_akey_111", strlen("non_exist_akey_111"));
	iod[NUM_AKEYS].iod_recxs	= NULL;
	iod[NUM_AKEYS].iod_type		= DAOS_IOD_SINGLE;
	iod[NUM_AKEYS].iod_size		= 0;
	iod[NUM_AKEYS].iod_nr		= 1;
	sgl[NUM_AKEYS]			= sgl[NUM_AKEYS - 1];

	rc = daos_obj_fetch(oh, DAOS_TX_NONE, 0, &dkey, NUM_AKEYS + 1, iod, sgl,
			    NULL, NULL);
	assert_rc_equal(rc, 0);

	/** close object */
	rc = daos_obj_close(oh, NULL);
	assert_rc_equal(rc, 0);

	for (i = 0; i < NUM_AKEYS; i++) {
		D_FREE(akey[i]);
		D_FREE(buf[i]);
	}
}

#define SNAP_CNT 3
static void
ec_full_stripe_snapshot(void **state)
{
	test_arg_t	*arg = *state;
	daos_obj_id_t	oid;
	struct ioreq	req;
	daos_epoch_t	snap_epoch[SNAP_CNT];
	daos_size_t	stripe_size;
	char		*data;
	char		*verify_data;
	int		i;

	test_runnable_or_skip(arg, 6);

	daos_pool_set_prop(arg->pool.pool_uuid, "reclaim", "time");
	oid = daos_test_oid_gen(arg->coh, ec_obj_class, 0, 0, arg->myrank);
	ioreq_init(&req, arg->coh, oid, DAOS_IOD_ARRAY, arg);
	stripe_size = ec_data_nr_get(oid) * (daos_size_t)EC_CELL_SIZE;
	data = (char *)malloc(stripe_size);
	assert_true(data != NULL);
	verify_data = (char *)malloc(stripe_size);
	assert_true(verify_data != NULL);

	for (i = 0; i < SNAP_CNT; i++) {
		daos_recx_t recx;

		req.iod_type = DAOS_IOD_ARRAY;
		recx.rx_nr = stripe_size;
		recx.rx_idx = 0;
		memset(data, 'a' + i, stripe_size);
		insert_recxs("d_key", "a_key", 1, DAOS_TX_NONE, &recx, 1,
			     data, stripe_size, &req);
		daos_cont_create_snap(arg->coh, &snap_epoch[i], NULL, NULL);
	}

	for (i = 0; i < SNAP_CNT; i++) {
		daos_handle_t		th_open;
		daos_epoch_range_t	epr;
		int			rc;

		daos_tx_open_snap(arg->coh, snap_epoch[i], &th_open, NULL);
		memset(verify_data, 'a' + i, stripe_size);
		ec_verify_parity_data(&req, "d_key", "a_key", 0, stripe_size,
				      verify_data, th_open, false);
		daos_tx_close(th_open, NULL);

		epr.epr_hi = epr.epr_lo = snap_epoch[i];
		trigger_and_wait_ec_aggreation(arg, &oid, 1, "d_key", "a_key", 0,
					       stripe_size, DAOS_FORCE_EC_AGG);
		rc = daos_cont_destroy_snap(arg->coh, epr, NULL);
		assert_success(rc);
	}

	ioreq_fini(&req);
}

static void
ec_partial_stripe_snapshot_internal(void **state, int data_size)
{
	test_arg_t	*arg = *state;
	daos_obj_id_t	oid;
	struct ioreq	req;
	daos_epoch_t	snap_epoch[SNAP_CNT];
	daos_size_t	stripe_size;
	char		*data;
	char		*verify_data;
	int		i;

	FAULT_INJECTION_REQUIRED();

	test_runnable_or_skip(arg, 6);

	daos_pool_set_prop(arg->pool.pool_uuid, "reclaim", "time");
	oid = daos_test_oid_gen(arg->coh, ec_obj_class, 0, 0, arg->myrank);
	ioreq_init(&req, arg->coh, oid, DAOS_IOD_ARRAY, arg);
	stripe_size = ec_data_nr_get(oid) * (daos_size_t)data_size;
	data = (char *)malloc(stripe_size);
	assert_true(data != NULL);
	verify_data = (char *)malloc(stripe_size);
	assert_true(verify_data != NULL);

	for (i = 0; i < SNAP_CNT; i++) {
		daos_recx_t recx;
		int	    j;

		req.iod_type = DAOS_IOD_ARRAY;

		for (j = 0; j < ec_data_nr_get(oid); j++) {
			recx.rx_nr = data_size;
			recx.rx_idx = j * data_size;
			memset(data, 'a' + i, stripe_size);
			insert_recxs("d_key", "a_key", 1, DAOS_TX_NONE, &recx,
				     1, data, stripe_size, &req);
		}
		daos_cont_create_snap(arg->coh, &snap_epoch[i], NULL, NULL);
	}

	trigger_and_wait_ec_aggreation(arg, &oid, 1, "d_key", "a_key", 0,
				       ec_data_nr_get(oid) * EC_CELL_SIZE,
				       DAOS_FORCE_EC_AGG);
	for (i = 0; i < SNAP_CNT; i++) {
		daos_handle_t		th_open;
		daos_epoch_range_t	epr;
		int			rc;

		daos_tx_open_snap(arg->coh, snap_epoch[i], &th_open, NULL);
		memset(verify_data, 'a' + i, stripe_size);
		ec_verify_parity_data(&req, "d_key", "a_key", 0, stripe_size,
				      verify_data, th_open, true);
		daos_tx_close(th_open, NULL);

		trigger_and_wait_ec_aggreation(arg, &oid, 1, "d_key", "a_key", 0,
					       ec_data_nr_get(oid) * EC_CELL_SIZE,
					       DAOS_FORCE_EC_AGG);
		epr.epr_hi = epr.epr_lo = snap_epoch[i];
		rc = daos_cont_destroy_snap(arg->coh, epr, NULL);
		assert_success(rc);
	}

	free(data);
	free(verify_data);
	ioreq_fini(&req);
}

static void
ec_partial_stripe_snapshot(void **state)
{
	return ec_partial_stripe_snapshot_internal(state, EC_CELL_SIZE);
}

static void
ec_partial_stripe_cross_boundry_snapshot(void **state)
{
	return ec_partial_stripe_snapshot_internal(state, EC_CELL_SIZE + 100);
}

void
ec_punch_check_size(void **state)
{
	dfs_t		*dfs_mt;
	daos_handle_t	co_hdl;
	test_arg_t	*arg = *state;
	d_sg_list_t	sgl;
	d_iov_t		iov;
	dfs_obj_t	*obj;
	daos_size_t	buf_size = 256 * 1024;
	daos_size_t	chunk_size = 128 * 1024;
	uuid_t		co_uuid;
	char		str[37];
	char		filename[32];
	struct stat	st;
	char		*buf;
	int		i;
	daos_obj_id_t	oid;
	int		rc;
	dfs_attr_t	attr = {};

	attr.da_props = daos_prop_alloc(2);
	assert_non_null(attr.da_props);
	attr.da_props->dpp_entries[0].dpe_type = DAOS_PROP_CO_EC_CELL_SZ;
	attr.da_props->dpp_entries[0].dpe_val = 1 << 15;
	attr.da_props->dpp_entries[1].dpe_type = DAOS_PROP_CO_REDUN_LVL;
	attr.da_props->dpp_entries[1].dpe_val = DAOS_PROP_CO_REDUN_RANK;
	rc = dfs_cont_create(arg->pool.poh, &co_uuid, &attr, &co_hdl, &dfs_mt);
	daos_prop_free(attr.da_props);
	assert_int_equal(rc, 0);
	printf("Created DFS Container "DF_UUIDF"\n", DP_UUID(co_uuid));

	D_ALLOC(buf, buf_size);
	assert_true(buf != NULL);

	sprintf(filename, "ec_file");
	rc = dfs_open(dfs_mt, NULL, filename, S_IFREG | S_IWUSR | S_IRUSR,
		      O_RDWR | O_CREAT, OC_EC_4P2G1, chunk_size,
		      NULL, &obj);
	assert_int_equal(rc, 0);

	dfs_obj2id(obj, &oid);
	d_iov_set(&iov, buf, buf_size);
	sgl.sg_nr = 1;
	sgl.sg_nr_out = 1;
	sgl.sg_iovs = &iov;

	rc = dfs_write(dfs_mt, obj, &sgl, 0, NULL);
	assert_int_equal(rc, 0);

	for (i = 130; i < 256; i++) {
		rc = dfs_punch(dfs_mt, obj, (daos_off_t)(i * 1024), (daos_size_t)1024);
		assert_int_equal(rc, 0);

		rc = dfs_stat(dfs_mt, NULL, filename, &st);
		assert_int_equal(rc, 0);
		if (i < 255)
			assert_int_equal(st.st_size, 256 * 1024);
		else
			assert_int_equal(st.st_size, 255 * 1024); /* The last punch */
	}

	rc = dfs_release(obj);
	assert_int_equal(rc, 0);

	sprintf(filename, "ec_file1");
	rc = dfs_open(dfs_mt, NULL, filename, S_IFREG | S_IWUSR | S_IRUSR,
		      O_RDWR | O_CREAT, OC_EC_4P2G1, chunk_size,
		      NULL, &obj);
	assert_int_equal(rc, 0);

	dfs_obj2id(obj, &oid);
	d_iov_set(&iov, buf, buf_size/2);
	sgl.sg_nr = 1;
	sgl.sg_nr_out = 1;
	sgl.sg_iovs = &iov;

	rc = dfs_write(dfs_mt, obj, &sgl, 0, NULL);
	assert_int_equal(rc, 0);

	for (i = 0; i < 120; i++) {
		rc = dfs_punch(dfs_mt, obj, (daos_off_t)(((128 - i - 1) * 1024)),
			       (daos_size_t)1024);
		assert_int_equal(rc, 0);

		rc = dfs_stat(dfs_mt, NULL, filename, &st);
		assert_int_equal(rc, 0);
		assert_int_equal(st.st_size, (128 - i - 1) * 1024);
	}

	rc = dfs_release(obj);
	assert_int_equal(rc, 0);

	D_FREE(buf);
	rc = dfs_umount(dfs_mt);
	assert_int_equal(rc, 0);

	rc = daos_cont_close(co_hdl, NULL);
	assert_rc_equal(rc, 0);

	uuid_unparse(co_uuid, str);
	rc = daos_cont_destroy(arg->pool.poh, str, 1, NULL);
	assert_rc_equal(rc, 0);
}

static void
ec_singv_overwrite_oc(void **state, unsigned int ec_oc)
{
#define NUM_AKEYS	6
#define SMALL_SIZE	32
	test_arg_t	*arg = *state;
	daos_obj_id_t	 oid;
	daos_handle_t	 oh;
	d_iov_t		 dkey;
	d_sg_list_t	 sgl[NUM_AKEYS];
	d_iov_t	 sg_iov[NUM_AKEYS];
	daos_iod_t	 iod[NUM_AKEYS];
	char		*buf[NUM_AKEYS];
	char		*akey[NUM_AKEYS];
	char		*fetch_buf[NUM_AKEYS];
	const char	*akey_fmt = "akey%d";
	int		 i, rc;
	daos_size_t	 size;

	test_runnable_or_skip(arg, 6);

	/** open object */
	oid = daos_test_oid_gen(arg->coh, ec_oc, 0, 0, arg->myrank);
	rc = daos_obj_open(arg->coh, oid, DAOS_OO_RW, &oh, NULL);
	assert_rc_equal(rc, 0);

	/** init dkey */
	d_iov_set(&dkey, "dkey", strlen("dkey"));

	/** update record */
	for (i = 0; i < NUM_AKEYS; i++) {
		D_ALLOC(akey[i], strlen(akey_fmt) + 1);
		sprintf(akey[i], akey_fmt, i);

		if (i % 2 == 0)
			size = SMALL_SIZE;
		else
			size = SMALL_SIZE + i * 8192;
		D_ALLOC(buf[i], size);
		assert_non_null(buf[i]);

		dts_buf_render(buf[i], size);

		/** init scatter/gather */
		d_iov_set(&sg_iov[i], buf[i], size);
		sgl[i].sg_nr		= 1;
		sgl[i].sg_nr_out	= 0;
		sgl[i].sg_iovs		= &sg_iov[i];

		/** init I/O descriptor */
		d_iov_set(&iod[i].iod_name, akey[i], strlen(akey[i]));
		iod[i].iod_nr		= 1;
		iod[i].iod_size		= size;
		iod[i].iod_recxs	= NULL;
		iod[i].iod_type		= DAOS_IOD_SINGLE;
	}
	rc = daos_obj_update(oh, DAOS_TX_NONE, 0, &dkey, NUM_AKEYS, iod, sgl,
			     NULL);
	assert_rc_equal(rc, 0);
	for (i = 0; i < NUM_AKEYS; i++)
		D_FREE(buf[i]);

	/** overwrite record with different size (smaller or larger) */
	for (i = 0; i < NUM_AKEYS; i++) {
		D_ALLOC(akey[i], strlen(akey_fmt) + 1);
		sprintf(akey[i], akey_fmt, i);

		if (i % 2 == 1)
			size = SMALL_SIZE;
		else
			size = SMALL_SIZE + i * 8192;
		D_ALLOC(buf[i], size);
		assert_non_null(buf[i]);

		dts_buf_render(buf[i], size);

		/** init scatter/gather */
		d_iov_set(&sg_iov[i], buf[i], size);
		sgl[i].sg_nr		= 1;
		sgl[i].sg_nr_out	= 0;
		sgl[i].sg_iovs		= &sg_iov[i];

		/** init I/O descriptor */
		d_iov_set(&iod[i].iod_name, akey[i], strlen(akey[i]));
		iod[i].iod_nr		= 1;
		iod[i].iod_size		= size;
		iod[i].iod_recxs	= NULL;
		iod[i].iod_type		= DAOS_IOD_SINGLE;
	}
	rc = daos_obj_update(oh, DAOS_TX_NONE, 0, &dkey, NUM_AKEYS, iod, sgl,
			     NULL);
	assert_rc_equal(rc, 0);

	/** fetch record size */
	for (i = 0; i < NUM_AKEYS; i++)
		iod[i].iod_size	= DAOS_REC_ANY;

	rc = daos_obj_fetch(oh, DAOS_TX_NONE, 0, &dkey, NUM_AKEYS, iod, NULL,
			    NULL, NULL);
	assert_rc_equal(rc, 0);
	for (i = 0; i < NUM_AKEYS; i++) {
		if (i % 2 == 1)
			assert_int_equal(iod[i].iod_size, SMALL_SIZE);
		else
			assert_int_equal(iod[i].iod_size, SMALL_SIZE + i * 8192);
	}

	/** fetch record and compare */
	for (i = 0; i < NUM_AKEYS; i++) {
		if (i % 2 == 1)
			size = SMALL_SIZE;
		else
			size = SMALL_SIZE + i * 8192;

		D_ALLOC(fetch_buf[i], size);
		assert_non_null(fetch_buf[i]);
		d_iov_set(&sg_iov[i], fetch_buf[i], size);
	}

	rc = daos_obj_fetch(oh, DAOS_TX_NONE, 0, &dkey, NUM_AKEYS, iod, sgl,
			    NULL, NULL);
	assert_rc_equal(rc, 0);

	for (i = 0; i < NUM_AKEYS; i++) {
		if (i % 2 == 1)
			size = SMALL_SIZE;
		else
			size = SMALL_SIZE + i * 8192;
		assert_memory_equal(buf[i], fetch_buf[i], size);
	}

	/** close object */
	rc = daos_obj_close(oh, NULL);
	assert_rc_equal(rc, 0);

	for (i = 0; i < NUM_AKEYS; i++) {
		D_FREE(akey[i]);
		D_FREE(buf[i]);
		D_FREE(fetch_buf[i]);
	}
}

static void
ec_singv_overwrite(void **state)
{
	test_arg_t	*arg = *state;

	test_runnable_or_skip(arg, 6);

	ec_singv_overwrite_oc(state, OC_EC_2P1G1);
	ec_singv_overwrite_oc(state, OC_EC_2P1G2);
	ec_singv_overwrite_oc(state, OC_EC_4P2G1);
}


static void
ec_singv_size_fetch_oc(void **state, unsigned int ec_oc, uint32_t old_len, uint32_t new_len)
{
	test_arg_t	*arg = *state;
	daos_obj_id_t	 oid;
	daos_handle_t	 oh;
	d_iov_t		 dkey;
	d_sg_list_t	 sgl;
	d_iov_t		 sg_iov;
	daos_iod_t	 iod;
	char		*buf;
	char		*akey = "akey_singv_test";
	char		*fetch_buf;
	uint32_t	 length;
	daos_size_t	 size;
	bool		 degraded_test = false;
	uint16_t	 fail_shards[2];
	uint64_t	 fail_val;
	struct daos_oclass_attr	*oca;
	int		 rc;

	/** open object */
	oid = daos_test_oid_gen(arg->coh, ec_oc, 0, 0, arg->myrank);
	rc = daos_obj_open(arg->coh, oid, DAOS_OO_RW, &oh, NULL);
	assert_rc_equal(rc, 0);
	oca = daos_oclass_attr_find(oid, NULL);

	/** init dkey */
	d_iov_set(&dkey, "dkey", strlen("dkey"));

	/** firstly update with old_len, then overwrite with new_len */
	size = old_len;
	D_ALLOC(buf, size);
	assert_non_null(buf);
	dts_buf_render(buf, size);
	d_iov_set(&sg_iov, buf, size);
	sgl.sg_nr	= 1;
	sgl.sg_nr_out	= 0;
	sgl.sg_iovs	= &sg_iov;
	d_iov_set(&iod.iod_name, akey, strlen(akey));
	iod.iod_nr	= 1;
	iod.iod_size	= size;
	iod.iod_recxs	= NULL;
	iod.iod_type	= DAOS_IOD_SINGLE;
	rc = daos_obj_update(oh, DAOS_TX_NONE, 0, &dkey, 1, &iod, &sgl, NULL);
	assert_rc_equal(rc, 0);

	if (new_len != 0) {
		D_FREE(buf);
		size = new_len;
		D_ALLOC(buf, size);
		assert_non_null(buf);
		dts_buf_render(buf, size);
		d_iov_set(&sg_iov, buf, size);
		iod.iod_size	= size;
		rc = daos_obj_update(oh, DAOS_TX_NONE, 0, &dkey, 1, &iod, &sgl, NULL);
		assert_rc_equal(rc, 0);
		length = new_len;
	} else {
		length = old_len;
	}

deg_test:
	size = new_len != 0 ? new_len : old_len;
	if (degraded_test) {
		fail_shards[0] = 0;
		fail_shards[1] = 3;
		if (oca->u.ec.e_p > 1)
			fail_val = daos_shard_fail_value(fail_shards, 2);
		else
			fail_val = daos_shard_fail_value(fail_shards, 1);
		daos_fail_value_set(fail_val);
		daos_fail_loc_set(DAOS_FAIL_SHARD_OPEN | DAOS_FAIL_ALWAYS);
	}

	/** fetch record size */
	print_message("fetch iod_size with NULL sgl\n");
	iod.iod_size	= DAOS_REC_ANY;
	rc = daos_obj_fetch(oh, DAOS_TX_NONE, 0, &dkey, 1, &iod, NULL, NULL, NULL);
	assert_rc_equal(rc, 0);
	assert_int_equal(iod.iod_size, size);

	/** fetch with unknown size and matched buffer */
	size = length;
	D_ALLOC(fetch_buf, size);
	assert_non_null(fetch_buf);
	print_message("fetch with unknown size and matched buffer\n");
	d_iov_set(&sg_iov, fetch_buf, size);
	iod.iod_size	= DAOS_REC_ANY;
	rc = daos_obj_fetch(oh, DAOS_TX_NONE, 0, &dkey, 1, &iod, &sgl, NULL, NULL);
	assert_rc_equal(rc, 0);
	assert_int_equal(iod.iod_size, length);
	assert_memory_equal(buf, fetch_buf, length);
	D_FREE(fetch_buf);

	/** fetch with larger buffer */
	size = length + 17 * 1024;
	D_ALLOC(fetch_buf, size);
	assert_non_null(fetch_buf);

	/* fetch with UNKNOWN iod_size */
	print_message("fetch with zero iod_size and larger buffer\n");
	d_iov_set(&sg_iov, fetch_buf, size);
	iod.iod_size	= DAOS_REC_ANY;
	rc = daos_obj_fetch(oh, DAOS_TX_NONE, 0, &dkey, 1, &iod, &sgl, NULL, NULL);
	assert_rc_equal(rc, 0);
	assert_int_equal(iod.iod_size, length);
	assert_memory_equal(buf, fetch_buf, length);
	/* extra buffer should not be touched by the fetch, not required for now */
	/*
	 * for (i = 0; i < size - length; i++)
	 *	D_ASSERTF(fetch_buf[length + i] == 0, "fetch_buf[%d]: %d\n",
	 *		  length + i, fetch_buf[length + i]);
	 */
	memset(fetch_buf, 0, size);

	/* fetch with incorrect smaller iod_size */
	d_iov_set(&sg_iov, fetch_buf, size);
	iod.iod_size	= 7;
	print_message("fetch with smaller incorrect iod_size\n");
	rc = daos_obj_fetch(oh, DAOS_TX_NONE, 0, &dkey, 1, &iod, &sgl, NULL, NULL);
	assert_rc_equal(rc, -DER_REC2BIG);
	assert_int_equal(iod.iod_size, length);
	memset(fetch_buf, 0, size);

	print_message("fetch with replied correct iod_size\n");
	rc = daos_obj_fetch(oh, DAOS_TX_NONE, 0, &dkey, 1, &iod, &sgl, NULL, NULL);
	assert_rc_equal(rc, 0);
	assert_int_equal(iod.iod_size, length);
	assert_memory_equal(buf, fetch_buf, length);
	memset(fetch_buf, 0, size);

	/* fetch with incorrect larger iod_size */
	d_iov_set(&sg_iov, fetch_buf, size);
	iod.iod_size	= length + 111;
	print_message("fetch with larger incorrect iod_size\n");
	rc = daos_obj_fetch(oh, DAOS_TX_NONE, 0, &dkey, 1, &iod, &sgl, NULL, NULL);
	assert_rc_equal(rc, 0);
	assert_int_equal(iod.iod_size, length);
	assert_memory_equal(buf, fetch_buf, length);
	memset(fetch_buf, 0, size);

	if (!degraded_test) {
		degraded_test = true;
		print_message("run same tests in degraded mode ...\n");
		goto deg_test;
	}

	daos_fail_value_set(0);
	daos_fail_loc_set(0);

	/** close object */
	rc = daos_obj_close(oh, NULL);
	assert_rc_equal(rc, 0);

	D_FREE(buf);
	D_FREE(fetch_buf);
}

static void
ec_singv_diff_size_fetch(void **state)
{
	test_arg_t	*arg = *state;

	test_runnable_or_skip(arg, 6);

	print_message("test OC_EC_2P1G1, small singv 511B\n");
	ec_singv_size_fetch_oc(state, OC_EC_2P1G1, 511, 0);
	print_message("test OC_EC_2P1G1, long singv 16KB\n");
	ec_singv_size_fetch_oc(state, OC_EC_2P1G1, 16 * 1024, 0);
	print_message("test OC_EC_2P1G1, singv 4103B overwritten by 4095B\n");
	ec_singv_size_fetch_oc(state, OC_EC_2P1G1, 4103, 4095);
	print_message("test OC_EC_2P1G1, singv 16KB overwritten by 11B\n");
	ec_singv_size_fetch_oc(state, OC_EC_2P1G1, 16 * 1024, 11);
	print_message("test OC_EC_2P1G1, singv 133B overwritten by 17KB\n");
	ec_singv_size_fetch_oc(state, OC_EC_2P1G1, 133, 17 * 1024);

	print_message("test OC_EC_4P1G1, small singv 5750B overwritten by 2290B\n");
	ec_singv_size_fetch_oc(state, OC_EC_2P1G1, 5750, 2290);

	print_message("test OC_EC_4P2G1, small singv 127B\n");
	ec_singv_size_fetch_oc(state, OC_EC_4P2G1, 127, 0);
	print_message("test OC_EC_4P2G1, long singv 16389B\n");
	ec_singv_size_fetch_oc(state, OC_EC_4P2G1, 16389, 0);
	print_message("test OC_EC_4P2G1, singv 4103B overwritten by 4095B\n");
	ec_singv_size_fetch_oc(state, OC_EC_4P2G1, 4103, 4095);
	print_message("test OC_EC_4P2G1, singv 16KB overwritten by 11B\n");
	ec_singv_size_fetch_oc(state, OC_EC_4P2G1, 16 * 1024, 11);
	print_message("test OC_EC_4P2G1, singv 133B overwritten by 17KB\n");
	ec_singv_size_fetch_oc(state, OC_EC_4P2G1, 133, 17 * 1024);
	print_message("test OC_EC_4P2G1, singv 12KB overwritten by 4000B\n");
	ec_singv_size_fetch_oc(state, OC_EC_4P2G1, 12 * 1024, 4000);
}

/* A stale cell of an overwritten EC single value must not fail the fetch.
 *
 * An evenly distributed single value of @old_len bytes is overwritten by one of
 * @new_len bytes that is only stored on one data shard and the parity shards, so
 * the other data shards keep a cell of the old record. A fetch with unknown size
 * and a large buffer reads both kinds of shards to the same buffer.
 * DAOS_OBJ_EC_SINGV_FETCH_RACE orders the bulk transfers and the replies of the
 * shards as told by @race. The fetch must return the latest record and must not
 * report any checksum error to the servers. If @old_len is zero only the new
 * record is written. If @size_req is set the fetch is done with the buffer size
 * as record size rather than with unknown size. The fetch must be done again
 * @again times, that is not checked if it is negative.
 */
enum singv_race {
	/* The stale shards are handled after the newer record landed in the buffer, but
	 * before the reply that tells its size.
	 */
	SINGV_RACE_NEW_LAST,
	/* The stale cells land on top of the newer record, after its size is known. */
	SINGV_RACE_OLD_LAST,
	/* As SINGV_RACE_NEW_LAST, and the fetch of the shard holding the newer record
	 * fails once after its data landed, so its size is not replied.
	 */
	SINGV_RACE_NEW_FAIL,
	/* The stale cells land on top of the newer record, and the stale shards are handled
	 * before the reply that tells its size.
	 */
	SINGV_RACE_NEW_REPLY_LAST,
	/* As SINGV_RACE_OLD_LAST, and the fetch of the stale shards fails once after their
	 * cells landed, so their size is not replied.
	 */
	SINGV_RACE_OLD_FAIL,
	/* As SINGV_RACE_NEW_FAIL, and the checksum of the first reply that is verified is
	 * corrupted once: nothing is verified for the failed fetch, so it is a reply of the
	 * retried fetch, the error must be reported.
	 */
	SINGV_RACE_NEW_FAIL_CORRUPT,
};

static void
ec_singv_stale_shard_fetch_one(test_arg_t *arg, daos_handle_t coh, const char *akey,
			       uint32_t old_len, uint32_t new_len, daos_size_t buf_len,
			       bool degraded, enum singv_race race, bool size_req, int again)
{
	uint64_t      fail_loc = DAOS_OBJ_EC_SINGV_FETCH_RACE | DAOS_FAIL_ALWAYS;
	uint64_t      fail_val = new_len;
	uint16_t      fail_shards[2];
	daos_obj_id_t oid;
	daos_handle_t oh;
	d_iov_t       dkey;
	d_sg_list_t   sgl;
	d_iov_t       sg_iov;
	daos_iod_t    iod;
	daos_size_t   size;
	char         *buf;
	char         *fetch_buf;
	uint64_t      csum_report_nr;
	uint64_t      fetch_again_nr;
	int           rc;

	/* by default the buffer is large enough for the cells of both records */
	size = buf_len != 0 ? buf_len : max(old_len, new_len) + 17 * 1024;
	print_message("%s fetch, old record %u bytes, new record %u bytes, buffer " DF_U64
		      " bytes, race %d\n",
		      degraded ? "degraded" : "normal", old_len, new_len, size, race);
	if (race == SINGV_RACE_OLD_LAST)
		fail_val = old_len;
	else if (race == SINGV_RACE_NEW_FAIL || race == SINGV_RACE_NEW_FAIL_CORRUPT)
		fail_loc = DAOS_OBJ_EC_SINGV_FETCH_RACE_FAIL | DAOS_FAIL_ONCE;
	else if (race == SINGV_RACE_NEW_REPLY_LAST)
		fail_loc = DAOS_OBJ_EC_SINGV_FETCH_RACE_REPLY | DAOS_FAIL_ALWAYS;
	if (race == SINGV_RACE_OLD_FAIL) {
		fail_loc = DAOS_OBJ_EC_SINGV_FETCH_RACE_FAIL | DAOS_FAIL_ONCE;
		fail_val = old_len;
	}

	oid = daos_test_oid_gen(coh, OC_EC_4P2G1, 0, 0, arg->myrank);
	rc  = daos_obj_open(coh, oid, DAOS_OO_RW, &oh, NULL);
	assert_rc_equal(rc, 0);

	d_iov_set(&dkey, "dkey", strlen("dkey"));
	d_iov_set(&iod.iod_name, (void *)akey, strlen(akey));
	iod.iod_nr    = 1;
	iod.iod_recxs = NULL;
	iod.iod_type  = DAOS_IOD_SINGLE;
	sgl.sg_nr     = 1;
	sgl.sg_nr_out = 0;
	sgl.sg_iovs   = &sg_iov;

	D_ALLOC(buf, max(old_len, new_len));
	assert_non_null(buf);
	if (old_len != 0) {
		dts_buf_render(buf, old_len);
		d_iov_set(&sg_iov, buf, old_len);
		iod.iod_size = old_len;
		rc           = daos_obj_update(oh, DAOS_TX_NONE, 0, &dkey, 1, &iod, &sgl, NULL);
		assert_rc_equal(rc, 0);
	}

	dts_buf_render(buf, new_len);
	d_iov_set(&sg_iov, buf, new_len);
	iod.iod_size = new_len;
	rc           = daos_obj_update(oh, DAOS_TX_NONE, 0, &dkey, 1, &iod, &sgl, NULL);
	assert_rc_equal(rc, 0);

	D_ALLOC(fetch_buf, size);
	assert_non_null(fetch_buf);

	if (degraded) {
		fail_shards[0] = 0;
		fail_shards[1] = 3;
		daos_fail_value_set(daos_shard_fail_value(fail_shards, 2));
		daos_fail_loc_set(DAOS_FAIL_SHARD_OPEN | DAOS_FAIL_ALWAYS);
	} else if (race == SINGV_RACE_NEW_FAIL_CORRUPT) {
		daos_fail_loc_set(DAOS_CSUM_CORRUPT_FETCH | DAOS_FAIL_ONCE);
	}
	/* fail_value is the size of the record to be transferred later */
	rc = daos_debug_set_params(arg->group, -1, DMG_KEY_FAIL_LOC, fail_loc, fail_val, NULL);
	assert_rc_equal(rc, 0);

	csum_report_nr = dc_obj_csum_report_nr();
	fetch_again_nr = dc_obj_ec_fetch_again_nr();
	d_iov_set(&sg_iov, fetch_buf, size);
	iod.iod_size = size_req ? size : DAOS_REC_ANY;
	rc           = daos_obj_fetch(oh, DAOS_TX_NONE, 0, &dkey, 1, &iod, &sgl, NULL, NULL);

	daos_debug_set_params(arg->group, -1, DMG_KEY_FAIL_LOC, 0, 0, NULL);
	daos_fail_value_set(0);
	daos_fail_loc_set(0);

	assert_rc_equal(rc, 0);
	assert_int_equal(iod.iod_size, new_len);
	assert_memory_equal(buf, fetch_buf, new_len);
	/* only the corrupted checksum should be reported to the servers */
	assert_int_equal(dc_obj_csum_report_nr(),
			 csum_report_nr + (race == SINGV_RACE_NEW_FAIL_CORRUPT ? 1 : 0));
	if (again >= 0)
		assert_int_equal(dc_obj_ec_fetch_again_nr(), fetch_again_nr + again);

	rc = daos_obj_close(oh, NULL);
	assert_rc_equal(rc, 0);
	D_FREE(buf);
	D_FREE(fetch_buf);
}

/* Conditional fetch of a short EC single value with unknown size and a large buffer: it is
 * sent to all the data shards, and the ones without the akey reply -DER_NONEXIST, before
 * the one with the data as told by DAOS_OBJ_EC_SINGV_FETCH_RACE. The fetch must return the
 * record without being done again. If @fail_loc is set the reply
 * with the data fails once, and -DER_NONEXIST must not be returned for the existing key:
 * - DAOS_CSUM_CORRUPT_FETCH, its verification fails: the error must be reported and the
 *   record fetched from another shard.
 * - DAOS_CSUM_VERIFY_DEFER_FAIL, its verification cannot be deferred: the fetch must fail
 *   with -DER_NOMEM.
 */
static void
ec_singv_cond_fetch_one(test_arg_t *arg, daos_handle_t coh, const char *akey, uint64_t fail_loc)
{
	bool           corrupt = (fail_loc == DAOS_CSUM_CORRUPT_FETCH);
	const uint32_t len     = 1000;
	daos_size_t    size    = len + 17 * 1024;
	daos_obj_id_t  oid;
	daos_handle_t  oh;
	d_iov_t        dkey;
	d_sg_list_t    sgl;
	d_iov_t        sg_iov;
	daos_iod_t     iod;
	char          *buf;
	char          *fetch_buf;
	uint64_t       csum_report_nr;
	uint64_t       fetch_again_nr;
	int            rc;

	print_message("conditional fetch, record %u bytes, buffer " DF_U64
		      " bytes, fail_loc " DF_X64 "\n",
		      len, size, fail_loc);
	oid = daos_test_oid_gen(coh, OC_EC_4P2G1, 0, 0, arg->myrank);
	rc  = daos_obj_open(coh, oid, DAOS_OO_RW, &oh, NULL);
	assert_rc_equal(rc, 0);

	d_iov_set(&dkey, "dkey", strlen("dkey"));
	d_iov_set(&iod.iod_name, (void *)akey, strlen(akey));
	iod.iod_nr    = 1;
	iod.iod_recxs = NULL;
	iod.iod_type  = DAOS_IOD_SINGLE;
	iod.iod_size  = len;
	sgl.sg_nr     = 1;
	sgl.sg_nr_out = 0;
	sgl.sg_iovs   = &sg_iov;

	D_ALLOC(buf, len);
	assert_non_null(buf);
	dts_buf_render(buf, len);
	d_iov_set(&sg_iov, buf, len);
	rc = daos_obj_update(oh, DAOS_TX_NONE, 0, &dkey, 1, &iod, &sgl, NULL);
	assert_rc_equal(rc, 0);

	D_ALLOC(fetch_buf, size);
	assert_non_null(fetch_buf);
	csum_report_nr = dc_obj_csum_report_nr();
	fetch_again_nr = dc_obj_ec_fetch_again_nr();
	d_iov_set(&sg_iov, fetch_buf, size);
	iod.iod_size = DAOS_REC_ANY;
	/* the shard with the record replies later than the ones without the akey */
	rc = daos_debug_set_params(arg->group, -1, DMG_KEY_FAIL_LOC,
				   DAOS_OBJ_EC_SINGV_FETCH_RACE | DAOS_FAIL_ALWAYS, len, NULL);
	assert_rc_equal(rc, 0);
	if (fail_loc != 0)
		daos_fail_loc_set(fail_loc | DAOS_FAIL_ONCE);
	rc = daos_obj_fetch(oh, DAOS_TX_NONE, DAOS_COND_AKEY_FETCH, &dkey, 1, &iod, &sgl, NULL,
			    NULL);
	daos_fail_loc_set(0);
	daos_debug_set_params(arg->group, -1, DMG_KEY_FAIL_LOC, 0, 0, NULL);

	if (fail_loc == DAOS_CSUM_VERIFY_DEFER_FAIL) {
		assert_rc_equal(rc, -DER_NOMEM);
	} else {
		assert_rc_equal(rc, 0);
		assert_int_equal(iod.iod_size, len);
		assert_memory_equal(buf, fetch_buf, len);
	}
	assert_int_equal(dc_obj_csum_report_nr(), csum_report_nr + (corrupt ? 1 : 0));
	if (fail_loc == 0)
		assert_int_equal(dc_obj_ec_fetch_again_nr(), fetch_again_nr);

	rc = daos_obj_close(oh, NULL);
	assert_rc_equal(rc, 0);
	D_FREE(buf);
	D_FREE(fetch_buf);
}

static void
ec_singv_cont_create(test_arg_t *arg, uint64_t csum, daos_handle_t *coh, char *co_str)
{
	daos_prop_t *props;
	uuid_t       co_uuid;
	int          rc;

	props = daos_prop_alloc(2);
	assert_non_null(props);
	props->dpp_entries[0].dpe_type = DAOS_PROP_CO_CSUM;
	props->dpp_entries[0].dpe_val  = csum;
	props->dpp_entries[1].dpe_type = DAOS_PROP_CO_REDUN_LVL;
	props->dpp_entries[1].dpe_val  = DAOS_PROP_CO_REDUN_RANK;
	rc                             = daos_cont_create(arg->pool.poh, &co_uuid, props, NULL);
	daos_prop_free(props);
	assert_rc_equal(rc, 0);
	uuid_unparse(co_uuid, co_str);
	rc = daos_cont_open(arg->pool.poh, co_str, DAOS_COO_RW, coh, NULL, NULL);
	assert_rc_equal(rc, 0);
}

static void
ec_singv_stale_shard_fetch(void **state)
{
	test_arg_t   *arg = *state;
	daos_handle_t coh;
	daos_handle_t coh_nocsum;
	char          co_str[37];
	char          co_str_nocsum[37];
	int           rc;

	FAULT_INJECTION_REQUIRED();

	test_runnable_or_skip(arg, 6);

	/* The checksum of the fetched data is only verified if checksum is enabled for the
	 * container, do not depend on the default container properties for that.
	 */
	ec_singv_cont_create(arg, DAOS_PROP_CO_CSUM_CRC32, &coh, co_str);
	ec_singv_cont_create(arg, DAOS_PROP_CO_CSUM_OFF, &coh_nocsum, co_str_nocsum);

	/* The new record and the stale cells overlap in the buffer, whichever lands last: the
	 * size conflict is detected, no shard is verified, and the fetch is done again with the
	 * replied size.
	 */
	ec_singv_stale_shard_fetch_one(arg, coh, "akey_overlap", 4103, 4095, 0, false,
				       SINGV_RACE_NEW_LAST, false, 1);
	ec_singv_stale_shard_fetch_one(arg, coh, "akey_overlap_deg", 4103, 4095, 0, true,
				       SINGV_RACE_NEW_LAST, false, 1);
	ec_singv_stale_shard_fetch_one(arg, coh, "akey_overlap_rev", 4103, 4095, 0, false,
				       SINGV_RACE_OLD_LAST, false, 1);
	ec_singv_stale_shard_fetch_one(arg, coh, "akey_overlap_rev_deg", 4103, 4095, 0, true,
				       SINGV_RACE_OLD_LAST, false, 1);
	/* As above, but the size of the new record is not replied as the fetch of its shard
	 * fails: the stale shards cannot be verified, the fetch is retried.
	 */
	ec_singv_stale_shard_fetch_one(arg, coh, "akey_overlap_fail", 4103, 4095, 0, false,
				       SINGV_RACE_NEW_FAIL, false, 1);
	ec_singv_stale_shard_fetch_one(arg, coh, "akey_overlap_fail_deg", 4103, 4095, 0, true,
				       SINGV_RACE_NEW_FAIL, false, 1);
	/* The other way around: the size of the stale cells is not replied as the fetch of
	 * their shards fails, the shard holding the new record cannot be verified.
	 */
	ec_singv_stale_shard_fetch_one(arg, coh, "akey_overlap_old_fail", 4103, 4095, 0, false,
				       SINGV_RACE_OLD_FAIL, false, 1);
	/* The new record does not overlap with the stale cells, as it ends before them, or
	 * they are beyond any record that is stored on one data shard, or the other data
	 * shards hold nothing: all the shards are verified when they all replied, each by the
	 * size it replied, and the fetch is not done again.
	 */
	ec_singv_stale_shard_fetch_one(arg, coh, "akey_short", 4103, 1000, 0, false,
				       SINGV_RACE_NEW_LAST, false, 0);
	ec_singv_stale_shard_fetch_one(arg, coh, "akey_far", 20000, 4095, 0, false,
				       SINGV_RACE_NEW_LAST, false, 0);
	ec_singv_stale_shard_fetch_one(arg, coh, "akey_no_stale", 0, 4095, 0, false,
				       SINGV_RACE_NEW_LAST, false, 0);
	/* As akey_short, but the first fetch fails after the new record landed: no shard is
	 * verified for it. The replies of the retried fetch must be verified again, and the
	 * injected error reported once.
	 */
	ec_singv_stale_shard_fetch_one(arg, coh, "akey_short_fail_corrupt", 4103, 1000, 0, false,
				       SINGV_RACE_NEW_FAIL_CORRUPT, false, -1);
	/* The record is fetched with a larger size than the stored one, so the cells of the
	 * request and of the replies differ: the fetch is not done again.
	 */
	ec_singv_stale_shard_fetch_one(arg, coh, "akey_oversize", 0, 20000, 0, false,
				       SINGV_RACE_NEW_LAST, true, 0);
	ec_singv_stale_shard_fetch_one(arg, coh, "akey_oversize_deg", 0, 20000, 0, true,
				       SINGV_RACE_NEW_LAST, true, 0);

	/* The buffer is too small for the last stale cell, its shard replies -DER_REC2BIG.
	 * The stale cells of the other shards land on top of the new record, and all the
	 * stale shards are handled before the size of the new record is known: the size
	 * conflict has to be detected and the fetch done again, with and without checksum.
	 */
	ec_singv_stale_shard_fetch_one(arg, coh, "akey_rec2big", 6000, 4095, 5000, false,
				       SINGV_RACE_NEW_REPLY_LAST, false, 1);
	ec_singv_stale_shard_fetch_one(arg, coh_nocsum, "akey_rec2big_nocsum", 6000, 4095, 5000,
				       false, SINGV_RACE_NEW_REPLY_LAST, false, 1);

	ec_singv_cond_fetch_one(arg, coh, "akey_cond", 0);
	ec_singv_cond_fetch_one(arg, coh, "akey_cond_corrupt", DAOS_CSUM_CORRUPT_FETCH);
	ec_singv_cond_fetch_one(arg, coh, "akey_cond_defer_fail", DAOS_CSUM_VERIFY_DEFER_FAIL);

	rc = daos_cont_close(coh, NULL);
	assert_rc_equal(rc, 0);
	rc = daos_cont_destroy(arg->pool.poh, co_str, 1, NULL);
	assert_rc_equal(rc, 0);
	rc = daos_cont_close(coh_nocsum, NULL);
	assert_rc_equal(rc, 0);
	rc = daos_cont_destroy(arg->pool.poh, co_str_nocsum, 1, NULL);
	assert_rc_equal(rc, 0);
}

static void
ec_cond_fetch(void **state)
{
	test_arg_t	*arg = *state;
	daos_obj_id_t	 oid;
	daos_handle_t	 oh;
	d_iov_t		 dkey;
	d_iov_t		 non_exist_dkey;
	d_sg_list_t      sgl[3];
	d_iov_t          sg_iov[3];
	daos_iod_t       iod[3];
	daos_recx_t      recx[3];
	char            *buf[3];
	char            *akey[3];
	const char	*akey_fmt = "akey%d";
	int		 i, rc;
	daos_size_t	 size = 8192;
	daos_size_t      stripe_size;
	uint16_t         fail_shards[2];
	uint64_t         fail_val;
	bool             degraded_test = false;

	test_runnable_or_skip(arg, 6);

	/** open object */
	oid = daos_test_oid_gen(arg->coh, ec_obj_class, 0, 0, arg->myrank);
	rc = daos_obj_open(arg->coh, oid, DAOS_OO_RW, &oh, NULL);
	assert_rc_equal(rc, 0);

	/** init dkey */
	d_iov_set(&dkey, "dkey", strlen("dkey"));
	d_iov_set(&non_exist_dkey, "non_dkey", strlen("non_dkey"));

	stripe_size = ec_data_nr_get(oid) * (daos_size_t)ec_cell_size;
	for (i = 0; i < 3; i++) {
		D_ALLOC(akey[i], strlen(akey_fmt) + 1);
		sprintf(akey[i], akey_fmt, i);

		if (i == 2) {
			D_ALLOC(buf[i], stripe_size);
			assert_non_null(buf[i]);
			dts_buf_render(buf[i], stripe_size);
			d_iov_set(&sg_iov[i], buf[i], stripe_size);
		} else {
			D_ALLOC(buf[i], size);
			assert_non_null(buf[i]);
			dts_buf_render(buf[i], size);
			d_iov_set(&sg_iov[i], buf[i], size);
		}

		/** init scatter/gather */
		sgl[i].sg_nr		= 1;
		sgl[i].sg_nr_out	= 0;
		sgl[i].sg_iovs		= &sg_iov[i];

		/** init I/O descriptor */
		d_iov_set(&iod[i].iod_name, akey[i], strlen(akey[i]));
		iod[i].iod_nr		= 1;
		iod[i].iod_size		= 1;
		iod[i].iod_recxs	= &recx[i];
		iod[i].iod_type		= DAOS_IOD_ARRAY;
		if (i == 0) {
			recx[i].rx_idx		= 0;
			recx[i].rx_nr		= size;
		} else if (i == 1) {
			recx[i].rx_idx		= ec_cell_size;
			recx[i].rx_nr		= size;
		} else {
			recx[i].rx_idx = 0;
			recx[i].rx_nr  = stripe_size;
		}
	}

	/** update record */
	rc = daos_obj_update(oh, DAOS_TX_NONE, 0, &dkey, 3, iod, sgl, NULL);
	assert_rc_equal(rc, 0);

deg_test:
	if (degraded_test) {
		fail_shards[0] = 0;
		fail_val       = daos_shard_fail_value(fail_shards, 1);
		daos_fail_value_set(fail_val);
		daos_fail_loc_set(DAOS_FAIL_SHARD_OPEN | DAOS_FAIL_ALWAYS);
	}

	/** fetch with NULL sgl but iod_size is non-zero */
	print_message("negative test - fetch with non-zero iod_size and NULL sgl\n");
	rc = daos_obj_fetch(oh, DAOS_TX_NONE, 0, &dkey, 1, iod, NULL,
			    NULL, NULL);
	assert_rc_equal(rc, -DER_INVAL);

	print_message("normal fetch\n");
	for (i = 0; i < 3; i++)
		iod[i].iod_size = DAOS_REC_ANY;
	rc = daos_obj_fetch(oh, DAOS_TX_NONE, 0, &dkey, 3, iod, NULL, NULL, NULL);
	assert_rc_equal(rc, 0);
	for (i = 0; i < 3; i++)
		assert_int_equal(iod[i].iod_size, 1);

	for (i = 0; i < 2; i++)
		d_iov_set(&sg_iov[i], buf[i], size);
	rc = daos_obj_fetch(oh, DAOS_TX_NONE, 0, &dkey, 2, iod, sgl,
			    NULL, NULL);
	assert_rc_equal(rc, 0);

	print_message("cond_deky, fetch non-exist dkey\n");
	rc = daos_obj_fetch(oh, DAOS_TX_NONE, DAOS_COND_DKEY_FETCH, &non_exist_dkey, 2, iod, sgl,
			    NULL, NULL);
	assert_rc_equal(rc, -DER_NONEXIST);

	print_message("cond_dkey, dkey exist, akey non-exist...\n");
	recx[0].rx_idx	= ec_cell_size;
	recx[0].rx_nr	= size;
	d_iov_set(&iod[0].iod_name, "non-akey", strlen("non-akey"));
	rc = daos_obj_fetch(oh, DAOS_TX_NONE, DAOS_COND_DKEY_FETCH, &dkey, 1, iod, sgl, NULL, NULL);
	assert_rc_equal(rc, 0);

	print_message("cond_akey fetch, akey exist on another data shard...\n");
	d_iov_set(&iod[0].iod_name, akey[0], strlen(akey[0]));
	rc = daos_obj_fetch(oh, DAOS_TX_NONE, DAOS_COND_AKEY_FETCH, &dkey, 1, iod, sgl, NULL, NULL);
	assert_rc_equal(rc, 0);

	recx[1].rx_idx	= 0;
	recx[1].rx_nr	= size;
	print_message("cond_akey fetch, check exist from parity shard\n");
	rc = daos_obj_fetch(oh, DAOS_TX_NONE, DAOS_COND_AKEY_FETCH, &dkey, 1, &iod[1], sgl, NULL,
			    NULL);
	assert_rc_equal(rc, 0);

	print_message("cond_akey fetch, check exist from all data shards\n");
	daos_fail_loc_set(DAOS_OBJ_SKIP_PARITY | DAOS_FAIL_ALWAYS);
	rc = daos_obj_fetch(oh, DAOS_TX_NONE, DAOS_COND_AKEY_FETCH, &dkey, 1, &iod[1], sgl, NULL,
			    NULL);
	assert_rc_equal(rc, 0);
	daos_fail_loc_set(0);

	print_message("cond_akey fetch, one akey exist and another akey non-exist\n");
	d_iov_set(&iod[1].iod_name, "non-akey", strlen("non-akey"));
	rc = daos_obj_fetch(oh, DAOS_TX_NONE, DAOS_COND_AKEY_FETCH, &dkey, 2, iod, sgl, NULL, NULL);
	assert_rc_equal(rc, -DER_NONEXIST);

	print_message("cond fetch per akey, one akey exist and another akey non-exist\n");
	iod[0].iod_flags = DAOS_COND_AKEY_FETCH;
	iod[1].iod_flags = DAOS_COND_AKEY_FETCH;
	rc = daos_obj_fetch(oh, DAOS_TX_NONE, DAOS_COND_PER_AKEY, &dkey, 2, iod, sgl, NULL, NULL);
	assert_rc_equal(rc, -DER_NONEXIST);

	print_message("cond fetch per akey, two akeys both exist\n");
	recx[0].rx_idx	= 0;
	recx[0].rx_nr	= size;
	recx[1].rx_idx	= ec_cell_size;
	recx[1].rx_nr	= size;
	d_iov_set(&iod[0].iod_name, akey[0], strlen(akey[0]));
	d_iov_set(&iod[1].iod_name, akey[1], strlen(akey[1]));
	rc = daos_obj_fetch(oh, DAOS_TX_NONE, DAOS_COND_PER_AKEY, &dkey, 2, iod, sgl, NULL, NULL);
	assert_rc_equal(rc, 0);

	if (!degraded_test) {
		degraded_test = true;
		print_message("run same tests in degraded mode ...\n");
		goto deg_test;
	}

	/** close object */
	rc = daos_obj_close(oh, NULL);
	assert_rc_equal(rc, 0);

	daos_fail_value_set(0);
	daos_fail_loc_set(0);

	for (i = 0; i < 3; i++) {
		D_FREE(akey[i]);
		D_FREE(buf[i]);
	}
}

static void
ec_data_recov(void **state)
{
	test_arg_t	*arg = *state;
	daos_obj_id_t	 oid;
	daos_handle_t	 oh;
	d_iov_t		 dkey;
	d_iov_t		 akey;
	d_sg_list_t	 sgl[2];
	d_iov_t		 sg_iov[2];
	char		*buf[2];
	daos_iod_t	 iod;
	daos_recx_t	 recx;
	int		 i, rc;
	daos_size_t	 size = ec_cell_size * 4;
	uint16_t	 shard[2];
	uint64_t	 fail_val;

	test_runnable_or_skip(arg, 6);

	/** open object */
	oid = daos_test_oid_gen(arg->coh, ec_obj_class, 0, 0, arg->myrank);
	rc = daos_obj_open(arg->coh, oid, DAOS_OO_RW, &oh, NULL);
	assert_rc_equal(rc, 0);

	/** init dkey */
	d_iov_set(&dkey, "dkey_recov", strlen("dkey_recov"));
	d_iov_set(&akey, "akey_recov", strlen("akey_recov"));

	for (i = 0; i < 2; i++) {
		D_ALLOC(buf[i], size);
		assert_non_null(buf[i]);

		dts_buf_render(buf[i], size);

		/** init scatter/gather */
		d_iov_set(&sg_iov[i], buf[i], size);
		sgl[i].sg_nr		= 1;
		sgl[i].sg_nr_out	= 0;
		sgl[i].sg_iovs		= &sg_iov[i];
	}

	/** init I/O descriptor */
	iod.iod_name		= akey;
	iod.iod_nr		= 1;
	iod.iod_size		= 1;
	iod.iod_recxs		= &recx;
	iod.iod_type		= DAOS_IOD_ARRAY;
	recx.rx_idx		= 0;
	recx.rx_nr		= size;

	/** update record */
	rc = daos_obj_update(oh, DAOS_TX_NONE, 0, &dkey, 1, &iod, &sgl[0], NULL);
	assert_rc_equal(rc, 0);

	/** normal fetch */
	iod.iod_size	= DAOS_REC_ANY;

	print_message("normal fetch\n");
	rc = daos_obj_fetch(oh, DAOS_TX_NONE, 0, &dkey, 1, &iod, NULL, NULL, NULL);
	assert_rc_equal(rc, 0);
	assert_int_equal(iod.iod_size, 1);

	d_iov_set(&sg_iov[1], buf[1], size);
	sg_iov[1].iov_buf = buf[1];
	sg_iov[1].iov_len = 0;
	sg_iov[1].iov_buf_len = size;
	memset(buf[1], 0, size);
	rc = daos_obj_fetch(oh, DAOS_TX_NONE, 0, &dkey, 1, &iod, &sgl[1], NULL, NULL);
	assert_rc_equal(rc, 0);
	assert_memory_equal(buf[0], buf[1], size);
	if (sg_iov[1].iov_len != size)
		fail_msg("sg_iov[1].iov_len %zu\n", sg_iov[1].iov_len);

	print_message("degraded fetch data recovery\n");
	shard[0] = 1;
	shard[1] = 3;
	fail_val = daos_shard_fail_value(shard, 2);
	daos_fail_loc_set(DAOS_FAIL_SHARD_OPEN | DAOS_FAIL_ALWAYS);
	daos_fail_value_set(fail_val);

	sg_iov[1].iov_len = 0;
	sg_iov[1].iov_buf_len = size;
	memset(buf[1], 0, size);
	rc = daos_obj_fetch(oh, DAOS_TX_NONE, 0, &dkey, 1, &iod, &sgl[1], NULL, NULL);
	assert_rc_equal(rc, 0);
	assert_memory_equal(buf[0], buf[1], size);
	if (sg_iov[1].iov_len != size)
		fail_msg("sg_iov[1].iov_len %zu\n", sg_iov[1].iov_len);

	daos_fail_loc_set(0);
	daos_fail_value_set(0);

	/** close object */
	rc = daos_obj_close(oh, NULL);
	assert_rc_equal(rc, 0);

	for (i = 0; i < 2; i++) {
		D_FREE(buf[i]);
	}
}

static void
ec_multi_singv_overwrite(void **state)
{
	test_arg_t	*arg = *state;
	daos_obj_id_t	 oid;
	daos_handle_t	 oh;
	d_iov_t		 dkey;
	d_sg_list_t	 sgl[3];
	d_iov_t		 sg_iov[3];
	daos_iod_t	 iod[3];
	char		*buf[3];
	size_t		 len[3];
	char		*new_buf[3];
	size_t		 new_len[3];
	int		 i, rc;

	test_runnable_or_skip(arg, 4);

	for (i = 0; i < 3; i++) {
		buf[i] = NULL;
		new_buf[i] = NULL;
		len[i] = 0;
		new_len[i] = 0;
	}

	len[0] = 5822;
	len[1] = 195;
	len[2] = 6162;
	new_len[0] = 733;
	new_len[1] = 559;
	new_len[2] = 294;

	for (i = 0; i < 3; i++) {
		D_ALLOC(buf[i], len[i]);
		assert_non_null(buf[i]);
		dts_buf_render(buf[i], len[i]);
		if (new_len[i] != 0) {
			D_ALLOC(new_buf[i], new_len[i]);
			assert_non_null(new_buf[i]);
			dts_buf_render(new_buf[i], new_len[i]);
		}
	}

	/** open object */
	oid = daos_test_oid_gen(arg->coh, OC_EC_2P2G1, 0, 0, arg->myrank);
	rc = daos_obj_open(arg->coh, oid, DAOS_OO_RW, &oh, NULL);
	assert_rc_equal(rc, 0);

	/** init dkey */
	d_iov_set(&dkey, "dkey", strlen("dkey"));

	/** init scatter/gather */
	for (i = 0; i < 3; i++)
		d_iov_set(&sg_iov[i], buf[i], len[i]);

	d_iov_set(&iod[0].iod_name, "akey1", strlen("akey1"));
	d_iov_set(&iod[1].iod_name, "akey2", strlen("akey2"));
	d_iov_set(&iod[2].iod_name, "akey3", strlen("akey2"));

	for (i = 0; i < 3; i++) {
		sgl[i].sg_nr = 1;
		sgl[i].sg_nr_out = 0;
		sgl[i].sg_iovs = &sg_iov[i];
		iod[i].iod_nr = 1;
		iod[i].iod_recxs = NULL;
		iod[i].iod_type = DAOS_IOD_SINGLE;
		iod[i].iod_size = len[i];
	}

	rc = daos_obj_update(oh, DAOS_TX_NONE, 0, &dkey, 3, iod, sgl, NULL);
	assert_rc_equal(rc, 0);

	/* overwrite */
	for (i = 0; i < 3; i++) {
		iod[i].iod_size = new_len[i];
		d_iov_set(&sg_iov[i], new_buf[i], new_len[i]);
	}
	rc = daos_obj_update(oh, DAOS_TX_NONE, 0, &dkey, 3, iod, sgl, NULL);
	assert_rc_equal(rc, 0);

	rc = daos_obj_verify(arg->coh, oid, DAOS_EPOCH_MAX);
	assert_rc_equal(rc, 0);

	/** close object */
	rc = daos_obj_close(oh, NULL);
	assert_rc_equal(rc, 0);

	for (i = 0; i < 3; i++) {
		D_FREE(buf[i]);
		D_FREE(new_buf[i]);
	}
}

static void
ec_multi_array(void **state)
{
	test_arg_t	*arg = *state;
	daos_obj_id_t	 oid;
	daos_handle_t	 oh;
	d_iov_t		 dkey;
	d_sg_list_t	 sgl[3];
	d_iov_t		 sg_iov[3];
	daos_iod_t	 iod[3];
	char		*buf[3];
	char		*fetch_buf[3];
	size_t		 len[3];
	daos_recx_t	 recx[3];
	int		 i, rc;

	test_runnable_or_skip(arg, 4);

	for (i = 0; i < 3; i++) {
		buf[i] = NULL;
		len[i] = 0;
	}

	len[0] = ec_cell_size * 4;
	len[1] = 8192;
	len[2] = ec_cell_size;
	recx[0].rx_idx = 0;
	recx[0].rx_nr = len[0];
	recx[1].rx_idx = 0;
	recx[1].rx_nr = len[1];
	recx[2].rx_idx = ec_cell_size;
	recx[2].rx_nr = len[2];

	for (i = 0; i < 3; i++) {
		D_ALLOC(buf[i], len[i]);
		assert_non_null(buf[i]);
		dts_buf_render(buf[i], len[i]);
		D_ALLOC(fetch_buf[i], len[i]);
		assert_non_null(fetch_buf[i]);
	}

	/** open object */
	oid = daos_test_oid_gen(arg->coh, OC_EC_2P2G1, 0, 0, arg->myrank);
	rc = daos_obj_open(arg->coh, oid, DAOS_OO_RW, &oh, NULL);
	assert_rc_equal(rc, 0);

	/** init dkey */
	d_iov_set(&dkey, "dkey", strlen("dkey"));

	/** init scatter/gather */
	for (i = 0; i < 3; i++)
		d_iov_set(&sg_iov[i], buf[i], len[i]);

	d_iov_set(&iod[0].iod_name, "akey1", strlen("akey1"));
	d_iov_set(&iod[1].iod_name, "akey2", strlen("akey2"));
	d_iov_set(&iod[2].iod_name, "akey3", strlen("akey2"));

	for (i = 0; i < 3; i++) {
		sgl[i].sg_nr = 1;
		sgl[i].sg_nr_out = 0;
		sgl[i].sg_iovs = &sg_iov[i];
		iod[i].iod_nr = 1;
		iod[i].iod_recxs = &recx[i];
		iod[i].iod_type = DAOS_IOD_ARRAY;
		iod[i].iod_size = 1;
	}

	rc = daos_obj_update(oh, DAOS_TX_NONE, 0, &dkey, 3, iod, sgl, NULL);
	assert_rc_equal(rc, 0);

	for (i = 0; i < 3; i++)
		d_iov_set(&sg_iov[i], fetch_buf[i], len[i]);

	rc = daos_obj_fetch(oh, DAOS_TX_NONE, 0, &dkey, 3, iod, sgl, NULL, NULL);
	assert_rc_equal(rc, 0);

	for (i = 0; i < 3; i++)
		assert_memory_equal(buf[i], fetch_buf[i], len[i]);

	rc = daos_obj_verify(arg->coh, oid, DAOS_EPOCH_MAX);
	assert_rc_equal(rc, 0);

	/** close object */
	rc = daos_obj_close(oh, NULL);
	assert_rc_equal(rc, 0);

	for (i = 0; i < 3; i++) {
		D_FREE(buf[i]);
		D_FREE(fetch_buf[i]);
	}
}

static int
ec_setup(void  **state)
{
	int		rc;
	unsigned int	orig_dt_cell_size;
	int		num_ranks = 6;

	orig_dt_cell_size = dt_cell_size;
	dt_cell_size = ec_cell_size;
	save_group_state(state);
	rc = test_setup(state, SETUP_CONT_CONNECT, true,
			DEFAULT_POOL_SIZE, num_ranks, NULL);
	dt_cell_size = orig_dt_cell_size;
	if (rc) {
		/* Let's skip for this case, since it is possible there
		 * is not enough ranks here.
		 */
		print_message("Failed to create pool with %d ranks: "DF_RC"\n",
			      num_ranks, DP_RC(rc));
		return 0;
	}

	return 0;
}

static void
ec_few_partial_stripe_aggregation(void **state)
{
	test_arg_t	*arg = *state;
	daos_obj_id_t	oid;
	struct ioreq	req;
	daos_size_t	stripe_size;
	char		*data;
	daos_recx_t	recx;

	test_runnable_or_skip(arg, 6);

	daos_pool_set_prop(arg->pool.pool_uuid, "reclaim", "time");
	oid = daos_test_oid_gen(arg->coh, OC_EC_4P2GX, 0, 0, arg->myrank);
	ioreq_init(&req, arg->coh, oid, DAOS_IOD_ARRAY, arg);
	stripe_size = ec_data_nr_get(oid) * (daos_size_t)ec_cell_size;
	data = (char *)malloc(stripe_size);
	assert_true(data != NULL);

	/* full stripe update */
	req.iod_type = DAOS_IOD_ARRAY;
	recx.rx_nr = stripe_size;
	recx.rx_idx = 0;
	memset(data, 'a', stripe_size);
	insert_recxs("d_key", "a_key", 1, DAOS_TX_NONE, &recx, 1,
		     data, stripe_size, &req);

	/* single partial stripe update */
	req.iod_type = DAOS_IOD_ARRAY;
	recx.rx_nr = ec_cell_size;
	recx.rx_idx = ec_cell_size;
	memset(data, 'b', ec_cell_size);
	insert_recxs("d_key", "a_key", 1, DAOS_TX_NONE, &recx, 1,
		     data, EC_CELL_SIZE, &req);

	trigger_and_wait_ec_aggreation(arg, &oid, 1, "d_key", "a_key", 0,
				       0, DAOS_FORCE_EC_AGG);
	ioreq_fini(&req);
	free(data);
}

static void
ec_rec_parity_list(void **state)
{
	test_arg_t	*arg = *state;
	struct ioreq	req;
	daos_obj_id_t	oid;
	int		i;
	char		*data;
	int		stripe_size = 4 * ec_cell_size;
	daos_anchor_t	anchor = { 0 };
	daos_size_t	size;
	uint64_t	start = UINT64_MAX;
	uint64_t	end = 0;

	test_runnable_or_skip(arg, 6);

	data = (char *)malloc(stripe_size);
	oid = daos_test_oid_gen(arg->coh, OC_EC_4P2G1, 0, 0, arg->myrank);
	ioreq_init(&req, arg->coh, oid, DAOS_IOD_ARRAY, arg);
	for (i = 0; i < 5; i++) {
		daos_recx_t recx;

		/* Make dkey on different shards */
		req.iod_type = DAOS_IOD_ARRAY;
		recx.rx_nr = stripe_size;  /* full stripe write */
		recx.rx_idx = i * stripe_size;
		insert_recxs("d_key", "a_key", 1, DAOS_TX_NONE, &recx, 1,
			     data, stripe_size, &req);
	}

	for (i = 0; i < 5; i++) {
		daos_recx_t recx;

		/* Make dkey on different shards */
		req.iod_type = DAOS_IOD_ARRAY;
		recx.rx_nr = ec_cell_size;  /* partial stripe write */
		recx.rx_idx = i * stripe_size;
		insert_recxs("d_key", "a_key", 1, DAOS_TX_NONE, &recx, 1,
			     data, stripe_size, &req);
	}

	/* Verify the recx */
	while (!daos_anchor_is_eof(&anchor)) {
		daos_recx_t	   recxs[10];
		daos_epoch_range_t eprs[10];
		uint32_t	   number = 10;

		enumerate_rec(DAOS_TX_NONE, "d_key", "a_key", &size,
			      &number, recxs, eprs, &anchor, true, &req);
		for (i = 0; i < number; i++) {
			start = min(start, recxs[i].rx_idx);
			end = max(end, recxs[i].rx_idx + recxs[i].rx_nr);
		}
	}
	assert_rc_equal((int)start, 0);
	assert_rc_equal((int)end, 5 * stripe_size);
	free(data);
	ioreq_fini(&req);
}

static void
ec_update_2akeys(void **state)
{
	test_arg_t	*arg = *state;
	daos_obj_id_t	 oid;
	daos_handle_t	 oh;
	d_iov_t		 dkey;
	d_iov_t		 non_exist_dkey;
	d_sg_list_t	 sgl[2];
	d_iov_t		 sg_iov[2];
	daos_iod_t	 iod[2];
	daos_recx_t	 recx[2];
	char		*buf[2];
	char		*buf_cmp[2];
	char		*akey[2];
	const char	*akey_fmt = "akey21_%d";
	int		 i, rc;
	daos_size_t	 size;
	uint16_t	 fail_shards[2];
	uint64_t	 fail_val;

	FAULT_INJECTION_REQUIRED();

	test_runnable_or_skip(arg, 6);

	/** open object */
	oid = daos_test_oid_gen(arg->coh, ec_obj_class, 0, 0, arg->myrank);
	rc = daos_obj_open(arg->coh, oid, DAOS_OO_RW, &oh, NULL);
	assert_rc_equal(rc, 0);

	/** init dkey */
	d_iov_set(&dkey, "dkey", strlen("dkey"));
	d_iov_set(&non_exist_dkey, "non_dkey", strlen("non_dkey"));

	for (i = 0; i < 2; i++) {
		D_ALLOC(akey[i], strlen(akey_fmt) + 1);
		sprintf(akey[i], akey_fmt, i);

		if (i == 0)
			size = ec_cell_size * 4;
		else
			size = 8192;
		D_ALLOC(buf[i], size);
		assert_non_null(buf[i]);
		D_ALLOC(buf_cmp[i], size);
		assert_non_null(buf_cmp[i]);

		dts_buf_render(buf[i], size);
		memcpy(buf_cmp[i], buf[i], size);

		/** init scatter/gather */
		d_iov_set(&sg_iov[i], buf[i], size);
		sgl[i].sg_nr		= 1;
		sgl[i].sg_nr_out	= 0;
		sgl[i].sg_iovs		= &sg_iov[i];

		/** init I/O descriptor */
		d_iov_set(&iod[i].iod_name, akey[i], strlen(akey[i]));
		iod[i].iod_nr		= 1;
		iod[i].iod_size		= 1;
		iod[i].iod_recxs	= &recx[i];
		iod[i].iod_type		= DAOS_IOD_ARRAY;
		if (i == 0) {
			recx[i].rx_idx		= 0;
			recx[i].rx_nr		= size;
		} else {
			recx[i].rx_idx		= ec_cell_size;
			recx[i].rx_nr		= size;
		}
	}

	/* test the case that update 2 akeys in one IO, one akey is full-stripe update,
	 * another is partial update, fail two parity shards, then will select data shard 0
	 * as leader and 2nd akey update is empty on the leader.
	 */
	fail_shards[0] = 4;
	fail_shards[1] = 5;
	fail_val = daos_shard_fail_value(fail_shards, 2);
	daos_fail_value_set(fail_val);
	daos_fail_loc_set(DAOS_FAIL_SHARD_OPEN | DAOS_FAIL_ALWAYS);

	rc = daos_obj_update(oh, DAOS_TX_NONE, 0, &dkey, 2, iod, sgl, NULL);
	assert_rc_equal(rc, 0);

	for (i = 0; i < 2; i++)
		iod[i].iod_size	= DAOS_REC_ANY;
	rc = daos_obj_fetch(oh, DAOS_TX_NONE, 0, &dkey, 2, iod, NULL, NULL, NULL);
	assert_rc_equal(rc, 0);
	for (i = 0; i < 2; i++)
		assert_int_equal(iod[i].iod_size, 1);

	for (i = 0; i < 2; i++) {
		if (i == 0)
			size = ec_cell_size * 4;
		else
			size = 8192;
		memset(buf[i], 0, size);
		d_iov_set(&sg_iov[i], buf[i], size);
	}
	rc = daos_obj_fetch(oh, DAOS_TX_NONE, 0, &dkey, 2, iod, sgl, NULL, NULL);
	assert_rc_equal(rc, 0);
	assert_memory_equal(buf[0], buf_cmp[0], ec_cell_size * 4);
	assert_memory_equal(buf[1], buf_cmp[1], 8192);

	rc = daos_obj_close(oh, NULL);
	assert_rc_equal(rc, 0);

	daos_fail_value_set(0);
	daos_fail_loc_set(0);

	for (i = 0; i < 2; i++) {
		D_FREE(akey[i]);
		D_FREE(buf[i]);
		D_FREE(buf_cmp[i]);
	}
}

static void
ec_dkey_enum_fail(void **state)
{
	test_arg_t	*arg = *state;
	struct ioreq	req;
	daos_obj_id_t	oid;
	int		num_dkey = 1000;
	daos_anchor_t	anchor = { 0 };
	int		total = 0;
	char		buf[512];
	daos_size_t	buf_len = 512;
	int		i;
	int		rc;

	test_runnable_or_skip(arg, 3);

	oid = daos_test_oid_gen(arg->coh, OC_EC_2P1G1, 0, 0, arg->myrank);
	ioreq_init(&req, arg->coh, oid, DAOS_IOD_ARRAY, arg);
	for (i = 0; i < num_dkey; i++) {
		char dkey[32];
		char data[5];
		daos_recx_t recx;

		/* Make dkey on different shards */
		req.iod_type = DAOS_IOD_ARRAY;
		sprintf(dkey, "dkey_%d", i);
		recx.rx_nr = 5;
		recx.rx_idx = 0;
		memset(data, 'a', 5);
		insert_recxs(dkey, "a_key", 1, DAOS_TX_NONE, &recx, 1, data, 5, &req);
	}

	print_message("iterate dkey...\n");
	while (!daos_anchor_is_eof(&anchor)) {
		daos_key_desc_t	kds[10];
		uint32_t	number = 10;

		memset(buf, 0, buf_len);
		memset(kds, 0, sizeof(*kds) * number);
		rc = enumerate_dkey(DAOS_TX_NONE, &number, kds, &anchor, buf, buf_len, &req);
		assert_rc_equal(rc, 0);
		if (total == 0) {
			daos_fail_loc_set(DAOS_FAIL_SHARD_OPEN | DAOS_FAIL_ALWAYS);
			daos_fail_value_set(2);
		}
		total += number;
	}
	daos_fail_loc_set(0);
	daos_fail_value_set(0);

	assert_rc_equal(total, 1000);

	ioreq_fini(&req);
}

#define EC_ENUM_KEYS 500
#define EC_ENUM_NR   64
#define EC_ENUM_BUF  1024

/* List all dkeys, or all akeys of @dkey, and check that each key is returned exactly once. */
static void
ec_enum_check(struct ioreq *req, char *dkey, daos_size_t buf_len)
{
	daos_anchor_t   anchor             = {0};
	int             seen[EC_ENUM_KEYS] = {0};
	daos_key_desc_t kds[EC_ENUM_NR];
	char            buf[EC_ENUM_BUF];
	int             i;
	int             rc;

	assert_true(buf_len <= sizeof(buf));
	while (!daos_anchor_is_eof(&anchor)) {
		uint32_t number = EC_ENUM_NR;
		char    *ptr    = buf;

		if (dkey == NULL)
			rc = enumerate_dkey(DAOS_TX_NONE, &number, kds, &anchor, buf, buf_len, req);
		else
			rc = enumerate_akey(DAOS_TX_NONE, dkey, &number, kds, &anchor, buf, buf_len,
					    req);
		assert_rc_equal(rc, 0);

		for (i = 0; i < number; i++) {
			char key[16] = {0};
			int  idx;

			assert_true(kds[i].kd_key_len < sizeof(key));
			memcpy(key, ptr, kds[i].kd_key_len);
			ptr += kds[i].kd_key_len;
			assert_int_equal(sscanf(key, "key_%d", &idx), 1);
			assert_int_in_range(idx, 0, EC_ENUM_KEYS - 1);
			seen[idx]++;
		}
	}

	for (i = 0; i < EC_ENUM_KEYS; i++)
		assert_int_equal(seen[i], 1);
}

static void
ec_key_enum_once(void **state)
{
	static const struct {
		daos_oclass_id_t oc;
		int              nr_ranks;
	} classes[]                            = {{OC_EC_2P1G1, 3}, {OC_EC_4P2G1, 6}};
	static const enum daos_otype_t types[] = {DAOS_OT_MULTI_HASHED, DAOS_OT_MULTI_LEXICAL,
						  DAOS_OT_DKEY_UINT64};
	test_arg_t                    *arg     = *state;
	int                            c;
	int                            t;
	int                            i;

	test_runnable_or_skip(arg, 3);

	for (c = 0; c < ARRAY_SIZE(classes); c++) {
		if (c > 0 && !test_runnable(arg, classes[c].nr_ranks))
			break;

		for (t = 0; t < ARRAY_SIZE(types); t++) {
			struct ioreq  req;
			daos_obj_id_t oid;
			daos_recx_t   recx = {.rx_nr = 1};
			char          key[16];

			print_message("oclass %u, object type %d\n", classes[c].oc, types[t]);
			oid = daos_test_oid_gen(arg->coh, classes[c].oc, types[t], 0, arg->myrank);
			ioreq_init(&req, arg->coh, oid, DAOS_IOD_ARRAY, arg);

			/* dkeys of 8 bytes, so that they are also valid as integers */
			for (i = 0; i < EC_ENUM_KEYS; i++) {
				snprintf(key, sizeof(key), "key_%04d", i);
				recx.rx_idx = (uint64_t)i * ec_cell_size;
				insert_recxs(key, "key_0", 1, DAOS_TX_NONE, &recx, 1, "a", 1, &req);
			}
			ec_enum_check(&req, NULL, EC_ENUM_BUF);
			/* each key fills the buffer */
			ec_enum_check(&req, NULL, 8);

			/* some akeys are on one data shard and some are on two */
			for (i = 0; i < EC_ENUM_KEYS; i++) {
				snprintf(key, sizeof(key), "key_%d", i);
				recx.rx_idx = (uint64_t)i * ec_cell_size;
				insert_recxs("key_0000", key, 1, DAOS_TX_NONE, &recx, 1, "a", 1,
					     &req);
				if (i % 3 != 0)
					continue;
				recx.rx_idx += ec_cell_size;
				insert_recxs("key_0000", key, 1, DAOS_TX_NONE, &recx, 1, "a", 1,
					     &req);
			}
			ec_enum_check(&req, "key_0000", EC_ENUM_BUF);

			/* merge the akeys of the data shards */
			daos_fail_loc_set(DAOS_OBJ_SKIP_PARITY | DAOS_FAIL_ALWAYS);
			ec_enum_check(&req, "key_0000", EC_ENUM_BUF);
			daos_fail_loc_set(0);

			ioreq_fini(&req);
		}
	}
}

static void
ec_single_stripe_nvme_io(void **state)
{
	test_arg_t	*arg = *state;
	daos_obj_id_t	oid;
	struct ioreq	req;
	daos_size_t	stripe_size;
	char		*data;
	char		*verify_data;
	daos_recx_t	recx;
	int		i;

	test_runnable_or_skip(arg, 6);

	oid = daos_test_oid_gen(arg->coh, OC_EC_2P1G1, 0, 0, arg->myrank);
	ioreq_init(&req, arg->coh, oid, DAOS_IOD_ARRAY, arg);
	stripe_size = ec_data_nr_get(oid) * (daos_size_t)EC_CELL_SIZE;
	data = (char *)malloc(stripe_size);
	assert_true(data != NULL);
	verify_data = (char *)malloc(stripe_size);
	assert_true(verify_data != NULL);

	req.iod_type = DAOS_IOD_ARRAY;
	recx.rx_nr = stripe_size;
	recx.rx_idx = 0;
	memset(data, 'a', stripe_size);
	memset(verify_data, 'a', stripe_size);
	insert_recxs("d_key", "a_key", 1, DAOS_TX_NONE, &recx, 1,
		     data, stripe_size, &req);

	for (i = 0; i < 3; i++) {
		uint32_t rank;

		rank = get_rank_by_oid_shard(arg, oid, i);
		daos_debug_set_params(arg->group, rank, DMG_KEY_FAIL_LOC,
				      DAOS_OBJ_FAIL_NVME_IO | DAOS_FAIL_ALWAYS, 0, NULL);

		lookup_recxs("d_key", "a_key", 1, DAOS_TX_NONE, &recx, 1,
			     data, stripe_size, &req);

		assert_memory_equal(data, verify_data, stripe_size);

		daos_debug_set_params(arg->group, rank, DMG_KEY_FAIL_LOC,
				      0, 0, NULL);
	}
	ioreq_fini(&req);
}

static void
ec_two_stripes_nvme_io(void **state)
{
	test_arg_t	*arg = *state;
	daos_obj_id_t	oid;
	struct ioreq	req;
	daos_size_t	stripe_size;
	char		*data;
	char		*verify_data;
	daos_recx_t	recx;
	int		i;

	test_runnable_or_skip(arg, 6);

	oid = daos_test_oid_gen(arg->coh, OC_EC_4P2G1, 0, 0, arg->myrank);
	ioreq_init(&req, arg->coh, oid, DAOS_IOD_ARRAY, arg);
	stripe_size = ec_data_nr_get(oid) * (daos_size_t)EC_CELL_SIZE;
	data = (char *)malloc(stripe_size);
	assert_true(data != NULL);
	verify_data = (char *)malloc(stripe_size);
	assert_true(verify_data != NULL);

	req.iod_type = DAOS_IOD_ARRAY;
	recx.rx_nr = stripe_size;
	recx.rx_idx = 0;
	memset(data, 'a', stripe_size);
	memset(verify_data, 'a', stripe_size);
	insert_recxs("d_key", "a_key", 1, DAOS_TX_NONE, &recx, 1,
		     data, stripe_size, &req);

	for (i = 0; i < ec_tgt_nr_get(oid); i++) {
		uint32_t rank1;
		uint32_t rank2;

		rank1 = get_rank_by_oid_shard(arg, oid, i);
		rank2 = get_rank_by_oid_shard(arg, oid, (i + 1) % ec_tgt_nr_get(oid));
		daos_debug_set_params(arg->group, rank1, DMG_KEY_FAIL_LOC,
				      DAOS_OBJ_FAIL_NVME_IO | DAOS_FAIL_ALWAYS, 0, NULL);
		daos_debug_set_params(arg->group, rank2, DMG_KEY_FAIL_LOC,
				      DAOS_OBJ_FAIL_NVME_IO | DAOS_FAIL_ALWAYS, 0, NULL);

		lookup_recxs("d_key", "a_key", 1, DAOS_TX_NONE, &recx, 1,
			     data, stripe_size, &req);

		assert_memory_equal(data, verify_data, stripe_size);

		daos_debug_set_params(arg->group, rank1, DMG_KEY_FAIL_LOC,
				      0, 0, NULL);
		daos_debug_set_params(arg->group, rank2, DMG_KEY_FAIL_LOC,
				      0, 0, NULL);
	}
	ioreq_fini(&req);
}

static void
ec_three_stripes_nvme_io(void **state)
{
	test_arg_t	*arg = *state;
	daos_obj_id_t	oid;
	struct ioreq	req;
	daos_size_t	stripe_size;
	char		*data;
	char		*verify_data;
	daos_recx_t	recx;
	int		i;

	FAULT_INJECTION_REQUIRED();

	test_runnable_or_skip(arg, 6);

	oid = daos_test_oid_gen(arg->coh, OC_EC_4P2G1, 0, 0, arg->myrank);
	ioreq_init(&req, arg->coh, oid, DAOS_IOD_ARRAY, arg);
	stripe_size = ec_data_nr_get(oid) * (daos_size_t)EC_CELL_SIZE;
	data = (char *)malloc(stripe_size);
	assert_true(data != NULL);
	verify_data = (char *)malloc(stripe_size);
	assert_true(verify_data != NULL);

	req.iod_type = DAOS_IOD_ARRAY;
	recx.rx_nr = stripe_size;
	recx.rx_idx = 0;
	memset(data, 'a', stripe_size);
	memset(verify_data, 'a', stripe_size);
	insert_recxs("d_key", "a_key", 1, DAOS_TX_NONE, &recx, 1,
		     data, stripe_size, &req);

	for (i = 0; i < ec_tgt_nr_get(oid); i++) {
		uint32_t rank1;
		uint32_t rank2;
		uint32_t rank3;

		rank1 = get_rank_by_oid_shard(arg, oid, i);
		rank2 = get_rank_by_oid_shard(arg, oid, (i + 1) % ec_tgt_nr_get(oid));
		rank3 = get_rank_by_oid_shard(arg, oid, (i + 2) % ec_tgt_nr_get(oid));
		daos_debug_set_params(arg->group, rank1, DMG_KEY_FAIL_LOC,
				      DAOS_OBJ_FAIL_NVME_IO | DAOS_FAIL_ALWAYS, 0, NULL);
		daos_debug_set_params(arg->group, rank2, DMG_KEY_FAIL_LOC,
				      DAOS_OBJ_FAIL_NVME_IO | DAOS_FAIL_ALWAYS, 0, NULL);
		daos_debug_set_params(arg->group, rank3, DMG_KEY_FAIL_LOC,
				      DAOS_OBJ_FAIL_NVME_IO | DAOS_FAIL_ALWAYS, 0, NULL);

		arg->expect_result = -DER_NVME_IO;
		lookup_recxs("d_key", "a_key", 1, DAOS_TX_NONE, &recx, 1,
			     data, stripe_size, &req);

		daos_debug_set_params(arg->group, rank1, DMG_KEY_FAIL_LOC,
				      0, 0, NULL);
		daos_debug_set_params(arg->group, rank2, DMG_KEY_FAIL_LOC,
				      0, 0, NULL);
		daos_debug_set_params(arg->group, rank3, DMG_KEY_FAIL_LOC,
				      0, 0, NULL);
	}
	ioreq_fini(&req);
}

static void
ec_full_partial_punch_agg(void **state)
{
	test_arg_t	*arg = *state;
	struct ioreq	req;
	daos_obj_id_t	oid;
	daos_recx_t	recx;
	int		i;
	char		*data;
	char		*verify_data;
	int		data_nr;
	daos_size_t	full_update_size;
	daos_size_t	partial_punch_size;

	FAULT_INJECTION_REQUIRED();

	test_runnable_or_skip(arg, 6);

	daos_pool_set_prop(arg->pool.pool_uuid, "reclaim", "time");
	oid = daos_test_oid_gen(arg->coh, ec_obj_class, 0, 0, arg->myrank);
	ioreq_init(&req, arg->coh, oid, DAOS_IOD_ARRAY, arg);
	data_nr = ec_data_nr_get(oid);
	full_update_size = 3 * ((daos_size_t)data_nr) * EC_CELL_SIZE;
	partial_punch_size = EC_CELL_SIZE / 2;

	data = (char *)malloc(full_update_size);
	assert_true(data != NULL);
	verify_data = (char *)malloc(full_update_size);
	assert_true(verify_data != NULL);

	/* 3 full stripes update */
	req.iod_type = DAOS_IOD_ARRAY;
	recx.rx_nr = full_update_size;
	recx.rx_idx =  0;
	memset(data, 'a', full_update_size);
	memcpy(verify_data, data, full_update_size);
	insert_recxs("d_key1", "a_key", 1, DAOS_TX_NONE, &recx, 1,
		     data, full_update_size, &req);
	insert_recxs("d_key2", "a_key", 1, DAOS_TX_NONE, &recx, 1,
		     data, full_update_size, &req);

	/* then partial stripe update */
	for (i = 0; i < 12; i++) {
		char *buffer = data + i * EC_CELL_SIZE;
		char *verify_buffer = verify_data + i * EC_CELL_SIZE;

		req.iod_type = DAOS_IOD_ARRAY;
		recx.rx_nr = partial_punch_size;
		recx.rx_idx = i * EC_CELL_SIZE;

		memset(buffer, 'a' + i, partial_punch_size);
		memset(verify_buffer, 0, partial_punch_size);

		insert_recxs("d_key1", "a_key", 0, DAOS_TX_NONE, &recx, 1,
			     buffer, partial_punch_size, &req);
		insert_recxs("d_key2", "a_key", 0, DAOS_TX_NONE, &recx, 1,
			     buffer, partial_punch_size, &req);
	}

	trigger_and_wait_ec_aggreation_2dkeys(arg, &oid, 1, "d_key1", "d_key2", "a_key", 0,
					      full_update_size, true);

	ec_verify_parity_data_fail2shards(&req, "d_key1", "a_key", (daos_size_t)0, full_update_size,
					  verify_data, DAOS_TX_NONE, 0, 2);
	ec_verify_parity_data_fail2shards(&req, "d_key1", "a_key", (daos_size_t)0, full_update_size,
					  verify_data, DAOS_TX_NONE, 3, 4);
	ec_verify_parity_data_fail2shards(&req, "d_key1", "a_key", (daos_size_t)0, full_update_size,
					  verify_data, DAOS_TX_NONE, 4, 5);
	ec_verify_parity_data_fail2shards(&req, "d_key2", "a_key", (daos_size_t)0, full_update_size,
					  verify_data, DAOS_TX_NONE, 0, 3);
	ec_verify_parity_data_fail2shards(&req, "d_key2", "a_key", (daos_size_t)0, full_update_size,
					  verify_data, DAOS_TX_NONE, 3, 4);
	ec_verify_parity_data_fail2shards(&req, "d_key2", "a_key", (daos_size_t)0, full_update_size,
					  verify_data, DAOS_TX_NONE, 4, 5);
	free(data);
	free(verify_data);
}

/* number of extents written, one per EC cell so that they land on different
 * data shards and cannot be merged with each other.
 */
#define EC_IOM_EXT_NR   8
/* size of each extent, much smaller than a cell */
#define EC_IOM_EXT_SIZE 1024
/* size of the caller provided iom_recxs buffer */
#define EC_IOM_BUF_NR   16
/* size of the intentionally too small iom_recxs buffer */
#define EC_IOM_SMALL_NR 3

/*
 * Verify the client side IOM merge of EC array fetch (obj_ec_iom_merge()):
 *  - the extents returned by the different EC data shards are merged into the
 *    caller's IOM, sorted and with correct iom_type/iom_size,
 *  - iom_recx_lo/iom_recx_hi are merged across all the shards, also when
 *    DAOS_IOMF_DETAIL is not set and when some shards return an empty IOM,
 *  - when the caller's iom_recxs buffer is too small the number of extents
 *    needed is reported through iom_nr_out and no memory beyond iom_nr is
 *    touched.
 */
static void
ec_fetch_iom(void **state)
{
	test_arg_t   *arg = *state;
	daos_obj_id_t oid;
	daos_handle_t oh;
	d_iov_t       dkey;
	d_sg_list_t   sgl;
	d_iov_t       sg_iov;
	daos_iod_t    iod;
	daos_iom_t    iom = {0};
	daos_recx_t   iom_recxs[EC_IOM_BUF_NR];
	daos_recx_t   recxs[EC_IOM_EXT_NR];
	daos_size_t   cell_size = ec_cell_size;
	daos_size_t   buf_len;
	char         *buf;
	int           i, rc;

	test_runnable_or_skip(arg, 6);

	buf_len = EC_IOM_EXT_NR * EC_IOM_EXT_SIZE;
	D_ALLOC(buf, buf_len);
	assert_non_null(buf);
	dts_buf_render(buf, buf_len);

	oid = daos_test_oid_gen(arg->coh, ec_obj_class, 0, 0, arg->myrank);
	rc  = daos_obj_open(arg->coh, oid, DAOS_OO_RW, &oh, NULL);
	assert_rc_equal(rc, 0);

	d_iov_set(&dkey, "iom_dkey", strlen("iom_dkey"));
	d_iov_set(&sg_iov, buf, buf_len);
	sgl.sg_nr     = 1;
	sgl.sg_nr_out = 0;
	sgl.sg_iovs   = &sg_iov;

	d_iov_set(&iod.iod_name, "iom_akey", strlen("iom_akey"));
	iod.iod_size  = 1;
	iod.iod_recxs = recxs;
	iod.iod_type  = DAOS_IOD_ARRAY;
	iod.iod_nr    = EC_IOM_EXT_NR;

	for (i = 0; i < EC_IOM_EXT_NR; i++) {
		recxs[i].rx_idx = i * cell_size;
		recxs[i].rx_nr  = EC_IOM_EXT_SIZE;
	}

	rc = daos_obj_update(oh, DAOS_TX_NONE, 0, &dkey, 1, &iod, &sgl, NULL);
	assert_rc_equal(rc, 0);

	print_message("fetch IOM with a large enough iom_recxs buffer\n");
	memset(iom_recxs, 0, sizeof(iom_recxs));
	memset(&iom, 0, sizeof(iom));
	iom.iom_recxs = iom_recxs;
	iom.iom_nr    = EC_IOM_BUF_NR;
	iom.iom_flags = DAOS_IOMF_DETAIL;
	rc            = daos_obj_fetch(oh, DAOS_TX_NONE, 0, &dkey, 1, &iod, &sgl, &iom, NULL);
	assert_rc_equal(rc, 0);
	assert_int_equal(iom.iom_nr_out, EC_IOM_EXT_NR);
	assert_int_equal(iom.iom_type, DAOS_IOD_ARRAY);
	assert_int_equal(iom.iom_size, 1);
	for (i = 0; i < EC_IOM_EXT_NR; i++) {
		assert_int_equal(iom.iom_recxs[i].rx_idx, i * cell_size);
		assert_int_equal(iom.iom_recxs[i].rx_nr, EC_IOM_EXT_SIZE);
	}
	assert_int_equal(iom.iom_recx_lo.rx_idx, 0);
	assert_int_equal(iom.iom_recx_lo.rx_nr, EC_IOM_EXT_SIZE);
	assert_int_equal(iom.iom_recx_hi.rx_idx, (EC_IOM_EXT_NR - 1) * cell_size);
	assert_int_equal(iom.iom_recx_hi.rx_nr, EC_IOM_EXT_SIZE);

	print_message("fetch IOM with a too small iom_recxs buffer\n");
	memset(iom_recxs, 0, sizeof(iom_recxs));
	memset(&iom, 0, sizeof(iom));
	iom.iom_recxs = iom_recxs;
	iom.iom_nr    = EC_IOM_SMALL_NR;
	iom.iom_flags = DAOS_IOMF_DETAIL;
	rc            = daos_obj_fetch(oh, DAOS_TX_NONE, 0, &dkey, 1, &iod, &sgl, &iom, NULL);
	assert_rc_equal(rc, 0);
	/* the number of extents needed to hold the whole IOM */
	assert_int_equal(iom.iom_nr_out, EC_IOM_EXT_NR);
	assert_int_equal(iom.iom_nr, EC_IOM_SMALL_NR);
	/* nothing beyond iom_nr should have been read or written */
	for (i = EC_IOM_SMALL_NR; i < EC_IOM_BUF_NR; i++) {
		assert_int_equal(iom_recxs[i].rx_idx, 0);
		assert_int_equal(iom_recxs[i].rx_nr, 0);
	}
	assert_int_equal(iom.iom_recx_lo.rx_idx, 0);
	assert_int_equal(iom.iom_recx_lo.rx_nr, EC_IOM_EXT_SIZE);
	assert_int_equal(iom.iom_recx_hi.rx_idx, (EC_IOM_EXT_NR - 1) * cell_size);
	assert_int_equal(iom.iom_recx_hi.rx_nr, EC_IOM_EXT_SIZE);

	print_message("fetch IOM without DAOS_IOMF_DETAIL\n");
	memset(iom_recxs, 0, sizeof(iom_recxs));
	memset(&iom, 0, sizeof(iom));
	iom.iom_recxs = iom_recxs;
	iom.iom_nr    = EC_IOM_BUF_NR;
	rc            = daos_obj_fetch(oh, DAOS_TX_NONE, 0, &dkey, 1, &iod, &sgl, &iom, NULL);
	assert_rc_equal(rc, 0);
	assert_int_equal(iom.iom_nr_out, 0);
	/* iom_recx_lo/hi must be merged from all the shards, not overwritten
	 * by the last shard that replied.
	 */
	assert_int_equal(iom.iom_recx_lo.rx_idx, 0);
	assert_int_equal(iom.iom_recx_lo.rx_nr, EC_IOM_EXT_SIZE);
	assert_int_equal(iom.iom_recx_hi.rx_idx, (EC_IOM_EXT_NR - 1) * cell_size);
	assert_int_equal(iom.iom_recx_hi.rx_nr, EC_IOM_EXT_SIZE);

	print_message("fetch IOM with shards returning an empty IOM\n");
	/* Only write the extents of the 1st and the 3rd cell, the fetch below
	 * still spans the first 4 cells so the shards of the 2nd and the 4th
	 * cell return an empty IOM - which must not drag iom_recx_hi down to
	 * index 0 nor pin iom_recx_lo to a zero length extent.
	 */
	d_iov_set(&dkey, "iom_dkey2", strlen("iom_dkey2"));
	recxs[0].rx_idx = 0;
	recxs[0].rx_nr  = EC_IOM_EXT_SIZE;
	recxs[1].rx_idx = 2 * cell_size;
	recxs[1].rx_nr  = EC_IOM_EXT_SIZE;
	iod.iod_nr      = 2;
	d_iov_set(&sg_iov, buf, 2 * EC_IOM_EXT_SIZE);
	rc = daos_obj_update(oh, DAOS_TX_NONE, 0, &dkey, 1, &iod, &sgl, NULL);
	assert_rc_equal(rc, 0);

	recxs[0].rx_idx = 0;
	recxs[1].rx_idx = cell_size;
	recxs[2].rx_idx = 2 * cell_size;
	recxs[3].rx_idx = 3 * cell_size;
	for (i = 0; i < 4; i++)
		recxs[i].rx_nr = EC_IOM_EXT_SIZE;
	iod.iod_nr = 4;
	d_iov_set(&sg_iov, buf, 4 * EC_IOM_EXT_SIZE);
	memset(iom_recxs, 0, sizeof(iom_recxs));
	memset(&iom, 0, sizeof(iom));
	iom.iom_recxs = iom_recxs;
	iom.iom_nr    = EC_IOM_BUF_NR;
	iom.iom_flags = DAOS_IOMF_DETAIL;
	rc            = daos_obj_fetch(oh, DAOS_TX_NONE, 0, &dkey, 1, &iod, &sgl, &iom, NULL);
	assert_rc_equal(rc, 0);
	assert_int_equal(iom.iom_nr_out, 2);
	assert_int_equal(iom.iom_recxs[0].rx_idx, 0);
	assert_int_equal(iom.iom_recxs[0].rx_nr, EC_IOM_EXT_SIZE);
	assert_int_equal(iom.iom_recxs[1].rx_idx, 2 * cell_size);
	assert_int_equal(iom.iom_recxs[1].rx_nr, EC_IOM_EXT_SIZE);
	assert_int_equal(iom.iom_recx_lo.rx_idx, 0);
	assert_int_equal(iom.iom_recx_lo.rx_nr, EC_IOM_EXT_SIZE);
	assert_int_equal(iom.iom_recx_hi.rx_idx, 2 * cell_size);
	assert_int_equal(iom.iom_recx_hi.rx_nr, EC_IOM_EXT_SIZE);

	rc = daos_obj_close(oh, NULL);
	assert_rc_equal(rc, 0);
	D_FREE(buf);
}

/*
 * Verify the client side IOM merge of EC array fetch with multiple IODs, one
 * IOM per IOD. Each IOM must be merged independently: the per-IOM merge state
 * (number of shards merged, number of extents that did not fit, and whether
 * the iom_recxs buffer was internally allocated by DAOS) must not be shared
 * between the IOMs.
 */
static void
ec_fetch_multi_iom(void **state)
{
	test_arg_t   *arg = *state;
	daos_obj_id_t oid;
	daos_handle_t oh;
	d_iov_t       dkey;
	d_sg_list_t   sgls[2];
	d_iov_t       sg_iovs[2];
	daos_iod_t    iods[2];
	daos_iom_t    ioms[2];
	daos_recx_t   iom_recxs[EC_IOM_BUF_NR];
	daos_recx_t   recxs[EC_IOM_EXT_NR];
	daos_size_t   cell_size = ec_cell_size;
	daos_size_t   buf_len;
	char         *buf;
	int           i, rc;

	test_runnable_or_skip(arg, 6);

	buf_len = EC_IOM_EXT_NR * EC_IOM_EXT_SIZE;
	D_ALLOC(buf, buf_len);
	assert_non_null(buf);
	dts_buf_render(buf, buf_len);

	oid = daos_test_oid_gen(arg->coh, ec_obj_class, 0, 0, arg->myrank);
	rc  = daos_obj_open(arg->coh, oid, DAOS_OO_RW, &oh, NULL);
	assert_rc_equal(rc, 0);

	d_iov_set(&dkey, "miom_dkey", strlen("miom_dkey"));
	for (i = 0; i < EC_IOM_EXT_NR; i++) {
		recxs[i].rx_idx = i * cell_size;
		recxs[i].rx_nr  = EC_IOM_EXT_SIZE;
	}

	for (i = 0; i < 2; i++) {
		d_iov_set(&sg_iovs[i], buf, buf_len);
		sgls[i].sg_nr     = 1;
		sgls[i].sg_nr_out = 0;
		sgls[i].sg_iovs   = &sg_iovs[i];

		memset(&iods[i], 0, sizeof(iods[i]));
		d_iov_set(&iods[i].iod_name, i == 0 ? "miom_akey0" : "miom_akey1",
			  strlen("miom_akey0"));
		iods[i].iod_size  = 1;
		iods[i].iod_recxs = recxs;
		iods[i].iod_type  = DAOS_IOD_ARRAY;
		iods[i].iod_nr    = EC_IOM_EXT_NR;
	}

	rc = daos_obj_update(oh, DAOS_TX_NONE, 0, &dkey, 2, iods, sgls, NULL);
	assert_rc_equal(rc, 0);

	print_message("fetch 2 IODs, caller provided iom_recxs for both IOMs\n");
	memset(iom_recxs, 0, sizeof(iom_recxs));
	memset(ioms, 0, sizeof(ioms));
	ioms[0].iom_recxs = iom_recxs;
	ioms[0].iom_nr    = EC_IOM_BUF_NR;
	ioms[0].iom_flags = DAOS_IOMF_DETAIL;
	/* the 2nd IOM asks DAOS to allocate the iom_recxs buffer */
	ioms[1].iom_recxs = NULL;
	ioms[1].iom_flags = DAOS_IOMF_DETAIL;
	rc                = daos_obj_fetch(oh, DAOS_TX_NONE, 0, &dkey, 2, iods, sgls, ioms, NULL);
	assert_rc_equal(rc, 0);

	for (i = 0; i < 2; i++) {
		assert_int_equal(ioms[i].iom_type, DAOS_IOD_ARRAY);
		assert_int_equal(ioms[i].iom_size, 1);
		assert_int_equal(ioms[i].iom_nr_out, EC_IOM_EXT_NR);
		assert_true(ioms[i].iom_nr_out <= ioms[i].iom_nr);
		assert_int_equal(ioms[i].iom_recx_lo.rx_idx, 0);
		assert_int_equal(ioms[i].iom_recx_lo.rx_nr, EC_IOM_EXT_SIZE);
		assert_int_equal(ioms[i].iom_recx_hi.rx_idx, (EC_IOM_EXT_NR - 1) * cell_size);
		assert_int_equal(ioms[i].iom_recx_hi.rx_nr, EC_IOM_EXT_SIZE);
	}
	/* the caller provided buffer must not have been re-allocated */
	assert_ptr_equal(ioms[0].iom_recxs, iom_recxs);
	assert_int_equal(ioms[0].iom_nr, EC_IOM_BUF_NR);
	assert_non_null(ioms[1].iom_recxs);
	assert_ptr_not_equal(ioms[1].iom_recxs, iom_recxs);
	for (i = 0; i < EC_IOM_EXT_NR; i++) {
		assert_int_equal(ioms[0].iom_recxs[i].rx_idx, i * cell_size);
		assert_int_equal(ioms[0].iom_recxs[i].rx_nr, EC_IOM_EXT_SIZE);
		assert_int_equal(ioms[1].iom_recxs[i].rx_idx, i * cell_size);
		assert_int_equal(ioms[1].iom_recxs[i].rx_nr, EC_IOM_EXT_SIZE);
	}
	D_FREE(ioms[1].iom_recxs);

	print_message("fetch 2 IODs, the 1st IOM buffer is too small\n");
	memset(iom_recxs, 0, sizeof(iom_recxs));
	memset(ioms, 0, sizeof(ioms));
	ioms[0].iom_recxs = iom_recxs;
	ioms[0].iom_nr    = EC_IOM_SMALL_NR;
	ioms[0].iom_flags = DAOS_IOMF_DETAIL;
	ioms[1].iom_recxs = NULL;
	ioms[1].iom_flags = DAOS_IOMF_DETAIL;
	rc                = daos_obj_fetch(oh, DAOS_TX_NONE, 0, &dkey, 2, iods, sgls, ioms, NULL);
	assert_rc_equal(rc, 0);
	/* the truncation of the 1st IOM must not be accounted in the 2nd one */
	assert_int_equal(ioms[0].iom_nr, EC_IOM_SMALL_NR);
	assert_int_equal(ioms[0].iom_nr_out, EC_IOM_EXT_NR);
	assert_int_equal(ioms[1].iom_nr_out, EC_IOM_EXT_NR);
	assert_true(ioms[1].iom_nr_out <= ioms[1].iom_nr);
	/* nothing beyond iom_nr should have been read or written */
	for (i = EC_IOM_SMALL_NR; i < EC_IOM_BUF_NR; i++) {
		assert_int_equal(iom_recxs[i].rx_idx, 0);
		assert_int_equal(iom_recxs[i].rx_nr, 0);
	}
	D_FREE(ioms[1].iom_recxs);

	rc = daos_obj_close(oh, NULL);
	assert_rc_equal(rc, 0);
	D_FREE(buf);
}

/*
 * These cover the DAOS side behavior that "daos container clone" depends on: for an EC object
 * daos_obj_list_recx() reports a superset of the data, so only the fetch io map says what is
 * really there. They do not execute the tool - cont_clone_recx_array() in src/utils/daos_hdlr.c
 * is covered by src/tests/ftest/datamover/obj_ec.py.
 */

/** batch size used by cont_clone_recx_array() */
#define CLONE_RECX_NR 5

struct clone_copy_stat {
	uint32_t ccs_batches;   /** list_recx batches that returned extents */
	uint32_t ccs_iom_short; /** batches where the fetch held less than was listed */
	uint64_t ccs_enum_len;  /** bytes advertised by the enumeration */
	uint64_t ccs_fetch_len; /** bytes the io map reported as present */
};

/*
 * Same sequence as cont_clone_recx_array(), reimplemented because that function is static to the
 * tool. Editing one does not affect the other.
 */
static void
clone_copy_akey(daos_handle_t src_oh, daos_handle_t dst_oh, daos_handle_t th, char *dkey_str,
		char *akey_str, struct clone_copy_stat *stat)
{
	daos_anchor_t      anchor = {0};
	daos_recx_t        recxs[CLONE_RECX_NR];
	daos_epoch_range_t eprs[CLONE_RECX_NR];
	daos_recx_t        iom_recxs[CLONE_RECX_NR * 8];
	d_iov_t            iovs[CLONE_RECX_NR * 8];
	daos_key_t         dkey;
	daos_key_t         akey;
	daos_iod_t         iod = {0};
	daos_iom_t         iom = {0};
	d_sg_list_t        sgl;
	d_iov_t            iov;
	char              *buf           = NULL;
	daos_size_t        buf_len_alloc = 0;
	daos_size_t        size          = 0;
	uint32_t           number;
	int                i;
	int                j;
	int                rc;

	d_iov_set(&dkey, dkey_str, strlen(dkey_str));
	d_iov_set(&akey, akey_str, strlen(akey_str));

	while (!daos_anchor_is_eof(&anchor)) {
		daos_size_t buf_len = 0;
		daos_size_t iom_len = 0;

		number = CLONE_RECX_NR;
		rc     = daos_obj_list_recx(src_oh, th, &dkey, &akey, &size, &number, recxs, eprs,
					    &anchor, true, NULL);
		assert_rc_equal(rc, 0);
		if (number == 0)
			continue;

		for (i = 0; i < number; i++)
			buf_len += recxs[i].rx_nr;
		buf_len *= size;
		assert_true(buf_len > 0);

		if (buf_len > buf_len_alloc) {
			D_FREE(buf);
			D_ALLOC(buf, buf_len);
			assert_non_null(buf);
			buf_len_alloc = buf_len;
		}

		iod.iod_name  = akey;
		iod.iod_type  = DAOS_IOD_ARRAY;
		iod.iod_nr    = number;
		iod.iod_recxs = recxs;
		iod.iod_size  = size;

		d_iov_set(&iov, buf, buf_len);
		sgl.sg_nr     = 1;
		sgl.sg_nr_out = 0;
		sgl.sg_iovs   = &iov;

		memset(&iom, 0, sizeof(iom));
		memset(iom_recxs, 0, sizeof(iom_recxs));
		iom.iom_nr    = ARRAY_SIZE(iom_recxs);
		iom.iom_recxs = iom_recxs;
		iom.iom_flags = DAOS_IOMF_DETAIL;

		rc = daos_obj_fetch(src_oh, th, 0, &dkey, 1, &iod, &sgl, &iom, NULL);
		assert_rc_equal(rc, 0);
		assert_true(iom.iom_nr_out <= iom.iom_nr);

		for (i = 0; i < iom.iom_nr_out; i++)
			iom_len += iom_recxs[i].rx_nr;
		iom_len *= size;

		stat->ccs_batches++;
		stat->ccs_enum_len += buf_len;
		stat->ccs_fetch_len += iom_len;
		if (iom_len < buf_len) {
			stat->ccs_iom_short++;
			print_message("  listed %u recx(s) = " DF_U64 " bytes, io map holds " DF_U64
				      " bytes in %u extent(s), reply length " DF_U64 "\n",
				      number, buf_len, iom_len, iom.iom_nr_out,
				      sgl.sg_nr_out == 0 ? 0 : sgl.sg_iovs[0].iov_len);
		}

		if (iom.iom_nr_out == 0)
			continue;

		/* point each returned extent at its offset in the fetch buffer */
		for (i = 0; i < iom.iom_nr_out; i++) {
			daos_size_t recx_off = 0;

			for (j = 0; j < number; j++) {
				if (iom_recxs[i].rx_idx >= recxs[j].rx_idx &&
				    iom_recxs[i].rx_idx < recxs[j].rx_idx + recxs[j].rx_nr) {
					recx_off += (iom_recxs[i].rx_idx - recxs[j].rx_idx) * size;
					break;
				}
				recx_off += recxs[j].rx_nr * size;
			}
			assert_int_not_equal(j, number);
			assert_true(recx_off + iom_recxs[i].rx_nr * size <= buf_len);
			d_iov_set(&iovs[i], buf + recx_off, iom_recxs[i].rx_nr * size);
		}

		iod.iod_nr    = iom.iom_nr_out;
		iod.iod_recxs = iom_recxs;
		iod.iod_size  = size;
		sgl.sg_nr     = iom.iom_nr_out;
		sgl.sg_nr_out = 0;
		sgl.sg_iovs   = iovs;

		rc = daos_obj_update(dst_oh, DAOS_TX_NONE, 0, &dkey, 1, &iod, &sgl, NULL);
		assert_rc_equal(rc, 0);
	}
	D_FREE(buf);
}

static void
clone_copy_report(const char *what, struct clone_copy_stat *stat)
{
	print_message("%s: %u batch(es), listed " DF_U64 " bytes, copied " DF_U64 " bytes, "
		      "%u batch(es) where the listing was a superset\n",
		      what, stat->ccs_batches, stat->ccs_enum_len, stat->ccs_fetch_len,
		      stat->ccs_iom_short);
}

/*
 * Read [0, span) from both objects and require the same extents to hold the same bytes. The
 * distinct fill patterns make a hole that got copied as data show up as an extent mismatch.
 * All callers use a one byte record size.
 */
static void
clone_verify_akey(daos_handle_t src_oh, daos_handle_t dst_oh, daos_handle_t th, char *dkey_str,
		  char *akey_str, daos_size_t span)
{
	daos_recx_t recx;
	daos_recx_t src_iom_recxs[64];
	daos_recx_t dst_iom_recxs[64];
	daos_key_t  dkey;
	daos_key_t  akey;
	daos_iod_t  iod     = {0};
	daos_iom_t  src_iom = {0};
	daos_iom_t  dst_iom = {0};
	d_sg_list_t sgl;
	d_iov_t     iov;
	char       *src_buf;
	char       *dst_buf;
	int         i;
	int         rc;

	D_ALLOC(src_buf, span);
	assert_non_null(src_buf);
	D_ALLOC(dst_buf, span);
	assert_non_null(dst_buf);
	memset(src_buf, 0xa5, span);
	memset(dst_buf, 0x5a, span);

	d_iov_set(&dkey, dkey_str, strlen(dkey_str));
	d_iov_set(&akey, akey_str, strlen(akey_str));
	recx.rx_idx   = 0;
	recx.rx_nr    = span;
	iod.iod_name  = akey;
	iod.iod_type  = DAOS_IOD_ARRAY;
	iod.iod_nr    = 1;
	iod.iod_recxs = &recx;
	iod.iod_size  = 1;
	sgl.sg_nr     = 1;
	sgl.sg_iovs   = &iov;

	src_iom.iom_nr    = ARRAY_SIZE(src_iom_recxs);
	src_iom.iom_recxs = src_iom_recxs;
	src_iom.iom_flags = DAOS_IOMF_DETAIL;
	d_iov_set(&iov, src_buf, span);
	sgl.sg_nr_out = 0;
	rc            = daos_obj_fetch(src_oh, th, 0, &dkey, 1, &iod, &sgl, &src_iom, NULL);
	assert_rc_equal(rc, 0);
	assert_true(src_iom.iom_nr_out <= src_iom.iom_nr);

	iod.iod_size      = 1;
	dst_iom.iom_nr    = ARRAY_SIZE(dst_iom_recxs);
	dst_iom.iom_recxs = dst_iom_recxs;
	dst_iom.iom_flags = DAOS_IOMF_DETAIL;
	d_iov_set(&iov, dst_buf, span);
	sgl.sg_nr_out = 0;
	rc = daos_obj_fetch(dst_oh, DAOS_TX_NONE, 0, &dkey, 1, &iod, &sgl, &dst_iom, NULL);
	assert_rc_equal(rc, 0);
	assert_true(dst_iom.iom_nr_out <= dst_iom.iom_nr);

	if (src_iom.iom_nr_out != dst_iom.iom_nr_out) {
		print_message("source holds %u extent(s), destination holds %u\n",
			      src_iom.iom_nr_out, dst_iom.iom_nr_out);
		for (i = 0; i < src_iom.iom_nr_out; i++)
			print_message("  src recx[%d] " DF_U64 "/" DF_U64 "\n", i,
				      src_iom_recxs[i].rx_idx, src_iom_recxs[i].rx_nr);
		for (i = 0; i < dst_iom.iom_nr_out; i++)
			print_message("  dst recx[%d] " DF_U64 "/" DF_U64 "\n", i,
				      dst_iom_recxs[i].rx_idx, dst_iom_recxs[i].rx_nr);
	}
	assert_int_equal(src_iom.iom_nr_out, dst_iom.iom_nr_out);

	for (i = 0; i < src_iom.iom_nr_out; i++) {
		assert_int_equal(src_iom_recxs[i].rx_idx, dst_iom_recxs[i].rx_idx);
		assert_int_equal(src_iom_recxs[i].rx_nr, dst_iom_recxs[i].rx_nr);
		assert_memory_equal(src_buf + src_iom_recxs[i].rx_idx,
				    dst_buf + src_iom_recxs[i].rx_idx, src_iom_recxs[i].rx_nr);
	}
	print_message("verified %u extent(s) over " DF_U64 " records\n", src_iom.iom_nr_out, span);

	D_FREE(dst_buf);
	D_FREE(src_buf);
}

/*
 * A full stripe update writes parity to the parity shard. Punching that same range replicates
 * the hole to the parity shard at the unmapped daos index, which cannot cover the parity extent
 * at PARITY_INDICATOR|off. Recx enumeration is served by the parity shard, so it still reports
 * the whole stripe and a clone driven off that listing copies data the source does not have.
 */
static void
ec_clone_punched_stripe(void **state)
{
	test_arg_t            *arg = *state;
	struct ioreq           req;
	daos_obj_id_t          oid;
	daos_obj_id_t          dst_oid;
	daos_handle_t          dst_oh;
	daos_recx_t            recx;
	struct clone_copy_stat stat        = {0};
	daos_size_t            stripe_size = 4 * ec_cell_size;
	char                  *data;
	int                    i;
	int                    rc;

	test_runnable_or_skip(arg, 6);

	D_ALLOC(data, stripe_size);
	assert_non_null(data);
	memset(data, 'a', stripe_size);

	oid = daos_test_oid_gen(arg->coh, OC_EC_4P2G1, 0, 0, arg->myrank);
	ioreq_init(&req, arg->coh, oid, DAOS_IOD_ARRAY, arg);
	req.iod_type = DAOS_IOD_ARRAY;

	dst_oid = daos_test_oid_gen(arg->coh, OC_EC_4P2G1, 0, 0, arg->myrank);
	rc      = daos_obj_open(arg->coh, dst_oid, DAOS_OO_RW, &dst_oh, NULL);
	assert_rc_equal(rc, 0);

	/* full stripe updates - parity is written at update time */
	for (i = 0; i < 4; i++) {
		recx.rx_idx = i * stripe_size;
		recx.rx_nr  = stripe_size;
		insert_recxs("d_key", "a_key", 1, DAOS_TX_NONE, &recx, 1, data, stripe_size, &req);
	}

	/* punch every other stripe in full */
	for (i = 0; i < 4; i += 2) {
		recx.rx_idx = i * stripe_size;
		recx.rx_nr  = stripe_size;
		punch_recxs("d_key", "a_key", &recx, 1, DAOS_TX_NONE, &req);
	}

	clone_copy_akey(req.oh, dst_oh, DAOS_TX_NONE, "d_key", "a_key", &stat);
	clone_copy_report("punched stripes", &stat);
	clone_verify_akey(req.oh, dst_oh, DAOS_TX_NONE, "d_key", "a_key", 4 * stripe_size);

	rc = daos_obj_close(dst_oh, NULL);
	assert_rc_equal(rc, 0);
	D_FREE(data);
	ioreq_fini(&req);
}

/*
 * One parity extent stands for a whole stripe, so the listed extents are stripe granular. A
 * fetch of a sparsely populated stripe holds less than the listing advertised, and the reply
 * length only shrinks by whole trailing cells, so length alone cannot detect it.
 */
static void
ec_clone_sparse_stripe(void **state)
{
	test_arg_t            *arg = *state;
	struct ioreq           req;
	daos_obj_id_t          oid;
	daos_obj_id_t          dst_oid;
	daos_handle_t          dst_oh;
	daos_recx_t            recx;
	struct clone_copy_stat stat        = {0};
	daos_size_t            stripe_size = 4 * ec_cell_size;
	char                  *data;
	int                    i;
	int                    rc;

	test_runnable_or_skip(arg, 6);

	D_ALLOC(data, stripe_size);
	assert_non_null(data);
	memset(data, 'b', stripe_size);

	oid = daos_test_oid_gen(arg->coh, OC_EC_4P2G1, 0, 0, arg->myrank);
	ioreq_init(&req, arg->coh, oid, DAOS_IOD_ARRAY, arg);
	req.iod_type = DAOS_IOD_ARRAY;

	dst_oid = daos_test_oid_gen(arg->coh, OC_EC_4P2G1, 0, 0, arg->myrank);
	rc      = daos_obj_open(arg->coh, dst_oid, DAOS_OO_RW, &dst_oh, NULL);
	assert_rc_equal(rc, 0);

	for (i = 0; i < 4; i++) {
		recx.rx_idx = i * stripe_size;
		recx.rx_nr  = stripe_size;
		insert_recxs("d_key", "a_key", 1, DAOS_TX_NONE, &recx, 1, data, stripe_size, &req);
	}

	/* punch the head of every stripe, leaving a hole inside a stripe that still has parity */
	for (i = 0; i < 4; i++) {
		recx.rx_idx = i * stripe_size;
		recx.rx_nr  = ec_cell_size;
		punch_recxs("d_key", "a_key", &recx, 1, DAOS_TX_NONE, &req);
	}
	/* and the tail of every stripe, so the shortfall shows up in the reply length too */
	for (i = 0; i < 4; i++) {
		recx.rx_idx = (i + 1) * stripe_size - ec_cell_size;
		recx.rx_nr  = ec_cell_size;
		punch_recxs("d_key", "a_key", &recx, 1, DAOS_TX_NONE, &req);
	}

	clone_copy_akey(req.oh, dst_oh, DAOS_TX_NONE, "d_key", "a_key", &stat);
	clone_copy_report("sparse stripes", &stat);
	clone_verify_akey(req.oh, dst_oh, DAOS_TX_NONE, "d_key", "a_key", 4 * stripe_size);

	rc = daos_obj_close(dst_oh, NULL);
	assert_rc_equal(rc, 0);
	D_FREE(data);
	ioreq_fini(&req);
}

/*
 * Random mix of full stripe, partial stripe and cross boundary updates and punches, with EC
 * aggregation forced in between. Run repeatedly - the seed is printed so a failing pattern can
 * be replayed with DAOS_CLONE_TEST_SEED.
 */
static void
ec_clone_random(void **state)
{
	test_arg_t            *arg = *state;
	struct ioreq           req;
	daos_obj_id_t          oid;
	daos_obj_id_t          dst_oid;
	daos_handle_t          dst_oh;
	daos_recx_t            recx;
	struct clone_copy_stat stat        = {0};
	daos_size_t            stripe_size = 4 * ec_cell_size;
	daos_size_t            span        = 8 * stripe_size;
	unsigned int           seed;
	char                  *env;
	char                  *data;
	int                    i;
	int                    rc;

	test_runnable_or_skip(arg, 6);

	env  = getenv("DAOS_CLONE_TEST_SEED");
	seed = env != NULL ? atoi(env) : (unsigned int)time(NULL);
	print_message("DAOS_CLONE_TEST_SEED=%u\n", seed);
	srand(seed);

	D_ALLOC(data, span);
	assert_non_null(data);
	memset(data, 'c', span);

	oid = daos_test_oid_gen(arg->coh, OC_EC_4P2G1, 0, 0, arg->myrank);
	ioreq_init(&req, arg->coh, oid, DAOS_IOD_ARRAY, arg);
	req.iod_type = DAOS_IOD_ARRAY;

	dst_oid = daos_test_oid_gen(arg->coh, OC_EC_4P2G1, 0, 0, arg->myrank);
	rc      = daos_obj_open(arg->coh, dst_oid, DAOS_OO_RW, &dst_oh, NULL);
	assert_rc_equal(rc, 0);

	for (i = 0; i < 40; i++) {
		bool full = (rand() % 3) == 0;

		if (full) {
			recx.rx_idx = (rand() % 8) * stripe_size;
			recx.rx_nr  = stripe_size * (1 + rand() % 2);
		} else {
			recx.rx_idx = rand() % (span - ec_cell_size);
			recx.rx_nr  = 1 + rand() % (2 * ec_cell_size);
		}
		if (recx.rx_idx + recx.rx_nr > span)
			recx.rx_nr = span - recx.rx_idx;

		if (rand() % 3 == 0)
			punch_recxs("d_key", "a_key", &recx, 1, DAOS_TX_NONE, &req);
		else
			insert_recxs("d_key", "a_key", 1, DAOS_TX_NONE, &recx, 1, data, recx.rx_nr,
				     &req);

		if (i == 19)
			trigger_and_wait_ec_aggreation(arg, &oid, 1, NULL, NULL, 0, 0,
						       DAOS_FORCE_EC_AGG);
	}

	clone_copy_akey(req.oh, dst_oh, DAOS_TX_NONE, "d_key", "a_key", &stat);
	clone_copy_report("random workload", &stat);
	clone_verify_akey(req.oh, dst_oh, DAOS_TX_NONE, "d_key", "a_key", span);

	rc = daos_obj_close(dst_oh, NULL);
	assert_rc_equal(rc, 0);
	D_FREE(data);
	ioreq_fini(&req);
}

/*
 * The clone tool used to list and fetch with DAOS_TX_NONE, so the two calls landed on different
 * epochs. This is layout independent, hence the replicated object class. The same walk under the
 * snapshot the tool creates must see the pre punch state and copy it whole.
 */
static void
clone_epoch_skew(void **state)
{
	test_arg_t            *arg = *state;
	struct ioreq           req;
	daos_obj_id_t          oid;
	daos_obj_id_t          dst_oid;
	daos_handle_t          dst_oh;
	daos_recx_t            recx;
	struct clone_copy_stat stat = {0};
	daos_handle_t          th   = DAOS_TX_NONE;
	daos_epoch_t           snap_epoch;
	daos_epoch_range_t     epr;
	daos_anchor_t          anchor = {0};
	daos_recx_t            listed[CLONE_RECX_NR];
	daos_epoch_range_t     eprs[CLONE_RECX_NR];
	daos_key_t             dkey;
	daos_key_t             akey;
	daos_iod_t             iod = {0};
	d_sg_list_t            sgl;
	d_iov_t                iov;
	daos_size_t            size   = 0;
	uint32_t               number = CLONE_RECX_NR;
	char                  *data;
	char                  *buf;
	daos_size_t            len = 4096;
	int                    i;
	int                    rc;

	test_runnable_or_skip(arg, 6);

	D_ALLOC(data, len);
	assert_non_null(data);
	memset(data, 'd', len);
	D_ALLOC(buf, len * CLONE_RECX_NR);
	assert_non_null(buf);

	oid = daos_test_oid_gen(arg->coh, OC_SX, 0, 0, arg->myrank);
	ioreq_init(&req, arg->coh, oid, DAOS_IOD_ARRAY, arg);
	req.iod_type = DAOS_IOD_ARRAY;

	dst_oid = daos_test_oid_gen(arg->coh, OC_SX, 0, 0, arg->myrank);
	rc      = daos_obj_open(arg->coh, dst_oid, DAOS_OO_RW, &dst_oh, NULL);
	assert_rc_equal(rc, 0);

	for (i = 0; i < CLONE_RECX_NR; i++) {
		recx.rx_idx = i * 2 * len;
		recx.rx_nr  = len;
		insert_recxs("d_key", "a_key", 1, DAOS_TX_NONE, &recx, 1, data, len, &req);
	}

	rc = daos_cont_create_snap_opt(arg->coh, &snap_epoch, NULL, DAOS_SNAP_OPT_CR, NULL);
	assert_rc_equal(rc, 0);
	rc = daos_tx_open_snap(arg->coh, snap_epoch, &th, NULL);
	assert_rc_equal(rc, 0);

	d_iov_set(&dkey, "d_key", strlen("d_key"));
	d_iov_set(&akey, "a_key", strlen("a_key"));

	/* list at one epoch, punch, then fetch what was listed - what the clone tool used to do */
	rc = daos_obj_list_recx(req.oh, DAOS_TX_NONE, &dkey, &akey, &size, &number, listed, eprs,
				&anchor, true, NULL);
	assert_rc_equal(rc, 0);
	assert_int_not_equal(number, 0);

	for (i = 0; i < number; i++)
		punch_recxs("d_key", "a_key", &listed[i], 1, DAOS_TX_NONE, &req);

	iod.iod_name  = akey;
	iod.iod_type  = DAOS_IOD_ARRAY;
	iod.iod_nr    = number;
	iod.iod_recxs = listed;
	iod.iod_size  = size;
	d_iov_set(&iov, buf, len * number);
	sgl.sg_nr     = 1;
	sgl.sg_nr_out = 0;
	sgl.sg_iovs   = &iov;

	rc = daos_obj_fetch(req.oh, DAOS_TX_NONE, 0, &dkey, 1, &iod, &sgl, NULL, NULL);
	assert_rc_equal(rc, 0);
	print_message("fetch after punch at DAOS_TX_NONE: sg_nr_out %u\n", sgl.sg_nr_out);
	assert_int_equal(sgl.sg_nr_out, 0);

	clone_copy_akey(req.oh, dst_oh, th, "d_key", "a_key", &stat);
	clone_copy_report("under snapshot", &stat);
	assert_int_equal(stat.ccs_iom_short, 0);
	assert_int_equal(stat.ccs_enum_len, len * CLONE_RECX_NR);
	clone_verify_akey(req.oh, dst_oh, th, "d_key", "a_key", 2 * len * CLONE_RECX_NR);

	rc = daos_tx_close(th, NULL);
	assert_rc_equal(rc, 0);
	epr.epr_lo = snap_epoch;
	epr.epr_hi = snap_epoch;
	rc         = daos_cont_destroy_snap(arg->coh, epr, NULL);
	assert_rc_equal(rc, 0);

	rc = daos_obj_close(dst_oh, NULL);
	assert_rc_equal(rc, 0);
	D_FREE(buf);
	D_FREE(data);
	ioreq_fini(&req);
}

/** create a new pool/container for each test */
static const struct CMUnitTest ec_tests[] = {
    {"EC0: ec dkey list and punch test", ec_dkey_list_punch, async_disable, test_case_teardown},
    {"EC1: ec akey list and punch test", ec_akey_list_punch, async_disable, test_case_teardown},
    {"EC2: ec rec list and punch test", ec_rec_list_punch, async_disable, test_case_teardown},
    {"EC3: ec partial update then aggregation", ec_partial_update_agg, async_disable,
     test_case_teardown},
    {"EC4: ec cross cell partial update then aggregation", ec_cross_cell_partial_update_agg,
     async_disable, test_case_teardown},
    {"EC5: ec full and partial update then aggregation", ec_full_partial_update_agg, async_disable,
     test_case_teardown},
    {"EC6: ec partial and full update then aggregation", ec_partial_full_update_agg, async_disable,
     test_case_teardown},
    {"EC7: ec file size check on parity", dfs_ec_check_size, async_disable, test_case_teardown},
    {"EC8: ec file size check on non-parity", dfs_ec_check_size_nonparity, async_disable,
     test_case_teardown},
    {"EC9: ec aggregation failed", ec_agg_fail, async_disable, test_case_teardown},
    {"EC10: ec aggregation peer update failed", ec_agg_peer_fail, async_disable,
     test_case_teardown},
    {"EC11: ec single-value array mixed IO", ec_singv_array_mixed_io, async_disable,
     test_case_teardown},
    {"EC12: ec full stripe snapshot", ec_full_stripe_snapshot, async_disable, test_case_teardown},
    {"EC13: ec partial stripe snapshot", ec_partial_stripe_snapshot, async_disable,
     test_case_teardown},
    {"EC14: ec partial stripe cross boundary snapshot", ec_partial_stripe_cross_boundry_snapshot,
     async_disable, test_case_teardown},
    {"EC15: ec punch and check_size", ec_punch_check_size, async_disable, test_case_teardown},
    {"EC16: ec single-value overwrite", ec_singv_overwrite, async_disable, test_case_teardown},
    {"EC17: ec single-value different size fetch", ec_singv_diff_size_fetch, async_disable,
     test_case_teardown},
    {"EC18: ec conditional fetch", ec_cond_fetch, async_disable, test_case_teardown},
    {"EC19: ec few partial stripe update", ec_few_partial_stripe_aggregation, async_disable,
     test_case_teardown},
    {"EC20: ec recx list from parity", ec_rec_parity_list, async_disable, test_case_teardown},
    {"EC21: ec update two akeys and parity shards failed", ec_update_2akeys, async_disable,
     test_case_teardown},
    {"EC22: ec data recovery", ec_data_recov, async_disable, test_case_teardown},
    {"EC23: ec multi-singv overwrite", ec_multi_singv_overwrite, async_disable, test_case_teardown},
    {"EC24: ec multi-array update", ec_multi_array, async_disable, test_case_teardown},
    {"EC25: ec dkey enumerate with failure shard", ec_dkey_enum_fail, async_disable,
     test_case_teardown},
    {"EC26: ec single nvme io failed", ec_single_stripe_nvme_io, async_disable, test_case_teardown},
    {"EC27: ec double nvme io failed", ec_two_stripes_nvme_io, async_disable, test_case_teardown},
    {"EC28: ec three nvme io failed", ec_three_stripes_nvme_io, async_disable, test_case_teardown},
    {"EC29: ec full and partial punch then aggregation", ec_full_partial_punch_agg, async_disable,
     test_case_teardown},
    {"EC30: ec fetch iom merge", ec_fetch_iom, async_disable, test_case_teardown},
    {"EC31: ec fetch multiple iom merge", ec_fetch_multi_iom, async_disable, test_case_teardown},
    {"EC32: cont clone copy of punched stripes", ec_clone_punched_stripe, async_disable,
     test_case_teardown},
    {"EC33: cont clone copy of sparse stripes", ec_clone_sparse_stripe, async_disable,
     test_case_teardown},
    {"EC34: cont clone copy of a random workload", ec_clone_random, async_disable,
     test_case_teardown},
    {"EC35: cont clone copy under a snapshot", clone_epoch_skew, async_disable, test_case_teardown},
    {"EC36: ec single-value stale shard fetch", ec_singv_stale_shard_fetch, async_disable,
     test_case_teardown},
    {"EC37: ec list each key once", ec_key_enum_once, async_disable, test_case_teardown},
};

int
run_daos_ec_io_test(int rank, int size, int *sub_tests, int sub_tests_size)
{
	int rc = 0;

	par_barrier(PAR_COMM_WORLD);
	if (sub_tests_size == 0) {
		sub_tests_size = ARRAY_SIZE(ec_tests);
		sub_tests = NULL;
	}

	rc = run_daos_sub_tests("DAOS_EC", ec_tests, ARRAY_SIZE(ec_tests),
				sub_tests, sub_tests_size, ec_setup,
				test_teardown);

	par_barrier(PAR_COMM_WORLD);

	return rc;
}
