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

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <abt.h>

#include <daos/debug.h>
#include <daos/common.h>
#include <engine/srv_internal.h>

#include "../dlck_engine.h"
#include "../dlck_xstream.h"
#include "dlck_ut.h"
#include "ut_abt_mock.h"
#include "ut_dlck_daos_mock.h"
#include "ut_dlck_xstream_mock.h"
#include "ut_mem_mock.h"

struct ut_ctx {
	struct dlck_engine  engine;
	struct dlck_xstream xss[TARGETS_MAX + 1];
};

#define CTX_XSS(IDX)   (&ctx->xss[IDX])
#define CTX_XSS_0      CTX_XSS(0)
#define MOCK_POOL_0    MOCK_POOL(0)
#define MOCK_XSTREAM_0 MOCK_XSTREAM(0)

#define EXPECT_ABT_XSTREAM_CREATE(RC, XSTREAM)                                                     \
	do {                                                                                       \
		expect_value(__wrap_ABT_xstream_create, sched, ABT_SCHED_NULL);                    \
		will_return(__wrap_ABT_xstream_create, RC);                                        \
		if ((RC) == ABT_SUCCESS) {                                                         \
			will_return(__wrap_ABT_xstream_create, XSTREAM);                           \
		}                                                                                  \
	} while (0)

#define EXPECT_ABT_XSTREAM_MAIN_POOLS(XSTREAM, RC, POOL)                                           \
	do {                                                                                       \
		expect_value(__wrap_ABT_xstream_get_main_pools, xstream, XSTREAM);                 \
		expect_value(__wrap_ABT_xstream_get_main_pools, max_pools, 1);                     \
		will_return(__wrap_ABT_xstream_get_main_pools, RC);                                \
		if ((RC) == ABT_SUCCESS) {                                                         \
			will_return(__wrap_ABT_xstream_get_main_pools, POOL);                      \
		}                                                                                  \
	} while (0)

#define EXPECT_ABT_XSTREAM_FREE(XSTREAM, RC)                                                       \
	do {                                                                                       \
		expect_value(__wrap_ABT_xstream_free, xstream, XSTREAM);                           \
		will_return(__wrap_ABT_xstream_free, RC);                                          \
	} while (0)

#define EXPECT_GETENV(NAME, VALUE)                                                                 \
	do {                                                                                       \
		will_return(__wrap_getenv, NAME);                                                  \
		will_return(__wrap_getenv, VALUE);                                                 \
	} while (0)

/**
 * Custom dlck_ult_create() mock and EXPECT_* which ignores \p func.
 * On DER_SUCCESS the thread handle is stored and ult_rc is set in \p arg.
 */
#define EXPECT_DLCK_ULT_CREATE(POOL, RC, THREAD, ULT_RC)                                           \
	do {                                                                                       \
		expect_value(dlck_ult_create, pool, POOL);                                         \
		will_return(dlck_ult_create, RC);                                                  \
		if ((RC) == DER_SUCCESS) {                                                         \
			will_return(dlck_ult_create, THREAD);                                      \
			will_return(dlck_ult_create, ULT_RC);                                      \
		}                                                                                  \
	} while (0)

int
dlck_ult_create(ABT_pool pool, dlck_ult_func func, void *arg, ABT_thread *thread)
{
	struct dlck_xstream *xa = arg;
	int                  rc;

	check_expected_ptr(pool);
	assert_non_null(func);
	assert_non_null(thread);
	rc = mock_type(int);
	if (rc == DER_SUCCESS) {
		*thread    = mock_ptr_type(ABT_thread);
		xa->ult_rc = mock_type(int);
	}

	return rc;
}

/** return the queued value, or the real getenv() when the queued name is empty */
char *
__wrap_getenv(const char *name)
{
	const char *expected_name = mock_ptr_type(const char *);
	char       *value         = mock_ptr_type(char *);

	assert_string_equal(name, expected_name);
	return value;
}

static struct ut_ctx *
ctx_reset(void **state)
{
	static struct ut_ctx ctx;
	unsigned             targets = (unsigned)(uintptr_t)*state;

	memset(&ctx, 0, sizeof(ctx));
	memset(&Mock_dmi, 0, sizeof(Mock_dmi));
	ctx.engine.targets = targets;
	ctx.engine.xss     = ctx.xss;

	for (unsigned i = 0; i <= targets; ++i) {
		ctx.xss[i].tgt_id         = (i == targets ? -1 : (int)i);
		ctx.xss[i].pool           = MOCK_POOL(i);
		ctx.xss[i].xstream        = ABT_XSTREAM_NULL;
		ctx.xss[i].nvme_poll      = ABT_THREAD_NULL;
		ctx.xss[i].nvme_poll_done = ABT_EVENTUAL_NULL;
	}

	*state = &ctx;

	return &ctx;
}

