/**
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
/**
 * ds_pool: Incremental Reintegration Windows
 *
 * See srv_incr_win.h. The rules implemented here:
 *
 * - A window is opened by an exclusion from a stable pool. Targets excluded while all the
 *   members of the top window are still DOWN join that window.
 * - A reintegration can be incremental if its targets are all the members of the top
 *   window, or all the members of all the windows and the baseline of the oldest window is
 *   a healthy pool: the pool map goes back to a baseline then, so the targets get the
 *   shards they had, which were complete.
 * - Any other change of the pool map, but the completion and the whole revert of a
 *   reintegration and the completion of the rebuild of an exclusion, removes all the
 *   windows.
 * - The targets of a reintegration are recorded as a batch when they become UP, with
 *   whether they keep their data. That is their proof: a batch which keeps its data
 *   becomes invalid when the windows are removed while it is being reintegrated.
 */
#define D_LOGFAC DD_FAC(pool)

#include <daos/common.h>
#include <daos/pool_map.h>
#include <daos_prop.h>
#include "rpc.h"
#include "srv_incr_win.h"

void
pool_incr_stack_free(struct pool_incr_stack *stack)
{
	if (stack == NULL)
		return;
	D_FREE(stack->pis_tgts);
	D_FREE(stack->pis_reint);
	D_FREE(stack);
}

static size_t
incr_stack_size(uint32_t win_nr, uint32_t tgt_nr, uint32_t reint_nr)
{
	return sizeof(struct pool_incr_win_stack) + (size_t)win_nr * sizeof(struct pool_incr_win) +
	       (size_t)tgt_nr * sizeof(uint32_t) +
	       (size_t)reint_nr * sizeof(struct pool_incr_reint_tgt);
}

static int
incr_u32_cmp(const void *a, const void *b)
{
	uint32_t x = *(const uint32_t *)a;
	uint32_t y = *(const uint32_t *)b;

	return x < y ? -1 : (x > y ? 1 : 0);
}

/*
 * What a value which was written by pool_incr_stack_encode() cannot be:
 * - a target which is a member of the windows twice, or twice in the batch;
 * - a batch without any target which is still being reintegrated;
 * - a batch which keeps its data, and is valid, which covers no window, or has a target that
 *   was reverted or excluded again, or has a target still being reintegrated which is not
 *   a member of the windows it covers.
 */
static int
incr_stack_check(struct pool_incr_stack *stack)
{
	uint32_t *ids;
	uint32_t  nr     = max(stack->pis_tgt_nr, stack->pis_reint_nr);
	uint32_t  top_nr = 0;
	uint32_t  up_nr  = 0;
	bool      incr_ok =
	    (stack->pis_flags & IWS_F_REINT_INCR) && !(stack->pis_flags & IWS_F_REINT_INVALID);
	uint32_t i;
	int      rc = 0;

	if (nr == 0)
		return 0;

	for (i = 0; i < stack->pis_reint_nr; i++) {
		uint32_t state = stack->pis_reint[i].irt_state;

		if (state == IRT_UP)
			up_nr++;
		else if (incr_ok && state != IRT_DONE)
			return -DER_INVAL;
	}
	if (stack->pis_reint_nr > 0 && up_nr == 0)
		return -DER_INVAL;
	if (incr_ok && stack->pis_reint_win_nr == 0)
		return -DER_INVAL;

	D_ALLOC_ARRAY(ids, nr);
	if (ids == NULL)
		return -DER_NOMEM;

	for (i = 0; i < stack->pis_reint_nr; i++)
		ids[i] = stack->pis_reint[i].irt_id;
	qsort(ids, stack->pis_reint_nr, sizeof(*ids), incr_u32_cmp);
	for (i = 1; i < stack->pis_reint_nr; i++) {
		if (ids[i] == ids[i - 1])
			D_GOTO(out, rc = -DER_INVAL);
	}

	if (stack->pis_tgt_nr > 0)
		memcpy(ids, stack->pis_tgts, stack->pis_tgt_nr * sizeof(*ids));
	qsort(ids, stack->pis_tgt_nr, sizeof(*ids), incr_u32_cmp);
	for (i = 1; i < stack->pis_tgt_nr; i++) {
		if (ids[i] == ids[i - 1])
			D_GOTO(out, rc = -DER_INVAL);
	}

	if (incr_ok) {
		/* The members of the windows which the batch covers are the last ones. */
		for (i = 0; i < stack->pis_reint_win_nr; i++)
			top_nr += stack->pis_wins[stack->pis_win_nr - 1 - i].iw_tgt_nr;
		D_ASSERT(top_nr <= stack->pis_tgt_nr);
		if (top_nr > 0)
			memcpy(ids, stack->pis_tgts + (stack->pis_tgt_nr - top_nr),
			       top_nr * sizeof(*ids));
		qsort(ids, top_nr, sizeof(*ids), incr_u32_cmp);

		for (i = 0; i < stack->pis_reint_nr; i++) {
			if (stack->pis_reint[i].irt_state != IRT_UP)
				continue;
			if (top_nr == 0 || bsearch(&stack->pis_reint[i].irt_id, ids, top_nr,
						   sizeof(*ids), incr_u32_cmp) == NULL)
				D_GOTO(out, rc = -DER_INVAL);
		}
	}
out:
	D_FREE(ids);
	return rc;
}

