/**
 * (C) Copyright 2022-2024 Intel Corporation.
 * (C) Copyright 2025-2026 Hewlett Packard Enterprise Development LP.
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <uuid/uuid.h>

#include "gurt/common.h"
#include <gurt/debug.h>
#include "daos/common.h"
#include <daos/tests_lib.h>
#include <ddb_common.h>
#include <ddb.h>
#include <daos_srv/vos.h>
#include <ddb_vos.h>
#include "ddb_cmocka.h"
#include "ddb_test_driver.h"

/*
 * Test that the command line arguments execute the correct tool command with the correct
 * options/arguments for the command. Verification depends on the ability to set fake command
 * functions in a command function table that the program uses.
 */

struct ddb_ctx g_ctx = {
	.dc_io_ft.ddb_print_message = dvt_fake_print,
	.dc_io_ft.ddb_print_error = dvt_fake_print,
	.dc_io_ft.ddb_read_file = dvt_fake_read_file,
	.dc_io_ft.ddb_get_file_size = dvt_fake_get_file_size,
	.dc_io_ft.ddb_get_file_exists = dvt_fake_get_file_exists,
	.dc_write_mode = true,
};

static uint32_t fake_write_file_called;
static int
fake_write_file(const char *path, d_iov_t *contents)
{
	fake_write_file_called++;

	return 0;
}

/*
 * -----------------------------------------------
 * Test Functions
 * -----------------------------------------------
 */

static void
ls_cmd_tests(void **state)
{
	struct dt_vos_pool_ctx	*tctx = *state;
	struct ddb_ctx		 ctx = {0};
	struct ls_options	 opt = {.recursive = false, .path = ""};
	int			 items_in_tree;
	char			 buf[256];

	ctx.dc_poh = tctx->dvt_poh;
	ctx.dc_io_ft.ddb_print_message = dvt_fake_print;
	ctx.dc_io_ft.ddb_print_error = dvt_fake_print;
	assert_success(ddb_run_ls(&ctx, &opt));

	/* At least each container should be printed */
	assert_success(ddb_run_ls(&ctx, &opt));
	assert_true(ARRAY_SIZE(g_uuids) <= dvt_fake_print_called);

	/* With recursive set, every item in the tree should be printed, this gets huge so turn
	 * off storing it in the fake print buffer.
	 */
	dvt_fake_print_just_count = true;
	opt.recursive = true;
	items_in_tree =
	    ARRAY_SIZE(g_uuids) * DVT_TREE_OBJ_COUNT * ARRAY_SIZE(g_dkeys) * ARRAY_SIZE(g_akeys);
	dvt_fake_print_called = 0;
	assert_success(ddb_run_ls(&ctx, &opt));
	assert_true(items_in_tree <= dvt_fake_print_called);
	dvt_fake_print_just_count = false;

	/* pick a specific oid - each dkey should be printed */
	opt.path = "[0]/[0]";
	opt.recursive = false;
	assert_success(ddb_run_ls(&ctx, &opt));
	assert_true(ARRAY_SIZE(g_dkeys) <= dvt_fake_print_called);

	/* printing a recx works */
	dvt_fake_print_called = 0;
	opt.path              = "/[0]/[0]/[0]/[1]/[0]";
	opt.recursive = true;
	assert_success(ddb_run_ls(&ctx, &opt));

	/* invalid paths ... */
	opt.path = buf;

	sprintf(buf, "%s", g_invalid_uuid_str);
	assert_invalid(ddb_run_ls(&ctx, &opt));
	sprintf(buf, "%s/"DF_OID"/", g_uuids_str[0], DP_OID(g_invalid_oid.id_pub));
	assert_invalid(ddb_run_ls(&ctx, &opt));
	dvt_fake_print_reset();

	opt.path = "/[0]/[1]/dkey-3";
	opt.recursive = true;
	assert_success(ddb_run_ls(&ctx, &opt));
	assert_printed_contains("dkey-3");

	opt.path = "/[0]";
	opt.recursive = false;
	/* The output of this command will show which object ID to use for the next one. Can
	 * use g_verbose=true; to see output. Right now kind of manual, but when json output is
	 * implemented, might be able to automate this a little better.
	 */
	assert_success(ddb_run_ls(&ctx, &opt));
	dvt_fake_print_reset();
	opt.path = "/[0]/[0]";
	assert_success(ddb_run_ls(&ctx, &opt));
	g_verbose = false;
	assert_printed_contains("/12345678-1234-1234-1234-123456789001/"
				"281479271743488.4294967296.0.0");
}

static void
dump_value_cmd_tests(void **state)
{
	struct dt_vos_pool_ctx		*tctx = *state;
	struct ddb_ctx			 ctx = {0};
	struct value_dump_options	 opt = {0};

	ctx.dc_io_ft.ddb_print_message = dvt_fake_print;
	ctx.dc_io_ft.ddb_print_error = dvt_fake_print;
	ctx.dc_io_ft.ddb_write_file = fake_write_file;
	ctx.dc_poh = tctx->dvt_poh;

	/* requires a path to dump */
	assert_invalid(ddb_run_value_dump(&ctx, &opt));

	/* path must be complete (to a value) */
	opt.path = "[0]";
	assert_rc_equal(ddb_run_value_dump(&ctx, &opt), -DDBER_INCOMPLETE_PATH_VALUE);

	/* Path is complete, no destination means will dump to screen */
	opt.path = "[0]/[0]/[0]/[2]";
	assert_success(ddb_run_value_dump(&ctx, &opt));

	/* success */
	opt.dst = "/tmp/dumped_file";
	assert_success(ddb_run_value_dump(&ctx, &opt));
	assert_true(fake_write_file_called >= 1);
}

static void
dump_ilog_cmd_tests(void **state)
{
	struct dt_vos_pool_ctx		*tctx = *state;
	struct ddb_ctx			 ctx = {0};
	struct ilog_dump_options	 opt = {0};

	ctx.dc_io_ft.ddb_print_message = dvt_fake_print;
	ctx.dc_io_ft.ddb_print_error = dvt_fake_print;
	ctx.dc_io_ft.ddb_write_file = fake_write_file;
	ctx.dc_poh = tctx->dvt_poh;

	assert_invalid(ddb_run_ilog_dump(&ctx, &opt));

	/* Dump object ilog */
	dvt_fake_print_called = 0;
	opt.path = "[0]/[0]";
	assert_success(ddb_run_ilog_dump(&ctx, &opt));
	assert_true(dvt_fake_print_called);

	/* Dump dkey ilog - invalid */
	dvt_fake_print_called = 0;
	opt.path              = "[0]/[0]//";
	assert_rc_equal(ddb_run_ilog_dump(&ctx, &opt), -DER_INVAL);
	assert_true(dvt_fake_print_called);

	/* Dump dkey ilog */
	dvt_fake_print_called = 0;
	opt.path = "[0]/[0]/[0]";
	assert_success(ddb_run_ilog_dump(&ctx, &opt));
	assert_true(dvt_fake_print_called);

	/* Dump akey ilog - invalid */
	opt.path = "[0]/[0]/[0]//";
	assert_rc_equal(ddb_run_ilog_dump(&ctx, &opt), -DER_INVAL);

	/* Dump akey ilog */
	opt.path = "[0]/[0]/[0]/[1]";
	assert_success(ddb_run_ilog_dump(&ctx, &opt));
}

static void
dump_superblock_cmd_tests(void **state)
{
	struct dt_vos_pool_ctx	*tctx = *state;
	struct ddb_ctx		 ctx = {0};

	ctx.dc_io_ft.ddb_print_message = dvt_fake_print;
	ctx.dc_poh = tctx->dvt_poh;

	ddb_run_superblock_dump(&ctx);

	assert_true(dvt_fake_print_called >= 1); /* Should have printed at least once */
}

static void
dump_dtx_cmd_tests(void **state)
{
	struct dt_vos_pool_ctx	*tctx = *state;
	struct ddb_ctx		 ctx = {0};
	struct dtx_dump_options  opt  = {0};

	dvt_fake_print_reset();

	ctx.dc_io_ft.ddb_print_message = dvt_fake_print;
	ctx.dc_io_ft.ddb_print_error = dvt_fake_print;
	ctx.dc_poh = tctx->dvt_poh;

	assert_invalid(ddb_run_dtx_dump(&ctx, &opt));

	opt.path = "[0]";
	assert_success(ddb_run_dtx_dump(&ctx, &opt));

	assert_string_contains(dvt_fake_print_buffer, "Active Transactions:");
	assert_string_contains(dvt_fake_print_buffer, "Committed Transactions:");
}

static void
rm_cmd_tests(void **state)
{
	struct rm_options	 opt = {0};

	assert_invalid(ddb_run_rm(&g_ctx, &opt));

	dvt_fake_print_reset();
	opt.path = "[0]";
	assert_success(ddb_run_rm(&g_ctx, &opt));
	assert_string_equal(dvt_fake_print_buffer,
			    "CONT: (/[0]) /12345678-1234-1234-1234-123456789001 deleted\n");
}

