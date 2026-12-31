/**
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
/**
 * Unit tests of what the pool service remembers of reintegrations which did not complete
 * (../srv_recov.c). The pool map is changed by ds_pool_map_tgts_update(), as the pool
 * service does.
 */
#define D_LOGFAC DD_FAC(tests)

#include <stdarg.h>
#include <stddef.h>
#include <setjmp.h>
#include <cmocka.h>

#include <daos/common.h>
#include <daos/pool_map.h>
#include <daos_prop.h>
#include <daos/tests_lib.h>
#include "../rpc.h"
#include "../srv_pool_map.h"
#include "../srv_incr_win.h"
#include "../srv_recov.h"

#define RC_RANK_NR 4
#define RC_TGT_NR  2

/*
 * RC_RANK_NR nodes of one rank and RC_TGT_NR targets each, all UPIN. The targets of rank r
 * have the IDs r * RC_TGT_NR + i, or, if \a reversed, those of rank RC_RANK_NR - 1 - r: as in
 * a pool which was extended, the walk of the targets by fault domain is not by ID then.
 */
static struct pool_map *
rc_map_create_ids(bool reversed)
{
	struct pool_component *comps;
	struct pool_component *comp;
	struct pool_buf       *buf;
	struct pool_map       *map;
	int                    nr = RC_RANK_NR * 2 + RC_RANK_NR * RC_TGT_NR;
	int                    i;
	int                    rc;

	D_ALLOC_ARRAY(comps, nr);
	assert_non_null(comps);
	comp = comps;
	for (i = 0; i < RC_RANK_NR * 2; i++, comp++) {
		comp->co_type   = i >= RC_RANK_NR ? PO_COMP_TP_RANK : PO_COMP_TP_NODE;
		comp->co_status = PO_COMP_ST_UPIN;
		comp->co_id     = i % RC_RANK_NR;
		comp->co_rank   = i % RC_RANK_NR;
		comp->co_ver    = 1;
		comp->co_nr     = i < RC_RANK_NR ? 1 : RC_TGT_NR;
	}
	for (i = 0; i < RC_RANK_NR * RC_TGT_NR; i++, comp++) {
		comp->co_type   = PO_COMP_TP_TARGET;
		comp->co_status = PO_COMP_ST_UPIN;
		comp->co_id =
		    reversed ? (RC_RANK_NR - 1 - i / RC_TGT_NR) * RC_TGT_NR + i % RC_TGT_NR : i;
		comp->co_rank  = i / RC_TGT_NR;
		comp->co_index = i % RC_TGT_NR;
		comp->co_ver   = 1;
		comp->co_fseq  = 1;
		comp->co_nr    = 1;
	}

	buf = pool_buf_alloc(nr);
	assert_non_null(buf);
	rc = pool_buf_attach(buf, comps, nr);
	assert_rc_equal(rc, 0);
	D_FREE(comps);
	rc = pool_map_create(buf, 1, &map);
	assert_rc_equal(rc, 0);
	pool_buf_free(buf);

	return map;
}

static struct pool_map *
rc_map_create(void)
{
	return rc_map_create_ids(false);
}

/* Change the targets of \a rank as the pool service does. */
static void
rc_op(struct pool_map *map, int opc, uint32_t rank)
{
	struct pool_target_id      ptis[RC_TGT_NR];
	struct pool_target_id_list list = {.pti_ids = ptis, .pti_number = RC_TGT_NR};
	uuid_t                     uuid = {0};
	uint32_t                   ver  = pool_map_get_version(map);
	int                        i;
	int                        rc;

	for (i = 0; i < RC_TGT_NR; i++)
		ptis[i].pti_id = rank * RC_TGT_NR + i;
	rc = ds_pool_map_tgts_update(uuid, map, &list, opc,
				     opc == MAP_EXCLUDE || opc == MAP_FINISH_REBUILD, NULL, false);
	assert_rc_equal(rc, 0);
	assert_true(pool_map_get_version(map) > ver);
}

static uint32_t
rc_in_ver(struct pool_map *map, uint32_t id)
{
	struct pool_target *tgt;

	assert_int_equal(pool_map_find_target(map, id, &tgt), 1);
	return tgt->ta_comp.co_in_ver;
}

static uint32_t
rc_status(struct pool_map *map, uint32_t id)
{
	struct pool_target *tgt;

	assert_int_equal(pool_map_find_target(map, id, &tgt), 1);
	return tgt->ta_comp.co_status;
}

/* Encode \a rec and decode the value again, in place of \a rec. */
static void
rc_reload(struct pool_recov **recp, uint32_t map_ver)
{
	void  *val;
	size_t len;
	int    rc;

	rc = pool_recov_encode(*recp, map_ver, &val, &len);
	assert_rc_equal(rc, 0);
	if (pool_recov_is_empty(*recp))
		assert_null(val);
	else
		assert_non_null(val);
	pool_recov_free(*recp);
	*recp = NULL;
	rc    = pool_recov_decode(val, len, map_ver, recp);
	assert_rc_equal(rc, 0);
	assert_false((*recp)->pr_dirty);
	if (val != NULL)
		assert_int_equal((*recp)->pr_map_ver, map_ver);
	D_FREE(val);
}

