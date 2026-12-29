/**
 * (C) Copyright 2025-2026 Hewlett Packard Enterprise Development LP
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */

#ifndef __DAOS_CHECKER_H__
#define __DAOS_CHECKER_H__

#include <stdarg.h>
#include <daos/common.h>
#include <gurt/common.h>

#define CK_IDX_FMT         "[%" PRIu64 "]"

#define CHECKER_INDENT_MAX 10

/**
 * @enum checker_event
 *
 * Checker event types.
 */
enum checker_event {
	CHECKER_EVENT_INVALID = -1,
	CHECKER_EVENT_ERROR   = 0,
	CHECKER_EVENT_WARNING,
};

/**
 * @struct checker_options
 *
 * Checker control options.
 */
struct checker_options {
	enum checker_event cko_non_zero_padding;
};

struct checker_status {
	unsigned warnings_num;
	unsigned errors_num;
	int      rc; /** return code */
};

/**
 * @struct checker
 *
 * Checker state.
 */
struct checker {
	/** input */
	void                  *ck_private;
	struct checker_options ck_options;
	/** state */
	uint8_t                ck_level;
	char                  *ck_prefix;
	void (*ck_indent_set)(struct checker *ck);
	/** output */
	int (*ck_vprintf)(struct checker *ck, const char *fmt, va_list ap);
	struct checker_status ck_status;
};

#define CHECKER_ERROR_INFIX   "error: "
#define CHECKER_WARNING_INFIX "warning: "
#define CHECKER_OK_INFIX      "ok"

/** helpers */

/**
 * Simple argument translation ... -> va_list
 *
 * \param[in] ck	Checker to call.
 * \param[in] fmt	Format.
 * \param[in] ...	Format's arguments.
 *
 * \retval DER_SUCCESS	Success.
 * \retval -DER_*	Error.
 */
static inline int
ck_common_printf(struct checker *ck, const char *fmt, ...)
{
	va_list args;
	int     rc;

	va_start(args, fmt);
	rc = ck->ck_vprintf(ck, fmt, args);
	va_end(args);

	return rc;
}

/** basic helpers */

/**
 * The IS_CHECKER and IS_NOT_CHECKER macros do two things:
 * 1. Check whether the checker is present (non-NULL) or absent (NULL).
 * 2. Provide branch-prediction hints.
 *
 * The checker code resides in the same binaries as the main execution code. It is essential that
 * adding the checker code does not slow down the main execution path. Therefore, branch-prediction
 * hints are necessary to avoid degrading performance on the main execution path.
 */
#define IS_CHECKER(ck)     (unlikely((ck) != NULL))
#define IS_NOT_CHECKER(ck) (likely((ck) == NULL))

#define YES_NO_STR(cond)   ((cond) ? "yes" : "no")

/** direct printf macros with and without prefix */

