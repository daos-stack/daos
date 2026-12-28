/**
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
/**
 * Unit tests of the trees of the objects of a migration (../srv_obj_tree.c): the functions
 * run on real trees, and the start of a migration is a callback of the test, which can do
 * what happens while a real start yields.
 */
#define D_LOGFAC DD_FAC(tests)

#include <stdarg.h>
#include <stddef.h>
#include <setjmp.h>
#include <cmocka.h>

#include <daos/common.h>
#include <daos/btree.h>
#include <daos/btree_class.h>
#include <daos/tests_lib.h>
#include <daos_srv/daos_engine.h>
#include <daos_srv/obj_migrate_slot.h>

#define MT_OBJ_NR 4

struct mt_ctx {
	struct btr_root         mt_queue_root;
	struct btr_root         mt_slot_root;
	struct btr_root         mt_send_root;
	daos_handle_t           mt_queue;
	daos_handle_t           mt_slots;
	daos_handle_t           mt_send;
	uuid_t                  mt_cont;
	/* how often the migration of each object was started */
	int                     mt_starts[MT_OBJ_NR];
	/* what the start does: fail, or get reports of the object while it "yields" */
	int                     mt_start_rc;
	bool                    mt_resend;
	struct migrate_obj_val  mt_resend_val;
	enum obj_migrate_arrive mt_resend_arrive;
	int                     mt_resend_rc;
	uint32_t                mt_state_in_start;
	/* the value in the queue which the dispatch was called with */
	const void             *mt_tree_val;
	/* what was queued for each object: what its start has to be given */
	struct migrate_obj_val  mt_queued_val[MT_OBJ_NR];
};

static daos_unit_oid_t
mt_oid(int i)
{
	daos_unit_oid_t oid = {0};

	oid.id_pub.lo = 100 + i;
	oid.id_shard  = 1;
	return oid;
}

static int
mt_oid_idx(daos_unit_oid_t oid)
{
	return oid.id_pub.lo - 100;
}

/* A visible object, or one which is covered by a punch at \a punched. */
static struct migrate_obj_val
mt_val(daos_epoch_t punched)
{
	struct migrate_obj_val val = {.epoch         = punched == 0 ? DAOS_EPOCH_MAX : 0,
				      .punched_epoch = punched,
				      .shard         = 1,
				      .tgt_idx       = 2};

	return val;
}

static int
mt_setup(void **state)
{
	struct umem_attr uma = {.uma_id = UMEM_CLASS_VMEM};
	struct mt_ctx   *ctx;
	int              rc;

	D_ALLOC_PTR(ctx);
	assert_non_null(ctx);
	rc =
	    dbtree_create_inplace(DBTREE_CLASS_UV, 0, 4, &uma, &ctx->mt_queue_root, &ctx->mt_queue);
	assert_rc_equal(rc, 0);
	rc = dbtree_create_inplace(DBTREE_CLASS_UV, 0, 4, &uma, &ctx->mt_slot_root, &ctx->mt_slots);
	assert_rc_equal(rc, 0);
	rc = dbtree_create_inplace(DBTREE_CLASS_UV, 0, 4, &uma, &ctx->mt_send_root, &ctx->mt_send);
	assert_rc_equal(rc, 0);
	uuid_generate(ctx->mt_cont);
	daos_fail_loc_set(0);
	*state = ctx;
	return 0;
}

/** dbtree_iterate_cb_t: the trees of the targets of a container, and of their objects. */
static int
mt_send_cont_destroy_cb(daos_handle_t ih, d_iov_t *key_iov, d_iov_t *val_iov, void *data)
{
	struct tree_cache_root *root = val_iov->iov_buf;

	return obj_tree_destroy(root->tcr_root_hdl);
}

/*
 * The tree of the objects to send has one level more than the other two: container, target,
 * objects. obj_tree_destroy() destroys two.
 */
static void
mt_send_destroy(daos_handle_t toh)
{
	int rc;

	rc = dbtree_iterate(toh, DAOS_INTENT_PUNCH, false, mt_send_cont_destroy_cb, NULL);
	assert_rc_equal(rc, 0);
	rc = dbtree_destroy(toh, NULL);
	assert_rc_equal(rc, 0);
}

