#include "ut_dlck_cmd_check_mock.h"
#include "ut_checker_mock.h"
#include "ut_mem_mock.h"
#include "ut_stdio_mock.h"
#include "../cmds/dlck_cmd_check.c"

static void
test_callback(d_iov_t *key, d_iov_t *value, struct bundle *bndl)
{
	check_expected_ptr(key);
	check_expected_ptr(value);
	check_expected_ptr(bndl);
}

#define EXPECT_TEST_CALLBACK(KEY, VALUE, BNDL)                                                     \
	do {                                                                                       \
		expect_value(test_callback, key, KEY);                                             \
		expect_value(test_callback, value, VALUE);                                         \
		expect_value(test_callback, bndl, BNDL);                                           \
	} while (0)

struct iterate_fixture {
	daos_handle_t tree;
	daos_handle_t iterator;
	d_iov_t       key;
	d_iov_t       value;
	struct bundle bundle;
};

static int
iterate_setup(void **state)
{
	static struct iterate_fixture ctx;

	memset(&ctx, 0, sizeof(ctx));
	ctx.tree.cookie     = 11;
	ctx.iterator.cookie = 12;
	*state              = &ctx;
	return 0;
}

/* A preparation failure is returned without trying to finish an iterator. */
static void
test__iterate__prepare_failure(void **state)
{
	struct iterate_fixture *ctx = *state;
	int                     rc;

	EXPECT_DBTREE_ITER_PREPARE(ctx->tree, -DER_NOMEM, 0);

	rc = iterate(ctx->tree, NULL, &ctx->value, test_callback, NULL);
	assert_int_equal(rc, -DER_NOMEM);
}

/* An empty tree succeeds even if finishing the iterator fails. */
static void
test__iterate__empty_tree(void **state)
{
	struct iterate_fixture *ctx = *state;
	int                     rc;

	EXPECT_DBTREE_ITER_PROBE_PATH(ctx->tree, ctx->iterator.cookie, -DER_NONEXIST, -DER_NOMEM);

	rc = iterate(ctx->tree, NULL, &ctx->value, test_callback, NULL);
	assert_int_equal(rc, DER_SUCCESS);
}

/* A probe error is preserved when finishing the iterator also fails. */
static void
test__iterate__probe_failure(void **state)
{
	struct iterate_fixture *ctx = *state;
	int                     rc;

	EXPECT_DBTREE_ITER_PROBE_PATH(ctx->tree, ctx->iterator.cookie, -DER_IO, -DER_NOMEM);

	rc = iterate(ctx->tree, NULL, &ctx->value, test_callback, NULL);
	assert_int_equal(rc, -DER_IO);
}

/* Every fetched record reaches the callback until the iterator is exhausted. */
static void
test__iterate__multiple_records(void **state)
{
	struct iterate_fixture *ctx = *state;
	int                     rc;

	EXPECT_DBTREE_ITER_START(ctx->tree, ctx->iterator.cookie, DER_SUCCESS);
	for (int index = 0; index < 2; index++) {
		EXPECT_DBTREE_ITER_FETCH(ctx->iterator.cookie, &ctx->key, &ctx->value, DER_SUCCESS);
		EXPECT_TEST_CALLBACK(&ctx->key, &ctx->value, &ctx->bundle);
		EXPECT_DBTREE_ITER_NEXT(ctx->iterator.cookie,
					index == 0 ? DER_SUCCESS : -DER_NONEXIST);
	}
	EXPECT_DBTREE_ITER_FINISH(ctx->iterator.cookie, DER_SUCCESS);

	rc = iterate(ctx->tree, &ctx->key, &ctx->value, test_callback, &ctx->bundle);
	assert_int_equal(rc, DER_SUCCESS);
}

/* A fetch failure skips the callback and finishes the iterator. */
static void
test__iterate__fetch_failure(void **state)
{
	struct iterate_fixture *ctx = *state;
	int                     rc;

	EXPECT_DBTREE_ITER_START(ctx->tree, ctx->iterator.cookie, DER_SUCCESS);
	EXPECT_DBTREE_ITER_FETCH(ctx->iterator.cookie, NULL, &ctx->value, -DER_IO);
	EXPECT_DBTREE_ITER_FINISH(ctx->iterator.cookie, DER_SUCCESS);

	rc = iterate(ctx->tree, NULL, &ctx->value, test_callback, NULL);
	assert_int_equal(rc, -DER_IO);
}

