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

/** The highest value of the counter of the strict executions of a pool: it stays there. */
#define REBUILD_STRICT_GEN_MAX 0xffffe

/**
 * The generation of the next strict execution of a pool, see REBUILD_SCAN_STRICT: the low
 * 20 bits count the strict executions of the pool object, in a counter of their own which
 * is raised once for each and stays at its highest value, so that none is used twice and
 * the value which means "any" elsewhere is never reached; the 12 bits above are of the
 * leader term. An execution which is not strict does not take from it.
 *
 * \return	0, or -DER_OVERFLOW when none is left, from then on.
 */
static inline int
rebuild_strict_gen_next(uint32_t *counter, uint64_t term, uint32_t *gen)
{
	if (*counter >= REBUILD_STRICT_GEN_MAX)
		return -DER_OVERFLOW;
	*gen = ((uint32_t)(term & 0xfff) << 20) | ++(*counter);
	return 0;
}

/** What rebuild_exec_match() answers for one tracker. */
enum rebuild_exec_match {
	/** not the execution of the request: look at the next tracker */
	REBUILD_EXEC_NEXT,
	/** an execution which is not strict, of the version: the request is let in as before */
	REBUILD_EXEC_RELAXED,
	/** the execution of the request: it is let in, with a reference of the tracker */
	REBUILD_EXEC_ADMIT,
	/**
	 * the execution of the request, which is not prepared to the end yet, or which its
	 * leader did not confirm yet: try again
	 */
	REBUILD_EXEC_RETRY,
};

/**
 * Whether a migration request of generation \a gen and leader term \a term (0: without) is
 * of the execution of a tracker of its pool and version, which is \a strict or not, was
 * prepared to the end (\a ready), is known to be run by its leader (\a confirmed), and has
 * \a rpt_gen and \a rpt_term.
 *
 * A request with a term is of a strict execution and of that very one, or of none: it is
 * never let in for a tracker which is not strict. One without a term is never of a strict
 * one.
 */
static inline enum rebuild_exec_match
rebuild_exec_match(bool strict, bool ready, bool confirmed, uint32_t rpt_gen, uint64_t rpt_term,
		   uint32_t gen, uint64_t term)
{
	if (!strict)
		return term == 0 ? REBUILD_EXEC_RELAXED : REBUILD_EXEC_NEXT;
	if (term == 0 || rpt_gen != gen || rpt_term != term)
		return REBUILD_EXEC_NEXT;
	return ready && confirmed ? REBUILD_EXEC_ADMIT : REBUILD_EXEC_RETRY;
}

/** What the leader of a strict execution lets a rank do, see rebuild_admit(). */
enum rebuild_gate {
	/** the scan is not sent to the end: an application is to be made again */
	REBUILD_GATE_PENDING,
	/** the scan was sent without an error and nothing ended the execution */
	REBUILD_GATE_OPEN,
	/** the execution failed, was stopped, is reverted or is being completed: for ever */
	REBUILD_GATE_CLOSED,
};

/** What rebuild_admit() answers for a report or an application of a rank. */
enum rebuild_admit {
	/** neither side is strict: the report is handled as it always was */
	REBUILD_ADMIT_PASS,
	/** an application which is granted, for the first time or again: answered 0 */
	REBUILD_ADMIT_GRANT,
	/** a report of the instance which was granted: it is counted */
	REBUILD_ADMIT_REPORT,
	/** an application which comes too early: -DER_AGAIN, nothing is changed */
	REBUILD_ADMIT_AGAIN,
	/** not of this execution, or not to be granted: -DER_STALE, nothing is changed */
	REBUILD_ADMIT_STALE,
	/** -DER_STALE, and the execution cannot go on: it fails */
	REBUILD_ADMIT_FAIL,
};

