#include "ut_dlck_cmd_check_mock.h"
#include "ut_checker_mock.h"
#include "../cmds/dlck_cmd_check_obj.c"

/* A null object record is rejected before examining its fields. */
static void
test__obj_check__null_record(void **state)
{
	static struct vos_pool  pool;
	struct command_fixture *ctx    = *state;
	struct bundle           bundle = {.poh = vos_pool2hdl(&pool), .ck = &ctx->ctrl.checker};
	int                     rc;

	memset(&pool, 0, sizeof(pool));
	EXPECT_OUTPUT(&ctx->ctrl, "%sRecord (off=%#lx)... ", "Record (off=0)... ");
	EXPECT_OUTPUT(&ctx->ctrl, CHECKER_ERROR_INFIX "Invalid: buffer is NULL\n",
		      "error: Invalid: buffer is NULL\n");

	rc = obj_check(NULL, 0, &bundle);
	assert_int_equal(rc, -DER_IO_INVAL);
	assert_int_equal(ctx->ctrl.checker.ck_status.errors_num, 1);
}

/* An object record with the wrong size is rejected. */
static void
test__obj_check__wrong_size(void **state)
{
	static struct vos_pool  pool;
	static struct umem_pool umempool;
	struct command_fixture *ctx    = *state;
	struct vos_obj_df       obj    = {0};
	struct bundle           bundle = {.poh = vos_pool2hdl(&pool), .ck = &ctx->ctrl.checker};
	char                    output[128];
	int                     rc;

	memset(&pool, 0, sizeof(pool));
	memset(&umempool, 0, sizeof(umempool));
	umempool.up_store.store_type = DAOS_MD_BMEM;
	pool.vp_umm.umm_pool         = &umempool;
	pool.vp_umm.umm_base         = (uintptr_t)&obj - 16;
	snprintf(output, sizeof(output), "error: Invalid size: expected %u, got %zu\n",
		 vos_obj_df_size(&pool), sizeof(obj) - 1);
	EXPECT_OUTPUT(&ctx->ctrl, "%sRecord (off=%#lx)... ", "Record (off=0x10)... ");
	EXPECT_MOCK_CK_VPRINTF(&ctx->ctrl.checker,
			       CHECKER_ERROR_INFIX "Invalid size: expected %zu, got %zu\n", true,
			       output, 0);

	rc = obj_check(&obj, sizeof(obj) - 1, &bundle);
	assert_int_equal(rc, -DER_IO_INVAL);
	assert_int_equal(ctx->ctrl.checker.ck_status.errors_num, 1);
}

/* An invalid object incarnation log stops before the DKEY tree check. */
static void
test__obj_check__ilog_failure(void **state)
{
	static struct vos_pool  pool;
	static struct umem_pool umempool;
	struct command_fixture *ctx    = *state;
	struct vos_obj_df       obj    = {0};
	struct bundle           bundle = {.poh = vos_pool2hdl(&pool), .ck = &ctx->ctrl.checker};
	int                     rc;

	memset(&pool, 0, sizeof(pool));
	memset(&umempool, 0, sizeof(umempool));
	umempool.up_store.store_type = DAOS_MD_BMEM;
	pool.vp_umm.umm_pool         = &umempool;
	pool.vp_umm.umm_base         = (uintptr_t)&obj - 16;
	EXPECT_OUTPUT(&ctx->ctrl, "%sRecord (off=%#lx)... ", "Record (off=0x10)... ");
	EXPECT_OUTPUT(&ctx->ctrl, CHECKER_OK_INFIX ".\n", "ok.\n");
	EXPECT_OUTPUT(&ctx->ctrl, "%sOid: " DF_UOID "\n", "Oid: 0.0.0.0\n");
	EXPECT_ILOG_ROOT_IS_VALID(&obj.vo_ilog, &ctx->ctrl.checker, -DER_DF_INVAL);

	rc = obj_check(&obj, vos_obj_df_size(&pool), &bundle);
	assert_int_equal(rc, -DER_DF_INVAL);
}