static void
load_cmd_tests(void **state)
{
	struct value_load_options	opt = {0};
	char				buf[256];
	daos_unit_oid_t			new_oid = g_oids[0];

	assert_invalid(ddb_run_value_load(&g_ctx, &opt));

	opt.dst = "/[0]/[0]/[0]/[1]";
	opt.src = "/tmp/value_src";
	dvt_fake_get_file_exists_result = true;
	snprintf(dvt_fake_read_file_buf, ARRAY_SIZE(dvt_fake_read_file_buf), "Some text");
	assert_invalid(ddb_run_value_load(&g_ctx, &opt));
	dvt_fake_get_file_size_result = strlen(dvt_fake_read_file_buf);
	dvt_fake_read_file_result = strlen(dvt_fake_read_file_buf);
	assert_success(ddb_run_value_load(&g_ctx, &opt));

	/* add a new 'a' key */
	opt.dst = "/[0]/[0]/[0]/a-new-key";
	assert_success(ddb_run_value_load(&g_ctx, &opt));

	/* add a new 'd' key */
	opt.dst = "/[0]/[0]/a-new-key/a-new-key";
	assert_success(ddb_run_value_load(&g_ctx, &opt));

	/* add a new object */
	new_oid.id_pub.lo = 999;
	sprintf(buf, "%s/"DF_UOID"/dkey_new/akey_new", g_uuids_str[3], DP_UOID(new_oid));
	opt.dst = buf;
	assert_success(ddb_run_value_load(&g_ctx, &opt));

	/*
	 * Error cases ...
	 */

	/* File not found */
	dvt_fake_get_file_exists_result = false;
	assert_invalid(ddb_run_value_load(&g_ctx, &opt));
	dvt_fake_get_file_exists_result = true;

	/* incomplete path */
	opt.dst = "/[0]/[0]/";
	assert_invalid(ddb_run_value_load(&g_ctx, &opt));

	/* Can't use index for a new path */
	opt.dst = "/[0]/[0]/[0]/[9999]";
	assert_rc_equal(-DER_INVAL, ddb_run_value_load(&g_ctx, &opt));

	/* can't create new container */
	sprintf(buf, "%s/"DF_OID"/'dkey_new'/'akey_new'", g_invalid_uuid_str,
		DP_OID(g_oids[0].id_pub));
	opt.dst = buf;
	assert_rc_equal(-DDBER_INVALID_CONT, ddb_run_value_load(&g_ctx, &opt));

	/* same with a path that parses: the keys it set must not leak (memcheck) */
	sprintf(buf, "%s/[0]/'dkey_new'/'akey_new'", g_invalid_uuid_str);
	assert_rc_equal(-DDBER_INVALID_CONT, ddb_run_value_load(&g_ctx, &opt));
}

static void
rm_ilog_cmd_tests(void **state)
{
	struct ilog_clear_options opt = {0};

	assert_invalid(ddb_run_ilog_clear(&g_ctx, &opt));
	opt.path = "[0]"; /* just container ... bad */
	assert_invalid(ddb_run_ilog_clear(&g_ctx, &opt));

	opt.path = "[1]/[0]"; /* object */
	assert_success(ddb_run_ilog_clear(&g_ctx, &opt));
	opt.path = "[2]/[0]/[0]"; /* dkey */
	assert_success(ddb_run_ilog_clear(&g_ctx, &opt));
}

static void
process_ilog_cmd_tests(void **state)
{
	struct ilog_commit_options opt = {0};

	assert_invalid(ddb_run_ilog_commit(&g_ctx, &opt));
	opt.path = "[0]"; /* just container ... bad */
	assert_invalid(ddb_run_ilog_commit(&g_ctx, &opt));

	opt.path = "[1]/[0]"; /* object */
	assert_success(ddb_run_ilog_commit(&g_ctx, &opt));
	opt.path = "[2]/[0]/[0]"; /* dkey */
	assert_success(ddb_run_ilog_commit(&g_ctx, &opt));
}

static void
clear_cmt_dtx_cmd_tests(void **state)
{
	struct dtx_cmt_clear_options opt = {0};

	assert_invalid(ddb_run_dtx_cmt_clear(&g_ctx, &opt));

	opt.path = "[0]";
	assert_success(ddb_run_dtx_cmt_clear(&g_ctx, &opt));
}

static void
dtx_commit_entry_tests(void **state)
{
	struct dtx_act_options opt = {0};

	assert_invalid(ddb_run_dtx_act_commit(&g_ctx, &opt));
	opt.path = "[0]/[0]";
	assert_invalid(ddb_run_dtx_act_commit(&g_ctx, &opt));

	opt.dtx_id = "12345678-1234-1234-1234-123456789012.1234";
	assert_success(ddb_run_dtx_act_commit(&g_ctx, &opt));
}

static void
dtx_abort_entry_tests(void **state)
{
	struct dtx_act_options opt = {0};

	assert_invalid(ddb_run_dtx_act_abort(&g_ctx, &opt));

	opt.path = "[0]/[0]";
	assert_invalid(ddb_run_dtx_act_abort(&g_ctx, &opt));
	opt.dtx_id = "12345678-1234-1234-1234-123456789012.1234";
	assert_success(ddb_run_dtx_act_abort(&g_ctx, &opt));
}

static void
dtx_act_discard_invalid_tests(void **state)
{
	struct dtx_act_options opt = {0};

	g_ctx.dc_write_mode = false;
	assert_invalid(ddb_run_dtx_act_discard_invalid(&g_ctx, &opt));

	g_ctx.dc_write_mode = true;
	assert_invalid(ddb_run_dtx_act_discard_invalid(&g_ctx, &opt));

	opt.path = "[0]/[0]";
	assert_invalid(ddb_run_dtx_act_discard_invalid(&g_ctx, &opt));

	opt.dtx_id = "12345678-1234-1234-1234-123456789012.1234";
	assert_success(ddb_run_dtx_act_discard_invalid(&g_ctx, &opt));

	opt.dtx_id = "all";
	assert_success(ddb_run_dtx_act_discard_invalid(&g_ctx, &opt));
}

static void
feature_cmd_tests(void **state)
{
	struct dt_vos_pool_ctx *tctx;
	struct feature_options  opt = {0};

	tctx = *state;
	assert_invalid(ddb_run_feature(&g_ctx, &opt));
	opt.path          = tctx->dvt_pmem_file;
	opt.show_features = true;
	assert_success(ddb_run_feature(&g_ctx, &opt));
}

static void
dtx_stat_tests(void **state)
{
	struct dt_vos_pool_ctx *tctx = *state;
	struct ddb_ctx          ctx  = {0};
	struct dtx_stat_options opt  = {0};
	int                     i;
	int                     cont_cnt;

	ctx.dc_poh                     = tctx->dvt_poh;
	ctx.dc_io_ft.ddb_print_message = dvt_fake_print;
	ctx.dc_io_ft.ddb_print_error   = dvt_fake_print;
	ctx.dc_write_mode              = false;
	opt.path                       = "[0]";
	dvt_fake_print_reset();
	assert_success(ddb_run_dtx_stat(&ctx, &opt));
	assert_regex_match(dvt_fake_print_buffer,
			   "^DTX entries statistics of container "
			   "CONT:[[:blank:]]+\\(/\\[0\\]\\)[[:blank:]]+/[[:digit:]-]+$");
	assert_regex_match(dvt_fake_print_buffer,
			   "^[[:blank:]]+- Committed DTX count:[[:blank:]]+1$");
	assert_regex_match(dvt_fake_print_buffer,
			   "^[[:blank:]]+- DTX aggregated epoch:[[:blank:]]+NA \\(NA\\)$");
	assert_nl_equal(dvt_fake_print_buffer, 3);

	opt.details = true;
	dvt_fake_print_reset();
	assert_success(ddb_run_dtx_stat(&ctx, &opt));
	assert_regex_match(dvt_fake_print_buffer,
			   "^DTX entries statistics of container "
			   "CONT:[[:blank:]]+\\(/\\[0\\]\\)[[:blank:]]+/[[:digit:]-]+$");
	assert_regex_match(
	    dvt_fake_print_buffer,
	    "^[[:blank:]]+- Committed DTX time:[[:blank:]]+min=20.+, max=20.+, mean=20.+$");
	assert_regex_match(
	    dvt_fake_print_buffer,
	    "^[[:blank:]]+- Committed DTX epoch:[[:blank:]]+min=20.+, max=20.+, mean=20.+$");
	assert_regex_match(dvt_fake_print_buffer,
			   "^[[:blank:]]+- DTX aggregated epoch:[[:blank:]]+NA \\(NA\\)$");
	assert_nl_equal(dvt_fake_print_buffer, 5);

	opt.path = "";
	dvt_fake_print_reset();
	assert_success(ddb_run_dtx_stat(&ctx, &opt));
	cont_cnt = (DAOS_ON_VALGRIND) ? 8 : 10;
	for (i = 0; i < cont_cnt; i++) {
		char buf[] = "^DTX entries statistics of container "
			     "CONT:[[:blank:]]+\\(/\\[0\\]\\)[[:blank:]]+/[[:digit:]-]+$";

		buf[59] += i;
		assert_regex_match(dvt_fake_print_buffer, buf);
	}
	assert_regex_match(dvt_fake_print_buffer, "^DTX entries statistics of the pool:$");
}

static uint64_t
dtx_get_cmt_time(char *buf)
{
	uint64_t cmt_time;

	buf = strstr(buf, "- Committed DTX time:");
	assert_non_null(buf);
	buf = strstr(buf, "(");
	assert_non_null(buf);

	buf++;
	cmt_time = 0;
	while (*buf >= '0' && *buf <= '9') {
		cmt_time *= 10;
		cmt_time += *buf - '0';
		buf++;
	}

	return cmt_time;
}

static void
open_cmd_tests(void **state)
{
	struct dt_vos_pool_ctx *tctx = *state;
	struct ddb_ctx          ctx  = {0};
	struct open_options     opt  = {0};

	ctx.dc_io_ft.ddb_print_message = dvt_fake_print;
	ctx.dc_io_ft.ddb_print_error   = dvt_fake_print;

	/* Non-existent path: must return DER_INVAL */
	opt.path = "/non/existent/vos-0";
	assert_invalid(ddb_run_open(&ctx, &opt));

	/* Read-only open: pool handle must be valid, dc_write_mode must be false */
	opt.path       = tctx->dvt_pmem_file;
	opt.write_mode = false;
	assert_success(ddb_run_open(&ctx, &opt));
	assert_true(daos_handle_is_valid(ctx.dc_poh));
	assert_false(ctx.dc_write_mode);
	assert_success(ddb_run_close(&ctx));

	/* Write-mode open: dc_write_mode must be propagated to the context */
	opt.write_mode = true;
	assert_success(ddb_run_open(&ctx, &opt));
	assert_true(daos_handle_is_valid(ctx.dc_poh));
	assert_true(ctx.dc_write_mode);

	/* Pool already open: must return DER_BUSY with an error message */
	dvt_fake_print_reset();
	assert_rc_equal(-DER_BUSY, ddb_run_open(&ctx, &opt));
	assert_printed_contains("Cannot operate on an opened pool. Close it first.");
	assert_success(ddb_run_close(&ctx));
}

