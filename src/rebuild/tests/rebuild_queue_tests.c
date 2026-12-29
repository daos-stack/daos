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

/*
 * The generation of a strict execution: each one is another, the counter is raised once for
 * each, and once none is left none is given anymore, however often it is asked.
 */
static void
rq_strict_gen(void **state)
{
	uint32_t counter = 0;
	uint32_t gen     = 0;
	uint32_t last    = 0;
	int      i;

	assert_int_equal(rebuild_strict_gen_next(&counter, 5, &gen), 0);
	assert_int_equal(gen, (5 << 20) | 1);
	assert_int_equal(counter, 1);
	/* The term only gives the bits above. */
	assert_int_equal(rebuild_strict_gen_next(&counter, 0x1005, &gen), 0);
	assert_int_equal(gen, (5 << 20) | 2);

	/* Up to the last one: all different, never the value which means "any". */
	counter = REBUILD_STRICT_GEN_MAX - 3;
	for (i = 0; i < 3; i++) {
		assert_int_equal(rebuild_strict_gen_next(&counter, 0, &gen), 0);
		assert_true(gen > last);
		assert_true(gen != (uint32_t)-1 && (gen & 0xfffff) != 0xfffff);
		last = gen;
	}
	assert_int_equal(counter, REBUILD_STRICT_GEN_MAX);

	/* None is left: it stays so. */
	for (i = 0; i < 5; i++) {
		gen = 7;
		assert_int_equal(rebuild_strict_gen_next(&counter, 0, &gen), -DER_OVERFLOW);
		assert_int_equal(gen, 7);
		assert_int_equal(counter, REBUILD_STRICT_GEN_MAX);
	}
}

/*
 * The same engine becomes the pool service leader again. Its queue still has what the term
 * before left: a rebuild which was parked, a rebuild which waits for its time, an upgrade, a
 * cleanup. The rebuilds and the upgrade are dropped and made again, from the pool map and from
 * the upgrade status; the cleanup and the task of another pool stay. A request of the new term is
 * not merged into an entry of the term before, and a task of the term before which returns late is
 * not of the queue anymore: it is not scheduled again, so it cannot be merged into the new entry or
 * park it.
 */
static void
rq_sched_gen(void **state)
{
	struct rebuild_task *parked;
	struct rebuild_task *waits;
	struct rebuild_task *cleanup;
	struct rebuild_task *other;
	struct rebuild_task *upgrade;
	struct rebuild_task *task;
	struct rebuild_task *fresh;
	struct rebuild_task *prev;
	struct rebuild_task *next;
	struct rebuild_task  late = {0};
	d_list_t             dropped;

	/* generation 1 */
	cleanup = rq_add(pool_a, 20, RB_OP_RECLAIM, 100);
	parked  = rq_add(pool_a, 25, RB_OP_REBUILD, PARKED);
	waits   = rq_add(pool_a, 30, RB_OP_REBUILD, 500);
	upgrade = rq_add(pool_a, 31, RB_OP_UPGRADE, 100);
	other   = rq_add(pool_b, 25, RB_OP_REBUILD, PARKED);
	d_list_for_each_entry(task, &queue, dst_list)
		task->dst_sched_gen = 1;

	/* An upgrade of generation 2 would not be merged into the one of generation 1. */
	rebuild_queue_pos(&queue, pool_a, 31, RB_OP_UPGRADE, &prev, &next);
	assert_ptr_equal(rebuild_queue_merge_target(prev, next, RB_OP_UPGRADE), upgrade);
	assert_null(rebuild_queue_merge_target_gen(prev, next, RB_OP_UPGRADE, 2));
	assert_ptr_equal(rebuild_queue_merge_target_gen(prev, next, RB_OP_UPGRADE, 1), upgrade);

	/* The leader of generation 2 begins. */
	D_INIT_LIST_HEAD(&dropped);
	assert_int_equal(rebuild_queue_drop_old(&queue, pool_a, 2, &dropped), 3);
	assert_ptr_equal(d_list_entry(dropped.next, struct rebuild_task, dst_list), parked);
	assert_ptr_equal(d_list_entry(dropped.prev, struct rebuild_task, dst_list), upgrade);
	d_list_del(&parked->dst_list);
	d_list_del(&waits->dst_list);
	d_list_del(&upgrade->dst_list);
	D_FREE(parked);
	D_FREE(waits);
	D_FREE(upgrade);
	rq_expect(2, pool_a, 20, RB_OP_RECLAIM, pool_b, 25, RB_OP_REBUILD);
	/* The task of the other pool is as it was. */
	assert_int_equal(other->dst_schedule_time, PARKED);
	assert_int_equal(other->dst_sched_gen, 1);
	/* A second pass takes nothing. */
	assert_int_equal(rebuild_queue_drop_old(&queue, pool_a, 2, &dropped), 0);
	assert_true(d_list_empty(&dropped));

	/* The rebuild is made again from the pool map, in generation 2, and is merged into. */
	rebuild_queue_pos(&queue, pool_a, 25, RB_OP_REBUILD, &prev, &next);
	assert_null(rebuild_queue_merge_target_gen(prev, next, RB_OP_REBUILD, 2));
	fresh                = rq_add(pool_a, 25, RB_OP_REBUILD, 600);
	fresh->dst_sched_gen = 2;
	rebuild_queue_pos(&queue, pool_a, 26, RB_OP_REBUILD, &prev, &next);
	assert_ptr_equal(rebuild_queue_merge_target_gen(prev, next, RB_OP_REBUILD, 2), fresh);

	/*
	 * The task of generation 1 which was parked returns late: it is not of generation 2,
	 * nothing is scheduled for it, and the new entry is as it was.
	 */
	late.dst_sched_gen = 1;
	assert_false(rebuild_queue_gen_current(&late, 2));
	assert_true(rebuild_queue_gen_current(fresh, 2));
	assert_int_equal(fresh->dst_schedule_time, 600);
	/* The cleanup of generation 1 stays, and is of generation 1 when it returns. */
	assert_false(rebuild_queue_gen_current(cleanup, 2));
	rq_expect(3, pool_a, 20, RB_OP_RECLAIM, pool_a, 25, RB_OP_REBUILD, pool_b, 25,
		  RB_OP_REBUILD);
}

