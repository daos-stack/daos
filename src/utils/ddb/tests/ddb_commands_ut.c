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

#include "ddb.h"
#include "ddb_cmocka.h"
#include "ddb_fake_print.h"
#include "ddb_mocks.h"

/*
 * ----------------------------------------------------------------
 * Test Mocks and Stubs
 * ----------------------------------------------------------------
 */

/* Fake WAL session: ddb_commands.c only tests the pointer for NULL, it is never dereferenced. */
#define FAKE_WAL_MC    ((struct bio_meta_context *)0x5a1)
#define FAKE_VOS_PATH  "/mnt/daos/12345678-1234-1234-1234-123456789012/vos-0"
#define FAKE_WAL_MAGIC 0x5a15a15aU

static int
dw_open_mock(const char *path, const char *db_path, struct ddb_ctx *ctx,
	     struct bio_meta_context **mc)
{
	int rc;

	assert_string_equal(path, FAKE_VOS_PATH);
	assert_null(db_path);
	assert_non_null(ctx);
	assert_non_null(mc);

	rc = mock_type(int);
	if (rc == 0)
		*mc = FAKE_WAL_MC;

	return rc;
}

static int
dw_close_mock(struct bio_meta_context *mc)
{
	assert_ptr_equal(mc, FAKE_WAL_MC);

	return mock_type(int);
}

static void
dw_hdr_get_mock(struct bio_meta_context *mc, struct ddb_wal_hdr *hdr)
{
	assert_ptr_equal(mc, FAKE_WAL_MC);

	memset(hdr, 0, sizeof(*hdr));
	hdr->dwh_magic = FAKE_WAL_MAGIC;
}

/*
 * ----------------------------------------------------------------
 * Setup & Teardown functions
 * ----------------------------------------------------------------
 */

static int
wal_mock_setup(void **state)
{
	mock_dw_open_set(dw_open_mock);
	mock_dw_close_set(dw_close_mock);
	mock_dw_hdr_get_set(dw_hdr_get_mock);

	return 0;
}

static int
wal_mock_teardown(void **state)
{
	mock_dw_hdr_get_set(NULL);
	mock_dw_close_set(NULL);
	mock_dw_open_set(NULL);

	return 0;
}

/*
 * ----------------------------------------------------------------
 * Tests
 * ----------------------------------------------------------------
 */

/**
 * ddb_run_version must print a version string and return 0.
 */
static void
version_test(void **state)
{
	struct ddb_ctx ctx = {0};
	int            rc;

	ctx.dc_io_ft.ddb_print_message = fake_print;
	fake_print_reset();

	rc = ddb_run_version(&ctx);
	assert_int_equal(rc, 0);
	assert_string_contains(fake_print_buf, "ddb version");
}

/**
 * ddb_run_close must return 0 when no pool is open (handle is invalid).
 */
static void
close_not_open_test(void **state)
{
	struct ddb_ctx ctx = {0};
	int            rc;

	ctx.dc_poh = DAOS_HDL_INVAL;

	rc = ddb_run_close(&ctx);
	assert_int_equal(rc, 0);
}

static void
wal_ctx_init(struct ddb_ctx *ctx)
{
	memset(ctx, 0, sizeof(*ctx));
	ctx->dc_io_ft.ddb_print_message = fake_print;
	ctx->dc_io_ft.ddb_print_error   = fake_print;
	ctx->dc_poh                     = DAOS_HDL_INVAL;
	fake_print_reset();
}

/**
 * ddb_wal_is_open reflects the presence of a WAL session in the context.
 */
static void
wal_is_open_test(void **state)
{
	struct ddb_ctx ctx;

	wal_ctx_init(&ctx);
	assert_false(ddb_wal_is_open(&ctx));

	ctx.dc_wal_mc = FAKE_WAL_MC;
	assert_true(ddb_wal_is_open(&ctx));
}

/**
 * ddb_run_wal_close must fail with -DER_NO_HDL when no WAL session is open.
 */