static void
dtx_aggr_tests(void **state)
{
	uuid_t                 *p_uuid   = &g_uuids[3];
	struct dt_vos_pool_ctx *tctx     = *state;
	struct ddb_ctx          ctx      = {0};
	struct dtx_stat_options opt_stat = {0};
	struct dtx_aggr_options opt_aggr = {0};
	daos_handle_t           coh;
	char                    buf[256];

	ctx.dc_poh                     = tctx->dvt_poh;
	ctx.dc_io_ft.ddb_print_error   = dvt_fake_print;
	ctx.dc_io_ft.ddb_print_message = dvt_fake_print;
	ctx.dc_write_mode              = true;

	buf[0] = '/';
	uuid_unparse(*p_uuid, &buf[1]);

	/* Insert 8  mocked DTX entries */
	assert_success(vos_cont_open(tctx->dvt_poh, *p_uuid, &coh));
	dvt_vos_insert_dtx_records(coh, 10, 8);
	assert_success(vos_cont_close(coh));

	opt_stat.path = buf;
	dvt_fake_print_reset();
	assert_success(ddb_run_dtx_stat(&ctx, &opt_stat));
	assert_regex_match(dvt_fake_print_buffer,
			   "^[[:blank:]]+- Committed DTX count:[[:blank:]]+8$");

	/* Test aggregation without epoch (i.e. all 8 DTX entries) */
	opt_aggr.path   = buf;
	opt_aggr.format = DDB_DTX_AGGR_NOW;
	assert_success(ddb_run_dtx_aggr(&ctx, &opt_aggr));

	dvt_fake_print_reset();
	assert_success(ddb_run_dtx_stat(&ctx, &opt_stat));
	assert_regex_match(dvt_fake_print_buffer,
			   "^[[:blank:]]+- Committed DTX count:[[:blank:]]+0$");
	assert_regex_match(
	    dvt_fake_print_buffer,
	    "^[[:blank:]]+- DTX aggregated epoch:[[:blank:]]+.+ \\([[:digit:]]+\\)$");

	/* Insert 10  mocked DTX entries */
	assert_success(vos_cont_open(tctx->dvt_poh, *p_uuid, &coh));
	dvt_vos_insert_dtx_records(coh, 10, 3);
	sleep(2);
	dvt_vos_insert_dtx_records(coh, 10, 7);
	assert_success(vos_cont_close(coh));

	opt_stat.details = true;
	dvt_fake_print_reset();
	assert_success(ddb_run_dtx_stat(&ctx, &opt_stat));
	assert_regex_match(dvt_fake_print_buffer,
			   "^[[:blank:]]+- Committed DTX count:[[:blank:]]+10$");

	/* Test aggregation with an epoch (i.e. aggregate 3 first DTX entries) */
	opt_aggr.format   = DDB_DTX_AGGR_CMT_TIME;
	opt_aggr.cmt_time = dtx_get_cmt_time(dvt_fake_print_buffer) + 1;
	assert_success(ddb_run_dtx_aggr(&ctx, &opt_aggr));

	dvt_fake_print_reset();
	assert_success(ddb_run_dtx_stat(&ctx, &opt_stat));
	assert_regex_match(dvt_fake_print_buffer,
			   "^[[:blank:]]+- Committed DTX count:[[:blank:]]+7$");

	/* Test aggregation without epoch (i.e. aggregate last 7 DTX entries) */
	opt_aggr.format = DDB_DTX_AGGR_NOW;
	assert_success(ddb_run_dtx_aggr(&ctx, &opt_aggr));

	dvt_fake_print_reset();
	assert_success(ddb_run_dtx_stat(&ctx, &opt_stat));
	assert_regex_match(dvt_fake_print_buffer,
			   "^[[:blank:]]+- Committed DTX count:[[:blank:]]+0$");
}

static void
csum_test_sv_path_init(char *path, size_t path_size, const daos_unit_oid_t *oid, const char *akey)
{
	int rc;

	rc = snprintf(path, path_size, "/%s/" DF_UOID "/%s/%s", g_csum_uuid_str, DP_UOID(*oid),
		      g_dkeys_str[0], akey);
	if (rc < 0 || rc >= path_size)
		fail_msg("path buffer too small");
}

static void
csum_dump_error_tests(void **state)
{
	char                    *path_invalid = "foo";
	struct dt_vos_pool_ctx  *tctx         = *state;
	struct ddb_ctx           ctx          = {0};
	struct csum_dump_options opt          = {0};
	int                      rc;

	ctx.dc_poh                     = tctx->dvt_poh;
	ctx.dc_io_ft.ddb_print_error   = dvt_fake_print;
	ctx.dc_io_ft.ddb_print_message = dvt_fake_print;
	ctx.dc_write_mode              = false;

	rc = ddb_run_csum_dump(&ctx, &opt);
	assert_rc_equal(-DER_INVAL, rc);
	assert_string_contains(dvt_fake_print_buffer, "A VOS path to dump is required.");
	dvt_fake_print_reset();

	opt.path = &path_invalid[0];
	rc       = ddb_run_csum_dump(&ctx, &opt);
	assert_rc_equal(-DER_INVAL, rc);
	assert_string_contains(dvt_fake_print_buffer, "Container is invalid");
	dvt_fake_print_reset();

	/* closed pool */
	ctx.dc_poh = DAOS_HDL_INVAL;
	rc         = ddb_run_csum_dump(&ctx, &opt);
	assert_rc_equal(-DER_NO_HDL, rc);
	assert_string_contains(dvt_fake_print_buffer, "Cannot operate on a closed pool");
	dvt_fake_print_reset();
}

static void
csumbuf_dump(char *buf, uint8_t *csumbuf, size_t csumbuf_size)
{
	size_t i;

	for (i = 0; i < csumbuf_size; i++)
		buf += sprintf(buf, "%02" PRIx8, csumbuf[i]);
	buf[0] = '\0';
}

static void
print_csum_sv_tests(void **state)
{
	const char              *regex_prf = "0x";
	struct dt_vos_pool_ctx  *tctx      = *state;
	struct dt_csum_ctx      *csum_ctx  = tctx->dvt_extra;
	struct ddb_ctx           ctx       = {0};
	struct csum_dump_options opt       = {0};
	char                     path[128];
	char                     buf[256];
	struct dcs_csum_info    *ci;
	int                      rc;

	ctx.dc_poh                     = tctx->dvt_poh;
	ctx.dc_io_ft.ddb_print_error   = dvt_fake_print;
	ctx.dc_io_ft.ddb_print_message = dvt_fake_print;
	ctx.dc_write_mode              = false;

	opt.path  = path;
	opt.epoch = DAOS_EPOCH_MAX;

	/* no csum info (SV at epoch 1, no checksum stored) */
	csum_test_sv_path_init(path, sizeof(path), &g_oids[DVT_FAKE_CSUM_OID_NONE],
			       g_akeys_str[DVT_FAKE_CSUM_AKEY_SV]);
	assert_success(ddb_run_csum_dump(&ctx, &opt));
	rc = snprintf(buf, sizeof(buf), "^No checksum at AKEY:[[:blank:]].+[[:blank:]]%s$", path);
	assert_true(rc > 0 && rc < sizeof(buf));
	assert_regex_match(dvt_fake_print_buffer, buf);
	dvt_fake_print_reset();

	/* with csum info, DAOS_EPOCH_MAX returns the epoch-2 (latest) checksum */
	csum_test_sv_path_init(path, sizeof(path), &g_oids[DVT_FAKE_CSUM_OID_VALID],
			       g_akeys_str[DVT_FAKE_CSUM_AKEY_SV]);
	assert_success(ddb_run_csum_dump(&ctx, &opt));
	assert_string_contains(dvt_fake_print_buffer, "Epoch: 2");
	memcpy(buf, regex_prf, strlen(regex_prf));
	ci = csum_ctx->dct_sv_ics[1]->ic_data;
	csumbuf_dump(buf + strlen(regex_prf), ci_idx2csum(ci, 0), ci->cs_len);
	assert_string_contains(dvt_fake_print_buffer, buf);
	dvt_fake_print_reset();

	/* with csum info, epoch 1 returns the epoch-1 checksum */
	opt.epoch = 1;
	assert_success(ddb_run_csum_dump(&ctx, &opt));
	assert_string_contains(dvt_fake_print_buffer, "Epoch: 1");
	memcpy(buf, regex_prf, strlen(regex_prf));
	ci = csum_ctx->dct_sv_ics[0]->ic_data;
	csumbuf_dump(buf + strlen(regex_prf), ci_idx2csum(ci, 0), ci->cs_len);
	assert_string_contains(dvt_fake_print_buffer, buf);
	dvt_fake_print_reset();
}

static int
csum_sv_fake_write_file(const char *dst_path, d_iov_t *contents)
{
	struct dcs_csum_info *ci;

	assert_string_equal(dst_path, mock_ptr_type(const char *));

	ci = mock_ptr_type(struct dcs_csum_info *);
	assert_true(contents->iov_len == ci->cs_buf_len);
	assert_true(memcmp(contents->iov_buf, ci_idx2csum(ci, 0), ci->cs_buf_len) == 0);

	return mock();
}