/** What rebuild_admit() decides on. */
struct rebuild_admit_in {
	/** the tracker of the leader is strict; the report says that it is of a strict one */
	bool              ai_rgt_strict;
	bool              ai_msg_strict;
	/** the report is an application: the rank asks whether it may run the execution */
	bool              ai_apply;
	/** the execution only sends the notice to stop */
	bool              ai_stop_only;
	/** the rank has an entry; the scan of this execution was sent to it */
	bool              ai_has_entry;
	bool              ai_scan_sent;
	/** the leader took the rank as done with its pull */
	bool              ai_rank_final;
	/** all ranks are done with their scan */
	bool              ai_global_scan_done;
	enum rebuild_gate ai_gate;
	/** operation of the tracker and of the report */
	uint32_t          ai_rgt_op;
	uint32_t          ai_msg_op;
	/** instance of the tracker of the rank; the one which was granted, 0 if none was */
	uint64_t          ai_instance;
	uint64_t          ai_granted;
	/** the error which the report carries */
	int               ai_status;
};

/**
 * Whether a report or an application of a rank is of the execution of the leader's tracker,
 * which was found by its pool, version, generation and term.
 *
 * The strictness of both sides is looked at first. A rank is granted an execution once, to
 * one instance of its tracker, while the gate is open and only if the scan was sent to it. An
 * application neither counts as a report nor changes what the leader knows of a rank which
 * is done, and one which is refused for what it is never fails the execution. An error which
 * a rightful application carries fails it, before "again" is answered. Another instance
 * which comes for a rank which was granted and is not done cannot take the work over: the
 * execution fails. A report is counted only if it is of the instance which was granted; no
 * instance is 0, so that "none granted" never equals "none sent".
 */
