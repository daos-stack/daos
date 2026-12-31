/**
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
/**
 * Unit tests of the order of the queued rebuild tasks, see rebuild_queue.h
 */

#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <setjmp.h>
#include <cmocka.h>
#include <daos/tests_lib.h>
#include "../rebuild_queue.h"

#define PARKED REBUILD_SCHED_PARKED

static d_list_t queue;
static uuid_t   pool_a;
static uuid_t   pool_b;

static int
rq_setup(void **state)
{
	D_INIT_LIST_HEAD(&queue);
	uuid_generate(pool_a);
	uuid_generate(pool_b);
	return 0;
}

static int
rq_teardown(void **state)
{
	struct rebuild_task *task;
	struct rebuild_task *tmp;

	d_list_for_each_entry_safe(task, tmp, &queue, dst_list) {
		d_list_del(&task->dst_list);
		D_FREE(task);
	}
	return 0;
}

/* queue a task the way ds_rebuild_schedule() does, without merging */
static struct rebuild_task *
rq_add(uuid_t pool, uint32_t ver, daos_rebuild_opc_t op, uint64_t sched)
{
	struct rebuild_task *task;

	D_ALLOC_PTR(task);
	assert_non_null(task);
	uuid_copy(task->dst_pool_uuid, pool);
	task->dst_map_ver       = ver;
	task->dst_rebuild_op    = op;
	task->dst_schedule_time = sched;
	D_INIT_LIST_HEAD(&task->dst_list);
	d_list_add_tail(&task->dst_list, rebuild_queue_pos(&queue, pool, ver, op, NULL, NULL));

	return task;
}

/* the target of a rebuild request with @ver, if it was to be queued now */
static struct rebuild_task *
rq_target(uuid_t pool, uint32_t ver, bool *in_front)
{
	struct rebuild_task *prev;
	struct rebuild_task *next;
	struct rebuild_task *task;

	rebuild_queue_pos(&queue, pool, ver, RB_OP_REBUILD, &prev, &next);
	task = rebuild_queue_merge_target(prev, next, RB_OP_REBUILD);
	if (in_front != NULL)
		*in_front = (task != NULL && task == prev);

	return task;
}

/* the queue is made of the tasks given as (pool, version, operation), in this order */
static void
rq_expect(int nr, ...)
{
	struct rebuild_task *task;
	va_list              ap;
	int                  i = 0;

	va_start(ap, nr);
	d_list_for_each_entry(task, &queue, dst_list) {
		unsigned char *pool;
		uint32_t       ver;
		int            op;

		assert_true(i < nr);
		pool = va_arg(ap, unsigned char *);
		ver  = va_arg(ap, uint32_t);
		op   = va_arg(ap, int);
		assert_int_equal(uuid_compare(task->dst_pool_uuid, pool), 0);
		assert_int_equal(task->dst_map_ver, ver);
		assert_int_equal(task->dst_rebuild_op, op);
		i++;
	}
	va_end(ap);
	assert_int_equal(i, nr);
}

/* tasks are ordered by version, a reclaim in front of the tasks of its version */
static void
rq_order(void **state)
{
	rq_add(pool_a, 20, RB_OP_REBUILD, 0);
	rq_add(pool_a, 10, RB_OP_REBUILD, 0);
	rq_add(pool_a, 15, RB_OP_RECLAIM, 0);
	rq_expect(3, pool_a, 10, RB_OP_REBUILD, pool_a, 15, RB_OP_RECLAIM, pool_a, 20,
		  RB_OP_REBUILD);

	/* same version: reclaim first, anything else last */
	rq_add(pool_a, 20, RB_OP_FAIL_RECLAIM, 0);
	rq_add(pool_a, 15, RB_OP_UPGRADE, 0);
	rq_add(pool_a, 15, RB_OP_RECLAIM, 0);
	rq_expect(6, pool_a, 10, RB_OP_REBUILD, pool_a, 15, RB_OP_RECLAIM, pool_a, 15,
		  RB_OP_RECLAIM, pool_a, 15, RB_OP_UPGRADE, pool_a, 20, RB_OP_FAIL_RECLAIM, pool_a,
		  20, RB_OP_REBUILD);
}