/* An advance failure is propagated after the current record is processed. */
static void
test__iterate__next_failure(void **state)
{
	struct iterate_fixture *ctx = *state;
	int                     rc;

	EXPECT_DBTREE_ITER_START(ctx->tree, ctx->iterator.cookie, DER_SUCCESS);
	EXPECT_DBTREE_ITER_FETCH(ctx->iterator.cookie, NULL, &ctx->value, DER_SUCCESS);
	EXPECT_TEST_CALLBACK(NULL, &ctx->value, NULL);
	EXPECT_DBTREE_ITER_NEXT(ctx->iterator.cookie, -DER_IO);
	EXPECT_DBTREE_ITER_FINISH(ctx->iterator.cookie, DER_SUCCESS);

	rc = iterate(ctx->tree, NULL, &ctx->value, test_callback, NULL);
	assert_int_equal(rc, -DER_IO);
}

/* A pool allocation error is reflected in the worker status and pool report. */
static void
test__pool_process__preallocation_failure(void **state)
{
	struct command_fixture *ctx     = *state;
	struct dlck_xstream     xstream = {.tgt_id = 1};
	struct xstream_arg      xa      = {.ctrl = &ctx->ctrl, .xs = &xstream};
	struct checker          worker  = {.ck_prefix = "worker: ", .ck_vprintf = mock_ck_vprintf};

	ctx->ctrl.checker.ck_prefix = "main: ";
	EXPECT_DLCK_POOL_FILE_PREALLOCATE(ctx->ctrl.engine.storage_path, ctx->file.po_uuid, 1,
					  -DER_NOSPACE);
	EXPECT_MOCK_CK_VPRINTF(&worker, "%s" CHECKER_ERROR_INFIX "VOS file allocation: " DF_RC "\n",
			       true,
			       "worker: error: VOS file allocation: DER_NOSPACE(-1007): "
			       "'No space on storage target'\n",
			       0);
	EXPECT_OUTPUT(
	    &ctx->ctrl,
	    "%s" CHECKER_ERROR_INFIX DLCK_CHECK_RESULT_PREFIX_FMT("pool     ") ": " DF_RC "\n",
	    "main: error: [1] pool      00000000-0000-0000-0000-000000000000 check result: "
	    "DER_NOSPACE(-1007): 'No space on storage target'\n");

	pool_process(&xa, &ctx->file, &worker);
	assert_int_equal(xa.status.rc, -DER_NOSPACE);
}

/* A VOS file path allocation failure is propagated to the worker and pool reports. */
static void
test__pool_process__path_allocation_failure(void **state)
{
	struct command_fixture *ctx     = *state;
	struct dlck_xstream     xstream = {.tgt_id = 1};
	struct xstream_arg      xa      = {.ctrl = &ctx->ctrl, .xs = &xstream};
	struct checker          worker  = {.ck_prefix = "", .ck_vprintf = mock_ck_vprintf};

	ctx->ctrl.checker.ck_prefix = "main: ";
	EXPECT_DLCK_POOL_FILE_PREALLOCATE(ctx->ctrl.engine.storage_path, ctx->file.po_uuid, 1,
					  DER_SUCCESS);
	EXPECT_MOCK_CK_VPRINTF(&worker, "%sVOS file allocation: " CHECKER_OK_INFIX ".\n", true,
			       "VOS file allocation: ok.\n", 0);
	EXPECT_DS_MGMT_FILE(ctx->ctrl.engine.storage_path, ctx->file.po_uuid, &xstream.tgt_id,
			    -DER_NOMEM, NULL);
	EXPECT_MOCK_CK_VPRINTF(
	    &worker, "%s" CHECKER_ERROR_INFIX "VOS file path allocation failed: " DF_RC "\n", true,
	    "error: VOS file path allocation failed: "
	    "DER_NOMEM(-1009): 'Out of memory'\n",
	    0);
	EXPECT_OUTPUT(
	    &ctx->ctrl,
	    "%s" CHECKER_ERROR_INFIX DLCK_CHECK_RESULT_PREFIX_FMT("pool     ") ": " DF_RC "\n",
	    "main: error: [1] pool      00000000-0000-0000-0000-000000000000 check result: "
	    "DER_NOMEM(-1009): 'Out of memory'\n");

	pool_process(&xa, &ctx->file, &worker);
	assert_int_equal(xa.status.rc, -DER_NOMEM);
}