int
pool_incr_stack_decode(const void *buf, size_t len, struct pool_incr_stack **stackp)
{
	const struct pool_incr_win_stack *iws = buf;
	const struct pool_incr_win       *wins;
	const uint32_t                   *tgts;
	const struct pool_incr_reint_tgt *reint;
	struct pool_incr_stack           *stack;
	uint64_t                          tgt_nr = 0;
	uint32_t                          i;
	int                               rc;

	if (buf == NULL || len < sizeof(*iws))
		return -DER_INVAL;
	if (iws->iws_layout != POOL_INCR_WIN_LAYOUT)
		return -DER_NOTSUPPORTED;
	if (iws->iws_win_nr > POOL_INCR_WIN_MAX_LIMIT || iws->iws_pad != 0 ||
	    (iws->iws_flags & ~(IWS_F_BASE_HEALTHY | IWS_F_REINT_INCR | IWS_F_REINT_INVALID)))
		return -DER_INVAL;
	/* Bound the counts by the length before they are used to compute a size. */
	if (iws->iws_tgt_nr > len / sizeof(uint32_t) ||
	    iws->iws_reint_nr > len / sizeof(struct pool_incr_reint_tgt) ||
	    len != incr_stack_size(iws->iws_win_nr, iws->iws_tgt_nr, iws->iws_reint_nr))
		return -DER_INVAL;

	wins  = (const struct pool_incr_win *)(iws + 1);
	tgts  = (const uint32_t *)(wins + iws->iws_win_nr);
	reint = (const struct pool_incr_reint_tgt *)(tgts + iws->iws_tgt_nr);

	for (i = 0; i < iws->iws_win_nr; i++) {
		if (wins[i].iw_tgt_nr == 0)
			return -DER_INVAL;
		tgt_nr += wins[i].iw_tgt_nr;
	}
	if (tgt_nr != iws->iws_tgt_nr)
		return -DER_INVAL;

	for (i = 0; i < iws->iws_reint_nr; i++) {
		if (reint[i].irt_state < IRT_UP || reint[i].irt_state > IRT_EXCLUDED ||
		    reint[i].irt_pad != 0)
			return -DER_INVAL;
	}
	if (iws->iws_reint_nr == 0 &&
	    ((iws->iws_flags & (IWS_F_REINT_INCR | IWS_F_REINT_INVALID)) ||
	     iws->iws_reint_win_nr != 0))
		return -DER_INVAL;
	if (iws->iws_reint_win_nr > iws->iws_win_nr)
		return -DER_INVAL;
	if (iws->iws_win_nr == 0 && (iws->iws_flags & IWS_F_BASE_HEALTHY))
		return -DER_INVAL;

	D_ALLOC_PTR(stack);
	if (stack == NULL)
		return -DER_NOMEM;

	stack->pis_map_ver      = iws->iws_map_ver;
	stack->pis_flags        = iws->iws_flags;
	stack->pis_win_nr       = iws->iws_win_nr;
	stack->pis_tgt_nr       = iws->iws_tgt_nr;
	stack->pis_reint_win_nr = iws->iws_reint_win_nr;
	stack->pis_reint_nr     = iws->iws_reint_nr;
	if (iws->iws_win_nr > 0)
		memcpy(stack->pis_wins, wins, iws->iws_win_nr * sizeof(*wins));

	if (iws->iws_tgt_nr > 0) {
		D_ALLOC_ARRAY(stack->pis_tgts, iws->iws_tgt_nr);
		if (stack->pis_tgts == NULL)
			D_GOTO(err, rc = -DER_NOMEM);
		memcpy(stack->pis_tgts, tgts, iws->iws_tgt_nr * sizeof(*tgts));
	}

	if (iws->iws_reint_nr > 0) {
		D_ALLOC_ARRAY(stack->pis_reint, iws->iws_reint_nr);
		if (stack->pis_reint == NULL)
			D_GOTO(err, rc = -DER_NOMEM);
		memcpy(stack->pis_reint, reint, iws->iws_reint_nr * sizeof(*reint));
	}

	rc = incr_stack_check(stack);
	if (rc != 0)
		goto err;

	*stackp = stack;
	return 0;
err:
	pool_incr_stack_free(stack);
	return rc;
}

int
pool_incr_stack_encode(struct pool_incr_stack *stack, void **bufp, size_t *lenp)
{
	struct pool_incr_win_stack *iws;
	struct pool_incr_win       *wins;
	uint32_t                   *tgts;
	struct pool_incr_reint_tgt *reint;
	size_t                      len;

	*bufp = NULL;
	*lenp = 0;
	if (stack == NULL || (stack->pis_win_nr == 0 && stack->pis_reint_nr == 0))
		return 0;

	len = incr_stack_size(stack->pis_win_nr, stack->pis_tgt_nr, stack->pis_reint_nr);
	D_ALLOC(iws, len);
	if (iws == NULL)
		return -DER_NOMEM;

	iws->iws_layout       = POOL_INCR_WIN_LAYOUT;
	iws->iws_map_ver      = stack->pis_map_ver;
	iws->iws_win_nr       = stack->pis_win_nr;
	iws->iws_flags        = stack->pis_flags;
	iws->iws_tgt_nr       = stack->pis_tgt_nr;
	iws->iws_reint_win_nr = stack->pis_reint_win_nr;
	iws->iws_reint_nr     = stack->pis_reint_nr;

	wins  = (struct pool_incr_win *)(iws + 1);
	tgts  = (uint32_t *)(wins + iws->iws_win_nr);
	reint = (struct pool_incr_reint_tgt *)(tgts + iws->iws_tgt_nr);
	if (stack->pis_win_nr > 0)
		memcpy(wins, stack->pis_wins, stack->pis_win_nr * sizeof(*wins));
	if (stack->pis_tgt_nr > 0)
		memcpy(tgts, stack->pis_tgts, stack->pis_tgt_nr * sizeof(*tgts));
	if (stack->pis_reint_nr > 0)
		memcpy(reint, stack->pis_reint, stack->pis_reint_nr * sizeof(*reint));

	*bufp = iws;
	*lenp = len;
	return 0;
}

bool
pool_incr_stack_valid(struct pool_incr_stack *stack, struct pool_map *map)
{
	const uint32_t      member = PO_COMP_ST_DOWN | PO_COMP_ST_DOWNOUT | PO_COMP_ST_UP;
	struct pool_target *tgt;
	uint32_t            i;

	if (stack->pis_map_ver != pool_map_get_version(map))
		return false;

	for (i = 0; i < stack->pis_tgt_nr; i++) {
		if (pool_map_find_target(map, stack->pis_tgts[i], &tgt) != 1 ||
		    !(tgt->ta_comp.co_status & member))
			return false;
	}

	for (i = 0; i < stack->pis_reint_nr; i++) {
		if (stack->pis_reint[i].irt_state != IRT_UP)
			continue;
		if (pool_map_find_target(map, stack->pis_reint[i].irt_id, &tgt) != 1 ||
		    tgt->ta_comp.co_status != PO_COMP_ST_UP ||
		    tgt->ta_comp.co_in_ver != stack->pis_reint[i].irt_in_ver)
			return false;
	}

	return true;
}

