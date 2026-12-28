#include "ut_dlck_cmd_check_mock.h"
#include "ut_checker_mock.h"
#include "../cmds/dlck_cmd_check_cont.c"

/* A container open failure is reported and propagated to the target status. */
static void
test__cont_process__open_failure(void **state)
{
	static struct vos_pool  pool;
	struct command_fixture *ctx     = *state;
	struct dlck_xstream     xstream = {.tgt_id = 1};
	struct xstream_arg      xa      = {.ctrl = &ctx->ctrl, .xs = &xstream};
	struct cont_df_args     args    = {0};
	struct vos_cont_df      cont_df = {0};
	struct bundle bundle = {.xa = &xa, .ck = &ctx->ctrl.checker, .poh = vos_pool2hdl(&pool)};
	d_iov_t       value;

	memset(&pool, 0, sizeof(pool));
	args.ca_cont_df = &cont_df;
	d_iov_set(&value, &args, sizeof(args));
	ctx->ctrl.checker.ck_indent_set = mock_indent_set;
	EXPECT_OUTPUT(&ctx->ctrl, "%s" DLCK_CONT_FMT "...\n\tuuid: " DF_UUIDF "\n",
		      "Check container[0]...\n\tuuid: 00000000-0000-0000-0000-000000000000\n");
	EXPECT_MOCK_INDENT_SET(&ctx->ctrl.checker, 1);
	EXPECT_VOS_CONT_OPEN_EX(vos_pool2hdl(&pool), cont_df.cd_id, &ctx->ctrl.checker, -DER_IO,
				NULL);
	EXPECT_MOCK_INDENT_SET(&ctx->ctrl.checker, 0);
	EXPECT_OUTPUT(&ctx->ctrl, "%s" CHECKER_ERROR_INFIX DLCK_CONT_FMT ": " DF_RC "\n",
		      "error: Check container[0]: DER_IO(-2001): 'I / O error'\n");
	EXPECT_OUTPUT(&ctx->ctrl,
		      "%s" CHECKER_ERROR_INFIX DLCK_CHECK_RESULT_PREFIX_FMT("container") ": " DF_RC
											 "\n",
		      "error: [1] container 00000000-0000-0000-0000-000000000000 check result: "
		      "DER_IO(-2001): 'I / O error'\n");

	cont_process(NULL, &value, &bundle);
	assert_int_equal(xa.status.rc, -DER_IO);
}

/* An empty container object tree succeeds and preserves the target status. */
static void
test__cont_process__success(void **state)
{
	static struct vos_pool      pool;
	static struct vos_container cont;
	struct command_fixture     *ctx     = *state;
	struct dlck_xstream         xstream = {.tgt_id = 1};
	struct xstream_arg          xa      = {.ctrl = &ctx->ctrl, .xs = &xstream};
	struct cont_df_args         args    = {0};
	struct vos_cont_df          cont_df = {0};
	struct bundle bundle = {.xa = &xa, .ck = &ctx->ctrl.checker, .poh = vos_pool2hdl(&pool)};
	d_iov_t       value;

	memset(&pool, 0, sizeof(pool));
	memset(&cont, 0, sizeof(cont));
	cont.vc_btr_hdl.cookie = 33;
	args.ca_cont_df        = &cont_df;
	d_iov_set(&value, &args, sizeof(args));
	ctx->ctrl.checker.ck_indent_set = mock_indent_set;
	EXPECT_OUTPUT(&ctx->ctrl, "%s" DLCK_CONT_FMT "...\n\tuuid: " DF_UUIDF "\n",
		      "Check container[0]...\n\tuuid: 00000000-0000-0000-0000-000000000000\n");
	EXPECT_MOCK_INDENT_SET(&ctx->ctrl.checker, 1);
	EXPECT_VOS_CONT_OPEN_EX(vos_pool2hdl(&pool), cont_df.cd_id, &ctx->ctrl.checker, DER_SUCCESS,
				&cont);
	EXPECT_MOCK_INDENT_SET(&ctx->ctrl.checker, 0);
	EXPECT_OUTPUT(&ctx->ctrl, "%s" DLCK_CONT_FMT ": " CHECKER_OK_INFIX ".\n",
		      "Check container[0]: ok.\n");
	EXPECT_OUTPUT(&ctx->ctrl,
		      "%s" DLCK_CHECK_RESULT_PREFIX_FMT("container") ": " CHECKER_OK_INFIX ".\n",
		      "[1] container 00000000-0000-0000-0000-000000000000 check result: ok.\n");
	EXPECT_DBTREE_ITER_PROBE_PATH(cont.vc_btr_hdl, 34, -DER_NONEXIST, DER_SUCCESS);
	expect_value(__wrap_vos_cont_close, coh.cookie, (uint64_t)(uintptr_t)&cont);
	will_return(__wrap_vos_cont_close, DER_SUCCESS);

	cont_process(NULL, &value, &bundle);
	assert_int_equal(xa.status.rc, DER_SUCCESS);
}

