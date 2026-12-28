#include "ut_dlck_cmd_check_mock.h"
#include "ut_checker_mock.h"
#include "../cmds/dlck_cmd_check_dkey.c"

/* DKEY records without an akey tree are rejected and counted as errors. */
static void
test__dkey_check__no_akey_unsupported(void **state)
{
	static struct vos_pool  pool;
	struct command_fixture *ctx    = *state;
	struct vos_krec_df      record = {.kr_bmap = KREC_BF_NO_AKEY};
	struct bundle           bundle = {.poh = vos_pool2hdl(&pool), .ck = &ctx->ctrl.checker};
	int                     rc;

	memset(&pool, 0, sizeof(pool));
	pool.vp_umm.umm_base = (uintptr_t)&record - 16;
	EXPECT_OUTPUT(&ctx->ctrl, "%sRecord (off=%#lx)... ", "Record (off=0x10)... ");
	EXPECT_OUTPUT(&ctx->ctrl, CHECKER_OK_INFIX ".\n", "ok.\n");
	EXPECT_OUTPUT(&ctx->ctrl, "%s" CHECKER_ERROR_INFIX "KREC_BF_NO_AKEY is not supported\n",
		      "error: KREC_BF_NO_AKEY is not supported\n");

	rc = dkey_check(&record, &bundle);
	assert_int_equal(rc, -DER_DF_INVAL);
	assert_int_equal(ctx->ctrl.checker.ck_status.errors_num, 1);
}

/* A null DKEY record is rejected before examining its fields. */
static void
test__dkey_check__null_record(void **state)
{
	static struct vos_pool  pool;
	struct command_fixture *ctx    = *state;
	struct bundle           bundle = {.poh = vos_pool2hdl(&pool), .ck = &ctx->ctrl.checker};
	int                     rc;

	EXPECT_OUTPUT(&ctx->ctrl, "%sRecord (off=%#lx)... ", "Record (off=0)... ");
	EXPECT_OUTPUT(&ctx->ctrl, CHECKER_ERROR_INFIX "Invalid: buffer is NULL\n\n",
		      "error: Invalid: buffer is NULL\n\n");

	rc = dkey_check(NULL, &bundle);
	assert_int_equal(rc, -DER_IO_INVAL);
	assert_int_equal(ctx->ctrl.checker.ck_status.errors_num, 1);
}

/* An invalid DKEY incarnation log is returned without checking the record type. */
static void
test__dkey_check__ilog_failure(void **state)
{
	static struct vos_pool  pool;
	struct command_fixture *ctx    = *state;
	struct vos_krec_df      record = {0};
	struct bundle           bundle = {.poh = vos_pool2hdl(&pool), .ck = &ctx->ctrl.checker};
	int                     rc;

	memset(&pool, 0, sizeof(pool));
	pool.vp_umm.umm_base = (uintptr_t)&record - 16;
	EXPECT_OUTPUT(&ctx->ctrl, "%sRecord (off=%#lx)... ", "Record (off=0x10)... ");
	EXPECT_OUTPUT(&ctx->ctrl, CHECKER_OK_INFIX ".\n", "ok.\n");
	EXPECT_ILOG_ROOT_IS_VALID(&record.kr_ilog, &ctx->ctrl.checker, -DER_DF_INVAL);

	rc = dkey_check(&record, &bundle);
	assert_int_equal(rc, -DER_DF_INVAL);
}

/* A record with the wrong type is rejected after its incarnation log is checked. */
static void
test__dkey_check__wrong_record_type(void **state)
{
	static struct vos_pool  pool;
	struct command_fixture *ctx    = *state;
	struct vos_krec_df      record = {0};
	struct bundle           bundle = {.poh = vos_pool2hdl(&pool), .ck = &ctx->ctrl.checker};
	int                     rc;

	memset(&pool, 0, sizeof(pool));
	pool.vp_umm.umm_base = (uintptr_t)&record - 16;
	EXPECT_OUTPUT(&ctx->ctrl, "%sRecord (off=%#lx)... ", "Record (off=0x10)... ");
	EXPECT_OUTPUT(&ctx->ctrl, CHECKER_OK_INFIX ".\n", "ok.\n");
	EXPECT_ILOG_ROOT_IS_VALID(&record.kr_ilog, &ctx->ctrl.checker, DER_SUCCESS);
	EXPECT_OUTPUT(&ctx->ctrl, "%sRecord type... ", "Record type... ");
	EXPECT_OUTPUT(&ctx->ctrl, CHECKER_ERROR_INFIX "Record is not a DKEY as expected.\n",
		      "error: Record is not a DKEY as expected.\n");

	rc = dkey_check(&record, &bundle);
	assert_int_equal(rc, -DER_DF_INVAL);
	assert_int_equal(ctx->ctrl.checker.ck_status.errors_num, 1);
}

