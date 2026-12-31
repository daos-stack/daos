/**
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
/**
 * Unit tests of the incremental reintegration windows (../srv_incr_win.c). Every change of
 * the pool map is made by ds_pool_map_tgts_update(), and the value is written and loaded
 * again after each of them, as the pool service does in the transaction of the change.
 */
#define D_LOGFAC DD_FAC(tests)

#include <stdarg.h>
#include <stddef.h>
#include <setjmp.h>
#include <cmocka.h>

#include <daos/common.h>
#include <daos/pool_map.h>
#include <daos/tests_lib.h>
#include <daos_prop.h>
#include "../rpc.h"
#include "../srv_pool_map.h"
#include "../srv_incr_win.h"

#define IW_RANK_NR 8
#define IW_TGT_NR  2
/* A rank the ranks of a test are not: for the lists of ranks below. */
#define IW_END     ((uint32_t)-1)
#define RANKS(...) ((const uint32_t[]){__VA_ARGS__, IW_END})

struct iw_ctx {
	struct pool_map *ic_map;
	void            *ic_val;
	size_t           ic_len;
	uint32_t         ic_win_max;
	/* a rebuild is queued or running */
	bool             ic_busy;
	/* MAP_EXCLUDE excludes the targets, not the rank: its domain is left as it is */
	bool             ic_tgt_only;
	/* MAP_REINT is prepared in full whatever the windows allow */
	bool             ic_full;
	/* the last action */
	int              ic_action;
};

static const struct pool_incr_cfg iw_cfg = {
    .pic_upgraded = true, .pic_jump_map = true, .pic_obj_ver = 1};

/*
 * IW_RANK_NR nodes of one rank and IW_TGT_NR targets each. \a new_ranks ranks are NEW.
 * \a dom_type: PO_COMP_TP_PERF for two performance domains above the nodes;
 * PO_COMP_TP_FAULT for fault domains defined by the user, which take the place of the nodes
 * in a pool map; 0 for neither.
 */
static void
iw_map_create(struct iw_ctx *ctx, int new_ranks, int dom_type)
{
	struct pool_component *comps;
	struct pool_component *comp;
	struct pool_buf       *buf;
	int                    top = dom_type == PO_COMP_TP_PERF ? 2 : 0;
	int                    nr  = top + IW_RANK_NR * 2 + IW_RANK_NR * IW_TGT_NR;
	int                    i;
	int                    rc;

	D_ALLOC_ARRAY(comps, nr);
	assert_non_null(comps);
	comp = comps;
	for (i = 0; i < top; i++, comp++) {
		comp->co_type   = PO_COMP_TP_PERF;
		comp->co_status = PO_COMP_ST_UPIN;
		comp->co_id     = i;
		comp->co_rank   = i;
		comp->co_ver    = 1;
		comp->co_nr     = IW_RANK_NR / 2;
	}
	for (i = 0; i < IW_RANK_NR * 2; i++, comp++) {
		int rank = i % IW_RANK_NR;

		if (i >= IW_RANK_NR)
			comp->co_type = PO_COMP_TP_RANK;
		else if (dom_type == PO_COMP_TP_FAULT)
			comp->co_type = PO_COMP_TP_FAULT;
		else
			comp->co_type = PO_COMP_TP_NODE;
		comp->co_status = rank >= IW_RANK_NR - new_ranks ? PO_COMP_ST_NEW : PO_COMP_ST_UPIN;
		comp->co_id     = rank;
		comp->co_rank   = rank;
		comp->co_ver    = 1;
		comp->co_nr     = i < IW_RANK_NR ? 1 : IW_TGT_NR;
	}
	for (i = 0; i < IW_RANK_NR * IW_TGT_NR; i++, comp++) {
		int rank = i / IW_TGT_NR;

		comp->co_type   = PO_COMP_TP_TARGET;
		comp->co_status = rank >= IW_RANK_NR - new_ranks ? PO_COMP_ST_NEW : PO_COMP_ST_UPIN;
		comp->co_id     = i;
		comp->co_rank   = rank;
		comp->co_index  = i % IW_TGT_NR;
		comp->co_ver    = 1;
		comp->co_fseq   = 1;
		comp->co_nr     = 1;
	}

	buf = pool_buf_alloc(nr);
	assert_non_null(buf);
	rc = pool_buf_attach(buf, comps, nr);
	assert_rc_equal(rc, 0);
	D_FREE(comps);

	memset(ctx, 0, sizeof(*ctx));
	rc = pool_map_create(buf, 1, &ctx->ic_map);
	assert_rc_equal(rc, 0);
	pool_buf_free(buf);
	ctx->ic_win_max = POOL_INCR_WIN_MAX_DEFAULT;
}