static void
wal_close_not_open_test(void **state)
{
	struct ddb_ctx ctx;
	int            rc;

	wal_ctx_init(&ctx);

	rc = ddb_run_wal_close(&ctx);
	assert_int_equal(rc, -DER_NO_HDL);
	assert_string_contains(fake_print_buf, "No WAL session is open");
}

/**
 * ddb_run_wal_open must fail with -DER_INVAL when no path is provided, without touching the
 * context.
 */
static void
wal_open_no_path_test(void **state)
{
	struct ddb_ctx          ctx;
	struct wal_open_options opt = {0};
	int                     rc;

	wal_ctx_init(&ctx);

	rc = ddb_run_wal_open(&ctx, &opt);
	assert_int_equal(rc, -DER_INVAL);
	assert_null(ctx.dc_wal_mc);
	assert_string_equal(fake_print_buf, "A VOS target path ([/db_path/]<pool-uuid>/(vos-N|"
					    "rdb-pool)) is required\n");

	opt.path = "";
	fake_print_reset();
	rc = ddb_run_wal_open(&ctx, &opt);
	assert_int_equal(rc, -DER_INVAL);
	assert_string_equal(fake_print_buf, "A VOS target path ([/db_path/]<pool-uuid>/(vos-N|"
					    "rdb-pool)) is required\n");
	assert_null(ctx.dc_wal_mc);
}

/**
 * ddb_run_wal_open must fail with -DER_BUSY while a pool is open.
 */
static void
wal_open_pool_open_test(void **state)
{
	struct ddb_ctx          ctx;
	struct wal_open_options opt = {.path = FAKE_VOS_PATH};
	int                     rc;

	wal_ctx_init(&ctx);
	ctx.dc_poh.cookie = 0x1234;

	rc = ddb_run_wal_open(&ctx, &opt);
	assert_int_equal(rc, -DER_BUSY);
	assert_null(ctx.dc_wal_mc);
	assert_string_contains(fake_print_buf, "Cannot operate on an opened pool");
}

/**
 * ddb_run_wal_open must fail with -DER_BUSY while another WAL session is open.
 */
static void
wal_open_twice_test(void **state)
{
	struct ddb_ctx          ctx;
	struct wal_open_options opt = {.path = FAKE_VOS_PATH};
	int                     rc;

	wal_ctx_init(&ctx);
	ctx.dc_wal_mc = FAKE_WAL_MC;

	rc = ddb_run_wal_open(&ctx, &opt);
	assert_int_equal(rc, -DER_BUSY);
	assert_ptr_equal(ctx.dc_wal_mc, FAKE_WAL_MC);
	assert_string_contains(fake_print_buf, "A WAL session is open");
}

/**
 * The pool-lifecycle commands must fail with -DER_BUSY while a WAL session is open.
 */
