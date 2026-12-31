/**
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
/**
 * ds_pool: what the pool service remembers of reintegrations which did not complete
 *
 * See srv_recov.h.
 */
#define D_LOGFAC DD_FAC(pool)

#include <daos/common.h>
#include <daos/pool_map.h>
#include <daos_prop.h>
#include "srv_incr_win.h"
#include "srv_recov.h"

void
pool_recov_free(struct pool_recov *rec)
{
	if (rec == NULL)
		return;
	D_FREE(rec->pr_paid);
	D_FREE(rec->pr_bases);
	D_FREE(rec->pr_owe);
	D_FREE(rec->pr_closed);
	D_FREE(rec);
}

/* Lists of uint32_t are padded to 8 bytes. */
static size_t
recov_u32_size(uint32_t nr)
{
	return ((size_t)nr + (nr & 1)) * sizeof(uint32_t);
}

static int
recov_round_cmp(const struct pool_recov_round *a, uint32_t id, uint32_t in_ver)
{
	if (a->prr_id != id)
		return a->prr_id < id ? -1 : 1;
	if (a->prr_in_ver != in_ver)
		return a->prr_in_ver < in_ver ? -1 : 1;
	return 0;
}

/* For qsort(). */
static int
recov_round_sort_cmp(const void *a, const void *b)
{
	const struct pool_recov_round *rb = b;

	return recov_round_cmp(a, rb->prr_id, rb->prr_in_ver);
}

static int
recov_base_cmp(const struct pool_recov_base *a, uint32_t id, uint32_t in_ver)
{
	if (a->prb_id != id)
		return a->prb_id < id ? -1 : 1;
	if (a->prb_in_ver != in_ver)
		return a->prb_in_ver < in_ver ? -1 : 1;
	return 0;
}

/* Rounds which began at a version from \a ver_min to \a ver_max, ascending. */
static bool
recov_rounds_valid(const struct pool_recov_round *rounds, uint32_t nr, uint32_t ver_min,
		   uint32_t ver_max)
{
	uint32_t i;

	for (i = 0; i < nr; i++) {
		if (rounds[i].prr_in_ver == 0 || rounds[i].prr_in_ver < ver_min ||
		    rounds[i].prr_in_ver > ver_max)
			return false;
		if (i > 0 &&
		    recov_round_cmp(&rounds[i - 1], rounds[i].prr_id, rounds[i].prr_in_ver) >= 0)
			return false;
	}
	return true;
}

static bool
recov_ids_valid(const uint32_t *ids, uint32_t nr)
{
	uint32_t i;

	for (i = 1; i < nr; i++) {
		if (ids[i - 1] >= ids[i])
			return false;
	}
	return true;
}