static int
mt_teardown(void **state)
{
	struct mt_ctx *ctx = *state;

	daos_fail_loc_set(0);
	obj_tree_destroy(ctx->mt_queue);
	obj_tree_destroy(ctx->mt_slots);
	mt_send_destroy(ctx->mt_send);
	D_FREE(ctx);
	return 0;
}

/* A report of object \a i arrives. */
static int
mt_arrive(struct mt_ctx *ctx, int i, struct migrate_obj_val *val, enum obj_migrate_arrive *arrive,
	  struct migrate_obj_val *first)
{
	struct migrate_obj_val found;
	int                    rc;

	rc = obj_slot_arrive(ctx->mt_queue, ctx->mt_slots, ctx->mt_cont, mt_oid(i), val,
			     first != NULL ? first : &found, arrive);
	if (rc == 0)
		ctx->mt_queued_val[i] = *val;
	return rc;
}

/* Where object \a i is: -1 if it has no slot, else the state of its slot. */
static int
mt_slot_state(struct mt_ctx *ctx, int i, struct migrate_obj_val *val)
{
	struct migrate_obj_val found;
	d_iov_t                iov;
	int                    rc;

	d_iov_set(&iov, &found, sizeof(found));
	rc = obj_tree_lookup(ctx->mt_slots, ctx->mt_cont, mt_oid(i), &iov);
	if (rc == -DER_NONEXIST)
		return -1;
	assert_rc_equal(rc, 0);
	if (val != NULL)
		*val = found;
	return found.state;
}

static bool
mt_queued(struct mt_ctx *ctx, int i)
{
	struct migrate_obj_val found;
	d_iov_t                iov;
	int                    rc;

	d_iov_set(&iov, &found, sizeof(found));
	rc = obj_tree_lookup(ctx->mt_queue, ctx->mt_cont, mt_oid(i), &iov);
	if (rc == 0)
		assert_int_equal(found.state, OMS_QUEUED);
	else
		assert_rc_equal(rc, -DER_NONEXIST);
	return rc == 0;
}

/* obj_slot_start_cb_t: what migrate_object() is in the engine. */
static int
mt_start(daos_unit_oid_t oid, const struct migrate_obj_val *val, void *arg)
{
	struct mt_ctx *ctx = arg;
	int            i   = mt_oid_idx(oid);

	ctx->mt_starts[i]++;
	/*
	 * What was queued, field by field, though the record of the queue it was read from is
	 * deleted. Memory which was freed does not always change, so that the values are
	 * right is not enough: it is not the record of the queue which is given, see below.
	 */
	assert_true(val->epoch == ctx->mt_queued_val[i].epoch);
	assert_true(val->punched_epoch == ctx->mt_queued_val[i].punched_epoch);
	assert_int_equal(val->shard, ctx->mt_queued_val[i].shard);
	assert_int_equal(val->tgt_idx, ctx->mt_queued_val[i].tgt_idx);
	/* And not the record itself: that one is gone. */
	assert_ptr_not_equal(val, ctx->mt_tree_val);
	/* The object has left the queue and is in its slot before anything can yield. */
	assert_false(mt_queued(ctx, i));
	ctx->mt_state_in_start = mt_slot_state(ctx, i, NULL);
	/* The start waits for resources and yields: the source sends the report again. */
	if (ctx->mt_resend)
		ctx->mt_resend_rc =
		    mt_arrive(ctx, i, &ctx->mt_resend_val, &ctx->mt_resend_arrive, NULL);
	return ctx->mt_start_rc;
}

struct mt_iter {
	struct mt_ctx *mi_ctx;
	int            mi_rc;
	int            mi_started;
};