int
pool_incr_stack_load(const void *buf, size_t len, struct pool_map *map,
		     struct pool_incr_stack **stackp)
{
	struct pool_incr_stack *stack;
	int                     rc;

	*stackp = NULL;
	if (buf == NULL)
		return 0;

	rc = pool_incr_stack_decode(buf, len, &stack);
	if (rc != 0)
		return rc;

	if (!pool_incr_stack_valid(stack, map)) {
		pool_incr_stack_free(stack);
		return -DER_STALE;
	}

	*stackp = stack;
	return 0;
}

/* Whether any domain below \a dom, itself included unless it is the root, matches. */
static bool
incr_dom_match(struct pool_domain *dom, bool (*match)(struct pool_component *comp))
{
	int i;

	if (dom->do_comp.co_type != PO_COMP_TP_ROOT && match(&dom->do_comp))
		return true;

	for (i = 0; dom->do_children != NULL && i < dom->do_child_nr; i++) {
		if (incr_dom_match(&dom->do_children[i], match))
			return true;
	}

	return false;
}

static bool
incr_comp_user_fault(struct pool_component *comp)
{
	return comp->co_type != PO_COMP_TP_RANK && comp->co_type != PO_COMP_TP_NODE &&
	       comp->co_type != PO_COMP_TP_PERF;
}

static bool
incr_comp_unstable(struct pool_component *comp)
{
	return comp->co_status & (PO_COMP_ST_DOWN | PO_COMP_ST_DRAIN | PO_COMP_ST_UP);
}

static bool
incr_comp_not_upin(struct pool_component *comp)
{
	return comp->co_status != PO_COMP_ST_UPIN;
}

static bool
incr_map_dom_match(struct pool_map *map, bool (*match)(struct pool_component *comp))
{
	struct pool_domain *root = NULL;
	int                 rc;

	rc = pool_map_find_domain(map, PO_COMP_TP_ROOT, PO_COMP_ID_ALL, &root);
	D_ASSERT(rc == 1 && root != NULL);

	return incr_dom_match(root, match);
}

bool
pool_incr_cfg_supported(struct pool_map *map, const struct pool_incr_cfg *cfg)
{
	if (!cfg->pic_jump_map)
		return false;
	if (cfg->pic_obj_ver != 1 && cfg->pic_obj_ver != 2)
		return false;
	/* Only the standard levels: performance domain (optional), node, rank and target. */
	if (incr_map_dom_match(map, incr_comp_user_fault))
		return false;

	return true;
}

static bool
incr_set_has(const uint32_t *set, uint32_t nr, uint32_t id)
{
	return nr > 0 && bsearch(&id, set, nr, sizeof(id), incr_u32_cmp) != NULL;
}

/* The members of the top \a k windows are at the end of pis_tgts. */
static uint32_t
incr_top_nr(struct pool_incr_stack *stack, uint32_t k)
{
	uint32_t nr = 0;
	uint32_t i;

	D_ASSERT(k <= stack->pis_win_nr);
	for (i = 0; i < k; i++)
		nr += stack->pis_wins[stack->pis_win_nr - 1 - i].iw_tgt_nr;

	return nr;
}

/* Whether all of \a ids, sorted and without duplicates, are among the \a nr last members. */
static bool
incr_subset_of_top(struct pool_incr_stack *stack, uint32_t nr, const uint32_t *ids, uint32_t id_nr)
{
	const uint32_t *top = stack->pis_tgts + (stack->pis_tgt_nr - nr);
	uint32_t        i;
	uint32_t        j;

	for (i = 0; i < id_nr; i++) {
		for (j = 0; j < nr; j++) {
			if (top[j] == ids[i])
				break;
		}
		if (j == nr)
			return false;
	}

	return true;
}

/*
 * The number of windows, from the top, whose members are exactly \a ids (sorted, without
 * duplicates), 0 if there is none.
 */
static uint32_t
incr_align(struct pool_incr_stack *stack, const uint32_t *ids, uint32_t id_nr)
{
	uint32_t k;

	if (stack == NULL)
		return 0;

	for (k = 1; k <= stack->pis_win_nr; k++) {
		uint32_t nr = incr_top_nr(stack, k);

		if (nr > id_nr)
			break;
		/* A target is a member of one window only: same number and subset is equal. */
		if (nr == id_nr)
			return incr_subset_of_top(stack, nr, ids, id_nr) ? k : 0;
	}

	return 0;
}

static bool
incr_align_satisfies(struct pool_incr_stack *stack, uint32_t k)
{
	return k == 1 ||
	       (k != 0 && k == stack->pis_win_nr && (stack->pis_flags & IWS_F_BASE_HEALTHY));
}

/* The last \a nr members which are not in \a ids: what to add to \a ids. */
static int
incr_eval_add(struct pool_incr_stack *stack, uint32_t nr, const uint32_t *ids, uint32_t id_nr,
	      struct pool_incr_eval *eval)
{
	const uint32_t *top = stack->pis_tgts + (stack->pis_tgt_nr - nr);
	uint32_t        i;

	D_ALLOC_ARRAY(eval->pie_add, nr);
	if (eval->pie_add == NULL)
		return -DER_NOMEM;

	for (i = 0; i < nr; i++) {
		if (!incr_set_has(ids, id_nr, top[i]))
			eval->pie_add[eval->pie_add_nr++] = top[i];
	}

	if (eval->pie_add_nr == 0)
		D_FREE(eval->pie_add);

	return 0;
}