int
pool_recov_decode(const void *buf, size_t len, uint32_t map_ver, struct pool_recov **recp)
{
	const struct pool_recov_hdr   *hdr = buf;
	const uint32_t                *owe;
	const struct pool_recov_round *closed;
	const char                    *ptr;
	size_t                         hdr_len;
	size_t                         left;
	struct pool_recov             *rec;
	uint32_t                       i;
	int                            rc;

	D_ALLOC_PTR(rec);
	if (rec == NULL)
		return -DER_NOMEM;
	if (buf == NULL) {
		*recp = rec;
		return 0;
	}

	/*
	 * The layout is the first field of every layout. Layout 2, of builds which were not
	 * released, is not one which is known: its value is not read.
	 */
	if (len < sizeof(hdr->prh_layout))
		D_GOTO(err, rc = -DER_INVAL);
	if (hdr->prh_layout != POOL_RECOV_LAYOUT)
		D_GOTO(err, rc = -DER_NOTSUPPORTED);
	if (len < sizeof(*hdr))
		D_GOTO(err, rc = -DER_INVAL);
	hdr_len = sizeof(*hdr);
	/* prh_pad2 was the number of tasks of builds which were not released. */
	if (hdr->prh_pad != 0 || hdr->prh_pad2 != 0)
		D_GOTO(err, rc = -DER_INVAL);
	/* Bound the counts by the length before they are used to compute a size. */
	if (hdr->prh_owe_nr > len / sizeof(uint32_t) ||
	    hdr->prh_closed_nr > len / sizeof(struct pool_recov_round) ||
	    hdr->prh_paid_nr > len / sizeof(uint32_t) ||
	    hdr->prh_base_nr > len / sizeof(struct pool_recov_base) ||
	    len < hdr_len + recov_u32_size(hdr->prh_owe_nr) +
		      (size_t)hdr->prh_closed_nr * sizeof(*closed))
		D_GOTO(err, rc = -DER_INVAL);
	/* A record of nothing is not kept. */
	if (hdr->prh_owe_nr == 0 && hdr->prh_closed_nr == 0 && hdr->prh_base_nr == 0 &&
	    hdr->prh_dirty_gen == 0 && hdr->prh_debt_seq == 0)
		D_GOTO(err, rc = -DER_INVAL);
	/*
	 * Since the pool was put in debt as a whole the debts are "all but paid": owe is
	 * empty; before, nothing is in paid. Each time counts as a debt which was made.
	 */
	if ((hdr->prh_dirty_gen != 0 && hdr->prh_owe_nr != 0) ||
	    (hdr->prh_dirty_gen == 0 && hdr->prh_paid_nr != 0) ||
	    hdr->prh_debt_seq < hdr->prh_dirty_gen || hdr->prh_debt_seq > POOL_RECOV_DEBT_SEQ_MAX)
		D_GOTO(err, rc = -DER_INVAL);
	/* Not of a pool map which is later than the one it is read with. */
	if (hdr->prh_map_ver > map_ver)
		D_GOTO(err, rc = -DER_INVAL);

	owe = (const uint32_t *)((const char *)buf + hdr_len);
	closed =
	    (const struct pool_recov_round *)((const char *)owe + recov_u32_size(hdr->prh_owe_nr));
	if (!recov_ids_valid(owe, hdr->prh_owe_nr) ||
	    ((hdr->prh_owe_nr & 1) && owe[hdr->prh_owe_nr] != 0))
		D_GOTO(err, rc = -DER_INVAL);
	/* A round began at a version, not later than the value was written with. */
	if (!recov_rounds_valid(closed, hdr->prh_closed_nr, 1, hdr->prh_map_ver))
		D_GOTO(err, rc = -DER_INVAL);

	rec->pr_map_ver = hdr->prh_map_ver;
	if (hdr->prh_owe_nr > 0) {
		D_ALLOC_ARRAY(rec->pr_owe, hdr->prh_owe_nr);
		if (rec->pr_owe == NULL)
			D_GOTO(err, rc = -DER_NOMEM);
		memcpy(rec->pr_owe, owe, hdr->prh_owe_nr * sizeof(*owe));
		rec->pr_owe_nr = hdr->prh_owe_nr;
	}
	if (hdr->prh_closed_nr > 0) {
		D_ALLOC_ARRAY(rec->pr_closed, hdr->prh_closed_nr);
		if (rec->pr_closed == NULL)
			D_GOTO(err, rc = -DER_NOMEM);
		memcpy(rec->pr_closed, closed, hdr->prh_closed_nr * sizeof(*closed));
		rec->pr_closed_nr = hdr->prh_closed_nr;
	}

	ptr  = (const char *)(closed + hdr->prh_closed_nr);
	left = len - (ptr - (const char *)buf);
	/* The targets which paid, the baselines. */
	rec->pr_dirty_gen = hdr->prh_dirty_gen;
	rec->pr_debt_seq  = hdr->prh_debt_seq;
	if (hdr->prh_paid_nr > 0) {
		const uint32_t *paid = (const uint32_t *)ptr;

		if (left < recov_u32_size(hdr->prh_paid_nr) ||
		    !recov_ids_valid(paid, hdr->prh_paid_nr) ||
		    ((hdr->prh_paid_nr & 1) && paid[hdr->prh_paid_nr] != 0))
			D_GOTO(err, rc = -DER_INVAL);
		D_ALLOC_ARRAY(rec->pr_paid, hdr->prh_paid_nr);
		if (rec->pr_paid == NULL)
			D_GOTO(err, rc = -DER_NOMEM);
		memcpy(rec->pr_paid, paid, hdr->prh_paid_nr * sizeof(*paid));
		rec->pr_paid_nr = hdr->prh_paid_nr;
		ptr += recov_u32_size(hdr->prh_paid_nr);
		left -= recov_u32_size(hdr->prh_paid_nr);
	}
	if (hdr->prh_base_nr > 0) {
		const struct pool_recov_base *bases = (const void *)ptr;

		if (left < (size_t)hdr->prh_base_nr * sizeof(*bases))
			D_GOTO(err, rc = -DER_INVAL);
		for (i = 0; i < hdr->prh_base_nr; i++) {
			/* Of a round which began; not of a debt which is not made yet. */
			if (bases[i].prb_in_ver == 0 || bases[i].prb_in_ver > hdr->prh_map_ver ||
			    bases[i].prb_dirty_gen > hdr->prh_dirty_gen)
				D_GOTO(err, rc = -DER_INVAL);
			if (i > 0 && recov_base_cmp(&bases[i - 1], bases[i].prb_id,
						    bases[i].prb_in_ver) >= 0)
				D_GOTO(err, rc = -DER_INVAL);
		}
		D_ALLOC_ARRAY(rec->pr_bases, hdr->prh_base_nr);
		if (rec->pr_bases == NULL)
			D_GOTO(err, rc = -DER_NOMEM);
		memcpy(rec->pr_bases, bases, hdr->prh_base_nr * sizeof(*bases));
		rec->pr_base_nr = hdr->prh_base_nr;
		ptr += hdr->prh_base_nr * sizeof(*bases);
		left -= hdr->prh_base_nr * sizeof(*bases);
	}
	if (left != 0)
		D_GOTO(err, rc = -DER_INVAL);

	*recp = rec;
	return 0;
err:
	pool_recov_free(rec);
	return rc;
}