/* the tasks of a pool stay together whatever the order they are queued in */
static void
rq_pools_together(void **state)
{
	struct rebuild_task *prev;
	struct rebuild_task *next;

	rq_add(pool_a, 10, RB_OP_RECLAIM, 0);
	rq_add(pool_b, 5, RB_OP_REBUILD, 0);
	/* higher than every task of pool A: behind them, not at the end of the queue */
	rq_add(pool_a, 20, RB_OP_REBUILD, 0);
	rq_expect(3, pool_a, 10, RB_OP_RECLAIM, pool_a, 20, RB_OP_REBUILD, pool_b, 5,
		  RB_OP_REBUILD);

	rq_add(pool_b, 3, RB_OP_REBUILD, 0);
	rq_add(pool_a, 30, RB_OP_RECLAIM, 0);
	rq_add(pool_b, 9, RB_OP_RECLAIM, 0);
	rq_expect(6, pool_a, 10, RB_OP_RECLAIM, pool_a, 20, RB_OP_REBUILD, pool_a, 30,
		  RB_OP_RECLAIM, pool_b, 3, RB_OP_REBUILD, pool_b, 5, RB_OP_REBUILD, pool_b, 9,
		  RB_OP_RECLAIM);

	/* the neighbors are tasks of the same pool only */
	rebuild_queue_pos(&queue, pool_b, 1, RB_OP_REBUILD, &prev, &next);
	assert_null(prev);
	assert_non_null(next);
	assert_int_equal(uuid_compare(next->dst_pool_uuid, pool_b), 0);
	assert_int_equal(next->dst_map_ver, 3);

	rebuild_queue_pos(&queue, pool_a, 40, RB_OP_REBUILD, &prev, &next);
	assert_non_null(prev);
	assert_int_equal(prev->dst_map_ver, 30);
	assert_null(next);
}

/* a rebuild request is merged into a neighbor of the same operation only */
static void
rq_merge_target(void **state)
{
	struct rebuild_task *rb12;
	struct rebuild_task *rb20;
	bool                 in_front;

	assert_null(rq_target(pool_a, 10, NULL));

	rb12 = rq_add(pool_a, 12, RB_OP_REBUILD, 100);
	/* into the task in front, of a lower or of the same version */
	assert_ptr_equal(rq_target(pool_a, 14, &in_front), rb12);
	assert_true(in_front);
	assert_ptr_equal(rq_target(pool_a, 12, &in_front), rb12);
	assert_true(in_front);
	/* into the task behind */
	assert_ptr_equal(rq_target(pool_a, 11, &in_front), rb12);
	assert_false(in_front);
	/* not into a task of another pool */
	assert_null(rq_target(pool_b, 14, NULL));

	/* a reclaim behind the rebuild task: a newer request does not pass it */
	rq_add(pool_a, 15, RB_OP_RECLAIM, 100);
	assert_null(rq_target(pool_a, 20, NULL));
	assert_ptr_equal(rq_target(pool_a, 14, NULL), rb12);

	rb20 = rq_add(pool_a, 20, RB_OP_REBUILD, 100);
	/* between the reclaim and the rebuild task behind it */
	assert_ptr_equal(rq_target(pool_a, 17, &in_front), rb20);
	assert_false(in_front);
	assert_ptr_equal(rq_target(pool_a, 25, &in_front), rb20);
	assert_true(in_front);
}

/*
 * The first task of the pool has a higher version than the request: it is the task behind,
 * and takes the request by the rule of the task behind.
 */
static void
rq_merge_first_task_is_behind(void **state)
{
	struct rebuild_task *rb20;
	bool                 in_front;

	rb20 = rq_add(pool_a, 20, RB_OP_REBUILD, PARKED);
	assert_ptr_equal(rq_target(pool_a, 12, &in_front), rb20);
	assert_false(in_front);
	/* a request to be run takes the parked task along, and does not run in front of it */
	assert_int_equal(rebuild_queue_merge_time(rb20, in_front, 50, 5), 55);
	assert_true(rebuild_queue_merge_time(rb20, in_front, 50, PARKED) == PARKED);

	rb20->dst_schedule_time = 100;
	assert_ptr_equal(rq_target(pool_a, 12, &in_front), rb20);
	assert_false(in_front);
	/* The stopped rebuild comes back parked while a newer one is queued: it joins that
	 * one, which is still to be run at its time, and does not park the pool in front of it.
	 */
	assert_int_equal(rebuild_queue_merge_time(rb20, in_front, 50, PARKED), 100);
}