/* A DKEY with an invalid akey tree returns the tree error and restores indentation. */
static void
test__dkey_check__akey_tree_failure(void **state)
{
	static struct vos_pool  pool;
	struct command_fixture *ctx    = *state;
	struct vos_krec_df      record = {.kr_bmap = KREC_BF_DKEY};
	struct bundle           bundle = {.poh = vos_pool2hdl(&pool), .ck = &ctx->ctrl.checker};
	int                     rc;

	memset(&pool, 0, sizeof(pool));
	pool.vp_umm.umm_base            = (uintptr_t)&record - 16;
	ctx->ctrl.checker.ck_indent_set = mock_indent_set;
	EXPECT_OUTPUT(&ctx->ctrl, "%sRecord (off=%#lx)... ", "Record (off=0x10)... ");
	EXPECT_OUTPUT(&ctx->ctrl, CHECKER_OK_INFIX ".\n", "ok.\n");
	EXPECT_ILOG_ROOT_IS_VALID(&record.kr_ilog, &ctx->ctrl.checker, DER_SUCCESS);
	EXPECT_OUTPUT(&ctx->ctrl, "%sRecord type... ", "Record type... ");
	EXPECT_OUTPUT(&ctx->ctrl, CHECKER_OK_INFIX ".\n", "ok.\n");
	EXPECT_OUTPUT(&ctx->ctrl, "%s" CK_AKEY_TREE_STR "...\n", "Akey tree...\n");
	EXPECT_MOCK_INDENT_SET(&ctx->ctrl.checker, 1);
	EXPECT_DBTREE_CHECK_INPLACE(&record.kr_btr, &pool.vp_uma, NULL, VOS_BTR_AKEY,
				    &ctx->ctrl.checker, -DER_IO);
	EXPECT_MOCK_INDENT_SET(&ctx->ctrl.checker, 0);
	EXPECT_OUTPUT(&ctx->ctrl, "%s" CHECKER_ERROR_INFIX CK_AKEY_TREE_STR ": " DF_RC "\n",
		      "error: Akey tree: DER_IO(-2001): 'I / O error'\n");

	rc = dkey_check(&record, &bundle);
	assert_int_equal(rc, -DER_IO);
	assert_int_equal(ctx->ctrl.checker.ck_level, 0);
}

/* A valid DKEY checks its akey tree and restores the checker indentation. */
static void
test__dkey_check__success(void **state)
{
	static struct vos_pool  pool;
	struct command_fixture *ctx    = *state;
	struct vos_krec_df      record = {.kr_bmap = KREC_BF_DKEY};
	struct bundle           bundle = {.poh = vos_pool2hdl(&pool), .ck = &ctx->ctrl.checker};
	int                     rc;

	memset(&pool, 0, sizeof(pool));
	pool.vp_umm.umm_base            = (uintptr_t)&record - 16;
	ctx->ctrl.checker.ck_indent_set = mock_indent_set;
	EXPECT_OUTPUT(&ctx->ctrl, "%sRecord (off=%#lx)... ", "Record (off=0x10)... ");
	EXPECT_OUTPUT(&ctx->ctrl, CHECKER_OK_INFIX ".\n", "ok.\n");
	EXPECT_ILOG_ROOT_IS_VALID(&record.kr_ilog, &ctx->ctrl.checker, DER_SUCCESS);
	EXPECT_OUTPUT(&ctx->ctrl, "%sRecord type... ", "Record type... ");
	EXPECT_OUTPUT(&ctx->ctrl, CHECKER_OK_INFIX ".\n", "ok.\n");
	EXPECT_OUTPUT(&ctx->ctrl, "%s" CK_AKEY_TREE_STR "...\n", "Akey tree...\n");
	EXPECT_MOCK_INDENT_SET(&ctx->ctrl.checker, 1);
	EXPECT_DBTREE_CHECK_INPLACE(&record.kr_btr, &pool.vp_uma, NULL, VOS_BTR_AKEY,
				    &ctx->ctrl.checker, DER_SUCCESS);
	EXPECT_MOCK_INDENT_SET(&ctx->ctrl.checker, 0);
	EXPECT_OUTPUT(&ctx->ctrl, "%s" CK_AKEY_TREE_STR ": " CHECKER_OK_INFIX ".\n",
		      "Akey tree: ok.\n");

	rc = dkey_check(&record, &bundle);
	assert_int_equal(rc, DER_SUCCESS);
	assert_int_equal(ctx->ctrl.checker.ck_level, 0);
}

