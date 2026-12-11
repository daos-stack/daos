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

/* the target of a rebuild request with @ver and @delay, if it was to be queued now */
static struct rebuild_task *
rq_target(uuid_t pool, uint32_t ver, uint64_t delay, bool *in_front)
{
	struct rebuild_task *prev;
	struct rebuild_task *next;
	struct rebuild_task *task;

	rebuild_queue_pos(&queue, pool, ver, RB_OP_REBUILD, &prev, &next);
	task = rebuild_queue_merge_target(prev, next, RB_OP_REBUILD, delay);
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

	assert_null(rq_target(pool_a, 10, 5, NULL));

	rb12 = rq_add(pool_a, 12, RB_OP_REBUILD, 100);
	/* into the task in front, of a lower or of the same version */
	assert_ptr_equal(rq_target(pool_a, 14, 5, &in_front), rb12);
	assert_true(in_front);
	assert_ptr_equal(rq_target(pool_a, 12, 5, &in_front), rb12);
	assert_true(in_front);
	/* into the task behind */
	assert_ptr_equal(rq_target(pool_a, 11, 5, &in_front), rb12);
	assert_false(in_front);
	/* not into a task of another pool */
	assert_null(rq_target(pool_b, 14, 5, NULL));

	/* a reclaim behind the rebuild task: a newer request does not pass it */
	rq_add(pool_a, 15, RB_OP_RECLAIM, 100);
	assert_null(rq_target(pool_a, 20, 5, NULL));
	assert_ptr_equal(rq_target(pool_a, 14, 5, NULL), rb12);

	rb20 = rq_add(pool_a, 20, RB_OP_REBUILD, 100);
	/* between the reclaim and the rebuild task behind it */
	assert_ptr_equal(rq_target(pool_a, 17, 5, &in_front), rb20);
	assert_false(in_front);
	assert_ptr_equal(rq_target(pool_a, 25, 5, &in_front), rb20);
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
	assert_null(rq_target(pool_a, 12, 5, NULL));
	assert_ptr_equal(rq_target(pool_a, 12, PARKED, NULL), rb20);

	rb20->dst_schedule_time = 100;
	assert_ptr_equal(rq_target(pool_a, 12, 5, NULL), rb20);
	/* The stopped rebuild comes back parked while a newer one is queued: it joins that
	 * one, which is still to be run at its time, and does not park the pool in front of it.
	 */
	assert_ptr_equal(rq_target(pool_a, 12, PARKED, &in_front), rb20);
	assert_false(in_front);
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

	assert_ptr_equal(rq_target(pool_a, 16, 5, &in_front), rb15);
	assert_true(in_front);
}

/* a parked task in front takes any request; the task behind only one of its kind */
static void
rq_merge_parked(void **state)
{
	struct rebuild_task *rb;

	rb = rq_add(pool_a, 12, RB_OP_REBUILD, PARKED);
	assert_ptr_equal(rq_target(pool_a, 14, 5, NULL), rb);
	assert_ptr_equal(rq_target(pool_a, 14, PARKED, NULL), rb);
	assert_null(rq_target(pool_a, 11, 5, NULL));
	assert_ptr_equal(rq_target(pool_a, 11, PARKED, NULL), rb);

	rb->dst_schedule_time = 100;
	assert_ptr_equal(rq_target(pool_a, 14, 5, NULL), rb);
	assert_ptr_equal(rq_target(pool_a, 14, PARKED, NULL), rb);
	assert_ptr_equal(rq_target(pool_a, 11, 5, NULL), rb);
	/* and so does a task behind which is to be run, or nothing would run it */
	assert_ptr_equal(rq_target(pool_a, 11, PARKED, NULL), rb);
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

#define RQ_TEST(name, func) {name, func, rq_setup, rq_teardown}

static const struct CMUnitTest rq_tests[] = {
    RQ_TEST("order by version, reclaim first", rq_order),
    RQ_TEST("tasks of a pool stay together", rq_pools_together),
    RQ_TEST("merge into a neighbor of the same operation", rq_merge_target),
    RQ_TEST("first task of the pool is behind the request", rq_merge_first_task_is_behind),
    RQ_TEST("reclaim and rebuild of the same version", rq_merge_same_version),
    RQ_TEST("parked tasks and requests", rq_merge_parked),
    RQ_TEST("schedule time after a merge", rq_merge_time),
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