/* No value is a record of nothing, and a record of nothing has no value. */
static void
rc_empty(void **state)
{
	struct pool_recov *rec = NULL;
	void              *val;
	size_t             len;

	assert_rc_equal(pool_recov_decode(NULL, 0, UINT32_MAX, &rec), 0);
	assert_int_equal(rec->pr_owe_nr, 0);
	assert_int_equal(rec->pr_closed_nr, 0);
	assert_false(pool_recov_owes(rec, 0));
	assert_false(pool_recov_closed(rec, 0, 1));
	assert_rc_equal(pool_recov_encode(rec, 7, &val, &len), 0);
	assert_null(val);
	assert_int_equal(len, 0);

	/* Paying a debt which is not there changes nothing. */
	pool_recov_owe_del(rec, 3);
	assert_false(rec->pr_dirty);
	pool_recov_free(rec);
}

/* The debts: kept in order, each target once, through the value. */
static void
rc_owe(void **state)
{
	static const uint32_t ids[]  = {5, 1, 9, 5, 0, 9};
	static const uint32_t want[] = {0, 1, 5, 9};
	struct pool_recov    *rec    = NULL;
	int                   i;

	assert_rc_equal(pool_recov_decode(NULL, 0, UINT32_MAX, &rec), 0);
	for (i = 0; i < ARRAY_SIZE(ids); i++)
		assert_rc_equal(pool_recov_owe_add(rec, ids[i]), 0);
	assert_true(rec->pr_dirty);

	rc_reload(&rec, 12);
	assert_int_equal(rec->pr_owe_nr, ARRAY_SIZE(want));
	for (i = 0; i < ARRAY_SIZE(want); i++) {
		assert_int_equal(rec->pr_owe[i], want[i]);
		assert_true(pool_recov_owes(rec, want[i]));
	}
	assert_false(pool_recov_owes(rec, 2));

	/*
	 * The same debt again changes nothing of who owes, but it is a debt which was made:
	 * who compares the sequence of the debts sees it.
	 */
	assert_int_equal(rec->pr_debt_seq, ARRAY_SIZE(ids));
	assert_rc_equal(pool_recov_owe_add(rec, 5), 0);
	assert_true(rec->pr_dirty);
	assert_int_equal(rec->pr_owe_nr, ARRAY_SIZE(want));
	assert_int_equal(rec->pr_debt_seq, ARRAY_SIZE(ids) + 1);

	pool_recov_owe_del(rec, 1);
	pool_recov_owe_del(rec, 9);
	assert_true(rec->pr_dirty);
	rc_reload(&rec, 13);
	assert_int_equal(rec->pr_owe_nr, 2);
	assert_int_equal(rec->pr_owe[0], 0);
	assert_int_equal(rec->pr_owe[1], 5);

	pool_recov_owe_del(rec, 0);
	pool_recov_owe_del(rec, 5);
	/* All paid: nobody owes, and it is still a record: debts were made in this pool. */
	assert_false(pool_recov_is_empty(rec));
	rc_reload(&rec, 14);
	assert_int_equal(rec->pr_owe_nr, 0);
	assert_int_equal(rec->pr_debt_seq, ARRAY_SIZE(ids) + 1);
	pool_recov_free(rec);
}

