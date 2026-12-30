/**
 * (C) Copyright 2019-2021 Intel Corporation.
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define D_LOGFAC        DD_FAC(tests)

#include <string.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <setjmp.h> /** For cmocka.h */
#include <cmocka.h>
#include <daos/common.h>
#include <daos/tests_lib.h>

static void test_sgl_get_bytes_with_single_iov(void **state)
{
	uint8_t			*buf = NULL;
	size_t			 len;
	d_sg_list_t		 sgl;
	struct daos_sgl_idx	 idx = {0};

	dts_sgl_init_with_strings(&sgl, 1, "abcd");

	/** Get the first byte of the sgl */
	daos_sgl_get_bytes(&sgl, false, &idx, 1, &buf, &len);
	assert_int_equal(0, idx.iov_idx);
	assert_int_equal(1, idx.iov_offset);
	assert_int_equal('a', *(char *)buf);
	assert_int_equal(1, len);

	/** Get the next two bytes */
	daos_sgl_get_bytes(&sgl, false, &idx, 2, &buf, &len);
	assert_int_equal(0, idx.iov_idx);
	assert_int_equal(3, idx.iov_offset);
	assert_int_equal('b', *(char *)buf);
	assert_int_equal('c', *((char *)buf + 1));
	assert_int_equal(2, len);

	d_sgl_fini(&sgl, true);
}

static void test_sgl_get_bytes_with_multiple_iovs(void **state)
{
	uint8_t			*buf = NULL;
	size_t			 len;
	d_sg_list_t		 sgl;
	struct daos_sgl_idx	 idx = {0};
	bool			 end;

	dts_sgl_init_with_strings(&sgl, 2, "a", "b");

	end = daos_sgl_get_bytes(&sgl, false, &idx, 3, &buf, &len);
	assert_int_equal('a', *(char *)buf);
	/** even though 3 requested, only got 2 because can only process a
	 * single iov at a time.
	 */
	assert_int_equal(2, len);
	assert_int_equal(1, idx.iov_idx);
	assert_int_equal(0, idx.iov_offset);
	assert_false(end);

	end = daos_sgl_get_bytes(&sgl, false, &idx, 2, &buf, &len);
	assert_int_equal(2, len);
	assert_int_equal('b', *(char *)buf);
	/** idx points to after the sgl when done */
	assert_int_equal(2, idx.iov_idx);
	assert_int_equal(0, idx.iov_offset);
	assert_true(end);

	d_sgl_fini(&sgl, true);
}

static void test_sgl_get_bytes_trying_to_exceed_len(void **state)
{
	uint8_t			*buf = NULL;
	size_t			 len;
	d_sg_list_t		 sgl;
	struct daos_sgl_idx	 idx = {0};
	bool			 end;
	size_t			 sgl_len;

	dts_sgl_init_with_strings(&sgl, 1, "a");
	sgl_len = sgl.sg_iovs[0].iov_len;
	end = daos_sgl_get_bytes(&sgl, false, &idx, sgl_len + 1, &buf, &len);

	assert_int_equal(sgl_len, len); /** len is still only sgl_len */
	assert_true(end); /** yep, still the end */

	d_sgl_fini(&sgl, true);
}

/** Dummy functions for testing the daos_sgl_processor */
static int sgl_cb_call_count;
#define SGL_CB_BUFF_SIZE 64
static char sgl_cb_buf[SGL_CB_BUFF_SIZE];
static char *sgl_cb_buf_idx = sgl_cb_buf;
int dummy_sgl_cb(uint8_t *buf, size_t len, void *args)
{
	strncpy(sgl_cb_buf_idx, (char *)buf, len);
	sgl_cb_buf_idx += len;
	sgl_cb_call_count++;
	return 0;
}

static void test_completely_process_sgl(void **state)
{
	d_sg_list_t		sgl;
	struct daos_sgl_idx	idx = {0};

	memset(sgl_cb_buf, 0, SGL_CB_BUFF_SIZE);
	sgl_cb_buf_idx = sgl_cb_buf;
	sgl_cb_call_count = 0;

	dts_sgl_init_with_strings(&sgl, 2, "a", "bc");

	daos_sgl_processor(&sgl, false, &idx, 6, dummy_sgl_cb, NULL);

	assert_int_equal(2, sgl_cb_call_count); /** one for each iov in sgl */
	sgl_cb_buf[1] = '_'; /** Remove '\0' */
	assert_string_equal("a_bc", sgl_cb_buf);

	d_sgl_fini(&sgl, true);
}

static void test_process_sgl_span_iov_with_diff_requests(void **state)
{
	d_sg_list_t		sgl;
	struct daos_sgl_idx	idx = {0};

	sgl_cb_call_count = 0;
	memset(sgl_cb_buf, 0, SGL_CB_BUFF_SIZE);
	sgl_cb_buf_idx = sgl_cb_buf;

	dts_sgl_init_with_strings(&sgl, 2, "abc", "def");

	daos_sgl_processor(&sgl, false, &idx, 2, dummy_sgl_cb, NULL);
	assert_int_equal(1, sgl_cb_call_count);

	sgl_cb_call_count = 0; /** reset */

	daos_sgl_processor(&sgl, false, &idx, 6, dummy_sgl_cb, NULL);

	/** callback called twice. Once for first iov (wasn't
	 * 'consumed' with initial processor request), then another
	 * for last iov
	 */
	assert_int_equal(2, sgl_cb_call_count);
	/** idx should be at end */
	assert_int_equal(2, idx.iov_idx);
	assert_int_equal(0, idx.iov_offset);

	d_sgl_fini(&sgl, true);
}

