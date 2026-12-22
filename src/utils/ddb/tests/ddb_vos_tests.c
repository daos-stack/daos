/**
 * (C) Copyright 2022-2024 Intel Corporation.
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 * (C) Copyright 2025 Vdura Inc.
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include <gurt/debug.h>
#include <daos/tests_lib.h>
#include <ddb_vos.h>
#include <ddb_common.h>
#include <daos_srv/vos.h>
#include <ddb_parse.h>
#include "ddb_cmocka.h"
#include "ddb_test_driver.h"

/* Tests relying on DAOS fault injection cannot run on builds that compile it out (release) */
#if FAULT_INJECTION
#define FAULT_INJECTION_REQUIRED()                                                                 \
	do {                                                                                       \
	} while (0)
#else
#define FAULT_INJECTION_REQUIRED()                                                                 \
	do {                                                                                       \
		print_message("Skip test %s(): Fault injection required\n", __func__);             \
		skip();                                                                            \
	} while (0)
#endif /* FAULT_INJECTION */

/*
 * The tests in this file depend on a VOS instance with a bunch of data written. The tests will
 * verify that different parts of the VOS tree can be navigated/iterated. The way the
 */

static int fake_cont_handler_call_count;
static struct ddb_cont fake_cont_handler_conts[64];
int fake_cont_handler(struct ddb_cont *cont, void *args)
{
	assert_true(fake_cont_handler_call_count < ARRAY_SIZE(fake_cont_handler_conts));
	fake_cont_handler_conts[fake_cont_handler_call_count] = *cont;
	fake_cont_handler_call_count++;

	return 0;
}

static int fake_obj_handler_call_count;
static struct ddb_obj fake_obj_handler_objs[128];
int fake_obj_handler(struct ddb_obj *obj, void *args)
{
	assert_true(fake_obj_handler_call_count < ARRAY_SIZE(fake_obj_handler_objs));
	fake_obj_handler_objs[fake_obj_handler_call_count] = *obj;
	fake_obj_handler_call_count++;

	return 0;
}

static int fake_dkey_handler_call_count;
static struct ddb_key fake_dkey_handler_dkeys[1024];
int fake_dkey_handler(struct ddb_key *key, void *args)
{
	assert_true(fake_dkey_handler_call_count < ARRAY_SIZE(fake_dkey_handler_dkeys));
	fake_dkey_handler_dkeys[fake_dkey_handler_call_count] = *key;
	fake_dkey_handler_call_count++;

	return 0;
}

static int fake_akey_handler_call_count;
static struct ddb_key fake_akey_handler_akeys[2048 * 10];
int fake_akey_handler(struct ddb_key *key, void *args)
{
	assert_true(fake_akey_handler_call_count < ARRAY_SIZE(fake_akey_handler_akeys));
	fake_akey_handler_akeys[fake_akey_handler_call_count] = *key;
	fake_akey_handler_call_count++;

	return 0;
}

static int fake_sv_handler_call_count;
static struct ddb_sv fake_sv_handler_svs[2048 * 10];
int fake_sv_handler(struct ddb_sv *sv, void *args)
{
	assert_true((uint32_t)fake_sv_handler_call_count < ARRAY_SIZE(fake_sv_handler_svs));
	fake_sv_handler_svs[fake_sv_handler_call_count] = *sv;
	fake_sv_handler_call_count++;

	return 0;
}

static int fake_array_handler_call_count;
static struct ddb_array fake_array_handler_arrays[2048 * 10];
int fake_array_handler(struct ddb_array *array, void *args)
{
	assert_true(fake_array_handler_call_count < ARRAY_SIZE(fake_array_handler_arrays));
	fake_array_handler_arrays[fake_array_handler_call_count] = *array;
	fake_array_handler_call_count++;

	return 0;
}

static void
fake_call_counts_reset()
{
	fake_cont_handler_call_count = 0;
	fake_obj_handler_call_count = 0;
	fake_dkey_handler_call_count = 0;
	fake_akey_handler_call_count = 0;
	fake_sv_handler_call_count = 0;
	fake_array_handler_call_count = 0;
}

static struct vos_tree_handlers fake_handlers = {
	.ddb_cont_handler = fake_cont_handler,
	.ddb_obj_handler = fake_obj_handler,
	.ddb_dkey_handler = fake_dkey_handler,
	.ddb_akey_handler = fake_akey_handler,
	.ddb_sv_handler = fake_sv_handler,
	.ddb_array_handler = fake_array_handler,
};

#define expect_int_equal(a, b, rc) \
	do { \
		if ((a) != (b)) { \
			rc++; \
			print_error("%s:%d - %lu != %lu\n", __FILE__, __LINE__, \
					(uint64_t)(a), (uint64_t)(b)); \
		} \
	} while (0)

#define assert_ddb_iterate(poh, cont_uuid, oid, dkey, akey, is_recx, recursive, expected_cont, \
			   expected_obj, expected_dkey, expected_akey, \
			   expected_sv, expected_array) \
	assert_success(__assert_ddb_iterate(poh, cont_uuid, oid, dkey, \
	akey, is_recx, recursive, expected_cont, expected_obj, \
	expected_dkey, expected_akey, expected_sv, expected_array))
static int
__assert_ddb_iterate(daos_handle_t poh, uuid_t *cont_uuid, daos_unit_oid_t *oid, daos_key_t *dkey,
		     daos_key_t *akey, bool is_recx, bool recursive, uint32_t expected_cont,
		     uint32_t expected_obj, uint32_t expected_dkey, uint32_t expected_akey,
		     uint32_t expected_sv, uint32_t expected_array)
{
	int			i;
	int			rc = 0;
	struct dv_tree_path	path = {0};

	if (cont_uuid)
		uuid_copy(path.vtp_cont, *cont_uuid);
	if (oid)
		path.vtp_oid = *oid;
	if (dkey)
		path.vtp_dkey = *dkey;
	if (akey)
		path.vtp_akey = *akey;
	path.vtp_is_recx = is_recx;

	assert_success(dv_iterate(poh, &path, recursive, &fake_handlers, NULL, NULL));

	expect_int_equal(expected_cont, fake_cont_handler_call_count, rc);
	expect_int_equal(expected_obj, fake_obj_handler_call_count, rc);
	expect_int_equal(expected_dkey, fake_dkey_handler_call_count, rc);
	expect_int_equal(expected_akey, fake_akey_handler_call_count, rc);
	expect_int_equal(expected_sv, fake_sv_handler_call_count, rc);
	expect_int_equal(expected_array, fake_array_handler_call_count, rc);

	for (i = 0; i < expected_cont; i++)
		expect_int_equal(i, fake_cont_handler_conts[i].ddbc_idx, rc);

	/* Even if a parent handler isn't seen it's because only children of the parent
	 * are listed. Always assume 1 parent.
	 */

	/* In these tests the objs will always be evenly distributed in the conts */
	expected_cont = expected_cont == 0 ? 1 : expected_cont;
	for (i = 0; i < expected_obj; i++)
		expect_int_equal(i % (expected_obj / expected_cont),
				 fake_obj_handler_objs[i].ddbo_idx, rc);

	expected_obj = expected_obj == 0 ? 1 : expected_obj;
	for (i = 0; i < expected_dkey; i++)
		expect_int_equal(i % (expected_dkey / expected_obj),
				 fake_dkey_handler_dkeys[i].ddbk_idx, rc);

	expected_dkey = expected_dkey == 0 ? 1 : expected_dkey;
	for (i = 0; i < expected_akey; i++)
		expect_int_equal(i % (expected_akey / expected_dkey),
				 fake_akey_handler_akeys[i].ddbk_idx, rc);

	fake_call_counts_reset();

	return rc;
}

static void
open_pool_test(void **state)
{
	struct ddb_ctx          ctx  = {0};
	struct dt_vos_pool_ctx *tctx = *state;

	assert_success(
	    dv_pool_open(tctx->dvt_pmem_file, NULL, &ctx, &ctx.dc_poh, 0, ctx.dc_write_mode));
	assert_success(dv_pool_close(ctx.dc_poh));

	/* should be able to open again after closing */
	assert_success(
	    dv_pool_open(tctx->dvt_pmem_file, NULL, &ctx, &ctx.dc_poh, 0, ctx.dc_write_mode));
	assert_success(dv_pool_close(ctx.dc_poh));
}

static void
list_items_test(void **state)
{
	struct dt_vos_pool_ctx	*tctx = *state;
	daos_handle_t		 poh = tctx->dvt_poh;

	uint32_t		 cont_count = tctx->dvt_cont_count;
	uint32_t		 obj_count = tctx->dvt_obj_count;
	uint32_t		 dkey_count = tctx->dvt_dkey_count;
	uint32_t		 akey_count = tctx->dvt_akey_count;

	/*
	 * The vos tree is created with equal number of children at each level. Meaning if
	 * cont_count is 10 and obj_count is 10, there are 10 objects for each cont, 100
	 * in total.
	 *
	 * Half of the akeys are single value and half are arrays
	 */

	/* list containers */
	assert_ddb_iterate(poh, NULL, NULL, NULL, NULL, false, false, cont_count, 0, 0, 0, 0, 0);
	assert_ddb_iterate(poh, NULL, NULL, NULL, NULL, false, true,
			   cont_count,
			   cont_count * obj_count,
			   cont_count * obj_count * dkey_count,
			   cont_count * obj_count * dkey_count * akey_count,
			   cont_count * obj_count * dkey_count * akey_count / 2,
			   cont_count * obj_count * dkey_count * akey_count / 2);

	/* list objects of a container */
	assert_ddb_iterate(poh, &g_uuids[0], NULL, NULL, NULL, false, false,
			   0, obj_count, 0, 0, 0, 0);
	assert_ddb_iterate(poh, &g_uuids[0], NULL, NULL, NULL, false, true,
			   0, obj_count,
			   obj_count * dkey_count,
			   obj_count * dkey_count * akey_count,
			   obj_count * dkey_count * akey_count / 2,
			   obj_count * dkey_count * akey_count / 2);

	/* list dkeys of an object */
	assert_ddb_iterate(poh, &g_uuids[0], &g_oids[0], NULL, NULL, false, false,
			   0, 0, dkey_count, 0, 0, 0);
	assert_ddb_iterate(poh, &g_uuids[0], &g_oids[0], NULL, NULL, false, true,
			   0, 0, dkey_count, dkey_count * akey_count,
			   dkey_count * akey_count / 2,
			   dkey_count * akey_count / 2);

	/* list akeys of a dkey */
	assert_ddb_iterate(poh, &g_uuids[0], &g_oids[0], &g_dkeys[0], NULL, false, false,
			   0, 0, 0, akey_count, 0, 0);
	assert_ddb_iterate(poh, &g_uuids[0], &g_oids[0], &g_dkeys[0], NULL, false, true,
			   0, 0, 0, akey_count, akey_count / 2, akey_count / 2);

	/* list values in akeys */
	assert_ddb_iterate(poh, &g_uuids[0], &g_oids[0], &g_dkeys[0], &g_akeys[0], true, false,
			   0, 0, 0, 0, 0, 1);
	assert_ddb_iterate(poh, &g_uuids[0], &g_oids[0], &g_dkeys[0], &g_akeys[1], false, true,
			   0, 0, 0, 0, 1, 0);
}

static void
get_cont_uuid_from_idx_tests(void **state)
{
	struct dt_vos_pool_ctx	*tctx = *state;
	uuid_t uuid;
	uuid_t uuid_2;
	int i;

	assert_rc_equal(-DER_NONEXIST, dv_get_cont_uuid(tctx->dvt_poh, 10000000, uuid));
	assert_success(dv_get_cont_uuid(tctx->dvt_poh, 0, uuid));
	for (i = 1; i < 5; i++) {
		assert_success(dv_get_cont_uuid(tctx->dvt_poh, i, uuid_2));
		assert_uuid_not_equal(uuid, uuid_2);
	}

	/* while containers aren't in the same order they were inserted (and the order can't
	 * be guaranteed), it should be the same order each time assuming no data is
	 * inserted/deleted.
	 */
	for (i = 0; i < 100; i++) {
		assert_success(dv_get_cont_uuid(tctx->dvt_poh, 0, uuid_2));
		assert_uuid_equal(uuid, uuid_2);
	}
}

static void
get_dkey_from_idx_tests(void **state)
{
	struct dt_vos_pool_ctx	*tctx = *state;
	daos_unit_oid_t uoid = {0};
	int i;

	daos_handle_t coh = DAOS_HDL_INVAL;
	daos_key_t dkey;
	daos_key_t dkey2;

	assert_rc_equal(-DER_INVAL, dv_get_dkey(coh, uoid, 0, &dkey));
	vos_cont_open(tctx->dvt_poh, g_uuids[0], &coh);
	assert_rc_equal(-DER_INVAL, dv_get_dkey(coh, uoid, 0, &dkey));
	uoid = g_oids[0];

	assert_success(dv_get_dkey(coh, uoid, 0, &dkey));
	i = 1;
	while (SUCCESS(dv_get_dkey(coh, uoid, i, &dkey2))) {
		assert_key_not_equal(dkey, dkey2);
		i++;
		daos_iov_free(&dkey2);
	}

	for (i = 0; i < 100; i++) {
		assert_success(dv_get_dkey(coh, uoid, 0, &dkey2));
		assert_key_equal(dkey, dkey2);
		daos_iov_free(&dkey2);
	}
	daos_iov_free(&dkey);

	vos_cont_close(coh);
}

static void
get_akey_from_idx_tests(void **state)
{
	struct dt_vos_pool_ctx	*tctx = *state;
	daos_unit_oid_t		 uoid = {0};
	daos_handle_t		 coh = DAOS_HDL_INVAL;
	daos_key_t		 dkey = {0};
	daos_key_t		 akey = {0};
	daos_key_t		 akey2 = {0};
	int			 i;

	assert_rc_equal(-DER_INVAL, dv_get_akey(coh, uoid, &dkey, 0, &akey));
	assert_success(vos_cont_open(tctx->dvt_poh, g_uuids[0], &coh));
	assert_rc_equal(-DER_INVAL, dv_get_akey(coh, uoid, &dkey, 0, &akey));
	uoid = g_oids[0];
	assert_rc_equal(-DER_NONEXIST, dv_get_akey(coh, uoid, &dkey, 0, &akey));
	dv_get_dkey(coh, uoid, 0, &dkey);

	assert_success(dv_get_akey(coh, uoid, &dkey, 0, &akey));
	i = 1;
	while (SUCCESS(dv_get_akey(coh, uoid, &dkey, i, &akey2))) {
		assert_key_not_equal(akey, akey2);
		i++;
		daos_iov_free(&akey2);
	}

	for (i = 0; i < 100; i++) {
		assert_success(dv_get_akey(coh, uoid, &dkey, 0, &akey2));
		assert_memory_equal(akey.iov_buf, akey2.iov_buf, akey.iov_len);
		daos_iov_free(&akey2);
	}
	daos_iov_free(&dkey);
	daos_iov_free(&akey);

	vos_cont_close(coh);
}

static void
get_recx_from_idx_tests(void **state)
{
	struct dt_vos_pool_ctx	*tctx = *state;
	daos_unit_oid_t		 uoid = {0};
	daos_handle_t		 coh = DAOS_HDL_INVAL;
	daos_key_t		 dkey = {0};
	daos_key_t		 akey = {0};
	daos_recx_t		 recx = {0};

	assert_rc_equal(-DER_INVAL, dv_get_recx(coh, uoid, &dkey, &akey, 0, &recx));

	assert_success(vos_cont_open(tctx->dvt_poh, g_uuids[0], &coh));
	assert_rc_equal(-DER_INVAL, dv_get_recx(coh, uoid, &dkey, &akey, 0, &recx));
	dv_get_object_oid(coh, 0, &uoid);
	assert_rc_equal(-DER_NONEXIST, dv_get_recx(coh, uoid, &dkey, &akey, 0, &recx));
	dv_get_dkey(coh, uoid, 0, &dkey);
	assert_rc_equal(-DER_NONEXIST, dv_get_recx(coh, uoid, &dkey, &akey, 0, &recx));
	dv_get_akey(coh, uoid, &dkey, 0, &akey);
	assert_success(dv_get_recx(coh, uoid, &dkey, &akey, 0, &recx));
	daos_iov_free(&dkey);
	daos_iov_free(&akey);

	vos_cont_close(coh);
}

static int fake_dump_superblock_cb_called;
static struct ddb_superblock fake_dump_superblock_cb_sb;
static int
fake_dump_superblock_cb(void *cb_arg, struct ddb_superblock *sb)
{
	fake_dump_superblock_cb_called++;
	fake_dump_superblock_cb_sb = *sb;

	return 0;
}

static void
get_superblock_tests(void **state)
{
	struct dt_vos_pool_ctx	*tctx = *state;

	assert_rc_equal(-DER_INVAL, dv_superblock(DAOS_HDL_INVAL,
						  fake_dump_superblock_cb, NULL));

	assert_success(dv_superblock(tctx->dvt_poh, fake_dump_superblock_cb, NULL));
	assert_int_equal(1, fake_dump_superblock_cb_called);

	/* just do some basics to verify got a valid pool df */
	assert_true(fake_dump_superblock_cb_sb.dsb_durable_format_version);
}

static void
obj_id_2_ddb_test(void **state)
{
	struct ddb_obj	obj = {0};
	daos_obj_id_t	oid = {0};

	daos_obj_set_oid(&oid, DAOS_OT_MULTI_HASHED, OR_RP_2, 2, 0);

	dv_oid_to_obj(oid, &obj);

	assert_int_equal(2, obj.ddbo_nr_grps);
	assert_string_equal("DAOS_OT_MULTI_HASHED", obj.ddbo_otype_str);
}


