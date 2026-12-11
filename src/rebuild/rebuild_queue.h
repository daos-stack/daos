/**
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
/**
 * rebuild: order of the queued rebuild tasks
 *
 * The decisions on where a task goes into the queue and which queued task a new rebuild request
 * is merged into, kept apart from the scheduler so that they can be unit tested.
 */

#ifndef __REBUILD_QUEUE_H__
#define __REBUILD_QUEUE_H__

#include "rpc.h"
#include "rebuild_internal.h"

/** A task which is not scheduled, but kept in the queue to be merged with a later request. */
#define REBUILD_SCHED_PARKED ((uint64_t)-1)

static inline bool
rebuild_op_is_reclaim(daos_rebuild_opc_t op)
{
	return op == RB_OP_RECLAIM || op == RB_OP_FAIL_RECLAIM;
}

/**
 * Find where a new task of \a pool_uuid with the pool map version \a map_ver goes.
 *
 * The tasks of a pool are kept together and are ordered by their pool map version, so that the
 * rebuild task with the smaller version runs first; a reclaim task goes in front of the tasks
 * of its version, any other task behind them.
 *
 * \param[in]	queue		the queue
 * \param[in]	pool_uuid	pool of the new task
 * \param[in]	map_ver		pool map version of the new task
 * \param[in]	op		operation of the new task
 * \param[out]	prevp		the task of the pool in front of the new one, or NULL
 * \param[out]	nextp		the task of the pool behind the new one, or NULL
 *
 * \return	the link to add the new task in front of, with d_list_add_tail().
 */
static inline d_list_t *
rebuild_queue_pos(d_list_t *queue, const uuid_t pool_uuid, uint32_t map_ver, daos_rebuild_opc_t op,
		  struct rebuild_task **prevp, struct rebuild_task **nextp)
{
	struct rebuild_task *task;
	struct rebuild_task *prev = NULL;
	struct rebuild_task *next = NULL;
	d_list_t            *pos  = queue;

	d_list_for_each_entry(task, queue, dst_list) {
		if (uuid_compare(task->dst_pool_uuid, pool_uuid) != 0) {
			if (prev == NULL)
				continue;
			/* behind the last task of the pool, not at the end of the queue */
			pos = &task->dst_list;
			break;
		}

		if (map_ver > task->dst_map_ver ||
		    (map_ver == task->dst_map_ver && !rebuild_op_is_reclaim(op))) {
			prev = task;
			continue;
		}

		next = task;
		pos  = &task->dst_list;
		break;
	}

	if (prevp != NULL)
		*prevp = prev;
	if (nextp != NULL)
		*nextp = next;

	return pos;
}

/**
 * Choose the queued task a new rebuild request is merged into, from the neighbors of the
 * position it would be queued at, see rebuild_queue_pos().
 *
 * Only tasks of the same operation are merged, and only neighbors, so that the request does
 * not pass a task of another operation. The task in front takes the request whether it is
 * parked or not. The task behind takes it as well, and keeps its own time, unless that task
 * is parked and the request is not: the request then gets a task of its own and runs, in
 * front of the parked one. A parked request never gets a task of its own in front of a task
 * to be run of the same operation, for the scheduler does not look behind a parked task of
 * a pool, and that task would not be run.
 *
 * \return	the task to merge into, or NULL if the request needs a task of its own.
 */
static inline struct rebuild_task *
rebuild_queue_merge_target(struct rebuild_task *prev, struct rebuild_task *next,
			   daos_rebuild_opc_t op, uint64_t delay_sec)
{
	if (prev != NULL && prev->dst_rebuild_op == op)
		return prev;

	if (next != NULL && next->dst_rebuild_op == op &&
	    (delay_sec == REBUILD_SCHED_PARKED || next->dst_schedule_time != REBUILD_SCHED_PARKED))
		return next;

	return NULL;
}

/**
 * The schedule time of \a task after a request with \a delay_sec was merged into it at \a now.
 *
 * A request which is not parked schedules the task in front of it by its own delay, also if
 * that one was due later or was parked, and can only push back the task behind it. A parked
 * request does not change the time.
 */
static inline uint64_t
rebuild_queue_merge_time(struct rebuild_task *task, bool in_front, uint64_t now, uint64_t delay_sec)
{
	uint64_t sched;

	if (delay_sec == REBUILD_SCHED_PARKED)
		return task->dst_schedule_time;

	sched = now + delay_sec;
	if (in_front || task->dst_schedule_time == REBUILD_SCHED_PARKED)
		return sched;

	return max(task->dst_schedule_time, sched);
}

#endif /* __REBUILD_QUEUE_H__ */