int
pool_recov_encode(struct pool_recov *rec, uint32_t map_ver, void **bufp, size_t *lenp)
{
	struct pool_recov_hdr *hdr;
	char                  *ptr;
	size_t                 len;

	*bufp = NULL;
	*lenp = 0;
	if (pool_recov_is_empty(rec))
		return 0;

	len = sizeof(*hdr) + recov_u32_size(rec->pr_owe_nr) +
	      (size_t)rec->pr_closed_nr * sizeof(*rec->pr_closed) +
	      recov_u32_size(rec->pr_paid_nr) + (size_t)rec->pr_base_nr * sizeof(*rec->pr_bases);
	D_ALLOC(hdr, len);
	if (hdr == NULL)
		return -DER_NOMEM;

	hdr->prh_layout    = POOL_RECOV_LAYOUT;
	hdr->prh_map_ver   = map_ver;
	hdr->prh_owe_nr    = rec->pr_owe_nr;
	hdr->prh_closed_nr = rec->pr_closed_nr;
	hdr->prh_dirty_gen = rec->pr_dirty_gen;
	hdr->prh_debt_seq  = rec->pr_debt_seq;
	hdr->prh_paid_nr   = rec->pr_paid_nr;
	hdr->prh_base_nr   = rec->pr_base_nr;
	ptr                = (char *)(hdr + 1);
	if (rec->pr_owe_nr > 0)
		memcpy(ptr, rec->pr_owe, rec->pr_owe_nr * sizeof(*rec->pr_owe));
	ptr += recov_u32_size(rec->pr_owe_nr);
	if (rec->pr_closed_nr > 0)
		memcpy(ptr, rec->pr_closed, rec->pr_closed_nr * sizeof(*rec->pr_closed));
	ptr += rec->pr_closed_nr * sizeof(*rec->pr_closed);
	if (rec->pr_paid_nr > 0)
		memcpy(ptr, rec->pr_paid, rec->pr_paid_nr * sizeof(*rec->pr_paid));
	ptr += recov_u32_size(rec->pr_paid_nr);
	if (rec->pr_base_nr > 0)
		memcpy(ptr, rec->pr_bases, rec->pr_base_nr * sizeof(*rec->pr_bases));
	ptr += rec->pr_base_nr * sizeof(*rec->pr_bases);
	D_ASSERT(ptr == (char *)hdr + len);

	*bufp = hdr;
	*lenp = len;
	return 0;
}

bool
pool_recov_is_empty(const struct pool_recov *rec)
{
	/* A pool which was put in debt, or had a debt, is not one of which nothing is known. */
	return rec->pr_owe_nr == 0 && rec->pr_closed_nr == 0 && rec->pr_base_nr == 0 &&
	       rec->pr_dirty_gen == 0 && rec->pr_debt_seq == 0;
}

/* The position of \a id in a list of target IDs, or the one it would be added at. */
static uint32_t
recov_ids_pos(const uint32_t *ids, uint32_t nr, uint32_t id, bool *found)
{
	uint32_t i;

	for (i = 0; i < nr && ids[i] < id; i++)
		;
	*found = i < nr && ids[i] == id;
	return i;
}