/*
 * The same engine leads again, generation 2, and runs the cleanups which generation 1 left.
 * A RECLAIM which fails once (a rank answers BUSY) is queued again and stays of generation 1;
 * its second run succeeds and queues nothing: the queue is empty. A FAIL_RECLAIM is tried
 * again the same way, but the rebuild it was the cleanup of, which the administrator had
 * stopped, is not queued after it: the leader of generation 2 made its rebuilds from the
 * pool map.
 */
static void
rq_sched_gen_retry(void **state)
{
	struct rebuild_task *reclaim;
	struct rebuild_task *fail_reclaim;
	struct rebuild_task *retry;
	struct rebuild_task  fresh = {0};

	reclaim                     = rq_add(pool_a, 20, RB_OP_RECLAIM, 100);
	reclaim->dst_sched_gen      = 1;
	fail_reclaim                = rq_add(pool_a, 22, RB_OP_FAIL_RECLAIM, 100);
	fail_reclaim->dst_sched_gen = 1;

	/* The RECLAIM ran in generation 2 and got BUSY: its retry is queued, in generation 1. */
	d_list_del(&reclaim->dst_list);
	assert_int_equal(rebuild_queue_sched_from(reclaim, 2, RB_OP_RECLAIM, 20), RB_SCHED_RETRY);
	retry                = rq_add(pool_a, 20, RB_OP_RECLAIM, 105);
	retry->dst_sched_gen = reclaim->dst_sched_gen;
	D_FREE(reclaim);
	/* The retry is tried again as often as it needs, and nothing else comes of it. */
	assert_int_equal(rebuild_queue_sched_from(retry, 2, RB_OP_RECLAIM, 20), RB_SCHED_RETRY);
	assert_int_equal(rebuild_queue_sched_from(retry, 2, RB_OP_RECLAIM, 21), RB_SCHED_STALE);
	assert_int_equal(rebuild_queue_sched_from(retry, 2, RB_OP_REBUILD, 20), RB_SCHED_STALE);
	/* It succeeds: it leaves the queue. */
	d_list_del(&retry->dst_list);
	D_FREE(retry);
	rq_expect(1, pool_a, 22, RB_OP_FAIL_RECLAIM);

	/* The FAIL_RECLAIM fails once as well. */
	d_list_del(&fail_reclaim->dst_list);
	assert_int_equal(rebuild_queue_sched_from(fail_reclaim, 2, RB_OP_FAIL_RECLAIM, 22),
			 RB_SCHED_RETRY);
	retry                 = rq_add(pool_a, 22, RB_OP_FAIL_RECLAIM, 105);
	retry->dst_sched_gen  = fail_reclaim->dst_sched_gen;
	retry->dst_stop_admin = true;
	D_FREE(fail_reclaim);
	/* It is done: the rebuild which was stopped is not queued after it, parked or not. */
	assert_int_equal(rebuild_queue_sched_from(retry, 2, RB_OP_REBUILD, 22), RB_SCHED_STALE);
	d_list_del(&retry->dst_list);
	D_FREE(retry);

	rq_expect(0);

	/* Whatever a task of the generation of now leads to is queued in it. */
	fresh.dst_sched_gen  = 2;
	fresh.dst_rebuild_op = RB_OP_FAIL_RECLAIM;
	fresh.dst_map_ver    = 40;
	assert_int_equal(rebuild_queue_sched_from(&fresh, 2, RB_OP_REBUILD, 40), RB_SCHED_CURRENT);
	assert_int_equal(rebuild_queue_sched_from(NULL, 2, RB_OP_REBUILD, 40), RB_SCHED_CURRENT);
	/* A rebuild of a generation before does not run, and nothing comes of it. */
	fresh.dst_sched_gen  = 1;
	fresh.dst_rebuild_op = RB_OP_REBUILD;
	assert_int_equal(rebuild_queue_sched_from(&fresh, 2, RB_OP_REBUILD, 40), RB_SCHED_STALE);
}