#define CK_PRINTF(ck, fmt, ...)                                                                    \
	do {                                                                                       \
		if (IS_CHECKER(ck)) {                                                              \
			(void)ck_common_printf(ck, "%s" fmt, (ck)->ck_prefix, ##__VA_ARGS__);      \
		}                                                                                  \
	} while (0)

#define CK_PRINTF_WO_PREFIX(ck, fmt, ...)                                                          \
	do {                                                                                       \
		if (IS_CHECKER(ck)) {                                                              \
			(void)ck_common_printf(ck, fmt, ##__VA_ARGS__);                            \
		}                                                                                  \
	} while (0)

/** append + new line shortcuts */

#define CK_APPENDL_OK(ck) CK_PRINTF_WO_PREFIX(ck, CHECKER_OK_INFIX ".\n")

#define CK_APPENDL_RC(ck, rc)                                                                      \
	do {                                                                                       \
		if (rc == DER_SUCCESS) {                                                           \
			CK_APPENDL_OK(ck);                                                         \
		} else {                                                                           \
			CK_PRINTF_WO_PREFIX(ck, CHECKER_ERROR_INFIX DF_RC "\n", DP_RC(rc));        \
		}                                                                                  \
	} while (0)

#define CK_WARN_NUM_INC(ck)                                                                        \
	if (IS_CHECKER(ck)) {                                                                      \
		++(ck)->ck_status.warnings_num;                                                    \
	}

#define CK_ERR_NUM_INC(ck)                                                                         \
	if (IS_CHECKER(ck)) {                                                                      \
		++(ck)->ck_status.errors_num;                                                      \
	}

#define CK_RC_SET(ck, rc)                                                                          \
	if (IS_CHECKER(ck)) {                                                                      \
		if ((ck)->ck_status.rc == DER_SUCCESS)                                             \
			(ck)->ck_status.rc = (rc);                                                 \
	}

#define CK_APPENDFL_ERR(ck, fmt, ...)                                                              \
	do {                                                                                       \
		CK_PRINTF_WO_PREFIX(ck, CHECKER_ERROR_INFIX fmt "\n", ##__VA_ARGS__);              \
		CK_ERR_NUM_INC(ck);                                                                \
	} while (0)

#define CK_APPENDFL_WARN(ck, fmt, ...)                                                             \
	do {                                                                                       \
		CK_PRINTF_WO_PREFIX(ck, CHECKER_WARNING_INFIX fmt "\n", ##__VA_ARGS__);            \
		CK_WARN_NUM_INC(ck);                                                               \
	} while (0)

#define CK_APPENDL(ck, msg) CK_PRINTF_WO_PREFIX(ck, msg "\n")

/** printf + return code  + new line shortcuts */

#define CK_PRINTFL_RC(ck, rc, fmt, ...)                                                            \
	do {                                                                                       \
		if (rc == DER_SUCCESS) {                                                           \
			CK_PRINTF(ck, fmt ": " CHECKER_OK_INFIX ".\n", ##__VA_ARGS__);             \
		} else {                                                                           \
			CK_PRINTF(ck, CHECKER_ERROR_INFIX fmt ": " DF_RC "\n", ##__VA_ARGS__,      \
				  DP_RC(rc));                                                      \
		}                                                                                  \
	} while (0)

#define CK_PRINTF_ERR(ck, fmt, ...)                                                                \
	do {                                                                                       \
		CK_PRINTF(ck, CHECKER_ERROR_INFIX fmt, ##__VA_ARGS__);                             \
		CK_ERR_NUM_INC(ck);                                                                \
	} while (0)

#define CK_PRINTF_WARN(ck, fmt, ...)                                                               \
	do {                                                                                       \
		CK_PRINTF(ck, CHECKER_WARNING_INFIX fmt, ##__VA_ARGS__);                           \
		CK_WARN_NUM_INC(ck);                                                               \
	} while (0)

/**
 * An assert while run without a checker. A checker message otherwise.
 *
 * \param[in] ck	Checker's state.
 * \param[in] msg	Message to print.
 * \param[in] cond	Condition to assert (without a checker) or condition to check (with a
 * checker).
 */
#define CK_ASSERT(ck, msg, cond)                                                                   \
	do {                                                                                       \
		if (IS_CHECKER(ck)) {                                                              \
			CK_PRINTF(ck, msg "%s\n", YES_NO_STR(cond));                               \
		} else {                                                                           \
			D_ASSERT(cond);                                                            \
		}                                                                                  \
	} while (0)

/** manage the checker print's indentation */

static inline void
checker_print_indent_inc(struct checker *ck)
{
	if (IS_NOT_CHECKER(ck)) {
		return;
	}
	D_ASSERTF(ck->ck_level < CHECKER_INDENT_MAX,
		  "Cannot increase the indent level: %u >= %d (max)\n", ck->ck_level,
		  CHECKER_INDENT_MAX);

	ck->ck_level++;
	ck->ck_indent_set(ck);
}

static inline void
checker_print_indent_dec(struct checker *ck)
{
	if (IS_NOT_CHECKER(ck)) {
		return;
	}

	D_ASSERTF(ck->ck_level > 0, "Cannot decrease the indent level: %u == 0 (min)\n",
		  ck->ck_level);

	ck->ck_level--;
	ck->ck_indent_set(ck);
}

#define CK_INDENT(ck, exp)                                                                         \
	do {                                                                                       \
		checker_print_indent_inc(ck);                                                      \
		exp;                                                                               \
		checker_print_indent_dec(ck);                                                      \
	} while (0)

/** fault injection helpers */

/**
 * Proxy the fault injection location from the checker-specific definition to the
 * DAOS fault injection definition.
 *
 * \param[in] fail_loc_in Checker-specific fault location.
 *
 * \return Corresponding DAOS fault location.
 */
static inline uint64_t
checker_fi_proxy(uint64_t fail_loc_in)
{
	switch (fail_loc_in) {
	case DLCK_FAULT_POOL_NVME_HEALTH:
		return DAOS_FAULT_POOL_NVME_HEALTH;
	case DLCK_FAULT_POOL_OPEN_BIO:
		return DAOS_FAULT_POOL_OPEN_BIO;
	case DLCK_FAULT_POOL_OPEN_UMEM:
		return DAOS_FAULT_POOL_OPEN_UMEM;
	case DLCK_FAULT_POOL_OPEN_MAGIC:
		return DAOS_FAULT_POOL_OPEN_MAGIC;
	case DLCK_FAULT_POOL_OPEN_VERSION:
		return DAOS_FAULT_POOL_OPEN_VERSION;
	case DLCK_FAULT_POOL_OPEN_UUID:
		return DAOS_FAULT_POOL_OPEN_UUID;
	case DAOS_FAULT_CONT_TREE_INV_CLASS:
		return DAOS_FAULT_BTREE_OPEN_INV_CLASS;
	case DAOS_FAULT_CONT_TREE_UNEXP_CLASS:
		return DAOS_FAULT_BTREE_OPEN_UNEXP_CLASS;
	case DAOS_FAULT_CONT_TREE_UNREG_CLASS:
		return DAOS_FAULT_BTREE_OPEN_UNREG_CLASS;
	case DAOS_FAULT_CONT_TREE_FEATURES:
		return DAOS_FAULT_BTREE_FEATURES;
	case DAOS_FAULT_GC_TREE_INV_CLASS:
		return DAOS_FAULT_BTREE_OPEN_INV_CLASS;
	case DAOS_FAULT_GC_TREE_UNEXP_CLASS:
		return DAOS_FAULT_BTREE_OPEN_UNEXP_CLASS;
	case DAOS_FAULT_GC_TREE_UNREG_CLASS:
		return DAOS_FAULT_BTREE_OPEN_UNREG_CLASS;
	case DAOS_FAULT_GC_TREE_FEATURES:
		return DAOS_FAULT_BTREE_FEATURES;
	case DLCK_FAULT_CONT_DOES_NOT_EXIST:
		return DAOS_FAULT_CONT_DOES_NOT_EXIST;
	case DAOS_FAULT_OBJ_TREE_INV_CLASS:
		return DAOS_FAULT_BTREE_OPEN_INV_CLASS;
	case DAOS_FAULT_OBJ_TREE_UNEXP_CLASS:
		return DAOS_FAULT_BTREE_OPEN_UNEXP_CLASS;
	case DAOS_FAULT_OBJ_TREE_UNREG_CLASS:
		return DAOS_FAULT_BTREE_OPEN_UNREG_CLASS;
	case DAOS_FAULT_OBJ_TREE_FEATURES:
		return DAOS_FAULT_BTREE_FEATURES;
	case DLCK_FAULT_OBJ_ILOG_MAGIC:
		return DAOS_FAULT_ILOG_MAGIC;
	case DLCK_FAULT_DKEY_TREE_INV_CLASS:
		return DAOS_FAULT_BTREE_OPEN_INV_CLASS;
	case DLCK_FAULT_DKEY_TREE_UNEXP_CLASS:
		return DAOS_FAULT_BTREE_OPEN_UNEXP_CLASS;
	case DLCK_FAULT_DKEY_TREE_UNREG_CLASS:
		return DAOS_FAULT_BTREE_OPEN_UNREG_CLASS;
	case DLCK_FAULT_DKEY_TREE_FEATURES:
		return DAOS_FAULT_BTREE_FEATURES;
	case DLCK_FAULT_DKEY_ILOG_MAGIC:
		return DAOS_FAULT_ILOG_MAGIC;
	case DLCK_FAULT_AKEY_TREE_INV_CLASS:
		return DAOS_FAULT_BTREE_OPEN_INV_CLASS;
	case DLCK_FAULT_AKEY_TREE_UNEXP_CLASS:
		return DAOS_FAULT_BTREE_OPEN_UNEXP_CLASS;
	case DLCK_FAULT_AKEY_TREE_UNREG_CLASS:
		return DAOS_FAULT_BTREE_OPEN_UNREG_CLASS;
	case DLCK_FAULT_AKEY_TREE_FEATURES:
		return DAOS_FAULT_BTREE_FEATURES;
	case DLCK_FAULT_AKEY_ILOG_MAGIC:
		return DAOS_FAULT_ILOG_MAGIC;
	case DLCK_FAULT_DKEY_WRONG_RECORD_TYPE:
		return DAOS_FAULT_KEY_WRONG_RECORD_TYPE;
	case DLCK_FAULT_DKEY_INV_RECORD_TYPE:
		return DAOS_FAULT_KEY_INV_RECORD_TYPE;
	case DLCK_FAULT_AKEY_WRONG_RECORD_TYPE:
		return DAOS_FAULT_KEY_WRONG_RECORD_TYPE;
	case DLCK_FAULT_AKEY_INV_RECORD_TYPE:
		return DAOS_FAULT_KEY_INV_RECORD_TYPE;
	default:
		D_ASSERTF(0, "Unknown fail location: %lu\n", fail_loc_in);
		return 0;
	}
}

/**
 * Enter a fault injection point for the checker.
 *
 * This function assumes you enable a proxy fault via a config file. Each of the proxy faults have
 * only one corresponding DAOS fault location. This fault location is set progrmatically to fail
 * only once. Before exit this function disables faults injected via a config file so a
 * programmatically set fault can take effect. Call the \ref checker_fi_exit() function after
 * exiting the tested code.
 *
 * Note: Proxy faults require the process to have just one execution stream. Mutlitple execution
 * streams are not supported.
 *
 * \param[in] exp_fail_locs	NULL-terminated array of expected fault locations.
 * \param[out] re_enable	Whether to re-enable fault injection on \ref checker_fi_exit().
 */
static inline void
checker_fi_entry(const uint64_t *exp_fail_locs, bool *re_enable)
{
	uint64_t fail_loc_out;
	int      i = 0;

	*re_enable = false;

	if (!d_fault_inject_is_enabled()) {
		return;
	}

	for (i = 0; exp_fail_locs[i] != 0; i++) {
		if (DAOS_FAIL_CHECK(exp_fail_locs[i])) {
			fail_loc_out = checker_fi_proxy(exp_fail_locs[i]);
			daos_fail_loc_set(fail_loc_out | DAOS_FAIL_ONCE);

			/**
			 * Disable faults injected via the config file so the programmatically set
			 * fault can take effect.
			 */
			d_fault_inject_disable();
			*re_enable = true;

			return;
		}
	}
}

/**
 * Exit a fault injection point for the checker.
 *
 * This function re-enables fault injection if it was previously disabled by \ref
 * checker_fi_entry().
 *
 * \param[in] re_enable	Whether to re-enable fault injection.
 */
static inline void
checker_fi_exit(bool re_enable)
{
	struct d_fault_attr_t blank = {0};

	if (re_enable) {
		/** Zero out fault attributes for both groups just in case the fault set in \p
		 * checker_fi_entry was not consumed. */
		d_fault_attr_set(DAOS_FAIL_UNIT_TEST_GROUP, blank);
		d_fault_attr_set(DAOS_FAIL_SYS_TEST_GROUP, blank);
		d_fault_inject_enable();
	}
}

#endif /** __DAOS_CHECKER_H__ */
