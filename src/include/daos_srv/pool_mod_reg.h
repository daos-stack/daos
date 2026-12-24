/**
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
/**
 * The requests which are at work on a target, for the preparation of the target for a
 * reintegration.
 *
 * A request is refused on entry if it relies on a pool map older than the fence of the
 * target. One which entered before the fence was raised is not: it may be in VOS, in a bulk
 * transfer or in a retry, a read as well as a modification without a DTX, which the
 * modification fence of VOS does not see. The preparation waits until those have left before
 * it surveys, destroys or discards anything on the target.
 *
 * Each request registers in the code which checks the fence, without yielding in between,
 * and leaves when it is over. The register tells apart the requests which entered below the
 * fence of now ("old") from those which entered at it: only the old ones are waited for, a
 * request which is sent to the target once it is UP does not hold a later preparation back
 * longer than the ones it could not know of.
 *
 * Used on the xstream of the target only. Nothing in here depends on the engine.
 */
#ifndef __DAOS_SRV_POOL_MOD_REG_H__
#define __DAOS_SRV_POOL_MOD_REG_H__

#include <daos/common.h>

struct ds_pool_mod_reg {
	/** the requests at work */
	uint32_t pmr_users;
	/** those of them which entered below the fence of now */
	uint32_t pmr_old;
};

/**
 * A request enters, after it passed the check of the fence \a fence. Returns what it has to
 * leave with.
 */
static inline uint32_t
ds_pool_mod_reg_enter(struct ds_pool_mod_reg *reg, uint32_t fence)
{
	reg->pmr_users++;
	return fence;
}

/**
 * A request which entered with \a cookie leaves; \a fence is the fence of now.
 */
static inline void
ds_pool_mod_reg_exit(struct ds_pool_mod_reg *reg, uint32_t cookie, uint32_t fence)
{
	D_ASSERT(reg->pmr_users > 0);
	reg->pmr_users--;
	if (cookie < fence) {
		D_ASSERT(reg->pmr_old > 0);
		reg->pmr_old--;
	}
	D_ASSERT(reg->pmr_old <= reg->pmr_users);
}

/** The fence is raised from \a from to \a to: who is at work entered below it. */
static inline void
ds_pool_mod_reg_fence(struct ds_pool_mod_reg *reg, uint32_t from, uint32_t to)
{
	if (to > from)
		reg->pmr_old = reg->pmr_users;
}

/** Whether a request which entered below the fence is still at work. */
static inline bool
ds_pool_mod_reg_busy(const struct ds_pool_mod_reg *reg)
{
	return reg->pmr_old > 0;
}

#endif /* __DAOS_SRV_POOL_MOD_REG_H__ */