/* A valid object checks its DKEY tree and restores indentation. */
static void
test__obj_check__success(void **state)
{
	static struct vos_pool  pool;
	static struct umem_pool umempool;
	struct command_fixture *ctx    = *state;
	struct vos_obj_df       obj    = {0};
	struct bundle           bundle = {.poh = vos_pool2hdl(&pool), .ck = &ctx->ctrl.checker};
	int                     rc;

	memset(&pool, 0, sizeof(pool));
	memset(&umempool, 0, sizeof(umempool));
	umempool.up_store.store_type    = DAOS_MD_BMEM;
	pool.vp_umm.umm_pool            = &umempool;
	pool.vp_umm.umm_base            = (uintptr_t)&obj - 16;
	ctx->ctrl.checker.ck_indent_set = mock_indent_set;
	EXPECT_OUTPUT(&ctx->ctrl, "%sRecord (off=%#lx)... ", "Record (off=0x10)... ");
	EXPECT_OUTPUT(&ctx->ctrl, CHECKER_OK_INFIX ".\n", "ok.\n");
	EXPECT_OUTPUT(&ctx->ctrl, "%sOid: " DF_UOID "\n", "Oid: 0.0.0.0\n");
	EXPECT_ILOG_ROOT_IS_VALID(&obj.vo_ilog, &ctx->ctrl.checker, DER_SUCCESS);
	EXPECT_OUTPUT(&ctx->ctrl, "%s" CK_DKEY_TREE_STR "...\n", "Dkey tree...\n");
	EXPECT_MOCK_INDENT_SET(&ctx->ctrl.checker, 1);
	EXPECT_DBTREE_CHECK_INPLACE(&obj.vo_tree, &pool.vp_uma, NULL, VOS_BTR_DKEY,
				    &ctx->ctrl.checker, DER_SUCCESS);
	EXPECT_MOCK_INDENT_SET(&ctx->ctrl.checker, 0);
	EXPECT_OUTPUT(&ctx->ctrl, "%s" CK_DKEY_TREE_STR ": " CHECKER_OK_INFIX ".\n",
		      "Dkey tree: ok.\n");

	rc = obj_check(&obj, vos_obj_df_size(&pool), &bundle);
	assert_int_equal(rc, DER_SUCCESS);
	assert_int_equal(ctx->ctrl.checker.ck_level, 0);
}

/* A DKEY tree error is returned and checker indentation is restored. */
static void
test__obj_check__dkey_tree_failure(void **state)
{
	static struct vos_pool  pool;
	static struct umem_pool umempool;
	struct command_fixture *ctx    = *state;
	struct vos_obj_df       obj    = {0};
	struct bundle           bundle = {.poh = vos_pool2hdl(&pool), .ck = &ctx->ctrl.checker};
	int                     rc;

	memset(&pool, 0, sizeof(pool));
	memset(&umempool, 0, sizeof(umempool));
	umempool.up_store.store_type    = DAOS_MD_BMEM;
	pool.vp_umm.umm_pool            = &umempool;
	pool.vp_umm.umm_base            = (uintptr_t)&obj - 16;
	ctx->ctrl.checker.ck_indent_set = mock_indent_set;
	EXPECT_OUTPUT(&ctx->ctrl, "%sRecord (off=%#lx)... ", "Record (off=0x10)... ");
	EXPECT_OUTPUT(&ctx->ctrl, CHECKER_OK_INFIX ".\n", "ok.\n");
	EXPECT_OUTPUT(&ctx->ctrl, "%sOid: " DF_UOID "\n", "Oid: 0.0.0.0\n");
	EXPECT_ILOG_ROOT_IS_VALID(&obj.vo_ilog, &ctx->ctrl.checker, DER_SUCCESS);
	EXPECT_OUTPUT(&ctx->ctrl, "%s" CK_DKEY_TREE_STR "...\n", "Dkey tree...\n");
	EXPECT_MOCK_INDENT_SET(&ctx->ctrl.checker, 1);
	EXPECT_DBTREE_CHECK_INPLACE(&obj.vo_tree, &pool.vp_uma, NULL, VOS_BTR_DKEY,
				    &ctx->ctrl.checker, -DER_IO);
	EXPECT_MOCK_INDENT_SET(&ctx->ctrl.checker, 0);
	EXPECT_OUTPUT(&ctx->ctrl, "%s" CHECKER_ERROR_INFIX CK_DKEY_TREE_STR ": " DF_RC "\n",
		      "error: Dkey tree: DER_IO(-2001): 'I / O error'\n");

	rc = obj_check(&obj, vos_obj_df_size(&pool), &bundle);
	assert_int_equal(rc, -DER_IO);
	assert_int_equal(ctx->ctrl.checker.ck_level, 0);
}