static int
recov_ids_add(uint32_t **idsp, uint32_t *nrp, uint32_t id, bool *added)
{
	uint32_t *ids;
	uint32_t  pos;
	bool      found;

	pos    = recov_ids_pos(*idsp, *nrp, id, &found);
	*added = !found;
	if (found)
		return 0;

	D_REALLOC_ARRAY(ids, *idsp, *nrp, *nrp + 1);
	if (ids == NULL)
		return -DER_NOMEM;
	*idsp = ids;
	memmove(&ids[pos + 1], &ids[pos], (*nrp - pos) * sizeof(*ids));
	ids[pos] = id;
	(*nrp)++;
	return 0;
}

static bool
recov_ids_del(uint32_t *ids, uint32_t *nrp, uint32_t id)
{
	uint32_t pos;
	bool     found;

	pos = recov_ids_pos(ids, *nrp, id, &found);
	if (!found)
		return false;
	memmove(&ids[pos], &ids[pos + 1], (*nrp - pos - 1) * sizeof(*ids));
	(*nrp)--;
	return true;
}

bool
pool_recov_owes(struct pool_recov *rec, uint32_t id)
{
	bool found;

	/* Since the pool was put in debt as a whole: all but those which paid. */
	if (rec->pr_dirty_gen != 0) {
		recov_ids_pos(rec->pr_paid, rec->pr_paid_nr, id, &found);
		return !found;
	}
	recov_ids_pos(rec->pr_owe, rec->pr_owe_nr, id, &found);
	return found;
}

int
pool_recov_owe_add(struct pool_recov *rec, uint32_t id)
{
	bool added;
	int  rc;

	if (rec->pr_debt_seq >= POOL_RECOV_DEBT_SEQ_MAX)
		return -DER_OVERFLOW;
	if (rec->pr_dirty_gen != 0) {
		/* It owes again: not one which paid anymore. The others stay as they are. */
		recov_ids_del(rec->pr_paid, &rec->pr_paid_nr, id);
	} else {
		rc = recov_ids_add(&rec->pr_owe, &rec->pr_owe_nr, id, &added);
		if (rc != 0)
			return rc;
	}
	/* Also for a target which owed: who compares the sequence sees that a debt was made. */
	rec->pr_debt_seq++;
	rec->pr_dirty = true;
	return 0;
}

int
pool_recov_owe_del(struct pool_recov *rec, uint32_t id)
{
	bool changed;
	int  rc;

	if (rec->pr_dirty_gen != 0) {
		rc = recov_ids_add(&rec->pr_paid, &rec->pr_paid_nr, id, &changed);
		if (rc != 0)
			return rc;
	} else {
		changed = recov_ids_del(rec->pr_owe, &rec->pr_owe_nr, id);
	}
	if (changed)
		rec->pr_dirty = true;
	return 0;
}

int
pool_recov_distrust_all(struct pool_recov *rec)
{
	/* The count is not used twice: a baseline taken at it would look current again. */
	if (rec->pr_dirty_gen == UINT64_MAX || rec->pr_debt_seq >= POOL_RECOV_DEBT_SEQ_MAX)
		return -DER_OVERFLOW;

	rec->pr_dirty_gen++;
	rec->pr_debt_seq++;
	/* Every target owes: who paid owes again, and the list of who owes says nothing more. */
	rec->pr_paid_nr = 0;
	rec->pr_owe_nr  = 0;
	rec->pr_dirty   = true;
	return 0;
}

/* Forget the baselines of the rounds which are over, as pool_recov_prune() the closed ones. */
static void
recov_bases_prune(struct pool_recov *rec, struct pool_map *map)
{
	struct pool_target *tgt;
	uint32_t            kept = 0;
	uint32_t            i;

	for (i = 0; i < rec->pr_base_nr; i++) {
		struct pool_recov_base *base = &rec->pr_bases[i];

		if (pool_map_find_target(map, base->prb_id, &tgt) != 1 ||
		    tgt->ta_comp.co_status != PO_COMP_ST_UP ||
		    tgt->ta_comp.co_in_ver != base->prb_in_ver)
			continue;
		rec->pr_bases[kept++] = *base;
	}
	if (kept != rec->pr_base_nr) {
		rec->pr_base_nr = kept;
		rec->pr_dirty   = true;
	}
}