/*
 * A reclaim and a rebuild task of the same version, and a newer request: the task in front of
 * the request is the rebuild task, the last one of that version, not the reclaim.
 */
static void
rq_merge_same_version(void **state)
{
	struct rebuild_task *rb15;
	bool                 in_front;

	rq_add(pool_a, 15, RB_OP_RECLAIM, 100);
	rb15 = rq_add(pool_a, 15, RB_OP_REBUILD, 100);
	rq_expect(2, pool_a, 15, RB_OP_RECLAIM, pool_a, 15, RB_OP_REBUILD);

	assert_ptr_equal(rq_target(pool_a, 16, &in_front), rb15);
	assert_true(in_front);
}

/* a task takes the request, in front of it or behind, whichever of the two is parked */
static void
rq_merge_parked(void **state)
{
	struct rebuild_task *rb;
	bool                 in_front;

	rb = rq_add(pool_a, 12, RB_OP_REBUILD, PARKED);
	assert_ptr_equal(rq_target(pool_a, 14, &in_front), rb);
	assert_true(in_front);
	assert_ptr_equal(rq_target(pool_a, 11, &in_front), rb);
	assert_false(in_front);

	rb->dst_schedule_time = 100;
	assert_ptr_equal(rq_target(pool_a, 14, &in_front), rb);
	assert_true(in_front);
	assert_ptr_equal(rq_target(pool_a, 11, &in_front), rb);
	assert_false(in_front);
}

static void
rq_merge_time(void **state)
{
	struct rebuild_task task = {0};
	const uint64_t      now  = 1000;

	/* the task in front is scheduled by the request, earlier or later than it was */
	task.dst_schedule_time = now + 5;
	assert_int_equal(rebuild_queue_merge_time(&task, true, now, 0), now);
	assert_int_equal(rebuild_queue_merge_time(&task, true, now, 9), now + 9);
	task.dst_schedule_time = PARKED;
	assert_int_equal(rebuild_queue_merge_time(&task, true, now, 2), now + 2);

	/* the task behind is only pushed back */
	task.dst_schedule_time = now + 5;
	assert_int_equal(rebuild_queue_merge_time(&task, false, now, 0), now + 5);
	assert_int_equal(rebuild_queue_merge_time(&task, false, now, 9), now + 9);

	/* a parked request changes nothing */
	task.dst_schedule_time = now + 5;
	assert_int_equal(rebuild_queue_merge_time(&task, true, now, PARKED), now + 5);
	assert_int_equal(rebuild_queue_merge_time(&task, false, now, PARKED), now + 5);
	task.dst_schedule_time = PARKED;
	assert_true(rebuild_queue_merge_time(&task, true, now, PARKED) == PARKED);
	assert_true(rebuild_queue_merge_time(&task, false, now, PARKED) == PARKED);
}

/* a rebuild request the way ds_rebuild_schedule() handles it: merged, or queued */
static struct rebuild_task *
rq_request(uuid_t pool, uint32_t ver, uint64_t now, uint64_t delay)
{
	struct rebuild_task *task;
	bool                 in_front;

	task = rq_target(pool, ver, &in_front);
	if (task == NULL)
		return rq_add(pool, ver, RB_OP_REBUILD, delay == PARKED ? PARKED : now + delay);

	task->dst_schedule_time = rebuild_queue_merge_time(task, in_front, now, delay);
	task->dst_map_ver       = max(task->dst_map_ver, ver);
	return task;
}

/*
 * The targets of a rank are excluded one after the other, versions 34 to 41, and the rank with
 * version 42. The rebuild of version 42 is stopped, and comes back parked once its fail
 * reclaim is done. The start which follows sends a request for each of the versions of the
 * targets, all lower than the one of the parked task: they are merged into it and it is run.
 * In a task of their own they would run in front of the parked task, which would stay and keep
 * the reclaim of that rebuild, queued behind it, from being run.
 */