/* Values which pool_recov_encode() does not write are refused. */
static void
rc_decode_bad(void **state)
{
	struct pool_recov       *rec = NULL;
	struct pool_recov_hdr   *hdr;
	uint32_t                *owe;
	struct pool_recov_round *closed;
	void                    *val;
	void                    *bad;
	size_t                   len;

	assert_rc_equal(pool_recov_decode(NULL, 0, UINT32_MAX, &rec), 0);
	assert_rc_equal(pool_recov_owe_add(rec, 3), 0);
	assert_rc_equal(pool_recov_owe_add(rec, 4), 0);
	assert_rc_equal(pool_recov_close(rec, 6, 20), 0);
	assert_rc_equal(pool_recov_close(rec, 6, 30), 0);
	assert_rc_equal(pool_recov_encode(rec, 40, &val, &len), 0);
	pool_recov_free(rec);
	rec = NULL;
	assert_rc_equal(pool_recov_decode(val, len, 40, &rec), 0);
	pool_recov_free(rec);
	rec = NULL;
	/* written with a pool map which is later than the one it is read with */
	assert_rc_equal(pool_recov_decode(val, len, 39, &rec), -DER_INVAL);
	assert_null(rec);

	D_ALLOC(bad, len + 8);
	assert_non_null(bad);
	hdr    = bad;
	owe    = (uint32_t *)(hdr + 1);
	closed = (struct pool_recov_round *)(owe + 2);

#define RC_BAD(change, expect)                                                                     \
	do {                                                                                       \
		size_t blen = len;                                                                 \
                                                                                                   \
		memcpy(bad, val, len);                                                             \
		change;                                                                            \
		assert_rc_equal(pool_recov_decode(bad, blen, 40, &rec), expect);                   \
		assert_null(rec);                                                                  \
	} while (0)

	RC_BAD(blen = sizeof(*hdr) - 1, -DER_INVAL);
	RC_BAD(hdr->prh_layout = POOL_RECOV_LAYOUT + 1, -DER_NOTSUPPORTED);
	RC_BAD(hdr->prh_layout = 0, -DER_NOTSUPPORTED);
	RC_BAD(blen = len - 1, -DER_INVAL);
	RC_BAD(blen = len + 8, -DER_INVAL);
	RC_BAD(hdr->prh_owe_nr = 3, -DER_INVAL);
	RC_BAD(hdr->prh_owe_nr = UINT32_MAX, -DER_INVAL);
	RC_BAD(hdr->prh_closed_nr = UINT32_MAX, -DER_INVAL);
	/* a target which owes twice, and debts which are not in order */
	RC_BAD(owe[1] = owe[0], -DER_INVAL);
	RC_BAD(owe[0] = 5, -DER_INVAL);
	/* a round twice, and rounds which are not in order */
	RC_BAD(closed[1] = closed[0], -DER_INVAL);
	RC_BAD(closed[1].prr_id = 5, -DER_INVAL);
	RC_BAD(closed[1].prr_in_ver = 10, -DER_INVAL);
	/* a round which began at no version, or after the value was written */
	RC_BAD(closed[0].prr_in_ver = 0, -DER_INVAL);
	RC_BAD(closed[1].prr_in_ver = 41, -DER_INVAL);
	RC_BAD(hdr->prh_map_ver = 29, -DER_INVAL);
	/* a record of nothing is not written */
	RC_BAD((hdr->prh_owe_nr = 0, hdr->prh_closed_nr = 0, hdr->prh_debt_seq = 0,
		blen = sizeof(*hdr)),
	       -DER_INVAL);
	/* since the pool was put in debt as a whole nobody is listed as owing */
	RC_BAD((hdr->prh_dirty_gen = 1), -DER_INVAL);
	/* nobody paid a debt of the whole pool which was never made */
	RC_BAD((hdr->prh_paid_nr = 1, blen = len + 8), -DER_INVAL);
	/* each debt of the whole pool is a debt which was made */
	RC_BAD((hdr->prh_owe_nr = 0, hdr->prh_closed_nr = 0, hdr->prh_dirty_gen = 3,
		blen = sizeof(*hdr)),
	       -DER_INVAL);

	D_FREE(bad);
	D_FREE(val);
}

/* A closed round is kept while its target is UP in that round, and forgotten after. */
static void
rc_closed(void **state)
{
	struct pool_map   *map = rc_map_create();
	struct pool_recov *rec = NULL;
	uint32_t           in2;
	uint32_t           in3;

	assert_rc_equal(pool_recov_decode(NULL, 0, UINT32_MAX, &rec), 0);
	rc_op(map, MAP_EXCLUDE, 1);
	rc_op(map, MAP_REINT, 1);
	assert_int_equal(rc_status(map, 2), PO_COMP_ST_UP);
	in2 = rc_in_ver(map, 2);
	in3 = rc_in_ver(map, 3);

	assert_rc_equal(pool_recov_close(rec, 3, in3), 0);
	assert_rc_equal(pool_recov_close(rec, 2, in2), 0);
	assert_rc_equal(pool_recov_close(rec, 2, in2), 0);
	rc_reload(&rec, pool_map_get_version(map));
	assert_int_equal(rec->pr_closed_nr, 2);
	assert_true(pool_recov_closed(rec, 2, in2));
	assert_true(pool_recov_closed(rec, 3, in3));
	/* Another round of the same target is not closed. */
	assert_false(pool_recov_closed(rec, 2, in2 + 100));
	assert_false(pool_recov_closed(rec, 4, in2));

	/* Both are UP in their round: nothing is forgotten. */
	pool_recov_prune(rec, map);
	assert_false(rec->pr_dirty);
	assert_int_equal(rec->pr_closed_nr, 2);

	/* Reverted: the round is over. */
	rc_op(map, MAP_REVERT_REBUILD, 1);
	assert_int_not_equal(rc_status(map, 2), PO_COMP_ST_UP);
	pool_recov_prune(rec, map);
	assert_true(rec->pr_dirty);
	assert_int_equal(rec->pr_closed_nr, 0);
	rc_reload(&rec, pool_map_get_version(map));

	/* UP again is another round: the old one stays over, a new one can be closed. */
	rc_op(map, MAP_REINT, 1);
	assert_true(rc_in_ver(map, 2) > in2);
	assert_false(pool_recov_closed(rec, 2, rc_in_ver(map, 2)));
	assert_rc_equal(pool_recov_close(rec, 2, in2), 0);
	assert_rc_equal(pool_recov_close(rec, 2, rc_in_ver(map, 2)), 0);
	/* a target the pool map does not have */
	assert_rc_equal(pool_recov_close(rec, 1000, 5), 0);
	pool_recov_prune(rec, map);
	assert_int_equal(rec->pr_closed_nr, 1);
	assert_true(pool_recov_closed(rec, 2, rc_in_ver(map, 2)));

	/* Completed: over as well. */
	rc_op(map, MAP_FINISH_REBUILD, 1);
	assert_int_equal(rc_status(map, 2), PO_COMP_ST_UPIN);
	pool_recov_prune(rec, map);
	assert_int_equal(rec->pr_closed_nr, 0);

	pool_recov_free(rec);
	pool_map_decref(map);
}

