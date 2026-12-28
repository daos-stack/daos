#ifndef __UT_DLCK_CMD_CHECK_MOCK_H__
#define __UT_DLCK_CMD_CHECK_MOCK_H__

#include <stdarg.h>
#include <stddef.h>
#include <setjmp.h>
#include <stdint.h>
#include <cmocka.h>

#define DAOS_PMEM_BUILD
#include <daos/mem.h>
#include <daos_srv/mgmt_tgt_common.h>
#include <daos_srv/vos.h>
#include "../../../vos/vos_internal.h"
#include "../dlck_args.h"
#include "../dlck_bitmap.h"
#include "../dlck_checker.h"
#include "../dlck_engine.h"
#include "../dlck_pool.h"
#include "../dlck_report.h"
#include "../cmds/dlck_cmd_check_internal.h"
#include "dlck_ut.h"
#include "ut_checker_mock.h"
#include "ut_mem_mock.h"
#include "ut_stdio_mock.h"

struct iter_fetch_result {
	void  *buffer;
	size_t length;
};

extern struct iter_fetch_result iter_fetch_result;

struct command_fixture {
	struct dlck_control   ctrl;
	struct dlck_engine    engine;
	struct checker_status statuses[2];
	struct dlck_file      file;
	char template[32];
};

int
command_setup(void **state);
void
mock_indent_set(struct checker *ck);

#define EXPECT_ILOG_ROOT_IS_VALID(ILOG, CK, RC)                                                    \
	do {                                                                                       \
		expect_value(__wrap_ilog_root_is_valid, ilog_df, ILOG);                            \
		expect_value(__wrap_ilog_root_is_valid, ck, CK);                                   \
		will_return(__wrap_ilog_root_is_valid, RC);                                        \
	} while (0)

#define EXPECT_DBTREE_CHECK_INPLACE(ROOT, UMA, PRIV, TREE_CLASS, CK, RC)                           \
	do {                                                                                       \
		expect_value(__wrap_dbtree_check_inplace, root, ROOT);                             \
		expect_value(__wrap_dbtree_check_inplace, uma, UMA);                               \
		expect_value(__wrap_dbtree_check_inplace, priv, PRIV);                             \
		expect_value(__wrap_dbtree_check_inplace, tree_class, TREE_CLASS);                 \
		expect_value(__wrap_dbtree_check_inplace, ck, CK);                                 \
		will_return(__wrap_dbtree_check_inplace, RC);                                      \
	} while (0)

#define EXPECT_MOCK_INDENT_SET(CK, LEVEL)                                                          \
	do {                                                                                       \
		expect_value(mock_indent_set, ck, CK);                                             \
		expect_value(mock_indent_set, ck->ck_level, LEVEL);                                \
	} while (0)

#define EXPECT_DLCK_ENGINE_INIT(CTX, RC)                                                           \
	do {                                                                                       \
		expect_value(__wrap_dlck_engine_init, args, &(CTX)->ctrl.engine);                  \
		will_return(__wrap_dlck_engine_init, RC);                                          \
		if ((RC) == DER_SUCCESS)                                                           \
			will_return(__wrap_dlck_engine_init, &(CTX)->engine);                      \
	} while (0)

#define EXPECT_ENGINE_CALL(MOCK, CTX, RC)                                                          \
	do {                                                                                       \
		expect_value(MOCK, engine, &(CTX)->engine);                                        \
		will_return(MOCK, RC);                                                             \
	} while (0)

#define EXPECT_DLCK_POOL_LIST(FILE_LIST, RC)                                                       \
	do {                                                                                       \
		expect_value(__wrap_dlck_pool_list, file_list, FILE_LIST);                         \
		will_return(__wrap_dlck_pool_list, RC);                                            \
	} while (0)