static uint32_t fake_dump_value_cb_called;
static d_iov_t fake_dump_value_cb_value;
static uint8_t fake_dump_value_cb_value_buf[128];
static int
fake_dump_value_cb(void *cb_args, d_iov_t *value)
{
	fake_dump_value_cb_called++;
	assert_true(value->iov_len <= ARRAY_SIZE(fake_dump_value_cb_value_buf));
	fake_dump_value_cb_value = *value;
	fake_dump_value_cb_value.iov_buf = fake_dump_value_cb_value_buf;
	memcpy(fake_dump_value_cb_value_buf, value->iov_buf, value->iov_len);
	return 0;
}

static int
test_dump_value(daos_handle_t poh, uuid_t cont_uuid, daos_unit_oid_t oid, daos_key_t *dkey,
		daos_key_t *akey, daos_recx_t *recx, dv_dump_value_cb dump_cb, void *cb_arg)
{
	struct dv_tree_path	 path = {0};

	uuid_copy(path.vtp_cont, cont_uuid);
	path.vtp_oid = oid;
	path.vtp_dkey = *dkey;
	path.vtp_akey = *akey;
	if (recx)
		path.vtp_recx = *recx;

	return dv_dump_value(poh, &path, dump_cb, cb_arg);

}

static void
get_value_tests(void **state)
{
	struct dt_vos_pool_ctx	*tctx = *state;
	daos_recx_t		 recx = {.rx_idx = 0, .rx_nr = 10};

	/* first akey is a recx */
	assert_success(test_dump_value(tctx->dvt_poh, g_uuids[0], g_oids[0], &g_dkeys[0],
				       &g_akeys[0], &recx, fake_dump_value_cb, NULL));

	assert_int_equal(1, fake_dump_value_cb_called);
	assert_non_null(fake_dump_value_cb_value.iov_buf);
	assert_true(fake_dump_value_cb_value.iov_len > 0);

	/* second akey is a single value */
	fake_dump_value_cb_called = 0;
	assert_success(test_dump_value(tctx->dvt_poh, g_uuids[0], g_oids[0], &g_dkeys[0],
				       &g_akeys[1], NULL, fake_dump_value_cb, NULL));

	assert_int_equal(1, fake_dump_value_cb_called);
	assert_non_null(fake_dump_value_cb_value.iov_buf);
	assert_true(fake_dump_value_cb_value.iov_len > 0);
}

static uint32_t fake_dump_ilog_entry_called;
static int
fake_dump_ilog_entry(void *cb_arg, struct ddb_ilog_entry *entry)
{
	fake_dump_ilog_entry_called++;
	return 0;
}

static void
get_obj_ilog_tests(void **state)
{
	struct dt_vos_pool_ctx	*tctx = *state;
	daos_handle_t coh;

	daos_unit_oid_t null_oid = {0};
	daos_unit_oid_t bad_oid = {.id_pub.lo = 1};

	assert_success(vos_cont_open(tctx->dvt_poh, g_uuids[0], &coh));

	assert_rc_equal(-DER_INVAL, dv_get_obj_ilog_entries(DAOS_HDL_INVAL, null_oid,
							    fake_dump_ilog_entry, NULL));
	assert_rc_equal(-DER_INVAL, dv_get_obj_ilog_entries(DAOS_HDL_INVAL, g_oids[0],
							    fake_dump_ilog_entry, NULL));
	assert_rc_equal(-DER_INVAL, dv_get_obj_ilog_entries(coh, null_oid,
							    fake_dump_ilog_entry, NULL));
	assert_rc_equal(-DER_INVAL, dv_get_obj_ilog_entries(coh, bad_oid,
							    fake_dump_ilog_entry, NULL));

	assert_success(dv_get_obj_ilog_entries(coh, g_oids[0], fake_dump_ilog_entry, NULL));

	assert_int_equal(1, fake_dump_ilog_entry_called);

	vos_cont_close(coh);
}

static void
abort_obj_ilog_tests(void **state)
{
	struct dt_vos_pool_ctx	*tctx = *state;
	daos_handle_t		 coh = {0};
	daos_unit_oid_t		 null_oid = {0};

	fake_dump_ilog_entry_called = 0;

	/* error handling */
	assert_rc_equal(-DER_INVAL, dv_process_obj_ilog_entries(coh, null_oid, DDB_ILOG_OP_ABORT));

	assert_success(vos_cont_open(tctx->dvt_poh, g_uuids[0], &coh));

	/* First make sure there is an ilog to rm */
	assert_success(dv_get_obj_ilog_entries(coh, g_oids[0], fake_dump_ilog_entry, NULL));
	assert_int_equal(1, fake_dump_ilog_entry_called);
	fake_dump_ilog_entry_called = 0;

	/* Abort the ilogs */
	assert_success(dv_process_obj_ilog_entries(coh, g_oids[0], DDB_ILOG_OP_ABORT));

	/* Now should not be any ilog entries */
	assert_success(dv_get_obj_ilog_entries(coh, g_oids[0], fake_dump_ilog_entry, NULL));
	assert_int_equal(0, fake_dump_ilog_entry_called);

	vos_cont_close(coh);
}

static void
get_dkey_ilog_tests(void **state)
{
	struct dt_vos_pool_ctx	*tctx = *state;
	daos_handle_t		 coh;
	daos_unit_oid_t		 null_oid = {0};

	assert_success(vos_cont_open(tctx->dvt_poh, g_uuids[0], &coh));

	assert_rc_equal(-DER_INVAL, dv_get_key_ilog_entries(DAOS_HDL_INVAL, null_oid, NULL, NULL,
							    fake_dump_ilog_entry, NULL));

	fake_dump_ilog_entry_called = 0;
	assert_success(dv_get_key_ilog_entries(coh, g_oids[1], &g_dkeys[0], NULL,
					       fake_dump_ilog_entry,
					       NULL));
	assert_int_equal(1, fake_dump_ilog_entry_called);

	fake_dump_ilog_entry_called = 0;
	assert_success(dv_get_key_ilog_entries(coh, g_oids[1], &g_dkeys[0], &g_akeys[0],
					       fake_dump_ilog_entry,
					       NULL));
	assert_int_equal(1, fake_dump_ilog_entry_called);
	fake_dump_ilog_entry_called = 0;

	vos_cont_close(coh);
}

static void
abort_dkey_ilog_tests(void **state)
{
	struct dt_vos_pool_ctx	*tctx = *state;
	daos_handle_t		 coh;
	daos_unit_oid_t		 null_oid = {0};

	assert_success(vos_cont_open(tctx->dvt_poh, g_uuids[1], &coh));

	assert_invalid(dv_process_key_ilog_entries(DAOS_HDL_INVAL, null_oid, NULL, NULL,
						   DDB_ILOG_OP_UNKNOWN));


	/* akey */
	assert_success(dv_get_key_ilog_entries(coh, g_oids[0], &g_dkeys[0], &g_akeys[0],
					       fake_dump_ilog_entry, NULL));
	assert_int_equal(1, fake_dump_ilog_entry_called);

	assert_success(dv_process_key_ilog_entries(coh, g_oids[0], &g_dkeys[0], &g_akeys[0],
						   DDB_ILOG_OP_ABORT));

	fake_dump_ilog_entry_called = 0;
	assert_success(dv_get_key_ilog_entries(coh, g_oids[0], &g_dkeys[0], &g_akeys[0],
					       fake_dump_ilog_entry, NULL));
	assert_int_equal(0, fake_dump_ilog_entry_called);

	/* dkey */
	assert_success(dv_get_key_ilog_entries(coh, g_oids[0], &g_dkeys[0], NULL,
					       fake_dump_ilog_entry, NULL));
	assert_int_equal(1, fake_dump_ilog_entry_called);

	assert_success(dv_process_key_ilog_entries(coh, g_oids[0], &g_dkeys[0], NULL,
						   DDB_ILOG_OP_ABORT));

	fake_dump_ilog_entry_called = 0;
	assert_success(dv_get_key_ilog_entries(coh, g_oids[0], &g_dkeys[0], NULL,
					       fake_dump_ilog_entry, NULL));
	assert_int_equal(0, fake_dump_ilog_entry_called);

	vos_cont_close(coh);
}

int committed_entry_handler_called;
struct dv_dtx_committed_entry committed_entry_handler_entry;
static int
committed_entry_handler(struct dv_dtx_committed_entry *entry, void *cb_arg)
{
	committed_entry_handler_called++;
	committed_entry_handler_entry = *entry;

	return 0;
}

int active_entry_handler_called;
struct dv_dtx_active_entry active_entry_handler_entry;
static int
active_entry_handler(struct dv_dtx_active_entry *entry, void *cb_arg)
{
	active_entry_handler_called++;
	active_entry_handler_entry = *entry;

	return 0;
}

static void
get_dtx_tables_tests(void **state)
{
	struct dt_vos_pool_ctx	*tctx = *state;
	daos_handle_t		 coh = DAOS_HDL_INVAL;

	assert_rc_equal(-DER_INVAL, dv_dtx_get_cmt_table(coh, committed_entry_handler, NULL));
	assert_int_equal(0, committed_entry_handler_called);

	assert_rc_equal(-DER_INVAL, dv_dtx_get_act_table(coh, active_entry_handler, NULL));
	assert_int_equal(0, active_entry_handler_called);

	assert_success(vos_cont_open(tctx->dvt_poh, g_uuids[0], &coh));

	dvt_vos_insert_2_records_with_dtx(coh);

	assert_success(dv_dtx_get_cmt_table(coh, committed_entry_handler, NULL));
	assert_int_equal(1, committed_entry_handler_called);

	assert_success(dv_dtx_get_act_table(coh, active_entry_handler, NULL));
	assert_int_equal(1, active_entry_handler_called);

	vos_cont_close(coh);
}

static void
verify_correct_params_for_update_value_tests(void **state)
{
	struct dt_vos_pool_ctx *tctx = *state;
	daos_handle_t		poh = tctx->dvt_poh;
	struct dv_tree_path	vtp = {};
	d_iov_t			value_iov = {0};

	assert_rc_equal(-DER_INVAL, dv_update(DAOS_HDL_INVAL, &vtp, &value_iov));
	assert_rc_equal(-DER_INVAL, dv_update(poh, &vtp, &value_iov));

	uuid_copy(vtp.vtp_cont, g_uuids[3]);
	vtp.vtp_oid = g_oids[0];
	vtp.vtp_dkey = g_dkeys[0];
	vtp.vtp_akey = g_akeys[0];
	assert_rc_equal(-DER_INVAL, dv_update(poh, &vtp, &value_iov));
}

static void
assert_update_existing_path(daos_handle_t poh, struct dv_tree_path *vtp)
{
	d_iov_t	value_iov = {0};
	char	value_buf[256];

	/* First get the value_buf using dump_value then use it to create an updated value */
	assert_success(dv_dump_value(poh, vtp, fake_dump_value_cb, NULL));
	snprintf(value_buf, 256, "Updated: %s", fake_dump_value_cb_value_buf);

	d_iov_set(&value_iov, value_buf, strlen(value_buf));

	/* if it's an array path, update so will be same length as new value */
	if (vtp->vtp_recx.rx_nr > 0)
		vtp->vtp_recx.rx_nr = value_iov.iov_len;
	assert_success(dv_update(poh, vtp, &value_iov));

	/* Verify that after loading the value_buf, the same value_buf is dumped */
	assert_success(dv_dump_value(poh, vtp, fake_dump_value_cb, NULL));
	assert_key_equal(value_iov, fake_dump_value_cb_value);
}

static void
update_value_to_modify_tests(void **state)
{
	struct dt_vos_pool_ctx *tctx = *state;
	daos_handle_t		poh = tctx->dvt_poh;
	struct dv_tree_path	vtp = {};
	daos_handle_t		coh;


	uuid_copy(vtp.vtp_cont, g_uuids[3]);
	vtp.vtp_oid = g_oids[0];
	vtp.vtp_dkey = g_dkeys[0];
	vtp.vtp_akey = g_akeys[1]; /* single value type */

	assert_update_existing_path(poh, &vtp);

	vtp.vtp_akey = g_akeys[0]; /* array value type */
	dv_cont_open(poh, vtp.vtp_cont, &coh);
	dv_get_recx(coh, vtp.vtp_oid, &vtp.vtp_dkey, &vtp.vtp_akey, 0, &vtp.vtp_recx);
	dv_cont_close(&coh);
	assert_update_existing_path(poh, &vtp);
}

static void
assert_update_new_path(daos_handle_t poh, struct dv_tree_path *vtp)
{
	d_iov_t	 value_iov = {0};
	char	*value_buf = "A New value";

	/* First check that the value doesn't exist */
	memset(fake_dump_value_cb_value_buf, 0, ARRAY_SIZE(fake_dump_value_cb_value_buf));
	assert_success(dv_dump_value(poh, vtp, fake_dump_value_cb, NULL));
	assert_int_equal(0, fake_dump_value_cb_value_buf[0]);

	d_iov_set(&value_iov, value_buf, strlen(value_buf));

	assert_success(dv_update(poh, vtp, &value_iov));

	/* Verify that after loading the value_buf, the same value_buf is dumped */
	assert_success(dv_dump_value(poh, vtp, fake_dump_value_cb, NULL));
	assert_key_equal(value_iov, fake_dump_value_cb_value);
}

static void
update_value_to_insert_tests(void **state)
{
	struct dt_vos_pool_ctx *tctx = *state;
	daos_handle_t		poh = tctx->dvt_poh;
	struct dv_tree_path	vtp = {};

	uuid_copy(vtp.vtp_cont, g_uuids[3]);
	/*
	 * Create a new object with dkey & akey. If this succeeds, we assume that could also create
	 * a new dkey within an existing oid, etc
	 */
	vtp.vtp_oid = dvt_gen_uoid(999);
	vtp.vtp_dkey = g_dkeys[0];
	vtp.vtp_akey = g_akeys[0];

	assert_update_new_path(poh, &vtp);
}

static void
clear_committed_table(void **state)
{
	struct dt_vos_pool_ctx *tctx = *state;
	daos_handle_t		poh = tctx->dvt_poh;
	daos_handle_t		coh;

	dv_cont_open(poh, g_uuids[5], &coh);

	dvt_vos_insert_2_records_with_dtx(coh);

	assert_int_equal(1, dv_dtx_clear_cmt_table(coh));

	committed_entry_handler_called = 0;
	dv_dtx_get_cmt_table(coh, committed_entry_handler, NULL);

	assert_int_equal(0, committed_entry_handler_called);

	dv_cont_close(&coh);
}

static void
dtx_commit_active_table(void **state)
{
	struct dt_vos_pool_ctx *tctx = *state;
	daos_handle_t		poh = tctx->dvt_poh;
	daos_handle_t		coh;

	dv_cont_open(poh, g_uuids[6], &coh);

	dvt_vos_insert_dtx_records(coh, 2, 0);

	/* Make sure there are no committed entries when starting */
	dv_dtx_get_cmt_table(coh, committed_entry_handler, NULL);
	assert_int_equal(0, committed_entry_handler_called);

	/* get a dtx_id. entry_handler_committed_entry is set when dv_dtx_get_act_table is called */
	dv_dtx_get_act_table(coh, active_entry_handler, NULL);
	assert_int_equal(2, active_entry_handler_called);
	assert_int_equal(1, dv_dtx_commit_active_entry(coh, &active_entry_handler_entry.ddtx_id));

	/* Should be 1 committed entry in the table now */
	dv_dtx_get_cmt_table(coh, committed_entry_handler, NULL);
	assert_int_equal(1, committed_entry_handler_called);

	/* Should still be 1 active */
	active_entry_handler_called = 0;
	dv_dtx_get_act_table(coh, active_entry_handler, NULL);
	assert_int_equal(1, active_entry_handler_called);

	dv_cont_close(&coh);
}

static void
dtx_abort_active_table(void **state)
{
	struct dt_vos_pool_ctx *tctx = *state;
	daos_handle_t		poh = tctx->dvt_poh;
	daos_handle_t		coh;

	dv_cont_open(poh, g_uuids[7], &coh);

	dvt_vos_insert_dtx_records(coh, 2, 0);

	/* get a dtx_id. entry_handler_committed_entry is set when dv_dtx_get_act_table is called */
	dv_dtx_get_act_table(coh, active_entry_handler, NULL);
	assert_int_equal(2, active_entry_handler_called);
	assert_success(dv_dtx_abort_active_entry(coh, &active_entry_handler_entry.ddtx_id));

	/* Should still be 0 committed entries in table */
	dv_dtx_get_cmt_table(coh, committed_entry_handler, NULL);
	assert_int_equal(0, committed_entry_handler_called);

	/* Should still be 1 active */
	active_entry_handler_called = 0;
	dv_dtx_get_act_table(coh, active_entry_handler, NULL);
	assert_int_equal(1, active_entry_handler_called);

	dv_cont_close(&coh);
}