/* A debt is paid by the target which the reintegration has just changed to UP. */
static void
rc_paid(void **state)
{
	static const uint32_t ids[] = {2, 3, 4, 5, 6};
	struct pool_map      *map   = rc_map_create();
	struct pool_recov    *rec   = NULL;
	uint32_t              before;
	int                   i;

	assert_rc_equal(pool_recov_decode(NULL, 0, UINT32_MAX, &rec), 0);
	for (i = 0; i < ARRAY_SIZE(ids); i++)
		assert_rc_equal(pool_recov_owe_add(rec, ids[i]), 0);

	rc_op(map, MAP_EXCLUDE, 1);
	rc_op(map, MAP_EXCLUDE, 2);
	rc_op(map, MAP_EXCLUDE, 3);
	/* Rank 2 (targets 4 and 5) is UP by an earlier reintegration. */
	rc_op(map, MAP_REINT, 2);
	rc_reload(&rec, pool_map_get_version(map));

	/* This one changes rank 1 (targets 2 and 3) to UP. */
	before = pool_map_get_version(map);
	rc_op(map, MAP_REINT, 1);
	assert_rc_equal(pool_recov_reint_paid(rec, map, before, ids, ARRAY_SIZE(ids), true), 0);
	assert_true(rec->pr_dirty);
	assert_false(pool_recov_owes(rec, 2));
	assert_false(pool_recov_owes(rec, 3));
	/* UP, but not by this change. */
	assert_true(pool_recov_owes(rec, 4));
	assert_true(pool_recov_owes(rec, 5));
	/* In the request, but still excluded. */
	assert_true(pool_recov_owes(rec, 6));
	rc_reload(&rec, pool_map_get_version(map));
	assert_int_equal(rec->pr_owe_nr, 3);

	/* Nothing was changed by it: nothing is paid. */
	assert_rc_equal(
	    pool_recov_reint_paid(rec, map, pool_map_get_version(map), ids, ARRAY_SIZE(ids), true),
	    0);
	assert_false(rec->pr_dirty);

	/* A target which the pool map does not have. */
	before = pool_map_get_version(map);
	assert_rc_equal(pool_recov_owe_add(rec, 1000), 0);
	assert_rc_equal(pool_recov_reint_paid(rec, map, 0, &(uint32_t){1000}, 1, true), 0);
	assert_true(pool_recov_owes(rec, 1000));

	/*
	 * Not isolated: nothing confirms that no old work can modify the targets. A
	 * reintegration in full pays nothing, and leaves a target which did not owe owing.
	 */
	{
		static const uint32_t more[] = {6, 7, 8};
		uint64_t              seq;

		rc_reload(&rec, pool_map_get_version(map));
		assert_true(pool_recov_owes(rec, 6));
		assert_false(pool_recov_owes(rec, 7));
		before = pool_map_get_version(map);
		/* Rank 3 (targets 6 and 7) becomes UP; target 8 is not touched. */
		rc_op(map, MAP_REINT, 3);
		seq = rec->pr_debt_seq;
		assert_rc_equal(
		    pool_recov_reint_paid(rec, map, before, more, ARRAY_SIZE(more), false), 0);
		assert_true(pool_recov_owes(rec, 6));
		assert_true(pool_recov_owes(rec, 7));
		assert_false(pool_recov_owes(rec, 8));
		/* One debt was made, for target 7: who relied on the debts as they were sees it. */
		assert_int_equal(rec->pr_debt_seq, seq + 1);
		assert_true(rec->pr_dirty);
		rc_reload(&rec, pool_map_get_version(map));
		assert_true(pool_recov_owes(rec, 6) && pool_recov_owes(rec, 7));
		/* Again, nothing changes: they owe already. */
		seq = rec->pr_debt_seq;
		assert_rc_equal(
		    pool_recov_reint_paid(rec, map, before, more, ARRAY_SIZE(more), false), 0);
		assert_int_equal(rec->pr_debt_seq, seq);
		assert_false(rec->pr_dirty);
	}

	pool_recov_free(rec);
	pool_map_decref(map);
}

/*
 * The record across the transactions of the pool service. Nothing is kept between two of
 * them but the values and the pool map, as after a change of the leader.
 */
