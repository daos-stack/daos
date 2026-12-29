/**
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
/**
 * How EC aggregation of a container shard goes over the epoch ranges of a round, see
 * cont_ec_aggregate_cb(). It does not depend on the engine, so that unit tests can drive it.
 *
 * The EC aggregation epoch of the shard (sc_ec_agg_eph) says that everything at or below it was
 * processed. The epoch reported for the boundary is derived from it, and a rebuild or a degraded
 * fetch reads the data of the shard at that boundary, so the epoch must not pass a replica which
 * was not visited.
 */

#ifndef __SRV_EC_AGG_RANGE_H__
#define __SRV_EC_AGG_RANGE_H__

#include <daos_types.h>

enum ec_agg_range_act {
	/** Iterate the objects of the range. */
	EC_AGG_RANGE_SCAN,
	/** Nothing was written since the range was processed, it is done without iteration. */
	EC_AGG_RANGE_IDLE,
	/** Leave the range to a later round, the aggregation epoch is not changed. */
	EC_AGG_RANGE_SKIP,
};

/** Result of a range. Not zero: end the round without error, a forced scan is not done. */
enum ec_agg_range_res {
	/** The range is done. */
	EC_AGG_RANGE_DONE = 0,
	/** The scan does not count (pool map updated, no boundary yet), nothing is changed. */
	EC_AGG_RANGE_VOID = 1,
	/** Something is to be visited again at or below the aggregation epoch, it is reported. */
	EC_AGG_RANGE_HELD = 2,
};

/** One epoch range of a round, i.e. one call of cont_ec_aggregate_cb(). */
struct ec_agg_range {
	/** Upper bound of the range. */
	daos_epoch_t ar_hi;
	/** EC aggregation epoch when the range was started. */
	daos_epoch_t ar_agg_eph;
	/** Pool map version when the range was started. */
	uint32_t     ar_map_ver;
	/** Forced scan: what is below the aggregation epoch is verified again. */
	bool         ar_force;
	/** Nothing to do for an object which was last written at or below this epoch. */
	daos_epoch_t ar_filter_eph;
	/** The write timestamp cache of the keys can be relied on, see ec_agg_range_skip_key(). */
	bool         ar_key_filter;
};

/**
 * An object is left out if its last write is known, and is covered by what was processed.
 *
 * \param[in] last_write	Epoch of the last write of the object, zero or DAOS_EPOCH_MAX
 *				if it is not known.
 */
static inline bool
ec_agg_range_skip_obj(const struct ec_agg_range *ar, daos_epoch_t last_write)
{
	return last_write != 0 && last_write <= ar->ar_filter_eph;
}

/**
 * A key of an object which passed is left out by its last write in the write timestamp cache.
 *
 * The cache does not see a write without DTX (migration), so it is only relied on once what was
 * processed covers the last of those writes, see ar_key_filter.
 *
 * \param[in] last_write	What the cache has for the key, DAOS_EPOCH_MAX on a miss.
 */
static inline bool
ec_agg_range_skip_key(const struct ec_agg_range *ar, daos_epoch_t last_write)
{
	return ar->ar_key_filter && last_write != 0 && last_write <= ar->ar_filter_eph;
}

/**
 * Start a range.
 *
 * \param[in] epr		The range, the lower bound is inclusive.
 * \param[in] force_scan	Scan forced from the lower bound of the range, the aggregation
 *				epoch does not say what was processed for this scan.
 * \param[in] agg_eph		EC aggregation epoch of the shard.
 * \param[in] map_ver		Pool map version of the target.
 * \param[in] nontx_ts		Timestamp of the last update without DTX of the container shard,
 *				or of the creation of the container child if that is later. Zero
 *				if it is not known.
 * \param[in] update_ts	Timestamp of the last update of the container shard, kept in
 *				memory only: it starts as the time the container child was
 *				created. Zero if it is not known.
 */
static inline enum ec_agg_range_act
ec_agg_range_begin(struct ec_agg_range *ar, const daos_epoch_range_t *epr, bool force_scan,
		   daos_epoch_t agg_eph, uint32_t map_ver, daos_epoch_t nontx_ts,
		   daos_epoch_t update_ts)
{
	ar->ar_hi         = epr->epr_hi;
	ar->ar_agg_eph    = agg_eph;
	ar->ar_map_ver    = map_ver;
	ar->ar_force      = force_scan;
	ar->ar_filter_eph = 0;
	ar->ar_key_filter = false;

	/* Only a range which continues what was processed can move the aggregation epoch. The
	 * range before this one was not completed, or the epoch was reset: an incremental scan
	 * of a later round covers this range.
	 */
	if (epr->epr_lo > agg_eph && epr->epr_lo - agg_eph > 1)
		return EC_AGG_RANGE_SKIP;

	/* The lower bound is inclusive: what was written at it is not processed yet. */
	if (!force_scan)
		ar->ar_filter_eph = agg_eph;
	else if (epr->epr_lo > 0)
		ar->ar_filter_eph = epr->epr_lo - 1;

	/* Without the timestamp of the last update the range is never idle. */
	if (ar->ar_filter_eph != 0 && update_ts != 0 && ar->ar_filter_eph >= update_ts)
		return EC_AGG_RANGE_IDLE;

	ar->ar_key_filter = nontx_ts != 0 && ar->ar_filter_eph >= nontx_ts;

	return EC_AGG_RANGE_SCAN;
}