static int
setup_xstream(void **state)
{
	(void)ctx_reset(state);
	return 0;
}

/** verify an ABT xstream and its main pool are both created */
static void
test__dlck_xstream_create__success(void **state)
{
	struct ut_ctx *ctx = *state;
	int            rc;

	CTX_XSS_0->fini_called = true;
	EXPECT_ABT_XSTREAM_CREATE(ABT_SUCCESS, MOCK_XSTREAM_0);
	EXPECT_ABT_XSTREAM_MAIN_POOLS(MOCK_XSTREAM_0, ABT_SUCCESS, MOCK_POOL_0);

	rc = dlck_xstream_create(CTX_XSS_0);

	assert_int_equal(rc, DER_SUCCESS);
	assert_ptr_equal(CTX_XSS_0->xstream, MOCK_XSTREAM_0);
	assert_ptr_equal(CTX_XSS_0->pool, MOCK_POOL_0);
	assert_false(CTX_XSS_0->fini_called);
}

/** verify an ABT xstream creation error is converted to a DAOS error */
static void
test__dlck_xstream_create__failure(void **state)
{
	struct ut_ctx *ctx = *state;
	int            rc;

	CTX_XSS_0->fini_called = true;
	EXPECT_ABT_XSTREAM_CREATE(ABT_ERR_MEM, ABT_XSTREAM_NULL);

	rc = dlck_xstream_create(CTX_XSS_0);

	assert_int_equal(rc, -DER_NOMEM);
	assert_ptr_equal(CTX_XSS_0->xstream, ABT_XSTREAM_NULL);
	assert_false(CTX_XSS_0->fini_called);
}

/** verify a main-pool lookup error releases the newly created ABT xstream */
static void
test__dlck_xstream_create__pool_failure(void **state)
{
	struct ut_ctx *ctx = *state;
	int            rc;

	CTX_XSS_0->fini_called = true;
	EXPECT_ABT_XSTREAM_CREATE(ABT_SUCCESS, MOCK_XSTREAM_0);
	EXPECT_ABT_XSTREAM_MAIN_POOLS(MOCK_XSTREAM_0, ABT_ERR_MEM, ABT_POOL_NULL);
	EXPECT_ABT_XSTREAM_FREE(&CTX_XSS_0->xstream, ABT_SUCCESS);

	rc = dlck_xstream_create(CTX_XSS_0);

	assert_int_equal(rc, -DER_NOMEM);
	assert_ptr_equal(CTX_XSS_0->xstream, ABT_XSTREAM_NULL);
	assert_ptr_equal(CTX_XSS_0->pool, ABT_POOL_NULL);
	assert_false(CTX_XSS_0->fini_called);
}

/** verify freeing a null xstream is a no-op */
static void
test__dlck_xstream_free__null(void **state)
{
	struct ut_ctx *ctx = *state;

	assert_int_equal(dlck_xstream_free(CTX_XSS_0), DER_SUCCESS);
}

/** verify freeing an xstream clears both its ABT xstream handle and its pool */
static void
test__dlck_xstream_free__resets_handles(void **state)
{
	struct ut_ctx *ctx = *state;

	CTX_XSS_0->xstream = MOCK_XSTREAM_0;
	CTX_XSS_0->pool    = MOCK_POOL_0;
	EXPECT_ABT_XSTREAM_FREE(&CTX_XSS_0->xstream, ABT_SUCCESS);

	assert_int_equal(dlck_xstream_free(CTX_XSS_0), DER_SUCCESS);
	assert_ptr_equal(CTX_XSS_0->xstream, ABT_XSTREAM_NULL);
	assert_ptr_equal(CTX_XSS_0->pool, ABT_POOL_NULL);
}

/** verify successful initialization body of a sys xstream without NVMe */
static void
test__dlck_xstream_init_ult__sys_without_nvme(void **state)
{
	struct ut_ctx *ctx = *state;
	EXPECT_DSS_TLS_INIT(SYS_TAG, 0, -1, &Mock_dtls);
	EXPECT_GETENV("DLCK_NO_NVME", NULL);
	EXPECT_BIO_NVME_CONFIGURED(false);

	dlck_xstream_init_ult(CTX_XSS_0);
	assert_int_equal(CTX_XSS_0->ult_rc, DER_SUCCESS);
}

/** verify a sys TLS initialization failure is returned by the body */
static void
test__dlck_xstream_init_ult__tls_failure(void **state)
{
	struct ut_ctx *ctx = *state;
	EXPECT_DSS_TLS_INIT(SYS_TAG, 0, -1, NULL);

	dlck_xstream_init_ult(CTX_XSS_0);
	assert_int_equal(CTX_XSS_0->ult_rc, -DER_NOMEM);
}