static void
write_csum_sv_tests(void **state)
{
	char                    *path_dst = "/tmp/write_csum_sv_test_output.dat";
	struct dt_vos_pool_ctx  *tctx     = *state;
	struct dt_csum_ctx      *csum_ctx = tctx->dvt_extra;
	struct ddb_ctx           ctx      = {0};
	struct csum_dump_options opt      = {0};
	char                     path[128];
	char                     buf[256];
	int                      rc;

	ctx.dc_poh                     = tctx->dvt_poh;
	ctx.dc_io_ft.ddb_print_error   = dvt_fake_print;
	ctx.dc_io_ft.ddb_print_message = dvt_fake_print;
	ctx.dc_io_ft.ddb_write_file    = csum_sv_fake_write_file;
	ctx.dc_write_mode              = false;

	opt.path  = path;
	opt.epoch = DAOS_EPOCH_MAX;
	opt.dst   = path_dst;

	/* no csum info */
	csum_test_sv_path_init(path, sizeof(path), &g_oids[DVT_FAKE_CSUM_OID_NONE],
			       g_akeys_str[DVT_FAKE_CSUM_AKEY_SV]);
	assert_success(ddb_run_csum_dump(&ctx, &opt));
	rc = snprintf(buf, sizeof(buf), "^No checksum at AKEY:[[:blank:]].+[[:blank:]]%s$", path);
	assert_true(rc > 0 && rc < sizeof(buf));
	assert_regex_match(dvt_fake_print_buffer, buf);
	dvt_fake_print_reset();

	/* with csum info, DAOS_EPOCH_MAX returns the epoch-2 (latest) checksum */
	csum_test_sv_path_init(path, sizeof(path), &g_oids[DVT_FAKE_CSUM_OID_VALID],
			       g_akeys_str[DVT_FAKE_CSUM_AKEY_SV]);
	will_return(csum_sv_fake_write_file, path_dst);
	will_return(csum_sv_fake_write_file, csum_ctx->dct_sv_ics[1]->ic_data);
	will_return(csum_sv_fake_write_file, 0);
	assert_success(ddb_run_csum_dump(&ctx, &opt));
	assert_string_contains(dvt_fake_print_buffer, "Dumping checksum");
	assert_string_contains(dvt_fake_print_buffer, "epoch: 2");
	dvt_fake_print_reset();

	/* with csum info, epoch 1 returns the epoch-1 checksum */
	opt.epoch = 1;
	will_return(csum_sv_fake_write_file, path_dst);
	will_return(csum_sv_fake_write_file, csum_ctx->dct_sv_ics[0]->ic_data);
	will_return(csum_sv_fake_write_file, 0);
	assert_success(ddb_run_csum_dump(&ctx, &opt));
	assert_string_contains(dvt_fake_print_buffer, "Dumping checksum");
	assert_string_contains(dvt_fake_print_buffer, "epoch: 1");
	dvt_fake_print_reset();
}

static void
csum_test_recx_path_init(char *path, size_t path_size, const daos_unit_oid_t *oid, const char *akey,
			 const daos_recx_t *recx)
{
	int rc;

	rc = snprintf(path, path_size, "/%s/" DF_UOID "/%s/%s/{" DF_U64 "-" DF_U64 "}",
		      g_csum_uuid_str, DP_UOID(*oid), g_dkeys_str[0], akey, recx->rx_idx,
		      recx->rx_idx + recx->rx_nr - 1);
	if (rc < 0 || rc >= path_size)
		fail_msg("path buffer too small");
}

/*
 * Build the exact "- Record Indexes: ..." line printed by csum_dump for the extent \a recx of
 * records of size 1 written at \a epoch, followed by one of the two layouts:
 * (a) all the chunk checksums of the write-time checksum info \a ci when dumping to the screen
 * (b) nothing when \a ci is NULL (dumping to a file).
 */
static void
csum_test_recx_line_init(char *line, size_t line_size, const daos_recx_t *recx, daos_epoch_t epoch,
			 struct dcs_csum_info *ci)
{
	size_t line_len;
	size_t len;
	int    idx;

	line_len =
	    snprintf(line, line_size,
		     "- Record Indexes: {" DF_U64 "-" DF_U64 "}, Record Size: 1, Epoch: " DF_U64,
		     recx->rx_idx, recx->rx_idx + recx->rx_nr - 1, epoch);
	assert_true(line_len > 0 && line_len < line_size);

	for (idx = 0; ci != NULL && idx < ci->cs_nr; idx++) {
		len = snprintf(line + line_len, line_size - line_len, "%s0x",
			       idx == 0 ? ", Checksum Value(s): " : ", ");
		assert_true(len > 0 && len < line_size - line_len);
		line_len += len;
		assert_true(line_len + 2 * ci->cs_len < line_size);
		csumbuf_dump(line + line_len, ci_idx2csum(ci, idx), ci->cs_len);
		line_len += 2 * ci->cs_len;
	}

	len = snprintf(line + line_len, line_size - line_len, "\n");
	assert_true(len > 0 && len < line_size - line_len);
}

static int
printed_count(const char *substr)
{
	const char *buf   = dvt_fake_print_buffer;
	int         count = 0;
	size_t      substr_len;

	substr_len = strlen(substr);
	while ((buf = strstr(buf, substr)) != NULL) {
		count++;
		buf += substr_len;
	}

	return count;
}

static void
print_csum_recx_tests(void **state)
{
	struct dt_vos_pool_ctx  *tctx     = *state;
	struct dt_csum_ctx      *csum_ctx = tctx->dvt_extra;
	struct ddb_ctx           ctx      = {0};
	struct csum_dump_options opt      = {0};
	uint64_t                 size     = csum_ctx->dct_recx_size;
	daos_recx_t              recxs[]  = {
            {.rx_idx = 0, .rx_nr = size},
            {.rx_idx = 0, .rx_nr = size / 2},
            {.rx_idx = size / 2, .rx_nr = size},
        };
	struct dcs_iod_csums   **part_ics;
	char                     path[128]   = {0};
	char                     buf[2][256] = {0};
	int                      rc;

	ctx.dc_poh                     = tctx->dvt_poh;
	ctx.dc_io_ft.ddb_print_error   = dvt_fake_print;
	ctx.dc_io_ft.ddb_print_message = dvt_fake_print;
	ctx.dc_write_mode              = false;

	opt.path  = path;
	opt.epoch = DAOS_EPOCH_MAX;

	/* no csum info */
	csum_test_recx_path_init(path, sizeof(path), &g_oids[DVT_FAKE_CSUM_OID_NONE],
				 g_akeys_str[DVT_FAKE_CSUM_AKEY_RECX], &recxs[0]);
	assert_success(ddb_run_csum_dump(&ctx, &opt));
	rc = snprintf(buf[0], sizeof(buf[0]), "^No checksum at RECX:[[:blank:]].+$");
	assert_true(rc > 0 && rc < sizeof(buf[0]));
	assert_regex_match(dvt_fake_print_buffer, buf[0]);
	dvt_fake_print_reset();

	/* oid    = [0, S)@1, [S/2, 3S/2)@2
	 * recx   = [0, S)@DAOS_EPOCH_MAX
	 * result = [0, S)@1, [S/2, 3S/2)@2 */
	csum_test_recx_path_init(path, sizeof(path), &g_oids[DVT_FAKE_CSUM_OID_VALID],
				 g_akeys_str[DVT_FAKE_CSUM_AKEY_RECX], &recxs[0]);
	assert_success(ddb_run_csum_dump(&ctx, &opt));
	assert_int_equal(printed_count("- Record Indexes: "), DVT_FAKE_RECX_COUNT);
	csum_test_recx_line_init(buf[0], sizeof(buf[0]), &recxs[0], 1,
				 csum_ctx->dct_recx_ics[0]->ic_data);
	csum_test_recx_line_init(buf[1], sizeof(buf[1]), &recxs[2], 2,
				 csum_ctx->dct_recx_ics[1]->ic_data);
	assert_strings_in_order(dvt_fake_print_buffer, buf[0], buf[1]);
	dvt_fake_print_reset();

	/* oid    = [0, S)@1, [0, S/2)@2
	 * recx   = [0, S)@DAOS_EPOCH_MAX
	 * result = [0, S/2)@2, [0, S)@1 */
	part_ics = csum_ctx->dct_part_ics[DVT_FAKE_PART_ICS_IDX(DVT_FAKE_PART_OID_VALID)];
	csum_test_recx_path_init(path, sizeof(path), &g_oids[DVT_FAKE_PART_OID_VALID],
				 g_akeys_str[DVT_FAKE_CSUM_AKEY_RECX], &recxs[0]);
	assert_success(ddb_run_csum_dump(&ctx, &opt));
	assert_int_equal(printed_count("- Record Indexes: "), DVT_FAKE_PART_RECX_COUNT);
	csum_test_recx_line_init(buf[0], sizeof(buf[0]), &recxs[0], 1,
				 part_ics[DVT_FAKE_PART_RECX_A]->ic_data);
	csum_test_recx_line_init(buf[1], sizeof(buf[1]), &recxs[1], 2,
				 part_ics[DVT_FAKE_PART_RECX_B]->ic_data);
	assert_strings_in_order(dvt_fake_print_buffer, buf[1], buf[0]);
	dvt_fake_print_reset();

	/* oid    = [0, S)@1, [S/2, 3S/2)@2
	 * recx   = [S/2, 3S/2)@1
	 * result = [0, S)@1 */
	opt.epoch = 1;
	csum_test_recx_path_init(path, sizeof(path), &g_oids[DVT_FAKE_CSUM_OID_VALID],
				 g_akeys_str[DVT_FAKE_CSUM_AKEY_RECX], &recxs[2]);
	assert_success(ddb_run_csum_dump(&ctx, &opt));
	assert_int_equal(printed_count("- Record Indexes: "), 1);
	csum_test_recx_line_init(buf[0], sizeof(buf[0]), &recxs[0], 1,
				 csum_ctx->dct_recx_ics[0]->ic_data);
	assert_printed_contains(buf[0]);
	dvt_fake_print_reset();
}

static int
csum_recx_fake_write_file(const char *dst_path, d_iov_t *contents)
{
	uint8_t              *buf;
	uint8_t              *end;
	struct dcs_csum_info *ci;

	assert_string_equal(dst_path, mock_ptr_type(const char *));

	buf = (uint8_t *)contents->iov_buf;
	end = buf + contents->iov_len;
	while ((ci = mock_ptr_type(struct dcs_csum_info *)) != NULL) {
		int idx;

		for (idx = 0; idx < ci->cs_nr; ++idx) {
			assert_true(buf + ci->cs_len <= end);
			assert_memory_equal(buf, ci_idx2csum(ci, idx), ci->cs_len);
			buf += ci->cs_len;
		}
	}
	assert_ptr_equal(buf, end);

	return mock();
}

