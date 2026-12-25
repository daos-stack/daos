/**
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
/**
 * When the aggregation of a target may run, in a pool whose reintegration is incremental.
 *
 * A target which is reintegrated with its data kept may miss a write which the other shards
 * have. Its own aggregation, VOS or EC, can then lift an older value over the write it
 * misses: merging what the target has is not the same as taking the highest of a source
 * which is complete. So, in such a pool, the aggregation of a target runs only while the
 * target is UPIN in the pool map of its engine; not while it is DOWN, DOWNOUT, UP or DRAIN,
 * and not while the pool map of the engine may still be the one of before the target was
 * excluded: a preparation closed its gate at a pool map version which the engine may not
 * have yet, and the gate opens when the target is UPIN in a newer one.
 *
 * What the engine has of the pool is not what the pool service has, so the answer does not
 * rest on it alone:
 *
 * - The reintegration mode comes with the properties of the pool, which reach an engine
 *   later than a change of them, and are not known at all for some time after the pool was
 *   started. A preparation carries the mode the pool service leader granted: a gate which
 *   was closed for an incremental reintegration keeps the aggregation out whatever the
 *   mode of the engine says. While the mode is not known at all, nothing is aggregated, in
 *   any mode; the engine asks for the properties.
 * - A pool child which was stopped and started again, e.g. for a device which was replaced,
 *   is started with the pool map the engine had: the target may be UPIN in it although it
 *   was excluded since. In a pool whose reintegration is incremental nothing is aggregated
 *   on it before the engine got the pool map from the pool service again, after the start.
 *
 * In a pool of another reintegration mode nothing else is changed.
 *
 * Nothing in here depends on the engine.
 */
#ifndef __DAOS_SRV_POOL_AGG_RULE_H__
#define __DAOS_SRV_POOL_AGG_RULE_H__

#include <daos/pool_map.h>
#include <daos_prop.h>

/**
 * Whether a pool is enabled for the incremental reintegration, as an engine knows it: the
 * pool service leader sends what it read of the pool with the properties of the pool. Not
 * known is a value of its own, and it is 0: an engine which was not told, a pool which was
 * started again, an entry of a leader which does not know the field. It is never taken for
 * "not enabled".
 */
enum ds_pool_enabled {
	DS_POOL_ENABLED_UNKNOWN = 0,
	DS_POOL_ENABLED_NO      = 1,
	DS_POOL_ENABLED_YES     = 2,
};

/**
 * What an engine keeps of \a cur when it is told \a got. A pool which is enabled stays so:
 * nothing disables a pool, so "not enabled" after "enabled" is of an older entry. Not known
 * tells nothing.
 */
static inline uint32_t
ds_pool_enabled_merge(uint32_t cur, uint32_t got)
{
	if (got == DS_POOL_ENABLED_YES || cur == DS_POOL_ENABLED_YES)
		return DS_POOL_ENABLED_YES;
	if (got == DS_POOL_ENABLED_NO)
		return DS_POOL_ENABLED_NO;
	return cur;
}

/**
 * Whether properties of generation \a term / \a seq are older than those of generation
 * \a cur_term / \a cur_seq which an engine has, and are not to be applied. A generation is
 * the term of the pool service leader which sent the properties and a number of that leader.
 * The same generation is not older: it is the same content. An engine which has none yet
 * (\a cur_term 0: the pool was just started on it) takes what comes. Once it has one, an
 * entry without a generation (\a term 0) is older: it changes nothing.
 */
static inline bool
ds_pool_prop_gen_old(uint64_t cur_term, uint32_t cur_seq, uint64_t term, uint32_t seq)
{
	if (cur_term == 0)
		return false;
	return term < cur_term || (term == cur_term && seq < cur_seq);
}

/**
 * Whether the rules of a pool whose reintegration is incremental apply on an engine, on a
 * source of a rebuild as on a target of it: the pool is enabled and its mode is incremental.
 * What the answer is made of is kept apart: whether the properties reached the engine,
 * whether the pool is enabled (not known, no, yes), and the mode. Not known is not "no":
 * who asks takes the strict side.
 */
enum ds_pool_incr {
	DS_POOL_INCR_UNKNOWN = 0,
	DS_POOL_INCR_NO      = 1,
	DS_POOL_INCR_YES     = 2,
};

static inline enum ds_pool_incr
ds_pool_incr_rule(bool prop_known, uint32_t enabled, uint32_t mode)
{
	if (!prop_known || enabled == DS_POOL_ENABLED_UNKNOWN)
		return DS_POOL_INCR_UNKNOWN;
	if (enabled == DS_POOL_ENABLED_YES && mode == DAOS_REINT_MODE_INCREMENTAL)
		return DS_POOL_INCR_YES;
	return DS_POOL_INCR_NO;
}

/** What an engine knows when a target asks whether it may aggregate. */
struct ds_pool_agg_view {
	/**
	 * the properties of the pool, with whether the pool is enabled, reached the engine
	 * since the pool was started: ds_pool_incr_rule() is not DS_POOL_INCR_UNKNOWN
	 */
	bool     av_mode_known;
	/**
	 * DAOS_REINT_MODE_INCREMENTAL if the rules of the incremental reintegration apply,
	 * DS_POOL_INCR_YES now or at any time since the pool child was started; another
	 * DAOS_REINT_MODE_* otherwise
	 */
	uint32_t av_mode;
	/** the pool map was got from the pool service since the pool child was started */
	bool     av_open_confirmed;
	/** the pool map of the engine has the target */
	bool     av_found;
	/** its PO_COMP_ST_* there */
	uint32_t av_status;
	/** a preparation closed the gate of the target */
	bool     av_gate_closed;
	/** and the mode the pool service leader granted to it was incremental */
	bool     av_gate_incr;
	/** the target is UPIN in a pool map newer than the one the gate was closed at */
	bool     av_upin_after;
};

static inline bool
ds_pool_agg_rule(const struct ds_pool_agg_view *v)
{
	bool incr;

	incr = (v->av_mode_known && v->av_mode == DAOS_REINT_MODE_INCREMENTAL) ||
	       (v->av_gate_closed && v->av_gate_incr);
	if (!incr)
		return v->av_mode_known;
	if (!v->av_open_confirmed)
		return false;
	if (!v->av_found || v->av_status != PO_COMP_ST_UPIN)
		return false;
	return !v->av_gate_closed || v->av_upin_after;
}

#endif /* __DAOS_SRV_POOL_AGG_RULE_H__ */