static void
path_verify(void **state)
{
	struct dt_vos_pool_ctx		*tctx = *state;
	struct dv_indexed_tree_path	 itp = {0};
	char				 path[256];

	/* empty path is fine */
	assert_success(itp_parse("", &itp));
	assert_success(dv_path_verify(tctx->dvt_poh, &itp));
	itp_free(&itp);

	/*
	 * Container
	 */
	/* set to an index */
	assert_success(itp_parse("[0]", &itp));
	assert_success(dv_path_verify(tctx->dvt_poh, &itp));
	assert_true(itp_has_cont_complete(&itp));
	itp_free(&itp);
	/* set to a uuid */
	sprintf(path, "/%s", g_uuids_str[3]);
	assert_success(itp_parse(path, &itp));
	assert_success(dv_path_verify(tctx->dvt_poh, &itp));
	assert_true(itp_has_cont_complete(&itp));
	itp_free(&itp);

	/* parses fine, but isn't found */
	assert_success(itp_parse("[999]", &itp));
	assert_rc_equal(dv_path_verify(tctx->dvt_poh, &itp), -DDBER_INVALID_CONT);
	assert_false(itp_has_cont_complete(&itp));
	itp_free(&itp);
	assert_success(itp_parse("/99999999-9999-9999-9999-999999999999", &itp));
	assert_rc_equal(dv_path_verify(tctx->dvt_poh, &itp), -DDBER_INVALID_CONT);
	assert_false(itp_has_cont_complete(&itp));
	itp_free(&itp);

	/*
	 * object
	 */
	/* set to an index */
	assert_success(itp_parse("[0]/[0]", &itp));
	assert_success(dv_path_verify(tctx->dvt_poh, &itp));
	assert_true(itp_has_obj_complete(&itp));
	itp_free(&itp);
	/* set to an oid */
	sprintf(path, "/%s/"DF_UOID, g_uuids_str[3], DP_UOID(g_oids[0]));
	assert_success(itp_parse(path, &itp));
	assert_success(dv_path_verify(tctx->dvt_poh, &itp));
	assert_true(itp_has_obj_complete(&itp));
	itp_free(&itp);
	/* parses fine, but isn't found */
	assert_success(itp_parse("[0]/[999]", &itp));
	assert_rc_equal(dv_path_verify(tctx->dvt_poh, &itp), -DDBER_INVALID_OBJ);
	assert_false(itp_has_obj_complete(&itp));
	itp_free(&itp);
	assert_success(itp_parse("[0]/99.1.0.0", &itp));
	assert_rc_equal(dv_path_verify(tctx->dvt_poh, &itp), -DDBER_INVALID_OBJ);
	assert_false(itp_has_obj_complete(&itp));
	itp_free(&itp);

	/*
	 * dkey
	 */
	/* set to an index */
	assert_success(itp_parse("[0]/[0]/[0]", &itp));
	assert_success(dv_path_verify(tctx->dvt_poh, &itp));
	assert_true(itp_has_dkey_complete(&itp));
	itp_free(&itp);
	/* set to key */
	sprintf(path, "/%s/"DF_UOID"/%s", g_uuids_str[3], DP_UOID(g_oids[0]),
		(char *)g_dkeys[0].iov_buf);
	assert_success(itp_parse(path, &itp));
	assert_success(dv_path_verify(tctx->dvt_poh, &itp));
	assert_true(itp_has_dkey_complete(&itp));
	itp_free(&itp);
	/* parses fine, but isn't found */
	assert_success(itp_parse("[0]/[0]/[999]", &itp));
	assert_rc_equal(dv_path_verify(tctx->dvt_poh, &itp), -DDBER_INVALID_DKEY);
	assert_false(itp_has_dkey_complete(&itp));
	itp_free(&itp);
	assert_success(itp_parse("[0]/[0]/invalid_dkey", &itp));
	assert_rc_equal(dv_path_verify(tctx->dvt_poh, &itp), -DDBER_INVALID_DKEY);
	assert_false(itp_has_dkey_complete(&itp));
	itp_free(&itp);

	/*
	 * akey
	 */
	/* set to an index */
	assert_success(itp_parse("[0]/[0]/[0]/[0]", &itp));
	assert_success(dv_path_verify(tctx->dvt_poh, &itp));
	assert_true(itp_has_akey_complete(&itp));
	itp_free(&itp);
	/* set to key */
	sprintf(path, "/%s/"DF_UOID"/%s/%s", g_uuids_str[3], DP_UOID(g_oids[0]),
		(char *)g_dkeys[0].iov_buf,
		(char *)g_akeys[0].iov_buf);
	assert_success(itp_parse(path, &itp));
	assert_success(dv_path_verify(tctx->dvt_poh, &itp));
	assert_true(itp_has_akey_complete(&itp));
	itp_free(&itp);
	/* parses fine, but isn't found */
	assert_success(itp_parse("[0]/[0]/[0]/[999]", &itp));
	assert_rc_equal(dv_path_verify(tctx->dvt_poh, &itp), -DDBER_INVALID_AKEY);
	assert_false(itp_has_akey_complete(&itp));
	itp_free(&itp);
	assert_success(itp_parse("[0]/[0]/[0]/invalid_akey", &itp));
	assert_rc_equal(dv_path_verify(tctx->dvt_poh, &itp), -DDBER_INVALID_AKEY);
	assert_false(itp_has_akey_complete(&itp));
	itp_free(&itp);

	/*
	 * recx
	 */
	/* set to an index */
	assert_success(itp_parse("[3]/[0]/[0]/[0]/[0]", &itp));
	assert_success(dv_path_verify(tctx->dvt_poh, &itp));
	assert_true(itp_has_recx_complete(&itp));
	itp_free(&itp);
	/* set to key */
	sprintf(path, "/%s/"DF_UOID"/%s/%s/"DF_DDB_RECX, g_uuids_str[3], DP_UOID(g_oids[0]),
		(char *)g_dkeys[0].iov_buf,
		(char *)g_akeys[0].iov_buf,
		 DP_DDB_RECX(g_recxs[0]));
	assert_success(itp_parse(path, &itp));
	assert_success(dv_path_verify(tctx->dvt_poh, &itp));
	assert_true(itp_has_recx_complete(&itp));
	itp_free(&itp);
	/* parses fine, but isn't found */
	assert_success(itp_parse("[0]/[0]/[0]/[0]/[999]", &itp));
	assert_rc_equal(dv_path_verify(tctx->dvt_poh, &itp), -DDBER_INVALID_RECX);
	assert_false(itp_has_recx_complete(&itp));
	itp_free(&itp);
	assert_success(itp_parse("[0]/[0]/[0]/[0]/{99-100}", &itp));
	assert_rc_equal(dv_path_verify(tctx->dvt_poh, &itp), -DDBER_INVALID_RECX);
	assert_false(itp_has_recx_complete(&itp));
	itp_free(&itp);
}

#define DELETE_SUCCESS(poh, vtp) assert_success(dv_delete(poh, &vtp))
static void
delete_path_parts_tests(void **state)
{
	struct dt_vos_pool_ctx	*tctx = *state;
	daos_handle_t		 poh = tctx->dvt_poh;
	daos_handle_t		 coh;
	struct dv_tree_path	 vtp = {0};
	uuid_t			 cont_test;
	daos_unit_oid_t		 uoid_test = {0};
	daos_key_t		 dkey_test = {0};
	daos_key_t		 akey_test = {0};

	/* Don't allow empty path */
	assert_rc_equal(-DER_INVAL, dv_delete(poh, &vtp));

	dv_get_cont_uuid(poh, 0, vtp.vtp_cont);
	DELETE_SUCCESS(poh, vtp);
	dv_get_cont_uuid(poh, 0, cont_test);
	assert_uuid_not_equal(vtp.vtp_cont, cont_test);
	/* shouldn't be able to delete same container */
	assert_rc_equal(-DER_NONEXIST, dv_delete(poh, &vtp));

	/*
	 * Remaining deletes happen within a container, so open the container to get the
	 * VOS path part identifier
	 */
	dv_get_cont_uuid(poh, 0, vtp.vtp_cont);
	assert_success(dv_cont_open(poh, vtp.vtp_cont, &coh));

	/*
	 * Delete an object
	 * get oid from index 0. This will be deleted, so should not exist after
	 */
	assert_success(dv_get_object_oid(coh, 0, &vtp.vtp_oid));
	DELETE_SUCCESS(poh, vtp);
	/* index 0 should not be same oid now */
	assert_success(dv_get_object_oid(coh, 0, &uoid_test));
	assert_oid_not_equal(vtp.vtp_oid.id_pub, uoid_test.id_pub);
	/* Shouldn't be able to delete the same object again */
	assert_rc_equal(-DER_NONEXIST, dv_delete(poh, &vtp));

	/*
	 * delete dkey
	 */
	vtp.vtp_oid = uoid_test; /* reset uoid_before to oid that hasn't been deleted */
	dv_get_dkey(coh, vtp.vtp_oid, 0, &vtp.vtp_dkey);
	DELETE_SUCCESS(poh, vtp);
	/* should still have the object */
	assert_success(dv_get_object_oid(coh, 0, &uoid_test));
	assert_oid_equal(vtp.vtp_oid.id_pub, uoid_test.id_pub);
	daos_iov_free(&vtp.vtp_dkey);

	dv_get_dkey(coh, vtp.vtp_oid, 0, &dkey_test);
	assert_key_not_equal(vtp.vtp_dkey, dkey_test);

	/*
	 * delete akey
	 */
	vtp.vtp_dkey = dkey_test;
	dv_get_akey(coh, vtp.vtp_oid, &vtp.vtp_dkey, 0, &vtp.vtp_akey);
	DELETE_SUCCESS(poh, vtp);
	/* should still have the object and dkey */
	assert_success(dv_get_object_oid(coh, 0, &uoid_test));
	assert_oid_equal(vtp.vtp_oid.id_pub, uoid_test.id_pub);
	daos_iov_free(&vtp.vtp_akey);

	dv_get_dkey(coh, vtp.vtp_oid, 0, &dkey_test);
	assert_key_equal(vtp.vtp_dkey, dkey_test);
	dv_get_akey(coh, vtp.vtp_oid, &vtp.vtp_dkey, 0, &akey_test);
	assert_key_not_equal(vtp.vtp_akey, akey_test);
	daos_iov_free(&vtp.vtp_dkey);
	daos_iov_free(&akey_test);
	daos_iov_free(&dkey_test);

	dv_cont_close(&coh);
}

static int
dv_suit_setup(void **state)
{
	int                     rc;
	struct dt_vos_pool_ctx *tctx;

	rc = ddb_test_setup_vos(state);
	if (rc)
		return rc;
	tctx                           = *state;
	tctx->dvt_special_pool_destroy = true;

	return 0;
}

static int
dv_suit_teardown(void **state)
{
	struct dt_vos_pool_ctx *tctx = *state;

	if (tctx == NULL)
		fail_msg("Test context wasn't setup. Possible issue in test setup\n");

	ddb_teardown_vos(state);

	return 0;
}

static int
dv_test_setup(void **state)
{
	struct ddb_ctx          ctx  = {0};
	struct dt_vos_pool_ctx *tctx = *state;

	ctx.dc_write_mode              = true;
	active_entry_handler_called = 0;
	committed_entry_handler_called = 0;
	assert_success(
	    dv_pool_open(tctx->dvt_pmem_file, NULL, &ctx, &ctx.dc_poh, 0, ctx.dc_write_mode));
	tctx->dvt_poh = ctx.dc_poh;
	return 0;
}

static int
dv_test_teardown(void **state)
{
	struct dt_vos_pool_ctx *tctx = *state;

	assert_success(dv_pool_close(tctx->dvt_poh));
	return 0;
}

static int
dv_test_csum_setup(void **state)
{
	assert_success(dv_test_setup(state));
	ddb_test_csum_setup(state);

	return 0;
}

static int
dv_test_csum_teardown(void **state)
{
	ddb_test_csum_teardown(state);
	assert_success(dv_test_teardown(state));

	return 0;
}

static int
dv_test_csum_fi_teardown(void **state)
{
	/* disarm any fault left by a failed *_inconsistent_tests() step */
	daos_fail_value_set(0);
	daos_fail_loc_reset();

	return dv_test_csum_teardown(state);
}

static void
pool_flags_tests(void **state)
{
	struct ddb_ctx          ctx  = {0};
	struct dt_vos_pool_ctx *tctx = *state;
	uint64_t                compat_flags;
	uint64_t                incompat_flags;

	ctx.dc_write_mode = true;
	assert_success(dv_pool_open(tctx->dvt_pmem_file, NULL, &ctx, &ctx.dc_poh,
				    VOS_POF_FOR_FEATURE_FLAG, ctx.dc_write_mode));
	assert_success(dv_pool_get_flags(ctx.dc_poh, &compat_flags, &incompat_flags));
	assert(compat_flags == 0);
	assert(incompat_flags == 0);
	assert_success(dv_pool_update_flags(ctx.dc_poh, VOS_POOL_COMPAT_FLAG_SUPP,
					    VOS_POOL_INCOMPAT_FLAG_SUPP));
	assert_success(dv_pool_get_flags(ctx.dc_poh, &compat_flags, &incompat_flags));
	assert(compat_flags == VOS_POOL_COMPAT_FLAG_SUPP);
	assert(incompat_flags == VOS_POOL_INCOMPAT_FLAG_SUPP);
	assert_success(dv_pool_close(ctx.dc_poh));
}

/** Number of hexadecimal characters of a sha256 digest. */
#define SHA256_DIGEST_LEN 64

struct file_state {
	struct stat stat;
	char        digest[SHA256_DIGEST_LEN];
};

#define FILE_STATE_PRE  0
#define FILE_STATE_POST 1

/**
 * Use sha256sum utility to get the sha256 digest of the file.
 *
 * \note sha256sum was used to avoid introducing libcrypto dependency.
 *
 * \param[in]	file	Path of the file to get the digest of.
 * \param[out]	digest	Hexadecimal digest of the file: exactly SHA256_DIGEST_LEN characters,
 *			without a terminating null byte.
 */
static void
sha256sum(const char *file, char digest[SHA256_DIGEST_LEN])
{
	char cmd[1024];
	snprintf(cmd, sizeof(cmd), "sha256sum \"%s\"", file);

	FILE *fp = popen(cmd, "r");
	assert_non_null(fp);

	/** sha256sum prints: <64 hex chars>  <filename> */
	assert_int_equal(fread(digest, 1, SHA256_DIGEST_LEN, fp), SHA256_DIGEST_LEN);

	pclose(fp);
}

/**
 * Simple sequence of operations:
 * - stat + sha256sum
 * - open
 * - update a single value
 * - close
 * - stat + sha256sum
 *
 * \param[in]	tctx		Test context to get the pool name and access to the pool handle.
 * \param[out]	fs		[0] state of the pool file at the beginning and [1] at the end.
 * \param[in]	write_mode	Whether to open the pool in the write mode.
 */
static void
helper_stat_open_modify_close_stat(struct dt_vos_pool_ctx *tctx, struct file_state fs[2],
				   bool write_mode)
{
	struct ddb_ctx ctx       = {0};
	const char    *path      = tctx->dvt_pmem_file;
	daos_handle_t  saved_poh = tctx->dvt_poh;

	assert_int_equal(stat(path, &fs[FILE_STATE_PRE].stat), 0);
	sha256sum(path, fs[FILE_STATE_PRE].digest);

	ctx.dc_write_mode = write_mode;
	assert_success(dv_pool_open(path, NULL, &ctx, &ctx.dc_poh, 0, ctx.dc_write_mode));
	tctx->dvt_poh = ctx.dc_poh;
	update_value_to_modify_tests((void **)&tctx);
	assert_success(dv_pool_close(tctx->dvt_poh));
	tctx->dvt_poh = saved_poh;

	assert_int_equal(stat(path, &fs[FILE_STATE_POST].stat), 0);
	sha256sum(path, fs[FILE_STATE_POST].digest);
}

static void
read_only_vs_write_mode_test(void **state)
{
	struct dt_vos_pool_ctx *tctx = *state;
	struct file_state       fs[2];

	/** In read-only mode, the pool contents remain unchanged, and its mtime stays the same. */
	helper_stat_open_modify_close_stat(tctx, fs, false /** read-only */);
	assert_int_equal(fs[FILE_STATE_PRE].stat.st_mtime, fs[FILE_STATE_POST].stat.st_mtime);
	assert_memory_equal(fs[FILE_STATE_PRE].digest, fs[FILE_STATE_POST].digest,
			    SHA256_DIGEST_LEN);

	/** In write mode, the pool contents will change and its mtime will increase. */
	helper_stat_open_modify_close_stat(tctx, fs, true /** read-write */);
	assert_true(fs[FILE_STATE_PRE].stat.st_mtime < fs[FILE_STATE_POST].stat.st_mtime);
	assert_memory_not_equal(fs[FILE_STATE_PRE].digest, fs[FILE_STATE_POST].digest,
				SHA256_DIGEST_LEN);
}

/* Callback that returns *(int *)cb_args, or 0 if cb_args is NULL. */
static int
csum_cb_return_rc(void *cb_args, struct daos_recx_ep_list *recx_rel, daos_epoch_t sv_epoch,
		  struct dcs_ci_list *cil)
{
	return (cb_args != NULL) ? (*(int *)cb_args) : (0);
}

static void
dump_csum_error_tests(void **state)
{
	struct dt_vos_pool_ctx *tctx     = *state;
	struct dt_csum_ctx     *csum_ctx = tctx->dvt_extra;
	struct dv_tree_path     path     = {0};
	int                     rc;

	uuid_copy(path.vtp_cont, csum_ctx->dct_cont_uuid);
	path.vtp_dkey    = g_dkeys[0];
	path.vtp_akey    = g_akeys[DVT_FAKE_CSUM_AKEY_SV]; /* single value type */
	path.vtp_is_recx = false;

	/* invalid poh: error comes from vos_cont_open, not the callback (which would return 0) */
	rc = dv_dump_csum(DAOS_HDL_INVAL, &path, DAOS_EPOCH_MAX, csum_cb_return_rc, NULL);
	assert_rc_equal(-DER_INVAL, rc);
}

/*
 * g_oids[DVT_FAKE_CSUM_OID_NONE]: SV@1 without checksum info.
 * fetching at DAOS_EPOCH_MAX
 * result: SV@1 without checksum info.
 */