/** verify an NVMe context allocation failure finalizes the xstream TLS */
static void
test__dlck_xstream_init_ult__nvme_context_failure(void **state)
{
	struct ut_ctx *ctx = *state;
	EXPECT_DSS_TLS_INIT(DAOS_SERVER_TAG,
			    DSS_MAIN_XS_ID_WITH_HELPER_POOL(0, DSS_SYS_XS_NR_DEFAULT), 0,
			    &Mock_dtls);
	EXPECT_DLCK_ENGINE_GET_MODULE_INFO();
	EXPECT_GETENV("DLCK_NO_NVME", NULL);
	EXPECT_BIO_XSCTXT_ALLOC(0, -DER_NOMEM, NULL);
	expect_value(__wrap_dss_tls_fini, dtls, &Mock_dtls);

	dlck_xstream_init_ult(CTX_XSS_0);
	assert_int_equal(CTX_XSS_0->ult_rc, -DER_NOMEM);
}

/** verify eventual creation failure releases the context and xstream TLS */
static void
test__dlck_xstream_init_ult__eventual_failure(void **state)
{
	struct ut_ctx *ctx = *state;
	EXPECT_DSS_TLS_INIT(SYS_TAG, 0, -1, &Mock_dtls);
	EXPECT_BIO_NVME_CONFIGURED(true);
	EXPECT_DLCK_ENGINE_GET_MODULE_INFO();
	EXPECT_BIO_XSCTXT_ALLOC(-1, DER_SUCCESS, Mock_xs_ctxt);
	EXPECT_GETENV("DLCK_NO_NVME", NULL);
	EXPECT_ABT_EVENTUAL_CREATE(ABT_ERR_MEM, NULL);
	expect_value(__wrap_bio_xsctxt_free, ctxt, Mock_xs_ctxt);
	expect_value(__wrap_dss_tls_fini, dtls, &Mock_dtls);

	dlck_xstream_init_ult(CTX_XSS_0);
	assert_int_equal(CTX_XSS_0->ult_rc, -DER_NOMEM);
}

/** verify polling ULT creation failure releases the eventual, context, and xstream TLS */
static void
test__dlck_xstream_init_ult__poll_ult_failure(void **state)
{
	struct ut_ctx *ctx = *state;
	EXPECT_DSS_TLS_INIT(SYS_TAG, 0, -1, &Mock_dtls);
	EXPECT_BIO_NVME_CONFIGURED(true);
	EXPECT_DLCK_ENGINE_GET_MODULE_INFO();
	EXPECT_BIO_XSCTXT_ALLOC(-1, DER_SUCCESS, Mock_xs_ctxt);
	EXPECT_GETENV("DLCK_NO_NVME", NULL);
	EXPECT_ABT_EVENTUAL_CREATE(ABT_SUCCESS, MOCK_EVENTUAL(0));
	EXPECT_DLCK_ULT_CREATE(MOCK_POOL_0, -DER_NOMEM, NULL, DER_SUCCESS);
	EXPECT_ABT_EVENTUAL_FREE(MOCK_EVENTUAL(0), ABT_SUCCESS);
	expect_value(__wrap_bio_xsctxt_free, ctxt, Mock_xs_ctxt);
	expect_value(__wrap_dss_tls_fini, dtls, &Mock_dtls);

	dlck_xstream_init_ult(CTX_XSS_0);
	assert_int_equal(CTX_XSS_0->ult_rc, -DER_NOMEM);
}

/** verify a polling ULT exits once its eventual is ready */
static void
test__nvme_polling_ult__ready(void **state)
{
	struct ut_ctx *ctx = *state;

	Mock_dmi.dmi_nvme_ctxt    = Mock_xs_ctxt;
	CTX_XSS_0->nvme_poll_done = MOCK_EVENTUAL(0);
	EXPECT_DLCK_ENGINE_GET_MODULE_INFO();
	EXPECT_BIO_NVME_POLL(Mock_xs_ctxt, DER_SUCCESS);
	will_return(__wrap_ABT_thread_yield, ABT_SUCCESS);
	EXPECT_ABT_EVENTUAL_TEST(MOCK_EVENTUAL(0), ABT_SUCCESS, ABT_TRUE);

	nvme_polling_ult(CTX_XSS_0);
}

/** verify a polling ULT exits when its eventual reports an error */
static void
test__nvme_polling_ult__eventual_error(void **state)
{
	struct ut_ctx *ctx = *state;

	Mock_dmi.dmi_nvme_ctxt    = Mock_xs_ctxt;
	CTX_XSS_0->nvme_poll_done = MOCK_EVENTUAL(0);
	EXPECT_DLCK_ENGINE_GET_MODULE_INFO();
	EXPECT_BIO_NVME_POLL(Mock_xs_ctxt, DER_SUCCESS);
	will_return(__wrap_ABT_thread_yield, ABT_SUCCESS);
	EXPECT_ABT_EVENTUAL_TEST(MOCK_EVENTUAL(0), ABT_ERR_INV_EVENTUAL, ABT_FALSE);

	nvme_polling_ult(CTX_XSS_0);
}

