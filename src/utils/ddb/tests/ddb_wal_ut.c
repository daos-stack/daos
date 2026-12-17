/**
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP.
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include <stddef.h>
#include <stdarg.h>
#include <setjmp.h>
#include <string.h>
#include <cmocka.h>
#include <uuid/uuid.h>
#include <daos_errno.h>
#include <bio_wal.h>

#include "ddb.h"
#include "ddb_cmocka.h"
#include "ddb_wal.h"
#include "ddb_mocks.h"

/*
 * ----------------------------------------------------------------
 * Test Mocks and Stubs
 * ----------------------------------------------------------------
 */

#define MOCK_DB_PATH   "/mnt/daos"
#define MOCK_POOL_UUID "12345678-1234-1243-1243-123456789001"
#define MOCK_VOS_PATH  MOCK_DB_PATH "/" MOCK_POOL_UUID "/vos-0"

/** Wrapped ddb_parse_vos_file_parts() for mocking the VOS target path parsing of dw_open(). */
static int
ddb_parse_vos_file_parts_mock(const char *vos_path, const char *db_path,
			      struct vos_file_parts *vos_file_parts)
{
	int                                rc;
	static const struct vos_file_parts mock_vfp = {
	    .vf_vos_file_name = "vos-0",
	    .vf_vos_file_path = MOCK_VOS_PATH,
	    .vf_db_path       = MOCK_DB_PATH,
	    .vf_pool_uuid = {0x12, 0x34, 0x56, 0x78, 0x12, 0x34, 0x12, 0x43, 0x12, 0x43, 0x12, 0x34,
			     0x56, 0x78, 0x90, 0x01},
	    .vf_target_idx = 0,
	};

	assert_ptr_equal(vos_path, MOCK_VOS_PATH);
	assert_ptr_equal(db_path, NULL);
	assert_non_null(vos_file_parts);

	rc = mock_type(int);
	if (rc == 0)
		memcpy(vos_file_parts, &mock_vfp, sizeof(mock_vfp));

	return rc;
}

/** Wrapped dwa_can_proceed() for mocking the SPDK re-initialization guard check of dw_open(). */
static int
dwa_can_proceed_mock(struct ddb_ctx *ctx, const char *nvme_conf_dir, bool *can_proceed)
{
	int rc;

	check_expected_ptr(ctx);
	check_expected_ptr(nvme_conf_dir);
	assert_non_null(can_proceed);

	rc = mock_type(int);
	if (rc == 0)
		*can_proceed = mock_type(bool);

	return rc;
}

/** Wrapped vos_self_init() for mocking the standalone VOS initialization of dw_open(). */
static int
vos_self_init_mock(const char *db_path, bool use_sys_db, int tgt_id)
{
	assert_string_equal(db_path, MOCK_DB_PATH);
	assert_true(use_sys_db);
	assert_int_equal(tgt_id, 0);

	return mock_type(int);
}

/*
 * ----------------------------------------------------------------
 * Setup & Teardown functions
 * ----------------------------------------------------------------
 */

static int
mock_setup(void **state)
{
	mock_ddb_parse_vos_file_parts_set(ddb_parse_vos_file_parts_mock);
	mock_dwa_can_proceed_set(dwa_can_proceed_mock);
	mock_vos_self_init_set(vos_self_init_mock);

	return 0;
}

static int
mock_teardown(void **state)
{
	mock_vos_self_init_set(NULL);
	mock_dwa_can_proceed_set(NULL);
	mock_ddb_parse_vos_file_parts_set(NULL);

	return 0;
}

/*
 * ----------------------------------------------------------------
 * Tests
 * ----------------------------------------------------------------
 */

/**
 * A VOS path parsing error is propagated verbatim by dw_open(), before the guard is checked.
 */
static void
test_dw_open_001(void **state)
{
	struct ddb_ctx           ctx = {0};
	struct bio_meta_context *mc  = NULL;
	int                      rc;

	will_return_int(ddb_parse_vos_file_parts_mock, -DER_INVAL);

	rc = dw_open(MOCK_VOS_PATH, NULL, &ctx, &mc);
	assert_int_equal(rc, -DER_INVAL);
	assert_null(mc);
}

/**
 * When dwa_can_proceed()'s own internal check fails (a real, negative DAOS error, not a refusal),
 * the error is propagated verbatim by dw_open().
 */
static void
test_dw_open_002(void **state)
{
	struct ddb_ctx           ctx = {0};
	struct bio_meta_context *mc  = NULL;
	int                      rc;

	will_return_int(ddb_parse_vos_file_parts_mock, 0);

	expect_value(dwa_can_proceed_mock, ctx, &ctx);
	expect_string(dwa_can_proceed_mock, nvme_conf_dir, MOCK_DB_PATH);
	will_return_int(dwa_can_proceed_mock, -DER_NOMEM);

	rc = dw_open(MOCK_VOS_PATH, NULL, &ctx, &mc);
	assert_int_equal(rc, -DER_NOMEM);
	assert_null(mc);
}

/**
 * When dwa_can_proceed() returns false, dw_open() returns -DER_ALREADY without initializing VOS.
 */