struct rt_ctx {
	struct pool_map *rt_map;
	/* value of the windows */
	void            *rt_win;
	size_t           rt_win_len;
	/* value of the record */
	void            *rt_rec;
	size_t           rt_rec_len;
	/* the reintegration mode is incremental */
	bool             rt_incr_mode;
	/* the leader does not keep the windows: their value is left as it is */
	bool             rt_win_frozen;
	/* the reintegration mode is no_data_sync; data_sync if neither this nor incremental */
	bool             rt_no_sync;
	/* the leader does not run the preparation protocol */
	bool             rt_no_protocol;
	/* the record is in quarantine */
	bool             rt_quar;
	/* of the last transaction: the reintegration kept the data of its targets */
	bool             rt_incr;
	/* of the last transaction: what was done with the value of the record */
	int              rt_action;
	/* nothing confirms that no old work can modify the targets of a reintegration */
	bool             rt_not_isolated;
};

static const struct pool_incr_cfg rt_cfg = {
    .pic_upgraded = true, .pic_jump_map = true, .pic_obj_ver = 1};

#define RT_RANKS(...) (const uint32_t[]){__VA_ARGS__}, ARRAY_SIZE(((const uint32_t[]){__VA_ARGS__}))

static void
rt_init(struct rt_ctx *ctx, bool incr_mode)
{
	memset(ctx, 0, sizeof(*ctx));
	ctx->rt_map       = rc_map_create();
	ctx->rt_incr_mode = incr_mode;
}

static void
rt_fini(struct rt_ctx *ctx)
{
	D_FREE(ctx->rt_win);
	D_FREE(ctx->rt_rec);
	pool_map_decref(ctx->rt_map);
}

/* The record as a transaction reads it; NULL if it cannot be read. */
static struct pool_recov *
rt_load(struct rt_ctx *ctx)
{
	struct pool_recov *rec = NULL;
	bool               unreadable;
	int                rc;

	rc = pool_recov_load(ctx->rt_rec, ctx->rt_rec_len, ctx->rt_quar,
			     pool_map_get_version(ctx->rt_map), &rec, &unreadable);
	assert_rc_equal(rc, 0);
	assert_int_equal(unreadable, rec == NULL);
	return rec;
}

/*
 * Nobody owes, no round is closed: there is no value, or one which only says that debts were
 * made in this pool before.
 */
static void
rt_nothing_owed(struct rt_ctx *ctx)
{
	struct pool_recov *rec = rt_load(ctx);

	assert_int_equal(rec->pr_owe_nr, 0);
	assert_int_equal(rec->pr_closed_nr, 0);
	assert_int_equal(rec->pr_dirty_gen, 0);
	assert_true((ctx->rt_rec == NULL) == (rec->pr_debt_seq == 0));
	pool_recov_free(rec);
}

static bool
rt_owes(struct rt_ctx *ctx, uint32_t id)
{
	struct pool_recov *rec = rt_load(ctx);
	bool               owes;

	/* A record which cannot be read: every target is taken to owe. */
	owes = rec == NULL || pool_recov_owes(rec, id);
	pool_recov_free(rec);
	return owes;
}

/* The number of windows the value has, 0 if there is no value which can be used. */
static uint32_t
rt_win_nr(struct rt_ctx *ctx)
{
	struct pool_incr_stack *stack = NULL;
	uint32_t                nr    = 0;

	if (pool_incr_stack_load(ctx->rt_win, ctx->rt_win_len, ctx->rt_map, &stack) == 0 &&
	    stack != NULL)
		nr = stack->pis_win_nr;
	pool_incr_stack_free(stack);
	return nr;
}

/*
 * One transaction which changes the targets of \a ranks, in the order the pool service does
 * it: read the values, evaluate a reintegration, change the pool map, update the values.
 *
 * \param[in]	paid	a reintegration: its preparation was in full and is confirmed
 *
 * \return	what pool_recov_reint_decide() and pool_recov_map_update() return; if not 0
 *		nothing is changed, as for a transaction which is not committed.
 */