static int
dump_csum_sv_cb_001(void *cb_args, struct daos_recx_ep_list *recx_rel, daos_epoch_t sv_epoch,
		    struct dcs_ci_list *cil)
{
	assert_null(cb_args);
	assert_null(recx_rel);
	assert_int_equal(sv_epoch, 1);
	assert_non_null(cil);
	assert_int_equal(cil->dcl_csum_infos_nr, 0);

	return 0;
}

/*
 * g_oids[DVT_FAKE_CSUM_OID_VALID]: A SV@1, B SV@2 with checksum infos.
 * fetching at 1
 * result: A SV@1 with checksum info.
 */
static int
dump_csum_sv_cb_002(void *cb_args, struct daos_recx_ep_list *recx_rel, daos_epoch_t sv_epoch,
		    struct dcs_ci_list *cil)
{
	struct dt_csum_ctx   *csum_ctx;
	struct dcs_csum_info *ci;

	assert_non_null(cb_args);
	assert_null(recx_rel);
	assert_int_equal(sv_epoch, 1);
	assert_non_null(cil);

	csum_ctx = cb_args;
	assert_int_equal(csum_ctx->dct_sv_size, DVT_FAKE_SV_SIZE);
	assert_int_equal(csum_ctx->dct_chunk_size, DVT_FAKE_CHUNK_SIZE);
	assert_int_equal(csum_ctx->dct_csum_type, DVT_FAKE_CSUM_TYPE);
	assert_int_equal(cil->dcl_csum_infos_nr, 1);
	ci = dcs_csum_info_get(cil, 0);
	assert_true(ci_is_valid(ci));
	assert_int_equal(ci->cs_nr, 1);
	assert_true(daos_csummer_compare_csum_info(csum_ctx->dct_csummer, ci,
						   csum_ctx->dct_sv_ics[0]->ic_data));

	return 0;
}

/*
 * g_oids[DVT_FAKE_CSUM_OID_VALID]: A SV@1, B SV@2 with checksum infos.
 * fetching at DAOS_EPOCH_MAX
 * result: B SV@2 with checksum infos.
 */
static int
dump_csum_sv_cb_003(void *cb_args, struct daos_recx_ep_list *recx_rel, daos_epoch_t sv_epoch,
		    struct dcs_ci_list *cil)
{
	struct dt_csum_ctx   *csum_ctx;
	struct dcs_csum_info *ci;

	assert_non_null(cb_args);
	assert_null(recx_rel);
	assert_int_equal(sv_epoch, 2);
	assert_non_null(cil);

	csum_ctx = cb_args;
	assert_int_equal(cil->dcl_csum_infos_nr, 1);

	ci = dcs_csum_info_get(cil, 0);
	assert_true(ci_is_valid(ci));
	assert_int_equal(ci->cs_nr, 1);
	assert_true(daos_csummer_compare_csum_info(csum_ctx->dct_csummer, ci,
						   csum_ctx->dct_sv_ics[1]->ic_data));

	return 0;
}

static void
dump_csum_sv_tests(void **state)
{
	struct dt_vos_pool_ctx *tctx     = *state;
	struct dt_csum_ctx     *csum_ctx = tctx->dvt_extra;
	struct dv_tree_path     path     = {0};
	int                     rc;

	uuid_copy(path.vtp_cont, csum_ctx->dct_cont_uuid);
	path.vtp_dkey    = g_dkeys[0];
	path.vtp_akey    = g_akeys[DVT_FAKE_CSUM_AKEY_SV]; /* single value type */
	path.vtp_is_recx = false;

	/* no csum info */
	path.vtp_oid = g_oids[DVT_FAKE_CSUM_OID_NONE];
	rc = dv_dump_csum(tctx->dvt_poh, &path, DAOS_EPOCH_MAX, dump_csum_sv_cb_001, NULL);
	assert_success(rc);

	/* with csum info, epoch 1 returns the epoch-1 checksum */
	path.vtp_oid = g_oids[DVT_FAKE_CSUM_OID_VALID];
	rc           = dv_dump_csum(tctx->dvt_poh, &path, 1, dump_csum_sv_cb_002, csum_ctx);
	assert_success(rc);

	/* with csum info, DAOS_EPOCH_MAX returns the epoch-2 (latest) checksum */
	path.vtp_oid = g_oids[DVT_FAKE_CSUM_OID_VALID];
	rc = dv_dump_csum(tctx->dvt_poh, &path, DAOS_EPOCH_MAX, dump_csum_sv_cb_003, csum_ctx);
	assert_success(rc);

	/* with csum info, without callback */
	path.vtp_oid = g_oids[DVT_FAKE_CSUM_OID_VALID];
	rc           = dv_dump_csum(tctx->dvt_poh, &path, DAOS_EPOCH_MAX, NULL, NULL);
	assert_success(rc);

	/* callback failure is propagated */
	path.vtp_oid = g_oids[DVT_FAKE_CSUM_OID_VALID];
	rc           = dv_dump_csum(tctx->dvt_poh, &path, DAOS_EPOCH_MAX, csum_cb_return_rc,
				    &(int){-DER_INVAL});
	assert_rc_equal(-DER_INVAL, rc);
}

/*
 * g_oids[DVT_FAKE_CSUM_OID_NONE]: A [0, S)@1, B [S/2, 3S/2)@2 without checksum.
 * fetching at recx [0, S)@DAOS_EPOCH_MAX
 * result: A [0, S)@1, B [S/2, 3S/2)@2 without checksum infos.
 */
static int
dump_csum_recx_cb_001(void *cb_args, struct daos_recx_ep_list *recx_rel, daos_epoch_t sv_epoch,
		      struct dcs_ci_list *cil)
{
	assert_null(cb_args);
	assert_non_null(recx_rel);
	assert_int_equal(sv_epoch, 0);
	assert_non_null(cil);

	assert_int_equal(recx_rel->re_nr, DVT_FAKE_RECX_COUNT);
	assert_int_equal(recx_rel->re_items[0].re_recx.rx_idx, 0);
	assert_int_equal(recx_rel->re_items[0].re_recx.rx_nr, DVT_FAKE_RECX_SIZE);
	assert_int_equal(recx_rel->re_items[0].re_ep, 1);
	assert_int_equal(recx_rel->re_items[1].re_recx.rx_idx, DVT_FAKE_RECX_SIZE / 2);
	assert_int_equal(recx_rel->re_items[1].re_recx.rx_nr, DVT_FAKE_RECX_SIZE);
	assert_int_equal(recx_rel->re_items[1].re_ep, 2);

	/* No csum stored for g_oids[DVT_FAKE_CSUM_OID_NONE]: the checksum info list is empty. */
	assert_int_equal(cil->dcl_csum_infos_nr, 0);

	return 0;
}

/* Every entry of the recx list must be paired with the checksum info of the same index. */
#define assert_csum_recx_consistent(recx_rel, cil)                                                 \
	do {                                                                                       \
		int _i;                                                                            \
		assert_non_null(recx_rel);                                                         \
		assert_non_null(cil);                                                              \
		assert_int_equal((cil)->dcl_csum_infos_nr, (recx_rel)->re_nr);                     \
		for (_i = 0; _i < (recx_rel)->re_nr; _i++) {                                       \
			struct daos_recx_ep  *_rep = &(recx_rel)->re_items[_i];                    \
			struct dcs_csum_info *_ci  = dcs_csum_info_get((cil), _i);                 \
			assert_true(ci_is_valid(_ci));                                             \
			assert_int_equal(_ci->cs_nr,                                               \
					 daos_recx_calc_chunks(_rep->re_recx, _rep->re_rec_size,   \
							       _ci->cs_chunksize));                \
		}                                                                                  \
	} while (0)

/*
 * g_oids[DVT_FAKE_CSUM_OID_VALID]: A [0, S)@1, B [S/2, 3S/2)@2 with checksum infos.
 * fetching at recx [0, S)@DAOS_EPOCH_MAX
 * result: A [0, S)@1, B [S/2, 3S/2)@2 with checksum infos.
 */
static int
dump_csum_recx_cb_002(void *cb_args, struct daos_recx_ep_list *recx_rel, daos_epoch_t sv_epoch,
		      struct dcs_ci_list *cil)
{
	struct dt_csum_ctx   *csum_ctx;
	struct dcs_csum_info *ci;

	assert_non_null(cb_args);
	assert_non_null(recx_rel);
	assert_int_equal(sv_epoch, 0);
	assert_non_null(cil);

	csum_ctx = cb_args;
	assert_int_equal(csum_ctx->dct_recx_size, DVT_FAKE_RECX_SIZE);
	assert_int_equal(csum_ctx->dct_chunk_size, DVT_FAKE_CHUNK_SIZE);
	assert_int_equal(csum_ctx->dct_csum_type, DVT_FAKE_CSUM_TYPE);

	assert_int_equal(recx_rel->re_nr, DVT_FAKE_RECX_COUNT);
	assert_int_equal(recx_rel->re_items[0].re_recx.rx_idx, 0);
	assert_int_equal(recx_rel->re_items[0].re_recx.rx_nr, DVT_FAKE_RECX_SIZE);
	assert_int_equal(recx_rel->re_items[0].re_ep, 1);
	assert_int_equal(recx_rel->re_items[1].re_recx.rx_idx, DVT_FAKE_RECX_SIZE / 2);
	assert_int_equal(recx_rel->re_items[1].re_recx.rx_nr, DVT_FAKE_RECX_SIZE);
	assert_int_equal(recx_rel->re_items[1].re_ep, 2);

	assert_csum_recx_consistent(recx_rel, cil);

	ci = dcs_csum_info_get(cil, 0);
	assert_int_equal(ci->cs_nr, 2);
	assert_true(daos_csummer_compare_csum_info(csum_ctx->dct_csummer, ci,
						   csum_ctx->dct_recx_ics[0]->ic_data));

	ci = dcs_csum_info_get(cil, 1);
	assert_int_equal(ci->cs_nr, 2);
	assert_true(daos_csummer_compare_csum_info(csum_ctx->dct_csummer, ci,
						   csum_ctx->dct_recx_ics[1]->ic_data));

	return 0;
}

/*
 * g_oids[DVT_FAKE_PART_OID_*] = A [0, S)@1, B [0, S/2)@2
 * fetching at recx [0, S)@DAOS_EPOCH_MAX
 * result: B [0, S/2)@2, A [0, S)@1
 */
#define assert_partial_recx_layout(csum_ctx, recx_rel, cil)                                        \
	do {                                                                                       \
		struct dt_csum_ctx *_csum_ctx = (csum_ctx);                                        \
		assert_non_null(cil);                                                              \
		assert_int_equal((recx_rel)->re_nr, DVT_FAKE_PART_RECX_COUNT);                     \
		/* B: fully visible, one chunk */                                                  \
		assert_int_equal((recx_rel)->re_items[0].re_recx.rx_idx, 0);                       \
		assert_int_equal((recx_rel)->re_items[0].re_recx.rx_nr,                            \
				 _csum_ctx->dct_recx_size / 2);                                    \
		assert_int_equal((recx_rel)->re_items[0].re_ep, 2);                                \
		assert_int_equal(dcs_csum_info_get((cil), 0)->cs_nr, 1);                           \
		/* A: partially visible, all two chunks */                                         \
		assert_int_equal((recx_rel)->re_items[1].re_recx.rx_idx, 0);                       \
		assert_int_equal((recx_rel)->re_items[1].re_recx.rx_nr, _csum_ctx->dct_recx_size); \
		assert_int_equal((recx_rel)->re_items[1].re_ep, 1);                                \
		assert_int_equal(dcs_csum_info_get((cil), 1)->cs_nr, 2);                           \
		assert_csum_recx_consistent(recx_rel, cil);                                        \
	} while (0)

/*
 * g_oids[DVT_FAKE_PART_OID_VALID]: A [0, S)@1, B [0, S/2)@2 with valid checksum infos.
 * fetching at recx [0, S)@DAOS_EPOCH_MAX
 * result: B [0, S/2)@2, A [0, S)@1 with checksum infos.
 */
static int
dump_csum_recx_cb_003(void *cb_args, struct daos_recx_ep_list *recx_rel, daos_epoch_t sv_epoch,
		      struct dcs_ci_list *cil)
{
	struct dt_csum_ctx    *csum_ctx;
	struct dcs_iod_csums **part_ics;
	struct dcs_csum_info  *ci;

	assert_non_null(cb_args);
	assert_non_null(recx_rel);
	assert_int_equal(sv_epoch, 0);
	assert_non_null(cil);

	csum_ctx = cb_args;
	assert_int_equal(csum_ctx->dct_recx_size, DVT_FAKE_RECX_SIZE);
	assert_int_equal(csum_ctx->dct_chunk_size, DVT_FAKE_CHUNK_SIZE);
	assert_int_equal(csum_ctx->dct_csum_type, DVT_FAKE_CSUM_TYPE);

	assert_partial_recx_layout(csum_ctx, recx_rel, cil);

	part_ics = csum_ctx->dct_part_ics[DVT_FAKE_PART_ICS_IDX(DVT_FAKE_PART_OID_VALID)];
	ci       = dcs_csum_info_get(cil, 0);
	assert_int_equal(ci->cs_nr, 1);
	assert_true(daos_csummer_compare_csum_info(csum_ctx->dct_csummer, ci,
						   part_ics[DVT_FAKE_PART_RECX_B]->ic_data));

	ci = dcs_csum_info_get(cil, 1);
	assert_int_equal(ci->cs_nr, 2);
	assert_true(daos_csummer_compare_csum_info(csum_ctx->dct_csummer, ci,
						   part_ics[DVT_FAKE_PART_RECX_A]->ic_data));

	return 0;
}

/*
 * g_oids[DVT_FAKE_CSUM_OID_VALID]: A [0, S)@1, B [S/2, 3S/2)@2 with checksum infos.
 * fetching at recx [S/2, S)@1
 * result: A [0, S)@1 with checksum infos.
 */
static int
dump_csum_recx_cb_004(void *cb_args, struct daos_recx_ep_list *recx_rel, daos_epoch_t sv_epoch,
		      struct dcs_ci_list *cil)
{
	struct dt_csum_ctx *csum_ctx = cb_args;

	assert_non_null(cb_args);
	assert_int_equal(sv_epoch, 0);
	assert_csum_recx_consistent(recx_rel, cil);
	assert_int_equal(recx_rel->re_nr, 1);
	assert_int_equal(recx_rel->re_items[0].re_recx.rx_idx, 0);
	assert_int_equal(recx_rel->re_items[0].re_recx.rx_nr, csum_ctx->dct_recx_size);
	assert_int_equal(recx_rel->re_items[0].re_ep, 1);
	assert_int_equal(dcs_csum_info_get(cil, 0)->cs_nr, 2);
	assert_true(daos_csummer_compare_csum_info(csum_ctx->dct_csummer, dcs_csum_info_get(cil, 0),
						   csum_ctx->dct_recx_ics[0]->ic_data));

	return 0;
}

/*
 * g_oids[DVT_FAKE_CSUM_OID_VALID]: A [0, S)@1, B [S/2, 3S/2)@2 with checksum infos.
 * fetching at recx [2S, 3S)@DAOS_EPOCH_MAX (no extent stored there)
 * result: no recx list (NULL), no checksum info.
 */
static int
dump_csum_recx_cb_005(void *cb_args, struct daos_recx_ep_list *recx_rel, daos_epoch_t sv_epoch,
		      struct dcs_ci_list *cil)
{
	assert_null(cb_args);
	assert_null(recx_rel);
	assert_int_equal(sv_epoch, 0);
	assert_non_null(cil);
	assert_int_equal(cil->dcl_csum_infos_nr, 0);

	return 0;
}

static void
dump_csum_recx_tests(void **state)
{
	struct dt_vos_pool_ctx *tctx     = *state;
	struct dt_csum_ctx     *csum_ctx = tctx->dvt_extra;
	struct dv_tree_path     path     = {0};
	int                     rc;

	uuid_copy(path.vtp_cont, csum_ctx->dct_cont_uuid);
	path.vtp_dkey        = g_dkeys[0];
	path.vtp_akey        = g_akeys[DVT_FAKE_CSUM_AKEY_RECX]; /* array value type */
	path.vtp_is_recx     = true;
	path.vtp_recx.rx_idx = 0;
	path.vtp_recx.rx_nr  = csum_ctx->dct_recx_size;

	/* no csum info */
	path.vtp_oid = g_oids[DVT_FAKE_CSUM_OID_NONE];
	rc = dv_dump_csum(tctx->dvt_poh, &path, DAOS_EPOCH_MAX, dump_csum_recx_cb_001, NULL);
	assert_success(rc);

	/* with csum info */
	path.vtp_oid = g_oids[DVT_FAKE_CSUM_OID_VALID];
	rc = dv_dump_csum(tctx->dvt_poh, &path, DAOS_EPOCH_MAX, dump_csum_recx_cb_002, csum_ctx);
	assert_success(rc);

	/* partially overwritten extent: its hidden chunk's checksum is reported too */
	path.vtp_oid = g_oids[DVT_FAKE_PART_OID_VALID];
	rc = dv_dump_csum(tctx->dvt_poh, &path, DAOS_EPOCH_MAX, dump_csum_recx_cb_003, csum_ctx);
	assert_success(rc);

	/* range starting inside an extent: its whole checksum info is reported */
	path.vtp_oid         = g_oids[DVT_FAKE_CSUM_OID_VALID];
	path.vtp_recx.rx_idx = csum_ctx->dct_recx_size / 2;
	path.vtp_recx.rx_nr  = csum_ctx->dct_recx_size / 2;
	rc = dv_dump_csum(tctx->dvt_poh, &path, 1, dump_csum_recx_cb_004, csum_ctx);
	assert_success(rc);

	/* range without any stored extent: VOS reports no recx list at all (NULL) */
	path.vtp_oid         = g_oids[DVT_FAKE_CSUM_OID_VALID];
	path.vtp_recx.rx_idx = 2 * csum_ctx->dct_recx_size;
	path.vtp_recx.rx_nr  = csum_ctx->dct_recx_size;
	rc = dv_dump_csum(tctx->dvt_poh, &path, DAOS_EPOCH_MAX, dump_csum_recx_cb_005, NULL);
	assert_success(rc);

	/* with csum info, without callback */
	path.vtp_oid         = g_oids[DVT_FAKE_CSUM_OID_VALID];
	path.vtp_recx.rx_idx = 0;
	path.vtp_recx.rx_nr  = csum_ctx->dct_recx_size;
	rc                   = dv_dump_csum(tctx->dvt_poh, &path, DAOS_EPOCH_MAX, NULL, NULL);
	assert_success(rc);

	/* callback failure is propagated */
	path.vtp_oid = g_oids[DVT_FAKE_CSUM_OID_VALID];
	rc           = dv_dump_csum(tctx->dvt_poh, &path, DAOS_EPOCH_MAX, csum_cb_return_rc,
				    &(int){-DER_INVAL});
	assert_rc_equal(-DER_INVAL, rc);
}