/*
 * One upgrade of a layout version is run, by one leader term. Generation 1 queued the upgrade
 * of version 31, and its task has not started when the same engine leads again: the upgrade
 * is taken off the queue, and the leader of generation 2 queues its own from the upgrade
 * status of the pool. An upgrade task of generation 1 which was already taken to run is
 * tried again once because it could not be sent: nothing is queued for it. The upgrade of
 * generation 2 runs, its cleanup is queued and runs: the queue is empty, and the cleanup
 * was of the generation of the leader, so the status "done, its cleanup follows" ended.
 */
static void
rq_sched_gen_upgrade(void **state)
{
	struct rebuild_task *old;
	struct rebuild_task *fresh;
	struct rebuild_task *cleanup;
	struct rebuild_task  running = {0};
	d_list_t             dropped;

	old                = rq_add(pool_a, 31, RB_OP_UPGRADE, 100);
	old->dst_sched_gen = 1;
	/* Taken off the queue to run by generation 1, before the engine led again. */
	running.dst_sched_gen  = 1;
	running.dst_rebuild_op = RB_OP_UPGRADE;
	running.dst_map_ver    = 31;

	D_INIT_LIST_HEAD(&dropped);
	assert_int_equal(rebuild_queue_drop_old(&queue, pool_a, 2, &dropped), 1);
	assert_ptr_equal(d_list_entry(dropped.next, struct rebuild_task, dst_list), old);
	d_list_del(&old->dst_list);
	D_FREE(old);
	rq_expect(0);

	/* The leader of generation 2 makes the upgrade of the same version. */
	assert_int_equal(rebuild_queue_sched_from(NULL, 2, RB_OP_UPGRADE, 31), RB_SCHED_CURRENT);
	fresh                = rq_add(pool_a, 31, RB_OP_UPGRADE, 105);
	fresh->dst_sched_gen = 2;

	/* The one which left the queue in generation 1 sends nothing in generation 2. */
	assert_true(rebuild_queue_upgrade_stale(&running, 2));
	assert_false(rebuild_queue_upgrade_stale(&running, 1));
	assert_false(rebuild_queue_upgrade_stale(fresh, 2));
	/* Only an upgrade ends that way: not a rebuild, not a cleanup. */
	running.dst_rebuild_op = RB_OP_REBUILD;
	assert_false(rebuild_queue_upgrade_stale(&running, 2));
	running.dst_rebuild_op = RB_OP_FAIL_RECLAIM;
	assert_false(rebuild_queue_upgrade_stale(&running, 2));
	running.dst_rebuild_op = RB_OP_UPGRADE;

	/* The one of generation 1 could not be sent: it is not tried again, nor cleaned up. */
	assert_int_equal(rebuild_queue_sched_from(&running, 2, RB_OP_UPGRADE, 31), RB_SCHED_STALE);
	assert_int_equal(rebuild_queue_sched_from(&running, 2, RB_OP_RECLAIM, 31), RB_SCHED_STALE);
	assert_int_equal(rebuild_queue_sched_from(&running, 2, RB_OP_FAIL_RECLAIM, 31),
			 RB_SCHED_STALE);
	rq_expect(1, pool_a, 31, RB_OP_UPGRADE);

	/* The one of generation 2 is done: its cleanup is queued, in generation 2. */
	d_list_del(&fresh->dst_list);
	assert_int_equal(rebuild_queue_sched_from(fresh, 2, RB_OP_RECLAIM, 31), RB_SCHED_CURRENT);
	cleanup                = rq_add(pool_a, 31, RB_OP_RECLAIM, 110);
	cleanup->dst_sched_gen = 2;
	D_FREE(fresh);
	rq_expect(1, pool_a, 31, RB_OP_RECLAIM);
	/* The cleanup is done, and leads to nothing. */
	d_list_del(&cleanup->dst_list);
	D_FREE(cleanup);
	rq_expect(0);
}

