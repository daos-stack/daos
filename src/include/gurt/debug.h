/*
 * (C) Copyright 2017-2023 Intel Corporation.
 * (C) Copyright 2025 Google LLC
 * (C) Copyright 2025-2026 Hewlett Packard Enterprise Development LP
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */

#ifndef __GURT_DEBUG_H__
#define __GURT_DEBUG_H__

#include <stdio.h>
#include <stddef.h>
#include <assert.h>

#include <gurt/debug_setup.h>
#include <daos_errno.h>

/**
 * \file
 * Debug macros and functions
 */

/** @addtogroup GURT_DEBUG
 * @{
 */

#define D_FOREACH_GURT_FAC(ACTION, arg)                                 \
	ACTION(misc, misc, arg)  /* misc debug messages */              \
	ACTION(mem,  mem,  arg)  /* memory debug messages */            \
	ACTION(swim, swim, arg)  /* swim debug messages (move ?) */     \
	ACTION(fi,   fi,   arg)  /* fault injection debug messages */   \
	ACTION(telem, telem, arg)  /* telemetry debug messages */

/**
 * d_alt_assert is a pointer to an alternative assert function, meaning an
 * alternative to the C library assert(). It is declared in gurt/debug.c. See
 * the example in D_ASSERT for how this is called from a macro.
 *
 * \param[in] result		The expression to assert
 * \param[in] expression	The expression as string
 * \param[in] file		The file which calls the alternative assert
 * \param[in] line		The line which calls the alternative assert
 */
extern void (*d_alt_assert)(const int, const char*, const char*, const int);

#define DB_ALL_BITS	"all"

#define D_LOG_FILE_ENV	"D_LOG_FILE"	/**< Env to specify log file */
#define D_LOG_SIZE_ENV	"D_LOG_SIZE"	/**< Env to specify log max file size */
#define D_LOG_MASK_ENV	"D_LOG_MASK"	/**< Env to specify log mask */

/**< Env to specify log file pid append to filename*/
#define D_LOG_FILE_APPEND_PID_ENV	"D_LOG_FILE_APPEND_PID"

/**< Env to specify rank to append to the log filename */
#define D_LOG_FILE_APPEND_RANK_ENV	"D_LOG_FILE_APPEND_RANK"

/**< Env to specify log truncation option */
#define D_LOG_TRUNCATE_ENV		"D_LOG_TRUNCATE"

/**< Env to specify flush priority */
#define D_LOG_FLUSH_ENV			"D_LOG_FLUSH"

/**< Env to specify stderr merge with logfile*/
#define D_LOG_STDERR_IN_LOG_ENV	"D_LOG_STDERR_IN_LOG"

/* Enable shadow warning where users use same variable name in nested scope.  This enables use of a
 * variable in the macro below and is just good coding practice.
 */
#pragma GCC diagnostic error "-Wshadow"