#define EXPECT_DLCK_POOL_MKDIR_ALL(CTX, RC)                                                        \
	do {                                                                                       \
		EXPECT_OUTPUT(&(CTX)->ctrl, "%sCreate pools directories... ",                      \
			      "Create pools directories... ");                                     \
		expect_value(__wrap_dlck_pool_mkdir_all, storage_path,                             \
			     (CTX)->ctrl.engine.storage_path);                                     \
		expect_value(__wrap_dlck_pool_mkdir_all, files, &(CTX)->ctrl.files.list);          \
		expect_value(__wrap_dlck_pool_mkdir_all, ck, &(CTX)->ctrl.checker);                \
		will_return(__wrap_dlck_pool_mkdir_all, RC);                                       \
	} while (0)

#define EXPECT_EXEC(CTX, RC)                                                                       \
	do {                                                                                       \
		expect_value(__wrap_dlck_engine_exec_all, engine, &(CTX)->engine);                 \
		expect_value(__wrap_dlck_engine_exec_all, arg_alloc_fn_arg, &(CTX)->ctrl);         \
		expect_value(__wrap_dlck_engine_exec_all, arg_free_fn_arg, (CTX)->statuses);       \
		expect_value(__wrap_dlck_engine_exec_all, worker, exec_one);                       \
		expect_value(__wrap_dlck_engine_exec_all, ck, &(CTX)->ctrl.checker);               \
		will_return(__wrap_dlck_engine_exec_all, RC);                                      \
	} while (0)

#define EXPECT_DLCK_REPORT_RESULTS(STS, TARGETS, CK)                                               \
	do {                                                                                       \
		expect_value(__wrap_dlck_report_results, sts, STS);                                \
		expect_value(__wrap_dlck_report_results, targets, TARGETS);                        \
		expect_value(__wrap_dlck_report_results, ck, CK);                                  \
	} while (0)

#define EXPECT_DLCK_CHECKER_WORKER_INIT(CTX, FILE, TARGET, RC, WORKER)                             \
	do {                                                                                       \
		expect_value(__wrap_dlck_checker_worker_init, options,                             \
			     &(CTX)->ctrl.common.options);                                         \
		expect_value(__wrap_dlck_checker_worker_init, log_dir, (CTX)->ctrl.log_dir);       \
		expect_value(__wrap_dlck_checker_worker_init, po_uuid, (FILE)->po_uuid);           \
		expect_value(__wrap_dlck_checker_worker_init, tgt_id, TARGET);                     \
		expect_value(__wrap_dlck_checker_worker_init, main_ck, &(CTX)->ctrl.checker);      \
		will_return(__wrap_dlck_checker_worker_init, RC);                                  \
		if ((RC) == DER_SUCCESS)                                                           \
			will_return(__wrap_dlck_checker_worker_init, WORKER);                      \
	} while (0)

#define EXPECT_DLCK_POOL_FILE_PREALLOCATE(STORAGE_PATH, PO_UUID, TGT_ID, RC)                       \
	do {                                                                                       \
		expect_value(__wrap_dlck_pool_file_preallocate, storage_path, STORAGE_PATH);       \
		expect_value(__wrap_dlck_pool_file_preallocate, po_uuid, PO_UUID);                 \
		expect_value(__wrap_dlck_pool_file_preallocate, tgt_id, TGT_ID);                   \
		will_return(__wrap_dlck_pool_file_preallocate, RC);                                \
	} while (0)

#define EXPECT_DS_MGMT_FILE(DIR, POOL_UUID, IDX, RC, PATH)                                         \
	do {                                                                                       \
		expect_value(__wrap_ds_mgmt_file, dir, DIR);                                       \
		expect_value(__wrap_ds_mgmt_file, pool_uuid, POOL_UUID);                           \
		expect_string(__wrap_ds_mgmt_file, fname, VOS_FILE);                               \
		expect_value(__wrap_ds_mgmt_file, idx, IDX);                                       \
		will_return(__wrap_ds_mgmt_file, RC);                                              \
		if ((RC) == DER_SUCCESS)                                                           \
			will_return(__wrap_ds_mgmt_file, PATH);                                    \
	} while (0)