/*
 * The state reported for a task which is done without an error: its cleanup is queued; it
 * is not, because there is none to queue; it is not, because of an error.
 */
static void
rq_done_state(void **state)
{
	assert_int_equal(rebuild_done_state(true, 0), DRS_IN_PROGRESS);
	assert_int_equal(rebuild_done_state(false, 0), DRS_COMPLETED);
	assert_int_equal(rebuild_done_state(false, -DER_NOMEM), DRS_IN_PROGRESS);
}

/*
 * Which targets of the pool map a rebuild of version 20 reintegrates: every one which is UP
 * since that version or before and which was in the pool before, in the list of the task or
 * not.
 */
static void
rq_tgt_reint(void **state)
{
	/* Excluded at 12, reintegrated at 15 by an earlier request: not in the task list. */
	assert_true(rebuild_tgt_reint(true, 15, 12, 1, 20));
	/* DOWN at 18, UP again at 19 (DOWN2UP): the same relation. */
	assert_true(rebuild_tgt_reint(true, 19, 18, 1, 20));
	/* Its event is the version of the rebuild. */
	assert_true(rebuild_tgt_reint(true, 20, 12, 1, 20));
	/* In the list of the task, but UP again since, at 25: of a later rebuild. */
	assert_false(rebuild_tgt_reint(true, 25, 12, 1, 20));
	/* A new target of an extension at 17: created with co_fseq 1, never in the pool. */
	assert_false(rebuild_tgt_reint(true, 17, 1, 17, 20));
	/* Created DOWNOUT with the pool (co_fseq == co_ver == 1), joins for the first time. */
	assert_true(rebuild_tgt_reint(true, 14, 1, 1, 20));
	/*
	 * Made-up data: created DOWNOUT at 9. An extension does not create one today; one
	 * which did would have to keep co_fseq == co_ver for it.
	 */
	assert_true(rebuild_tgt_reint(true, 14, 9, 9, 20));
	/* Not UP: draining, down, or in the pool. */
	assert_false(rebuild_tgt_reint(false, 15, 12, 1, 20));
	assert_false(rebuild_tgt_reint(false, 0, 0, 1, 20));
}

/* A rightful application of instance 7 to an open execution which granted nobody. */
static struct rebuild_admit_in
rq_admit_in(void)
{
	struct rebuild_admit_in in = {0};

	in.ai_rgt_strict = true;
	in.ai_msg_strict = true;
	in.ai_apply      = true;
	in.ai_has_entry  = true;
	in.ai_scan_sent  = true;
	in.ai_gate       = REBUILD_GATE_OPEN;
	in.ai_rgt_op     = RB_OP_REBUILD;
	in.ai_msg_op     = RB_OP_REBUILD;
	in.ai_instance   = 7;
	return in;
}

/*
 * A rank which has an entry on the leader but which the scan of the execution was not sent
 * to is not granted it, and what it reports is not counted; neither is a report without an
 * instance, though "none granted" is 0 too.
 */
static void
rq_admit_skipped(void **state)
{
	struct rebuild_admit_in in = rq_admit_in();

	assert_int_equal(rebuild_admit(&in), REBUILD_ADMIT_GRANT);

	in.ai_scan_sent = false;
	assert_int_equal(rebuild_admit(&in), REBUILD_ADMIT_STALE);
	/* nor with an error: one which is refused for what it is fails nothing */
	in.ai_status = -DER_IO;
	assert_int_equal(rebuild_admit(&in), REBUILD_ADMIT_STALE);
	in.ai_status = 0;
	in.ai_apply  = false;
	assert_int_equal(rebuild_admit(&in), REBUILD_ADMIT_STALE);

	in             = rq_admit_in();
	in.ai_instance = 0;
	assert_int_equal(rebuild_admit(&in), REBUILD_ADMIT_STALE);
	in.ai_apply = false;
	assert_int_equal(rebuild_admit(&in), REBUILD_ADMIT_STALE);

	in              = rq_admit_in();
	in.ai_has_entry = false;
	assert_int_equal(rebuild_admit(&in), REBUILD_ADMIT_STALE);
	in              = rq_admit_in();
	in.ai_stop_only = true;
	assert_int_equal(rebuild_admit(&in), REBUILD_ADMIT_STALE);
	in           = rq_admit_in();
	in.ai_msg_op = RB_OP_RECLAIM;
	assert_int_equal(rebuild_admit(&in), REBUILD_ADMIT_STALE);

	/* the strictness of the two sides */
	in               = rq_admit_in();
	in.ai_msg_strict = false;
	assert_int_equal(rebuild_admit(&in), REBUILD_ADMIT_STALE);
	in               = rq_admit_in();
	in.ai_rgt_strict = false;
	assert_int_equal(rebuild_admit(&in), REBUILD_ADMIT_STALE);
	in.ai_msg_strict = false;
	assert_int_equal(rebuild_admit(&in), REBUILD_ADMIT_STALE);
	in.ai_apply = false;
	assert_int_equal(rebuild_admit(&in), REBUILD_ADMIT_PASS);
}