static int
incr_ids_dup(const uint32_t *tgts, uint32_t tgt_nr, uint32_t **idsp, uint32_t *id_nrp)
{
	uint32_t *ids;
	uint32_t  nr = 0;
	uint32_t  i;

	*idsp   = NULL;
	*id_nrp = 0;
	if (tgt_nr == 0)
		return 0;

	D_ALLOC_ARRAY(ids, tgt_nr);
	if (ids == NULL)
		return -DER_NOMEM;
	memcpy(ids, tgts, tgt_nr * sizeof(*ids));
	qsort(ids, tgt_nr, sizeof(*ids), incr_u32_cmp);
	for (i = 0; i < tgt_nr; i++) {
		if (nr == 0 || ids[nr - 1] != ids[i])
			ids[nr++] = ids[i];
	}

	*idsp   = ids;
	*id_nrp = nr;
	return 0;
}

void
pool_incr_eval_fini(struct pool_incr_eval *eval)
{
	D_FREE(eval->pie_add);
	eval->pie_add_nr = 0;
}

int
pool_incr_eval(struct pool_map *map, struct pool_incr_stack *stack, bool unreadable,
	       const struct pool_incr_cfg *cfg, const uint32_t *tgts, uint32_t tgt_nr,
	       struct pool_incr_eval *eval)
{
	uint32_t *ids = NULL;
	uint32_t  id_nr;
	uint32_t  all_nr;
	uint32_t  k;
	int       rc;

	memset(eval, 0, sizeof(*eval));

	if (!cfg->pic_upgraded) {
		eval->pie_reason = POOL_INCR_POOL_NOT_UPGRADED;
		return 0;
	}
	if (!pool_incr_cfg_supported(map, cfg)) {
		eval->pie_reason = POOL_INCR_POOL_CONFIG;
		return 0;
	}
	if (unreadable) {
		eval->pie_reason = POOL_INCR_RECORD_UNREADABLE;
		return 0;
	}
	if (stack == NULL || stack->pis_win_nr == 0) {
		eval->pie_reason = POOL_INCR_NO_WINDOW;
		return 0;
	}

	rc = incr_ids_dup(tgts, tgt_nr, &ids, &id_nr);
	if (rc != 0)
		return rc;

	all_nr = stack->pis_tgt_nr;
	k      = incr_align(stack, ids, id_nr);
	if (incr_align_satisfies(stack, k)) {
		eval->pie_incr   = true;
		eval->pie_reason = POOL_INCR_SATISFIED;
		eval->pie_win_nr = k;
	} else if (k != 0) {
		eval->pie_reason = POOL_INCR_ALIGNED_NOT_ALL;
		eval->pie_win_nr = k;
		if (stack->pis_flags & IWS_F_BASE_HEALTHY)
			rc = incr_eval_add(stack, all_nr, ids, id_nr, eval);
	} else if (id_nr > 0 && incr_subset_of_top(stack, incr_top_nr(stack, 1), ids, id_nr)) {
		eval->pie_reason = POOL_INCR_NOT_TOP_WINDOW;
		rc               = incr_eval_add(stack, incr_top_nr(stack, 1), ids, id_nr, eval);
	} else {
		eval->pie_reason = POOL_INCR_NOT_ALIGNED;
		if (id_nr > 0 && (stack->pis_flags & IWS_F_BASE_HEALTHY) &&
		    incr_subset_of_top(stack, all_nr, ids, id_nr))
			rc = incr_eval_add(stack, all_nr, ids, id_nr, eval);
	}

	D_FREE(ids);
	if (rc != 0)
		pool_incr_eval_fini(eval);
	return rc;
}

static int
incr_snap_tgt_cmp(const void *a, const void *b)
{
	const struct pool_incr_snap_tgt *x = a;
	const struct pool_incr_snap_tgt *y = b;

	return x->ist_id < y->ist_id ? -1 : (x->ist_id > y->ist_id ? 1 : 0);
}

static int
incr_snap_dom_cmp(const void *a, const void *b)
{
	const struct pool_incr_snap_dom *x = a;
	const struct pool_incr_snap_dom *y = b;

	if (x->isd_type != y->isd_type)
		return x->isd_type < y->isd_type ? -1 : 1;
	return x->isd_id < y->isd_id ? -1 : (x->isd_id > y->isd_id ? 1 : 0);
}

/* The number of domains below \a dom; if \a doms is not NULL they are stored there. */
static uint32_t
incr_snap_doms(struct pool_domain *dom, struct pool_incr_snap_dom *doms)
{
	uint32_t nr = 0;
	int      i;

	for (i = 0; dom->do_children != NULL && i < dom->do_child_nr; i++) {
		struct pool_domain *child = &dom->do_children[i];

		if (doms != NULL) {
			doms[nr].isd_type   = child->do_comp.co_type;
			doms[nr].isd_id     = child->do_comp.co_id;
			doms[nr].isd_status = child->do_comp.co_status;
		}
		nr++;
		nr += incr_snap_doms(child, doms != NULL ? &doms[nr] : NULL);
	}

	return nr;
}

void
pool_incr_snap_free(struct pool_incr_snap *snap)
{
	if (snap == NULL)
		return;
	D_FREE(snap->isn_tgts);
	D_FREE(snap->isn_doms);
	D_FREE(snap);
}