static void
write_csum_recx_tests(void **state)
{
	char                    *path_dst = "/tmp/write_csum_recx_test_output.dat";
	struct dt_vos_pool_ctx  *tctx     = *state;
	struct dt_csum_ctx      *csum_ctx = tctx->dvt_extra;
	struct ddb_ctx           ctx      = {0};
	struct csum_dump_options opt      = {0};
	uint64_t                 size     = csum_ctx->dct_recx_size;
	daos_recx_t              recxs[]  = {
            {.rx_idx = 0, .rx_nr = size},
            {.rx_idx = 0, .rx_nr = size / 2},
            {.rx_idx = size / 2, .rx_nr = size},
        };
	struct dcs_iod_csums   **part_ics;
	char                     path[128]   = {0};
	char                     buf[2][256] = {0};
	int                      i;
	int                      rc;

	ctx.dc_poh                     = tctx->dvt_poh;
	ctx.dc_io_ft.ddb_print_error   = dvt_fake_print;
	ctx.dc_io_ft.ddb_print_message = dvt_fake_print;
	ctx.dc_io_ft.ddb_write_file    = csum_recx_fake_write_file;
	ctx.dc_write_mode              = false;

	opt.path  = path;
	opt.epoch = DAOS_EPOCH_MAX;
	opt.dst   = path_dst;

	/* no csum info */
	csum_test_recx_path_init(path, sizeof(path), &g_oids[DVT_FAKE_CSUM_OID_NONE],
				 g_akeys_str[DVT_FAKE_CSUM_AKEY_RECX], &recxs[0]);
	assert_success(ddb_run_csum_dump(&ctx, &opt));
	rc = snprintf(buf[0], sizeof(buf[0]), "^No checksum at RECX:[[:blank:]].+$");
	assert_true(rc > 0 && rc < sizeof(buf[0]));
	assert_regex_match(dvt_fake_print_buffer, buf[0]);
	dvt_fake_print_reset();

	/* oid    = [0, S)@1, [S/2, 3S/2)@2
	 * recx   = [0, S)@DAOS_EPOCH_MAX
	 * result = [0, S)@1, [S/2, 3S/2)@2 */
	csum_test_recx_path_init(path, sizeof(path), &g_oids[DVT_FAKE_CSUM_OID_VALID],
				 g_akeys_str[DVT_FAKE_CSUM_AKEY_RECX], &recxs[0]);
	will_return(csum_recx_fake_write_file, path_dst);
	for (i = 0; i < DVT_FAKE_RECX_COUNT; i++)
		will_return(csum_recx_fake_write_file, csum_ctx->dct_recx_ics[i]->ic_data);
	will_return(csum_recx_fake_write_file, NULL);
	will_return(csum_recx_fake_write_file, -DER_SUCCESS);
	assert_success(ddb_run_csum_dump(&ctx, &opt));
	assert_printed_contains("Dumping checksum");
	assert_int_equal(printed_count("- Record Indexes: "), DVT_FAKE_RECX_COUNT);
	csum_test_recx_line_init(buf[0], sizeof(buf[0]), &recxs[0], 1, NULL);
	csum_test_recx_line_init(buf[1], sizeof(buf[1]), &recxs[2], 2, NULL);
	assert_strings_in_order(dvt_fake_print_buffer, buf[0], buf[1]);
	dvt_fake_print_reset();

	/* oid    = [0, S)@1, [0, S/2)@2
	 * recx   = [0, S)@DAOS_EPOCH_MAX
	 * result = [0, S/2)@2, [0, S)@1 (the file holds the checksums in that order too) */
	part_ics = csum_ctx->dct_part_ics[DVT_FAKE_PART_ICS_IDX(DVT_FAKE_PART_OID_VALID)];
	csum_test_recx_path_init(path, sizeof(path), &g_oids[DVT_FAKE_PART_OID_VALID],
				 g_akeys_str[DVT_FAKE_CSUM_AKEY_RECX], &recxs[0]);
	will_return(csum_recx_fake_write_file, path_dst);
	will_return(csum_recx_fake_write_file, part_ics[DVT_FAKE_PART_RECX_B]->ic_data);
	will_return(csum_recx_fake_write_file, part_ics[DVT_FAKE_PART_RECX_A]->ic_data);
	will_return(csum_recx_fake_write_file, NULL);
	will_return(csum_recx_fake_write_file, -DER_SUCCESS);
	assert_success(ddb_run_csum_dump(&ctx, &opt));
	assert_printed_contains("Dumping checksum");
	assert_int_equal(printed_count("- Record Indexes: "), DVT_FAKE_PART_RECX_COUNT);
	csum_test_recx_line_init(buf[0], sizeof(buf[0]), &recxs[0], 1, NULL);
	csum_test_recx_line_init(buf[1], sizeof(buf[1]), &recxs[1], 2, NULL);
	assert_strings_in_order(dvt_fake_print_buffer, buf[1], buf[0]);
	dvt_fake_print_reset();

	/* oid    = [0, S)@1, [S/2, 3S/2)@2
	 * recx   = [S/2, 3S/2)@1
	 * result = [0, S)@1 */
	opt.epoch = 1;
	csum_test_recx_path_init(path, sizeof(path), &g_oids[DVT_FAKE_CSUM_OID_VALID],
				 g_akeys_str[DVT_FAKE_CSUM_AKEY_RECX], &recxs[2]);
	will_return(csum_recx_fake_write_file, path_dst);
	will_return(csum_recx_fake_write_file, csum_ctx->dct_recx_ics[0]->ic_data);
	will_return(csum_recx_fake_write_file, NULL);
	will_return(csum_recx_fake_write_file, -DER_SUCCESS);
	assert_success(ddb_run_csum_dump(&ctx, &opt));
	assert_printed_contains("Dumping checksum");
	assert_int_equal(printed_count("- Record Indexes: "), 1);
	csum_test_recx_line_init(buf[0], sizeof(buf[0]), &recxs[0], 1, NULL);
	assert_printed_contains(buf[0]);
	dvt_fake_print_reset();
}

static void
print_csum_recx_minor_tests(void **state)
{
	struct dt_vos_pool_ctx  *tctx     = *state;
	struct dt_csum_ctx      *csum_ctx = tctx->dvt_extra;
	struct ddb_ctx           ctx      = {0};
	struct csum_dump_options opt      = {0};
	const uint64_t           size     = csum_ctx->dct_recx_size;
	const uint64_t           chunk    = csum_ctx->dct_chunk_size;
	struct dcs_iod_csums   **ics;
	daos_recx_t              a;
	daos_recx_t              b;
	char                     path[128]   = {0};
	char                     line_a[512] = {0};
	char                     line_b[512] = {0};

	ctx.dc_poh                     = tctx->dvt_poh;
	ctx.dc_io_ft.ddb_print_error   = dvt_fake_print;
	ctx.dc_io_ft.ddb_print_message = dvt_fake_print;
	ctx.dc_write_mode              = false;

	opt.path  = path;
	opt.epoch = DAOS_EPOCH_MAX;

	/* HEAD: A=[0, S)@10.1, B=[0, S/2)@10.2 -> {B, A} */
	a   = (daos_recx_t){.rx_idx = 0, .rx_nr = size};
	b   = (daos_recx_t){.rx_idx = 0, .rx_nr = size / 2};
	ics = csum_ctx->dct_minor_ics[DVT_FAKE_MINOR_ICS_IDX(DVT_FAKE_MINOR_OID_HEAD)];
	csum_test_recx_path_init(path, sizeof(path), &g_oids[DVT_FAKE_MINOR_OID_HEAD],
				 g_akeys_str[DVT_FAKE_CSUM_AKEY_RECX], &a);
	assert_success(ddb_run_csum_dump(&ctx, &opt));
	assert_int_equal(printed_count("- Record Indexes: "), 2);
	csum_test_recx_line_init(line_a, sizeof(line_a), &a, DVT_FAKE_MAJOR_EPOCH, ics[0]->ic_data);
	csum_test_recx_line_init(line_b, sizeof(line_b), &b, DVT_FAKE_MAJOR_EPOCH, ics[1]->ic_data);
	assert_strings_in_order(dvt_fake_print_buffer, line_b, line_a);
	dvt_fake_print_reset();

	/* MIDDLE: A=[0, 3C)@10.1, B=[C, 2C)@10.2 -> {A, B, A}: A once per visible piece */
	a   = (daos_recx_t){.rx_idx = 0, .rx_nr = 3 * chunk};
	b   = (daos_recx_t){.rx_idx = chunk, .rx_nr = chunk};
	ics = csum_ctx->dct_minor_ics[DVT_FAKE_MINOR_ICS_IDX(DVT_FAKE_MINOR_OID_MIDDLE)];
	csum_test_recx_path_init(path, sizeof(path), &g_oids[DVT_FAKE_MINOR_OID_MIDDLE],
				 g_akeys_str[DVT_FAKE_CSUM_AKEY_RECX], &a);
	assert_success(ddb_run_csum_dump(&ctx, &opt));
	assert_int_equal(printed_count("- Record Indexes: "), 3);
	csum_test_recx_line_init(line_a, sizeof(line_a), &a, DVT_FAKE_MAJOR_EPOCH, ics[0]->ic_data);
	csum_test_recx_line_init(line_b, sizeof(line_b), &b, DVT_FAKE_MAJOR_EPOCH, ics[1]->ic_data);
	assert_strings_in_order(dvt_fake_print_buffer, line_a, line_b, line_a);
	dvt_fake_print_reset();

	/* CHUNK: A=[0, S)@10.1, B=[C/4, C/2)@10.2 -> {A, B, A} */
	a   = (daos_recx_t){.rx_idx = 0, .rx_nr = size};
	b   = (daos_recx_t){.rx_idx = chunk / 4, .rx_nr = chunk / 4};
	ics = csum_ctx->dct_minor_ics[DVT_FAKE_MINOR_ICS_IDX(DVT_FAKE_MINOR_OID_CHUNK)];
	csum_test_recx_path_init(path, sizeof(path), &g_oids[DVT_FAKE_MINOR_OID_CHUNK],
				 g_akeys_str[DVT_FAKE_CSUM_AKEY_RECX], &a);
	assert_success(ddb_run_csum_dump(&ctx, &opt));
	assert_int_equal(printed_count("- Record Indexes: "), 3);
	csum_test_recx_line_init(line_a, sizeof(line_a), &a, DVT_FAKE_MAJOR_EPOCH, ics[0]->ic_data);
	csum_test_recx_line_init(line_b, sizeof(line_b), &b, DVT_FAKE_MAJOR_EPOCH, ics[1]->ic_data);
	assert_strings_in_order(dvt_fake_print_buffer, line_a, line_b, line_a);
	dvt_fake_print_reset();

	/* HIDDEN: B=[0, S/2)@10.1, A=[0, S)@10.2 -> {A}: B is entirely hidden by A */
	a   = (daos_recx_t){.rx_idx = 0, .rx_nr = size};
	ics = csum_ctx->dct_minor_ics[DVT_FAKE_MINOR_ICS_IDX(DVT_FAKE_MINOR_OID_HIDDEN)];
	csum_test_recx_path_init(path, sizeof(path), &g_oids[DVT_FAKE_MINOR_OID_HIDDEN],
				 g_akeys_str[DVT_FAKE_CSUM_AKEY_RECX], &a);
	assert_success(ddb_run_csum_dump(&ctx, &opt));
	assert_int_equal(printed_count("- Record Indexes: "), 1);
	csum_test_recx_line_init(line_a, sizeof(line_a), &a, DVT_FAKE_MAJOR_EPOCH, ics[1]->ic_data);
	assert_printed_contains(line_a);
	dvt_fake_print_reset();

	/* HIDDEN at the major epoch: it alone selects the writes -> {A} */
	opt.epoch = DVT_FAKE_MAJOR_EPOCH;
	a         = (daos_recx_t){.rx_idx = 0, .rx_nr = size};
	ics       = csum_ctx->dct_minor_ics[DVT_FAKE_MINOR_ICS_IDX(DVT_FAKE_MINOR_OID_HIDDEN)];
	csum_test_recx_path_init(path, sizeof(path), &g_oids[DVT_FAKE_MINOR_OID_HIDDEN],
				 g_akeys_str[DVT_FAKE_CSUM_AKEY_RECX], &a);
	assert_success(ddb_run_csum_dump(&ctx, &opt));
	assert_int_equal(printed_count("- Record Indexes: "), 1);
	csum_test_recx_line_init(line_a, sizeof(line_a), &a, DVT_FAKE_MAJOR_EPOCH, ics[1]->ic_data);
	assert_printed_contains(line_a);
	dvt_fake_print_reset();

	/* HEAD before the major epoch: nothing is visible */
	opt.epoch = DVT_FAKE_MAJOR_EPOCH - 1;
	a         = (daos_recx_t){.rx_idx = 0, .rx_nr = size};
	csum_test_recx_path_init(path, sizeof(path), &g_oids[DVT_FAKE_MINOR_OID_HEAD],
				 g_akeys_str[DVT_FAKE_CSUM_AKEY_RECX], &a);
	assert_success(ddb_run_csum_dump(&ctx, &opt));
	assert_printed_contains("No checksum at RECX:");
	assert_int_equal(printed_count("- Record Indexes: "), 0);
	dvt_fake_print_reset();
}

