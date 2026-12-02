/*
 * Copyright 2026 Hewlett Packard Enterprise Development LP
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define D_LOGFAC DD_FAC(tests)

#include <stdarg.h>
#include <stddef.h>
#include <setjmp.h>
#include <cmocka.h>

#include <string.h>

#include <daos/debug.h>
#include <daos/common.h>

#include "../dlck_engine_internal.h"
#include "dlck_ut.h"
#include "ut_dlck_cmd_mock.h"

#define TARGET_COUNT 3

/** per-test context: the engine and the custom arguments passed to the exec callbacks */
struct tctx {
	struct dlck_engine engine;
	int                custom_alloc;
	int                custom_free;
};

#define EXPECT_EXEC_STATE(CTX, MOCK, TARGETS)                                                      \
	do {                                                                                       \
		expect_value(MOCK, de->targets, TARGETS);                                          \
		expect_value(MOCK, de->arg_alloc_fn_arg, &(CTX)->custom_alloc);                    \
		expect_value(MOCK, de->arg_free_fn_arg, &(CTX)->custom_free);                      \
		expect_value(MOCK, de->ck, NULL);                                                  \
	} while (0)

#define EXPECT_EXEC_INIT(CTX, ENGINE, RC)                                                          \
	do {                                                                                       \
		expect_value(dlck_exec_init, engine, ENGINE);                                      \
		EXPECT_EXEC_STATE(CTX, dlck_exec_init, TARGET_COUNT);                              \
		will_return(dlck_exec_init, RC);                                                   \
	} while (0)

#define EXPECT_ENGINE_EXEC(CTX, RC, JOIN_FAIL)                                                     \
	do {                                                                                       \
		expect_value(dlck_exec_start, engine, &(CTX)->engine);                             \
		EXPECT_EXEC_STATE(CTX, dlck_exec_start, TARGET_COUNT);                             \
		will_return(dlck_exec_start, JOIN_FAIL);                                           \
		will_return(dlck_exec_start, RC);                                                  \
	} while (0)

#define EXPECT_EXEC_JOIN(CTX, RC, JOIN_FAIL)                                                       \
	do {                                                                                       \
		EXPECT_EXEC_STATE(CTX, dlck_exec_join, TARGET_COUNT);                              \
		will_return(dlck_exec_join, JOIN_FAIL);                                            \
		will_return(dlck_exec_join, RC);                                                   \
	} while (0)

#define EXPECT_EXEC_FINI(CTX) EXPECT_EXEC_STATE(CTX, dlck_exec_fini, TARGET_COUNT)

int
dlck_exec_init(struct dlck_engine *engine, struct dlck_exec *de)
{
	check_expected_ptr(engine);
	assert_non_null(de);
	check_expected(de->targets);
	check_expected_ptr(de->arg_alloc_fn_arg);
	check_expected_ptr(de->arg_free_fn_arg);
	check_expected_ptr(de->ck);
	assert_ptr_equal(de->arg_alloc_fn, mock_arg_alloc_fn);
	assert_ptr_equal(de->arg_free_fn, mock_arg_free_fn);
	assert_ptr_equal(de->exec_one, mock_exec_one);

	return mock_type(int);
}

int
dlck_exec_start(struct dlck_engine *engine, struct dlck_exec *de)
{
	check_expected_ptr(engine);
	assert_non_null(de);
	check_expected(de->targets);
	check_expected_ptr(de->arg_alloc_fn_arg);
	check_expected_ptr(de->arg_free_fn_arg);
	check_expected_ptr(de->ck);
	assert_ptr_equal(de->arg_alloc_fn, mock_arg_alloc_fn);
	assert_ptr_equal(de->arg_free_fn, mock_arg_free_fn);
	assert_ptr_equal(de->exec_one, mock_exec_one);
	de->join_fail = mock_type(bool);

	return mock_type(int);
}

int
dlck_exec_join(struct dlck_exec *de)
{
	assert_non_null(de);
	check_expected(de->targets);
	check_expected_ptr(de->arg_alloc_fn_arg);
	check_expected_ptr(de->arg_free_fn_arg);
	check_expected_ptr(de->ck);
	assert_ptr_equal(de->arg_alloc_fn, mock_arg_alloc_fn);
	assert_ptr_equal(de->arg_free_fn, mock_arg_free_fn);
	assert_ptr_equal(de->exec_one, mock_exec_one);
	de->join_fail = mock_type(bool);

	return mock_type(int);
}

void
dlck_exec_fini(struct dlck_exec *de)
{
	assert_non_null(de);
	check_expected(de->targets);
	check_expected_ptr(de->arg_alloc_fn_arg);
	check_expected_ptr(de->arg_free_fn_arg);
	check_expected_ptr(de->ck);
	assert_ptr_equal(de->arg_alloc_fn, mock_arg_alloc_fn);
	assert_ptr_equal(de->arg_free_fn, mock_arg_free_fn);
	assert_ptr_equal(de->exec_one, mock_exec_one);
}

static int
setup(void **state)
{
	static struct tctx ctx;

	memset(&ctx, 0, sizeof(ctx));
	ctx.engine.targets = TARGET_COUNT;
	*state             = &ctx;

	return 0;
}