int
pool_started_decode(const void *buf, size_t len, struct pool_started *st)
{
	const struct pool_started *val = buf;

	if (buf == NULL)
		return -DER_NONEXIST;
	if (len < sizeof(val->psm_layout))
		return -DER_INVAL;
	if (val->psm_layout != POOL_STARTED_LAYOUT)
		return -DER_NOTSUPPORTED;
	if (len != sizeof(*val) || val->psm_pad != 0)
		return -DER_INVAL;
	/* No chain is all zero; a chain is of a term and of a pool map version. */
	if (val->psm_cookie.pri_seq == 0
		? (val->psm_cookie.pri_term != 0 || val->psm_op != 0 || val->psm_map_ver != 0)
		: (val->psm_cookie.pri_term == 0 || val->psm_op > POOL_RECOV_OP_MAX ||
		   val->psm_map_ver == 0))
		return -DER_INVAL;
	*st = *val;
	return 0;
}

void
pool_started_none(struct pool_started *st)
{
	memset(st, 0, sizeof(*st));
	st->psm_layout = POOL_STARTED_LAYOUT;
}

int
pool_started_begin(struct pool_started *st, const struct pool_recov_inst *cookie, uint32_t op,
		   uint32_t map_ver)
{
	if (cookie->pri_seq == 0 || cookie->pri_term == 0 || op > POOL_RECOV_OP_MAX || map_ver == 0)
		return -DER_INVAL;
	if (pool_started_active(st))
		return -DER_BUSY;
	st->psm_layout  = POOL_STARTED_LAYOUT;
	st->psm_op      = op;
	st->psm_cookie  = *cookie;
	st->psm_map_ver = map_ver;
	st->psm_pad     = 0;
	return 0;
}

static uint32_t
recov_closed_pos(struct pool_recov *rec, uint32_t id, uint32_t in_ver, bool *found)
{
	uint32_t i;

	for (i = 0; i < rec->pr_closed_nr; i++) {
		if (recov_round_cmp(&rec->pr_closed[i], id, in_ver) >= 0)
			break;
	}
	*found = i < rec->pr_closed_nr && recov_round_cmp(&rec->pr_closed[i], id, in_ver) == 0;
	return i;
}

int
pool_recov_close(struct pool_recov *rec, uint32_t id, uint32_t in_ver)
{
	struct pool_recov_round *closed;
	uint32_t                 pos;
	bool                     found;

	pos = recov_closed_pos(rec, id, in_ver, &found);
	if (found)
		return 0;

	D_REALLOC_ARRAY(closed, rec->pr_closed, rec->pr_closed_nr, rec->pr_closed_nr + 1);
	if (closed == NULL)
		return -DER_NOMEM;
	rec->pr_closed = closed;
	memmove(&closed[pos + 1], &closed[pos], (rec->pr_closed_nr - pos) * sizeof(*closed));
	closed[pos].prr_id     = id;
	closed[pos].prr_in_ver = in_ver;
	rec->pr_closed_nr++;
	rec->pr_dirty = true;
	return 0;
}

bool
pool_recov_closed(struct pool_recov *rec, uint32_t id, uint32_t in_ver)
{
	bool found;

	recov_closed_pos(rec, id, in_ver, &found);
	return found;
}

void
pool_recov_prune(struct pool_recov *rec, struct pool_map *map)
{
	struct pool_target *tgt;
	uint32_t            kept = 0;
	uint32_t            i;

	for (i = 0; i < rec->pr_closed_nr; i++) {
		struct pool_recov_round *round = &rec->pr_closed[i];

		/* Not UP in that round anymore: over. */
		if (pool_map_find_target(map, round->prr_id, &tgt) != 1 ||
		    tgt->ta_comp.co_status != PO_COMP_ST_UP ||
		    tgt->ta_comp.co_in_ver != round->prr_in_ver)
			continue;
		rec->pr_closed[kept++] = *round;
	}
	if (kept != rec->pr_closed_nr) {
		rec->pr_closed_nr = kept;
		rec->pr_dirty     = true;
	}
}