static void
iw_fini(struct iw_ctx *ctx)
{
	pool_map_decref(ctx->ic_map);
	D_FREE(ctx->ic_val);
}

/* The target IDs of \a ranks. */
static uint32_t
iw_ids(const uint32_t *ranks, uint32_t *ids)
{
	uint32_t nr = 0;
	int      i;
	int      j;

	for (i = 0; ranks[i] != IW_END; i++) {
		for (j = 0; j < IW_TGT_NR; j++)
			ids[nr++] = ranks[i] * IW_TGT_NR + j;
	}

	return nr;
}

/* The stack of the value: NULL if there is none, or if \a rcp is set and it is unreadable. */
static struct pool_incr_stack *
iw_load(struct iw_ctx *ctx, int *rcp)
{
	struct pool_incr_stack *stack = NULL;
	int                     rc;

	rc = pool_incr_stack_load(ctx->ic_val, ctx->ic_len, ctx->ic_map, &stack);
	if (rcp != NULL)
		*rcp = rc;
	else
		assert_rc_equal(rc, 0);

	return stack;
}

static void
iw_eval(struct iw_ctx *ctx, const uint32_t *ranks, struct pool_incr_eval *eval)
{
	uint32_t                ids[IW_RANK_NR * IW_TGT_NR];
	uint32_t                nr = iw_ids(ranks, ids);
	struct pool_incr_stack *stack;
	int                     load_rc;
	int                     rc;

	stack = iw_load(ctx, &load_rc);
	rc    = pool_incr_eval(ctx->ic_map, stack, load_rc != 0, &iw_cfg, ids, nr, eval);
	assert_rc_equal(rc, 0);
	pool_incr_stack_free(stack);
}

/* Evaluate the reintegration of \a ranks: \a reason, and \a add are the ranks to add. */
static void
iw_expect(struct iw_ctx *ctx, const uint32_t *ranks, uint32_t reason, uint32_t win_nr,
	  const uint32_t *add)
{
	struct pool_incr_eval eval;
	uint32_t              ids[IW_RANK_NR * IW_TGT_NR];
	uint32_t              nr = 0;
	uint32_t              i;
	uint32_t              j;

	iw_eval(ctx, ranks, &eval);
	assert_int_equal(eval.pie_reason, reason);
	assert_int_equal(eval.pie_incr, reason == POOL_INCR_SATISFIED);
	assert_int_equal(eval.pie_win_nr, win_nr);
	if (add != NULL)
		nr = iw_ids(add, ids);
	assert_int_equal(eval.pie_add_nr, nr);
	for (i = 0; i < nr; i++) {
		for (j = 0; j < nr; j++) {
			if (eval.pie_add[j] == ids[i])
				break;
		}
		assert_true(j < nr);
	}
	pool_incr_eval_fini(&eval);
}