/** verify initialization failure returns immediately without running later phases */
static void
test__dlck_engine_exec_all__init_failure(void **state)
{
	struct tctx *ctx = *state;
	int          rc;

	EXPECT_EXEC_INIT(ctx, &ctx->engine, -DER_NOMEM);

	rc = dlck_engine_exec_all(&ctx->engine, mock_arg_alloc_fn, &ctx->custom_alloc,
				  mock_arg_free_fn, &ctx->custom_free, mock_exec_one, NULL);

	assert_int_equal(rc, -DER_NOMEM);
	assert_false(ctx->engine.join_fail);
}

/** verify execution failure skips joining but finalizes the initialized batch */
static void
test__dlck_engine_exec_all__exec_failure(void **state)
{
	struct tctx *ctx = *state;
	int          rc;

	EXPECT_EXEC_INIT(ctx, &ctx->engine, DER_SUCCESS);
	EXPECT_ENGINE_EXEC(ctx, -DER_IO, false);
	EXPECT_EXEC_FINI(ctx);

	rc = dlck_engine_exec_all(&ctx->engine, mock_arg_alloc_fn, &ctx->custom_alloc,
				  mock_arg_free_fn, &ctx->custom_free, mock_exec_one, NULL);

	assert_int_equal(rc, -DER_IO);
	assert_false(ctx->engine.join_fail);
}

/** verify partial execution join failure is propagated before finalization */
static void
test__dlck_engine_exec_all__exec_join_failure(void **state)
{
	struct tctx *ctx = *state;
	int          rc;

	EXPECT_EXEC_INIT(ctx, &ctx->engine, DER_SUCCESS);
	EXPECT_ENGINE_EXEC(ctx, -DER_NOMEM, true);
	EXPECT_EXEC_FINI(ctx);

	rc = dlck_engine_exec_all(&ctx->engine, mock_arg_alloc_fn, &ctx->custom_alloc,
				  mock_arg_free_fn, &ctx->custom_free, mock_exec_one, NULL);

	assert_int_equal(rc, -DER_NOMEM);
	assert_true(ctx->engine.join_fail);
}

/** verify successful execution joins and finalizes the batch */
static void
test__dlck_engine_exec_all__success(void **state)
{
	struct tctx *ctx = *state;
	int          rc;

	EXPECT_EXEC_INIT(ctx, &ctx->engine, DER_SUCCESS);
	EXPECT_ENGINE_EXEC(ctx, DER_SUCCESS, false);
	EXPECT_EXEC_JOIN(ctx, DER_SUCCESS, false);
	EXPECT_EXEC_FINI(ctx);

	rc = dlck_engine_exec_all(&ctx->engine, mock_arg_alloc_fn, &ctx->custom_alloc,
				  mock_arg_free_fn, &ctx->custom_free, mock_exec_one, NULL);

	assert_int_equal(rc, DER_SUCCESS);
	assert_false(ctx->engine.join_fail);
}

/** verify join failure is returned and marks the engine as un-stoppable */
static void
test__dlck_engine_exec_all__join_failure(void **state)
{
	struct tctx *ctx = *state;
	int          rc;

	EXPECT_EXEC_INIT(ctx, &ctx->engine, DER_SUCCESS);
	EXPECT_ENGINE_EXEC(ctx, DER_SUCCESS, false);
	EXPECT_EXEC_JOIN(ctx, -DER_INVAL, true);
	EXPECT_EXEC_FINI(ctx);

	rc = dlck_engine_exec_all(&ctx->engine, mock_arg_alloc_fn, &ctx->custom_alloc,
				  mock_arg_free_fn, &ctx->custom_free, mock_exec_one, NULL);

	assert_int_equal(rc, -DER_INVAL);
	assert_true(ctx->engine.join_fail);
}

/** verify an earlier engine join failure remains set after a successful batch */
static void
test__dlck_engine_exec_all__preserves_engine_join_failure(void **state)
{
	struct tctx *ctx = *state;
	int          rc;

	ctx->engine.join_fail = true;
	EXPECT_EXEC_INIT(ctx, &ctx->engine, DER_SUCCESS);
	EXPECT_ENGINE_EXEC(ctx, DER_SUCCESS, false);
	EXPECT_EXEC_JOIN(ctx, DER_SUCCESS, false);
	EXPECT_EXEC_FINI(ctx);

	rc = dlck_engine_exec_all(&ctx->engine, mock_arg_alloc_fn, &ctx->custom_alloc,
				  mock_arg_free_fn, &ctx->custom_free, mock_exec_one, NULL);

	assert_int_equal(rc, DER_SUCCESS);
	assert_true(ctx->engine.join_fail);
}

#define TEST(ID, FUNC) {"DLCK_ENGINE_EXEC_ALL_" #ID ": " #FUNC, FUNC, setup, NULL, NULL}

static const struct CMUnitTest dlck_engine_exec_all_tests[] = {
    TEST(101, test__dlck_engine_exec_all__init_failure),
    TEST(102, test__dlck_engine_exec_all__exec_failure),
    TEST(103, test__dlck_engine_exec_all__exec_join_failure),
    TEST(104, test__dlck_engine_exec_all__success),
    TEST(105, test__dlck_engine_exec_all__join_failure),
    TEST(106, test__dlck_engine_exec_all__preserves_engine_join_failure),
};

int
main(int argc, char **argv)
{
	if (argc > 1) {
		dlck_ut_filter(argc, argv);
	}
	d_register_alt_assert(mock_assert);

	return cmocka_run_group_tests_name("dlck_engine_exec_all_ut", dlck_engine_exec_all_tests,
					   NULL, NULL);
}