static int
dump_csum_recx_minor_head_cb(void *cb_args, struct daos_recx_ep_list *recx_rel,
			     daos_epoch_t sv_epoch, struct dcs_ci_list *cil)
{
	struct dt_csum_ctx    *csum_ctx = cb_args;
	struct dcs_iod_csums **ics;

	assert_non_null(csum_ctx);
	assert_int_equal(sv_epoch, 0);
	assert_csum_recx_consistent(recx_rel, cil);
	assert_int_equal(recx_rel->re_nr, 2);

	ics = csum_ctx->dct_minor_ics[DVT_FAKE_MINOR_ICS_IDX(DVT_FAKE_MINOR_OID_HEAD)];

	/* B=[0, S/2)@10.2 */
	assert_int_equal(recx_rel->re_items[0].re_recx.rx_idx, 0);
	assert_int_equal(recx_rel->re_items[0].re_recx.rx_nr, csum_ctx->dct_recx_size / 2);
	assert_int_equal(recx_rel->re_items[0].re_ep, DVT_FAKE_MAJOR_EPOCH);
	assert_true(daos_csummer_compare_csum_info(csum_ctx->dct_csummer, dcs_csum_info_get(cil, 0),
						   ics[1]->ic_data));

	/* A=[0, S)@10.1 */
	assert_int_equal(recx_rel->re_items[1].re_recx.rx_idx, 0);
	assert_int_equal(recx_rel->re_items[1].re_recx.rx_nr, csum_ctx->dct_recx_size);
	assert_int_equal(recx_rel->re_items[1].re_ep, DVT_FAKE_MAJOR_EPOCH);
	assert_true(daos_csummer_compare_csum_info(csum_ctx->dct_csummer, dcs_csum_info_get(cil, 1),
						   ics[0]->ic_data));

	return 0;
}

static int
dump_csum_recx_minor_middle_cb(void *cb_args, struct daos_recx_ep_list *recx_rel,
			       daos_epoch_t sv_epoch, struct dcs_ci_list *cil)
{
	struct dt_csum_ctx    *csum_ctx = cb_args;
	struct dcs_iod_csums **ics;
	uint64_t               chunk;

	assert_non_null(csum_ctx);
	assert_int_equal(sv_epoch, 0);
	assert_csum_recx_consistent(recx_rel, cil);
	assert_int_equal(recx_rel->re_nr, 3);

	chunk = csum_ctx->dct_chunk_size;
	ics   = csum_ctx->dct_minor_ics[DVT_FAKE_MINOR_ICS_IDX(DVT_FAKE_MINOR_OID_MIDDLE)];

	/* A=[0, 3C)@10.1, listed for its first visible piece [0, C) */
	assert_int_equal(recx_rel->re_items[0].re_recx.rx_idx, 0);
	assert_int_equal(recx_rel->re_items[0].re_recx.rx_nr, 3 * chunk);
	assert_int_equal(recx_rel->re_items[0].re_ep, DVT_FAKE_MAJOR_EPOCH);
	assert_true(daos_csummer_compare_csum_info(csum_ctx->dct_csummer, dcs_csum_info_get(cil, 0),
						   ics[0]->ic_data));

	/* B=[C, 2C)@10.2 */
	assert_int_equal(recx_rel->re_items[1].re_recx.rx_idx, chunk);
	assert_int_equal(recx_rel->re_items[1].re_recx.rx_nr, chunk);
	assert_int_equal(recx_rel->re_items[1].re_ep, DVT_FAKE_MAJOR_EPOCH);
	assert_true(daos_csummer_compare_csum_info(csum_ctx->dct_csummer, dcs_csum_info_get(cil, 1),
						   ics[1]->ic_data));

	/* A=[0, 3C)@10.1, listed for its second visible piece [2C, 3C) */
	assert_int_equal(recx_rel->re_items[2].re_recx.rx_idx, 0);
	assert_int_equal(recx_rel->re_items[2].re_recx.rx_nr, 3 * chunk);
	assert_int_equal(recx_rel->re_items[2].re_ep, DVT_FAKE_MAJOR_EPOCH);
	assert_true(daos_csummer_compare_csum_info(csum_ctx->dct_csummer, dcs_csum_info_get(cil, 2),
						   ics[0]->ic_data));

	return 0;
}

static int
dump_csum_recx_minor_chunk_cb(void *cb_args, struct daos_recx_ep_list *recx_rel,
			      daos_epoch_t sv_epoch, struct dcs_ci_list *cil)
{
	struct dt_csum_ctx    *csum_ctx = cb_args;
	struct dcs_iod_csums **ics;
	uint64_t               size;
	uint64_t               chunk;

	assert_non_null(csum_ctx);
	assert_int_equal(sv_epoch, 0);
	assert_csum_recx_consistent(recx_rel, cil);
	assert_int_equal(recx_rel->re_nr, 3);

	size  = csum_ctx->dct_recx_size;
	chunk = csum_ctx->dct_chunk_size;
	ics   = csum_ctx->dct_minor_ics[DVT_FAKE_MINOR_ICS_IDX(DVT_FAKE_MINOR_OID_CHUNK)];

	/* A=[0, S)@10.1, listed for its first visible piece [0, C/4) */
	assert_int_equal(recx_rel->re_items[0].re_recx.rx_idx, 0);
	assert_int_equal(recx_rel->re_items[0].re_recx.rx_nr, size);
	assert_int_equal(recx_rel->re_items[0].re_ep, DVT_FAKE_MAJOR_EPOCH);
	assert_true(daos_csummer_compare_csum_info(csum_ctx->dct_csummer, dcs_csum_info_get(cil, 0),
						   ics[0]->ic_data));

	/* B=[C/4, C/2)@10.2 */
	assert_int_equal(recx_rel->re_items[1].re_recx.rx_idx, chunk / 4);
	assert_int_equal(recx_rel->re_items[1].re_recx.rx_nr, chunk / 4);
	assert_int_equal(recx_rel->re_items[1].re_ep, DVT_FAKE_MAJOR_EPOCH);
	assert_true(daos_csummer_compare_csum_info(csum_ctx->dct_csummer, dcs_csum_info_get(cil, 1),
						   ics[1]->ic_data));

	/* A=[0, S)@10.1, listed for its second visible piece [C/2, S) */
	assert_int_equal(recx_rel->re_items[2].re_recx.rx_idx, 0);
	assert_int_equal(recx_rel->re_items[2].re_recx.rx_nr, size);
	assert_int_equal(recx_rel->re_items[2].re_ep, DVT_FAKE_MAJOR_EPOCH);
	assert_true(daos_csummer_compare_csum_info(csum_ctx->dct_csummer, dcs_csum_info_get(cil, 2),
						   ics[0]->ic_data));

	return 0;
}

static int
dump_csum_recx_minor_hidden_cb(void *cb_args, struct daos_recx_ep_list *recx_rel,
			       daos_epoch_t sv_epoch, struct dcs_ci_list *cil)
{
	struct dt_csum_ctx    *csum_ctx = cb_args;
	struct dcs_iod_csums **ics;

	assert_non_null(csum_ctx);
	assert_int_equal(sv_epoch, 0);
	assert_csum_recx_consistent(recx_rel, cil);
	assert_int_equal(recx_rel->re_nr, 1);

	ics = csum_ctx->dct_minor_ics[DVT_FAKE_MINOR_ICS_IDX(DVT_FAKE_MINOR_OID_HIDDEN)];

	/* A=[0, S)@10.2, the second write */
	assert_int_equal(recx_rel->re_items[0].re_recx.rx_idx, 0);
	assert_int_equal(recx_rel->re_items[0].re_recx.rx_nr, csum_ctx->dct_recx_size);
	assert_int_equal(recx_rel->re_items[0].re_ep, DVT_FAKE_MAJOR_EPOCH);
	assert_true(daos_csummer_compare_csum_info(csum_ctx->dct_csummer, dcs_csum_info_get(cil, 0),
						   ics[1]->ic_data));

	return 0;
}

static void
dump_csum_recx_minor_tests(void **state)
{
	struct dt_vos_pool_ctx *tctx     = *state;
	struct dt_csum_ctx     *csum_ctx = tctx->dvt_extra;
	const uint64_t          chunk    = csum_ctx->dct_chunk_size;
	struct dv_tree_path     path     = {0};
	int                     rc;

	uuid_copy(path.vtp_cont, csum_ctx->dct_cont_uuid);
	path.vtp_dkey        = g_dkeys[0];
	path.vtp_akey        = g_akeys[DVT_FAKE_CSUM_AKEY_RECX]; /* array value type */
	path.vtp_is_recx     = true;
	path.vtp_recx.rx_idx = 0;
	path.vtp_recx.rx_nr  = 3 * chunk;

	/* HEAD: A=[0, S)@10.1, B=[0, S/2)@10.2 -> {B, A}: A is listed whole, half of it hidden */
	path.vtp_oid = g_oids[DVT_FAKE_MINOR_OID_HEAD];
	rc = dv_dump_csum(tctx->dvt_poh, &path, DAOS_EPOCH_MAX, dump_csum_recx_minor_head_cb,
			  csum_ctx);
	assert_success(rc);

	/* MIDDLE: A=[0, 3C)@10.1, B=[C, 2C)@10.2 -> {A, B, A}: A once per visible piece */
	path.vtp_oid = g_oids[DVT_FAKE_MINOR_OID_MIDDLE];
	rc = dv_dump_csum(tctx->dvt_poh, &path, DAOS_EPOCH_MAX, dump_csum_recx_minor_middle_cb,
			  csum_ctx);
	assert_success(rc);

	/* CHUNK: A=[0, S)@10.1, B=[C/4, C/2)@10.2 -> {A, B, A} */
	path.vtp_oid = g_oids[DVT_FAKE_MINOR_OID_CHUNK];
	rc = dv_dump_csum(tctx->dvt_poh, &path, DAOS_EPOCH_MAX, dump_csum_recx_minor_chunk_cb,
			  csum_ctx);
	assert_success(rc);

	/* HIDDEN: B=[0, S/2)@10.1, A=[0, S)@10.2 -> {A}: B is entirely hidden by A */
	path.vtp_oid = g_oids[DVT_FAKE_MINOR_OID_HIDDEN];
	rc = dv_dump_csum(tctx->dvt_poh, &path, DAOS_EPOCH_MAX, dump_csum_recx_minor_hidden_cb,
			  csum_ctx);
	assert_success(rc);
}

/* Callback that returns *(int *)cb_args, or 0 if cb_args is NULL. */
static int
check_cb_return_rc(void *cb_args, struct daos_recx_ep_list *recx_rel, daos_epoch_t sv_epoch,
		   struct dcs_ci_list *cil, struct dcs_csum_info **got_csums)
{
	return (cb_args != NULL) ? (*(int *)cb_args) : (0);
}

static void
check_csum_error_tests(void **state)
{
	struct dt_vos_pool_ctx *tctx     = *state;
	struct dt_csum_ctx     *csum_ctx = tctx->dvt_extra;
	struct dv_tree_path     path     = {0};
	int                     rc;

	uuid_copy(path.vtp_cont, csum_ctx->dct_cont_uuid);
	path.vtp_dkey    = g_dkeys[0];
	path.vtp_akey    = g_akeys[DVT_FAKE_CSUM_AKEY_SV]; /* single value type */
	path.vtp_is_recx = false;

	/* invalid poh: error comes from vos_cont_open */
	rc = dv_check_csum(DAOS_HDL_INVAL, &path, DAOS_EPOCH_MAX, check_cb_return_rc, NULL);
	assert_rc_equal(-DER_INVAL, rc);
}

/*
 * g_oids[DVT_FAKE_CSUM_OID_NONE]: SV@1 without checksum info.
 * fetching at DAOS_EPOCH_MAX
 * result: SV@1 without checksum info, nothing to check (got_csums NULL).
 */
static int
check_csum_sv_cb_001(void *cb_args, struct daos_recx_ep_list *recx_rel, daos_epoch_t sv_epoch,
		     struct dcs_ci_list *cil, struct dcs_csum_info **got_csums)
{
	assert_null(cb_args);
	assert_null(recx_rel);
	assert_int_equal(sv_epoch, 1);
	assert_non_null(cil);
	assert_int_equal(cil->dcl_csum_infos_nr, 0);
	assert_null(got_csums);

	return 0;
}

/*
 * g_oids[DVT_FAKE_CSUM_OID_VALID]: A SV@1, B SV@2 with checksum infos.
 * fetching at 1
 * result: A SV@1 with checksum info, checksum matches (got_csums[0] NULL).
 */
static int
check_csum_sv_cb_002(void *cb_args, struct daos_recx_ep_list *recx_rel, daos_epoch_t sv_epoch,
		     struct dcs_ci_list *cil, struct dcs_csum_info **got_csums)
{
	assert_non_null(cb_args);
	assert_null(recx_rel);
	assert_int_equal(sv_epoch, 1);
	assert_non_null(cil);
	assert_int_equal(cil->dcl_csum_infos_nr, 1);
	assert_non_null(got_csums);
	assert_null(got_csums[0]);

	return 0;
}

/*
 * g_oids[DVT_FAKE_CSUM_OID_VALID]: A SV@1, B SV@2 with checksum infos.
 * fetching at DAOS_EPOCH_MAX
 * result: B SV@2 with checksum info, checksum matches (got_csums[0] NULL).
 */
static int
check_csum_sv_cb_003(void *cb_args, struct daos_recx_ep_list *recx_rel, daos_epoch_t sv_epoch,
		     struct dcs_ci_list *cil, struct dcs_csum_info **got_csums)
{
	assert_non_null(cb_args);
	assert_null(recx_rel);
	assert_int_equal(sv_epoch, 2);
	assert_non_null(cil);
	assert_int_equal(cil->dcl_csum_infos_nr, 1);
	assert_non_null(got_csums);
	assert_null(got_csums[0]);

	return 0;
}

/*
 * g_oids[DVT_FAKE_CSUM_OID_BAD]: SV@1 with a corrupted checksum info.
 * fetching at DAOS_EPOCH_MAX
 * result: SV@1 with checksum info, mismatch reported in got_csums[0].
 */
static int
check_csum_sv_cb_004(void *cb_args, struct daos_recx_ep_list *recx_rel, daos_epoch_t sv_epoch,
		     struct dcs_ci_list *cil, struct dcs_csum_info **got_csums)
{
	struct dcs_csum_info *stored_ci;
	struct dcs_csum_info *got_ci;
	uint8_t               expect_byte0;

	assert_non_null(cb_args);
	assert_null(recx_rel);
	assert_int_equal(sv_epoch, 1);
	assert_non_null(cil);
	assert_int_equal(cil->dcl_csum_infos_nr, 1);

	assert_non_null(got_csums);
	assert_non_null(got_csums[0]);
	stored_ci    = dcs_csum_info_get(cil, 0);
	got_ci       = got_csums[0];
	expect_byte0 = ci_idx2csum(stored_ci, 0)[0] ^ 0xff;
	assert_int_equal(got_ci->cs_len, stored_ci->cs_len);
	assert_int_equal(got_ci->cs_nr, stored_ci->cs_nr);
	assert_int_equal(ci_idx2csum(got_ci, 0)[0], expect_byte0);
	assert_memory_equal(ci_idx2csum(got_ci, 0) + 1, ci_idx2csum(stored_ci, 0) + 1,
			    stored_ci->cs_len - 1);

	return 0;
}