static void
rq_stop_and_start(void **state)
{
	struct rebuild_task *parked;
	struct rebuild_task *task;
	uint32_t             ver;

	parked = rq_request(pool_a, 42, 100, PARKED);
	assert_true(parked->dst_schedule_time == PARKED);

	for (ver = 34; ver <= 41; ver++)
		assert_ptr_equal(rq_request(pool_a, ver, 200, 0), parked);
	assert_int_equal(parked->dst_schedule_time, 200);
	assert_int_equal(parked->dst_map_ver, 42);
	rq_expect(1, pool_a, 42, RB_OP_REBUILD);

	/* the rebuild runs, and queues its reclaim: nothing parked is left in front of it */
	d_list_del(&parked->dst_list);
	D_FREE(parked);
	rq_add(pool_a, 51, RB_OP_RECLAIM, 300);
	rq_expect(1, pool_a, 51, RB_OP_RECLAIM);
	d_list_for_each_entry(task, &queue, dst_list)
		assert_true(task->dst_schedule_time != PARKED);
}

#define RQ_TEST(name, func) {name, func, rq_setup, rq_teardown}

/* A cleanup which failed is retried with its own reclaim epoch, whatever its scan gave it. */
static void
rq_after_cleanup(void **state)
{
	daos_epoch_t next;

	next = 0;
	assert_int_equal(rebuild_after_failure(RB_OP_FAIL_RECLAIM, true, 900, 500, &next),
			 RB_AFTER_CLEANUP_RETRY);
	assert_int_equal(next, 500);

	/* its scan was not sent, or no rank replied: it has no rebuild epoch */
	next = 0;
	assert_int_equal(rebuild_after_failure(RB_OP_FAIL_RECLAIM, false, 0, 500, &next),
			 RB_AFTER_CLEANUP_RETRY);
	assert_int_equal(next, 500);
	next = 0;
	assert_int_equal(rebuild_after_failure(RB_OP_FAIL_RECLAIM, true, 0, 500, &next),
			 RB_AFTER_CLEANUP_RETRY);
	assert_int_equal(next, 500);

	next = 0;
	assert_int_equal(rebuild_after_failure(RB_OP_RECLAIM, true, 900, 500, &next),
			 RB_AFTER_CLEANUP_RETRY);
	assert_int_equal(next, 500);
	next = 0;
	assert_int_equal(rebuild_after_failure(RB_OP_RECLAIM, false, 0, 500, &next),
			 RB_AFTER_CLEANUP_RETRY);
	assert_int_equal(next, 500);
}

/* What a rebuild wrote is reclaimed up to its rebuild epoch; without one there is nothing. */
static void
rq_after_rebuild(void **state)
{
	daos_rebuild_opc_t ops[] = {RB_OP_REBUILD, RB_OP_UPGRADE};
	daos_epoch_t       next;
	int                i;

	for (i = 0; i < ARRAY_SIZE(ops); i++) {
		next = 0;
		assert_int_equal(rebuild_after_failure(ops[i], true, 900, 500, &next),
				 RB_AFTER_FAIL_RECLAIM);
		assert_int_equal(next, 900);

		/* the scan was not sent: the retry keeps the reclaim epoch of the task */
		next = 0;
		assert_int_equal(rebuild_after_failure(ops[i], false, 0, 500, &next),
				 RB_AFTER_NO_CLEANUP);
		assert_int_equal(next, 500);

		/* the scan was sent and no rank replied with success */
		next = 0;
		assert_int_equal(rebuild_after_failure(ops[i], true, 0, 500, &next),
				 RB_AFTER_NO_CLEANUP);
		assert_int_equal(next, 500);

		/* a rebuild epoch without a scan is not one */
		next = 0;
		assert_int_equal(rebuild_after_failure(ops[i], false, 900, 500, &next),
				 RB_AFTER_NO_CLEANUP);
		assert_int_equal(next, 500);
	}
}