/* A scoped object ILOG failure is reported and stops DKEY traversal. */
static void
test__obj_process__ilog_failure(void **state)
{
	static struct vos_pool  pool;
	static struct umem_pool umempool;
	struct dlck_xstream     xstream = {0};
	struct xstream_arg      xa      = {0};
	struct vos_obj_df       obj     = {0};
	struct command_fixture *ctx     = *state;
	d_iov_t                 value;
	struct bundle           bundle;

	memset(&pool, 0, sizeof(pool));
	memset(&umempool, 0, sizeof(umempool));
	umempool.up_store.store_type    = DAOS_MD_BMEM;
	pool.vp_umm.umm_pool            = &umempool;
	pool.vp_umm.umm_base            = (uintptr_t)&obj - 16;
	ctx->ctrl.checker.ck_indent_set = mock_indent_set;
	xa.ctrl                         = &ctx->ctrl;
	xa.xs                           = &xstream;
	d_iov_set(&value, &obj, vos_obj_df_size(&pool));
	bundle = (struct bundle){.xa = &xa, .ck = &ctx->ctrl.checker, .poh = vos_pool2hdl(&pool)};

	EXPECT_MOCK_INDENT_SET(&ctx->ctrl.checker, 1);
	EXPECT_OUTPUT(&ctx->ctrl, "%s" DLCK_OBJ_FMT "...\n", "Check object[0]...\n");
	EXPECT_OUTPUT(&ctx->ctrl, "%sRecord (off=%#lx)... ", "Record (off=0x10)... ");
	EXPECT_OUTPUT(&ctx->ctrl, CHECKER_OK_INFIX ".\n", "ok.\n");
	EXPECT_OUTPUT(&ctx->ctrl, "%sOid: " DF_UOID "\n", "Oid: 0.0.0.0\n");
	EXPECT_ILOG_ROOT_IS_VALID(&obj.vo_ilog, &ctx->ctrl.checker, -DER_DF_INVAL);
	EXPECT_MOCK_INDENT_SET(&ctx->ctrl.checker, 0);
	EXPECT_OUTPUT(
	    &ctx->ctrl, "%s" CHECKER_ERROR_INFIX DLCK_OBJ_FMT ": " DF_RC "\n",
	    "error: Check object[0]: DER_DF_INVAL(-2022): 'Unsupported durable format'\n");

	obj_process(NULL, &value, &bundle);
	assert_int_equal(bundle.obj_idx, 1);
	assert_int_equal(ctx->ctrl.checker.ck_level, 0);
}