/* A failed pool open is propagated through the worker status and pool report. */
static void
test__pool_process__open_failure(void **state)
{
	struct command_fixture *ctx     = *state;
	struct dlck_xstream     xstream = {.tgt_id = 1};
	struct xstream_arg      xa      = {.ctrl = &ctx->ctrl, .xs = &xstream};
	struct checker          worker  = {.ck_prefix = "", .ck_vprintf = mock_ck_vprintf};
	char                    path[]  = "/storage/pool";

	EXPECT_DLCK_POOL_FILE_PREALLOCATE(ctx->ctrl.engine.storage_path, ctx->file.po_uuid, 1,
					  DER_SUCCESS);
	EXPECT_MOCK_CK_VPRINTF(&worker, "%sVOS file allocation: " CHECKER_OK_INFIX ".\n", true,
			       "VOS file allocation: ok.\n", 0);
	EXPECT_DS_MGMT_FILE(ctx->ctrl.engine.storage_path, ctx->file.po_uuid, &xstream.tgt_id,
			    DER_SUCCESS, path);
	worker.ck_indent_set = mock_indent_set;
	EXPECT_MOCK_CK_VPRINTF(&worker, "%sCheck pool...\n\tpath: %s\n\tuuid: " DF_UUIDF "\n", true,
			       "Check pool...\n\tpath: /storage/pool\n\tuuid: "
			       "00000000-0000-0000-0000-000000000000\n",
			       0);
	EXPECT_MOCK_INDENT_SET(&worker, 1);
	EXPECT_VOS_POOL_OPEN_METRICS(path, ctx->file.po_uuid, &worker, -DER_IO, NULL);
	EXPECT_MOCK_INDENT_SET(&worker, 0);
	EXPECT_MOCK_CK_VPRINTF(&worker, "%s" CHECKER_ERROR_INFIX "Check pool: " DF_RC "\n", true,
			       "error: Check pool: DER_IO(-2001): 'I / O error'\n", 0);
	EXPECT_OUTPUT(&ctx->ctrl,
		      "%s" CHECKER_ERROR_INFIX DLCK_CHECK_RESULT_PREFIX_FMT("pool     ") ": " DF_RC
											 "\n",
		      "error: [1] pool      00000000-0000-0000-0000-000000000000 check result: "
		      "DER_IO(-2001): 'I / O error'\n");
	expect_value(__wrap_d_free, ptr, path);

	pool_process(&xa, &ctx->file, &worker);
	assert_int_equal(xa.status.rc, -DER_IO);
}