/* As migrate_obj_iter_cb(). */
static int
mt_iter_cb(daos_handle_t ih, d_iov_t *key_iov, d_iov_t *val_iov, void *data)
{
	struct mt_iter *mi  = data;
	daos_unit_oid_t oid = *(daos_unit_oid_t *)key_iov->iov_buf;
	bool            started;
	int             rc;

	/* The value in the tree, not a copy of it: the dispatch deletes the record. */
	mi->mi_ctx->mt_tree_val = val_iov->iov_buf;
	rc = obj_slot_dispatch(ih, mi->mi_ctx->mt_slots, mi->mi_ctx->mt_cont, oid, val_iov->iov_buf,
			       mt_start, mi->mi_ctx, &started);
	if (started)
		mi->mi_started++;
	if (rc != 0) {
		mi->mi_rc = rc;
		return rc;
	}
	rc = dbtree_iter_probe(ih, BTR_PROBE_FIRST, DAOS_INTENT_MIGRATION, NULL, NULL);
	return rc == -DER_NONEXIST ? 1 : rc;
}

/*
 * Dispatch the queue of the container, as the migration ULT does. Returns the error the task
 * fails with, and in \a started how many migrations were started.
 */
static int
mt_dispatch(struct mt_ctx *ctx, int *started)
{
	struct tree_cache_root *root;
	struct mt_iter          mi = {.mi_ctx = ctx};
	d_iov_t                 key;
	d_iov_t                 val;
	int                     rc;

	d_iov_set(&key, ctx->mt_cont, sizeof(uuid_t));
	d_iov_set(&val, NULL, 0);
	rc = dbtree_lookup(ctx->mt_queue, &key, &val);
	assert_rc_equal(rc, 0);
	root = val.iov_buf;
	rc   = dbtree_iterate(root->tcr_root_hdl, DAOS_INTENT_MIGRATION, false, mt_iter_cb, &mi);
	if (started != NULL)
		*started = mi.mi_started;
	if (mi.mi_rc != 0)
		return mi.mi_rc;
	return rc > 0 ? 0 : rc;
}

/*
 * The source sends its report again while the start of the object yields, and after it: the
 * object is started once.
 */
static void
mt_resend(void **state)
{
	struct mt_ctx          *ctx = *state;
	struct migrate_obj_val  val = mt_val(0);
	enum obj_migrate_arrive arrive;
	int                     started;

	assert_rc_equal(mt_arrive(ctx, 0, &val, &arrive, NULL), 0);
	assert_int_equal(arrive, OMA_QUEUE);
	assert_true(mt_queued(ctx, 0));
	assert_int_equal(mt_slot_state(ctx, 0, NULL), -1);
	/* Again before it is taken from the queue. */
	assert_rc_equal(mt_arrive(ctx, 0, &val, &arrive, NULL), -DER_EXIST);
	assert_int_equal(arrive, OMA_DUP);

	ctx->mt_resend     = true;
	ctx->mt_resend_val = val;
	assert_rc_equal(mt_dispatch(ctx, &started), 0);
	assert_int_equal(started, 1);
	assert_int_equal(ctx->mt_starts[0], 1);
	/* While it was being started: in its slot, so not queued a second time. */
	assert_int_equal(ctx->mt_state_in_start, OMS_DISPATCHING);
	assert_rc_equal(ctx->mt_resend_rc, -DER_EXIST);
	assert_int_equal(ctx->mt_resend_arrive, OMA_DUP);
	assert_false(mt_queued(ctx, 0));
	assert_int_equal(mt_slot_state(ctx, 0, NULL), OMS_ACCEPTED);

	/* After it was started; a second pass over the queue starts nothing. */
	assert_rc_equal(mt_arrive(ctx, 0, &val, &arrive, NULL), -DER_EXIST);
	assert_int_equal(arrive, OMA_DUP);
	assert_false(mt_queued(ctx, 0));
	assert_int_equal(ctx->mt_starts[0], 1);

	/* Another object is not held back by it. */
	ctx->mt_resend = false;
	assert_rc_equal(mt_arrive(ctx, 1, &val, &arrive, NULL), 0);
	assert_rc_equal(mt_dispatch(ctx, &started), 0);
	assert_int_equal(started, 1);
	assert_int_equal(ctx->mt_starts[0], 1);
	assert_int_equal(ctx->mt_starts[1], 1);
}