/** verify a polling ULT loops again while its eventual is not ready */
static void
test__nvme_polling_ult__not_ready_then_ready(void **state)
{
	struct ut_ctx *ctx = *state;

	Mock_dmi.dmi_nvme_ctxt    = Mock_xs_ctxt;
	CTX_XSS_0->nvme_poll_done = MOCK_EVENTUAL(0);
	EXPECT_DLCK_ENGINE_GET_MODULE_INFO();
	EXPECT_BIO_NVME_POLL(Mock_xs_ctxt, DER_SUCCESS);
	will_return(__wrap_ABT_thread_yield, ABT_SUCCESS);
	EXPECT_ABT_EVENTUAL_TEST(MOCK_EVENTUAL(0), ABT_SUCCESS, ABT_FALSE);
	EXPECT_BIO_NVME_POLL(Mock_xs_ctxt, DER_SUCCESS);
	will_return(__wrap_ABT_thread_yield, ABT_SUCCESS);
	EXPECT_ABT_EVENTUAL_TEST(MOCK_EVENTUAL(0), ABT_SUCCESS, ABT_TRUE);

	nvme_polling_ult(CTX_XSS_0);
}

/** verify the fini body releases NVMe polling resources of an IO xstream */
static void
test__dlck_xstream_fini_ult__io_success(void **state)
{
	struct ut_ctx *ctx        = *state;
	CTX_XSS_0->nvme_poll      = MOCK_THREAD(0);
	CTX_XSS_0->nvme_poll_done = MOCK_EVENTUAL(0);
	Mock_dmi.dmi_nvme_ctxt    = Mock_xs_ctxt;
	will_return(__wrap_dss_tls_get, &Mock_dtls);
	EXPECT_ABT_EVENTUAL_SET(MOCK_EVENTUAL(0), ABT_SUCCESS);
	EXPECT_ABT_THREAD_JOIN(MOCK_THREAD(0), ABT_SUCCESS);
	EXPECT_GETENV("DLCK_NO_NVME", NULL);
	EXPECT_ABT_THREAD_FREE(MOCK_THREAD(0), ABT_SUCCESS);
	EXPECT_DLCK_ENGINE_GET_MODULE_INFO();
	expect_value(__wrap_bio_xsctxt_free, ctxt, Mock_xs_ctxt);
	expect_value(__wrap_dss_tls_fini, dtls, &Mock_dtls);

	dlck_xstream_fini_ult(CTX_XSS_0);
	assert_int_equal(CTX_XSS_0->ult_rc, DER_SUCCESS);
}

/** verify an eventual set failure is returned without finalizing xstream TLS */
static void
test__dlck_xstream_fini_ult__eventual_set_failure(void **state)
{
	struct ut_ctx *ctx        = *state;
	CTX_XSS_0->nvme_poll_done = MOCK_EVENTUAL(0);
	will_return(__wrap_dss_tls_get, &Mock_dtls);
	EXPECT_GETENV("DLCK_NO_NVME", NULL);
	EXPECT_ABT_EVENTUAL_SET(MOCK_EVENTUAL(0), ABT_ERR_INV_EVENTUAL);

	dlck_xstream_fini_ult(CTX_XSS_0);
	assert_int_equal(CTX_XSS_0->ult_rc, -DER_INVAL);
}

/** verify the fini body skips NVMe teardown when DLCK_NO_NVME is set */
static void
test__dlck_xstream_fini_ult__no_nvme_env(void **state)
{
	struct ut_ctx *ctx        = *state;
	CTX_XSS_0->nvme_poll      = MOCK_THREAD(0);
	CTX_XSS_0->nvme_poll_done = MOCK_EVENTUAL(0);
	EXPECT_GETENV("DLCK_NO_NVME", "1");
	will_return(__wrap_dss_tls_get, &Mock_dtls);
	expect_value(__wrap_dss_tls_fini, dtls, &Mock_dtls);

	dlck_xstream_fini_ult(CTX_XSS_0);
	assert_int_equal(CTX_XSS_0->ult_rc, DER_SUCCESS);
}

/** verify the fini body is a no-op when the xstream has no TLS */
static void
test__dlck_xstream_fini_ult__no_tls(void **state)
{
	struct ut_ctx *ctx = *state;
	will_return(__wrap_dss_tls_get, NULL);

	dlck_xstream_fini_ult(CTX_XSS_0);
	assert_int_equal(CTX_XSS_0->ult_rc, DER_SUCCESS);
}