/* Change the pool map as the pool service does, and the value with it. */
static void
iw_op(struct iw_ctx *ctx, int opc, const uint32_t *ranks)
{
	struct pool_target_id      ptis[IW_RANK_NR * IW_TGT_NR];
	uint32_t                   ids[IW_RANK_NR * IW_TGT_NR];
	struct pool_target_id_list list = {.pti_ids = ptis};
	struct pool_incr_eval      eval = {0};
	struct pool_incr_snap     *snap;
	enum pool_incr_action      action;
	void                      *val;
	size_t                     len;
	uuid_t                     uuid = {0};
	uint32_t                   ver;
	uint32_t                   i;
	int                        rc;

	list.pti_number = iw_ids(ranks, ids);
	for (i = 0; i < list.pti_number; i++)
		ptis[i].pti_id = ids[i];

	if (opc == MAP_REINT) {
		iw_eval(ctx, ranks, &eval);
		if (ctx->ic_full)
			eval.pie_incr = false;
	}

	rc = pool_incr_snap_create(ctx->ic_map, ctx->ic_busy, &snap);
	assert_rc_equal(rc, 0);

	ver = pool_map_get_version(ctx->ic_map);
	rc  = ds_pool_map_tgts_update(
            uuid, ctx->ic_map, &list, opc,
            (opc == MAP_EXCLUDE && !ctx->ic_tgt_only) || opc == MAP_FINISH_REBUILD, NULL, false);
	assert_rc_equal(rc, 0);
	/* Every operation of the tests changes the pool map. */
	assert_true(pool_map_get_version(ctx->ic_map) > ver);

	rc = pool_incr_map_update(ctx->ic_val, ctx->ic_len, snap, ctx->ic_map, opc,
				  opc == MAP_REINT ? &eval : NULL, ctx->ic_win_max, &action, &val,
				  &len);
	assert_rc_equal(rc, 0);
	ctx->ic_action = action;
	if (action == POOL_INCR_WRITE) {
		assert_non_null(val);
		D_FREE(ctx->ic_val);
		ctx->ic_val = val;
		ctx->ic_len = len;
	} else {
		assert_null(val);
		if (action == POOL_INCR_DELETE) {
			assert_non_null(ctx->ic_val);
			D_FREE(ctx->ic_val);
			ctx->ic_len = 0;
		}
	}

	pool_incr_snap_free(snap);
	pool_incr_eval_fini(&eval);
}

/* The windows are those of \a wins, oldest first: each a list of ranks; NULL for none. */
static void
iw_check_wins(struct iw_ctx *ctx, int win_nr, const uint32_t **wins, bool healthy)
{
	struct pool_incr_stack *stack = iw_load(ctx, NULL);
	uint32_t                ids[IW_RANK_NR * IW_TGT_NR];
	uint32_t                pos = 0;
	uint32_t                nr;
	uint32_t                i;
	int                     w;

	if (win_nr == 0) {
		assert_true(stack == NULL || stack->pis_win_nr == 0);
		pool_incr_stack_free(stack);
		return;
	}

	assert_non_null(stack);
	assert_int_equal(stack->pis_win_nr, win_nr);
	assert_int_equal(!!(stack->pis_flags & IWS_F_BASE_HEALTHY), healthy);
	for (w = 0; w < win_nr; w++) {
		nr = iw_ids(wins[w], ids);
		assert_int_equal(stack->pis_wins[w].iw_tgt_nr, nr);
		for (i = 0; i < nr; i++)
			assert_int_equal(stack->pis_tgts[pos + i], ids[i]);
		pos += nr;
	}
	assert_int_equal(stack->pis_tgt_nr, pos);
	pool_incr_stack_free(stack);
}

/* The proof of the targets of \a rank, which are UP. */
static void
iw_check_proof(struct iw_ctx *ctx, uint32_t rank, enum pool_incr_proof proof)
{
	struct pool_incr_stack *stack;
	struct pool_target     *tgt;
	int                     load_rc;
	int                     j;

	stack = iw_load(ctx, &load_rc);
	for (j = 0; j < IW_TGT_NR; j++) {
		assert_int_equal(pool_map_find_target(ctx->ic_map, rank * IW_TGT_NR + j, &tgt), 1);
		assert_int_equal(tgt->ta_comp.co_status, PO_COMP_ST_UP);
		assert_int_equal(
		    pool_incr_proof_get(stack, tgt->ta_comp.co_id, tgt->ta_comp.co_in_ver), proof);
	}
	pool_incr_stack_free(stack);
}