/* The start fails (e.g. the ULT cannot be created): the task fails, nothing is queued again. */
static void
mt_start_fails(void **state)
{
	struct mt_ctx          *ctx = *state;
	struct migrate_obj_val  val = mt_val(0);
	enum obj_migrate_arrive arrive;
	int                     started;

	assert_rc_equal(mt_arrive(ctx, 0, &val, &arrive, NULL), 0);
	ctx->mt_start_rc = -DER_NOMEM;
	assert_rc_equal(mt_dispatch(ctx, &started), -DER_NOMEM);
	assert_int_equal(started, 1);
	assert_int_equal(ctx->mt_starts[0], 1);
	assert_false(mt_queued(ctx, 0));
	assert_int_equal(mt_slot_state(ctx, 0, NULL), OMS_FAILED);

	/* The report again: told that it failed, not queued, not started. */
	ctx->mt_start_rc = 0;
	assert_rc_equal(mt_arrive(ctx, 0, &val, &arrive, NULL), -DER_EXIST);
	assert_int_equal(arrive, OMA_FAILED);
	assert_false(mt_queued(ctx, 0));
	assert_int_equal(ctx->mt_starts[0], 1);
	/* A failed slot stays failed. */
	assert_rc_equal(obj_slot_set(ctx->mt_slots, ctx->mt_cont, mt_oid(0), OMS_ACCEPTED),
			-DER_NO_PERM);
	assert_int_equal(mt_slot_state(ctx, 0, NULL), OMS_FAILED);
}

/* The trees fail: the error is the error of the task, and no object is started twice. */
static void
mt_tree_errors(void **state)
{
	struct mt_ctx          *ctx = *state;
	struct migrate_obj_val  val = mt_val(0);
	enum obj_migrate_arrive arrive;
	int                     started;

#if !FAULT_INJECTION
	skip();
#endif
	/* No slot: not taken from the queue, not started. */
	assert_rc_equal(mt_arrive(ctx, 0, &val, &arrive, NULL), 0);
	daos_fail_loc_set(DAOS_OBJ_SLOT_INSERT_FAIL | DAOS_FAIL_ONCE);
	assert_rc_equal(mt_dispatch(ctx, &started), -DER_NOMEM);
	assert_int_equal(started, 0);
	assert_int_equal(ctx->mt_starts[0], 0);
	assert_true(mt_queued(ctx, 0));
	assert_int_equal(mt_slot_state(ctx, 0, NULL), -1);
	/* Nothing was lost: the next pass starts it, once. */
	assert_rc_equal(mt_dispatch(ctx, &started), 0);
	assert_int_equal(ctx->mt_starts[0], 1);

	/* It cannot be taken from the queue: it has its slot, and is not started. */
	assert_rc_equal(mt_arrive(ctx, 1, &val, &arrive, NULL), 0);
	daos_fail_loc_set(DAOS_OBJ_SLOT_DELETE_FAIL | DAOS_FAIL_ONCE);
	assert_rc_equal(mt_dispatch(ctx, &started), -DER_NOMEM);
	assert_int_equal(started, 0);
	assert_int_equal(ctx->mt_starts[1], 0);
	assert_true(mt_queued(ctx, 1));
	assert_int_equal(mt_slot_state(ctx, 1, NULL), OMS_DISPATCHING);
	/* A report of it is not queued; a pass which finds it with its slot starts nothing. */
	assert_rc_equal(mt_arrive(ctx, 1, &val, &arrive, NULL), -DER_EXIST);
	assert_int_equal(arrive, OMA_DUP);
	assert_rc_equal(mt_dispatch(ctx, &started), 0);
	assert_int_equal(started, 0);
	assert_int_equal(ctx->mt_starts[1], 0);
	assert_false(mt_queued(ctx, 1));

	/*
	 * The lookup of the last level of the tree fails when a report is queued: the report
	 * is not taken for a new one and added, it is an error; nothing is queued.
	 */
	daos_fail_value_set(1);
	daos_fail_loc_set(DAOS_OBJ_SLOT_LOOKUP_FAIL | DAOS_FAIL_ONCE);
	assert_rc_equal(mt_arrive(ctx, 3, &val, &arrive, NULL), -DER_NOMEM);
	daos_fail_value_set(0);
	daos_fail_loc_set(0);
	assert_false(mt_queued(ctx, 3));
	assert_int_equal(mt_slot_state(ctx, 3, NULL), -1);
	assert_int_equal(ctx->mt_starts[3], 0);

	/* The slot cannot be read after the start: started once, and the task fails. */
	assert_rc_equal(mt_arrive(ctx, 2, &val, &arrive, NULL), 0);
	daos_fail_loc_set(DAOS_OBJ_SLOT_LOOKUP_FAIL | DAOS_FAIL_ONCE);
	assert_rc_equal(mt_dispatch(ctx, &started), -DER_NOMEM);
	assert_int_equal(started, 1);
	assert_int_equal(ctx->mt_starts[2], 1);
	assert_false(mt_queued(ctx, 2));
	assert_int_equal(mt_slot_state(ctx, 2, NULL), OMS_DISPATCHING);
	assert_rc_equal(mt_arrive(ctx, 2, &val, &arrive, NULL), -DER_EXIST);
	assert_int_equal(ctx->mt_starts[2], 1);
}