int
pool_incr_snap_create(struct pool_map *map, bool busy, struct pool_incr_snap **snapp)
{
	struct pool_incr_snap *snap;
	struct pool_target    *tgts = pool_map_targets(map);
	uint32_t               nr   = pool_map_target_nr(map);
	struct pool_domain    *root = NULL;
	bool                   upin = true;
	uint32_t               i;
	int                    rc;

	rc = pool_map_find_domain(map, PO_COMP_TP_ROOT, PO_COMP_ID_ALL, &root);
	D_ASSERT(rc == 1 && root != NULL);

	D_ALLOC_PTR(snap);
	if (snap == NULL)
		return -DER_NOMEM;
	D_ALLOC_ARRAY(snap->isn_tgts, nr);
	if (snap->isn_tgts == NULL) {
		D_FREE(snap);
		return -DER_NOMEM;
	}

	snap->isn_dom_nr = incr_snap_doms(root, NULL);
	if (snap->isn_dom_nr > 0) {
		D_ALLOC_ARRAY(snap->isn_doms, snap->isn_dom_nr);
		if (snap->isn_doms == NULL) {
			pool_incr_snap_free(snap);
			return -DER_NOMEM;
		}
		incr_snap_doms(root, snap->isn_doms);
		qsort(snap->isn_doms, snap->isn_dom_nr, sizeof(*snap->isn_doms), incr_snap_dom_cmp);
	}

	snap->isn_map_ver = pool_map_get_version(map);
	snap->isn_tgt_nr  = nr;
	snap->isn_stable  = !busy && !incr_map_dom_match(map, incr_comp_unstable);
	for (i = 0; i < nr; i++) {
		struct pool_component     *comp = &tgts[i].ta_comp;
		struct pool_incr_snap_tgt *stgt = &snap->isn_tgts[i];

		stgt->ist_id     = comp->co_id;
		stgt->ist_status = comp->co_status;
		stgt->ist_in_ver = comp->co_in_ver;
		/* As update_one_tgt() tells them apart when it reverts a target which is UP. */
		stgt->ist_reint = comp->co_status == PO_COMP_ST_UP && comp->co_fseq >= comp->co_ver;
		if (incr_comp_unstable(comp))
			snap->isn_stable = false;
		if (incr_comp_not_upin(comp))
			upin = false;
	}
	snap->isn_healthy =
	    snap->isn_stable && upin && !incr_map_dom_match(map, incr_comp_not_upin);
	qsort(snap->isn_tgts, nr, sizeof(*snap->isn_tgts), incr_snap_tgt_cmp);

	*snapp = snap;
	return 0;
}

static const struct pool_incr_snap_tgt *
incr_snap_find(const struct pool_incr_snap *snap, uint32_t id)
{
	struct pool_incr_snap_tgt key = {.ist_id = id};

	if (snap->isn_tgt_nr == 0)
		return NULL;
	return bsearch(&key, snap->isn_tgts, snap->isn_tgt_nr, sizeof(key), incr_snap_tgt_cmp);
}

/*
 * Whether the status of a domain below \a dom changed while none of the targets of that
 * domain changed its status: a change of the pool map which is not one of those of the
 * targets, e.g. a rank excluded as a whole after its targets had been excluded.
 */
static bool
incr_dom_only_change(const struct pool_incr_snap *before, struct pool_domain *dom)
{
	int i;
	int j;

	for (i = 0; dom->do_children != NULL && i < dom->do_child_nr; i++) {
		struct pool_domain              *child = &dom->do_children[i];
		struct pool_incr_snap_dom        key   = {.isd_type = child->do_comp.co_type,
							  .isd_id   = child->do_comp.co_id};
		const struct pool_incr_snap_dom *sdom  = NULL;

		if (before->isn_dom_nr > 0)
			sdom = bsearch(&key, before->isn_doms, before->isn_dom_nr, sizeof(key),
				       incr_snap_dom_cmp);
		/* A new domain comes with new targets, which is a change of targets. */
		if (sdom != NULL && sdom->isd_status != child->do_comp.co_status) {
			for (j = 0; j < child->do_target_nr; j++) {
				const struct pool_incr_snap_tgt *stgt;

				stgt = incr_snap_find(before, child->do_targets[j].ta_comp.co_id);
				if (stgt == NULL ||
				    stgt->ist_status != child->do_targets[j].ta_comp.co_status)
					break;
			}
			if (j == child->do_target_nr)
				return true;
		}

		if (incr_dom_only_change(before, child))
			return true;
	}

	return false;
}

static struct pool_incr_reint_tgt *
incr_batch_find(struct pool_incr_stack *stack, uint32_t id, uint32_t in_ver)
{
	uint32_t i;

	for (i = 0; i < stack->pis_reint_nr; i++) {
		if (stack->pis_reint[i].irt_id == id && stack->pis_reint[i].irt_in_ver == in_ver)
			return &stack->pis_reint[i];
	}

	return NULL;
}

static bool
incr_batch_has(struct pool_incr_stack *stack, uint32_t state)
{
	uint32_t i;

	for (i = 0; i < stack->pis_reint_nr; i++) {
		if (stack->pis_reint[i].irt_state == state)
			return true;
	}

	return false;
}

static void
incr_batch_drop(struct pool_incr_stack *stack)
{
	D_FREE(stack->pis_reint);
	stack->pis_reint_nr     = 0;
	stack->pis_reint_win_nr = 0;
	stack->pis_flags &= ~(IWS_F_REINT_INCR | IWS_F_REINT_INVALID);
}

/* Remove all the windows; a batch which keeps its data and is not done loses its proof. */
static void
incr_wins_invalidate(struct pool_incr_stack *stack)
{
	D_FREE(stack->pis_tgts);
	stack->pis_tgt_nr       = 0;
	stack->pis_win_nr       = 0;
	stack->pis_reint_win_nr = 0;
	stack->pis_flags &= ~IWS_F_BASE_HEALTHY;
	if ((stack->pis_flags & IWS_F_REINT_INCR) && incr_batch_has(stack, IRT_UP))
		stack->pis_flags |= IWS_F_REINT_INVALID;
}

/* A member became UPIN: it leaves its window, and a window without member is removed. */
static void
incr_wins_remove(struct pool_incr_stack *stack, uint32_t id)
{
	uint32_t pos = 0;
	uint32_t w;
	uint32_t i;

	for (w = 0; w < stack->pis_win_nr; w++) {
		for (i = 0; i < stack->pis_wins[w].iw_tgt_nr; i++) {
			if (stack->pis_tgts[pos + i] == id)
				goto found;
		}
		pos += stack->pis_wins[w].iw_tgt_nr;
	}
	return;

found:
	memmove(&stack->pis_tgts[pos + i], &stack->pis_tgts[pos + i + 1],
		(stack->pis_tgt_nr - (pos + i + 1)) * sizeof(*stack->pis_tgts));
	stack->pis_tgt_nr--;
	if (--stack->pis_wins[w].iw_tgt_nr > 0)
		return;

	memmove(&stack->pis_wins[w], &stack->pis_wins[w + 1],
		(stack->pis_win_nr - (w + 1)) * sizeof(*stack->pis_wins));
	stack->pis_win_nr--;
	/* The batch covers windows from the top: one of them, unless it covers none. */
	if (stack->pis_reint_win_nr > stack->pis_win_nr - w)
		stack->pis_reint_win_nr--;
	/* The baseline of the window which is the oldest one now is not known to be healthy. */
	if (w == 0 || stack->pis_win_nr == 0)
		stack->pis_flags &= ~IWS_F_BASE_HEALTHY;
}