/* A rank of a rebuild in progress is alive (again): what the leader does. */
static void
rq_rank_alive(void **state)
{
	/* Other ranks still pull, or the rank itself: a newer incarnation may be another process.
	 */
	assert_int_equal(rebuild_alive_decide(false, false, 5, 9), RB_ALIVE_OBSERVE);
	/* The same or an older one is the process which got the scan. */
	assert_int_equal(rebuild_alive_decide(false, false, 5, 5), RB_ALIVE_IGNORE);
	assert_int_equal(rebuild_alive_decide(false, false, 9, 5), RB_ALIVE_IGNORE);
	/* Not known on either side: it may be another process. */
	assert_int_equal(rebuild_alive_decide(false, false, 0, 9), RB_ALIVE_OBSERVE);
	assert_int_equal(rebuild_alive_decide(false, false, 5, 0), RB_ALIVE_OBSERVE);
	assert_int_equal(rebuild_alive_decide(false, false, 0, 0), RB_ALIVE_OBSERVE);

	/* All the ranks reported pull done: nobody reads from the rank any more. */
	assert_int_equal(rebuild_alive_decide(false, true, 5, 9), RB_ALIVE_IGNORE);
	assert_int_equal(rebuild_alive_decide(false, true, 0, 0), RB_ALIVE_IGNORE);

	/* Given up or failed already: the first error stays. */
	assert_int_equal(rebuild_alive_decide(true, false, 5, 9), RB_ALIVE_IGNORE);
	assert_int_equal(rebuild_alive_decide(true, false, 0, 0), RB_ALIVE_IGNORE);
	assert_int_equal(rebuild_alive_decide(true, true, 5, 9), RB_ALIVE_IGNORE);
}

/* What rebuild_leader_alive_observe() does with the ranks, for one check at \a now. */
static int
rq_observe(struct rebuild_server_status *st, int nr, bool all_pull_done, double now, int *err_rank)
{
	int aborts = 0;
	int i;

	for (i = 0; i < nr; i++) {
		if (st[i].alive_check == 0)
			continue;
		switch (rebuild_alive_observe(*err_rank != -1, all_pull_done, st[i].alive_check,
					      st[i].last_update, now)) {
		case RB_OBSERVE_WAIT:
			continue;
		case RB_OBSERVE_ABORT:
			*err_rank = st[i].rank;
			aborts++;
			break;
		default:
			break;
		}
		st[i].alive_check = 0;
	}
	return aborts;
}

/* A request to migrate objects, on an engine with and without a tracker of a rebuild. */
static void
rq_migrate_req(void **state)
{
	/* Of the rebuild which runs here. */
	assert_int_equal(rebuild_migrate_req_check(true, 5, 5), 0);

	/*
	 * The engine was started again, or the request is late: no rebuild of the pool is
	 * known. The rebuild of the sender is to be tried again, not reverted.
	 */
	assert_int_equal(rebuild_migrate_req_check(false, 0, 5), -DER_STALE);

	/* The rebuild is being torn down here, or another one runs: as before. */
	assert_int_equal(rebuild_migrate_req_check(true, 0, 5), -DER_SHUTDOWN);
	assert_int_equal(rebuild_migrate_req_check(true, 7, 5), -DER_SHUTDOWN);
	assert_int_equal(rebuild_migrate_req_check(true, 5, 7), -DER_SHUTDOWN);
}