/** The boundary of the container is not known yet, nothing can be scanned. */
static inline int
ec_agg_range_no_boundary(bool force_scan)
{
	return force_scan ? EC_AGG_RANGE_VOID : EC_AGG_RANGE_DONE;
}

/**
 * Settle a range which was scanned without error, or was idle.
 *
 * \param[in] map_ver		Pool map version of the target.
 * \param[in] min_unagg		Lowest epoch which was visited and has to be visited again,
 *				DAOS_EPOCH_MAX if there is none.
 * \param[in,out] agg_eph	EC aggregation epoch of the shard.
 * \param[out] report		Epoch to be reported for the boundary, optional.
 *
 * \return			See enum ec_agg_range_res.
 */
static inline int
ec_agg_range_end(const struct ec_agg_range *ar, uint32_t map_ver, daos_epoch_t min_unagg,
		 daos_epoch_t *agg_eph, daos_epoch_t *report)
{
	daos_epoch_t done;
	daos_epoch_t held;

	/* A pool map update since ec_agg_range_begin() resets the aggregation epoch to the
	 * boundary, possibly to the same value: what was scanned with the old layout does not
	 * count. A scan which was retried after a yield is still one scan.
	 */
	if (*agg_eph != ar->ar_agg_eph || map_ver != ar->ar_map_ver)
		return EC_AGG_RANGE_VOID;

	/* what has to be visited again holds the epoch back */
	done = min_unagg - 1 < ar->ar_hi ? min_unagg - 1 : ar->ar_hi;
	if (done > *agg_eph)
		*agg_eph = done;
	if (report != NULL) {
		/* The boundary is the epoch which a recovery reads at, inclusive: below what has
		 * to be visited again, also when the aggregation epoch is not.
		 */
		held    = min_unagg - 1;
		*report = held < *agg_eph ? held : *agg_eph;
		/* A forced scan does not report over what it verified so far: a later range of it
		 * can still find something to be visited again below the aggregation epoch.
		 */
		if (ar->ar_force && *report > ar->ar_hi)
			*report = ar->ar_hi;
	}

	/* E.g. a scan forced from zero found a replica left for the leader. The epoch is not moved
	 * back; the round ends so that the next range does not report over the lower epoch.
	 */
	if (min_unagg <= ar->ar_agg_eph)
		return EC_AGG_RANGE_HELD;

	return EC_AGG_RANGE_DONE;
}

/**
 * Whether the answer \a rc of a peer parity target to an update or a removal of the EC
 * aggregation is a refusal: the peer did nothing of the request, and will not for the same
 * request sent again now. Its aggregation does not run (it is not UPIN, or is being prepared
 * for a reintegration), or the sender is excluded (-DER_OP_CANCELED); or the request is above
 * the global stable epoch of the container on the peer (-DER_AGAIN).
 */
static inline bool
ec_agg_peer_refused(int rc)
{
	return rc == -DER_OP_CANCELED || rc == -DER_AGAIN;
}

/**
 * Take the answer \a rc of one peer into what the sender knows of the peers of a stripe:
 * \a peer_updated is the number which did the request (the caller counted this one already
 * if \a rc is 0), \a peer_rc the error to report.
 *
 * A peer which refuses ends the stripe for this round, whatever the peers before it did:
 * nothing is completed locally, the round ends with the refusal and its epoch does not move.
 * Any other error is as it was: without DTX there is no rollback, so once one peer did the
 * request the others are still asked and the stripe counts as done.
 *
 * \return	true if no other peer is to be asked.
 */
static inline bool
ec_agg_peer_answer(int rc, int *peer_updated, int *peer_rc)
{
	if (*peer_rc == 0)
		*peer_rc = rc;
	if (ec_agg_peer_refused(rc)) {
		*peer_rc      = rc;
		*peer_updated = 0;
		return true;
	}
	return *peer_updated == 0 && *peer_rc != 0;
}

/** What the sender does with the stripe once its peers were asked; \a rc of the last step. */
static inline int
ec_agg_peers_result(int rc, int peer_updated, int peer_rc)
{
	if (peer_updated > 0)
		return 0;
	return peer_rc != 0 ? peer_rc : rc;
}

#endif /* __SRV_EC_AGG_RANGE_H__ */
