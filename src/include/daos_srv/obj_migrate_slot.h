/**
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
/**
 * The slot of an object in a migration: one object, of one container, is dispatched once to
 * one target by one rebuild task.
 *
 * The receiving target keeps a slot for the object from the moment its report is queued
 * until the task is over, with no gap in which a report which is sent again finds nothing;
 * the sending side decides whether a second report of the same object asks for the same
 * work as the first one. The decisions are kept here to be unit tested: they have no side
 * effect and read nothing but their arguments.
 */

#ifndef __DAOS_SRV_OBJ_MIGRATE_SLOT_H__
#define __DAOS_SRV_OBJ_MIGRATE_SLOT_H__

#include <stdbool.h>
#include <uuid/uuid.h>
#include <daos_types.h>
#include <daos/common.h>
#include <daos/object.h>

/** Where an object is on the target which receives it. */
enum obj_migrate_slot_state {
	/** reported, waiting in the tree of the objects to migrate */
	OMS_QUEUED = 0,
	/** taken from that tree; its migration is being started, which may yield */
	OMS_DISPATCHING,
	/** its migration was started: a ULT is responsible for it */
	OMS_ACCEPTED,
	/** its migration could not be started: the task failed, nobody is responsible */
	OMS_FAILED,
};

/** Whether a slot may go from \a from to \a to. Nothing leaves OMS_ACCEPTED or OMS_FAILED. */
static inline bool
obj_migrate_slot_next(enum obj_migrate_slot_state from, enum obj_migrate_slot_state to)
{
	switch (from) {
	case OMS_QUEUED:
		return to == OMS_DISPATCHING;
	case OMS_DISPATCHING:
		return to == OMS_ACCEPTED || to == OMS_FAILED;
	default:
		return false;
	}
}

/** What a scan reports of an object for one target. */
struct obj_migrate_report {
	/** 0 for an object which is covered by a punch, else it is visible */
	daos_epoch_t omr_eph;
	/** the epoch of that punch; 0 if the object is visible or the punch is not known */
	daos_epoch_t omr_punched_eph;
	uint32_t     omr_shard;
};

/** How a later report of the same object relates to the first one. */
enum obj_migrate_equiv {
	/** it asks for the same work */
	OME_SAME,
	/** it asks for work of another meaning: it cannot be merged with the first by the ID */
	OME_CONFLICT,
};

/**
 * A visible object is migrated as it is at the epoch of the rebuild, whatever epoch the scan
 * saw it at. A covered one gets its snapshots and the punch at the reported epoch. So two
 * reports ask for the same work if they are for the same shard, agree on whether the object
 * is visible, and, if it is not, on the epoch of the punch.
 */
static inline enum obj_migrate_equiv
obj_migrate_report_equiv(const struct obj_migrate_report *first,
			 const struct obj_migrate_report *later)
{
	if (first->omr_shard != later->omr_shard)
		return OME_CONFLICT;
	if ((first->omr_eph == 0) != (later->omr_eph == 0))
		return OME_CONFLICT;
	if (first->omr_eph == 0 && first->omr_punched_eph != later->omr_punched_eph)
		return OME_CONFLICT;
	return OME_SAME;
}

/** What the receiving target does with a report which arrives. */
enum obj_migrate_arrive {
	/** no slot: queue it */
	OMA_QUEUE,
	/** a slot of the same work: nothing to do, whoever holds the slot is responsible */
	OMA_DUP,
	/** a slot of work of another meaning: not merged, counted as a conflict */
	OMA_DUP_CONFLICT,
	/** the slot failed: the task failed with it, the report is not queued again */
	OMA_FAILED,
};

static inline enum obj_migrate_arrive
obj_migrate_arrive(bool has_slot, enum obj_migrate_slot_state state,
		   const struct obj_migrate_report *first, const struct obj_migrate_report *later)
{
	if (!has_slot)
		return OMA_QUEUE;
	if (state == OMS_FAILED)
		return OMA_FAILED;
	return obj_migrate_report_equiv(first, later) == OME_SAME ? OMA_DUP : OMA_DUP_CONFLICT;
}

/*
 * On the trees, see src/object/srv_obj_tree.c. The value of an object in the two trees of
 * the target which receives it: what was reported, and where the object is.
 */
struct migrate_obj_val {
	daos_epoch_t epoch;
	daos_epoch_t punched_epoch;
	uint32_t     shard;
	uint32_t     tgt_idx;
	/** enum obj_migrate_slot_state */
	uint32_t     state;
};

static inline struct obj_migrate_report
migrate_obj_val2report(const struct migrate_obj_val *val)
{
	struct obj_migrate_report report = {
	    .omr_eph = val->epoch, .omr_punched_eph = val->punched_epoch, .omr_shard = val->shard};

	return report;
}

int
obj_tree_lookup(daos_handle_t toh, uuid_t co_uuid, daos_unit_oid_t oid, d_iov_t *val_iov);

/**
 * The scan: \a report of \a oid for target \a tgt_id goes into the tree of the objects to
 * send, whose values are struct obj_migrate_report.
 *
 * \param[out]	first		if -DER_EXIST: the report which is there, and stays
 * \param[out]	conflict	if -DER_EXIST: \a report does not ask for the same work
 *
 * \return	0 if inserted, -DER_EXIST if the object is there already (nothing is
 *		added), another error if the tree could not be read or written.
 */
int
obj_report_insert(daos_handle_t toh, uuid_t co_uuid, uint64_t tgt_id, daos_unit_oid_t oid,
		  const struct obj_migrate_report *report, struct obj_migrate_report *first,
		  bool *conflict);

/**
 * The target which receives: a report of \a oid arrives. It is queued only if the object is
 * neither in the queue \a queue_toh nor in the tree of the slots \a slot_toh.
 *
 * \param[out]	first	if -DER_EXIST: what is there
 * \param[out]	arrive	OMA_QUEUE if 0, else why it is not queued
 *
 * \return	0 if queued, -DER_EXIST if not, another error if a tree could not be read or
 *		written: nothing is known of the object then, and nothing is queued.
 */
int
obj_slot_arrive(daos_handle_t queue_toh, daos_handle_t slot_toh, uuid_t co_uuid,
		daos_unit_oid_t oid, const struct migrate_obj_val *val,
		struct migrate_obj_val *first, enum obj_migrate_arrive *arrive);

/** The slot of \a oid goes to \a state; -DER_NO_PERM if it cannot. */
int
obj_slot_set(daos_handle_t slot_toh, uuid_t co_uuid, daos_unit_oid_t oid,
	     enum obj_migrate_slot_state state);

/** Starts the migration of an object; it may yield. */
typedef int (*obj_slot_start_cb_t)(daos_unit_oid_t oid, const struct migrate_obj_val *val,
				   void *arg);

/**
 * The target which receives: take the object the iterator \a ih of the queue is at, and
 * start its migration with \a start. The object gets its slot before it leaves the queue;
 * the slot is OMS_ACCEPTED if \a start returns 0 and OMS_FAILED otherwise.
 *
 * \param[out]	started		\a start was called
 *
 * \return	0, or the error with which the task fails: of the slot, of the queue, or of
 *		\a start.
 */
int
obj_slot_dispatch(daos_handle_t ih, daos_handle_t slot_toh, uuid_t co_uuid, daos_unit_oid_t oid,
		  const struct migrate_obj_val *val, obj_slot_start_cb_t start, void *arg,
		  bool *started);

#endif /* __DAOS_SRV_OBJ_MIGRATE_SLOT_H__ */