static int
incr_tgts_grow(struct pool_incr_stack *stack, uint32_t more)
{
	uint32_t *tgts;

	D_REALLOC_ARRAY(tgts, stack->pis_tgts, stack->pis_tgt_nr, stack->pis_tgt_nr + more);
	if (tgts == NULL)
		return -DER_NOMEM;
	stack->pis_tgts = tgts;
	return 0;
}

/* Whether all the members of the top window were DOWN before the change. */
static bool
incr_top_all_down(struct pool_incr_stack *stack, const struct pool_incr_snap *before)
{
	uint32_t nr;
	uint32_t i;

	if (stack->pis_win_nr == 0)
		return false;

	nr = incr_top_nr(stack, 1);
	for (i = 0; i < nr; i++) {
		const struct pool_incr_snap_tgt *stgt;

		stgt = incr_snap_find(before, stack->pis_tgts[stack->pis_tgt_nr - nr + i]);
		if (stgt == NULL || stgt->ist_status != PO_COMP_ST_DOWN)
			return false;
	}

	return true;
}

/* The targets of \a ids were excluded from UPIN: open a window, join the top one, or neither. */
static int
incr_wins_exclude(struct pool_incr_stack *stack, const struct pool_incr_snap *before,
		  uint32_t open_ver, const uint32_t *ids, uint32_t id_nr, uint32_t win_max,
		  bool *invalid)
{
	int rc;

	if (before->isn_stable) {
		if (stack->pis_win_nr >= win_max) {
			/* Give up the oldest windows, and with them what is known of the baseline.
			 */
			uint32_t drop    = stack->pis_win_nr - win_max + 1;
			uint32_t drop_nr = 0;
			uint32_t i;

			for (i = 0; i < drop; i++)
				drop_nr += stack->pis_wins[i].iw_tgt_nr;
			memmove(stack->pis_tgts, stack->pis_tgts + drop_nr,
				(stack->pis_tgt_nr - drop_nr) * sizeof(*stack->pis_tgts));
			stack->pis_tgt_nr -= drop_nr;
			memmove(stack->pis_wins, stack->pis_wins + drop,
				(stack->pis_win_nr - drop) * sizeof(*stack->pis_wins));
			stack->pis_win_nr -= drop;
			stack->pis_flags &= ~IWS_F_BASE_HEALTHY;
		} else if (stack->pis_win_nr == 0 && before->isn_healthy) {
			stack->pis_flags |= IWS_F_BASE_HEALTHY;
		}

		rc = incr_tgts_grow(stack, id_nr);
		if (rc != 0)
			return rc;
		stack->pis_wins[stack->pis_win_nr].iw_open_ver = open_ver;
		stack->pis_wins[stack->pis_win_nr].iw_tgt_nr   = id_nr;
		stack->pis_win_nr++;
	} else if (incr_top_all_down(stack, before)) {
		rc = incr_tgts_grow(stack, id_nr);
		if (rc != 0)
			return rc;
		stack->pis_wins[stack->pis_win_nr - 1].iw_tgt_nr += id_nr;
	} else {
		*invalid = true;
		return 0;
	}

	memcpy(stack->pis_tgts + stack->pis_tgt_nr, ids, id_nr * sizeof(*ids));
	stack->pis_tgt_nr += id_nr;
	return 0;
}

/* The targets of \a ids became UP by a reintegration: they are the batch from now on. */
static int
incr_batch_start(struct pool_incr_stack *stack, struct pool_map *after, uint32_t *ids,
		 uint32_t id_nr, const struct pool_incr_eval *eval, bool *invalid)
{
	struct pool_target *tgt;
	uint32_t            k;
	uint32_t            i;

	incr_batch_drop(stack);
	D_ALLOC_ARRAY(stack->pis_reint, id_nr);
	if (stack->pis_reint == NULL)
		return -DER_NOMEM;

	for (i = 0; i < id_nr; i++) {
		pool_map_find_target(after, ids[i], &tgt);
		stack->pis_reint[i].irt_id     = ids[i];
		stack->pis_reint[i].irt_in_ver = tgt->ta_comp.co_in_ver;
		stack->pis_reint[i].irt_state  = IRT_UP;
	}
	stack->pis_reint_nr = id_nr;

	/* By the targets which became UP, whatever was evaluated for the request. */
	qsort(ids, id_nr, sizeof(*ids), incr_u32_cmp);
	k = incr_align(stack, ids, id_nr);
	if (k == 0) {
		*invalid = true;
		return 0;
	}

	stack->pis_reint_win_nr = k;
	if (eval != NULL && eval->pie_incr && incr_align_satisfies(stack, k))
		stack->pis_flags |= IWS_F_REINT_INCR;
	return 0;
}

/*
 * Update \a stack, which is the value of the pool map before the change, or empty. Rules in
 * the order they are applied:
 * 1. Each target of the batch records its outcome: UPIN, reverted, or excluded again.
 * 2. A member which became UPIN leaves its window.
 * 3. The windows are removed by: any change which is none of those handled here, including
 *    a domain which changes its status without any of its targets; a target of the batch
 *    excluded again; a batch reverted in part; a target reverted which kept its data; an
 *    exclusion which neither opens a window nor joins the top one; a reintegration which is
 *    not aligned with the windows.
 * 4. A batch without target which is still UP is forgotten.
 */