/*
 * Two reports of one object which do not ask for the same work, in both orders. The second
 * one arrives while the first is queued (the same batch), while the first is being started,
 * or after it was started (another batch, another source, the local path: all of them come
 * through the same function). The first one is used, the other is counted, one start.
 */
static void
mt_conflict(void **state)
{
	struct mt_ctx          *ctx = *state;
	enum obj_migrate_arrive arrive;
	struct migrate_obj_val  first;
	struct migrate_obj_val  slot;
	int                     order;
	int                     when;
	int                     i = 0;

	for (order = 0; order < 2; order++) {
		struct migrate_obj_val a = mt_val(order == 0 ? 0 : 500);
		struct migrate_obj_val b = mt_val(order == 0 ? 500 : 0);

		for (when = 0; when < 3; when++, i++) {
			memset(ctx->mt_starts, 0, sizeof(ctx->mt_starts));
			ctx->mt_resend = false;
			assert_rc_equal(mt_arrive(ctx, i % MT_OBJ_NR, &a, &arrive, NULL), 0);

			if (when == 0) {
				/* Both in the queue. */
				assert_rc_equal(mt_arrive(ctx, i % MT_OBJ_NR, &b, &arrive, &first),
						-DER_EXIST);
				assert_int_equal(arrive, OMA_DUP_CONFLICT);
				assert_int_equal(first.state, OMS_QUEUED);
			} else if (when == 1) {
				ctx->mt_resend     = true;
				ctx->mt_resend_val = b;
			}
			assert_rc_equal(mt_dispatch(ctx, NULL), 0);
			if (when == 1) {
				assert_rc_equal(ctx->mt_resend_rc, -DER_EXIST);
				assert_int_equal(ctx->mt_resend_arrive, OMA_DUP_CONFLICT);
			} else if (when == 2) {
				assert_rc_equal(mt_arrive(ctx, i % MT_OBJ_NR, &b, &arrive, &first),
						-DER_EXIST);
				assert_int_equal(arrive, OMA_DUP_CONFLICT);
				assert_int_equal(first.state, OMS_ACCEPTED);
			}

			/* Started once, with the report which came first. */
			assert_int_equal(ctx->mt_starts[i % MT_OBJ_NR], 1);
			assert_int_equal(mt_slot_state(ctx, i % MT_OBJ_NR, &slot), OMS_ACCEPTED);
			assert_int_equal(slot.epoch, a.epoch);
			assert_int_equal(slot.punched_epoch, a.punched_epoch);
			assert_false(mt_queued(ctx, i % MT_OBJ_NR));
			/* The same work again is not a conflict. */
			assert_rc_equal(mt_arrive(ctx, i % MT_OBJ_NR, &a, &arrive, NULL),
					-DER_EXIST);
			assert_int_equal(arrive, OMA_DUP);

			if (i % MT_OBJ_NR == MT_OBJ_NR - 1) {
				/* New trees for the next objects. */
				mt_teardown(state);
				mt_setup(state);
				ctx = *state;
			}
		}
	}
}