/* A successful pool open closes containers and frees the pool path. */
static void
test__pool_process__success(void **state)
{
	static struct vos_pool  pool;
	struct command_fixture *ctx     = *state;
	struct dlck_xstream     xstream = {.tgt_id = 1};
	struct xstream_arg      xa      = {.ctrl = &ctx->ctrl, .xs = &xstream};
	struct checker          worker  = {.ck_prefix = "", .ck_vprintf = mock_ck_vprintf};
	char                    path[]  = "/storage/pool";

	memset(&pool, 0, sizeof(pool));
	pool.vp_cont_th.cookie = 67;
	EXPECT_DLCK_POOL_FILE_PREALLOCATE(ctx->ctrl.engine.storage_path, ctx->file.po_uuid, 1,
					  DER_SUCCESS);
	EXPECT_MOCK_CK_VPRINTF(&worker, "%sVOS file allocation: " CHECKER_OK_INFIX ".\n", true,
			       "VOS file allocation: ok.\n", 0);
	EXPECT_DS_MGMT_FILE(ctx->ctrl.engine.storage_path, ctx->file.po_uuid, &xstream.tgt_id,
			    DER_SUCCESS, path);
	worker.ck_indent_set = mock_indent_set;
	EXPECT_MOCK_CK_VPRINTF(&worker, "%sCheck pool...\n\tpath: %s\n\tuuid: " DF_UUIDF "\n", true,
			       "Check pool...\n\tpath: /storage/pool\n\tuuid: "
			       "00000000-0000-0000-0000-000000000000\n",
			       0);
	EXPECT_MOCK_INDENT_SET(&worker, 1);
	EXPECT_VOS_POOL_OPEN_METRICS(path, ctx->file.po_uuid, &worker, DER_SUCCESS, &pool);
	EXPECT_MOCK_INDENT_SET(&worker, 0);
	EXPECT_MOCK_CK_VPRINTF(&worker, "%sCheck pool: " CHECKER_OK_INFIX ".\n", true,
			       "Check pool: ok.\n", 0);
	EXPECT_OUTPUT(&ctx->ctrl,
		      "%s" DLCK_CHECK_RESULT_PREFIX_FMT("pool     ") ": " CHECKER_OK_INFIX ".\n",
		      "[1] pool      00000000-0000-0000-0000-000000000000 check result: ok.\n");
	EXPECT_DBTREE_ITER_PROBE_PATH(pool.vp_cont_th, 78, -DER_NONEXIST, DER_SUCCESS);
	expect_value(__wrap_vos_pool_close, poh.cookie, (uint64_t)(uintptr_t)&pool);
	will_return(__wrap_vos_pool_close, DER_SUCCESS);
	expect_value(__wrap_d_free, ptr, path);

	pool_process(&xa, &ctx->file, &worker);
	assert_int_equal(xa.status.rc, DER_SUCCESS);
}

/* exec_one skips files that do not target the current xstream. */
static void
test__exec_one__skips_unrequested_target(void **state)
{
	struct command_fixture *ctx     = *state;
	struct dlck_xstream     xstream = {.tgt_id = 1};
	struct xstream_arg      xa      = {.ctrl = &ctx->ctrl, .xs = &xstream};

	d_list_add(&ctx->file.link, &ctx->ctrl.files.list);
	exec_one(&xa);
	assert_int_equal(xa.status.rc, DER_SUCCESS);
}

/* A worker initialization failure is recorded and prevents pool processing. */
static void
test__exec_one__worker_init_failure(void **state)
{
	struct command_fixture *ctx     = *state;
	struct dlck_xstream     xstream = {.tgt_id = 1};
	struct xstream_arg      xa      = {.ctrl = &ctx->ctrl, .xs = &xstream};

	ctx->ctrl.log_dir = "/logs";
	d_list_add(&ctx->file.link, &ctx->ctrl.files.list);
	dlck_bitmap_setbit32(&ctx->file.targets_bitmap, xstream.tgt_id);
	EXPECT_DLCK_CHECKER_WORKER_INIT(ctx, &ctx->file, xstream.tgt_id, -DER_IO, NULL);

	exec_one(&xa);
	assert_int_equal(xa.status.rc, -DER_IO);
}

/* exec_one continues to the next file after a pool failure and finalizes each worker. */
static void
test__exec_one__processes_file_and_finalizes_worker(void **state)
{
	struct command_fixture *ctx     = *state;
	struct dlck_xstream     xstream = {.tgt_id = 1};
	struct xstream_arg      xa      = {.ctrl = &ctx->ctrl, .xs = &xstream};
	struct checker          worker  = {.ck_prefix = "worker: ", .ck_vprintf = mock_ck_vprintf};
	struct dlck_file        next_file = {0};

	ctx->ctrl.log_dir = "/logs";
	d_list_add(&ctx->file.link, &ctx->ctrl.files.list);
	d_list_add(&next_file.link, &ctx->ctrl.files.list);
	dlck_bitmap_setbit32(&ctx->file.targets_bitmap, xstream.tgt_id);
	dlck_bitmap_setbit32(&next_file.targets_bitmap, xstream.tgt_id);
	EXPECT_DLCK_CHECKER_WORKER_INIT(ctx, &next_file, xstream.tgt_id, DER_SUCCESS, &worker);
	EXPECT_DLCK_CHECKER_WORKER_INIT(ctx, &ctx->file, xstream.tgt_id, DER_SUCCESS, &worker);
	for (int index = 0; index < 2; index++) {
		struct dlck_file *file = index == 0 ? &next_file : &ctx->file;

		EXPECT_DLCK_POOL_FILE_PREALLOCATE(ctx->ctrl.engine.storage_path, file->po_uuid,
						  xstream.tgt_id, -DER_NOSPACE);
		expect_any(mock_ck_vprintf, ck);
		expect_string(mock_ck_vprintf, fmt,
			      "%s" CHECKER_ERROR_INFIX "VOS file allocation: " DF_RC "\n");
		expect_string(mock_ck_vprintf, output,
			      "worker: error: VOS file allocation: DER_NOSPACE(-1007): "
			      "'No space on storage target'\n");
		will_return(mock_ck_vprintf, true);
		will_return(mock_ck_vprintf, 0);
		EXPECT_OUTPUT(
		    &ctx->ctrl,
		    "%s" CHECKER_ERROR_INFIX DLCK_CHECK_RESULT_PREFIX_FMT("pool     ") ": " DF_RC
										       "\n",
		    "error: [1] pool      00000000-0000-0000-0000-000000000000 check result: "
		    "DER_NOSPACE(-1007): 'No space on storage target'\n");
	}
	expect_any(__wrap_dlck_checker_worker_fini, ck);
	expect_any(__wrap_dlck_checker_worker_fini, ck);

	exec_one(&xa);
	assert_int_equal(xa.status.rc, -DER_NOSPACE);
}