int
pool_recov_reint_paid(struct pool_recov *rec, struct pool_map *map, uint32_t ver_before,
		      const uint32_t *ids, uint32_t nr, bool isolated)
{
	struct pool_target *tgt;
	uint32_t            i;
	int                 rc;

	for (i = 0; i < nr; i++) {
		if (pool_map_find_target(map, ids[i], &tgt) != 1 ||
		    tgt->ta_comp.co_status != PO_COMP_ST_UP || tgt->ta_comp.co_in_ver <= ver_before)
			continue;
		if (isolated) {
			/* A payment which cannot be recorded is a debt which stays. */
			(void)pool_recov_owe_del(rec, ids[i]);
			continue;
		}
		if (pool_recov_owes(rec, ids[i]))
			continue;
		rc = pool_recov_owe_add(rec, ids[i]);
		if (rc != 0)
			return rc;
	}
	return 0;
}

uint64_t
pool_recov_debt_seq(const void *buf, size_t len, bool quarantined)
{
	const struct pool_recov_hdr *hdr = buf;

	if (quarantined)
		return UINT64_MAX;
	if (buf == NULL || len == 0)
		return 0;
	if (len < sizeof(*hdr) || hdr->prh_layout != POOL_RECOV_LAYOUT)
		return UINT64_MAX;
	return hdr->prh_debt_seq;
}

void
pool_recov_rounds_fini(struct pool_recov_rounds *rounds)
{
	D_FREE(rounds->prs_rounds);
	rounds->prs_nr = 0;
}

int
pool_recov_kept_rounds(struct pool_map *map, const void *win, size_t win_len, bool incr_mode,
		       struct pool_recov *rec, struct pool_recov_rounds *rounds)
{
	struct pool_target     *tgts  = pool_map_targets(map);
	uint32_t                nr    = pool_map_target_nr(map);
	struct pool_incr_stack *stack = NULL;
	uint32_t                i;
	int                     rc;

	rounds->prs_nr     = 0;
	rounds->prs_rounds = NULL;
	if (nr == 0)
		return 0;

	/* A value which cannot be used proves nothing; see pool_incr_stack_load(). */
	if (incr_mode) {
		rc = pool_incr_stack_load(win, win_len, map, &stack);
		if (rc == -DER_NOMEM)
			return rc;
		if (rc != 0)
			stack = NULL;
	}

	D_ALLOC_ARRAY(rounds->prs_rounds, nr);
	if (rounds->prs_rounds == NULL) {
		pool_incr_stack_free(stack);
		return -DER_NOMEM;
	}

	/*
	 * pool_map_targets() walks the targets by fault domain, not by ID: after an extension
	 * a domain may hold a target with a higher ID than a later domain does.
	 */
	for (i = 0; i < nr; i++) {
		struct pool_component *comp = &tgts[i].ta_comp;

		/* UP by a reintegration, not by an extension: as pool_incr_snap_create(). */
		if (comp->co_status != PO_COMP_ST_UP || comp->co_fseq < comp->co_ver)
			continue;
		if (!(rec != NULL && pool_recov_closed(rec, comp->co_id, comp->co_in_ver)) &&
		    (!incr_mode || pool_incr_proof_get(stack, comp->co_id, comp->co_in_ver) ==
				       POOL_INCR_PROOF_FULL))
			continue;
		rounds->prs_rounds[rounds->prs_nr].prr_id     = comp->co_id;
		rounds->prs_rounds[rounds->prs_nr].prr_in_ver = comp->co_in_ver;
		rounds->prs_nr++;
	}
	pool_incr_stack_free(stack);

	/* Ascending, each round once: what is recorded from them is kept that way. */
	if (rounds->prs_nr > 1)
		qsort(rounds->prs_rounds, rounds->prs_nr, sizeof(*rounds->prs_rounds),
		      recov_round_sort_cmp);
	for (i = 1; i < rounds->prs_nr; i++) {
		if (recov_round_sort_cmp(&rounds->prs_rounds[i - 1], &rounds->prs_rounds[i]) == 0) {
			D_ERROR("target %u is in the pool map twice\n",
				rounds->prs_rounds[i].prr_id);
			pool_recov_rounds_fini(rounds);
			return -DER_INVAL;
		}
	}
	return 0;
}

int
pool_recov_left(struct pool_recov *rec, const struct pool_recov_rounds *kept,
		struct pool_map *after)
{
	struct pool_target *tgt;
	uint32_t            i;
	int                 rc;