static int
rt_tx(struct rt_ctx *ctx, int opc, const uint32_t *ranks, uint32_t rank_nr, bool paid)
{
	struct pool_target_id      ptis[RC_RANK_NR * RC_TGT_NR];
	uint32_t                   ids[RC_RANK_NR * RC_TGT_NR];
	struct pool_target_id_list list = {.pti_ids = ptis};
	struct pool_recov_rounds   kept;
	struct pool_incr_eval      eval      = {0};
	bool                       evaluated = false;
	struct pool_incr_snap     *snap;
	struct pool_recov         *rec;
	struct pool_buf           *buf;
	struct pool_map           *after;
	enum pool_incr_action      win_action;
	enum pool_recov_action     action;
	void                      *win     = NULL;
	size_t                     win_len = 0;
	void                      *val;
	size_t                     len;
	uuid_t                     uuid = {0};
	uint32_t                   ver  = pool_map_get_version(ctx->rt_map);
	uint32_t                   mode;
	bool                       owes = false;
	bool                       quarantine;
	uint32_t                   i;
	uint32_t                   j;
	int                        rc;

	mode = ctx->rt_incr_mode
		   ? DAOS_REINT_MODE_INCREMENTAL
		   : (ctx->rt_no_sync ? DAOS_REINT_MODE_NO_DATA_SYNC : DAOS_REINT_MODE_DATA_SYNC);

	for (i = 0; i < rank_nr; i++) {
		for (j = 0; j < RC_TGT_NR; j++) {
			ids[list.pti_number]           = ranks[i] * RC_TGT_NR + j;
			ptis[list.pti_number++].pti_id = ranks[i] * RC_TGT_NR + j;
		}
	}

	/* Before the change. */
	rec = rt_load(ctx);
	rc  = pool_recov_kept_rounds(ctx->rt_map, ctx->rt_win, ctx->rt_win_len, ctx->rt_incr_mode,
				     rec, &kept);
	assert_rc_equal(rc, 0);
	rc = pool_incr_snap_create(ctx->rt_map, false, &snap);
	assert_rc_equal(rc, 0);

	if (opc == MAP_REINT) {
		/* The decision of the pool service. */
		rc = pool_recov_reint_decide(rec, ctx->rt_map, ids, list.pti_number, mode,
					     !ctx->rt_no_protocol, &owes);
		if (rc != 0) {
			assert_rc_equal(rc, -DER_NOTSUPPORTED);
			assert_false(owes);
			pool_recov_free(rec);
			pool_recov_rounds_fini(&kept);
			pool_incr_snap_free(snap);
			return rc;
		}
		/* Only a preparation of the protocol which knew of the debt pays. */
		paid = paid && owes && !ctx->rt_no_protocol;
		if (ctx->rt_incr_mode && !ctx->rt_win_frozen) {
			struct pool_incr_stack *stack = NULL;
			int                     load_rc;

			load_rc =
			    pool_incr_stack_load(ctx->rt_win, ctx->rt_win_len, ctx->rt_map, &stack);
			rc = pool_incr_eval(ctx->rt_map, stack, load_rc != 0, &rt_cfg, ids,
					    list.pti_number, &eval);
			assert_rc_equal(rc, 0);
			pool_incr_stack_free(stack);
			evaluated = true;
			/* What the pool service does with that decision. */
			if (owes)
				eval.pie_incr = false;
		}
		ctx->rt_incr = evaluated && eval.pie_incr;
	}

	/* The change, on a pool map of the transaction. */
	rc = pool_buf_extract(ctx->rt_map, &buf);
	assert_rc_equal(rc, 0);
	rc = pool_map_create(buf, ver, &after);
	assert_rc_equal(rc, 0);
	pool_buf_free(buf);
	rc = ds_pool_map_tgts_update(uuid, after, &list, opc,
				     opc == MAP_EXCLUDE || opc == MAP_FINISH_REBUILD, NULL, false);
	assert_rc_equal(rc, 0);
	assert_true(pool_map_get_version(after) > ver);

	win_action = POOL_INCR_KEEP;
	if (ctx->rt_incr_mode && !ctx->rt_win_frozen) {
		rc = pool_incr_map_update(ctx->rt_win, ctx->rt_win_len, snap, after, opc,
					  evaluated ? &eval : NULL, POOL_INCR_WIN_MAX_DEFAULT,
					  &win_action, &win, &win_len);
		assert_rc_equal(rc, 0);
	}

	rc             = pool_recov_map_update(rec, &kept, after, ver, paid ? ids : NULL,
                                   paid ? list.pti_number : 0, !ctx->rt_not_isolated, &action, &val,
					       &len, &quarantine);
	ctx->rt_action = action;
	assert_int_equal(quarantine, rec == NULL);
	if (rc == 0) {
		/* Committed with the change. */
		if (quarantine)
			ctx->rt_quar = true;
		pool_map_decref(ctx->rt_map);
		ctx->rt_map = after;
		if (win_action != POOL_INCR_KEEP) {
			D_FREE(ctx->rt_win);
			ctx->rt_win     = win;
			ctx->rt_win_len = win_len;
			win             = NULL;
		}
		if (action != POOL_RECOV_KEEP) {
			D_FREE(ctx->rt_rec);
			ctx->rt_rec     = val;
			ctx->rt_rec_len = len;
			val             = NULL;
		}
	} else {
		assert_rc_equal(rc, -DER_OP_CANCELED);
		assert_null(val);
		pool_map_decref(after);
	}

	D_FREE(win);
	D_FREE(val);
	pool_recov_free(rec);
	pool_recov_rounds_fini(&kept);
	pool_incr_snap_free(snap);
	pool_incr_eval_fini(&eval);
	return rc;
}

/* Rank 1 is excluded, rebuilt, and reintegrated with its data kept. */
static void
rt_reint_incr(struct rt_ctx *ctx)
{
	assert_rc_equal(rt_tx(ctx, MAP_EXCLUDE, RT_RANKS(1), false), 0);
	assert_rc_equal(rt_tx(ctx, MAP_FINISH_REBUILD, RT_RANKS(1), false), 0);
	assert_rc_equal(rt_tx(ctx, MAP_REINT, RT_RANKS(1), false), 0);
	assert_true(ctx->rt_incr);
	assert_int_equal(rc_status(ctx->rt_map, 2), PO_COMP_ST_UP);
	rt_nothing_owed(ctx);
}