/* A log directory template allocation failure stops before engine initialization. */
static void
test__dlck_cmd_check__template_allocation_failure(void **unused)
{
	struct dlck_control ctrl = {0};
	int                 rc;

	ctrl.common.log_dir     = "/tmp";
	ctrl.checker.ck_prefix  = "main: ";
	ctrl.checker.ck_vprintf = mock_ck_vprintf;
	EXPECT_D_ASPRINTF2("%s/dlck_check_XXXXXX", NULL, -1);
	EXPECT_MOCK_CK_VPRINTF(
	    &ctrl.checker,
	    "%s" CHECKER_ERROR_INFIX "Cannot allocate log directory path: " DF_RC "\n", true,
	    "main: error: Cannot allocate log directory path: "
	    "DER_NOMEM(-1009): 'Out of memory'\n",
	    0);

	rc = dlck_cmd_check(&ctrl);
	assert_int_equal(rc, -DER_NOMEM);
}

/* A failed engine start finalizes the initialized engine and frees the template. */
static void
test__dlck_cmd_check__engine_start_failure(void **state)
{
	struct command_fixture *ctx = *state;
	int                     rc;

	EXPECT_LOG_DIRECTORY(ctx);
	EXPECT_DLCK_ENGINE_INIT(ctx, DER_SUCCESS);
	EXPECT_ENGINE_CALL(__wrap_dlck_engine_start, ctx, -DER_IO);
	EXPECT_OUTPUT(&ctx->ctrl, CHECKER_ERROR_INFIX DF_RC "\n",
		      "error: DER_IO(-2001): 'I / O error'\n");
	EXPECT_ENGINE_CALL(__wrap_dlck_engine_fini, ctx, DER_SUCCESS);
	expect_value(__wrap_d_free, ptr, ctx->template);

	rc = dlck_cmd_check(&ctx->ctrl);
	assert_int_equal(rc, -DER_IO);
}

/* A failed engine initialization releases the template without starting the engine. */
static void
test__dlck_cmd_check__engine_init_failure(void **state)
{
	struct command_fixture *ctx = *state;
	int                     rc;

	EXPECT_LOG_DIRECTORY(ctx);
	EXPECT_DLCK_ENGINE_INIT(ctx, -DER_NOMEM);
	EXPECT_OUTPUT(&ctx->ctrl, CHECKER_ERROR_INFIX DF_RC "\n",
		      "error: DER_NOMEM(-1009): 'Out of memory'\n");
	expect_value(__wrap_d_free, ptr, ctx->template);

	rc = dlck_cmd_check(&ctx->ctrl);
	assert_int_equal(rc, -DER_NOMEM);
}