static void
wal_open_excludes_pool_cmds_test(void **state)
{
	struct ddb_ctx             ctx;
	struct open_options        open_opt        = {.path = FAKE_VOS_PATH};
	struct rm_pool_options     rm_pool_opt     = {.path = FAKE_VOS_PATH};
	struct dev_list_options    dev_list_opt    = {0};
	struct dev_replace_options dev_replace_opt = {0};
	struct smd_sync_options    smd_sync_opt    = {0};
	struct prov_mem_options prov_mem_opt = {.db_path = "/mnt/daos", .tmpfs_mount = "/mnt/bar"};
	struct feature_options  feature_opt  = {.show_features = true, .path = open_opt.path};
	int                     rc;

	wal_ctx_init(&ctx);
	ctx.dc_wal_mc = FAKE_WAL_MC;

	rc = ddb_run_open(&ctx, &open_opt);
	assert_int_equal(rc, -DER_BUSY);
	assert_true(daos_handle_is_inval(ctx.dc_poh));
	assert_string_contains(fake_print_buf, "A WAL session is open");
	fake_print_reset();

	rc = ddb_run_rm_pool(&ctx, &rm_pool_opt);
	assert_int_equal(rc, -DER_BUSY);
	assert_true(daos_handle_is_inval(ctx.dc_poh));
	assert_string_contains(fake_print_buf, "A WAL session is open");
	fake_print_reset();

	rc = ddb_run_dev_list(&ctx, &dev_list_opt);
	assert_int_equal(rc, -DER_BUSY);
	assert_true(daos_handle_is_inval(ctx.dc_poh));
	assert_string_contains(fake_print_buf, "A WAL session is open");
	fake_print_reset();

	rc = ddb_run_dev_replace(&ctx, &dev_replace_opt);
	assert_int_equal(rc, -DER_BUSY);
	assert_true(daos_handle_is_inval(ctx.dc_poh));
	assert_string_contains(fake_print_buf, "A WAL session is open");
	fake_print_reset();

	rc = ddb_run_smd_sync(&ctx, &smd_sync_opt);
	assert_int_equal(rc, -DER_BUSY);
	assert_true(daos_handle_is_inval(ctx.dc_poh));
	assert_string_contains(fake_print_buf, "A WAL session is open");
	fake_print_reset();

	rc = ddb_run_prov_mem(&ctx, &prov_mem_opt);
	assert_int_equal(rc, -DER_BUSY);
	assert_true(daos_handle_is_inval(ctx.dc_poh));
	assert_string_contains(fake_print_buf, "A WAL session is open");
	fake_print_reset();

	rc = ddb_run_feature(&ctx, &feature_opt);
	assert_int_equal(rc, -DER_BUSY);
	assert_true(daos_handle_is_inval(ctx.dc_poh));
	assert_string_contains(fake_print_buf, "A WAL session is open");
}

/**
 * A successful ddb_run_wal_open stores the WAL session and the requested write mode in the context.
 */
static void
wal_open_success_test(void **state)
{
	struct ddb_ctx          ctx;
	struct wal_open_options opt = {.path = FAKE_VOS_PATH};
	int                     rc;

	wal_ctx_init(&ctx);
	will_return(dw_open_mock, 0);
	rc = ddb_run_wal_open(&ctx, &opt);
	assert_int_equal(rc, 0);
	assert_ptr_equal(ctx.dc_wal_mc, FAKE_WAL_MC);
	assert_true(ddb_wal_is_open(&ctx));
	assert_false(ctx.dc_write_mode);
	assert_string_equal(fake_print_buf, "WAL of '" FAKE_VOS_PATH "' opened (no replay)\n");

	wal_ctx_init(&ctx);
	opt.write_mode = true;
	will_return(dw_open_mock, 0);
	rc = ddb_run_wal_open(&ctx, &opt);
	assert_int_equal(rc, 0);
	assert_ptr_equal(ctx.dc_wal_mc, FAKE_WAL_MC);
	assert_true(ctx.dc_write_mode);
	assert_string_equal(fake_print_buf,
			    "WAL of '" FAKE_VOS_PATH "' opened (no replay) in write mode\n");
}

/**
 * Each dw_open error is propagated and reported without leaving a WAL session open.
 */