static int
incr_stack_update(struct pool_incr_stack *stack, const struct pool_incr_snap *before,
		  struct pool_map *after, int opc, const struct pool_incr_eval *eval,
		  uint32_t win_max)
{
	const uint32_t      down     = PO_COMP_ST_DOWN | PO_COMP_ST_DOWNOUT;
	struct pool_target *tgts     = pool_map_targets(after);
	uint32_t            nr       = pool_map_target_nr(after);
	uint32_t           *excl     = NULL;
	uint32_t            excl_nr  = 0;
	uint32_t           *reint    = NULL;
	uint32_t            reint_nr = 0;
	bool                invalid  = false;
	uint32_t            i;
	int                 rc = 0;

	D_ALLOC_ARRAY(excl, nr);
	D_ALLOC_ARRAY(reint, nr);
	if (excl == NULL || reint == NULL)
		D_GOTO(out, rc = -DER_NOMEM);

	for (i = 0; i < nr; i++) {
		struct pool_component           *comp = &tgts[i].ta_comp;
		const struct pool_incr_snap_tgt *stgt = incr_snap_find(before, comp->co_id);
		struct pool_incr_reint_tgt      *irt;

		if (stgt == NULL) {
			/* a new target: an extension */
			invalid = true;
			continue;
		}
		if (stgt->ist_status == comp->co_status)
			continue;

		switch (stgt->ist_status) {
		case PO_COMP_ST_UPIN:
			if (comp->co_status == PO_COMP_ST_DOWN)
				excl[excl_nr++] = comp->co_id;
			else
				invalid = true;
			break;
		case PO_COMP_ST_DOWN:
		case PO_COMP_ST_DOWNOUT:
			if (comp->co_status == PO_COMP_ST_UP && opc == MAP_REINT)
				reint[reint_nr++] = comp->co_id;
			else if (!(stgt->ist_status == PO_COMP_ST_DOWN &&
				   comp->co_status == PO_COMP_ST_DOWNOUT))
				invalid = true;
			break;
		case PO_COMP_ST_UP:
			irt = incr_batch_find(stack, comp->co_id, stgt->ist_in_ver);
			if (comp->co_status == PO_COMP_ST_UPIN) {
				if (irt != NULL)
					irt->irt_state = IRT_DONE;
				incr_wins_remove(stack, comp->co_id);
			} else if (irt != NULL && (comp->co_status & down) &&
				   opc == MAP_REVERT_REBUILD) {
				irt->irt_state = IRT_REVERTED;
				/*
				 * It kept its data, and its rebuild may have written to it:
				 * what it has is not what the windows say anymore. Only a
				 * batch which was prepared in full, and is reverted as a
				 * whole, leaves the windows as they were.
				 */
				if (stack->pis_flags & IWS_F_REINT_INCR)
					invalid = true;
			} else {
				/* excluded again, or the revert of an extension */
				if (irt != NULL)
					irt->irt_state = IRT_EXCLUDED;
				invalid = true;
			}
			break;
		default:
			/* NEW, DRAIN: an extension, a drain, or the revert of a drain */
			invalid = true;
			break;
		}
	}

	if (incr_batch_has(stack, IRT_REVERTED) &&
	    (incr_batch_has(stack, IRT_UP) || incr_batch_has(stack, IRT_DONE)))
		invalid = true;

	if (!invalid) {
		struct pool_domain *root = NULL;

		rc = pool_map_find_domain(after, PO_COMP_TP_ROOT, PO_COMP_ID_ALL, &root);
		D_ASSERT(rc == 1 && root != NULL);
		rc = 0;
		if (incr_dom_only_change(before, root))
			invalid = true;
	}

	if (excl_nr > 0 && !invalid) {
		rc = incr_wins_exclude(stack, before, pool_map_get_version(after), excl, excl_nr,
				       win_max, &invalid);
		if (rc != 0)
			goto out;
	}

	if (invalid)
		incr_wins_invalidate(stack);
	if (!incr_batch_has(stack, IRT_UP))
		incr_batch_drop(stack);

	if (reint_nr > 0) {
		/*
		 * The pool service does not start a reintegration while targets are UP: a
		 * batch which is left here has no proof to lose anymore, it is replaced.
		 */
		invalid = false;
		rc      = incr_batch_start(stack, after, reint, reint_nr, eval, &invalid);
		if (rc != 0)
			goto out;
		if (invalid)
			incr_wins_invalidate(stack);
	}

	stack->pis_map_ver = pool_map_get_version(after);
out:
	D_FREE(excl);
	D_FREE(reint);
	return rc;
}

/*
 * The value before the change cannot be used. It is not made usable by refreshing its pool
 * map version: what it says of the targets which are UP by a reintegration stays unknown.
 */
static int
incr_stale_update(const void *old, size_t old_len, const struct pool_incr_snap *before,
		  struct pool_map *after, int opc, enum pool_incr_action *action,
		  struct pool_incr_stack **stackp)
{
	struct pool_incr_stack *stack = NULL;
	struct pool_target     *tgt;
	bool                    reint_up = false;
	bool                    still_up = false;
	uint32_t                i;
	int                     rc;

	for (i = 0; i < before->isn_tgt_nr; i++) {
		const struct pool_incr_snap_tgt *stgt = &before->isn_tgts[i];

		if (!stgt->ist_reint)
			continue;
		reint_up = true;
		if (pool_map_find_target(after, stgt->ist_id, &tgt) == 1 &&
		    tgt->ta_comp.co_status == PO_COMP_ST_UP &&
		    tgt->ta_comp.co_in_ver == stgt->ist_in_ver)
			still_up = true;
	}

	if (reint_up && !still_up) {
		*action = POOL_INCR_DELETE;
		return 0;
	}

	if (reint_up) {
		/* Those targets are reverted later: their proof is not valid. */
		rc = pool_incr_stack_decode(old, old_len, &stack);
		if (rc == -DER_NOMEM)
			return rc;
		if (rc != 0 || stack->pis_reint_nr == 0) {
			/* cannot be rewritten: unreadable as it is */
			pool_incr_stack_free(stack);
			*action = POOL_INCR_KEEP;
			return 0;
		}
		D_FREE(stack->pis_tgts);
		stack->pis_tgt_nr       = 0;
		stack->pis_win_nr       = 0;
		stack->pis_reint_win_nr = 0;
		stack->pis_flags &= ~IWS_F_BASE_HEALTHY;
		stack->pis_flags |= IWS_F_REINT_INVALID;
		*stackp = stack;
		*action = POOL_INCR_WRITE;
		return 0;
	}