static void
iw_check_no_value(struct iw_ctx *ctx)
{
	assert_null(ctx->ic_val);
}

/* Exclude one rank, reintegrate it; again after its reintegration is reverted. */
static void
iw_single(void **state)
{
	struct iw_ctx   ctx;
	const uint32_t *w1[] = {RANKS(1)};

	iw_map_create(&ctx, 0, 0);
	iw_expect(&ctx, RANKS(1), POOL_INCR_NO_WINDOW, 0, NULL);

	iw_op(&ctx, MAP_EXCLUDE, RANKS(1));
	iw_check_wins(&ctx, 1, w1, true);
	iw_expect(&ctx, RANKS(1), POOL_INCR_SATISFIED, 1, NULL);

	/* The rebuild of the exclusion completes: DOWNOUT. */
	iw_op(&ctx, MAP_FINISH_REBUILD, RANKS(1));
	iw_check_wins(&ctx, 1, w1, true);
	iw_expect(&ctx, RANKS(1), POOL_INCR_SATISFIED, 1, NULL);

	iw_op(&ctx, MAP_REINT, RANKS(1));
	iw_check_wins(&ctx, 1, w1, true);
	iw_check_proof(&ctx, 1, POOL_INCR_PROOF_INCR);

	/*
	 * All of the batch is reverted. It kept its data, and its rebuild may have written
	 * to it: the window is void, and the next reintegration is in full.
	 */
	iw_op(&ctx, MAP_REVERT_REBUILD, RANKS(1));
	iw_check_wins(&ctx, 0, NULL, false);
	iw_expect(&ctx, RANKS(1), POOL_INCR_NO_WINDOW, 0, NULL);

	iw_op(&ctx, MAP_REINT, RANKS(1));
	iw_check_proof(&ctx, 1, POOL_INCR_PROOF_FULL);
	iw_op(&ctx, MAP_FINISH_REBUILD, RANKS(1));
	iw_check_no_value(&ctx);

	iw_fini(&ctx);
}

/* Excluded one after the other, each from a stable pool: a window each. */
static void
iw_windows(void **state)
{
	struct iw_ctx   ctx;
	const uint32_t *w3[] = {RANKS(1), RANKS(2), RANKS(3)};
	const uint32_t *w1[] = {RANKS(1)};

	iw_map_create(&ctx, 0, 0);
	iw_op(&ctx, MAP_EXCLUDE, RANKS(1));
	iw_op(&ctx, MAP_FINISH_REBUILD, RANKS(1));
	iw_op(&ctx, MAP_EXCLUDE, RANKS(2));
	iw_op(&ctx, MAP_FINISH_REBUILD, RANKS(2));
	iw_op(&ctx, MAP_EXCLUDE, RANKS(3));
	iw_check_wins(&ctx, 3, w3, true);

	iw_expect(&ctx, RANKS(3), POOL_INCR_SATISFIED, 1, NULL);
	iw_expect(&ctx, RANKS(1, 2, 3), POOL_INCR_SATISFIED, 3, NULL);
	iw_expect(&ctx, RANKS(2, 3), POOL_INCR_ALIGNED_NOT_ALL, 2, RANKS(1));
	iw_expect(&ctx, RANKS(2), POOL_INCR_NOT_ALIGNED, 0, RANKS(1, 3));
	iw_expect(&ctx, RANKS(1), POOL_INCR_NOT_ALIGNED, 0, RANKS(2, 3));

	/* Ranks 2 and 3 together: in full, and the window of rank 1 is kept. */
	iw_op(&ctx, MAP_REINT, RANKS(2, 3));
	iw_check_wins(&ctx, 3, w3, true);
	iw_check_proof(&ctx, 2, POOL_INCR_PROOF_FULL);
	iw_check_proof(&ctx, 3, POOL_INCR_PROOF_FULL);
	/* Completed by two rebuild tasks. */
	iw_op(&ctx, MAP_FINISH_REBUILD, RANKS(3));
	iw_check_proof(&ctx, 2, POOL_INCR_PROOF_FULL);
	iw_op(&ctx, MAP_FINISH_REBUILD, RANKS(2));
	iw_check_wins(&ctx, 1, w1, true);
	iw_expect(&ctx, RANKS(1), POOL_INCR_SATISFIED, 1, NULL);

	iw_op(&ctx, MAP_REINT, RANKS(1));
	iw_check_proof(&ctx, 1, POOL_INCR_PROOF_INCR);
	iw_op(&ctx, MAP_FINISH_REBUILD, RANKS(1));
	iw_check_no_value(&ctx);

	iw_fini(&ctx);
}