static void
wal_open_error_mapping_test(void **state)
{
	struct ddb_ctx          ctx;
	struct wal_open_options opt = {.path = FAKE_VOS_PATH, .write_mode = true};
	char                    exp[256];
	int                     rc;

	wal_ctx_init(&ctx);
	will_return(dw_open_mock, -DER_NOTAPPLICABLE);
	rc = ddb_run_wal_open(&ctx, &opt);
	assert_int_equal(rc, -DER_NOTAPPLICABLE);
	assert_null(ctx.dc_wal_mc);
	assert_false(ddb_wal_is_open(&ctx));
	assert_false(ctx.dc_write_mode);
	assert_string_contains(fake_print_buf, "not a MD-on-SSD target");

	wal_ctx_init(&ctx);
	will_return(dw_open_mock, -DER_NONEXIST);
	rc = ddb_run_wal_open(&ctx, &opt);
	assert_int_equal(rc, -DER_NONEXIST);
	assert_null(ctx.dc_wal_mc);
	assert_false(ddb_wal_is_open(&ctx));
	assert_false(ctx.dc_write_mode);
	assert_string_contains(fake_print_buf, "No meta/WAL blob found");

	wal_ctx_init(&ctx);
	will_return(dw_open_mock, -DER_UNINIT);
	rc = ddb_run_wal_open(&ctx, &opt);
	assert_int_equal(rc, -DER_UNINIT);
	assert_null(ctx.dc_wal_mc);
	assert_false(ddb_wal_is_open(&ctx));
	assert_false(ctx.dc_write_mode);
	assert_string_contains(fake_print_buf, "bad magic");
	assert_string_contains(fake_print_buf, "wal_repair_hdr");

	wal_ctx_init(&ctx);
	will_return(dw_open_mock, -DER_DF_INCOMPT);
	rc = ddb_run_wal_open(&ctx, &opt);
	assert_int_equal(rc, -DER_DF_INCOMPT);
	assert_null(ctx.dc_wal_mc);
	assert_false(ddb_wal_is_open(&ctx));
	assert_false(ctx.dc_write_mode);
	assert_string_contains(fake_print_buf, "unsupported version");
	assert_string_contains(fake_print_buf, "wal_repair_hdr");

	wal_ctx_init(&ctx);
	will_return(dw_open_mock, -DER_CSUM);
	rc = ddb_run_wal_open(&ctx, &opt);
	assert_int_equal(rc, -DER_CSUM);
	assert_null(ctx.dc_wal_mc);
	assert_false(ddb_wal_is_open(&ctx));
	assert_false(ctx.dc_write_mode);
	assert_string_contains(fake_print_buf, "bad checksum");
	assert_string_contains(fake_print_buf, "wal_repair_hdr");

	wal_ctx_init(&ctx);
	will_return(dw_open_mock, -DER_DF_INVAL);
	rc = ddb_run_wal_open(&ctx, &opt);
	assert_int_equal(rc, -DER_DF_INVAL);
	assert_null(ctx.dc_wal_mc);
	assert_false(ddb_wal_is_open(&ctx));
	assert_false(ctx.dc_write_mode);
	assert_string_contains(fake_print_buf, "Inconsistent meta or WAL header");
	assert_string_contains(fake_print_buf, "wal_repair_hdr");

	wal_ctx_init(&ctx);
	will_return(dw_open_mock, -DER_NO_SERVICE);
	rc = ddb_run_wal_open(&ctx, &opt);
	assert_int_equal(rc, -DER_NO_SERVICE);
	assert_null(ctx.dc_wal_mc);
	assert_false(ddb_wal_is_open(&ctx));
	assert_false(ctx.dc_write_mode);
	assert_string_contains(fake_print_buf, "VOS could not be initialized");

	/* The SPDK re-initialization guard already reported the refusal */
	wal_ctx_init(&ctx);
	will_return(dw_open_mock, -DER_ALREADY);
	rc = ddb_run_wal_open(&ctx, &opt);
	assert_int_equal(rc, -DER_ALREADY);
	assert_null(ctx.dc_wal_mc);
	assert_false(ddb_wal_is_open(&ctx));
	assert_false(ctx.dc_write_mode);
	assert_string_equal(fake_print_buf, "");

	wal_ctx_init(&ctx);
	will_return(dw_open_mock, -DER_INVAL);
	rc = ddb_run_wal_open(&ctx, &opt);
	assert_int_equal(rc, -DER_INVAL);
	assert_null(ctx.dc_wal_mc);
	assert_false(ddb_wal_is_open(&ctx));
	assert_false(ctx.dc_write_mode);
	assert_string_contains(fake_print_buf, "Failed to open the WAL");
	snprintf(exp, sizeof(exp), DF_RC, DP_RC(-DER_INVAL));
	assert_string_contains(fake_print_buf, exp);

	wal_ctx_init(&ctx);
	will_return(dw_open_mock, -DER_NOMEM);
	rc = ddb_run_wal_open(&ctx, &opt);
	assert_int_equal(rc, -DER_NOMEM);
	assert_null(ctx.dc_wal_mc);
	assert_false(ddb_wal_is_open(&ctx));
	assert_false(ctx.dc_write_mode);
	assert_string_contains(fake_print_buf, "Failed to open the WAL");
	snprintf(exp, sizeof(exp), DF_RC, DP_RC(-DER_NOMEM));
	assert_string_contains(fake_print_buf, exp);
}