static void
write_csum_recx_minor_tests(void **state)
{
	char                    *path_dst = "/tmp/write_csum_recx_minor_test_output.dat";
	struct dt_vos_pool_ctx  *tctx     = *state;
	struct dt_csum_ctx      *csum_ctx = tctx->dvt_extra;
	struct ddb_ctx           ctx      = {0};
	struct csum_dump_options opt      = {0};
	const uint64_t           size     = csum_ctx->dct_recx_size;
	const uint64_t           chunk    = csum_ctx->dct_chunk_size;
	struct dcs_iod_csums   **ics;
	daos_recx_t              a;
	daos_recx_t              b;
	char                     path[128]   = {0};
	char                     line_a[512] = {0};
	char                     line_b[512] = {0};

	ctx.dc_poh                     = tctx->dvt_poh;
	ctx.dc_io_ft.ddb_print_error   = dvt_fake_print;
	ctx.dc_io_ft.ddb_print_message = dvt_fake_print;
	ctx.dc_io_ft.ddb_write_file    = csum_recx_fake_write_file;
	ctx.dc_write_mode              = false;

	opt.path  = path;
	opt.epoch = DAOS_EPOCH_MAX;
	opt.dst   = path_dst;

	/* HEAD: A=[0, S)@10.1, B=[0, S/2)@10.2 -> {B, A} */
	a   = (daos_recx_t){.rx_idx = 0, .rx_nr = size};
	b   = (daos_recx_t){.rx_idx = 0, .rx_nr = size / 2};
	ics = csum_ctx->dct_minor_ics[DVT_FAKE_MINOR_ICS_IDX(DVT_FAKE_MINOR_OID_HEAD)];
	csum_test_recx_path_init(path, sizeof(path), &g_oids[DVT_FAKE_MINOR_OID_HEAD],
				 g_akeys_str[DVT_FAKE_CSUM_AKEY_RECX], &a);
	will_return(csum_recx_fake_write_file, path_dst);
	will_return(csum_recx_fake_write_file, ics[1]->ic_data);
	will_return(csum_recx_fake_write_file, ics[0]->ic_data);
	will_return(csum_recx_fake_write_file, NULL);
	will_return(csum_recx_fake_write_file, -DER_SUCCESS);
	assert_success(ddb_run_csum_dump(&ctx, &opt));
	assert_printed_contains("Dumping checksum");
	assert_int_equal(printed_count("- Record Indexes: "), 2);
	csum_test_recx_line_init(line_a, sizeof(line_a), &a, DVT_FAKE_MAJOR_EPOCH, NULL);
	csum_test_recx_line_init(line_b, sizeof(line_b), &b, DVT_FAKE_MAJOR_EPOCH, NULL);
	assert_strings_in_order(dvt_fake_print_buffer, line_b, line_a);
	dvt_fake_print_reset();

	/* MIDDLE: A=[0, 3C)@10.1, B=[C, 2C)@10.2 -> {A, B, A}: A once per visible piece */
	a   = (daos_recx_t){.rx_idx = 0, .rx_nr = 3 * chunk};
	b   = (daos_recx_t){.rx_idx = chunk, .rx_nr = chunk};
	ics = csum_ctx->dct_minor_ics[DVT_FAKE_MINOR_ICS_IDX(DVT_FAKE_MINOR_OID_MIDDLE)];
	csum_test_recx_path_init(path, sizeof(path), &g_oids[DVT_FAKE_MINOR_OID_MIDDLE],
				 g_akeys_str[DVT_FAKE_CSUM_AKEY_RECX], &a);
	will_return(csum_recx_fake_write_file, path_dst);
	will_return(csum_recx_fake_write_file, ics[0]->ic_data);
	will_return(csum_recx_fake_write_file, ics[1]->ic_data);
	will_return(csum_recx_fake_write_file, ics[0]->ic_data);
	will_return(csum_recx_fake_write_file, NULL);
	will_return(csum_recx_fake_write_file, -DER_SUCCESS);
	assert_success(ddb_run_csum_dump(&ctx, &opt));
	assert_printed_contains("Dumping checksum");
	assert_int_equal(printed_count("- Record Indexes: "), 3);
	csum_test_recx_line_init(line_a, sizeof(line_a), &a, DVT_FAKE_MAJOR_EPOCH, NULL);
	csum_test_recx_line_init(line_b, sizeof(line_b), &b, DVT_FAKE_MAJOR_EPOCH, NULL);
	assert_strings_in_order(dvt_fake_print_buffer, line_a, line_b, line_a);
	dvt_fake_print_reset();

	/* CHUNK: A=[0, S)@10.1, B=[C/4, C/2)@10.2 -> {A, B, A} */
	a   = (daos_recx_t){.rx_idx = 0, .rx_nr = size};
	b   = (daos_recx_t){.rx_idx = chunk / 4, .rx_nr = chunk / 4};
	ics = csum_ctx->dct_minor_ics[DVT_FAKE_MINOR_ICS_IDX(DVT_FAKE_MINOR_OID_CHUNK)];
	csum_test_recx_path_init(path, sizeof(path), &g_oids[DVT_FAKE_MINOR_OID_CHUNK],
				 g_akeys_str[DVT_FAKE_CSUM_AKEY_RECX], &a);
	will_return(csum_recx_fake_write_file, path_dst);
	will_return(csum_recx_fake_write_file, ics[0]->ic_data);
	will_return(csum_recx_fake_write_file, ics[1]->ic_data);
	will_return(csum_recx_fake_write_file, ics[0]->ic_data);
	will_return(csum_recx_fake_write_file, NULL);
	will_return(csum_recx_fake_write_file, -DER_SUCCESS);
	assert_success(ddb_run_csum_dump(&ctx, &opt));
	assert_printed_contains("Dumping checksum");
	assert_int_equal(printed_count("- Record Indexes: "), 3);
	csum_test_recx_line_init(line_a, sizeof(line_a), &a, DVT_FAKE_MAJOR_EPOCH, NULL);
	csum_test_recx_line_init(line_b, sizeof(line_b), &b, DVT_FAKE_MAJOR_EPOCH, NULL);
	assert_strings_in_order(dvt_fake_print_buffer, line_a, line_b, line_a);
	dvt_fake_print_reset();

	/* HIDDEN: B=[0, S/2)@10.1, A=[0, S)@10.2 -> {A}: B is entirely hidden by A */
	a   = (daos_recx_t){.rx_idx = 0, .rx_nr = size};
	ics = csum_ctx->dct_minor_ics[DVT_FAKE_MINOR_ICS_IDX(DVT_FAKE_MINOR_OID_HIDDEN)];
	csum_test_recx_path_init(path, sizeof(path), &g_oids[DVT_FAKE_MINOR_OID_HIDDEN],
				 g_akeys_str[DVT_FAKE_CSUM_AKEY_RECX], &a);
	will_return(csum_recx_fake_write_file, path_dst);
	will_return(csum_recx_fake_write_file, ics[1]->ic_data);
	will_return(csum_recx_fake_write_file, NULL);
	will_return(csum_recx_fake_write_file, -DER_SUCCESS);
	assert_success(ddb_run_csum_dump(&ctx, &opt));
	assert_printed_contains("Dumping checksum");
	assert_int_equal(printed_count("- Record Indexes: "), 1);
	csum_test_recx_line_init(line_a, sizeof(line_a), &a, DVT_FAKE_MAJOR_EPOCH, NULL);
	assert_printed_contains(line_a);
	dvt_fake_print_reset();

	/* HIDDEN at the major epoch: it alone selects the writes -> {A} */
	opt.epoch = DVT_FAKE_MAJOR_EPOCH;
	a         = (daos_recx_t){.rx_idx = 0, .rx_nr = size};
	ics       = csum_ctx->dct_minor_ics[DVT_FAKE_MINOR_ICS_IDX(DVT_FAKE_MINOR_OID_HIDDEN)];
	csum_test_recx_path_init(path, sizeof(path), &g_oids[DVT_FAKE_MINOR_OID_HIDDEN],
				 g_akeys_str[DVT_FAKE_CSUM_AKEY_RECX], &a);
	will_return(csum_recx_fake_write_file, path_dst);
	will_return(csum_recx_fake_write_file, ics[1]->ic_data);
	will_return(csum_recx_fake_write_file, NULL);
	will_return(csum_recx_fake_write_file, -DER_SUCCESS);
	assert_success(ddb_run_csum_dump(&ctx, &opt));
	assert_printed_contains("Dumping checksum");
	assert_int_equal(printed_count("- Record Indexes: "), 1);
	csum_test_recx_line_init(line_a, sizeof(line_a), &a, DVT_FAKE_MAJOR_EPOCH, NULL);
	assert_printed_contains(line_a);
	dvt_fake_print_reset();
}