#define EXPECT_VOS_POOL_OPEN_METRICS(PATH, UUID, CK, RC, POH)                                      \
	do {                                                                                       \
		expect_string(__wrap_vos_pool_open_metrics, path, PATH);                           \
		expect_value(__wrap_vos_pool_open_metrics, uuid, UUID);                            \
		expect_value(__wrap_vos_pool_open_metrics, flags, DLCK_POOL_OPEN_FLAGS);           \
		expect_value(__wrap_vos_pool_open_metrics, metrics, NULL);                         \
		expect_value(__wrap_vos_pool_open_metrics, ck, CK);                                \
		will_return(__wrap_vos_pool_open_metrics, RC);                                     \
		if ((RC) == DER_SUCCESS)                                                           \
			will_return(__wrap_vos_pool_open_metrics, (uint64_t)(uintptr_t)(POH));     \
	} while (0)

#define EXPECT_VOS_CONT_OPEN_EX(POH, UUID, CK, RC, COH)                                            \
	do {                                                                                       \
		expect_value(__wrap_vos_cont_open_ex, poh.cookie, (POH).cookie);                   \
		expect_value(__wrap_vos_cont_open_ex, co_uuid, UUID);                              \
		expect_value(__wrap_vos_cont_open_ex, ck, CK);                                     \
		will_return(__wrap_vos_cont_open_ex, RC);                                          \
		if ((RC) == DER_SUCCESS)                                                           \
			will_return(__wrap_vos_cont_open_ex, (uint64_t)(uintptr_t)(COH));          \
	} while (0)

#define EXPECT_DBTREE_OPEN_INPLACE(ROOT, UMA, RC, TREE)                                            \
	do {                                                                                       \
		expect_value(__wrap_dbtree_open_inplace, root, ROOT);                              \
		expect_value(__wrap_dbtree_open_inplace, uma, UMA);                                \
		will_return(__wrap_dbtree_open_inplace, RC);                                       \
		if ((RC) == DER_SUCCESS)                                                           \
			will_return(__wrap_dbtree_open_inplace, (TREE).cookie);                    \
	} while (0)

#define EXPECT_DBTREE_CLOSE(TREE, RC)                                                              \
	do {                                                                                       \
		expect_value(__wrap_dbtree_close, toh.cookie, (TREE).cookie);                      \
		will_return(__wrap_dbtree_close, RC);                                              \
	} while (0)

#define EXPECT_DBTREE_ITER_PREPARE(TREE, RC, ITER)                                                 \
	do {                                                                                       \
		expect_value(__wrap_dbtree_iter_prepare, toh.cookie, (TREE).cookie);               \
		expect_value(__wrap_dbtree_iter_prepare, options, 0);                              \
		will_return(__wrap_dbtree_iter_prepare, RC);                                       \
		if ((RC) == DER_SUCCESS)                                                           \
			will_return(__wrap_dbtree_iter_prepare, ITER);                             \
	} while (0)

#define EXPECT_DBTREE_ITER_PROBE(ITER, RC)                                                         \
	do {                                                                                       \
		expect_value(__wrap_dbtree_iter_probe, ih.cookie, ITER);                           \
		expect_value(__wrap_dbtree_iter_probe, opc, BTR_PROBE_FIRST);                      \
		expect_value(__wrap_dbtree_iter_probe, intent, DAOS_INTENT_CHECK);                 \
		expect_value(__wrap_dbtree_iter_probe, key, NULL);                                 \
		expect_value(__wrap_dbtree_iter_probe, anchor, NULL);                              \
		will_return(__wrap_dbtree_iter_probe, RC);                                         \
	} while (0)

#define EXPECT_DBTREE_ITER_FINISH(ITER, RC)                                                        \
	do {                                                                                       \
		expect_value(__wrap_dbtree_iter_finish, ih.cookie, ITER);                          \
		will_return(__wrap_dbtree_iter_finish, RC);                                        \
	} while (0)