	for (i = 0; i < kept->prs_nr; i++) {
		const struct pool_recov_round *round = &kept->prs_rounds[i];

		if (pool_map_find_target(after, round->prr_id, &tgt) == 1) {
			/* Still in its round. */
			if (tgt->ta_comp.co_status == PO_COMP_ST_UP &&
			    tgt->ta_comp.co_in_ver == round->prr_in_ver)
				continue;
			/* Completed. */
			if (tgt->ta_comp.co_status == PO_COMP_ST_UPIN)
				continue;
		}
		rc = pool_recov_owe_add(rec, round->prr_id);
		if (rc != 0)
			return rc;
	}
	return 0;
}

bool
pool_recov_completes_closed(struct pool_recov *rec, const struct pool_recov_rounds *kept,
			    struct pool_map *after)
{
	struct pool_target *tgt;
	uint32_t            i;

	for (i = 0; i < kept->prs_nr; i++) {
		const struct pool_recov_round *round = &kept->prs_rounds[i];

		if (rec != NULL && !pool_recov_closed(rec, round->prr_id, round->prr_in_ver))
			continue;
		if (pool_map_find_target(after, round->prr_id, &tgt) == 1 &&
		    tgt->ta_comp.co_status == PO_COMP_ST_UPIN)
			return true;
	}
	return false;
}

int
pool_recov_gate(struct pool_recov *rec, enum pool_recov_gate gate, const char **why)
{
	*why = NULL;
	if (rec == NULL) {
		if (gate == PRG_REINT)
			return 0;
		*why = "the record of reintegrations which did not complete cannot be read";
		return -DER_BUSY;
	}
	/* A round which is closed is one of a reintegration which is not reverted yet. */
	if (rec->pr_closed_nr > 0) {
		*why = "a reintegration is being given up and is not reverted yet";
		return -DER_BUSY;
	}
	return 0;
}

int
pool_recov_map_update(struct pool_recov *rec, const struct pool_recov_rounds *kept,
		      struct pool_map *after, uint32_t ver_before, const uint32_t *paid,
		      uint32_t paid_nr, bool isolated, enum pool_recov_action *action, void **newp,
		      size_t *new_lenp, bool *quarantine)
{
	int rc;

	*action     = POOL_RECOV_KEEP;
	*newp       = NULL;
	*new_lenp   = 0;
	*quarantine = rec == NULL;

	if (pool_recov_completes_closed(rec, kept, after))
		return -DER_OP_CANCELED;
	if (rec == NULL)
		return 0;

	/* The debts before the rounds which are over are forgotten. */
	rc = pool_recov_left(rec, kept, after);
	if (rc != 0)
		return rc;
	if (paid_nr > 0) {
		rc = pool_recov_reint_paid(rec, after, ver_before, paid, paid_nr, isolated);
		if (rc != 0)
			return rc;
	}
	pool_recov_prune(rec, after);
	recov_bases_prune(rec, after);
	if (!rec->pr_dirty)
		return 0;

	rc = pool_recov_encode(rec, pool_map_get_version(after), newp, new_lenp);
	if (rc != 0)
		return rc;
	*action = *newp != NULL ? POOL_RECOV_WRITE : POOL_RECOV_DELETE;
	return 0;
}

int
pool_recov_load(const void *buf, size_t len, bool quarantined, uint32_t map_ver,
		struct pool_recov **recp, bool *unreadable)
{
	int rc;

	*recp       = NULL;
	*unreadable = false;
	if (quarantined) {
		*unreadable = true;
		return 0;
	}

	rc = pool_recov_decode(buf, len, map_ver, recp);
	if (rc == -DER_INVAL || rc == -DER_NOTSUPPORTED) {
		*unreadable = true;
		rc          = 0;
	}
	return rc;
}

int
pool_recov_reint_decide(struct pool_recov *rec, struct pool_map *map, const uint32_t *ids,
			uint32_t nr, uint32_t reint_mode, bool protocol, bool *owes)
{
	struct pool_target *tgt;
	bool                found = false;
	uint32_t            i;

	*owes = false;
	/* What the request reintegrates: its targets which are excluded. */
	for (i = 0; i < nr && !found; i++) {
		if (pool_map_find_target(map, ids[i], &tgt) != 1 ||
		    !(tgt->ta_comp.co_status & (PO_COMP_ST_DOWN | PO_COMP_ST_DOWNOUT)))
			continue;
		found = rec == NULL || pool_recov_owes(rec, ids[i]);
	}
	if (!found)
		return 0;

	if (reint_mode == DAOS_REINT_MODE_NO_DATA_SYNC || !protocol)
		return -DER_NOTSUPPORTED;

	*owes = true;
	return 0;
}