/** verify the fini body of a sys xstream without NVMe finalizes TLS */
static void
test__dlck_xstream_fini_ult__sys_without_nvme(void **state)
{
	struct ut_ctx *ctx = *state;
	will_return(__wrap_dss_tls_get, &Mock_dtls);
	EXPECT_GETENV("DLCK_NO_NVME", NULL);
	EXPECT_BIO_NVME_CONFIGURED(false);
	expect_value(__wrap_dss_tls_fini, dtls, &Mock_dtls);

	dlck_xstream_fini_ult(CTX_XSS_0);
	assert_int_equal(CTX_XSS_0->ult_rc, DER_SUCCESS);
}

/** verify a thread join failure is returned without freeing the ULT */
static void
test__dlck_xstream_fini_ult__thread_join_failure(void **state)
{
	struct ut_ctx *ctx        = *state;
	CTX_XSS_0->nvme_poll      = MOCK_THREAD(0);
	CTX_XSS_0->nvme_poll_done = MOCK_EVENTUAL(0);
	will_return(__wrap_dss_tls_get, &Mock_dtls);
	EXPECT_ABT_EVENTUAL_SET(MOCK_EVENTUAL(0), ABT_SUCCESS);
	EXPECT_GETENV("DLCK_NO_NVME", NULL);
	EXPECT_ABT_THREAD_JOIN(MOCK_THREAD(0), ABT_ERR_MEM);

	dlck_xstream_fini_ult(CTX_XSS_0);
	assert_int_equal(CTX_XSS_0->ult_rc, -DER_NOMEM);
}

/** verify a thread free failure is returned after the xstream TLS is finalized */
static void
test__dlck_xstream_fini_ult__thread_free_failure(void **state)
{
	struct ut_ctx *ctx        = *state;
	CTX_XSS_0->nvme_poll      = MOCK_THREAD(0);
	CTX_XSS_0->nvme_poll_done = MOCK_EVENTUAL(0);
	Mock_dmi.dmi_nvme_ctxt    = Mock_xs_ctxt;
	will_return(__wrap_dss_tls_get, &Mock_dtls);
	EXPECT_ABT_EVENTUAL_SET(MOCK_EVENTUAL(0), ABT_SUCCESS);
	EXPECT_ABT_THREAD_JOIN(MOCK_THREAD(0), ABT_SUCCESS);
	EXPECT_GETENV("DLCK_NO_NVME", NULL);
	EXPECT_ABT_THREAD_FREE(MOCK_THREAD(0), ABT_ERR_MEM);
	EXPECT_DLCK_ENGINE_GET_MODULE_INFO();
	expect_value(__wrap_bio_xsctxt_free, ctxt, Mock_xs_ctxt);
	expect_value(__wrap_dss_tls_fini, dtls, &Mock_dtls);

	dlck_xstream_fini_ult(CTX_XSS_0);
	assert_int_equal(CTX_XSS_0->ult_rc, -DER_NOMEM);
}

/** verify the init ULT result is returned to the caller */
static void
test__dlck_xstream_init__success(void **state)
{
	struct ut_ctx *ctx = *state;
	int            rc;

	EXPECT_DLCK_ULT_CREATE(MOCK_POOL_0, DER_SUCCESS, Mock_thread, DER_SUCCESS);
	EXPECT_ABT_THREAD_FREE(Mock_thread, ABT_SUCCESS);

	rc = dlck_xstream_init(CTX_XSS_0);
	assert_int_equal(rc, DER_SUCCESS);
}

/** verify an init ULT failure is returned to the caller */
static void
test__dlck_xstream_init__body_failure(void **state)
{
	struct ut_ctx *ctx = *state;
	int            rc;

	EXPECT_DLCK_ULT_CREATE(MOCK_POOL_0, DER_SUCCESS, Mock_thread, -DER_NOMEM);
	EXPECT_ABT_THREAD_FREE(Mock_thread, ABT_SUCCESS);

	rc = dlck_xstream_init(CTX_XSS_0);
	assert_int_equal(rc, -DER_NOMEM);
}

/** verify a ULT creation failure is returned without freeing a thread */
static void
test__dlck_xstream_init__ult_create_failure(void **state)
{
	struct ut_ctx *ctx = *state;
	int            rc;

	EXPECT_DLCK_ULT_CREATE(MOCK_POOL_0, -DER_NOMEM, NULL, DER_SUCCESS);

	rc = dlck_xstream_init(CTX_XSS_0);
	assert_int_equal(rc, -DER_NOMEM);
}