/**
 * ddb_run_wal_close releases the WAL session from the context even when dw_close fails, and
 * reports the failure.
 */
static void
wal_close_error_test(void **state)
{
	struct ddb_ctx ctx;
	char           exp[128];
	int            rc;

	wal_ctx_init(&ctx);
	ctx.dc_wal_mc     = FAKE_WAL_MC;
	ctx.dc_write_mode = true;
	will_return(dw_close_mock, 0);
	rc = ddb_run_wal_close(&ctx);
	assert_int_equal(rc, 0);
	assert_null(ctx.dc_wal_mc);
	assert_false(ddb_wal_is_open(&ctx));
	assert_false(ctx.dc_write_mode);
	assert_string_equal(fake_print_buf, "");

	wal_ctx_init(&ctx);
	ctx.dc_wal_mc     = FAKE_WAL_MC;
	ctx.dc_write_mode = true;
	will_return(dw_close_mock, -DER_IO);
	rc = ddb_run_wal_close(&ctx);
	assert_int_equal(rc, -DER_IO);
	assert_null(ctx.dc_wal_mc);
	assert_false(ddb_wal_is_open(&ctx));
	assert_false(ctx.dc_write_mode);
	snprintf(exp, sizeof(exp), "Failed to close the WAL session: " DF_RC "\n", DP_RC(-DER_IO));
	assert_string_contains(fake_print_buf, exp);
}

/**
 * ddb_run_wal_dump_hdr must fail with -DER_NO_HDL when no WAL session is open.
 */
static void
wal_dump_hdr_not_open_test(void **state)
{
	struct ddb_ctx ctx;
	int            rc;

	wal_ctx_init(&ctx);

	rc = ddb_run_wal_dump_hdr(&ctx);
	assert_int_equal(rc, -DER_NO_HDL);
	assert_string_contains(fake_print_buf, "No WAL session is open");
}

/**
 * ddb_run_wal_dump_hdr prints the header of the WAL session and leaves the session open.
 */
static void
wal_dump_hdr_test(void **state)
{
	struct ddb_ctx ctx;
	char           magic_line[32];
	int            rc;

	wal_ctx_init(&ctx);
	ctx.dc_wal_mc = FAKE_WAL_MC;

	rc = ddb_run_wal_dump_hdr(&ctx);
	assert_int_equal(rc, 0);
	snprintf(magic_line, sizeof(magic_line), "Magic: 0x%08" PRIx32 "\n", FAKE_WAL_MAGIC);
	assert_string_contains(fake_print_buf, magic_line);
	assert_ptr_equal(ctx.dc_wal_mc, FAKE_WAL_MC);
}

/*
 * ----------------------------------------------------------------
 * Suite registration
 * ----------------------------------------------------------------
 */
#define TEST(x)     {#x, x##_test, NULL, NULL}
#define TEST_WAL(x) {#x, x##_test, wal_mock_setup, wal_mock_teardown}

static const struct CMUnitTest ddb_commands_ut_cases[] = {
    TEST(version),
    TEST(close_not_open),
    /* WAL session commands */
    TEST(wal_is_open),
    TEST(wal_close_not_open),
    TEST(wal_open_no_path),
    TEST(wal_open_pool_open),
    TEST(wal_open_twice),
    TEST(wal_open_excludes_pool_cmds),
    TEST_WAL(wal_open_success),
    TEST_WAL(wal_open_error_mapping),
    TEST_WAL(wal_close_error),
    TEST(wal_dump_hdr_not_open),
    TEST_WAL(wal_dump_hdr),
};

int
ddb_commands_ut_run(void)
{
	return cmocka_run_group_tests_name("DDB Commands Unit Tests", ddb_commands_ut_cases, NULL,
					   NULL);
}