/** Internal macro for printing the message using resolved mask */
#define _D_LOG_NOCHECK(mask, fmt, ...)				\
	d_log(mask, "%s:%d %s() " fmt, __FILE__, __LINE__,	\
	      __func__, ##__VA_ARGS__)

/** Internal macro for printing trace message with resolved mask */
#define _D_TRACE_NOCHECK(mask, ptr, fmt, ...)			\
	d_log(mask, "%s:%d %s(%p) " fmt, __FILE__, __LINE__,	\
	      __func__, ptr, ##__VA_ARGS__)

/** Internal macro for saving the log, checking it, and printing, if enabled */
#define _D_LOG_CHECK(func, saved_mask, mask, ...)                                                  \
	do {                                                                                       \
		(saved_mask) = d_log_check(mask);                                                  \
		if (saved_mask) {                                                                  \
			func(saved_mask, ##__VA_ARGS__);                                           \
		}                                                                                  \
	} while (0)

/* The _D_LOG internal macro checks the specified mask and, if enabled, it logs the message,
 * prependng the file, line, and function name.  This function can be used directly by users or by
 * user defined macros if the provided log level macros are not flexible enough.
 */
#define _D_LOG(func, mask, ...)                                                                    \
	do {                                                                                       \
		int __tmp_mask;                                                                    \
		_D_LOG_CHECK(func, __tmp_mask, mask, ##__VA_ARGS__);                               \
	} while (0)

#define _D_DEBUG_W_SAVED_MASK(func, saved_mask, level, ...)                                        \
	do {                                                                                       \
		if (__builtin_expect(saved_mask, 0)) {                                             \
			if ((saved_mask) == (int)DLOG_UNINIT) {                                    \
				_D_LOG_CHECK(func, saved_mask, (level) | D_LOGFAC, ##__VA_ARGS__); \
				break;                                                             \
			}                                                                          \
			func(saved_mask, ##__VA_ARGS__);                                           \
		}                                                                                  \
	} while (0)

#define _D_DEBUG(func, flag, ...)                                                                  \
	_D_DEBUG_W_SAVED_MASK(func, DD_FLAG(flag, D_LOGFAC), flag, ##__VA_ARGS__)

#define D_LOG_ENABLED(flag)					\
	({							\
		_D_DEBUG(D_NOOP, flag);				\
		__builtin_expect(DD_FLAG(flag, D_LOGFAC), 0);	\
	})

/* Log a message conditionally upon resolving the mask
 *
 * The mask is combined with D_LOGFAC which the user should define before
 * including debug headers
 *
 * \param mask	The debug bits or priority mask
 * \param fmt	The format string to print
 *
 *  User should define D_LOGFAC for the file
 */
#define D_DEBUG(flag, fmt, ...)				\
	_D_DEBUG(_D_LOG_NOCHECK, flag, fmt, ##__VA_ARGS__)

/* Log a pointer value and message conditionally upon resolving the mask
 *
 * The mask is combined with D_LOGFAC which the user should define before
 * including debug headers
 *
 * \param mask	The debug bits or priority mask
 * \param ptr	A pointer value that is put into the message
 * \param fmt	The format string to print
 *
 *  User should define D_LOGFAC for the file
 */
#define D_TRACE_DEBUG(flag, ptr, fmt, ...)				\
	_D_DEBUG(_D_TRACE_NOCHECK, flag, ptr, fmt, ##__VA_ARGS__)

/** Special conditional debug so we can pass different flags to base routine
 *  based on a condition.   With V2, things like cond ? flag1 : flag2 don't
 *  work natively.
 */
#define D_CDEBUG(cond, flag_true, flag_false, ...)		\
	do {							\
		if (cond)					\
			D_DEBUG(flag_true, __VA_ARGS__);	\
		else						\
			D_DEBUG(flag_false, __VA_ARGS__);	\
	} while (0)

#define DL_CDEBUG(cond, flag_true, flag_false, _rc, _fmt, ...)                                     \
	do {                                                                                       \
		if (cond)                                                                          \
			D_DEBUG(flag_true, _fmt ": " DF_RC " \n", ##__VA_ARGS__, DP_RC(_rc));      \
		else                                                                               \
			D_DEBUG(flag_false, _fmt ": " DF_RC "\n", ##__VA_ARGS__, DP_RC(_rc));      \
	} while (0)

/* Register a descriptor with a parent and a type */
#define D_TRACE_UP(flag, ptr, parent, type)				\
	D_TRACE_DEBUG(flag, ptr, "Registered new '%s' from %p\n",	\
		      type, parent)

/* De-register a descriptor, including all aliases */
#define D_TRACE_DOWN(flag, ptr)						\
	D_TRACE_DEBUG(flag, ptr, "Deregistered\n")

/** Register a root with type */
#define D_TRACE_ROOT(flag, ptr, type)					\
	D_TRACE_DEBUG(flag, ptr, "Registered new '%s' as root\n", type)

/** Helper macros to conditionally output logs conditionally based on
 *  the message priority and the current log level.  See D_DEBUG and
 *  D_TRACE_DEBUG
 */
#define D_INFO(fmt, ...)	D_DEBUG(DLOG_INFO, fmt, ## __VA_ARGS__)
#define D_NOTE(fmt, ...)	D_DEBUG(DLOG_NOTE, fmt, ## __VA_ARGS__)
#define D_WARN(fmt, ...)	D_DEBUG(DLOG_WARN, fmt, ## __VA_ARGS__)
#define D_ERROR(fmt, ...)	D_DEBUG(DLOG_ERR, fmt, ## __VA_ARGS__)
#define D_ALERT(fmt, ...)	D_DEBUG(DLOG_ALERT, fmt, ## __VA_ARGS__)
#define D_CRIT(fmt, ...)	D_DEBUG(DLOG_CRIT, fmt, ## __VA_ARGS__)
#define D_FATAL(fmt, ...)	D_DEBUG(DLOG_EMERG, fmt, ## __VA_ARGS__)
#define D_EMIT(fmt, ...)	D_DEBUG(DLOG_EMIT, fmt, ## __VA_ARGS__)

#define D_TRACE_INFO(ptr, fmt, ...)	\
	D_TRACE_DEBUG(DLOG_INFO, ptr, fmt, ## __VA_ARGS__)
#define D_TRACE_NOTE(ptr, fmt, ...)	\
	D_TRACE_DEBUG(DLOG_NOTE, ptr, fmt, ## __VA_ARGS__)
#define D_TRACE_WARN(ptr, fmt, ...)	\
	D_TRACE_DEBUG(DLOG_WARN, ptr, fmt, ## __VA_ARGS__)
#define D_TRACE_ERROR(ptr, fmt, ...)	\
	D_TRACE_DEBUG(DLOG_ERR, ptr, fmt, ## __VA_ARGS__)
#define D_TRACE_ALERT(ptr, fmt, ...)	\
	D_TRACE_DEBUG(DLOG_ALERT, ptr, fmt, ## __VA_ARGS__)
#define D_TRACE_CRIT(ptr, fmt, ...)	\
	D_TRACE_DEBUG(DLOG_CRIT, ptr, fmt, ## __VA_ARGS__)
#define D_TRACE_FATAL(ptr, fmt, ...)	\
	D_TRACE_DEBUG(DLOG_EMERG, ptr, fmt, ## __VA_ARGS__)
#define D_TRACE_EMIT(ptr, fmt, ...)	\
	D_TRACE_DEBUG(DLOG_EMIT, ptr, fmt, ## __VA_ARGS__)

/* Alternative versions of D_ERROR and D_WARN.
 *
 * These take a rc value and possibly a descriptor so we are able to better control the output.
 * Below INFO level we don't typically use DF_RC and just print daos errno as integers, plus
 * end-users are less likely to be reading debug logs than error logs.
 */
#define DHL_INFO(_desc, _rc, _fmt, ...)                                                            \
	_D_DEBUG(_D_TRACE_NOCHECK, DLOG_INFO, (_desc), _fmt ": " DF_RC "\n", ##__VA_ARGS__,        \
		 DP_RC(_rc))
#define DHL_WARN(_desc, _rc, _fmt, ...)                                                            \
	_D_DEBUG(_D_TRACE_NOCHECK, DLOG_WARN, (_desc), _fmt ": " DF_RC "\n", ##__VA_ARGS__,        \
		 DP_RC(_rc))
#define DHL_ERROR(_desc, _rc, _fmt, ...)                                                           \
	_D_DEBUG(_D_TRACE_NOCHECK, DLOG_ERR, (_desc), _fmt ": " DF_RC "\n", ##__VA_ARGS__,         \
		 DP_RC(_rc))

#define DL_INFO(_rc, _fmt, ...)  D_DEBUG(DLOG_INFO, _fmt ": " DF_RC "\n", ##__VA_ARGS__, DP_RC(_rc))
#define DL_WARN(_rc, _fmt, ...)  D_DEBUG(DLOG_WARN, _fmt ": " DF_RC "\n", ##__VA_ARGS__, DP_RC(_rc))
#define DL_ERROR(_rc, _fmt, ...) D_DEBUG(DLOG_ERR, _fmt ": " DF_RC "\n", ##__VA_ARGS__, DP_RC(_rc))

#define DHS_INFO(_desc, _rc, _fmt, ...)                                                            \
	_D_DEBUG(_D_TRACE_NOCHECK, DLOG_INFO, (_desc), _fmt ": %d (%s)\n", ##__VA_ARGS__, _rc,     \
		 strerror(_rc))
#define DHS_WARN(_desc, _rc, _fmt, ...)                                                            \
	_D_DEBUG(_D_TRACE_NOCHECK, DLOG_WARN, (_desc), _fmt ": %d (%s)\n", ##__VA_ARGS__, _rc,     \
		 strerror(_rc))
#define DHS_ERROR(_desc, _rc, _fmt, ...)                                                           \
	_D_DEBUG(_D_TRACE_NOCHECK, DLOG_ERR, (_desc), _fmt ": %d (%s)\n", ##__VA_ARGS__, _rc,      \
		 strerror(_rc))

#define DS_INFO(_rc, _fmt, ...)                                                                    \
	D_DEBUG(DLOG_INFO, _fmt ": %d (%s)\n", ##__VA_ARGS__, _rc, strerror(_rc))
#define DS_WARN(_rc, _fmt, ...)                                                                    \
	D_DEBUG(DLOG_WARN, _fmt ": %d (%s)\n", ##__VA_ARGS__, _rc, strerror(_rc))
#define DS_ERROR(_rc, _fmt, ...)                                                                   \
	D_DEBUG(DLOG_ERR, _fmt ": %d (%s)\n", ##__VA_ARGS__, _rc, strerror(_rc))

#ifdef D_USE_GURT_FAC
D_FOREACH_GURT_FAC(D_LOG_DECLARE_FAC, D_NOOP)
#endif /* D_USE_GURT_FAC */

D_FOREACH_GURT_DB(D_LOG_DECLARE_DB, D_NOOP)

/**
 * D_PRINT_ERR must be used for any error logging before clog is enabled or
 * after it is disabled
 */
#define D_PRINT_ERR(fmt, ...)					\
	do {							\
		fprintf(stderr, "%s:%d:%s() " fmt, __FILE__,	\
			__LINE__, __func__, ## __VA_ARGS__);	\
		fflush(stderr);					\
	} while (0)

/**
 * Add a new log facility.
 *
 * \param[in] aname	abbr. name for the facility, for example DSR.
 * \param[in] lname	long name for the facility, for example DSR.
 *
 * \return		new positive facility number on success, -1 on error.
 */
static inline int
d_add_log_facility(const char *aname, const char *lname)
{
	return d_log_allocfacility(aname, lname);
}

/**
 * Add a new log facility.
 *
 * \param[out] fac	facility number to be returned
 * \param[in] aname	abbr. name for the facility, for example DSR.
 * \param[in] lname	long name for the facility, for example DSR.
 *
 * \return		0 on success, -1 on error.
 */
static inline int
d_init_log_facility(int *fac, const char *aname, const char *lname)
{
	assert(fac != NULL);

	*fac = d_add_log_facility(aname, lname);
	if (*fac < 0) {
		D_PRINT_ERR("d_add_log_facility failed, *fac: %d\n", *fac);
		return -DER_UNINIT;
	}

	return DER_SUCCESS;
}

/**
 * Get allocated debug bit for the given debug bit name.
 *
 * \param[in] bitname	short name for given bit
 * \param[out] dbgbit	allocated bit mask
 *
 * \return		0 on success, -1 on error
 */
int d_log_getdbgbit(d_dbug_t *dbgbit, char *bitname);

/**
 * Set an alternative assert function. This is useful in unit testing when you
 * may want to replace assert() with cmocka's mock_assert() so that you can
 * test if a function throws an assertion with cmocka's expect_assert_failure().
 *
 * \param[in] alt_assert	Function pointer to the alternative assert
 *
 * \return			0 on success, -DER_INVAL on error
 */
int d_register_alt_assert(void (*alt_assert)(const int, const char*,
					     const char*, const int));

/**
 * \brief D_FATAL the provided memory range in hex.
 *
 * \param[in] ptr	Start of the memory range.
 * \param[in] size	Size of the memory range.
 */
void
d_log_memory(const uint8_t *ptr, size_t size);

/**
 * D_PRINT can be used for output to stdout with or without clog being enabled
 */
#define D_PRINT(fmt, ...)						\
	do {								\
		fprintf(stdout, fmt, ## __VA_ARGS__);			\
		fflush(stdout);						\
	} while (0)

/* Assert cond is true */
#define D_ASSERT(e)							\
	do {								\
		if (likely(e))						\
			break;						\
		D_FATAL("Assertion '%s' failed\n", #e);			\
		d_log_sync();						\
		if (d_alt_assert != NULL)				\
			d_alt_assert(0, #e, __FILE__, __LINE__);	\
		assert(0);						\
	} while (0)

/* Report actual and expected values for equality assertions. */
#define D_ASSERTEQ(x, y)                                                                           \
	do {                                                                                       \
		__typeof__(x) _d_asserteq_actual   = (x);                                          \
		__typeof__(y) _d_asserteq_expected = (y);                                          \
		if (likely(_d_asserteq_actual == _d_asserteq_expected))                            \
			break;                                                                     \
		D_FATAL("Assertion \"%s == %s\" failed, actual 0x%llx, expected 0x%llx\n", #x, #y, \
			(unsigned long long)_d_asserteq_actual,                                    \
			(unsigned long long)_d_asserteq_expected);                                 \
		d_log_sync();                                                                      \
		if (d_alt_assert != NULL)                                                          \
			d_alt_assert(0, #x " == " #y, __FILE__, __LINE__);                         \
		assert(0);                                                                         \
	} while (0)

#define D_ASSERTF_MEM(cond, ptr, size, fmt, ...)                                                   \
	do {                                                                                       \
		if (likely(cond))                                                                  \
			break;                                                                     \
		D_FATAL("Assertion '%s' failed: " fmt, #cond, ##__VA_ARGS__);                      \
		d_log_memory((uint8_t *)ptr, size);                                                \
		if (d_alt_assert != NULL)                                                          \
			d_alt_assert(0, #cond, __FILE__, __LINE__);                                \
		assert(0);                                                                         \
	} while (0)

/* Assert cond is true with message to report on failure */
#define D_ASSERTF(cond, fmt, ...)						\
	do {									\
		if (likely(cond))						\
			break;							\
		D_FATAL("Assertion '%s' failed: " fmt, #cond, ## __VA_ARGS__);	\
		if (d_alt_assert != NULL)					\
			d_alt_assert(0, #cond, __FILE__, __LINE__);		\
		assert(0);							\
	} while (0)

#define D_CASSERT(cond, ...)						\
	_Static_assert(cond, #cond ": " __VA_ARGS__)

#define DF_U64		"%" PRIu64
#define DF_X64		"%" PRIx64

#ifndef DF_HG_RC
#define DF_HG_RC "%d (%s)"
#define DP_HG_RC(rc) rc, HG_Error_to_string(rc)
#endif /* DF_HG_RC */

/** @}
 */
#endif /* __GURT_DEBUG_H__ */
