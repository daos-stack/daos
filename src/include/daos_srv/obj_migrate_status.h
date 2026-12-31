/**
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
/**
 * Decisions of the object migration which read nothing but their arguments, kept here to be
 * unit tested (src/object/tests/migrate_status_tests.c).
 */
#ifndef __DAOS_SRV_OBJ_MIGRATE_STATUS_H__
#define __DAOS_SRV_OBJ_MIGRATE_STATUS_H__

#include <daos_types.h>

/** How the data of a work is written to the target, see obj_migrate_wr_route(). */
enum obj_migrate_wr {
	/** single values: one fetch; one update, or one for each value */
	OBJ_MIGRATE_WR_SINGLE,
	/** the parity shard of the dkey: the parity is encoded, or copied */
	OBJ_MIGRATE_WR_PARITY,
	/** a small work: one fetch into a buffer, one update at one epoch */
	OBJ_MIGRATE_WR_INLINE,
	/** extent by extent, each at its own epoch */
	OBJ_MIGRATE_WR_BULK,
};

/** A work with less data than this is small. */
#define OBJ_MIGRATE_INLINE_MAX 2048

/**
 * Whether the records of the work of an EC object have more than one epoch: \a min and
 * \a max are the lowest and the highest one. Epochs which were not set are not epochs.
 */
static inline bool
obj_migrate_eph_mixed(bool ec, daos_epoch_t min, daos_epoch_t max)
{
	return ec && min != 0 && min != DAOS_EPOCH_MAX && max != 0 && max != DAOS_EPOCH_MAX &&
	       min != max;
}

/**
 * Whether \a eph can be the epoch a record of a work is written at: it was set, and is not
 * above \a bound, the upper bound of the range the work was enumerated in.
 */
static inline bool
obj_migrate_eph_valid(daos_epoch_t eph, daos_epoch_t bound)
{
	return eph != 0 && eph != DAOS_EPOCH_MAX && eph <= bound;
}

/**
 * The way the data of a work is written.
 *
 * \param[in] single      the work is of single values
 * \param[in] ec          the object is erasure coded
 * \param[in] parity_tgt  the target has the parity shard of the dkey
 * \param[in] data_size   the bytes of the work, (uint64_t)-1 if they are not known
 * \param[in] min, max    the lowest and the highest epoch of its records
 * \param[in] from_parity the IODs of the work which are rebuilt from the parity
 *
 * The small extents of a data shard of an EC object are not written by one update at one
 * epoch when they have more than one epoch, or when some of them are rebuilt from the parity
 * (the one update does not look at those): they go extent by extent, whatever their size.
 * An object which is not erasure coded goes by its size alone, as ever.
 */
static inline enum obj_migrate_wr
obj_migrate_wr_route(bool single, bool ec, bool parity_tgt, uint64_t data_size, daos_epoch_t min,
		     daos_epoch_t max, uint32_t from_parity)
{
	if (single)
		return OBJ_MIGRATE_WR_SINGLE;
	if (ec && parity_tgt)
		return OBJ_MIGRATE_WR_PARITY;
	if ((data_size < OBJ_MIGRATE_INLINE_MAX || data_size == (uint64_t)-1) &&
	    !(ec && (obj_migrate_eph_mixed(ec, min, max) || from_parity > 0)))
		return OBJ_MIGRATE_WR_INLINE;
	return OBJ_MIGRATE_WR_BULK;
}

#endif /* __DAOS_SRV_OBJ_MIGRATE_STATUS_H__ */