/* Two windows: the top one alone, then the other one; both at once; the older one alone. */
static void
iw_two_windows(void **state)
{
	struct iw_ctx   ctx;
	const uint32_t *w2[] = {RANKS(1), RANKS(2)};
	const uint32_t *w1[] = {RANKS(1)};
	int             i;

	for (i = 0; i < 3; i++) {
		iw_map_create(&ctx, 0, 0);
		iw_op(&ctx, MAP_EXCLUDE, RANKS(1));
		iw_op(&ctx, MAP_FINISH_REBUILD, RANKS(1));
		iw_op(&ctx, MAP_EXCLUDE, RANKS(2));
		iw_check_wins(&ctx, 2, w2, true);

		switch (i) {
		case 0:
			iw_op(&ctx, MAP_REINT, RANKS(2));
			iw_check_proof(&ctx, 2, POOL_INCR_PROOF_INCR);
			iw_op(&ctx, MAP_FINISH_REBUILD, RANKS(2));
			iw_check_wins(&ctx, 1, w1, true);
			iw_op(&ctx, MAP_REINT, RANKS(1));
			iw_check_proof(&ctx, 1, POOL_INCR_PROOF_INCR);
			iw_op(&ctx, MAP_FINISH_REBUILD, RANKS(1));
			break;
		case 1:
			iw_op(&ctx, MAP_REINT, RANKS(1, 2));
			iw_check_proof(&ctx, 1, POOL_INCR_PROOF_INCR);
			iw_check_proof(&ctx, 2, POOL_INCR_PROOF_INCR);
			iw_op(&ctx, MAP_FINISH_REBUILD, RANKS(1, 2));
			break;
		case 2:
			iw_op(&ctx, MAP_REINT, RANKS(1));
			iw_check_wins(&ctx, 0, NULL, false);
			iw_check_proof(&ctx, 1, POOL_INCR_PROOF_FULL);
			iw_op(&ctx, MAP_FINISH_REBUILD, RANKS(1));
			iw_expect(&ctx, RANKS(2), POOL_INCR_NO_WINDOW, 0, NULL);
			break;
		}
		iw_check_no_value(&ctx);
		iw_fini(&ctx);
	}
}

/*
 * A reintegration in full of the top window, e.g. for a snapshot in the pool or a target
 * which owes: its members leave when they are UPIN, and the window below is as it was, its
 * targets are reintegrated incrementally afterwards. The pool is back at the baseline of the
 * top window whichever way its members came back. A target which comes back out of that
 * order, in full, removes the windows: iw_two_windows().
 */