/** verify a stopped xstream returns the ULT result and frees the idle xstream */
static void
test__dlck_xstream_stop__success(void **state)
{
	struct ut_ctx *ctx = *state;
	int            rc;

	CTX_XSS_0->xstream = MOCK_XSTREAM_0;
	EXPECT_DLCK_ULT_CREATE(MOCK_POOL_0, DER_SUCCESS, Mock_thread, DER_SUCCESS);
	EXPECT_ABT_THREAD_FREE(Mock_thread, ABT_SUCCESS);
	EXPECT_ABT_POOL_IS_EMPTY(MOCK_POOL_0, ABT_SUCCESS, ABT_TRUE);
	EXPECT_ABT_XSTREAM_FREE(&CTX_XSS_0->xstream, ABT_SUCCESS);

	assert_false(CTX_XSS_0->fini_called);
	rc = dlck_xstream_stop(CTX_XSS_0);

	assert_int_equal(rc, DER_SUCCESS);
	assert_ptr_equal(CTX_XSS_0->xstream, ABT_XSTREAM_NULL);
	assert_true(CTX_XSS_0->fini_called);
}

/** verify a fini ULT error is returned without freeing the xstream */
static void
test__dlck_xstream_stop__fini_failure(void **state)
{
	struct ut_ctx *ctx = *state;
	int            rc;

	CTX_XSS_0->tgt_id = 0;
	EXPECT_DLCK_ULT_CREATE(MOCK_POOL_0, DER_SUCCESS, Mock_thread, -DER_INVAL);
	EXPECT_ABT_THREAD_FREE(Mock_thread, ABT_SUCCESS);

	assert_false(CTX_XSS_0->fini_called);
	rc = dlck_xstream_stop(CTX_XSS_0);

	assert_int_equal(rc, -DER_INVAL);
	assert_true(CTX_XSS_0->fini_called);
}

/** verify a nonempty pool prevents the xstream from being freed */
static void
test__dlck_xstream_stop__pool_not_empty(void **state)
{
	struct ut_ctx *ctx = *state;
	int            rc;

	EXPECT_DLCK_ULT_CREATE(MOCK_POOL_0, DER_SUCCESS, Mock_thread, DER_SUCCESS);
	EXPECT_ABT_THREAD_FREE(Mock_thread, ABT_SUCCESS);
	EXPECT_ABT_POOL_IS_EMPTY(MOCK_POOL_0, ABT_SUCCESS, ABT_FALSE);

	assert_false(CTX_XSS_0->fini_called);
	rc = dlck_xstream_stop(CTX_XSS_0);

	assert_int_equal(rc, -DER_BUSY);
	assert_true(CTX_XSS_0->fini_called);
}

/** verify an ABT xstream free failure is returned after finalization */
static void
test__dlck_xstream_stop__free_failure(void **state)
{
	struct ut_ctx *ctx = *state;
	int            rc;

	CTX_XSS_0->xstream = MOCK_XSTREAM_0;
	EXPECT_DLCK_ULT_CREATE(MOCK_POOL_0, DER_SUCCESS, Mock_thread, DER_SUCCESS);
	EXPECT_ABT_THREAD_FREE(Mock_thread, ABT_SUCCESS);
	EXPECT_ABT_POOL_IS_EMPTY(MOCK_POOL_0, ABT_SUCCESS, ABT_TRUE);
	EXPECT_ABT_XSTREAM_FREE(&CTX_XSS_0->xstream, ABT_ERR_INV_ARG);

	assert_false(CTX_XSS_0->fini_called);
	rc = dlck_xstream_stop(CTX_XSS_0);

	assert_int_equal(rc, -DER_INVAL);
	assert_true(CTX_XSS_0->fini_called);
}

/** verify best-effort cleanup skips stopped xstreams and stops the remaining ones */
static void
test__dlck_xstream_stop_all_no_error__mixed_states(void **state)
{
	struct ut_ctx *ctx = *state;

	CTX_XSS(0)->fini_called = true;
	CTX_XSS(1)->fini_called = true;
	CTX_XSS(1)->xstream     = MOCK_XSTREAM(1);
	CTX_XSS(1)->ult_rc      = -DER_INVAL;
	for (unsigned i = 2; i <= ctx->engine.targets; ++i) {
		CTX_XSS(i)->xstream = MOCK_XSTREAM(i);
		EXPECT_DLCK_ULT_CREATE(MOCK_POOL(i), DER_SUCCESS, MOCK_THREAD(i), DER_SUCCESS);
		EXPECT_ABT_THREAD_FREE(MOCK_THREAD(i), ABT_SUCCESS);
		EXPECT_ABT_XSTREAM_FREE(&CTX_XSS(i)->xstream, ABT_SUCCESS);
	}

	dlck_xstream_stop_all_no_error(ctx->xss, ctx->engine.targets);

	assert_ptr_equal(CTX_XSS(0)->xstream, ABT_XSTREAM_NULL);
	assert_true(CTX_XSS(0)->fini_called);
	assert_ptr_equal(CTX_XSS(1)->xstream, MOCK_XSTREAM(1));
	assert_true(CTX_XSS(1)->fini_called);
	assert_int_equal(CTX_XSS(1)->ult_rc, -DER_INVAL);
	for (unsigned i = 2; i <= ctx->engine.targets; ++i) {
		assert_ptr_equal(CTX_XSS(i)->xstream, ABT_XSTREAM_NULL);
		assert_true(CTX_XSS(i)->fini_called);
	}
}