/*
 * One instance of a rank is granted, once the scan was sent and before all scans are done.
 * Another instance which comes for a rank which is not done fails the execution; for one
 * which is done, or for an execution which is closed, it is only refused.
 */
static void
rq_admit_instance(void **state)
{
	struct rebuild_admit_in in = rq_admit_in();

	in.ai_gate = REBUILD_GATE_PENDING;
	assert_int_equal(rebuild_admit(&in), REBUILD_ADMIT_AGAIN);
	/* an error is not swallowed by "again" */
	in.ai_status = -DER_NOSPACE;
	assert_int_equal(rebuild_admit(&in), REBUILD_ADMIT_FAIL);
	in.ai_gate = REBUILD_GATE_CLOSED;
	assert_int_equal(rebuild_admit(&in), REBUILD_ADMIT_STALE);

	in                     = rq_admit_in();
	in.ai_global_scan_done = true;
	assert_int_equal(rebuild_admit(&in), REBUILD_ADMIT_STALE);

	/* granted: the same instance again, its reports, and those of another one */
	in            = rq_admit_in();
	in.ai_granted = 7;
	assert_int_equal(rebuild_admit(&in), REBUILD_ADMIT_GRANT);
	in.ai_global_scan_done = true;
	assert_int_equal(rebuild_admit(&in), REBUILD_ADMIT_GRANT);
	in.ai_apply = false;
	assert_int_equal(rebuild_admit(&in), REBUILD_ADMIT_REPORT);
	in.ai_instance = 8;
	assert_int_equal(rebuild_admit(&in), REBUILD_ADMIT_STALE);

	/* another instance takes over */
	in.ai_apply = true;
	assert_int_equal(rebuild_admit(&in), REBUILD_ADMIT_FAIL);
	in.ai_rank_final = true;
	assert_int_equal(rebuild_admit(&in), REBUILD_ADMIT_STALE);
	in.ai_rank_final = false;
	in.ai_gate       = REBUILD_GATE_CLOSED;
	assert_int_equal(rebuild_admit(&in), REBUILD_ADMIT_STALE);
	/* the instance which was granted, after the rank is done */
	in.ai_gate       = REBUILD_GATE_OPEN;
	in.ai_instance   = 7;
	in.ai_rank_final = true;
	assert_int_equal(rebuild_admit(&in), REBUILD_ADMIT_STALE);
	in.ai_apply = false;
	assert_int_equal(rebuild_admit(&in), REBUILD_ADMIT_REPORT);
}

/*
 * An alive event of the engine which the scan was sent to is not one of an engine which
 * came back without its tracker; an incarnation which is not known is taken as a later one.
 */
static void
rq_alive_is_new(void **state)
{
	assert_false(rebuild_alive_is_new(7, 7));
	assert_false(rebuild_alive_is_new(7, 6));
	assert_true(rebuild_alive_is_new(7, 8));
	assert_true(rebuild_alive_is_new(0, 7));
	assert_true(rebuild_alive_is_new(7, 0));
	assert_true(rebuild_alive_is_new(0, 0));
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
    RQ_TEST("the generation of a strict execution", rq_strict_gen),
    RQ_TEST("a queue which the leader term before left", rq_sched_gen),
    RQ_TEST("a cleanup of the leader term before is tried again", rq_sched_gen_retry),
    RQ_TEST("one upgrade of a layout version, by one leader term", rq_sched_gen_upgrade),
    RQ_TEST("the state of a task whose cleanup is not queued", rq_done_state),
    RQ_TEST("the targets which a rebuild reintegrates", rq_tgt_reint),
    RQ_TEST("a rank which was not sent the scan is not granted", rq_admit_skipped),
    RQ_TEST("one instance of a rank is granted, another fails it", rq_admit_instance),
    RQ_TEST("an alive event of the engine which got the scan", rq_alive_is_new),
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