static void
iw_full_top(void **state)
{
	struct iw_ctx   ctx;
	const uint32_t *w2[] = {RANKS(1), RANKS(2)};
	const uint32_t *w1[] = {RANKS(1)};

	iw_map_create(&ctx, 0, 0);
	iw_op(&ctx, MAP_EXCLUDE, RANKS(1));
	iw_op(&ctx, MAP_FINISH_REBUILD, RANKS(1));
	iw_op(&ctx, MAP_EXCLUDE, RANKS(2));
	iw_check_wins(&ctx, 2, w2, true);

	ctx.ic_full = true;
	iw_op(&ctx, MAP_REINT, RANKS(2));
	iw_check_proof(&ctx, 2, POOL_INCR_PROOF_FULL);
	iw_op(&ctx, MAP_FINISH_REBUILD, RANKS(2));
	ctx.ic_full = false;
	iw_check_wins(&ctx, 1, w1, true);

	iw_expect(&ctx, RANKS(1), POOL_INCR_SATISFIED, 1, NULL);
	iw_op(&ctx, MAP_REINT, RANKS(1));
	iw_check_proof(&ctx, 1, POOL_INCR_PROOF_INCR);
	iw_op(&ctx, MAP_FINISH_REBUILD, RANKS(1));
	iw_check_no_value(&ctx);
	iw_fini(&ctx);
}

/* An exclusion which neither opens a window nor joins the top one removes the windows. */
static void
iw_exclude_invalidates(void **state)
{
	struct iw_ctx   ctx;
	const uint32_t *w1[] = {RANKS(1)};
	const uint32_t *w2[] = {RANKS(2)};

	/* Rank 1 is DOWNOUT and a rebuild, the reclaim, is not done. */
	iw_map_create(&ctx, 0, 0);
	iw_op(&ctx, MAP_EXCLUDE, RANKS(1));
	iw_op(&ctx, MAP_FINISH_REBUILD, RANKS(1));
	ctx.ic_busy = true;
	iw_op(&ctx, MAP_EXCLUDE, RANKS(2));
	iw_check_no_value(&ctx);
	iw_expect(&ctx, RANKS(2), POOL_INCR_NO_WINDOW, 0, NULL);
	/* Not stable either with rank 2 DOWN: nothing is recorded for rank 3. */
	ctx.ic_busy = false;
	iw_op(&ctx, MAP_EXCLUDE, RANKS(3));
	iw_check_no_value(&ctx);
	iw_fini(&ctx);

	/* A drain, and its revert. */
	iw_map_create(&ctx, 0, 0);
	iw_op(&ctx, MAP_EXCLUDE, RANKS(1));
	iw_check_wins(&ctx, 1, w1, true);
	iw_op(&ctx, MAP_DRAIN, RANKS(2));
	iw_check_no_value(&ctx);
	iw_op(&ctx, MAP_REVERT_REBUILD, RANKS(2));
	iw_check_no_value(&ctx);
	iw_fini(&ctx);

	/* An extension. Once the pool is stable again, an exclusion opens a window. */
	iw_map_create(&ctx, 1, 0);
	iw_op(&ctx, MAP_EXCLUDE, RANKS(1));
	iw_check_wins(&ctx, 1, w1, false);
	iw_op(&ctx, MAP_EXTEND, RANKS(7));
	iw_check_no_value(&ctx);
	iw_op(&ctx, MAP_FINISH_REBUILD, RANKS(7));
	iw_op(&ctx, MAP_FINISH_REBUILD, RANKS(1));
	iw_check_no_value(&ctx);
	iw_op(&ctx, MAP_EXCLUDE, RANKS(2));
	iw_check_wins(&ctx, 1, w2, false);
	iw_expect(&ctx, RANKS(1), POOL_INCR_NOT_ALIGNED, 0, NULL);
	iw_expect(&ctx, RANKS(2), POOL_INCR_SATISFIED, 1, NULL);
	iw_fini(&ctx);
}