/** verify best-effort cleanup does not re-finalize an xstream after a failed stop */
static void
test__dlck_xstream_stop_all_no_error__skips_failed_stop(void **state)
{
	struct ut_ctx *ctx = *state;
	int            rc;

	CTX_XSS_0->xstream = MOCK_XSTREAM_0;
	EXPECT_DLCK_ULT_CREATE(MOCK_POOL_0, DER_SUCCESS, Mock_thread, -DER_INVAL);
	EXPECT_ABT_THREAD_FREE(Mock_thread, ABT_SUCCESS);

	assert_false(CTX_XSS_0->fini_called);
	rc = dlck_xstream_stop(CTX_XSS_0);
	assert_int_equal(rc, -DER_INVAL);
	assert_true(CTX_XSS_0->fini_called);

	dlck_xstream_stop_all_no_error(ctx->xss, ctx->engine.targets);

	assert_ptr_equal(CTX_XSS_0->xstream, MOCK_XSTREAM_0);
}

/** verify stopping a never-created xstream succeeds without ABT or ULT calls */
static void
test__dlck_xstream_stop__not_created(void **state)
{
	struct ut_ctx *ctx = *state;
	int            rc;

	CTX_XSS_0->pool = ABT_POOL_NULL;

	rc = dlck_xstream_stop(CTX_XSS_0);

	assert_int_equal(rc, DER_SUCCESS);
	assert_false(CTX_XSS_0->fini_called);
}

/** verify stopping an xstream with a previously failed stop returns busy without a new fini ULT */
static void
test__dlck_xstream_stop__fini_called(void **state)
{
	struct ut_ctx *ctx = *state;
	int            rc;

	CTX_XSS_0->fini_called = true;

	rc = dlck_xstream_stop(CTX_XSS_0);

	assert_int_equal(rc, -DER_BUSY);
	assert_ptr_equal(CTX_XSS_0->pool, MOCK_POOL_0);
}

/** verify best-effort cleanup skips an xstream that was never created */
static void
test__dlck_xstream_stop_all_no_error__skips_not_created(void **state)
{
	struct ut_ctx *ctx = *state;

	CTX_XSS(0)->pool    = ABT_POOL_NULL;
	CTX_XSS(1)->xstream = MOCK_XSTREAM(1);
	EXPECT_DLCK_ULT_CREATE(MOCK_POOL(1), DER_SUCCESS, MOCK_THREAD(1), DER_SUCCESS);
	EXPECT_ABT_THREAD_FREE(MOCK_THREAD(1), ABT_SUCCESS);
	EXPECT_ABT_XSTREAM_FREE(&CTX_XSS(1)->xstream, ABT_SUCCESS);

	dlck_xstream_stop_all_no_error(ctx->xss, ctx->engine.targets);

	assert_false(CTX_XSS(0)->fini_called);
	assert_ptr_equal(CTX_XSS(1)->xstream, ABT_XSTREAM_NULL);
	assert_true(CTX_XSS(1)->fini_called);
}

/** verify allocation returns a per-target XStream argument */
static void
test__dlck_xstream_arg_alloc__success(void **state)
{
	struct ut_ctx     *ctx     = *state;
	struct xstream_arg arg_buf = {0};
	void              *arg     = NULL;
	int                rc;

	EXPECT_D_CALLOC(1, sizeof(struct xstream_arg), &arg_buf);

	rc = dlck_xstream_arg_alloc(&ctx->engine, 3, &ctx, &arg);

	assert_int_equal(rc, DER_SUCCESS);
	assert_ptr_equal(arg, &arg_buf);
	assert_ptr_equal(arg_buf.engine, &ctx->engine);
	assert_ptr_equal(arg_buf.xs, &ctx->xss[3]);
	assert_ptr_equal(arg_buf.ctrl, &ctx);
}

/** verify an argument allocation failure is returned */
static void
test__dlck_xstream_arg_alloc__failure(void **state)
{
	struct ut_ctx *ctx = *state;
	void          *arg = NULL;
	int            rc;

	EXPECT_D_CALLOC(1, sizeof(struct xstream_arg), NULL);

	rc = dlck_xstream_arg_alloc(&ctx->engine, 3, &ctx, &arg);

	assert_int_equal(rc, -DER_NOMEM);
	assert_null(arg);
}

/** verify freeing null XStream arguments is a no-op */
static void
test__dlck_xstream_arg_free__null(void **unused)
{
	void *arg = NULL;

	dlck_xstream_arg_free(NULL, &arg);
	assert_null(arg);
}