/*
 * Build the "- Record Indexes: ..." line csum_check prints for an extent, without its newline.
 *
 * Arguments:
 * - line:      buffer the line is built in.
 * - line_size: size of line.
 * - recx:      extent of records of size 1 (rx_idx = first index, rx_nr = count).
 * - epoch:     epoch the extent was written at.
 * - ci:        checksum info whose checksums are printed after the epoch, NULL for none.
 * - state:     "OK" or "NOK", printed as ", State: <state>", NULL for none.
 */
static void
csum_test_recx_check_line_init(char *line, size_t line_size, const daos_recx_t *recx,
			       daos_epoch_t epoch, struct dcs_csum_info *ci, const char *state)
{
	size_t line_len;
	size_t len;

	csum_test_recx_line_init(line, line_size, recx, epoch, ci);
	line_len = strnlen(line, line_size);
	assert_true(line_len > 0 && line_len < line_size && line[line_len - 1] == '\n');
	line[--line_len] = '\0';

	if (state == NULL)
		return;

	len = snprintf(line + line_len, line_size - line_len, ", State: %s", state);
	assert_true(len > 0 && len < line_size - line_len);
}

static void
csum_check_error_tests(void **state)
{
	char                     *path_invalid = "foo";
	struct dt_vos_pool_ctx   *tctx         = *state;
	struct ddb_ctx            ctx          = {0};
	struct csum_check_options opt          = {0};
	char                      path[128];
	int                       rc;

	ctx.dc_poh                     = tctx->dvt_poh;
	ctx.dc_io_ft.ddb_print_error   = dvt_fake_print;
	ctx.dc_io_ft.ddb_print_message = dvt_fake_print;
	ctx.dc_write_mode              = false;

	/* no path */
	rc = ddb_run_csum_check(&ctx, &opt);
	assert_rc_equal(-DER_INVAL, rc);
	assert_string_contains(dvt_fake_print_buffer, "A VOS path to check is required.");
	dvt_fake_print_reset();

	/* invalid path */
	opt.path = &path_invalid[0];
	rc       = ddb_run_csum_check(&ctx, &opt);
	assert_rc_equal(-DER_INVAL, rc);
	assert_string_contains(dvt_fake_print_buffer, "Container is invalid");
	dvt_fake_print_reset();

	/* array akey without extent: incomplete path */
	opt.path = path;
	csum_test_sv_path_init(path, sizeof(path), &g_oids[DVT_FAKE_CSUM_OID_VALID],
			       g_akeys_str[DVT_FAKE_CSUM_AKEY_RECX]);
	rc = ddb_run_csum_check(&ctx, &opt);
	assert_rc_equal(-DDBER_INCOMPLETE_PATH_VALUE, rc);
	assert_string_contains(dvt_fake_print_buffer, "is incomplete");
	dvt_fake_print_reset();

	/* unknown akey: the path fails to verify once its keys were set, nothing must leak */
	csum_test_sv_path_init(path, sizeof(path), &g_oids[DVT_FAKE_CSUM_OID_VALID],
			       "no-such-akey");
	rc = ddb_run_csum_check(&ctx, &opt);
	assert_rc_equal(-DER_INVAL, rc);
	assert_string_contains(dvt_fake_print_buffer, "AKEY is invalid");
	dvt_fake_print_reset();

	/* bad recx: the path fails to parse once its keys were set, nothing must leak */
	opt.path = "/[0]/[0]/dkey-1/akey-1/zzz";
	rc       = ddb_run_csum_check(&ctx, &opt);
	assert_rc_equal(-DER_INVAL, rc);
	assert_string_contains(dvt_fake_print_buffer, "RECX is invalid");
	dvt_fake_print_reset();

	/* closed pool */
	ctx.dc_poh = DAOS_HDL_INVAL;
	rc         = ddb_run_csum_check(&ctx, &opt);
	assert_rc_equal(-DER_NO_HDL, rc);
	assert_string_contains(dvt_fake_print_buffer, "Cannot operate on a closed pool");
	dvt_fake_print_reset();
}

static void
check_csum_sv_tests(void **state)
{
	struct dt_vos_pool_ctx   *tctx     = *state;
	struct dt_csum_ctx       *csum_ctx = tctx->dvt_extra;
	struct ddb_ctx            ctx      = {0};
	struct csum_check_options opt      = {0};
	char                      path[128];
	char                      buf[256];
	uint8_t                   good_bytes[64];
	struct dcs_csum_info     *ci;
	int                       rc;

	ctx.dc_poh                     = tctx->dvt_poh;
	ctx.dc_io_ft.ddb_print_error   = dvt_fake_print;
	ctx.dc_io_ft.ddb_print_message = dvt_fake_print;
	ctx.dc_write_mode              = false;

	opt.path  = path;
	opt.epoch = DAOS_EPOCH_MAX;

	/* NONE: SV@1 without checksum -> {}: silent, "No checksum at " with --verbose */
	csum_test_sv_path_init(path, sizeof(path), &g_oids[DVT_FAKE_CSUM_OID_NONE],
			       g_akeys_str[DVT_FAKE_CSUM_AKEY_SV]);
	assert_success(ddb_run_csum_check(&ctx, &opt));
	assert_string_equal(dvt_fake_print_buffer, "");
	opt.verbose = true;
	assert_success(ddb_run_csum_check(&ctx, &opt));
	assert_string_contains(dvt_fake_print_buffer, "No checksum at ");
	assert_string_contains(dvt_fake_print_buffer, "OK: no corruption detected.");
	dvt_fake_print_reset();
	opt.verbose = false;

	/* VALID: SV@1, SV@2 -> {SV@2}: silent, State: OK with --verbose */
	csum_test_sv_path_init(path, sizeof(path), &g_oids[DVT_FAKE_CSUM_OID_VALID],
			       g_akeys_str[DVT_FAKE_CSUM_AKEY_SV]);
	assert_success(ddb_run_csum_check(&ctx, &opt));
	assert_string_equal(dvt_fake_print_buffer, "");
	opt.verbose = true;
	assert_success(ddb_run_csum_check(&ctx, &opt));
	assert_string_contains(dvt_fake_print_buffer, "State: OK");
	assert_string_contains(dvt_fake_print_buffer, "OK: no corruption detected.");
	dvt_fake_print_reset();
	opt.verbose = false;

	/* BAD: SV@1 corrupted -> {SV@1}: reported even without --verbose, State: NOK, -DER_CSUM */
	csum_test_sv_path_init(path, sizeof(path), &g_oids[DVT_FAKE_CSUM_OID_BAD],
			       g_akeys_str[DVT_FAKE_CSUM_AKEY_SV]);
	rc = ddb_run_csum_check(&ctx, &opt);
	assert_rc_equal(-DER_CSUM, rc);
	assert_string_contains(dvt_fake_print_buffer, "State: NOK");
	assert_string_contains(dvt_fake_print_buffer, "Data corruption detected");
	/* want: the stored (corrupted) checksum */
	ci = csum_ctx->dct_sv_ic_bad->ic_data;
	strcpy(buf, "Value: 0x");
	csumbuf_dump(buf + strlen(buf), ci_idx2csum(ci, 0), ci->cs_len);
	assert_string_contains(dvt_fake_print_buffer, buf);
	/* got: want with its first byte flipped back */
	memcpy(good_bytes, ci_idx2csum(ci, 0), ci->cs_len);
	good_bytes[0] ^= 0xff;
	strcpy(buf, "(got=0x");
	csumbuf_dump(buf + strlen(buf), good_bytes, ci->cs_len);
	assert_string_contains(dvt_fake_print_buffer, buf);
	dvt_fake_print_reset();
}