/* A valid object invokes DKEY processing after checking its DKEY tree. */
static void
test__obj_process__dkey_tree_success(void **state)
{
	static struct vos_pool  pool;
	static struct umem_pool umempool;
	struct command_fixture *ctx     = *state;
	struct dlck_xstream     xstream = {0};
	struct xstream_arg      xa      = {.ctrl = &ctx->ctrl, .xs = &xstream};
	struct vos_obj_df       obj     = {0};
	struct bundle bundle = {.xa = &xa, .ck = &ctx->ctrl.checker, .poh = vos_pool2hdl(&pool)};
	d_iov_t       value;

	memset(&pool, 0, sizeof(pool));
	memset(&umempool, 0, sizeof(umempool));
	umempool.up_store.store_type    = DAOS_MD_BMEM;
	pool.vp_umm.umm_pool            = &umempool;
	pool.vp_umm.umm_base            = (uintptr_t)&obj - 16;
	ctx->ctrl.checker.ck_indent_set = mock_indent_set;
	d_iov_set(&value, &obj, vos_obj_df_size(&pool));
	EXPECT_MOCK_INDENT_SET(&ctx->ctrl.checker, 1);
	EXPECT_OUTPUT(&ctx->ctrl, "%s" DLCK_OBJ_FMT "...\n", "Check object[0]...\n");
	EXPECT_OUTPUT(&ctx->ctrl, "%sRecord (off=%#lx)... ", "Record (off=0x10)... ");
	EXPECT_OUTPUT(&ctx->ctrl, CHECKER_OK_INFIX ".\n", "ok.\n");
	EXPECT_OUTPUT(&ctx->ctrl, "%sOid: " DF_UOID "\n", "Oid: 0.0.0.0\n");
	EXPECT_ILOG_ROOT_IS_VALID(&obj.vo_ilog, &ctx->ctrl.checker, DER_SUCCESS);
	EXPECT_OUTPUT(&ctx->ctrl, "%s" CK_DKEY_TREE_STR "...\n", "Dkey tree...\n");
	EXPECT_MOCK_INDENT_SET(&ctx->ctrl.checker, 2);
	EXPECT_DBTREE_CHECK_INPLACE(&obj.vo_tree, &pool.vp_uma, NULL, VOS_BTR_DKEY,
				    &ctx->ctrl.checker, DER_SUCCESS);
	EXPECT_MOCK_INDENT_SET(&ctx->ctrl.checker, 1);
	EXPECT_OUTPUT(&ctx->ctrl, "%s" CK_DKEY_TREE_STR ": " CHECKER_OK_INFIX ".\n",
		      "Dkey tree: ok.\n");
	EXPECT_MOCK_INDENT_SET(&ctx->ctrl.checker, 0);
	EXPECT_OUTPUT(&ctx->ctrl, "%s" DLCK_OBJ_FMT ": " CHECKER_OK_INFIX ".\n",
		      "Check object[0]: ok.\n");
	EXPECT_DBTREE_OPEN_INPLACE(&obj.vo_tree, &pool.vp_uma, -DER_IO, (daos_handle_t){0});

	obj_process(NULL, &value, &bundle);
	assert_int_equal(bundle.obj_idx, 1);
	assert_int_equal(xa.status.rc, -DER_IO);
	assert_int_equal(ctx->ctrl.checker.ck_level, 0);
}

/* An empty object tree succeeds and preserves the target status. */
static void
test__objs_process__empty_tree(void **state)
{
	static struct vos_container cont;
	static struct vos_pool      pool;
	struct command_fixture     *ctx     = *state;
	struct dlck_xstream         xstream = {0};
	struct xstream_arg          xa      = {.ctrl = &ctx->ctrl, .xs = &xstream};
	struct bundle bundle = {.xa = &xa, .ck = &ctx->ctrl.checker, .poh = vos_pool2hdl(&pool)};

	memset(&cont, 0, sizeof(cont));
	memset(&pool, 0, sizeof(pool));
	cont.vc_btr_hdl.cookie = 33;
	EXPECT_DBTREE_ITER_PROBE_PATH(cont.vc_btr_hdl, 34, -DER_NONEXIST, DER_SUCCESS);

	objs_process(vos_cont2hdl(&cont), &bundle);
	assert_int_equal(xa.status.rc, DER_SUCCESS);
}

/* An object iterator probe failure is propagated to the target status. */
static void
test__objs_process__probe_failure(void **state)
{
	static struct vos_container cont;
	static struct vos_pool      pool;
	struct command_fixture     *ctx     = *state;
	struct dlck_xstream         xstream = {0};
	struct xstream_arg          xa      = {.ctrl = &ctx->ctrl, .xs = &xstream};
	struct bundle bundle = {.xa = &xa, .ck = &ctx->ctrl.checker, .poh = vos_pool2hdl(&pool)};

	memset(&cont, 0, sizeof(cont));
	memset(&pool, 0, sizeof(pool));
	cont.vc_btr_hdl.cookie = 33;
	EXPECT_DBTREE_ITER_START(cont.vc_btr_hdl, 34, -DER_IO);
	EXPECT_DBTREE_ITER_FINISH(34, DER_SUCCESS);

	objs_process(vos_cont2hdl(&cont), &bundle);
	assert_int_equal(xa.status.rc, -DER_IO);
}