static void
check_csum_sv_tests(void **state)
{
	struct dt_vos_pool_ctx *tctx     = *state;
	struct dt_csum_ctx     *csum_ctx = tctx->dvt_extra;
	struct dv_tree_path     path     = {0};
	int                     rc;

	uuid_copy(path.vtp_cont, csum_ctx->dct_cont_uuid);
	path.vtp_dkey    = g_dkeys[0];
	path.vtp_akey    = g_akeys[DVT_FAKE_CSUM_AKEY_SV]; /* single value type */
	path.vtp_is_recx = false;

	/* no csum info: nothing to verify, success */
	path.vtp_oid = g_oids[DVT_FAKE_CSUM_OID_NONE];
	rc = dv_check_csum(tctx->dvt_poh, &path, DAOS_EPOCH_MAX, check_csum_sv_cb_001, NULL);
	assert_success(rc);

	/* valid, matching csum info: epoch 1 returns the epoch-1 checksum */
	path.vtp_oid = g_oids[DVT_FAKE_CSUM_OID_VALID];
	rc           = dv_check_csum(tctx->dvt_poh, &path, 1, check_csum_sv_cb_002, csum_ctx);
	assert_success(rc);

	/* valid, matching csum info: DAOS_EPOCH_MAX returns the latest (epoch-2) checksum */
	path.vtp_oid = g_oids[DVT_FAKE_CSUM_OID_VALID];
	rc = dv_check_csum(tctx->dvt_poh, &path, DAOS_EPOCH_MAX, check_csum_sv_cb_003, csum_ctx);
	assert_success(rc);

	/* deliberately corrupted csum info: -DER_CSUM */
	path.vtp_oid = g_oids[DVT_FAKE_CSUM_OID_BAD];
	rc = dv_check_csum(tctx->dvt_poh, &path, DAOS_EPOCH_MAX, check_csum_sv_cb_004, csum_ctx);
	assert_rc_equal(-DER_CSUM, rc);

	/* with csum info, without callback */
	path.vtp_oid = g_oids[DVT_FAKE_CSUM_OID_VALID];
	rc           = dv_check_csum(tctx->dvt_poh, &path, DAOS_EPOCH_MAX, NULL, NULL);
	assert_success(rc);

	/* callback failure is propagated */
	path.vtp_oid = g_oids[DVT_FAKE_CSUM_OID_VALID];
	rc           = dv_check_csum(tctx->dvt_poh, &path, DAOS_EPOCH_MAX, check_cb_return_rc,
				     &(int){-DER_INVAL});
	assert_rc_equal(-DER_INVAL, rc);

	/* callback failure takes precedence over the -DER_CSUM of a reported mismatch */
	path.vtp_oid = g_oids[DVT_FAKE_CSUM_OID_BAD];
	rc           = dv_check_csum(tctx->dvt_poh, &path, DAOS_EPOCH_MAX, check_cb_return_rc,
				     &(int){-DER_INVAL});
	assert_rc_equal(-DER_INVAL, rc);
}

/*
 * g_oids[DVT_FAKE_CSUM_OID_NONE]: A [0, S)@1, B [S/2, 3S/2)@2 without checksum.
 * fetching at recx [0, S)@DAOS_EPOCH_MAX
 * result: A [0, S)@1, B [S/2, 3S/2)@2 without checksum infos, nothing to check (got_csums NULL).
 */
static int
check_csum_recx_cb_001(void *cb_args, struct daos_recx_ep_list *recx_rel, daos_epoch_t sv_epoch,
		       struct dcs_ci_list *cil, struct dcs_csum_info **got_csums)
{
	assert_null(cb_args);
	assert_non_null(recx_rel);
	assert_int_equal(sv_epoch, 0);
	assert_non_null(cil);
	assert_int_equal(cil->dcl_csum_infos_nr, 0);
	assert_null(got_csums);

	return 0;
}

/*
 * g_oids[DVT_FAKE_CSUM_OID_VALID]: A [0, S)@1, B [S/2, 3S/2)@2 with checksum infos.
 * fetching at recx [0, S)@DAOS_EPOCH_MAX
 * result: A [0, S)@1, B [S/2, 3S/2)@2 with checksum infos, all matching (got_csums[*] NULL).
 */
static int
check_csum_recx_cb_002(void *cb_args, struct daos_recx_ep_list *recx_rel, daos_epoch_t sv_epoch,
		       struct dcs_ci_list *cil, struct dcs_csum_info **got_csums)
{
	assert_non_null(cb_args);
	assert_non_null(recx_rel);
	assert_int_equal(sv_epoch, 0);
	assert_non_null(cil);
	assert_int_equal(cil->dcl_csum_infos_nr, DVT_FAKE_RECX_COUNT);
	assert_csum_recx_consistent(recx_rel, cil);
	assert_non_null(got_csums);
	assert_null(got_csums[0]);
	assert_null(got_csums[1]);

	return 0;
}

/*
 * Check that only the chunk at index \a bad_chunk is flipped.
 */
#define assert_recx_csum_chunk_flipped(stored_ci, got_ci, bad_chunk)                               \
	do {                                                                                       \
		struct dcs_csum_info *_stored_ci = (stored_ci);                                    \
		struct dcs_csum_info *_got_ci    = (got_ci);                                       \
		uint32_t              _bad_chunk = (bad_chunk);                                    \
		uint32_t              _chunk;                                                      \
		assert_non_null(_got_ci);                                                          \
		assert_int_equal(_got_ci->cs_len, _stored_ci->cs_len);                             \
		assert_int_equal(_got_ci->cs_nr, _stored_ci->cs_nr);                               \
		for (_chunk = 0; _chunk < _stored_ci->cs_nr; _chunk++) {                           \
			uint8_t *_stored = ci_idx2csum(_stored_ci, _chunk);                        \
			uint8_t *_got    = ci_idx2csum(_got_ci, _chunk);                           \
			if (_chunk != _bad_chunk) {                                                \
				assert_memory_equal(_got, _stored, _stored_ci->cs_len);            \
				continue;                                                          \
			}                                                                          \
			assert_int_equal(_got[0], (uint8_t)(_stored[0] ^ 0xff));                   \
			assert_memory_equal(_got + 1, _stored + 1, _stored_ci->cs_len - 1);        \
		}                                                                                  \
	} while (0)

/*
 * g_oids[DVT_FAKE_CSUM_OID_BAD]: A [0, S)@1, B [S/2, 3S/2)@2 with B's checksum info corrupted
 * (DVT_FAKE_RECX_BAD_IDX).
 * fetching at recx [0, S)@DAOS_EPOCH_MAX
 * result: A [0, S)@1, B [S/2, 3S/2)@2 with checksum infos, B's mismatch reported in
 * got_csums[DVT_FAKE_RECX_BAD_IDX].
 */
static int
check_csum_recx_cb_003(void *cb_args, struct daos_recx_ep_list *recx_rel, daos_epoch_t sv_epoch,
		       struct dcs_ci_list *cil, struct dcs_csum_info **got_csums)
{
	struct dcs_csum_info *stored_ci;
	struct dcs_csum_info *got_ci;
	int                   i;

	assert_non_null(cb_args);
	assert_non_null(recx_rel);
	assert_int_equal(sv_epoch, 0);
	assert_non_null(cil);
	assert_int_equal(cil->dcl_csum_infos_nr, DVT_FAKE_RECX_COUNT);
	assert_csum_recx_consistent(recx_rel, cil);
	assert_non_null(got_csums);

	for (i = 0; i < DVT_FAKE_RECX_COUNT; i++) {
		if (i == DVT_FAKE_RECX_BAD_IDX)
			continue;
		assert_null(got_csums[i]);
	}

	assert_non_null(got_csums[DVT_FAKE_RECX_BAD_IDX]);
	stored_ci = dcs_csum_info_get(cil, DVT_FAKE_RECX_BAD_IDX);
	got_ci    = got_csums[DVT_FAKE_RECX_BAD_IDX];
	assert_recx_csum_chunk_flipped(stored_ci, got_ci, 0);

	return 0;
}

/*
 * g_oids[DVT_FAKE_PART_OID_VALID]: A [0, S)@1, B [0, S/2)@2 with valid checksum infos.
 * fetching at recx [0, S)@DAOS_EPOCH_MAX
 * result: B [0, S/2)@2, A [0, S)@1 with checksum infos, all matching (got_csums[*] NULL).
 */
static int
check_csum_recx_cb_004(void *cb_args, struct daos_recx_ep_list *recx_rel, daos_epoch_t sv_epoch,
		       struct dcs_ci_list *cil, struct dcs_csum_info **got_csums)
{
	assert_non_null(cb_args);
	assert_int_equal(sv_epoch, 0);
	assert_partial_recx_layout(cb_args, recx_rel, cil);
	assert_non_null(got_csums);
	assert_null(got_csums[0]);
	assert_null(got_csums[1]);

	return 0;
}

/*
 * g_oids[DVT_FAKE_PART_OID_BAD_VISIBLE]: A [0, S)@1, B [0, S/2)@2, A's chunk [S/2, S) corrupted.
 * fetching at recx [0, S)@DAOS_EPOCH_MAX
 * result: B [0, S/2)@2, A [0, S)@1 with checksum infos, A's mismatch reported in got_csums[1].
 */
static int
check_csum_recx_cb_005(void *cb_args, struct daos_recx_ep_list *recx_rel, daos_epoch_t sv_epoch,
		       struct dcs_ci_list *cil, struct dcs_csum_info **got_csums)
{
	assert_non_null(cb_args);
	assert_int_equal(sv_epoch, 0);
	assert_partial_recx_layout(cb_args, recx_rel, cil);
	assert_non_null(got_csums);
	assert_null(got_csums[0]);
	assert_recx_csum_chunk_flipped(dcs_csum_info_get(cil, 1), got_csums[1], 1);

	return 0;
}

/*
 * g_oids[DVT_FAKE_PART_OID_BAD_HIDDEN]: A [0, S)@1, B [0, S/2)@2, A's chunk [0, S/2) corrupted.
 * fetching at recx [0, S)@DAOS_EPOCH_MAX
 * result: B [0, S/2)@2, A [0, S)@1 with checksum infos, A's mismatch reported in got_csums[1].
 */
static int
check_csum_recx_cb_006(void *cb_args, struct daos_recx_ep_list *recx_rel, daos_epoch_t sv_epoch,
		       struct dcs_ci_list *cil, struct dcs_csum_info **got_csums)
{
	assert_non_null(cb_args);
	assert_int_equal(sv_epoch, 0);
	assert_partial_recx_layout(cb_args, recx_rel, cil);
	assert_non_null(got_csums);
	assert_null(got_csums[0]);
	assert_recx_csum_chunk_flipped(dcs_csum_info_get(cil, 1), got_csums[1], 0);

	return 0;
}

/*
 * g_oids[DVT_FAKE_PART_OID_BAD_HIDDEN]: A [0, S)@1, B [0, S/2)@2, A's chunk [0, S/2) corrupted.
 * fetching at recx [0, S)@1
 * result: A [0, S)@1 with checksum info, A's mismatch reported in got_csums[0].
 */
static int
check_csum_recx_cb_007(void *cb_args, struct daos_recx_ep_list *recx_rel, daos_epoch_t sv_epoch,
		       struct dcs_ci_list *cil, struct dcs_csum_info **got_csums)
{
	struct dt_csum_ctx *csum_ctx = cb_args;

	assert_non_null(cb_args);
	assert_int_equal(sv_epoch, 0);
	assert_non_null(recx_rel);
	assert_int_equal(recx_rel->re_nr, 1);
	assert_int_equal(recx_rel->re_items[0].re_recx.rx_idx, 0);
	assert_int_equal(recx_rel->re_items[0].re_recx.rx_nr, csum_ctx->dct_recx_size);
	assert_int_equal(recx_rel->re_items[0].re_ep, 1);
	assert_non_null(cil);
	assert_int_equal(cil->dcl_csum_infos_nr, 1);
	assert_csum_recx_consistent(recx_rel, cil);
	assert_int_equal(dcs_csum_info_get(cil, 0)->cs_nr, 2);
	assert_non_null(got_csums);
	assert_recx_csum_chunk_flipped(dcs_csum_info_get(cil, 0), got_csums[0], 0);

	return 0;
}

/*
 * g_oids[DVT_FAKE_CSUM_OID_VALID]: A [0, S)@1, B [S/2, 3S/2)@2 with checksum infos.
 * fetching at recx [S/2, S)@1
 * result: A [0, S)@1 with checksum info, checksum matches (got_csums[0] NULL).
 */
static int
check_csum_recx_cb_008(void *cb_args, struct daos_recx_ep_list *recx_rel, daos_epoch_t sv_epoch,
		       struct dcs_ci_list *cil, struct dcs_csum_info **got_csums)
{
	struct dt_csum_ctx *csum_ctx = cb_args;

	assert_non_null(cb_args);
	assert_int_equal(sv_epoch, 0);
	assert_csum_recx_consistent(recx_rel, cil);
	assert_int_equal(recx_rel->re_nr, 1);
	assert_int_equal(recx_rel->re_items[0].re_recx.rx_idx, 0);
	assert_int_equal(recx_rel->re_items[0].re_recx.rx_nr, csum_ctx->dct_recx_size);
	assert_int_equal(recx_rel->re_items[0].re_ep, 1);
	assert_int_equal(dcs_csum_info_get(cil, 0)->cs_nr, 2);
	assert_non_null(got_csums);
	assert_null(got_csums[0]);

	return 0;
}

/*
 * g_oids[DVT_FAKE_CSUM_OID_VALID]: A [0, S)@1, B [S/2, 3S/2)@2 with checksum infos.
 * fetching at recx [2S, 3S)@DAOS_EPOCH_MAX (no extent stored there)
 * result: no recx list (NULL), no checksum info, nothing to check (got_csums NULL).
 */
static int
check_csum_recx_cb_009(void *cb_args, struct daos_recx_ep_list *recx_rel, daos_epoch_t sv_epoch,
		       struct dcs_ci_list *cil, struct dcs_csum_info **got_csums)
{
	assert_null(cb_args);
	assert_null(recx_rel);
	assert_int_equal(sv_epoch, 0);
	assert_non_null(cil);
	assert_int_equal(cil->dcl_csum_infos_nr, 0);
	assert_null(got_csums);

	return 0;
}

static void
check_csum_recx_tests(void **state)
{
	struct dt_vos_pool_ctx *tctx     = *state;
	struct dt_csum_ctx     *csum_ctx = tctx->dvt_extra;
	struct dv_tree_path     path     = {0};
	int                     rc;

	uuid_copy(path.vtp_cont, csum_ctx->dct_cont_uuid);
	path.vtp_dkey        = g_dkeys[0];
	path.vtp_akey        = g_akeys[DVT_FAKE_CSUM_AKEY_RECX]; /* array value type */
	path.vtp_is_recx     = true;
	path.vtp_recx.rx_idx = 0;
	path.vtp_recx.rx_nr  = csum_ctx->dct_recx_size;

	/* no csum info */
	path.vtp_oid = g_oids[DVT_FAKE_CSUM_OID_NONE];
	rc = dv_check_csum(tctx->dvt_poh, &path, DAOS_EPOCH_MAX, check_csum_recx_cb_001, NULL);
	assert_success(rc);

	/* valid, matching csum info */
	path.vtp_oid = g_oids[DVT_FAKE_CSUM_OID_VALID];
	rc = dv_check_csum(tctx->dvt_poh, &path, DAOS_EPOCH_MAX, check_csum_recx_cb_002, csum_ctx);
	assert_success(rc);

	/* deliberately corrupted csum info: -DER_CSUM */
	path.vtp_oid = g_oids[DVT_FAKE_CSUM_OID_BAD];
	rc = dv_check_csum(tctx->dvt_poh, &path, DAOS_EPOCH_MAX, check_csum_recx_cb_003, csum_ctx);
	assert_rc_equal(-DER_CSUM, rc);

	/* partially overwritten extent, whole checksum info reported: valid */
	path.vtp_oid = g_oids[DVT_FAKE_PART_OID_VALID];
	rc = dv_check_csum(tctx->dvt_poh, &path, DAOS_EPOCH_MAX, check_csum_recx_cb_004, csum_ctx);
	assert_success(rc);

	/* partially overwritten extent, corrupted visible chunk: -DER_CSUM */
	path.vtp_oid = g_oids[DVT_FAKE_PART_OID_BAD_VISIBLE];
	rc = dv_check_csum(tctx->dvt_poh, &path, DAOS_EPOCH_MAX, check_csum_recx_cb_005, csum_ctx);
	assert_rc_equal(-DER_CSUM, rc);

	/* partially overwritten extent, corrupted hidden chunk: -DER_CSUM at DAOS_EPOCH_MAX ... */
	path.vtp_oid = g_oids[DVT_FAKE_PART_OID_BAD_HIDDEN];
	rc = dv_check_csum(tctx->dvt_poh, &path, DAOS_EPOCH_MAX, check_csum_recx_cb_006, csum_ctx);
	assert_rc_equal(-DER_CSUM, rc);

	/* ... and at epoch 1, where the extent is fully visible */
	rc = dv_check_csum(tctx->dvt_poh, &path, 1, check_csum_recx_cb_007, csum_ctx);
	assert_rc_equal(-DER_CSUM, rc);

	/* range starting inside an extent: its whole extent is verified, no mismatch */
	path.vtp_oid         = g_oids[DVT_FAKE_CSUM_OID_VALID];
	path.vtp_recx.rx_idx = csum_ctx->dct_recx_size / 2;
	path.vtp_recx.rx_nr  = csum_ctx->dct_recx_size / 2;
	rc = dv_check_csum(tctx->dvt_poh, &path, 1, check_csum_recx_cb_008, csum_ctx);
	assert_success(rc);

	/* range without any stored extent: VOS reports no recx list at all (NULL), nothing to
	 * check */
	path.vtp_recx.rx_idx = 2 * csum_ctx->dct_recx_size;
	path.vtp_recx.rx_nr  = csum_ctx->dct_recx_size;
	rc = dv_check_csum(tctx->dvt_poh, &path, DAOS_EPOCH_MAX, check_csum_recx_cb_009, NULL);
	assert_success(rc);
	path.vtp_recx.rx_idx = 0;
	path.vtp_recx.rx_nr  = csum_ctx->dct_recx_size;

	/* with csum info, without callback */
	path.vtp_oid = g_oids[DVT_FAKE_CSUM_OID_VALID];
	rc           = dv_check_csum(tctx->dvt_poh, &path, DAOS_EPOCH_MAX, NULL, NULL);
	assert_success(rc);

	/* callback failure is propagated */
	path.vtp_oid = g_oids[DVT_FAKE_CSUM_OID_VALID];
	rc           = dv_check_csum(tctx->dvt_poh, &path, DAOS_EPOCH_MAX, check_cb_return_rc,
				     &(int){-DER_INVAL});
	assert_rc_equal(-DER_INVAL, rc);

	/* callback failure takes precedence over the -DER_CSUM of a reported mismatch */
	path.vtp_oid = g_oids[DVT_FAKE_CSUM_OID_BAD];
	rc           = dv_check_csum(tctx->dvt_poh, &path, DAOS_EPOCH_MAX, check_cb_return_rc,
				     &(int){-DER_INVAL});
	assert_rc_equal(-DER_INVAL, rc);
}

