/**
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
/**
 * rebuild: order of the queued rebuild tasks
 *
 * Where a new task goes into the queue, and which queued task a rebuild request is merged
 * into. Kept apart from the scheduler to be unit tested.
 */

#ifndef __REBUILD_QUEUE_H__
#define __REBUILD_QUEUE_H__

#include "rpc.h"
#include "rebuild_internal.h"

/** Schedule time of a parked task: not run, kept in the queue to be merged with a request. */
#define REBUILD_SCHED_PARKED ((uint64_t)-1)

static inline bool
rebuild_op_is_reclaim(daos_rebuild_opc_t op)
{
	return op == RB_OP_RECLAIM || op == RB_OP_FAIL_RECLAIM;
}

/**
 * Find the queue position of a new task.
 *
 * The tasks of a pool are kept together, ordered by pool map version so that the lower version
 * runs first. A reclaim goes in front of the tasks of its version, any other task behind them.
 *
 * \param[in]	queue		rebuild queue
 * \param[in]	pool_uuid	pool of the new task
 * \param[in]	map_ver		pool map version of the new task
 * \param[in]	op		operation of the new task
 * \param[out]	prevp		task of the pool in front of the new one, or NULL
 * \param[out]	nextp		task of the pool behind the new one, or NULL
 *
 * \return	link to add the new task in front of, with d_list_add_tail().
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
			/* right behind the last task of the pool */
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
 * Choose the queued task a rebuild request is merged into: a neighbor of its queue position
 * (see rebuild_queue_pos()) with the same operation, the task in front first. Merging only
 * into a neighbor keeps the request from passing a task of another operation.
 *
 * Whether the task or the request is parked does not matter, see rebuild_queue_merge_time().
 * The scheduler does not look behind a parked task of a pool, so a parked task and a runnable
 * one of the same operation must not be left next to each other:
 * - A stopped rebuild comes back parked, to be merged with the requests of the next start.
 *   Those have the versions of its targets, lower than the version of the parked task if the
 *   targets were not excluded all at once. In a task of their own they would run in front of
 *   the parked task, and their reclaim, queued behind it, never would.
 * - A parked request in front of a runnable task would keep that task from running.
 *
 * \return	task to merge into, or NULL if the request needs a task of its own.
 */
static inline struct rebuild_task *
rebuild_queue_merge_target(struct rebuild_task *prev, struct rebuild_task *next,
			   daos_rebuild_opc_t op)
{
	if (prev != NULL && prev->dst_rebuild_op == op)
		return prev;

	if (next != NULL && next->dst_rebuild_op == op)
		return next;

	return NULL;
}

/**
 * Schedule time of \a task after a request with \a delay_sec is merged into it at \a now.
 *
 * - A parked request does not change the time.
 * - A runnable request reschedules a parked task, and the task in front of it (\a in_front),
 *   to now + delay. It can only push back the task behind it.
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

/** What is scheduled after a task which did not complete, see rebuild_after_failure(). */
enum rebuild_after_failure {
	/** The same cleanup again. */
	RB_AFTER_CLEANUP_RETRY,
	/** A FAIL_RECLAIM of what the task may have written, then the retry of the task if any. */
	RB_AFTER_FAIL_RECLAIM,
	/** No cleanup: the task wrote nothing. The retry of the task if any. */
	RB_AFTER_NO_CLEANUP,
};

/**
 * What follows a task which did not complete, and the reclaim epoch of what is scheduled.
 *
 * A task has two epochs. Its reclaim epoch is given to it when it is scheduled; for a cleanup
 * (RECLAIM, FAIL_RECLAIM) it is the upper bound of what the cleanup discards. Its rebuild epoch
 * is taken from the replies to its scan; while it is 0, this run of the task has no usable
 * cleanup bound of its own.
 *
 * - A cleanup is retried with its own reclaim epoch. Its rebuild epoch is only the time at
 *   which its scan was sent: with it, a FAIL_RECLAIM which is retried would discard more than
 *   the failed rebuild wrote, and it is 0 when the scan was not sent.
 * - What a rebuild wrote is not newer than its rebuild epoch: the FAIL_RECLAIM discards up to
 *   it. Without a rebuild epoch there is no usable cleanup bound of this task: no
 *   FAIL_RECLAIM is scheduled for it, and the retry keeps the reclaim epoch of the task.
 *
 * \param[in]	op		operation of the task
 * \param[in]	scan_sent	the scan of the task was sent
 * \param[in]	rebuild_eph	rebuild epoch of the task, 0 if it has none
 * \param[in]	reclaim_eph	reclaim epoch of the task
 * \param[out]	next_eph	reclaim epoch of the task to schedule
 */
static inline enum rebuild_after_failure
rebuild_after_failure(daos_rebuild_opc_t op, bool scan_sent, daos_epoch_t rebuild_eph,
		      daos_epoch_t reclaim_eph, daos_epoch_t *next_eph)
{
	if (rebuild_op_is_reclaim(op)) {
		*next_eph = reclaim_eph;
		return RB_AFTER_CLEANUP_RETRY;
	}

	if (scan_sent && rebuild_eph != 0) {
		*next_eph = rebuild_eph;
		return RB_AFTER_FAIL_RECLAIM;
	}

	*next_eph = reclaim_eph;
	return RB_AFTER_NO_CLEANUP;
}

#endif /* __REBUILD_QUEUE_H__ */