static void
test_dw_open_003(void **state)
{
	struct ddb_ctx           ctx = {0};
	struct bio_meta_context *mc  = NULL;
	int                      rc;

	will_return_int(ddb_parse_vos_file_parts_mock, 0);

	expect_value(dwa_can_proceed_mock, ctx, &ctx);
	expect_string(dwa_can_proceed_mock, nvme_conf_dir, MOCK_DB_PATH);
	will_return_int(dwa_can_proceed_mock, 0);
	will_return(dwa_can_proceed_mock, false);

	rc = dw_open(MOCK_VOS_PATH, NULL, &ctx, &mc);
	assert_int_equal(rc, -DER_ALREADY);
	assert_null(mc);
}

/**
 * When vos_self_init() fails the error is not propagated verbatim, but is mapped to DER_NO_SERVICE.
 */
static void
test_dw_open_004(void **state)
{
	struct ddb_ctx           ctx = {0};
	struct bio_meta_context *mc  = NULL;
	int                      rc;

	will_return_int(ddb_parse_vos_file_parts_mock, 0);

	expect_value(dwa_can_proceed_mock, ctx, &ctx);
	expect_string(dwa_can_proceed_mock, nvme_conf_dir, MOCK_DB_PATH);
	will_return_int(dwa_can_proceed_mock, 0);
	will_return(dwa_can_proceed_mock, true);

	will_return_int(vos_self_init_mock, -DER_UNINIT);

	rc = dw_open(MOCK_VOS_PATH, NULL, &ctx, &mc);
	assert_int_equal(rc, -DER_NO_SERVICE);
	assert_null(mc);
}

/**
 * dw_hdr_get() returns the header fields, plus the used blocks and next unused ID computed by BIO.
 */
static void
test_dw_hdr_get_001(void **state)
{
	struct bio_meta_context mc      = {0};
	struct wal_super_info  *si      = &mc.mc_wal_info;
	struct wal_header      *wal_hdr = &si->si_header;
	struct ddb_wal_hdr      hdr     = {0};
	uuid_t                  uuid    = {0};

	wal_hdr->wh_magic       = BIO_WAL_MAGIC;
	wal_hdr->wh_version     = BIO_WAL_VERSION;
	wal_hdr->wh_gen         = 1700000000;
	wal_hdr->wh_blk_bytes   = 4096;
	wal_hdr->wh_flags       = WAL_HDR_FL_NO_TAIL;
	wal_hdr->wh_tot_blks    = 1024;
	wal_hdr->wh_ckp_id      = seqoff2id(3, 16);
	wal_hdr->wh_commit_id   = seqoff2id(3, 32);
	wal_hdr->wh_ckp_blks    = 2;
	wal_hdr->wh_commit_blks = 5;
	assert_int_equal(uuid_parse(MOCK_POOL_UUID, wal_hdr->wh_pool_id), 0);
	wal_hdr->wh_compat = 6;
	wal_hdr->wh_vos_id = 7;
	wal_hdr->wh_csum   = 0x1234abcd;

	/* WAL state that the BIO open of a session derives from the header */
	si->si_ckp_id      = wal_hdr->wh_ckp_id;
	si->si_ckp_blks    = wal_hdr->wh_ckp_blks;
	si->si_commit_id   = wal_hdr->wh_commit_id;
	si->si_commit_blks = wal_hdr->wh_commit_blks;
	si->si_unused_id   = seqoff2id(3, 37);

	dw_hdr_get(&mc, &hdr);

	assert_int_equal(hdr.dwh_magic, BIO_WAL_MAGIC);
	assert_int_equal(hdr.dwh_version, BIO_WAL_VERSION);
	assert_int_equal(hdr.dwh_gen, 1700000000);
	assert_int_equal(hdr.dwh_blk_bytes, 4096);
	assert_int_equal(hdr.dwh_flags, WAL_HDR_FL_NO_TAIL);
	assert_int_equal(hdr.dwh_tot_blks, 1024);
	assert_int_equal(hdr.dwh_ckp_id, seqoff2id(3, 16));
	assert_int_equal(hdr.dwh_commit_id, seqoff2id(3, 32));
	assert_int_equal(hdr.dwh_ckp_blks, 2);
	assert_int_equal(hdr.dwh_commit_blks, 5);
	assert_int_equal(uuid_parse(MOCK_POOL_UUID, uuid), 0);
	assert_uuid_equal(hdr.dwh_pool_id, uuid);
	assert_int_equal(hdr.dwh_compat, 6);
	assert_int_equal(hdr.dwh_vos_id, 7);
	assert_int_equal(hdr.dwh_csum, 0x1234abcd);
	/* From the end of the check-pointed transaction (block 18) to the next unused block */
	assert_int_equal(hdr.dwh_used_blks, 19);
	assert_int_equal(hdr.dwh_unused_id, seqoff2id(3, 37));
}

#define TEST(x) {#x, test_##x, NULL, NULL}

const struct CMUnitTest dw_test_cases[] = {
    TEST(dw_open_001), TEST(dw_open_002),    TEST(dw_open_003),
    TEST(dw_open_004), TEST(dw_hdr_get_001),
};

int
ddb_wal_ut_run()
{
	return cmocka_run_group_tests_name("DDB WAL Interface Unit Tests", dw_test_cases,
					   mock_setup, mock_teardown);
}