static void
test_daos_hhash_type_check(void **state)
{
	struct d_hlink  pool_hlink;
	struct d_hlink  obj_hlink;
	struct d_hlink *found;
	uint64_t        pool_key = 0;
	uint64_t        obj_key  = 0;
	int             rc;

	rc = daos_hhash_init_feats(D_HASH_FT_RWLOCK);
	assert_int_equal(rc, 0);

	daos_hhash_hlink_init(&pool_hlink, NULL);
	daos_hhash_link_insert(&pool_hlink, DAOS_HTYPE_POOL);
	daos_hhash_link_key(&pool_hlink, &pool_key);

	daos_hhash_hlink_init(&obj_hlink, NULL);
	daos_hhash_link_insert(&obj_hlink, DAOS_HTYPE_OBJ);
	daos_hhash_link_key(&obj_hlink, &obj_key);

	/** Matching handle types succeed */
	found = daos_hhash_link_lookup(pool_key, DAOS_HTYPE_POOL);
	assert_ptr_equal(found, &pool_hlink);
	daos_hhash_link_putref(found);

	found = daos_hhash_link_lookup(obj_key, DAOS_HTYPE_OBJ);
	assert_ptr_equal(found, &obj_hlink);
	daos_hhash_link_putref(found);

	/** Mismatched handle types and invalid cookies are rejected */
	assert_null(daos_hhash_link_lookup(pool_key, DAOS_HTYPE_OBJ));
	assert_null(daos_hhash_link_lookup(pool_key, DAOS_HTYPE_CO));
	assert_null(daos_hhash_link_lookup(obj_key, DAOS_HTYPE_POOL));
	assert_null(daos_hhash_link_lookup(obj_key, DAOS_HTYPE_KV));
	assert_null(daos_hhash_link_lookup(obj_key, DAOS_HTYPE_ARRAY));
	assert_null(daos_hhash_link_lookup(DAOS_HDL_INVAL.cookie, DAOS_HTYPE_OBJ));

	assert_true(daos_hhash_link_delete(&obj_hlink));
	daos_hhash_link_putref(&obj_hlink);
	assert_true(daos_hhash_link_empty(&obj_hlink));

	assert_true(daos_hhash_link_delete(&pool_hlink));
	daos_hhash_link_putref(&pool_hlink);
	assert_true(daos_hhash_link_empty(&pool_hlink));

	rc = daos_hhash_fini();
	assert_int_equal(rc, 0);
}

static void
test_daos_hhash_ptrtype(void **state)
{
	struct d_hlink  obj_hlink;
	struct d_hlink *found;
	uint64_t        obj_key = 0;
	int             rc;

	rc = daos_hhash_init();
	assert_int_equal(rc, 0);
	rc = d_hhash_set_ptrtype(daos_ht.dht_hhash);
	assert_int_equal(rc, 0);

	daos_hhash_hlink_init(&obj_hlink, NULL);
	daos_hhash_link_insert(&obj_hlink, DAOS_HTYPE_OBJ);
	daos_hhash_link_key(&obj_hlink, &obj_key);
	assert_true(d_hhash_key_isptr(obj_key));

	found = daos_hhash_link_lookup(obj_key, DAOS_HTYPE_OBJ);
	assert_ptr_equal(found, &obj_hlink);
	daos_hhash_link_putref(found);

	assert_true(daos_hhash_link_delete(&obj_hlink));
	daos_hhash_link_putref(&obj_hlink);
	assert_true(daos_hhash_link_empty(&obj_hlink));

	rc = daos_hhash_fini();
	assert_int_equal(rc, 0);
}

static const struct CMUnitTest tests[] = {
	{"SGL01: Processing an SGL",
		test_sgl_get_bytes_with_single_iov,           NULL, NULL},
	{"SGL02: Processing a more complicated SGL",
		test_sgl_get_bytes_with_multiple_iovs,        NULL, NULL},
	{"SGL02.5: Exceed SGL length",
		test_sgl_get_bytes_trying_to_exceed_len,      NULL, NULL},
	{"SGL03: More SGL processing",
		test_completely_process_sgl,                  NULL, NULL},
	{"SGL04: SGL processing, spanning iovs",
		test_process_sgl_span_iov_with_diff_requests, NULL, NULL},
    {"HHASH01: Reject mismatched handle types on lookup", test_daos_hhash_type_check, NULL, NULL},
    {"HHASH02: Allow pointer-type handle lookup", test_daos_hhash_ptrtype, NULL, NULL},
};

int
misc_tests_run()
{
	return cmocka_run_group_tests_name("Misc Tests", tests, NULL, NULL);
}