/* A scoped DKEY success is fully checked and propagated to the target status. */
static void
test__dkey_process__success(void **state)
{
	static struct vos_pool  pool;
	struct dlck_xstream     xstream = {0};
	struct xstream_arg      xa      = {0};
	struct vos_rec_bundle   rbund;
	struct vos_krec_df      record = {.kr_bmap = KREC_BF_DKEY};
	struct command_fixture *ctx    = *state;
	d_iov_t                 value;
	struct bundle           bundle;

	memset(&pool, 0, sizeof(pool));
	pool.vp_umm.umm_base            = (uintptr_t)&record - 16;
	ctx->ctrl.checker.ck_indent_set = mock_indent_set;
	xa.ctrl                         = &ctx->ctrl;
	xa.xs                           = &xstream;
	rbund.rb_krec                   = &record;
	d_iov_set(&value, &rbund, sizeof(rbund));
	bundle = (struct bundle){.xa = &xa, .ck = &ctx->ctrl.checker, .poh = vos_pool2hdl(&pool)};

	EXPECT_MOCK_INDENT_SET(&ctx->ctrl.checker, 1);
	EXPECT_OUTPUT(&ctx->ctrl, "%s" DLCK_DKEY_FMT "...\n", "Check dkey[0]...\n");
	EXPECT_OUTPUT(&ctx->ctrl, "%sRecord (off=%#lx)... ", "Record (off=0x10)... ");
	EXPECT_OUTPUT(&ctx->ctrl, CHECKER_OK_INFIX ".\n", "ok.\n");
	EXPECT_ILOG_ROOT_IS_VALID(&record.kr_ilog, &ctx->ctrl.checker, DER_SUCCESS);
	EXPECT_OUTPUT(&ctx->ctrl, "%sRecord type... ", "Record type... ");
	EXPECT_OUTPUT(&ctx->ctrl, CHECKER_OK_INFIX ".\n", "ok.\n");
	EXPECT_OUTPUT(&ctx->ctrl, "%sAkey tree...\n", "Akey tree...\n");
	EXPECT_MOCK_INDENT_SET(&ctx->ctrl.checker, 2);
	EXPECT_DBTREE_CHECK_INPLACE(&record.kr_btr, &pool.vp_uma, NULL, VOS_BTR_AKEY,
				    &ctx->ctrl.checker, DER_SUCCESS);
	EXPECT_MOCK_INDENT_SET(&ctx->ctrl.checker, 1);
	EXPECT_OUTPUT(&ctx->ctrl, "%sAkey tree: " CHECKER_OK_INFIX ".\n", "Akey tree: ok.\n");
	EXPECT_MOCK_INDENT_SET(&ctx->ctrl.checker, 0);
	EXPECT_OUTPUT(&ctx->ctrl, "%s" DLCK_DKEY_FMT ": " CHECKER_OK_INFIX ".\n",
		      "Check dkey[0]: ok.\n");

	dkey_process(NULL, &value, &bundle);
	assert_int_equal(bundle.dkey_idx, 1);
	assert_int_equal(xa.status.rc, DER_SUCCESS);
	assert_int_equal(ctx->ctrl.checker.ck_level, 0);
}

/* A scoped DKEY no-AKEY error is reported and propagated to the target status. */
static void
test__dkey_process__no_akey_error(void **state)
{
	static struct vos_pool  pool;
	struct dlck_xstream     xstream = {0};
	struct xstream_arg      xa      = {0};
	struct vos_rec_bundle   rbund;
	struct vos_krec_df      record = {.kr_bmap = KREC_BF_NO_AKEY};
	struct command_fixture *ctx    = *state;
	d_iov_t                 value;
	struct bundle           bundle;

	memset(&pool, 0, sizeof(pool));
	pool.vp_umm.umm_base            = (uintptr_t)&record - 16;
	ctx->ctrl.checker.ck_indent_set = mock_indent_set;
	xa.ctrl                         = &ctx->ctrl;
	xa.xs                           = &xstream;
	rbund.rb_krec                   = &record;
	d_iov_set(&value, &rbund, sizeof(rbund));
	bundle = (struct bundle){.xa = &xa, .ck = &ctx->ctrl.checker, .poh = vos_pool2hdl(&pool)};

	EXPECT_MOCK_INDENT_SET(&ctx->ctrl.checker, 1);
	EXPECT_OUTPUT(&ctx->ctrl, "%s" DLCK_DKEY_FMT "...\n", "Check dkey[0]...\n");
	EXPECT_OUTPUT(&ctx->ctrl, "%sRecord (off=%#lx)... ", "Record (off=0x10)... ");
	EXPECT_OUTPUT(&ctx->ctrl, CHECKER_OK_INFIX ".\n", "ok.\n");
	EXPECT_OUTPUT(&ctx->ctrl, "%s" CHECKER_ERROR_INFIX "KREC_BF_NO_AKEY is not supported\n",
		      "error: KREC_BF_NO_AKEY is not supported\n");
	EXPECT_MOCK_INDENT_SET(&ctx->ctrl.checker, 0);
	EXPECT_OUTPUT(&ctx->ctrl, "%s" CHECKER_ERROR_INFIX DLCK_DKEY_FMT ": " DF_RC "\n",
		      "error: Check dkey[0]: DER_DF_INVAL(-2022): 'Unsupported durable format'\n");

	dkey_process(NULL, &value, &bundle);
	assert_int_equal(bundle.dkey_idx, 1);
	assert_int_equal(xa.status.rc, DER_SUCCESS);
	assert_int_equal(xa.status.errors_num, 1);
	assert_int_equal(ctx->ctrl.checker.ck_level, 0);
}