	if (opc != MAP_REINT) {
		*action = POOL_INCR_DELETE;
		return 0;
	}

	/*
	 * A reintegration: it was prepared in full, as the value was unreadable when it was
	 * evaluated. Replace the value by the proof of this batch, without any window.
	 */
	D_ALLOC_PTR(stack);
	if (stack == NULL)
		return -DER_NOMEM;
	rc = incr_stack_update(stack, before, after, opc, NULL /* eval */, 1 /* win_max */);
	if (rc != 0) {
		pool_incr_stack_free(stack);
		return rc;
	}
	incr_wins_invalidate(stack);
	*stackp = stack;
	*action = POOL_INCR_WRITE;
	return 0;
}

int
pool_incr_map_update(const void *old, size_t old_len, const struct pool_incr_snap *before,
		     struct pool_map *after, int opc, const struct pool_incr_eval *eval,
		     uint32_t win_max, enum pool_incr_action *action, void **newp, size_t *new_lenp)
{
	struct pool_incr_stack *stack = NULL;
	bool                    stale = false;
	int                     rc;

	*action   = POOL_INCR_KEEP;
	*newp     = NULL;
	*new_lenp = 0;

	if (win_max < 1 || win_max > POOL_INCR_WIN_MAX_LIMIT)
		win_max = POOL_INCR_WIN_MAX_DEFAULT;

	if (old != NULL) {
		rc = pool_incr_stack_decode(old, old_len, &stack);
		if (rc == -DER_NOMEM)
			return rc;
		if (rc != 0) {
			stale = true;
		} else if (stack->pis_map_ver != before->isn_map_ver) {
			stale = true;
		} else {
			uint32_t i;

			/* pool_incr_stack_valid(), against the snapshot of the map. */
			for (i = 0; i < stack->pis_tgt_nr && !stale; i++) {
				const struct pool_incr_snap_tgt *stgt;

				stgt = incr_snap_find(before, stack->pis_tgts[i]);
				if (stgt == NULL ||
				    !(stgt->ist_status &
				      (PO_COMP_ST_DOWN | PO_COMP_ST_DOWNOUT | PO_COMP_ST_UP)))
					stale = true;
			}
			for (i = 0; i < stack->pis_reint_nr && !stale; i++) {
				const struct pool_incr_snap_tgt *stgt;

				if (stack->pis_reint[i].irt_state != IRT_UP)
					continue;
				stgt = incr_snap_find(before, stack->pis_reint[i].irt_id);
				if (stgt == NULL || stgt->ist_status != PO_COMP_ST_UP ||
				    stgt->ist_in_ver != stack->pis_reint[i].irt_in_ver)
					stale = true;
			}
		}
		if (stale) {
			pool_incr_stack_free(stack);
			stack = NULL;
		}
	}

	if (stale) {
		rc = incr_stale_update(old, old_len, before, after, opc, action, &stack);
		if (rc != 0 || *action != POOL_INCR_WRITE)
			return rc;
	} else {
		if (stack == NULL) {
			D_ALLOC_PTR(stack);
			if (stack == NULL)
				return -DER_NOMEM;
		}
		rc = incr_stack_update(stack, before, after, opc, eval, win_max);
		if (rc != 0)
			goto out;
	}

	rc = pool_incr_stack_encode(stack, newp, new_lenp);
	if (rc != 0)
		goto out;
	if (*newp != NULL)
		*action = POOL_INCR_WRITE;
	else
		*action = old != NULL ? POOL_INCR_DELETE : POOL_INCR_KEEP;
out:
	pool_incr_stack_free(stack);
	return rc;
}

static bool
incr_map_has_up(struct pool_map *map)
{
	struct pool_target *tgts = pool_map_targets(map);
	uint32_t            nr   = pool_map_target_nr(map);
	uint32_t            i;

	for (i = 0; i < nr; i++) {
		if (tgts[i].ta_comp.co_status == PO_COMP_ST_UP)
			return true;
	}

	return false;
}

int
pool_incr_reint_admit(struct pool_map *map, const uint32_t *tgts, uint32_t tgt_nr)
{
	struct pool_target *tgt;
	uint32_t            i;

	if (!incr_map_has_up(map))
		return 0;

	/* The same request again, with all of its targets UP or UPIN, is not another batch. */
	for (i = 0; i < tgt_nr; i++) {
		if (pool_map_find_target(map, tgts[i], &tgt) == 1 &&
		    (tgt->ta_comp.co_status & (PO_COMP_ST_DOWN | PO_COMP_ST_DOWNOUT)))
			return -DER_BUSY;
	}

	return 0;
}

int
pool_incr_mode_admit(struct pool_map *map, uint32_t cur, uint32_t new_mode)
{
	if (cur == new_mode)
		return 0;
	if (cur != DAOS_REINT_MODE_INCREMENTAL && new_mode != DAOS_REINT_MODE_INCREMENTAL)
		return 0;

	return incr_map_has_up(map) ? -DER_BUSY : 0;
}

enum pool_incr_proof
pool_incr_proof_get(struct pool_incr_stack *stack, uint32_t tgt_id, uint32_t in_ver)
{
	struct pool_incr_reint_tgt *irt;

	if (stack == NULL)
		return POOL_INCR_PROOF_NONE;

	/* A batch which is invalid proves nothing, whatever else the record says. */
	if (stack->pis_flags & IWS_F_REINT_INVALID)
		return POOL_INCR_PROOF_NONE;

	irt = incr_batch_find(stack, tgt_id, in_ver);
	if (irt == NULL || irt->irt_state != IRT_UP)
		return POOL_INCR_PROOF_NONE;

	return (stack->pis_flags & IWS_F_REINT_INCR) ? POOL_INCR_PROOF_INCR : POOL_INCR_PROOF_FULL;
}