/* A log directory creation failure maps errno and frees the template. */
static void
test__dlck_cmd_check__mkdir_failure(void **state)
{
	struct command_fixture *ctx = *state;
	int                     rc;

	EXPECT_D_ASPRINTF2("%s/dlck_check_XXXXXX", ctx->template, 1);
	expect_value(__wrap_mkdtemp, template, ctx->template);
	will_return(__wrap_mkdtemp, NULL);
	will_return(__wrap_mkdtemp, EACCES);
	EXPECT_OUTPUT(&ctx->ctrl,
		      "%s" CHECKER_ERROR_INFIX "Cannot create log directory: " DF_RC "\n",
		      "error: Cannot create log directory: "
		      "DER_NO_PERM(-1001): 'Operation not permitted'\n");
	expect_value(__wrap_d_free, ptr, ctx->template);

	rc = dlck_cmd_check(&ctx->ctrl);
	assert_int_equal(rc, daos_errno2der(EACCES));
	assert_null(ctx->ctrl.log_dir);
}

/* No discovered pools stops the engine without allocating target statuses. */
static void
test__dlck_cmd_check__no_pools(void **state)
{
	struct command_fixture *ctx = *state;
	int                     rc;

	EXPECT_LOG_DIRECTORY(ctx);
	EXPECT_DLCK_ENGINE_INIT(ctx, DER_SUCCESS);
	EXPECT_ENGINE_CALL(__wrap_dlck_engine_start, ctx, DER_SUCCESS);
	EXPECT_OUTPUT(&ctx->ctrl, CHECKER_OK_INFIX ".\n", "ok.\n");
	EXPECT_OUTPUT(&ctx->ctrl, "%sRead the list of pools... ", "Read the list of pools... ");
	EXPECT_DLCK_POOL_LIST(&ctx->ctrl.files.list, DER_SUCCESS);
	EXPECT_OUTPUT(&ctx->ctrl, CHECKER_OK_INFIX ".\n", "ok.\n");
	EXPECT_OUTPUT(&ctx->ctrl, "%sNo pools exist. Exiting...\n", "No pools exist. Exiting...\n");
	EXPECT_ENGINE_CALL(__wrap_dlck_engine_stop, ctx, DER_SUCCESS);
	EXPECT_ENGINE_CALL(__wrap_dlck_engine_fini, ctx, DER_SUCCESS);
	expect_value(__wrap_d_free, ptr, ctx->template);

	rc = dlck_cmd_check(&ctx->ctrl);
	assert_int_equal(rc, DER_SUCCESS);
}

/* Pool discovery errors stop and finalize the started engine. */
static void
test__dlck_cmd_check__pool_list_failure(void **state)
{
	struct command_fixture *ctx = *state;
	int                     rc;

	EXPECT_STARTED_ENGINE(ctx);
	EXPECT_OUTPUT(&ctx->ctrl, "%sRead the list of pools... ", "Read the list of pools... ");
	EXPECT_DLCK_POOL_LIST(&ctx->ctrl.files.list, -DER_IO);
	EXPECT_OUTPUT(&ctx->ctrl, CHECKER_ERROR_INFIX DF_RC "\n",
		      "error: DER_IO(-2001): 'I / O error'\n");
	EXPECT_ENGINE_CALL(__wrap_dlck_engine_stop, ctx, DER_SUCCESS);
	EXPECT_ENGINE_CALL(__wrap_dlck_engine_fini, ctx, DER_SUCCESS);
	expect_value(__wrap_d_free, ptr, ctx->template);

	rc = dlck_cmd_check(&ctx->ctrl);
	assert_int_equal(rc, -DER_IO);
}

/* Pool directory failures stop before target status allocation and execution. */
static void
test__dlck_cmd_check__pool_mkdir_failure(void **state)
{
	struct command_fixture *ctx = *state;
	int                     rc;

	d_list_add(&ctx->file.link, &ctx->ctrl.files.list);
	EXPECT_STARTED_ENGINE(ctx);
	EXPECT_DLCK_POOL_MKDIR_ALL(ctx, -DER_NO_PERM);
	EXPECT_OUTPUT(&ctx->ctrl, CHECKER_ERROR_INFIX DF_RC "\n",
		      "error: DER_NO_PERM(-1001): 'Operation not permitted'\n");
	EXPECT_ENGINE_CALL(__wrap_dlck_engine_stop, ctx, DER_SUCCESS);
	EXPECT_ENGINE_CALL(__wrap_dlck_engine_fini, ctx, DER_SUCCESS);
	expect_value(__wrap_d_free, ptr, ctx->template);

	rc = dlck_cmd_check(&ctx->ctrl);
	assert_int_equal(rc, -DER_NO_PERM);
}