/** verify argument status is copied to the target slot before freeing */
static void
test__dlck_xstream_arg_free__collects_status(void **state)
{
	struct ut_ctx        *ctx              = *state;
	struct checker_status sts[TARGETS_MAX] = {{0}};
	struct xstream_arg    arg              = {.xs = &ctx->xss[2]};
	void                 *arg_ptr          = &arg;

	ctx->xss[2].tgt_id      = 2;
	sts[2].rc               = -DER_NOMEM;
	sts[2].warnings_num     = 9;
	sts[2].errors_num       = 9;
	arg.status.rc           = -DER_IO;
	arg.status.warnings_num = 3;
	arg.status.errors_num   = 2;
	expect_value(__wrap_d_free, ptr, &arg);

	dlck_xstream_arg_free(sts, &arg_ptr);

	assert_int_equal(sts[2].rc, -DER_IO);
	assert_int_equal(sts[2].warnings_num, 3);
	assert_int_equal(sts[2].errors_num, 2);
	assert_null(arg_ptr);
}

#define TEST_TARGETS(ID, FUNC, TARGETS)                                                            \
	{"DLCK_XSTREAM_" #ID ": " #FUNC, FUNC, setup_xstream, NULL, (void *)(uintptr_t)(TARGETS)}

static const struct CMUnitTest dlck_xstream_tests[] = {
    TEST_TARGETS(101, test__dlck_xstream_create__success, 0),
    TEST_TARGETS(102, test__dlck_xstream_create__failure, 0),
    TEST_TARGETS(103, test__dlck_xstream_create__pool_failure, 0),
    TEST_TARGETS(104, test__dlck_xstream_free__null, 0),
    TEST_TARGETS(105, test__dlck_xstream_free__resets_handles, 0),
    TEST_TARGETS(106, test__dlck_xstream_init_ult__sys_without_nvme, 0),
    TEST_TARGETS(107, test__dlck_xstream_init_ult__tls_failure, 0),
    TEST_TARGETS(108, test__dlck_xstream_init_ult__nvme_context_failure, 1),
    TEST_TARGETS(109, test__dlck_xstream_init_ult__eventual_failure, 0),
    TEST_TARGETS(110, test__dlck_xstream_init_ult__poll_ult_failure, 0),
    TEST_TARGETS(111, test__nvme_polling_ult__ready, 0),
    TEST_TARGETS(112, test__nvme_polling_ult__eventual_error, 0),
    TEST_TARGETS(113, test__nvme_polling_ult__not_ready_then_ready, 0),
    TEST_TARGETS(114, test__dlck_xstream_fini_ult__io_success, 1),
    TEST_TARGETS(115, test__dlck_xstream_fini_ult__eventual_set_failure, 1),
    TEST_TARGETS(116, test__dlck_xstream_fini_ult__no_nvme_env, 0),
    TEST_TARGETS(117, test__dlck_xstream_fini_ult__no_tls, 0),
    TEST_TARGETS(118, test__dlck_xstream_fini_ult__sys_without_nvme, 0),
    TEST_TARGETS(119, test__dlck_xstream_fini_ult__thread_join_failure, 1),
    TEST_TARGETS(120, test__dlck_xstream_fini_ult__thread_free_failure, 1),
    TEST_TARGETS(121, test__dlck_xstream_init__success, 0),
    TEST_TARGETS(122, test__dlck_xstream_init__body_failure, 0),
    TEST_TARGETS(123, test__dlck_xstream_init__ult_create_failure, 0),
    TEST_TARGETS(124, test__dlck_xstream_stop__success, 0),
    TEST_TARGETS(125, test__dlck_xstream_stop__fini_failure, 1),
    TEST_TARGETS(126, test__dlck_xstream_stop__pool_not_empty, 0),
    TEST_TARGETS(127, test__dlck_xstream_stop__free_failure, 0),
    TEST_TARGETS(128, test__dlck_xstream_stop_all_no_error__mixed_states, 3),
    TEST_TARGETS(129, test__dlck_xstream_stop_all_no_error__skips_failed_stop, 0),
    TEST_TARGETS(130, test__dlck_xstream_arg_alloc__success, 1),
    TEST_TARGETS(131, test__dlck_xstream_arg_alloc__failure, 1),
    TEST_TARGETS(132, test__dlck_xstream_arg_free__null, 0),
    TEST_TARGETS(133, test__dlck_xstream_arg_free__collects_status, 1),
    TEST_TARGETS(134, test__dlck_xstream_stop__not_created, 0),
    TEST_TARGETS(135, test__dlck_xstream_stop__fini_called, 0),
    TEST_TARGETS(136, test__dlck_xstream_stop_all_no_error__skips_not_created, 1),
};

int
main(int argc, char **argv)
{
	if (argc > 1) {
		dlck_ut_filter(argc, argv);
	}
	d_register_alt_assert(mock_assert);

	return cmocka_run_group_tests_name("dlck_xstream_ut", dlck_xstream_tests, NULL, NULL);
}