static void
check_csum_recx_tests(void **state)
{
	struct dt_vos_pool_ctx   *tctx        = *state;
	struct dt_csum_ctx       *csum_ctx    = tctx->dvt_extra;
	struct ddb_ctx            ctx         = {0};
	struct csum_check_options opt         = {0};
	const uint64_t            size        = csum_ctx->dct_recx_size;
	daos_recx_t               a           = {.rx_idx = 0, .rx_nr = size};
	daos_recx_t               b           = {.rx_idx = size / 2, .rx_nr = size};
	char                      path[128]   = {0};
	char                      line_a[512] = {0};
	char                      line_b[512] = {0};
	uint8_t                   good_bytes[64];
	struct dcs_csum_info     *ci;
	int                       rc;

	ctx.dc_poh                     = tctx->dvt_poh;
	ctx.dc_io_ft.ddb_print_error   = dvt_fake_print;
	ctx.dc_io_ft.ddb_print_message = dvt_fake_print;
	ctx.dc_write_mode              = false;

	opt.path  = path;
	opt.epoch = DAOS_EPOCH_MAX;

	/* NONE, quiet: A=[0, S)@1, B=[S/2, 3S/2)@2 -> {}: silent */
	opt.verbose = false;
	csum_test_recx_path_init(path, sizeof(path), &g_oids[DVT_FAKE_CSUM_OID_NONE],
				 g_akeys_str[DVT_FAKE_CSUM_AKEY_RECX], &a);
	assert_success(ddb_run_csum_check(&ctx, &opt));
	assert_string_equal(dvt_fake_print_buffer, "");

	/* NONE, verbose: A=[0, S)@1, B=[S/2, 3S/2)@2 -> {}: "No checksum at " */
	opt.verbose = true;
	assert_success(ddb_run_csum_check(&ctx, &opt));
	assert_string_contains(dvt_fake_print_buffer, "No checksum at ");
	assert_string_contains(dvt_fake_print_buffer, "OK: no corruption detected.");
	dvt_fake_print_reset();

	/* VALID, quiet: A=[0, S)@1, B=[S/2, 3S/2)@2 -> {A, B}: silent */
	opt.verbose = false;
	csum_test_recx_path_init(path, sizeof(path), &g_oids[DVT_FAKE_CSUM_OID_VALID],
				 g_akeys_str[DVT_FAKE_CSUM_AKEY_RECX], &a);
	assert_success(ddb_run_csum_check(&ctx, &opt));
	assert_string_equal(dvt_fake_print_buffer, "");

	/* VALID, verbose: A=[0, S)@1, B=[S/2, 3S/2)@2 -> {A, B}: "A OK", "B OK", "OK: no..." */
	opt.verbose = true;
	assert_success(ddb_run_csum_check(&ctx, &opt));
	assert_int_equal(printed_count("- Record Indexes: "), DVT_FAKE_RECX_COUNT);
	csum_test_recx_check_line_init(line_a, sizeof(line_a), &a, 1,
				       csum_ctx->dct_recx_ics[0]->ic_data, "OK");
	csum_test_recx_check_line_init(line_b, sizeof(line_b), &b, 2,
				       csum_ctx->dct_recx_ics[1]->ic_data, "OK");
	assert_strings_in_order(dvt_fake_print_buffer, line_a, line_b,
				"OK: no corruption detected.");
	dvt_fake_print_reset();

	/* VALID, verbose, --epoch 1: A=[0, S)@1, B=[S/2, 3S/2)@2 -> {A}: "A OK", "OK: no..." */
	opt.verbose = true;
	opt.epoch   = 1;
	assert_success(ddb_run_csum_check(&ctx, &opt));
	assert_int_equal(printed_count("- Record Indexes: "), 1);
	assert_strings_in_order(dvt_fake_print_buffer, line_a, "OK: no corruption detected.");
	dvt_fake_print_reset();
	opt.epoch = DAOS_EPOCH_MAX;

	/* BAD, quiet: A=[0, S)@1, B=[S/2, 3S/2)@2, B corrupted -> {A, B}: -DER_CSUM, "B NOK"... */
	opt.verbose = false;
	csum_test_recx_path_init(path, sizeof(path), &g_oids[DVT_FAKE_CSUM_OID_BAD],
				 g_akeys_str[DVT_FAKE_CSUM_AKEY_RECX], &a);
	rc = ddb_run_csum_check(&ctx, &opt);
	assert_rc_equal(-DER_CSUM, rc);
	assert_int_equal(printed_count("Checksum Type: "), 1);
	assert_int_equal(printed_count("- Record Indexes: "), 1);
	/* create expected line_b with the stored (corrupted) checksum */
	ci = csum_ctx->dct_recx_ics_bad[DVT_FAKE_RECX_BAD_IDX]->ic_data;
	csum_test_recx_check_line_init(line_b, sizeof(line_b), &b, 2, ci, "NOK");
	memcpy(good_bytes, ci_idx2csum(ci, 0), ci->cs_len);
	good_bytes[0] ^= 0xff;
	strcat(line_b, " (got=0x");
	csumbuf_dump(line_b + strlen(line_b), good_bytes, ci->cs_len);
	assert_strings_in_order(dvt_fake_print_buffer, line_b, "Data corruption detected");
	dvt_fake_print_reset();

	/* BAD, verbose: A=[0, S)@1, B=[S/2, 3S/2)@2 -> {A, B}: -DER_CSUM, "A OK", "B NOK"... */
	opt.verbose = true;
	rc          = ddb_run_csum_check(&ctx, &opt);
	assert_rc_equal(-DER_CSUM, rc);
	assert_int_equal(printed_count("Checksum Type: "), 1);
	assert_int_equal(printed_count("- Record Indexes: "), DVT_FAKE_RECX_COUNT);
	assert_strings_in_order(dvt_fake_print_buffer, "State: OK\n", line_b,
				"Data corruption detected");
	dvt_fake_print_reset();

	/* TODO DAOS-20080: Add the same-major-epoch cases once the minor epoch is printed. */
}

/*
 * --------------------------------------------------------------
 * End test functions
 * --------------------------------------------------------------
 */

static int
dcv_suit_setup(void **state)
{
	struct ddb_ctx          ctx = {0};
	struct dt_vos_pool_ctx *tctx;
	daos_handle_t           coh;

	assert_success(ddb_test_setup_vos(state));

	/* test setup creates the pool, but doesn't open it ... leave it open for these tests */
	tctx = *state;
	ctx.dc_write_mode = true;
	assert_success(
	    dv_pool_open(tctx->dvt_pmem_file, NULL, &ctx, &ctx.dc_poh, 0, ctx.dc_write_mode));
	tctx->dvt_poh = ctx.dc_poh;
	g_ctx.dc_poh = tctx->dvt_poh;

	assert_success(vos_cont_open(ctx.dc_poh, g_uuids[0], &coh));

	/* Seed the first container with 1 active + 1 committed DTX entry required by
	 * dtx_stat_tests, dtx_commit_entry_tests, dtx_act_discard_invalid_tests, and
	 * dtx_abort_entry_tests. */
	dvt_vos_insert_2_records_with_dtx(coh);
	vos_cont_close(coh);

	return 0;
}

static int
dcv_suit_teardown(void **state)
{
	struct dt_vos_pool_ctx *tctx = *state;

	if (tctx == NULL) {
		fail_msg("Test not setup correctly");
		return -DER_UNKNOWN;
	}

	assert_success(dv_pool_close(tctx->dvt_poh));
	ddb_teardown_vos(state);

	return 0;
}

static int
dcv_test_csum_setup(void **state)
{
	struct ddb_ctx          ctx  = {0};
	struct dt_vos_pool_ctx *tctx = *state;

	ctx.dc_write_mode = true;
	assert_success(
	    dv_pool_open(tctx->dvt_pmem_file, NULL, &ctx, &ctx.dc_poh, 0, ctx.dc_write_mode));
	tctx->dvt_poh = ctx.dc_poh;

	ddb_test_csum_setup(state);

	return 0;
}

static int
dcv_test_csum_teardown(void **state)
{
	struct dt_vos_pool_ctx *tctx = *state;

	ddb_test_csum_teardown(state);

	assert_success(dv_pool_close(tctx->dvt_poh));

	return 0;
}

#define TEST(test) { #test, test, NULL, NULL }
#define TEST_CSUM(test) {#test, test, dcv_test_csum_setup, dcv_test_csum_teardown}

int
ddb_commands_tests_run()
{
	const struct CMUnitTest tests[] = {
	    TEST(ls_cmd_tests),
	    TEST(dump_value_cmd_tests),
	    TEST(dump_ilog_cmd_tests),
	    TEST(dump_superblock_cmd_tests),
	    TEST(dump_dtx_cmd_tests),
	    TEST(dtx_stat_tests),
	    TEST(rm_cmd_tests),
	    TEST(load_cmd_tests),
	    TEST(rm_ilog_cmd_tests),
	    TEST(process_ilog_cmd_tests),
	    TEST(clear_cmt_dtx_cmd_tests),
	    TEST(dtx_commit_entry_tests),
	    TEST(dtx_act_discard_invalid_tests),
	    TEST(dtx_abort_entry_tests),
	    TEST(feature_cmd_tests),
	    TEST(open_cmd_tests),
	    TEST(dtx_aggr_tests),
	    TEST_CSUM(csum_dump_error_tests),
	    TEST_CSUM(print_csum_sv_tests),
	    TEST_CSUM(write_csum_sv_tests),
	    TEST_CSUM(print_csum_recx_tests),
	    TEST_CSUM(write_csum_recx_tests),
	    TEST_CSUM(print_csum_recx_minor_tests),
	    TEST_CSUM(write_csum_recx_minor_tests),
	    TEST_CSUM(csum_check_error_tests),
	    TEST_CSUM(check_csum_sv_tests),
	    TEST_CSUM(check_csum_recx_tests),
	};

	return cmocka_run_group_tests_name("DDB commands tests", tests,
					   dcv_suit_setup, dcv_suit_teardown);
}