/* An empty container tree succeeds and preserves the target status. */
static void
test__conts_process__empty_tree(void **state)
{
	static struct vos_pool  pool;
	struct command_fixture *ctx     = *state;
	struct dlck_xstream     xstream = {0};
	struct xstream_arg      xa      = {.ctrl = &ctx->ctrl, .xs = &xstream};

	memset(&pool, 0, sizeof(pool));
	pool.vp_cont_th.cookie = 55;
	EXPECT_DBTREE_ITER_PROBE_PATH(pool.vp_cont_th, 56, -DER_NONEXIST, DER_SUCCESS);

	conts_process(&xa, vos_pool2hdl(&pool), &ctx->ctrl.checker);
	assert_int_equal(xa.status.rc, DER_SUCCESS);
}

/* A fetched container reaches cont_process through the iterator callback. */
static void
test__conts_process__container_callback(void **state)
{
	static struct vos_pool  pool;
	struct command_fixture *ctx     = *state;
	struct dlck_xstream     xstream = {.tgt_id = 1};
	struct xstream_arg      xa      = {.ctrl = &ctx->ctrl, .xs = &xstream};
	struct vos_cont_df      cont_df = {0};
	struct cont_df_args     args    = {.ca_cont_df = &cont_df};

	memset(&pool, 0, sizeof(pool));
	pool.vp_cont_th.cookie          = 55;
	ctx->ctrl.checker.ck_indent_set = mock_indent_set;
	iter_fetch_result = (struct iter_fetch_result){.buffer = &args, .length = sizeof(args)};
	EXPECT_DBTREE_ITER_START(pool.vp_cont_th, 56, DER_SUCCESS);
	EXPECT_DBTREE_ITER_FETCH_ANY(56, DER_SUCCESS);
	EXPECT_OUTPUT(&ctx->ctrl, "%s" DLCK_CONT_FMT "...\n\tuuid: " DF_UUIDF "\n",
		      "Check container[0]...\n\tuuid: 00000000-0000-0000-0000-000000000000\n");
	EXPECT_MOCK_INDENT_SET(&ctx->ctrl.checker, 1);
	EXPECT_VOS_CONT_OPEN_EX(vos_pool2hdl(&pool), cont_df.cd_id, &ctx->ctrl.checker, -DER_IO,
				NULL);
	EXPECT_MOCK_INDENT_SET(&ctx->ctrl.checker, 0);
	EXPECT_OUTPUT(&ctx->ctrl, "%s" CHECKER_ERROR_INFIX DLCK_CONT_FMT ": " DF_RC "\n",
		      "error: Check container[0]: DER_IO(-2001): 'I / O error'\n");
	EXPECT_OUTPUT(&ctx->ctrl,
		      "%s" CHECKER_ERROR_INFIX DLCK_CHECK_RESULT_PREFIX_FMT("container") ": " DF_RC
											 "\n",
		      "error: [1] container 00000000-0000-0000-0000-000000000000 check result: "
		      "DER_IO(-2001): 'I / O error'\n");
	EXPECT_DBTREE_ITER_NEXT(56, -DER_NONEXIST);
	EXPECT_DBTREE_ITER_FINISH(56, DER_SUCCESS);

	conts_process(&xa, vos_pool2hdl(&pool), &ctx->ctrl.checker);
	assert_int_equal(xa.status.rc, -DER_IO);
	assert_null(iter_fetch_result.buffer);
}

#define TEST(ID, FUNC, SETUP) {"DLCK_CMD_CHECK_CONT_" #ID ": " #FUNC, FUNC, SETUP, NULL, NULL}

int
main(int argc, char **argv)
{
	const struct CMUnitTest tests[] = {
	    TEST(101, test__cont_process__open_failure, command_setup),
	    TEST(102, test__cont_process__success, command_setup),
	    TEST(103, test__conts_process__empty_tree, command_setup),
	    TEST(104, test__conts_process__container_callback, command_setup),
	};

	if (argc > 1)
		dlck_ut_filter(argc, argv);
	return cmocka_run_group_tests(tests, NULL, NULL);
}