/* The value is checked when it is read. */
static void
iw_codec(void **state)
{
	struct iw_ctx               ctx;
	struct pool_incr_stack     *stack;
	struct pool_incr_win_stack *iws;
	struct pool_incr_reint_tgt *irt;
	struct pool_target         *tgt;
	uint32_t                   *tgts;
	uint32_t                    saved;
	uint32_t                    i;
	void                       *val;
	size_t                      len;
	int                         rc;

	iw_map_create(&ctx, 0, 0);
	iw_op(&ctx, MAP_EXCLUDE, RANKS(1));
	iw_op(&ctx, MAP_FINISH_REBUILD, RANKS(1));
	iw_op(&ctx, MAP_EXCLUDE, RANKS(2, 3));
	iw_op(&ctx, MAP_REINT, RANKS(2, 3));
	iws = ctx.ic_val;
	assert_int_equal(ctx.ic_len, sizeof(*iws) + 2 * sizeof(struct pool_incr_win) +
					 3 * IW_TGT_NR * sizeof(uint32_t) +
					 2 * IW_TGT_NR * sizeof(struct pool_incr_reint_tgt));
	assert_int_equal(iws->iws_map_ver, pool_map_get_version(ctx.ic_map));
	assert_int_equal(iws->iws_reint_win_nr, 1);
	assert_int_equal(iws->iws_flags, IWS_F_BASE_HEALTHY | IWS_F_REINT_INCR);

	/* Encoded again, it is the same value. */
	rc = pool_incr_stack_decode(ctx.ic_val, ctx.ic_len, &stack);
	assert_rc_equal(rc, 0);
	rc = pool_incr_stack_encode(stack, &val, &len);
	assert_rc_equal(rc, 0);
	assert_int_equal(len, ctx.ic_len);
	assert_memory_equal(val, ctx.ic_val, len);
	D_FREE(val);
	pool_incr_stack_free(stack);

	stack = NULL;
	assert_rc_equal(pool_incr_stack_decode(ctx.ic_val, sizeof(*iws) - 1, &stack), -DER_INVAL);
	assert_rc_equal(pool_incr_stack_decode(ctx.ic_val, ctx.ic_len - 1, &stack), -DER_INVAL);
	iws->iws_layout++;
	assert_rc_equal(pool_incr_stack_decode(ctx.ic_val, ctx.ic_len, &stack), -DER_NOTSUPPORTED);
	iws->iws_layout--;
	iws->iws_tgt_nr++;
	assert_rc_equal(pool_incr_stack_decode(ctx.ic_val, ctx.ic_len, &stack), -DER_INVAL);
	iws->iws_tgt_nr--;
	iws->iws_reint_nr = UINT32_MAX;
	assert_rc_equal(pool_incr_stack_decode(ctx.ic_val, ctx.ic_len, &stack), -DER_INVAL);
	iws->iws_reint_nr = 2 * IW_TGT_NR;
	iws->iws_win_nr   = POOL_INCR_WIN_MAX_LIMIT + 1;
	assert_rc_equal(pool_incr_stack_decode(ctx.ic_val, ctx.ic_len, &stack), -DER_INVAL);
	iws->iws_win_nr = 2;
	iws->iws_flags |= 1U << 31;
	assert_rc_equal(pool_incr_stack_decode(ctx.ic_val, ctx.ic_len, &stack), -DER_INVAL);
	iws->iws_flags &= ~(1U << 31);
	irt            = (struct pool_incr_reint_tgt *)((char *)ctx.ic_val + ctx.ic_len) - 1;
	irt->irt_state = 0;
	assert_rc_equal(pool_incr_stack_decode(ctx.ic_val, ctx.ic_len, &stack), -DER_INVAL);
	irt->irt_state = IRT_UP;
	assert_null(stack);
	pool_incr_stack_free(iw_load(&ctx, NULL));

	/* A target twice in the windows: here in both of them. */
	tgts    = (uint32_t *)((struct pool_incr_win *)(iws + 1) + iws->iws_win_nr);
	saved   = tgts[1];
	tgts[1] = tgts[IW_TGT_NR];
	assert_rc_equal(pool_incr_stack_decode(ctx.ic_val, ctx.ic_len, &stack), -DER_INVAL);
	tgts[1] = saved;
	/* A target twice in the batch. */
	saved       = irt->irt_id;
	irt->irt_id = (irt - 1)->irt_id;
	assert_rc_equal(pool_incr_stack_decode(ctx.ic_val, ctx.ic_len, &stack), -DER_INVAL);
	/* A target of a batch which keeps its data is a member of no window. */
	irt->irt_id = 5 * IW_TGT_NR;
	assert_rc_equal(pool_incr_stack_decode(ctx.ic_val, ctx.ic_len, &stack), -DER_INVAL);
	/* Or a member of a window which the batch does not cover: the one of rank 1. */
	irt->irt_id = 1 * IW_TGT_NR;
	assert_rc_equal(pool_incr_stack_decode(ctx.ic_val, ctx.ic_len, &stack), -DER_INVAL);
	irt->irt_id = saved;
	/* A batch which keeps its data covers no window, or not the one of its targets. */
	iws->iws_reint_win_nr = 0;
	assert_rc_equal(pool_incr_stack_decode(ctx.ic_val, ctx.ic_len, &stack), -DER_INVAL);
	iws->iws_reint_win_nr = 1;
	/* One of its targets was reverted, or excluded again. */
	irt->irt_state = IRT_REVERTED;
	assert_rc_equal(pool_incr_stack_decode(ctx.ic_val, ctx.ic_len, &stack), -DER_INVAL);
	irt->irt_state = IRT_EXCLUDED;
	assert_rc_equal(pool_incr_stack_decode(ctx.ic_val, ctx.ic_len, &stack), -DER_INVAL);
	irt->irt_state = IRT_UP;
	/* A batch of which no target is being reintegrated anymore. */
	for (i = 0; i < iws->iws_reint_nr; i++)
		(irt - i)->irt_state = IRT_DONE;
	assert_rc_equal(pool_incr_stack_decode(ctx.ic_val, ctx.ic_len, &stack), -DER_INVAL);
	for (i = 0; i < iws->iws_reint_nr; i++)
		(irt - i)->irt_state = IRT_UP;
	pool_incr_stack_free(iw_load(&ctx, NULL));
	irt->irt_id = 5 * IW_TGT_NR;
	/* That is nothing wrong for a batch which is invalid, or prepared in full. */
	iws->iws_flags |= IWS_F_REINT_INVALID;
	assert_rc_equal(pool_incr_stack_decode(ctx.ic_val, ctx.ic_len, &stack), 0);
	pool_incr_stack_free(stack);
	iws->iws_flags &= ~(IWS_F_REINT_INVALID | IWS_F_REINT_INCR);
	assert_rc_equal(pool_incr_stack_decode(ctx.ic_val, ctx.ic_len, &stack), 0);
	pool_incr_stack_free(stack);
	stack = NULL;
	iws->iws_flags |= IWS_F_REINT_INCR;
	irt->irt_id = saved;
	pool_incr_stack_free(iw_load(&ctx, NULL));

	/* A target of the batch with another co_in_ver is not the one of the value. */
	irt->irt_in_ver++;
	pool_incr_stack_free(iw_load(&ctx, &rc));
	assert_rc_equal(rc, -DER_STALE);
	irt->irt_in_ver--;

	/* A member which is not excluded in the pool map. */
	assert_int_equal(pool_map_find_target(ctx.ic_map, 1 * IW_TGT_NR, &tgt), 1);
	tgt->ta_comp.co_status = PO_COMP_ST_UPIN;
	pool_incr_stack_free(iw_load(&ctx, &rc));
	assert_rc_equal(rc, -DER_STALE);

	iw_fini(&ctx);
}

int
main(void)
{
	const struct CMUnitTest tests[] = {
	    cmocka_unit_test(iw_single),
	    cmocka_unit_test(iw_windows),
	    cmocka_unit_test(iw_two_windows),
	    cmocka_unit_test(iw_full_top),
	    cmocka_unit_test(iw_exclude_invalidates),
	    cmocka_unit_test(iw_codec),
	};
	int rc;

	rc = daos_debug_init(DAOS_LOG_DEFAULT);
	if (rc != 0)
		return rc;
	rc = cmocka_run_group_tests_name("pool_incr_win", tests, NULL, NULL);
	daos_debug_fini();

	return rc;
}