/* Target status allocation failure stops the engine and returns out of memory. */
static void
test__dlck_cmd_check__status_allocation_failure(void **state)
{
	struct command_fixture *ctx = *state;
	int                     rc;

	d_list_add(&ctx->file.link, &ctx->ctrl.files.list);
	EXPECT_STARTED_ENGINE(ctx);
	EXPECT_DLCK_POOL_MKDIR_ALL(ctx, DER_SUCCESS);
	EXPECT_OUTPUT(&ctx->ctrl, CHECKER_OK_INFIX ".\n", "ok.\n");
	EXPECT_D_CALLOC(2, sizeof(struct checker_status), NULL);
	EXPECT_OUTPUT(&ctx->ctrl, "%s" CHECKER_ERROR_INFIX ": " DF_RC "\n",
		      "error: : DER_NOMEM(-1009): 'Out of memory'\n");
	EXPECT_ENGINE_CALL(__wrap_dlck_engine_stop, ctx, DER_SUCCESS);
	EXPECT_ENGINE_CALL(__wrap_dlck_engine_fini, ctx, DER_SUCCESS);
	expect_value(__wrap_d_free, ptr, ctx->template);

	rc = dlck_cmd_check(&ctx->ctrl);
	assert_int_equal(rc, -DER_NOMEM);
}

/* Execution failure frees target statuses and stops the engine without reporting. */
static void
test__dlck_cmd_check__execution_failure(void **state)
{
	struct command_fixture *ctx = *state;
	int                     rc;

	d_list_add(&ctx->file.link, &ctx->ctrl.files.list);
	EXPECT_STARTED_ENGINE(ctx);
	EXPECT_DLCK_POOL_MKDIR_ALL(ctx, DER_SUCCESS);
	EXPECT_OUTPUT(&ctx->ctrl, CHECKER_OK_INFIX ".\n", "ok.\n");
	EXPECT_D_CALLOC(2, sizeof(struct checker_status), ctx->statuses);
	EXPECT_EXEC(ctx, -DER_IO);
	expect_value(__wrap_d_free, ptr, ctx->statuses);
	EXPECT_ENGINE_CALL(__wrap_dlck_engine_stop, ctx, DER_SUCCESS);
	EXPECT_ENGINE_CALL(__wrap_dlck_engine_fini, ctx, DER_SUCCESS);
	expect_value(__wrap_d_free, ptr, ctx->template);

	rc = dlck_cmd_check(&ctx->ctrl);
	assert_int_equal(rc, -DER_IO);
}

/* Successful execution reports all target statuses and releases its resources. */
static void
test__dlck_cmd_check__success(void **state)
{
	struct command_fixture *ctx = *state;
	int                     rc;

	d_list_add(&ctx->file.link, &ctx->ctrl.files.list);
	EXPECT_LOG_DIRECTORY(ctx);
	EXPECT_DLCK_ENGINE_INIT(ctx, DER_SUCCESS);
	EXPECT_ENGINE_CALL(__wrap_dlck_engine_start, ctx, DER_SUCCESS);
	EXPECT_OUTPUT(&ctx->ctrl, CHECKER_OK_INFIX ".\n", "ok.\n");
	EXPECT_DLCK_POOL_MKDIR_ALL(ctx, DER_SUCCESS);
	EXPECT_OUTPUT(&ctx->ctrl, CHECKER_OK_INFIX ".\n", "ok.\n");
	EXPECT_D_CALLOC(2, sizeof(struct checker_status), ctx->statuses);
	EXPECT_EXEC(ctx, DER_SUCCESS);
	EXPECT_OUTPUT(&ctx->ctrl, "%sStop the engine... ", "Stop the engine... ");
	EXPECT_ENGINE_CALL(__wrap_dlck_engine_stop, ctx, DER_SUCCESS);
	EXPECT_ENGINE_CALL(__wrap_dlck_engine_fini, ctx, DER_SUCCESS);
	EXPECT_OUTPUT(&ctx->ctrl, CHECKER_OK_INFIX ".\n", "ok.\n");
	EXPECT_DLCK_REPORT_RESULTS(ctx->statuses, 2, &ctx->ctrl.checker);
	expect_value(__wrap_d_free, ptr, ctx->statuses);
	expect_value(__wrap_d_free, ptr, ctx->template);

	rc = dlck_cmd_check(&ctx->ctrl);
	assert_int_equal(rc, DER_SUCCESS);
}

