/**
 * (C) Copyright 2025-2026 Hewlett Packard Enterprise Development LP.
 * (C) Copyright 2026 Google LLC
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define D_LOGFAC DD_FAC(tests)

#include <stdarg.h>
#include <stddef.h>
#include <setjmp.h>
#include <cmocka.h>

#include <daos/common.h>

#include "../dlck_args.h"
#include "dlck_ut.h"

/** globals */

#define APP_NAME_MOCK  "app_name"
#define PARSER_FAILURE EINVAL

extern struct argp  argp_common;
extern struct argp  argp_file;
extern struct argp  argp_engine;

struct dlck_control Ctrl;

argp_parser_t       Argp_engine_parser_real;

/** wrappers and mocks */

void
__wrap_argp_failure(const struct argp_state *__restrict __state, int __status, int __errnum,
		    const char *__restrict __fmt, ...)
{
	check_expected_ptr(__state);
	assert_int_equal(__status, PARSER_FAILURE);
	assert_int_equal(__errnum, PARSER_FAILURE);
	check_expected(__fmt);
}

static error_t
argp_common_parser_mock(int key, char *arg, struct argp_state *state)
{
	check_expected_int(key);
	assert_non_null(state);
	assert_ptr_equal(state->input, &Ctrl.common);

	return 0;
}

static error_t
argp_file_parser_mock(int key, char *arg, struct argp_state *state)
{
	check_expected_int(key);
	assert_non_null(state);
	assert_ptr_equal(state->input, &Ctrl.files);

	return 0;
}

static error_t
argp_engine_parser_mock(int key, char *arg, struct argp_state *state)
{
	check_expected_int(key);
	assert_non_null(state);
	assert_ptr_equal(state->input, &Ctrl.engine);

	return 0;
}

/** setups & teardowns */

static int
setup_engine_args_default(void **state_ptr)
{
	static struct dlck_args_engine args  = {0};
	static struct argp_state       state = {0};
	error_t                        ret;

	/** bind the input */
	state.input = &args;

	/** set defaults */
	ret = Argp_engine_parser_real(ARGP_KEY_INIT, NULL, &state);
	assert_int_equal(ret, 0);

	*state_ptr = &state;

	return 0;
}

/** tests */

/**
 * Test if all the children parsers are connected properly and if each of them receives all of
 * the expected special key values.
 */
static void
test__parser_children_connection(void **unused)
{
	/** special keys as they are provided for each of the parsers in order */
	int   keys[] = {ARGP_KEY_INIT, ARGP_KEY_NO_ARGS, ARGP_KEY_END, ARGP_KEY_SUCCESS,
			ARGP_KEY_FINI};

	/** empty argument list */
	int   argc   = 1;
	char *argv[] = {APP_NAME_MOCK};

	for (int i = 0; i < ARRAY_SIZE(keys); ++i) {
		expect_int_value(argp_common_parser_mock, key, keys[i]);
		expect_int_value(argp_file_parser_mock, key, keys[i]);
		expect_int_value(argp_engine_parser_mock, key, keys[i]);
	}

	dlck_args_parse(argc, argv, &Ctrl);
}

/** engine parser + KEY_ENGINE_NO_NVME */
static void
test__engine_parser_KEY_ENGINE_NO_NVME(void **state_ptr)
{
	struct argp_state       *state = *state_ptr;
	struct dlck_args_engine *args  = state->input;
	error_t                  ret;

	ret = Argp_engine_parser_real(KEY_ENGINE_NO_NVME, NULL, state);
	assert_int_equal(ret, 0);
	assert_true(args->no_nvme);
}

/** engine parser + ARGP_KEY_END + no storage path */
static void
test__engine_parser_END__no_storage_path_fail(void **state_ptr)
{
	struct argp_state *state = *state_ptr;
	error_t            ret;

	expect_uint_value(__wrap_argp_failure, __state, (uintptr_t)state);
	expect_string(__wrap_argp_failure, __fmt, "Storage path not provided");

	ret = Argp_engine_parser_real(ARGP_KEY_END, NULL, state);
	assert_int_equal(ret, PARSER_FAILURE);
}