#define EXPECT_DBTREE_ITER_START(TREE, ITER, PROBE_RC)                                             \
	do {                                                                                       \
		EXPECT_DBTREE_ITER_PREPARE(TREE, DER_SUCCESS, ITER);                               \
		EXPECT_DBTREE_ITER_PROBE(ITER, PROBE_RC);                                          \
	} while (0)

#define EXPECT_DBTREE_ITER_PROBE_PATH(TREE, ITER, PROBE_RC, FINISH_RC)                             \
	do {                                                                                       \
		EXPECT_DBTREE_ITER_START(TREE, ITER, PROBE_RC);                                    \
		EXPECT_DBTREE_ITER_FINISH(ITER, FINISH_RC);                                        \
	} while (0)

#define EXPECT_DBTREE_ITER_FETCH_ANY(ITER, RC)                                                     \
	do {                                                                                       \
		expect_value(__wrap_dbtree_iter_fetch, ih.cookie, ITER);                           \
		expect_any(__wrap_dbtree_iter_fetch, key);                                         \
		expect_any(__wrap_dbtree_iter_fetch, value);                                       \
		expect_value(__wrap_dbtree_iter_fetch, anchor, NULL);                              \
		will_return(__wrap_dbtree_iter_fetch, RC);                                         \
	} while (0)

#define EXPECT_DBTREE_ITER_FETCH(ITER, KEY, VALUE, RC)                                             \
	do {                                                                                       \
		expect_value(__wrap_dbtree_iter_fetch, ih.cookie, ITER);                           \
		expect_value(__wrap_dbtree_iter_fetch, key, KEY);                                  \
		expect_value(__wrap_dbtree_iter_fetch, value, VALUE);                              \
		expect_value(__wrap_dbtree_iter_fetch, anchor, NULL);                              \
		will_return(__wrap_dbtree_iter_fetch, RC);                                         \
	} while (0)

#define EXPECT_DBTREE_ITER_NEXT(ITER, RC)                                                          \
	do {                                                                                       \
		expect_value(__wrap_dbtree_iter_next, ih.cookie, ITER);                            \
		will_return(__wrap_dbtree_iter_next, RC);                                          \
	} while (0)

#define EXPECT_OUTPUT(CTRL, FMT, OUTPUT)                                                           \
	EXPECT_MOCK_CK_VPRINTF(&(CTRL)->checker, FMT, true, OUTPUT, 0)

#define EXPECT_LOG_DIRECTORY(CTX)                                                                  \
	do {                                                                                       \
		EXPECT_D_ASPRINTF2("%s/dlck_check_XXXXXX", (CTX)->template, 1);                    \
		expect_value(__wrap_mkdtemp, template, (CTX)->template);                           \
		will_return(__wrap_mkdtemp, (CTX)->template);                                      \
		EXPECT_MOCK_CK_VPRINTF(&(CTX)->ctrl.checker, "%sLog directory: %s\n", true,        \
				       "Log directory: /tmp/dlck_check_XXXXXX\n", 0);              \
		EXPECT_MOCK_CK_VPRINTF(&(CTX)->ctrl.checker, "%sStart the engine... ", true,       \
				       "Start the engine... ", 0);                                 \
	} while (0)

#define EXPECT_STARTED_ENGINE(CTX)                                                                 \
	do {                                                                                       \
		EXPECT_LOG_DIRECTORY(CTX);                                                         \
		EXPECT_DLCK_ENGINE_INIT(CTX, DER_SUCCESS);                                         \
		EXPECT_ENGINE_CALL(__wrap_dlck_engine_start, CTX, DER_SUCCESS);                    \
		EXPECT_OUTPUT(&(CTX)->ctrl, CHECKER_OK_INFIX ".\n", "ok.\n");                      \
	} while (0)

#endif