/* A rank which was reported alive with a newer incarnation. */
static void
rq_rank_alive_observe(void **state)
{
	const double                 grace = REBUILD_ALIVE_GRACE;
	const double                 t     = 1000.0;
	struct rebuild_server_status st[2];
	int                          err;
	double                       d;

	/* Events with newer and newer incarnations, no update: given up a grace after the first. */
	memset(st, 0, sizeof(st));
	err               = -1;
	st[0].rank        = 3;
	st[0].incarnation = 10;
	st[0].last_update = t - 1;
	for (d = 0; d < grace; d += 2) {
		if (d == 0 || d == 20)
			rebuild_alive_mark(&st[0], t + d, 11 + d);
		assert_int_equal(rq_observe(st, 1, false, t + d, &err), 0);
	}
	assert_true(st[0].alive_check == t);
	assert_int_equal(st[0].alive_incarnation, 31);
	/* What a later event is compared with: one which is repeated is ignored. */
	assert_int_equal(
	    rebuild_alive_decide(false, false, max(st[0].incarnation, st[0].alive_incarnation), 31),
	    RB_ALIVE_IGNORE);
	assert_int_equal(rq_observe(st, 1, false, t + grace, &err), 1);
	assert_int_equal(err, 3);
	assert_true(st[0].alive_check == 0);

	/* One late update of the engine which is gone: given up a grace after it, not never. */
	memset(st, 0, sizeof(st));
	err        = -1;
	st[0].rank = 3;
	rebuild_alive_mark(&st[0], t, 11);
	st[0].last_update = t + 3;
	for (d = 4; d < grace + 3; d += 2)
		assert_int_equal(rq_observe(st, 1, false, t + d, &err), 0);
	assert_true(st[0].alive_check == t);
	assert_int_equal(rq_observe(st, 1, false, t + grace + 3, &err), 1);

	/* Updates which keep coming: never given up, and the rank stays observed. */
	memset(st, 0, sizeof(st));
	err = -1;
	rebuild_alive_mark(&st[0], t, 11);
	for (d = 2; d < 10 * grace; d += 2) {
		st[0].last_update = t + d;
		assert_int_equal(rq_observe(st, 1, false, t + d + 1, &err), 0);
	}
	assert_true(st[0].alive_check == t);
	/*
	 * Then another event, and the engine was really started again: a grace after the last
	 * update, which neither event moves.
	 */
	rebuild_alive_mark(&st[0], t + d + 5, 12);
	assert_int_equal(rq_observe(st, 1, false, t + d - 2 + grace - 1, &err), 0);
	assert_int_equal(rq_observe(st, 1, false, t + d - 2 + grace, &err), 1);

	/* Two ranks which time out in the same check: the first error stays. */
	memset(st, 0, sizeof(st));
	err        = -1;
	st[0].rank = 3;
	st[1].rank = 5;
	rebuild_alive_mark(&st[0], t, 11);
	rebuild_alive_mark(&st[1], t + 1, 11);
	assert_int_equal(rq_observe(st, 2, false, t + grace + 1, &err), 1);
	assert_int_equal(err, 3);
	assert_true(st[0].alive_check == 0 && st[1].alive_check == 0);

	/* Nothing to observe any more: failed already, or all the ranks are pull done. */
	assert_int_equal(rebuild_alive_observe(true, false, t, t - 5, t + grace), RB_OBSERVE_DROP);
	assert_int_equal(rebuild_alive_observe(true, false, t, t + 1, t + 2), RB_OBSERVE_DROP);
	assert_int_equal(rebuild_alive_observe(false, true, t, t - 5, t + grace), RB_OBSERVE_DROP);
	assert_int_equal(rebuild_alive_observe(false, true, t, t - 5, t + 1), RB_OBSERVE_DROP);
	assert_int_equal(rebuild_alive_observe(false, false, t, t - 5, t + grace - 0.5),
			 RB_OBSERVE_WAIT);
}

static const struct CMUnitTest rq_tests[] = {
    RQ_TEST("order by version, reclaim first", rq_order),
    RQ_TEST("tasks of a pool stay together", rq_pools_together),
    RQ_TEST("merge into a neighbor of the same operation", rq_merge_target),
    RQ_TEST("first task of the pool is behind the request", rq_merge_first_task_is_behind),
    RQ_TEST("reclaim and rebuild of the same version", rq_merge_same_version),
    RQ_TEST("parked tasks and requests", rq_merge_parked),
    RQ_TEST("stop and start of a rebuild", rq_stop_and_start),
    RQ_TEST("schedule time after a merge", rq_merge_time),
    RQ_TEST("a cleanup which failed keeps its reclaim epoch", rq_after_cleanup),
    RQ_TEST("what a rebuild which failed is followed by", rq_after_rebuild),
    RQ_TEST("a rank of a rebuild in progress is alive", rq_rank_alive),
    RQ_TEST("a rank which is alive is observed by its status updates", rq_rank_alive_observe),
    RQ_TEST("a migration request without a tracker of the rebuild", rq_migrate_req),
};

int
main(void)
{
	int rc;

	rc = daos_debug_init(DAOS_LOG_DEFAULT);
	if (rc != 0)
		return rc;

	rc = cmocka_run_group_tests_name("rebuild_queue", rq_tests, NULL, NULL);
	daos_debug_fini();

	return rc;
}