/* A reintegration which kept its data and completes leaves nothing. */
static void
rt_completed(void **state)
{
	struct rt_ctx ctx;

	rt_init(&ctx, true);
	rt_reint_incr(&ctx);
	assert_rc_equal(rt_tx(&ctx, MAP_FINISH_REBUILD, RT_RANKS(1), false), 0);
	assert_int_equal(rc_status(ctx.rt_map, 2), PO_COMP_ST_UPIN);
	assert_int_equal(ctx.rt_action, POOL_RECOV_KEEP);
	rt_nothing_owed(&ctx);
	rt_fini(&ctx);
}

/* Reverted: the windows are void and the targets owe; the next one is in full and pays. */
static void
rt_reverted(void **state)
{
	struct rt_ctx ctx;

	rt_init(&ctx, true);
	rt_reint_incr(&ctx);
	assert_int_equal(rt_win_nr(&ctx), 1);

	assert_rc_equal(rt_tx(&ctx, MAP_REVERT_REBUILD, RT_RANKS(1), false), 0);
	assert_int_equal(ctx.rt_action, POOL_RECOV_WRITE);
	assert_true(rt_owes(&ctx, 2));
	assert_true(rt_owes(&ctx, 3));
	assert_false(rt_owes(&ctx, 4));
	assert_int_equal(rt_win_nr(&ctx), 0);

	/* By a leader which cannot confirm the preparation: in full, and it still owes. */
	assert_rc_equal(rt_tx(&ctx, MAP_REINT, RT_RANKS(1), false), 0);
	assert_false(ctx.rt_incr);
	assert_true(rt_owes(&ctx, 2));
	/* In full: not a round which kept its data, the revert adds nothing. */
	assert_rc_equal(rt_tx(&ctx, MAP_REVERT_REBUILD, RT_RANKS(1), false), 0);
	assert_int_equal(ctx.rt_action, POOL_RECOV_KEEP);

	assert_rc_equal(rt_tx(&ctx, MAP_REINT, RT_RANKS(1), true), 0);
	assert_false(ctx.rt_incr);
	assert_false(rt_owes(&ctx, 2));
	assert_false(rt_owes(&ctx, 3));
	rt_nothing_owed(&ctx);
	/* Excluded again after a preparation in full: no debt. */
	assert_rc_equal(rt_tx(&ctx, MAP_EXCLUDE, RT_RANKS(1), false), 0);
	rt_nothing_owed(&ctx);
	rt_fini(&ctx);
}

/*
 * The tasks of the record.
 */

#define RK_INST(term, seq) (&(struct pool_recov_inst){.pri_term = (term), .pri_seq = (seq)})

/*
 * The debt of the whole pool, the targets which paid, the baselines of the rounds
 * and the marker of the chain which is running.
 */