/* A stop failure is returned after reporting results, without finalizing the engine. */
static void
test__dlck_cmd_check__engine_stop_failure(void **state)
{
	struct command_fixture *ctx = *state;
	int                     rc;

	d_list_add(&ctx->file.link, &ctx->ctrl.files.list);
	EXPECT_STARTED_ENGINE(ctx);
	EXPECT_DLCK_POOL_MKDIR_ALL(ctx, DER_SUCCESS);
	EXPECT_OUTPUT(&ctx->ctrl, CHECKER_OK_INFIX ".\n", "ok.\n");
	EXPECT_D_CALLOC(2, sizeof(struct checker_status), ctx->statuses);
	EXPECT_EXEC(ctx, DER_SUCCESS);
	EXPECT_OUTPUT(&ctx->ctrl, "%sStop the engine... ", "Stop the engine... ");
	EXPECT_ENGINE_CALL(__wrap_dlck_engine_stop, ctx, -DER_BUSY);
	EXPECT_OUTPUT(&ctx->ctrl, CHECKER_ERROR_INFIX DF_RC "\n",
		      "error: DER_BUSY(-1012): 'Device or resource busy'\n");
	EXPECT_DLCK_REPORT_RESULTS(ctx->statuses, 2, &ctx->ctrl.checker);
	expect_value(__wrap_d_free, ptr, ctx->statuses);
	expect_value(__wrap_d_free, ptr, ctx->template);

	rc = dlck_cmd_check(&ctx->ctrl);
	assert_int_equal(rc, -DER_BUSY);
}

#define TEST(ID, FUNC, SETUP) {"DLCK_CMD_CHECK_" #ID ": " #FUNC, FUNC, SETUP, NULL, NULL}

int
main(int argc, char **argv)
{
	const struct CMUnitTest tests[] = {
	    TEST(101, test__iterate__prepare_failure, iterate_setup),
	    TEST(102, test__iterate__empty_tree, iterate_setup),
	    TEST(103, test__iterate__probe_failure, iterate_setup),
	    TEST(104, test__iterate__multiple_records, iterate_setup),
	    TEST(105, test__iterate__fetch_failure, iterate_setup),
	    TEST(106, test__iterate__next_failure, iterate_setup),
	    TEST(107, test__pool_process__preallocation_failure, command_setup),
	    TEST(108, test__pool_process__path_allocation_failure, command_setup),
	    TEST(109, test__pool_process__open_failure, command_setup),
	    TEST(110, test__pool_process__success, command_setup),
	    TEST(111, test__exec_one__skips_unrequested_target, command_setup),
	    TEST(112, test__exec_one__worker_init_failure, command_setup),
	    TEST(113, test__exec_one__processes_file_and_finalizes_worker, command_setup),
	    TEST(114, test__dlck_cmd_check__template_allocation_failure, NULL),
	    TEST(115, test__dlck_cmd_check__engine_start_failure, command_setup),
	    TEST(116, test__dlck_cmd_check__engine_init_failure, command_setup),
	    TEST(117, test__dlck_cmd_check__mkdir_failure, command_setup),
	    TEST(118, test__dlck_cmd_check__no_pools, command_setup),
	    TEST(119, test__dlck_cmd_check__pool_list_failure, command_setup),
	    TEST(120, test__dlck_cmd_check__pool_mkdir_failure, command_setup),
	    TEST(121, test__dlck_cmd_check__status_allocation_failure, command_setup),
	    TEST(122, test__dlck_cmd_check__execution_failure, command_setup),
	    TEST(123, test__dlck_cmd_check__success, command_setup),
	    TEST(124, test__dlck_cmd_check__engine_stop_failure, command_setup),
	};

	if (argc > 1)
		dlck_ut_filter(argc, argv);
	return cmocka_run_group_tests(tests, NULL, NULL);
}