/** engine parser + ARGP_KEY_END + neither --nvme nor --no_nvme */
static void
test__engine_parser_END__no_nvme_option_fail(void **state_ptr)
{
	struct argp_state       *state = *state_ptr;
	struct dlck_args_engine *args  = state->input;
	error_t                  ret;

	args->storage_path = "/mnt/daos";

	expect_uint_value(__wrap_argp_failure, __state, (uintptr_t)state);
	expect_string(__wrap_argp_failure, __fmt, "Either --nvme or --no_nvme must be provided");

	ret = Argp_engine_parser_real(ARGP_KEY_END, NULL, state);
	assert_int_equal(ret, PARSER_FAILURE);
}

/** engine parser + ARGP_KEY_END + both --nvme and --no_nvme */
static void
test__engine_parser_END__nvme_and_no_nvme_fail(void **state_ptr)
{
	struct argp_state       *state = *state_ptr;
	struct dlck_args_engine *args  = state->input;
	error_t                  ret;

	args->storage_path = "/mnt/daos";
	args->nvme_conf    = "nvme.yaml";
	args->no_nvme      = true;

	expect_uint_value(__wrap_argp_failure, __state, (uintptr_t)state);
	expect_string(__wrap_argp_failure, __fmt, "--nvme and --no_nvme are mutually exclusive");

	ret = Argp_engine_parser_real(ARGP_KEY_END, NULL, state);
	assert_int_equal(ret, PARSER_FAILURE);
}

/** engine parser + ARGP_KEY_END + --no_nvme */
static void
test__engine_parser_END__no_nvme_success(void **state_ptr)
{
	struct argp_state       *state = *state_ptr;
	struct dlck_args_engine *args  = state->input;
	error_t                  ret;

	args->storage_path = "/mnt/daos";
	args->no_nvme      = true;

	ret = Argp_engine_parser_real(ARGP_KEY_END, NULL, state);
	assert_int_equal(ret, 0);
}

/** engine parser + ARGP_KEY_END + --nvme */
static void
test__engine_parser_END__nvme_success(void **state_ptr)
{
	struct argp_state       *state = *state_ptr;
	struct dlck_args_engine *args  = state->input;
	error_t                  ret;

	args->storage_path = "/mnt/daos";
	args->nvme_conf    = "nvme.yaml";

	ret = Argp_engine_parser_real(ARGP_KEY_END, NULL, state);
	assert_int_equal(ret, 0);
}

#define TEST(ID, FUNC, TEST_SETUP, TARGETS)                                                        \
	{"DLCK_ARGS_" #ID ": " #FUNC, FUNC, TEST_SETUP, NULL, NULL}

static const struct CMUnitTest dlck_args_tests[] = {
    TEST(100, test__parser_children_connection, NULL, NULL),
    TEST(200, test__engine_parser_KEY_ENGINE_NO_NVME, setup_engine_args_default, NULL),
    TEST(300, test__engine_parser_END__no_storage_path_fail, setup_engine_args_default, NULL),
    TEST(301, test__engine_parser_END__no_nvme_option_fail, setup_engine_args_default, NULL),
    TEST(302, test__engine_parser_END__nvme_and_no_nvme_fail, setup_engine_args_default, NULL),
    TEST(303, test__engine_parser_END__no_nvme_success, setup_engine_args_default, NULL),
    TEST(304, test__engine_parser_END__nvme_success, setup_engine_args_default, NULL),
};

int
main(int argc, char **argv)
{
	if (argc > 1) {
		dlck_ut_filter(argc, argv);
	}
	/** collect function pointers to real parsers */
	Argp_engine_parser_real = argp_engine.parser;

	/** overwrite real parsers with mocks */
	argp_common.parser = argp_common_parser_mock;
	argp_file.parser   = argp_file_parser_mock;
	argp_engine.parser = argp_engine_parser_mock;

	return cmocka_run_group_tests_name("dlck_args_ut", dlck_args_tests, NULL, NULL);
}