/* The debt of the whole pool, and who paid since. */
static void
rd_debt(void **state)
{
	struct pool_recov *rec = NULL;
	uint32_t           id;

	assert_rc_equal(pool_recov_decode(NULL, 0, UINT32_MAX, &rec), 0);
	assert_true(pool_recov_is_empty(rec));
	/* Never put in debt: who is listed owes, nobody else. */
	assert_rc_equal(pool_recov_owe_add(rec, 3), 0);
	assert_true(pool_recov_owes(rec, 3));
	assert_false(pool_recov_owes(rec, 4));
	assert_int_equal(rec->pr_debt_seq, 1);

	/* Put in debt as a whole: everybody owes, also a target the record never saw. */
	assert_rc_equal(pool_recov_distrust_all(rec), 0);
	assert_int_equal(rec->pr_dirty_gen, 1);
	assert_int_equal(rec->pr_debt_seq, 2);
	assert_int_equal(rec->pr_owe_nr, 0);
	for (id = 0; id < 8; id++)
		assert_true(pool_recov_owes(rec, id));
	assert_true(pool_recov_owes(rec, 100000));
	rc_reload(&rec, 9);
	assert_int_equal(rec->pr_dirty_gen, 1);
	assert_true(pool_recov_owes(rec, 3) && pool_recov_owes(rec, 4));

	/* Two targets pay: they do not owe, the others do. */
	assert_rc_equal(pool_recov_owe_del(rec, 6), 0);
	assert_rc_equal(pool_recov_owe_del(rec, 2), 0);
	assert_rc_equal(pool_recov_owe_del(rec, 2), 0);
	assert_int_equal(rec->pr_paid_nr, 2);
	assert_false(pool_recov_owes(rec, 2) || pool_recov_owes(rec, 6));
	assert_true(pool_recov_owes(rec, 3) && pool_recov_owes(rec, 5));
	rc_reload(&rec, 9);
	assert_int_equal(rec->pr_paid_nr, 2);
	assert_int_equal(rec->pr_paid[0], 2);
	assert_false(pool_recov_owes(rec, 6));

	/* One of them owes again: only it; the other stays paid. The debt is counted. */
	assert_rc_equal(pool_recov_owe_add(rec, 6), 0);
	assert_true(pool_recov_owes(rec, 6));
	assert_false(pool_recov_owes(rec, 2));
	assert_int_equal(rec->pr_paid_nr, 1);
	assert_int_equal(rec->pr_owe_nr, 0);
	assert_int_equal(rec->pr_debt_seq, 3);
	/* A target which owes already, by the debt of the pool: counted as well. */
	assert_rc_equal(pool_recov_owe_add(rec, 5), 0);
	assert_int_equal(rec->pr_debt_seq, 4);
	assert_int_equal(rec->pr_paid_nr, 1);

	/* Put in debt again: who paid owes again. */
	assert_rc_equal(pool_recov_distrust_all(rec), 0);
	assert_int_equal(rec->pr_dirty_gen, 2);
	assert_int_equal(rec->pr_paid_nr, 0);
	assert_true(pool_recov_owes(rec, 2));
	rc_reload(&rec, 9);

	/* Everybody paid, no task, no round: not a record of nothing, it has a value. */
	for (id = 0; id < 8; id++)
		assert_rc_equal(pool_recov_owe_del(rec, id), 0);
	assert_false(pool_recov_is_empty(rec));
	rc_reload(&rec, 9);
	assert_int_equal(rec->pr_dirty_gen, 2);
	assert_int_equal(rec->pr_paid_nr, 8);
	for (id = 0; id < 8; id++)
		assert_false(pool_recov_owes(rec, id));
	/* A target which was added to the pool since owes: it is not one which paid. */
	assert_true(pool_recov_owes(rec, 8));

	/* The count is not used twice. */
	rec->pr_dirty_gen = UINT64_MAX;
	rec->pr_debt_seq  = UINT64_MAX;
	rec->pr_dirty     = false;
	assert_rc_equal(pool_recov_distrust_all(rec), -DER_OVERFLOW);
	assert_rc_equal(pool_recov_owe_add(rec, 1), -DER_OVERFLOW);
	assert_false(rec->pr_dirty);
	assert_int_equal(rec->pr_paid_nr, 8);
	rec->pr_debt_seq = UINT64_MAX - 1;
	assert_rc_equal(pool_recov_distrust_all(rec), -DER_OVERFLOW);

	/*
	 * The count of the debts stops below UINT64_MAX, which is what is said of a record
	 * in quarantine: the last debt which is counted, and none after it.
	 */
	{
		struct pool_recov     *last = NULL;
		struct pool_recov_hdr *hdr;
		void                  *val;
		size_t                 len;

		assert_rc_equal(pool_recov_decode(NULL, 0, UINT32_MAX, &last), 0);
		last->pr_debt_seq = POOL_RECOV_DEBT_SEQ_MAX - 1;
		assert_rc_equal(pool_recov_owe_add(last, 1), 0);
		assert_true(last->pr_debt_seq == POOL_RECOV_DEBT_SEQ_MAX);
		assert_rc_equal(pool_recov_owe_add(last, 2), -DER_OVERFLOW);
		assert_rc_equal(pool_recov_distrust_all(last), -DER_OVERFLOW);
		assert_false(pool_recov_owes(last, 2));
		assert_rc_equal(pool_recov_encode(last, 9, &val, &len), 0);
		assert_true(pool_recov_debt_seq(val, len, false) == POOL_RECOV_DEBT_SEQ_MAX);
		assert_true(pool_recov_debt_seq(val, len, false) !=
			    pool_recov_debt_seq(val, len, true));
		pool_recov_free(last);
		last = NULL;
		assert_rc_equal(pool_recov_decode(val, len, 9, &last), 0);
		pool_recov_free(last);
		last = NULL;
		/* A value which has the sentinel as its count is not one which was written. */
		hdr               = val;
		hdr->prh_debt_seq = UINT64_MAX;
		assert_rc_equal(pool_recov_decode(val, len, 9, &last), -DER_INVAL);
		assert_null(last);
		D_FREE(val);
	}

	pool_recov_free(rec);
}

static const struct CMUnitTest rc_tests[] = {
    {"no value and a record of nothing", rc_empty, NULL, NULL},
    {"the targets which owe a full preparation", rc_owe, NULL, NULL},
    {"values which are not consistent", rc_decode_bad, NULL, NULL},
    {"the rounds which must not be reused", rc_closed, NULL, NULL},
    {"a reintegration pays the debt of the targets it changes to UP", rc_paid, NULL, NULL},
    {"a round which kept its data and completes", rt_completed, NULL, NULL},
    {"a revert voids the windows and makes the debt", rt_reverted, NULL, NULL},
    {"the debt of the whole pool and who paid since", rd_debt, NULL, NULL},
};

int
main(void)
{
	int rc;

	rc = daos_debug_init(DAOS_LOG_DEFAULT);
	if (rc != 0)
		return rc;

	rc = cmocka_run_group_tests_name("pool_recov", rc_tests, NULL, NULL);
	daos_debug_fini();

	return rc;
}