/*
 * Check that item, an entry of the recx list, is the extent [idx, idx + nr) written at
 * DVT_FAKE_MAJOR_EPOCH.
 * TODO DAOS-20080: Also check the minor epoch of the entry once the callback receives it.
 */
#define assert_minor_recx(item, idx, nr)                                                           \
	do {                                                                                       \
		assert_int_equal((item).re_recx.rx_idx, (idx));                                    \
		assert_int_equal((item).re_recx.rx_nr, (nr));                                      \
		assert_int_equal((item).re_ep, DVT_FAKE_MAJOR_EPOCH);                              \
	} while (0)

/*
 * g_oids[DVT_FAKE_MINOR_OID_HEAD]: A [0, S)@10.1, B [0, S/2)@10.2 with valid checksum infos.
 * fetching at recx [0, 3C)@DAOS_EPOCH_MAX
 * result: B [0, S/2), A [0, S) with checksum infos, all matching (got_csums[*] NULL).
 */
static int
check_csum_recx_minor_cb_001(void *cb_args, struct daos_recx_ep_list *recx_rel,
			     daos_epoch_t sv_epoch, struct dcs_ci_list *cil,
			     struct dcs_csum_info **got_csums)
{
	struct dt_csum_ctx *csum_ctx = cb_args;

	assert_non_null(csum_ctx);
	assert_int_equal(sv_epoch, 0);
	assert_csum_recx_consistent(recx_rel, cil);
	assert_int_equal(recx_rel->re_nr, 2);
	assert_non_null(got_csums);

	assert_minor_recx(recx_rel->re_items[0], 0, csum_ctx->dct_recx_size / 2);
	assert_null(got_csums[0]);
	assert_minor_recx(recx_rel->re_items[1], 0, csum_ctx->dct_recx_size);
	assert_null(got_csums[1]);

	return 0;
}

/*
 * g_oids[DVT_FAKE_MINOR_OID_MIDDLE]: A [0, 3C)@10.1, B [C, 2C)@10.2 with valid checksum infos.
 * fetching at recx [0, 3C)@DAOS_EPOCH_MAX
 * result: A [0, 3C), B [C, 2C), A [0, 3C) with checksum infos, all matching (got_csums[*] NULL).
 */
static int
check_csum_recx_minor_cb_002(void *cb_args, struct daos_recx_ep_list *recx_rel,
			     daos_epoch_t sv_epoch, struct dcs_ci_list *cil,
			     struct dcs_csum_info **got_csums)
{
	struct dt_csum_ctx *csum_ctx = cb_args;
	uint64_t            chunk;

	assert_non_null(csum_ctx);
	assert_int_equal(sv_epoch, 0);
	assert_csum_recx_consistent(recx_rel, cil);
	assert_int_equal(recx_rel->re_nr, 3);
	assert_non_null(got_csums);

	chunk = csum_ctx->dct_chunk_size;
	assert_minor_recx(recx_rel->re_items[0], 0, 3 * chunk);
	assert_null(got_csums[0]);
	assert_minor_recx(recx_rel->re_items[1], chunk, chunk);
	assert_null(got_csums[1]);
	assert_minor_recx(recx_rel->re_items[2], 0, 3 * chunk);
	assert_null(got_csums[2]);

	return 0;
}

/*
 * g_oids[DVT_FAKE_MINOR_OID_CHUNK]: A [0, S)@10.1, B [C/4, C/2)@10.2 with valid checksum infos.
 * fetching at recx [0, 3C)@DAOS_EPOCH_MAX
 * result: A [0, S), B [C/4, C/2), A [0, S) with checksum infos, all matching (got_csums[*] NULL).
 */
static int
check_csum_recx_minor_cb_003(void *cb_args, struct daos_recx_ep_list *recx_rel,
			     daos_epoch_t sv_epoch, struct dcs_ci_list *cil,
			     struct dcs_csum_info **got_csums)
{
	struct dt_csum_ctx *csum_ctx = cb_args;
	uint64_t            size;
	uint64_t            chunk;

	assert_non_null(csum_ctx);
	assert_int_equal(sv_epoch, 0);
	assert_csum_recx_consistent(recx_rel, cil);
	assert_int_equal(recx_rel->re_nr, 3);
	assert_non_null(got_csums);

	size  = csum_ctx->dct_recx_size;
	chunk = csum_ctx->dct_chunk_size;
	assert_minor_recx(recx_rel->re_items[0], 0, size);
	assert_null(got_csums[0]);
	assert_minor_recx(recx_rel->re_items[1], chunk / 4, chunk / 4);
	assert_null(got_csums[1]);
	assert_minor_recx(recx_rel->re_items[2], 0, size);
	assert_null(got_csums[2]);

	return 0;
}

/*
 * g_oids[DVT_FAKE_MINOR_OID_HEAD]: A [0, S)@10.1, B [0, S/2)@10.2 with valid checksum infos.
 * fetching at recx [C, 2C)@DAOS_EPOCH_MAX (B is not in the range)
 * result: A [0, S) with checksum info, verified with its whole extent (got_csums[0] NULL).
 */
static int
check_csum_recx_minor_cb_004(void *cb_args, struct daos_recx_ep_list *recx_rel,
			     daos_epoch_t sv_epoch, struct dcs_ci_list *cil,
			     struct dcs_csum_info **got_csums)
{
	struct dt_csum_ctx *csum_ctx = cb_args;

	assert_non_null(csum_ctx);
	assert_int_equal(sv_epoch, 0);
	assert_csum_recx_consistent(recx_rel, cil);
	assert_int_equal(recx_rel->re_nr, 1);
	assert_non_null(got_csums);

	assert_minor_recx(recx_rel->re_items[0], 0, csum_ctx->dct_recx_size);
	assert_null(got_csums[0]);

	return 0;
}

/*
 * g_oids[DVT_FAKE_MINOR_OID_BAD], akey HEAD_A: A [0, S)@10.1, B [0, S/2)@10.2, A's chunk [0, S/2)
 * corrupted, hidden by B.
 * fetching at recx [0, 3C)@DAOS_EPOCH_MAX
 * result: B [0, S/2), A [0, S) with checksum infos, A's mismatch reported in got_csums[1].
 */
static int
check_csum_recx_minor_cb_005(void *cb_args, struct daos_recx_ep_list *recx_rel,
			     daos_epoch_t sv_epoch, struct dcs_ci_list *cil,
			     struct dcs_csum_info **got_csums)
{
	struct dt_csum_ctx *csum_ctx = cb_args;

	assert_non_null(csum_ctx);
	assert_int_equal(sv_epoch, 0);
	assert_csum_recx_consistent(recx_rel, cil);
	assert_int_equal(recx_rel->re_nr, 2);
	assert_non_null(got_csums);

	assert_minor_recx(recx_rel->re_items[0], 0, csum_ctx->dct_recx_size / 2);
	assert_null(got_csums[0]);
	assert_minor_recx(recx_rel->re_items[1], 0, csum_ctx->dct_recx_size);
	assert_recx_csum_chunk_flipped(dcs_csum_info_get(cil, 1), got_csums[1], 0);

	return 0;
}

/*
 * g_oids[DVT_FAKE_MINOR_OID_BAD], akey HEAD_B: A [0, S)@10.1, B [0, S/2)@10.2, B's chunk [0, S/2)
 * corrupted.
 * fetching at recx [0, 3C)@DAOS_EPOCH_MAX
 * result: B [0, S/2), A [0, S) with checksum infos, B's mismatch reported in got_csums[0].
 */
static int
check_csum_recx_minor_cb_006(void *cb_args, struct daos_recx_ep_list *recx_rel,
			     daos_epoch_t sv_epoch, struct dcs_ci_list *cil,
			     struct dcs_csum_info **got_csums)
{
	struct dt_csum_ctx *csum_ctx = cb_args;

	assert_non_null(csum_ctx);
	assert_int_equal(sv_epoch, 0);
	assert_csum_recx_consistent(recx_rel, cil);
	assert_int_equal(recx_rel->re_nr, 2);
	assert_non_null(got_csums);

	assert_minor_recx(recx_rel->re_items[0], 0, csum_ctx->dct_recx_size / 2);
	assert_recx_csum_chunk_flipped(dcs_csum_info_get(cil, 0), got_csums[0], 0);
	assert_minor_recx(recx_rel->re_items[1], 0, csum_ctx->dct_recx_size);
	assert_null(got_csums[1]);

	return 0;
}

/*
 * g_oids[DVT_FAKE_MINOR_OID_BAD], akey CHUNK_A: A [0, S)@10.1, B [C/4, C/2)@10.2, A's chunk
 * [0, C) corrupted, partly hidden by B.
 * fetching at recx [0, 3C)@DAOS_EPOCH_MAX
 * result: A [0, S), B [C/4, C/2), A [0, S) with checksum infos, A's mismatch reported in
 * got_csums[0] and got_csums[2].
 */
static int
check_csum_recx_minor_cb_007(void *cb_args, struct daos_recx_ep_list *recx_rel,
			     daos_epoch_t sv_epoch, struct dcs_ci_list *cil,
			     struct dcs_csum_info **got_csums)
{
	struct dt_csum_ctx *csum_ctx = cb_args;
	uint64_t            size;
	uint64_t            chunk;

	assert_non_null(csum_ctx);
	assert_int_equal(sv_epoch, 0);
	assert_csum_recx_consistent(recx_rel, cil);
	assert_int_equal(recx_rel->re_nr, 3);
	assert_non_null(got_csums);

	size  = csum_ctx->dct_recx_size;
	chunk = csum_ctx->dct_chunk_size;
	assert_minor_recx(recx_rel->re_items[0], 0, size);
	assert_recx_csum_chunk_flipped(dcs_csum_info_get(cil, 0), got_csums[0], 0);
	assert_minor_recx(recx_rel->re_items[1], chunk / 4, chunk / 4);
	assert_null(got_csums[1]);
	assert_minor_recx(recx_rel->re_items[2], 0, size);
	assert_recx_csum_chunk_flipped(dcs_csum_info_get(cil, 2), got_csums[2], 0);

	return 0;
}

/*
 * Check csum verification of extents written at the same major epoch with distinct minor epochs:
 * each one is verified with its own stored data, even where a later write hides part of it.
 */
static void
check_csum_recx_minor_tests(void **state)
{
	struct dt_vos_pool_ctx *tctx     = *state;
	struct dt_csum_ctx     *csum_ctx = tctx->dvt_extra;
	const uint64_t          chunk    = csum_ctx->dct_chunk_size;
	struct dv_tree_path     path     = {0};
	int                     rc;

	uuid_copy(path.vtp_cont, csum_ctx->dct_cont_uuid);
	path.vtp_dkey        = g_dkeys[0];
	path.vtp_akey        = g_akeys[DVT_FAKE_CSUM_AKEY_RECX]; /* array value type */
	path.vtp_is_recx     = true;
	path.vtp_recx.rx_idx = 0;
	path.vtp_recx.rx_nr  = 3 * chunk;

	/* HEAD: A=[0, S)@10.1, B=[0, S/2)@10.2 -> {B, A}, all healthy */
	path.vtp_oid = g_oids[DVT_FAKE_MINOR_OID_HEAD];
	rc = dv_check_csum(tctx->dvt_poh, &path, DAOS_EPOCH_MAX, check_csum_recx_minor_cb_001,
			   csum_ctx);
	assert_success(rc);

	/* MIDDLE: A=[0, 3C)@10.1, B=[C, 2C)@10.2 -> {A, B, A}, all healthy */
	path.vtp_oid = g_oids[DVT_FAKE_MINOR_OID_MIDDLE];
	rc = dv_check_csum(tctx->dvt_poh, &path, DAOS_EPOCH_MAX, check_csum_recx_minor_cb_002,
			   csum_ctx);
	assert_success(rc);

	/* CHUNK: A=[0, S)@10.1, B=[C/4, C/2)@10.2 -> {A, B, A}, all healthy */
	path.vtp_oid = g_oids[DVT_FAKE_MINOR_OID_CHUNK];
	rc = dv_check_csum(tctx->dvt_poh, &path, DAOS_EPOCH_MAX, check_csum_recx_minor_cb_003,
			   csum_ctx);
	assert_success(rc);

	/* HEAD, range [C, 2C) without B -> {A}: A is verified with its whole extent */
	path.vtp_oid         = g_oids[DVT_FAKE_MINOR_OID_HEAD];
	path.vtp_recx.rx_idx = chunk;
	path.vtp_recx.rx_nr  = chunk;
	rc = dv_check_csum(tctx->dvt_poh, &path, DAOS_EPOCH_MAX, check_csum_recx_minor_cb_004,
			   csum_ctx);
	assert_success(rc);

	/* BAD HEAD, A's hidden chunk corrupted -> {B, A}: A reported, -DER_CSUM */
	path.vtp_oid         = g_oids[DVT_FAKE_MINOR_OID_BAD];
	path.vtp_akey        = g_akeys[DVT_FAKE_MINOR_AKEY_HEAD_A];
	path.vtp_recx.rx_idx = 0;
	path.vtp_recx.rx_nr  = 3 * chunk;
	rc = dv_check_csum(tctx->dvt_poh, &path, DAOS_EPOCH_MAX, check_csum_recx_minor_cb_005,
			   csum_ctx);
	assert_rc_equal(-DER_CSUM, rc);

	/* BAD HEAD, B corrupted -> {B, A}: B reported, -DER_CSUM */
	path.vtp_akey = g_akeys[DVT_FAKE_MINOR_AKEY_HEAD_B];
	rc = dv_check_csum(tctx->dvt_poh, &path, DAOS_EPOCH_MAX, check_csum_recx_minor_cb_006,
			   csum_ctx);
	assert_rc_equal(-DER_CSUM, rc);

	/* BAD CHUNK, A's partly hidden chunk corrupted -> {A, B, A}: A reported twice, -DER_CSUM */
	path.vtp_akey = g_akeys[DVT_FAKE_MINOR_AKEY_CHUNK_A];
	rc = dv_check_csum(tctx->dvt_poh, &path, DAOS_EPOCH_MAX, check_csum_recx_minor_cb_007,
			   csum_ctx);
	assert_rc_equal(-DER_CSUM, rc);
}

static void
mock_csum_path_base(struct dv_tree_path *path, struct dt_csum_ctx *csum_ctx)
{
	memset(path, 0, sizeof(*path));
	uuid_copy(path->vtp_cont, csum_ctx->dct_cont_uuid);
	path->vtp_oid  = g_oids[DVT_FAKE_CSUM_OID_VALID];
	path->vtp_dkey = g_dkeys[0];
}

static void
mock_csum_path_sv(struct dv_tree_path *path, struct dt_csum_ctx *csum_ctx)
{
	mock_csum_path_base(path, csum_ctx);
	path->vtp_akey    = g_akeys[DVT_FAKE_CSUM_AKEY_SV]; /* single value type */
	path->vtp_is_recx = false;
}

static void
mock_csum_path_recx(struct dv_tree_path *path, struct dt_csum_ctx *csum_ctx)
{
	mock_csum_path_base(path, csum_ctx);
	path->vtp_akey        = g_akeys[DVT_FAKE_CSUM_AKEY_RECX]; /* array value type */
	path->vtp_is_recx     = true;
	path->vtp_recx.rx_idx = 0;
	path->vtp_recx.rx_nr  = csum_ctx->dct_recx_size;
}

/* Arm the fault for the next dv_dump_csum()/dv_check_csum() call only. */
static void
csum_nr_inject(uint64_t csum_nr)
{
	daos_fail_value_set(csum_nr);
	daos_fail_loc_set(DDB_CSUM_NR_INJECT | DAOS_FAIL_ONCE);
}

/* Arm the fault for the next checksum snapshot taken by dv_check_csum() only. */
static void
csum_snapshot_nomem_inject(void)
{
	daos_fail_loc_set(DDB_CSUM_SNAPSHOT_NOMEM_INJECT | DAOS_FAIL_ONCE);
}

/* Arm the fault for the next checksummed segment verified by dv_check_csum() only. */
static void
csum_no_data_inject(void)
{
	daos_fail_loc_set(DDB_CSUM_NO_DATA_INJECT | DAOS_FAIL_ONCE);
}

/* Arm the fault for the next recx segment checked by dv_dump_csum()/dv_check_csum() only. */
static void
csum_chunk_nr_inject(uint64_t chunk_nr)
{
	daos_fail_value_set(chunk_nr);
	daos_fail_loc_set(DDB_CSUM_CHUNK_NR_INJECT | DAOS_FAIL_ONCE);
}

/* Arm the fault for the next checksum info checked by dv_dump_csum()/dv_check_csum() only. */
static void
csum_type_inject(uint64_t csum_type)
{
	daos_fail_value_set(csum_type);
	daos_fail_loc_set(DDB_CSUM_TYPE_INJECT | DAOS_FAIL_ONCE);
}