/* Opening an object's DKEY tree failure is propagated to its target status. */
static void
test__dkeys_process__open_failure(void **state)
{
	static struct vos_pool  pool;
	static struct umem_pool umempool;
	struct command_fixture *ctx     = *state;
	struct dlck_xstream     xstream = {0};
	struct xstream_arg      xa      = {.ctrl = &ctx->ctrl, .xs = &xstream};
	struct vos_obj_df       obj     = {0};
	struct bundle bundle = {.xa = &xa, .ck = &ctx->ctrl.checker, .poh = vos_pool2hdl(&pool)};

	memset(&pool, 0, sizeof(pool));
	memset(&umempool, 0, sizeof(umempool));
	pool.vp_umm.umm_pool = &umempool;
	EXPECT_DBTREE_OPEN_INPLACE(&obj.vo_tree, &pool.vp_uma, -DER_IO, (daos_handle_t){0});

	dkeys_process(&obj, &bundle);
	assert_int_equal(bundle.dkey_idx, 0);
	assert_int_equal(xa.status.rc, -DER_IO);
}

/* An empty DKEY tree is closed and leaves the target status successful. */
static void
test__dkeys_process__empty_tree(void **state)
{
	static struct vos_pool  pool;
	static struct umem_pool umempool;
	struct command_fixture *ctx     = *state;
	struct dlck_xstream     xstream = {0};
	struct xstream_arg      xa      = {.ctrl = &ctx->ctrl, .xs = &xstream};
	struct vos_obj_df       obj     = {0};
	struct bundle bundle    = {.xa = &xa, .ck = &ctx->ctrl.checker, .poh = vos_pool2hdl(&pool)};
	daos_handle_t dkey_tree = {.cookie = 48};

	memset(&pool, 0, sizeof(pool));
	memset(&umempool, 0, sizeof(umempool));
	pool.vp_umm.umm_pool = &umempool;
	dkey_tree.cookie     = 48;
	EXPECT_DBTREE_OPEN_INPLACE(&obj.vo_tree, &pool.vp_uma, DER_SUCCESS, dkey_tree);
	EXPECT_DBTREE_ITER_PROBE_PATH(dkey_tree, 49, -DER_NONEXIST, DER_SUCCESS);
	EXPECT_DBTREE_CLOSE(dkey_tree, DER_SUCCESS);

	dkeys_process(&obj, &bundle);
	assert_int_equal(bundle.dkey_idx, 0);
	assert_int_equal(xa.status.rc, DER_SUCCESS);
}

#define TEST(ID, FUNC, SETUP) {"DLCK_CMD_CHECK_DKEY_" #ID ": " #FUNC, FUNC, SETUP, NULL, NULL}

int
main(int argc, char **argv)
{
	const struct CMUnitTest tests[] = {
	    TEST(101, test__dkey_check__no_akey_unsupported, command_setup),
	    TEST(102, test__dkey_check__null_record, command_setup),
	    TEST(103, test__dkey_check__ilog_failure, command_setup),
	    TEST(104, test__dkey_check__wrong_record_type, command_setup),
	    TEST(105, test__dkey_check__akey_tree_failure, command_setup),
	    TEST(106, test__dkey_check__success, command_setup),
	    TEST(107, test__dkey_process__success, command_setup),
	    TEST(108, test__dkey_process__no_akey_error, command_setup),
	    TEST(109, test__dkeys_process__open_failure, command_setup),
	    TEST(110, test__dkeys_process__empty_tree, command_setup),
	};

	if (argc > 1)
		dlck_ut_filter(argc, argv);
	return cmocka_run_group_tests(tests, NULL, NULL);
}