/* The scan: the tree of the objects to send keeps the first report of an object. */
static void
mt_sender(void **state)
{
	struct mt_ctx            *ctx     = *state;
	struct obj_migrate_report visible = {.omr_eph = 100, .omr_shard = 1};
	struct obj_migrate_report later   = {.omr_eph = 200, .omr_shard = 1};
	struct obj_migrate_report covered = {.omr_punched_eph = 500, .omr_shard = 1};
	struct obj_migrate_report first;
	bool                      conflict;
	int                       order;

	for (order = 0; order < 2; order++) {
		struct obj_migrate_report *a   = order == 0 ? &visible : &covered;
		struct obj_migrate_report *b   = order == 0 ? &covered : &visible;
		daos_unit_oid_t            oid = mt_oid(order);

		assert_rc_equal(
		    obj_report_insert(ctx->mt_send, ctx->mt_cont, 3, oid, a, &first, &conflict), 0);
		assert_false(conflict);
		/* The same report again. */
		assert_rc_equal(
		    obj_report_insert(ctx->mt_send, ctx->mt_cont, 3, oid, a, &first, &conflict),
		    -DER_EXIST);
		assert_false(conflict);
		/* Of another meaning: not added, the first one stays, and it is told. */
		assert_rc_equal(
		    obj_report_insert(ctx->mt_send, ctx->mt_cont, 3, oid, b, &first, &conflict),
		    -DER_EXIST);
		assert_true(conflict);
		assert_memory_equal(&first, a, sizeof(first));
		/* Still the first one after that. */
		assert_rc_equal(
		    obj_report_insert(ctx->mt_send, ctx->mt_cont, 3, oid, a, &first, &conflict),
		    -DER_EXIST);
		assert_false(conflict);
		assert_memory_equal(&first, a, sizeof(first));

		/* The same object for another target is another entry. */
		assert_rc_equal(
		    obj_report_insert(ctx->mt_send, ctx->mt_cont, 4, oid, b, &first, &conflict), 0);
	}

	/* A visible object seen at another epoch asks for the same work. */
	assert_rc_equal(
	    obj_report_insert(ctx->mt_send, ctx->mt_cont, 3, mt_oid(0), &later, &first, &conflict),
	    -DER_EXIST);
	assert_false(conflict);
}

#define MT_TEST(name, func) {name, func, mt_setup, mt_teardown}

static const struct CMUnitTest mt_tests[] = {
    MT_TEST("a report which is sent again while its object is started", mt_resend),
    MT_TEST("a start which fails", mt_start_fails),
    MT_TEST("trees which fail", mt_tree_errors),
    MT_TEST("two reports of other work, both orders, three moments", mt_conflict),
    MT_TEST("the tree of the scan keeps the first report", mt_sender),
};

int
main(void)
{
	int rc;

	rc = daos_debug_init(DAOS_LOG_DEFAULT);
	if (rc != 0)
		return rc;
	rc = daos_fail_init();
	if (rc != 0)
		return rc;

	/* The tree classes of the engine, see dss_register_dbtree_classes(). */
	rc = dbtree_class_register(DBTREE_CLASS_IFV, BTR_FEAT_UINT_KEY | BTR_FEAT_DIRECT_KEY,
				   &dbtree_ifv_ops);
	if (rc == 0)
		rc = dbtree_class_register(DBTREE_CLASS_NV, BTR_FEAT_DIRECT_KEY, &dbtree_nv_ops);
	if (rc == 0)
		rc = dbtree_class_register(DBTREE_CLASS_UV, 0 /* feats */, &dbtree_uv_ops);
	if (rc != 0)
		return rc;

	rc = cmocka_run_group_tests_name("obj_migrate_tree", mt_tests, NULL, NULL);
	daos_fail_fini();
	daos_debug_fini();

	return rc;
}