static int
dump_cb_unexpected(void *cb_args, struct daos_recx_ep_list *recx_rel, daos_epoch_t sv_epoch,
		   struct dcs_ci_list *cil)
{
	fail_msg("dump callback invoked despite inconsistent checksum metadata");
	return -1;
}

static int
check_cb_unexpected(void *cb_args, struct daos_recx_ep_list *recx_rel, daos_epoch_t sv_epoch,
		    struct dcs_ci_list *cil, struct dcs_csum_info **got_csums)
{
	fail_msg("check callback unexpectedly invoked");
	return -1;
}

static int
dump_cb_count(void *cb_args, struct daos_recx_ep_list *recx_rel, daos_epoch_t sv_epoch,
	      struct dcs_ci_list *cil)
{
	(*(int *)cb_args)++;
	return 0;
}

static int
check_cb_count(void *cb_args, struct daos_recx_ep_list *recx_rel, daos_epoch_t sv_epoch,
	       struct dcs_ci_list *cil, struct dcs_csum_info **got_csums)
{
	(*(int *)cb_args)++;
	return 0;
}

static void
dump_csum_sv_inconsistent_tests(void **state)
{
	struct dt_vos_pool_ctx *tctx = *state;
	struct dv_tree_path     path;
	int                     cb_calls = 0;
	int                     rc;

	FAULT_INJECTION_REQUIRED();
	mock_csum_path_sv(&path, tctx->dvt_extra);

	/* two checksum infos for a single value: -DER_CSUM, callback not invoked */
	csum_nr_inject(2);
	rc = dv_dump_csum(tctx->dvt_poh, &path, DAOS_EPOCH_MAX, dump_cb_unexpected, NULL);
	assert_rc_equal(-DER_CSUM, rc);

	/* one checksum info claimed for a value without any (dcs_csum_info_get() returns NULL):
	 * -DER_CSUM, callback not invoked */
	path.vtp_oid = g_oids[DVT_FAKE_CSUM_OID_NONE];
	csum_nr_inject(1);
	rc = dv_dump_csum(tctx->dvt_poh, &path, DAOS_EPOCH_MAX, dump_cb_unexpected, NULL);
	assert_rc_equal(-DER_CSUM, rc);
	path.vtp_oid = g_oids[DVT_FAKE_CSUM_OID_VALID];

	/* checksum type unknown to the checksum library: -DER_CSUM, callback not invoked */
	csum_type_inject(HASH_TYPE_END);
	rc = dv_dump_csum(tctx->dvt_poh, &path, DAOS_EPOCH_MAX, dump_cb_unexpected, NULL);
	assert_rc_equal(-DER_CSUM, rc);

	/* control: the consistent count is accepted */
	csum_nr_inject(1);
	rc = dv_dump_csum(tctx->dvt_poh, &path, DAOS_EPOCH_MAX, dump_cb_count, &cb_calls);
	assert_success(rc);
	assert_int_equal(cb_calls, 1);
}

static void
dump_csum_recx_inconsistent_tests(void **state)
{
	struct dt_vos_pool_ctx *tctx     = *state;
	struct dt_csum_ctx     *csum_ctx = tctx->dvt_extra;
	struct dv_tree_path     path;
	int                     cb_calls = 0;
	int                     rc;

	FAULT_INJECTION_REQUIRED();
	mock_csum_path_recx(&path, csum_ctx);

	/* fewer checksum infos than stored extents: -DER_CSUM, callback not invoked */
	csum_nr_inject(DVT_FAKE_RECX_COUNT - 1);
	rc = dv_dump_csum(tctx->dvt_poh, &path, DAOS_EPOCH_MAX, dump_cb_unexpected, NULL);
	assert_rc_equal(-DER_CSUM, rc);

	/* more checksum infos than stored extents: -DER_CSUM, callback not invoked */
	csum_nr_inject(DVT_FAKE_RECX_COUNT + 1);
	rc = dv_dump_csum(tctx->dvt_poh, &path, DAOS_EPOCH_MAX, dump_cb_unexpected, NULL);
	assert_rc_equal(-DER_CSUM, rc);

	/* checksum infos claimed for extents without any (dcs_csum_info_get() returns NULL):
	 * -DER_CSUM, callback not invoked */
	path.vtp_oid = g_oids[DVT_FAKE_CSUM_OID_NONE];
	csum_nr_inject(DVT_FAKE_RECX_COUNT);
	rc = dv_dump_csum(tctx->dvt_poh, &path, DAOS_EPOCH_MAX, dump_cb_unexpected, NULL);
	assert_rc_equal(-DER_CSUM, rc);
	path.vtp_oid = g_oids[DVT_FAKE_CSUM_OID_VALID];

	/* checksum info claimed for a range without any stored extent (no recx list at all):
	 * -DER_CSUM, callback not invoked */
	path.vtp_recx.rx_idx = 2 * csum_ctx->dct_recx_size;
	csum_nr_inject(1);
	rc = dv_dump_csum(tctx->dvt_poh, &path, DAOS_EPOCH_MAX, dump_cb_unexpected, NULL);
	assert_rc_equal(-DER_CSUM, rc);
	path.vtp_recx.rx_idx = 0;

	/* checksum covering more chunks than its extent (first entry): -DER_CSUM, callback not
	 * invoked */
	csum_chunk_nr_inject(3);
	rc = dv_dump_csum(tctx->dvt_poh, &path, DAOS_EPOCH_MAX, dump_cb_unexpected, NULL);
	assert_rc_equal(-DER_CSUM, rc);

	/* checksum covering fewer chunks than its extent (first entry): same outcome */
	csum_chunk_nr_inject(1);
	rc = dv_dump_csum(tctx->dvt_poh, &path, DAOS_EPOCH_MAX, dump_cb_unexpected, NULL);
	assert_rc_equal(-DER_CSUM, rc);

	/* checksum type unknown to the checksum library (first entry): -DER_CSUM, callback not
	 * invoked */
	csum_type_inject(HASH_TYPE_END);
	rc = dv_dump_csum(tctx->dvt_poh, &path, DAOS_EPOCH_MAX, dump_cb_unexpected, NULL);
	assert_rc_equal(-DER_CSUM, rc);

	/* control: the consistent count is accepted */
	csum_nr_inject(DVT_FAKE_RECX_COUNT);
	rc = dv_dump_csum(tctx->dvt_poh, &path, DAOS_EPOCH_MAX, dump_cb_count, &cb_calls);
	assert_success(rc);
	assert_int_equal(cb_calls, 1);

	/* control: the consistent chunk count is accepted */
	csum_chunk_nr_inject(2);
	rc = dv_dump_csum(tctx->dvt_poh, &path, DAOS_EPOCH_MAX, dump_cb_count, &cb_calls);
	assert_success(rc);
	assert_int_equal(cb_calls, 2);
}

static void
check_csum_sv_inconsistent_tests(void **state)
{
	struct dt_vos_pool_ctx *tctx = *state;
	struct dv_tree_path     path;
	int                     cb_calls = 0;
	int                     rc;

	FAULT_INJECTION_REQUIRED();
	mock_csum_path_sv(&path, tctx->dvt_extra);

	/* two checksum infos for a single value: -DER_CSUM, callback not invoked */
	csum_nr_inject(2);
	rc = dv_check_csum(tctx->dvt_poh, &path, DAOS_EPOCH_MAX, check_cb_unexpected, NULL);
	assert_rc_equal(-DER_CSUM, rc);

	/* one checksum info claimed for a value without any (dcs_csum_info_get() returns NULL):
	 * -DER_CSUM, callback not invoked */
	path.vtp_oid = g_oids[DVT_FAKE_CSUM_OID_NONE];
	csum_nr_inject(1);
	rc = dv_check_csum(tctx->dvt_poh, &path, DAOS_EPOCH_MAX, check_cb_unexpected, NULL);
	assert_rc_equal(-DER_CSUM, rc);
	path.vtp_oid = g_oids[DVT_FAKE_CSUM_OID_VALID];

	/* checksum stored for a value without data: -DER_CSUM, callback not invoked */
	csum_no_data_inject();
	rc = dv_check_csum(tctx->dvt_poh, &path, DAOS_EPOCH_MAX, check_cb_unexpected, NULL);
	assert_rc_equal(-DER_CSUM, rc);

	/* checksum type unknown to the checksum library: -DER_CSUM, callback not invoked, nothing
	 * verified */
	csum_type_inject(HASH_TYPE_END);
	rc = dv_check_csum(tctx->dvt_poh, &path, DAOS_EPOCH_MAX, check_cb_unexpected, NULL);
	assert_rc_equal(-DER_CSUM, rc);

	/* control: the consistent count is accepted and the checksum verified */
	csum_nr_inject(1);
	rc = dv_check_csum(tctx->dvt_poh, &path, DAOS_EPOCH_MAX, check_cb_count, &cb_calls);
	assert_success(rc);
	assert_int_equal(cb_calls, 1);
}

static void
check_csum_recx_inconsistent_tests(void **state)
{
	struct dt_vos_pool_ctx *tctx     = *state;
	struct dt_csum_ctx     *csum_ctx = tctx->dvt_extra;
	struct dv_tree_path     path;
	int                     cb_calls = 0;
	int                     rc;

	FAULT_INJECTION_REQUIRED();
	mock_csum_path_recx(&path, csum_ctx);

	/* fewer checksum infos than stored extents: -DER_CSUM, callback not invoked */
	csum_nr_inject(DVT_FAKE_RECX_COUNT - 1);
	rc = dv_check_csum(tctx->dvt_poh, &path, DAOS_EPOCH_MAX, check_cb_unexpected, NULL);
	assert_rc_equal(-DER_CSUM, rc);

	/* more checksum infos than stored extents: -DER_CSUM, callback not invoked */
	csum_nr_inject(DVT_FAKE_RECX_COUNT + 1);
	rc = dv_check_csum(tctx->dvt_poh, &path, DAOS_EPOCH_MAX, check_cb_unexpected, NULL);
	assert_rc_equal(-DER_CSUM, rc);

	/* checksum stored for an extent without data (first segment): -DER_CSUM, callback not
	 * invoked, remaining segments not verified */
	csum_no_data_inject();
	rc = dv_check_csum(tctx->dvt_poh, &path, DAOS_EPOCH_MAX, check_cb_unexpected, NULL);
	assert_rc_equal(-DER_CSUM, rc);

	/* checksum covering more chunks than its extent (first segment): -DER_CSUM, callback not
	 * invoked, remaining segments not verified */
	csum_chunk_nr_inject(3);
	rc = dv_check_csum(tctx->dvt_poh, &path, DAOS_EPOCH_MAX, check_cb_unexpected, NULL);
	assert_rc_equal(-DER_CSUM, rc);

	/* checksum covering fewer chunks than its extent (first segment): same outcome */
	csum_chunk_nr_inject(1);
	rc = dv_check_csum(tctx->dvt_poh, &path, DAOS_EPOCH_MAX, check_cb_unexpected, NULL);
	assert_rc_equal(-DER_CSUM, rc);

	/* checksum type unknown to the checksum library (first segment): -DER_CSUM, callback not
	 * invoked, nothing verified */
	csum_type_inject(HASH_TYPE_END);
	rc = dv_check_csum(tctx->dvt_poh, &path, DAOS_EPOCH_MAX, check_cb_unexpected, NULL);
	assert_rc_equal(-DER_CSUM, rc);

	/* control: the consistent count is accepted and the checksums verified */
	csum_nr_inject(DVT_FAKE_RECX_COUNT);
	rc = dv_check_csum(tctx->dvt_poh, &path, DAOS_EPOCH_MAX, check_cb_count, &cb_calls);
	assert_success(rc);
	assert_int_equal(cb_calls, 1);

	/* control: the consistent chunk count is accepted and the checksums verified */
	csum_chunk_nr_inject(2);
	rc = dv_check_csum(tctx->dvt_poh, &path, DAOS_EPOCH_MAX, check_cb_count, &cb_calls);
	assert_success(rc);
	assert_int_equal(cb_calls, 2);

	/* checksum info claimed for a range without any stored extent (no recx list at all):
	 * -DER_CSUM, callback not invoked */
	path.vtp_recx.rx_idx = 2 * csum_ctx->dct_recx_size;
	csum_nr_inject(1);
	rc = dv_check_csum(tctx->dvt_poh, &path, DAOS_EPOCH_MAX, check_cb_unexpected, NULL);
	assert_rc_equal(-DER_CSUM, rc);
	path.vtp_recx.rx_idx = 0;

	/* checksum infos claimed for extents without any (dcs_csum_info_get() returns NULL):
	 * -DER_CSUM, callback not invoked */
	path.vtp_oid = g_oids[DVT_FAKE_CSUM_OID_NONE];
	csum_nr_inject(DVT_FAKE_RECX_COUNT);
	rc = dv_check_csum(tctx->dvt_poh, &path, DAOS_EPOCH_MAX, check_cb_unexpected, NULL);
	assert_rc_equal(-DER_CSUM, rc);
	path.vtp_oid = g_oids[DVT_FAKE_CSUM_OID_VALID];
}

/*
 * A mismatch whose recomputed checksum cannot be allocated for the callback is still reported
 * as -DER_CSUM, without invoking the callback.
 */
static void
check_csum_snapshot_nomem_tests(void **state)
{
	struct dt_vos_pool_ctx *tctx = *state;
	struct dv_tree_path     path;
	int                     cb_calls = 0;
	int                     rc;

	FAULT_INJECTION_REQUIRED();

	/* SV with a corrupted checksum info: -DER_CSUM, callback not invoked */
	mock_csum_path_sv(&path, tctx->dvt_extra);
	path.vtp_oid = g_oids[DVT_FAKE_CSUM_OID_BAD];
	csum_snapshot_nomem_inject();
	rc = dv_check_csum(tctx->dvt_poh, &path, DAOS_EPOCH_MAX, check_cb_unexpected, NULL);
	assert_rc_equal(-DER_CSUM, rc);

	/* control: the same mismatch is reported through the callback */
	rc = dv_check_csum(tctx->dvt_poh, &path, DAOS_EPOCH_MAX, check_cb_count, &cb_calls);
	assert_rc_equal(-DER_CSUM, rc);
	assert_int_equal(cb_calls, 1);

	/* recx with B's checksum info corrupted (A matches, so the fault fires on B's snapshot):
	 * -DER_CSUM, callback not invoked */
	mock_csum_path_recx(&path, tctx->dvt_extra);
	path.vtp_oid = g_oids[DVT_FAKE_CSUM_OID_BAD];
	csum_snapshot_nomem_inject();
	rc = dv_check_csum(tctx->dvt_poh, &path, DAOS_EPOCH_MAX, check_cb_unexpected, NULL);
	assert_rc_equal(-DER_CSUM, rc);

	/* control: the same mismatch is reported through the callback */
	rc = dv_check_csum(tctx->dvt_poh, &path, DAOS_EPOCH_MAX, check_cb_count, &cb_calls);
	assert_rc_equal(-DER_CSUM, rc);
	assert_int_equal(cb_calls, 2);
}

/*
 * All these tests use the same VOS tree that is created at suit_setup. Therefore, tests
 * that modify the state of the tree (delete, add, etc) should be run after all others.
 */
#define TEST(x) { #x, x, dv_test_setup, dv_test_teardown }

/* Checksum tests need special setup/teardown */
#define TEST_CSUM(test) {#test, test, dv_test_csum_setup, dv_test_csum_teardown}
#define TEST_CSUM_FI(test) {#test, test, dv_test_csum_setup, dv_test_csum_fi_teardown}

const struct CMUnitTest dv_test_cases[] = {
    {"open_pool", open_pool_test, NULL, NULL}, /* don't want this test to run with setup */
    TEST(list_items_test),
    TEST(get_cont_uuid_from_idx_tests),
    TEST(get_dkey_from_idx_tests),
    TEST(get_akey_from_idx_tests),
    TEST(get_recx_from_idx_tests),
    TEST(get_value_tests),
    TEST(get_obj_ilog_tests),
    TEST(abort_obj_ilog_tests),
    TEST(get_dkey_ilog_tests),
    TEST(abort_dkey_ilog_tests),
    TEST(get_superblock_tests),
    TEST(obj_id_2_ddb_test),
    TEST(get_dtx_tables_tests),
    TEST(delete_path_parts_tests),
    TEST(verify_correct_params_for_update_value_tests),
    TEST(update_value_to_modify_tests),
    TEST(update_value_to_insert_tests),
    TEST(clear_committed_table),
    TEST(dtx_commit_active_table),
    TEST(dtx_abort_active_table),
    TEST(path_verify),
    {"pool_flag_update", pool_flags_tests, NULL, NULL},
    {"read_only_vs_write_mode", read_only_vs_write_mode_test, NULL,
     NULL}, /* don't want this test to run with setup */
    TEST_CSUM(dump_csum_error_tests),
    TEST_CSUM(dump_csum_sv_tests),
    TEST_CSUM(dump_csum_recx_tests),
    TEST_CSUM(dump_csum_recx_minor_tests),
    TEST_CSUM(check_csum_error_tests),
    TEST_CSUM(check_csum_sv_tests),
    TEST_CSUM(check_csum_recx_tests),
    TEST_CSUM(check_csum_recx_minor_tests),
    TEST_CSUM_FI(dump_csum_sv_inconsistent_tests),
    TEST_CSUM_FI(dump_csum_recx_inconsistent_tests),
    TEST_CSUM_FI(check_csum_sv_inconsistent_tests),
    TEST_CSUM_FI(check_csum_recx_inconsistent_tests),
    TEST_CSUM_FI(check_csum_snapshot_nomem_tests),
};

int
ddb_vos_tests_run()
{
	return cmocka_run_group_tests_name("DDB VOS Interface Tests", dv_test_cases,
					   dv_suit_setup, dv_suit_teardown);
}