static inline enum rebuild_admit
rebuild_admit(const struct rebuild_admit_in *in)
{
	if (!in->ai_rgt_strict && !in->ai_msg_strict)
		return in->ai_apply ? REBUILD_ADMIT_STALE : REBUILD_ADMIT_PASS;
	if (in->ai_rgt_strict != in->ai_msg_strict)
		return REBUILD_ADMIT_STALE;
	if (in->ai_instance == 0 || in->ai_rgt_op != in->ai_msg_op || !in->ai_has_entry)
		return REBUILD_ADMIT_STALE;
	if (!in->ai_apply) {
		if (in->ai_granted == 0 || in->ai_granted != in->ai_instance)
			return REBUILD_ADMIT_STALE;
		return REBUILD_ADMIT_REPORT;
	}
	if (!in->ai_scan_sent || in->ai_stop_only)
		return REBUILD_ADMIT_STALE;
	if (in->ai_gate == REBUILD_GATE_CLOSED || in->ai_rank_final)
		return REBUILD_ADMIT_STALE;
	if (in->ai_status != 0)
		return REBUILD_ADMIT_FAIL;
	if (in->ai_gate == REBUILD_GATE_PENDING)
		return REBUILD_ADMIT_AGAIN;
	if (in->ai_granted != 0)
		return in->ai_granted == in->ai_instance ? REBUILD_ADMIT_GRANT : REBUILD_ADMIT_FAIL;
	/* Nobody is let in any more once all scans are done. */
	if (in->ai_global_scan_done)
		return REBUILD_ADMIT_STALE;
	return REBUILD_ADMIT_GRANT;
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

/** Whether \a task was queued in the schedule generation \a gen of its pool. */
static inline bool
rebuild_queue_gen_current(const struct rebuild_task *task, uint64_t gen)
{
	return task->dst_sched_gen == gen;
}

/**
 * Whether a target of the pool map is reintegrated by the rebuild of pool map version
 * \a rebuild_ver: it is UP (\a up), its event is not later than the version (\a in_ver is its
 * co_in_ver: a target which became UP after that belongs to a later rebuild), and it is not
 * a new target of an extension. The rebuild completes every such target of the pool map,
 * whether it is in the list of its task or not.
 *
 * A target which is UP came from one of three states, which the relation of its co_fseq
 * (\a fseq) and its co_ver (\a ver) tells, see ds_pool_map_tgts_update(): fseq < ver, it is
 * new, of an extension (fseq is the 1 it was created with, ver the version of the
 * extension); fseq == ver, it was created DOWNOUT and joins for the first time; fseq > ver,
 * it was excluded or drained since. Only the first one never was in the pool.
 */
static inline bool
rebuild_tgt_reint(bool up, uint32_t in_ver, uint32_t fseq, uint32_t ver, uint32_t rebuild_ver)
{
	return up && in_ver <= rebuild_ver && fseq >= ver;
}

/** What becomes of an entry which is to be queued after a task, see rebuild_queue_sched_from(). */
enum rebuild_sched_from {
	/* queued in the schedule generation of now */
	RB_SCHED_CURRENT,
	/* queued, and it stays of the generation of the task it is the retry of */
	RB_SCHED_RETRY,
	/* not queued */
	RB_SCHED_STALE,
};

/**
 * An entry of operation \a op and pool map version \a map_ver is to be queued after the task
 * \a from ran (NULL if it comes from nowhere), in the schedule generation \a gen.
 *
 * A task of a generation before is of a queue which the pool service leader of now did not
 * make: what it leads to is not queued, the leader made the rebuilds again from the pool map
 * and the upgrade again from the upgrade status of the pool when it stepped up. But a cleanup
 * of a generation before stays in the queue and is run by this leader, see
 * rebuild_queue_drop_old(), and nothing makes it again: when it is to be tried again (the
 * same operation of the same version) it is queued, and its retry stays of the generation of
 * the task, so that what a failure cleanup would start afterwards, the rebuild it was the
 * cleanup of, is still not queued. A rebuild or an upgrade of a generation before which was
 * running when the leader stepped up leads to nothing: the leader has its own.
 */
static inline enum rebuild_sched_from
rebuild_queue_sched_from(const struct rebuild_task *from, uint64_t gen, daos_rebuild_opc_t op,
			 uint32_t map_ver)
{
	if (from == NULL || rebuild_queue_gen_current(from, gen))
		return RB_SCHED_CURRENT;
	if (rebuild_op_is_reclaim(from->dst_rebuild_op) && op == from->dst_rebuild_op &&
	    map_ver == from->dst_map_ver)
		return RB_SCHED_RETRY;
	return RB_SCHED_STALE;
}

/**
 * rebuild_queue_merge_target() in the schedule generation \a gen: a request is not merged
 * into an entry which was queued in a generation before, it gets a task of its own.
 */
static inline struct rebuild_task *
rebuild_queue_merge_target_gen(struct rebuild_task *prev, struct rebuild_task *next,
			       daos_rebuild_opc_t op, uint64_t gen)
{
	struct rebuild_task *task = rebuild_queue_merge_target(prev, next, op);

	return task != NULL && rebuild_queue_gen_current(task, gen) ? task : NULL;
}

/**
 * Take from \a queue, and put on \a dropped, the entries of pool \a pool_uuid which were
 * queued before the schedule generation \a gen and which the leader of the generation makes
 * again: the rebuilds, parked or not, which it makes from the pool map, and an upgrade, which
 * it makes from the upgrade status of the pool, so that one upgrade of a layout version is
 * run, by one leader term. A cleanup of a generation before, an entry of the generation, and
 * what is of another pool stay.
 *
 * \return	the number of entries taken.
 */
static inline int
rebuild_queue_drop_old(d_list_t *queue, const uuid_t pool_uuid, uint64_t gen, d_list_t *dropped)
{
	struct rebuild_task *task;
	struct rebuild_task *tmp;
	int                  nr = 0;

	d_list_for_each_entry_safe(task, tmp, queue, dst_list) {
		if (uuid_compare(task->dst_pool_uuid, pool_uuid) != 0 ||
		    rebuild_queue_gen_current(task, gen) ||
		    (task->dst_rebuild_op != RB_OP_REBUILD &&
		     task->dst_rebuild_op != RB_OP_UPGRADE))
			continue;
		d_list_move_tail(&task->dst_list, dropped);
		nr++;
	}
	return nr;
}

/**
 * Whether \a task is an upgrade which is not to be sent in the schedule generation \a gen:
 * it left the queue to run in a generation before, so the leader of now did not drop it,
 * and made its own if the upgrade status of the pool asks for one. It
 * ends without sending anything and without storing an upgrade status. Not for a cleanup,
 * which is run whatever its generation, nor for a rebuild.
 */
static inline bool
rebuild_queue_upgrade_stale(const struct rebuild_task *task, uint64_t gen)
{
	return task->dst_rebuild_op == RB_OP_UPGRADE && !rebuild_queue_gen_current(task, gen);
}

/**
 * The state which is reported for a rebuild or an upgrade which is done without an error,
 * after its cleanup was to be queued: "done, its cleanup follows" (DRS_IN_PROGRESS) if the
 * cleanup is \a queued, and also if it is not because of an error (\a rc), since what the
 * task left is not cleaned up and nothing says so otherwise; "completed" if there is nothing
 * to queue, see rebuild_queue_sched_from(): nothing would ever end the other state.
 */
static inline int
rebuild_done_state(bool queued, int rc)
{
	return queued || rc != 0 ? DRS_IN_PROGRESS : DRS_COMPLETED;
}

/**
 * Whether an alive event of a rank, with incarnation \a event_inc, tells of an engine which
 * started after the scan of an execution was sent to the rank, when it had incarnation
 * \a sent_inc. An engine which joins is announced some seconds later, and its
 * reintegration may have been asked for and its scan sent meanwhile: that event is of the
 * engine which got the scan. An incarnation which is not known (0) is taken as a later one.
 */
static inline bool
rebuild_alive_is_new(uint64_t sent_inc, uint64_t event_inc)
{
	return sent_inc == 0 || event_inc == 0 || event_inc > sent_inc;
}

/** Whether a rebuild of target \a tgt_id of pool \a pool_uuid is in \a queue. */
static inline bool
rebuild_queue_has_tgt(d_list_t *queue, const uuid_t pool_uuid, uint32_t tgt_id)
{
	struct rebuild_task *task;
	int                  i;

	d_list_for_each_entry(task, queue, dst_list) {
		if (uuid_compare(task->dst_pool_uuid, pool_uuid) != 0 ||
		    task->dst_rebuild_op != RB_OP_REBUILD)
			continue;
		for (i = 0; i < task->dst_tgts.pti_number; i++)
			if (task->dst_tgts.pti_ids[i].pti_id == tgt_id)
				return true;
	}
	return false;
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

/**
 * Whether the status \a rs is completed when the cleanup of the rebuild of pool map version
 * \a parent_ver is not going to run: only the status of that rebuild, done without an error
 * and waiting for its cleanup. The status of another rebuild, or an error, is left alone.
 */
static inline bool
rebuild_status_waits_cleanup(const struct daos_rebuild_status *rs, uint32_t parent_ver)
{
	return rs->rs_version == parent_ver && rs->rs_state == DRS_IN_PROGRESS && rs->rs_errno == 0;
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
 * is taken from the replies to its scan, and is 0 until a rank replied to it with success.
 *
 * - A cleanup is retried with its own reclaim epoch. Its rebuild epoch is only the time at
 *   which its scan was sent: with it, a FAIL_RECLAIM which is retried would discard more than
 *   the failed rebuild wrote, and it is 0 when the scan was not sent.
 * - What a rebuild wrote is not newer than its rebuild epoch: the FAIL_RECLAIM discards up to
 *   it. Without a rebuild epoch nothing was pulled, there is nothing to discard, and the retry
 *   keeps the reclaim epoch of the task.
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

/**
 * Whether a stop of the administrator is remembered for the running task, which changes how
 * the task is cleaned up and retried: only a stop which was accepted (\a rc is 0), and not
 * once the targets of the task are being completed (\a finishing) or reverted, or its
 * reintegration is being given up (\a reverting). A stop which was remembered before stays.
 *
 * \param[in]	rc		what the administrator is told
 * \param[in]	aborted		the task is aborted, by this stop or by a failure before it
 * \param[in]	cleanup		the task is a FAIL_RECLAIM, the stop of which is deferred
 */
static inline bool
rebuild_stop_latched(int rc, bool finishing, bool reverting, bool aborted, bool cleanup)
{
	if (rc != 0 || finishing || reverting)
		return false;
	return aborted || cleanup;
}

#endif /* __REBUILD_QUEUE_H__ */