/* A fetched object is passed through the real iterator callback. */
static void
test__objs_process__object_callback(void **state)
{
	static struct vos_container cont;
	static struct vos_pool      pool;
	static struct umem_pool     umempool;
	struct command_fixture     *ctx     = *state;
	struct dlck_xstream         xstream = {0};
	struct xstream_arg          xa      = {.ctrl = &ctx->ctrl, .xs = &xstream};
	struct vos_obj_df           obj     = {0};
	struct bundle bundle = {.xa = &xa, .ck = &ctx->ctrl.checker, .poh = vos_pool2hdl(&pool)};

	memset(&cont, 0, sizeof(cont));
	memset(&pool, 0, sizeof(pool));
	memset(&umempool, 0, sizeof(umempool));
	umempool.up_store.store_type    = DAOS_MD_BMEM;
	pool.vp_umm.umm_pool            = &umempool;
	pool.vp_umm.umm_base            = (uintptr_t)&obj - 16;
	cont.vc_btr_hdl.cookie          = 33;
	ctx->ctrl.checker.ck_indent_set = mock_indent_set;
	iter_fetch_result =
	    (struct iter_fetch_result){.buffer = &obj, .length = vos_obj_df_size(&pool)};

	EXPECT_DBTREE_ITER_START(cont.vc_btr_hdl, 34, DER_SUCCESS);
	EXPECT_DBTREE_ITER_FETCH_ANY(34, DER_SUCCESS);
	EXPECT_MOCK_INDENT_SET(&ctx->ctrl.checker, 1);
	EXPECT_OUTPUT(&ctx->ctrl, "%s" DLCK_OBJ_FMT "...\n", "Check object[0]...\n");
	EXPECT_OUTPUT(&ctx->ctrl, "%sRecord (off=%#lx)... ", "Record (off=0x10)... ");
	EXPECT_OUTPUT(&ctx->ctrl, CHECKER_OK_INFIX ".\n", "ok.\n");
	EXPECT_OUTPUT(&ctx->ctrl, "%sOid: " DF_UOID "\n", "Oid: 0.0.0.0\n");
	EXPECT_ILOG_ROOT_IS_VALID(&obj.vo_ilog, &ctx->ctrl.checker, -DER_DF_INVAL);
	EXPECT_MOCK_INDENT_SET(&ctx->ctrl.checker, 0);
	EXPECT_OUTPUT(
	    &ctx->ctrl, "%s" CHECKER_ERROR_INFIX DLCK_OBJ_FMT ": " DF_RC "\n",
	    "error: Check object[0]: DER_DF_INVAL(-2022): 'Unsupported durable format'\n");
	EXPECT_DBTREE_ITER_NEXT(34, -DER_NONEXIST);
	EXPECT_DBTREE_ITER_FINISH(34, DER_SUCCESS);

	objs_process(vos_cont2hdl(&cont), &bundle);
	assert_int_equal(bundle.obj_idx, 1);
	assert_int_equal(xa.status.rc, DER_SUCCESS);
	assert_null(iter_fetch_result.buffer);
}

#define TEST(ID, FUNC, SETUP) {"DLCK_CMD_CHECK_OBJ_" #ID ": " #FUNC, FUNC, SETUP, NULL, NULL}

int
main(int argc, char **argv)
{
	const struct CMUnitTest tests[] = {
	    TEST(101, test__obj_check__null_record, command_setup),
	    TEST(102, test__obj_check__wrong_size, command_setup),
	    TEST(103, test__obj_check__ilog_failure, command_setup),
	    TEST(104, test__obj_check__success, command_setup),
	    TEST(105, test__obj_check__dkey_tree_failure, command_setup),
	    TEST(106, test__obj_process__ilog_failure, command_setup),
	    TEST(107, test__obj_process__dkey_tree_success, command_setup),
	    TEST(108, test__objs_process__empty_tree, command_setup),
	    TEST(109, test__objs_process__probe_failure, command_setup),
	    TEST(110, test__objs_process__object_callback, command_setup),
	};

	if (argc > 1)
		dlck_ut_filter(argc, argv);
	return cmocka_run_group_tests(tests, NULL, NULL);
}
