/**
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
/**
 * ds_pool: Preparation of a reintegration, an extension or a manual discard
 *
 * See srv_prep.h.
 */
#define D_LOGFAC DD_FAC(pool)

#include <daos/common.h>
#include <daos_prop.h>
#include <daos/rpc.h>
#include "srv_prep.h"

void
pool_prep_slot_init(struct pool_prep_slot *slot, uint64_t term)
{
	memset(slot, 0, sizeof(*slot));
	slot->pps_term = term;
}

static void
prep_slot_empty(struct pool_prep_slot *slot)
{
	D_FREE(slot->pps_ranks);
	slot->pps_rank_nr = 0;
	slot->pps_state   = POOL_PREP_SLOT_EMPTY;
	memset(&slot->pps_id, 0, sizeof(slot->pps_id));
}

void
pool_prep_slot_fini(struct pool_prep_slot *slot)
{
	prep_slot_empty(slot);
}

static bool
prep_slot_is(struct pool_prep_slot *slot, enum pool_prep_slot_state state,
	     const struct pool_prep_id *id)
{
	return slot->pps_state == state && pool_prep_id_cmp(&slot->pps_id, id) == 0;
}

static bool
prep_cfg_equal(const struct pool_prep_cfg *a, const struct pool_prep_cfg *b)
{
	return a->ppc_map_ver == b->ppc_map_ver && a->ppc_reint_mode == b->ppc_reint_mode &&
	       a->ppc_global_ver == b->ppc_global_ver && a->ppc_enabled == b->ppc_enabled &&
	       a->ppc_debt_seq == b->ppc_debt_seq && a->ppc_policy_seq == b->ppc_policy_seq;
}

int
pool_prep_cfg_change(struct pool_prep_slot *slot)
{
	if (slot->pps_state == POOL_PREP_SLOT_COMMITTING)
		return -DER_BUSY;
	/* Not to be reached; a generation used twice would let a stale screening in. */
	if (slot->pps_cfg_gen == UINT64_MAX)
		return -DER_OVERFLOW;

	prep_slot_empty(slot);
	slot->pps_cfg_gen++;
	return 0;
}

int
pool_prep_attempt_start(struct pool_prep_slot *slot, uint64_t cfg_gen, enum pool_prep_op op,
			const struct pool_prep_cfg *cfg, const d_rank_t *ranks, uint32_t rank_nr,
			struct pool_prep_id *id)
{
	struct pool_prep_grant *grants;
	uint32_t                i;
	uint32_t                j;

	if (op < POOL_PREP_REINT || op > POOL_PREP_DISCARD || rank_nr == 0)
		return -DER_INVAL;
	for (i = 0; i < rank_nr; i++) {
		for (j = 0; j < i; j++) {
			if (ranks[i] == ranks[j])
				return -DER_INVAL;
		}
	}

	if (slot->pps_state == POOL_PREP_SLOT_COMMITTING)
		return -DER_AGAIN;
	if (cfg_gen != slot->pps_cfg_gen)
		return -DER_STALE;
	/* Not to be reached; an attempt ID is never issued twice in a term. */
	if (slot->pps_seq == UINT64_MAX)
		return -DER_OVERFLOW;

	D_ALLOC_ARRAY(grants, rank_nr);
	if (grants == NULL)
		return -DER_NOMEM;
	for (i = 0; i < rank_nr; i++)
		grants[i].ppg_rank = ranks[i];

	/* The attempt which is alive, if any, is given up from here on. */
	prep_slot_empty(slot);
	slot->pps_state       = POOL_PREP_SLOT_ALIVE;
	slot->pps_id.ppi_term = slot->pps_term;
	slot->pps_id.ppi_seq  = ++slot->pps_seq;
	slot->pps_op          = op;
	slot->pps_cfg         = *cfg;
	slot->pps_ranks       = grants;
	slot->pps_rank_nr     = rank_nr;

	*id = slot->pps_id;
	return 0;
}

static struct pool_prep_grant *
prep_grant_find(struct pool_prep_slot *slot, d_rank_t rank)
{
	uint32_t i;

	for (i = 0; i < slot->pps_rank_nr; i++) {
		if (slot->pps_ranks[i].ppg_rank == rank)
			return &slot->pps_ranks[i];
	}

	return NULL;
}

int
pool_prep_attempt_grant(struct pool_prep_slot *slot, const struct pool_prep_id *id, d_rank_t rank,
			uint64_t instance, const struct pool_prep_cfg *cur, bool *dropped)
{
	struct pool_prep_grant *grant;

	if (dropped != NULL)
		*dropped = false;

	/* Given up, committing, of another term, or never started. */
	if (!prep_slot_is(slot, POOL_PREP_SLOT_ALIVE, id))
		return -DER_NO_PERM;

	/* Not a rank the attempt asked: it is not to work for it, the attempt is fine. */
	grant = prep_grant_find(slot, rank);
	if (grant == NULL)
		return -DER_NO_PERM;

	/*
	 * The attempt cannot commit anymore if what it was screened with changed: that comes
	 * first, also for a request which is sent again, so that no rank starts to work for
	 * an attempt which is known to be outdated. Nor can it if the rank was granted before
	 * with another instance: that one lost its state, and may have replied "prepared"
	 * already.
	 */
	if (!prep_cfg_equal(&slot->pps_cfg, cur) ||
	    (grant->ppg_granted && grant->ppg_instance != instance)) {
		prep_slot_empty(slot);
		if (dropped != NULL)
			*dropped = true;
		return -DER_NO_PERM;
	}

	/* The request for the grant was sent again: the same answer. */
	if (grant->ppg_granted)
		return 0;

	grant->ppg_granted  = true;
	grant->ppg_instance = instance;
	return 0;
}

int
pool_prep_attempt_ready(struct pool_prep_slot *slot, const struct pool_prep_id *id, d_rank_t rank,
			uint64_t instance)
{
	struct pool_prep_grant *grant;

	if (!prep_slot_is(slot, POOL_PREP_SLOT_ALIVE, id))
		return -DER_NO_PERM;

	grant = prep_grant_find(slot, rank);
	if (grant == NULL || !grant->ppg_granted || grant->ppg_instance != instance)
		return -DER_NO_PERM;

	return 0;
}

int
pool_prep_commit_begin(struct pool_prep_slot *slot, const struct pool_prep_id *id)
{
	if (!prep_slot_is(slot, POOL_PREP_SLOT_ALIVE, id))
		return -DER_AGAIN;

	slot->pps_state = POOL_PREP_SLOT_COMMITTING;
	return 0;
}

void
pool_prep_commit_end(struct pool_prep_slot *slot, const struct pool_prep_id *id)
{
	if (prep_slot_is(slot, POOL_PREP_SLOT_COMMITTING, id))
		prep_slot_empty(slot);
}

void
pool_prep_attempt_end(struct pool_prep_slot *slot, const struct pool_prep_id *id)
{
	if (prep_slot_is(slot, POOL_PREP_SLOT_ALIVE, id))
		prep_slot_empty(slot);
}

int
pool_prep_commit_check(const struct pool_prep_commit *prep, const struct pool_prep_commit *now,
		       enum pool_prep_commit_diff *diff)
{
	enum pool_prep_commit_diff d = POOL_PREP_SAME;

	if (prep->ppm_cfg.ppc_map_ver != now->ppm_cfg.ppc_map_ver)
		d = POOL_PREP_DIFF_MAP_VER;
	else if (prep->ppm_cfg.ppc_reint_mode != now->ppm_cfg.ppc_reint_mode)
		d = POOL_PREP_DIFF_REINT_MODE;
	else if (prep->ppm_dir_ver != now->ppm_dir_ver)
		d = POOL_PREP_DIFF_CONT_DIR;
	else if (prep->ppm_cfg.ppc_global_ver != now->ppm_cfg.ppc_global_ver ||
		 prep->ppm_cfg.ppc_enabled != now->ppm_cfg.ppc_enabled)
		d = POOL_PREP_DIFF_GLOBAL_VER;
	else if (prep->ppm_incr != now->ppm_incr)
		d = POOL_PREP_DIFF_INCR;
	else if (prep->ppm_owes != now->ppm_owes)
		d = POOL_PREP_DIFF_OWES;
	else if (prep->ppm_cfg.ppc_debt_seq != now->ppm_cfg.ppc_debt_seq)
		d = POOL_PREP_DIFF_DEBT;
	else if (prep->ppm_cfg.ppc_policy_seq != now->ppm_cfg.ppc_policy_seq)
		d = POOL_PREP_DIFF_POLICY;

	if (diff != NULL)
		*diff = d;
	return d == POOL_PREP_SAME ? 0 : -DER_AGAIN;
}

static int
prep_tgt_cmp(const void *a, const void *b)
{
	const struct pool_prep_tgt *x = a;
	const struct pool_prep_tgt *y = b;

	return x->ppt_idx < y->ppt_idx ? -1 : (x->ppt_idx > y->ppt_idx ? 1 : 0);
}

void
pool_prep_params_fini(struct pool_prep_params *params)
{
	D_FREE(params->ppp_tgts);
	params->ppp_tgt_nr = 0;
}

int
pool_prep_params_copy(struct pool_prep_params *dst, const struct pool_prep_params *src)
{
	uint32_t i;

	*dst          = *src;
	dst->ppp_tgts = NULL;
	if (src->ppp_tgt_nr == 0)
		return 0;

	D_ALLOC_ARRAY(dst->ppp_tgts, src->ppp_tgt_nr);
	if (dst->ppp_tgts == NULL)
		return -DER_NOMEM;
	memcpy(dst->ppp_tgts, src->ppp_tgts, src->ppp_tgt_nr * sizeof(*dst->ppp_tgts));
	qsort(dst->ppp_tgts, dst->ppp_tgt_nr, sizeof(*dst->ppp_tgts), prep_tgt_cmp);
	for (i = 1; i < dst->ppp_tgt_nr; i++) {
		if (dst->ppp_tgts[i].ppt_idx == dst->ppp_tgts[i - 1].ppt_idx) {
			pool_prep_params_fini(dst);
			return -DER_INVAL;
		}
	}

	return 0;
}

bool
pool_prep_params_same(const struct pool_prep_params *a, const struct pool_prep_params *b)
{
	uint32_t i;

	if (a->ppp_op != b->ppp_op || a->ppp_reint_mode != b->ppp_reint_mode ||
	    a->ppp_map_ver != b->ppp_map_ver || a->ppp_reset_all != b->ppp_reset_all ||
	    a->ppp_sync_discard != b->ppp_sync_discard || a->ppp_isolate != b->ppp_isolate ||
	    a->ppp_debt_seq != b->ppp_debt_seq || a->ppp_policy_seq != b->ppp_policy_seq ||
	    a->ppp_tgt_nr != b->ppp_tgt_nr)
		return false;

	for (i = 0; i < a->ppp_tgt_nr; i++) {
		if (a->ppp_tgts[i].ppt_idx != b->ppp_tgts[i].ppt_idx ||
		    a->ppp_tgts[i].ppt_fseq != b->ppp_tgts[i].ppt_fseq)
			return false;
	}

	return true;
}

static void
prep_job_free(struct pool_prep_job *job)
{
	if (job == NULL)
		return;
	pool_prep_params_fini(&job->ppj_params);
	D_FREE(job->ppj_cleaned);
	D_FREE(job);
}

void
pool_prep_rank_fini(struct pool_prep_rank *rank)
{
	prep_job_free(rank->ppr_job);
	rank->ppr_job = NULL;
	prep_job_free(rank->ppr_failed);
	rank->ppr_failed = NULL;
	D_FREE(rank->ppr_res);
	rank->ppr_res_nr  = 0;
	rank->ppr_res_cap = 0;
}

static struct pool_prep_res *
prep_res_find(struct pool_prep_rank *rank, uint32_t idx)
{
	uint32_t i;

	for (i = 0; i < rank->ppr_res_nr; i++) {
		if (rank->ppr_res[i].prs_idx == idx)
			return &rank->ppr_res[i];
	}
	return NULL;
}

int
pool_prep_res_reserve(struct pool_prep_rank *rank, const struct pool_prep_params *params)
{
	struct pool_prep_res *res;
	uint32_t              need = rank->ppr_res_nr;
	uint32_t              i;

	if (params->ppp_op == POOL_PREP_DISCARD)
		return 0;
	for (i = 0; i < params->ppp_tgt_nr; i++) {
		if (prep_res_find(rank, params->ppp_tgts[i].ppt_idx) == NULL)
			need++;
	}
	if (need <= rank->ppr_res_cap)
		return 0;

	D_REALLOC_ARRAY(res, rank->ppr_res, rank->ppr_res_cap, need);
	if (res == NULL)
		return -DER_NOMEM;
	rank->ppr_res     = res;
	rank->ppr_res_cap = need;
	return 0;
}

void
pool_prep_res_begin(struct pool_prep_rank *rank, const struct pool_prep_params *params,
		    uint64_t instance)
{
	struct pool_prep_res *res;
	uint32_t              i;

	if (params->ppp_op == POOL_PREP_DISCARD)
		return;
	for (i = 0; i < params->ppp_tgt_nr; i++) {
		res = prep_res_find(rank, params->ppp_tgts[i].ppt_idx);
		if (res == NULL) {
			D_ASSERT(rank->ppr_res_nr < rank->ppr_res_cap);
			res          = &rank->ppr_res[rank->ppr_res_nr++];
			res->prs_idx = params->ppp_tgts[i].ppt_idx;
		} else if (res->prs_instance > instance) {
			continue;
		}
		res->prs_fseq     = params->ppp_tgts[i].ppt_fseq;
		res->prs_instance = instance;
		res->prs_result   = POOL_PREP_RES_PENDING;
		res->prs_rc       = 0;
		res->prs_gen      = 0;
	}
}

void
pool_prep_res_bind(struct pool_prep_rank *rank, uint32_t idx, uint64_t instance, uint64_t gen)
{
	struct pool_prep_res *res = prep_res_find(rank, idx);

	if (res != NULL && res->prs_instance == instance &&
	    res->prs_result == POOL_PREP_RES_PENDING)
		res->prs_gen = gen;
}

void
pool_prep_res_end(struct pool_prep_rank *rank, const struct pool_prep_params *params,
		  uint64_t instance, int rc, bool discarded)
{
	struct pool_prep_res *res;
	uint32_t              i;

	if (params->ppp_op == POOL_PREP_DISCARD)
		return;
	for (i = 0; i < params->ppp_tgt_nr; i++) {
		res = prep_res_find(rank, params->ppp_tgts[i].ppt_idx);
		/* A result is told once. */
		if (res == NULL || res->prs_instance != instance ||
		    res->prs_result != POOL_PREP_RES_PENDING)
			continue;
		if (rc != 0) {
			res->prs_result = POOL_PREP_RES_FAILED;
			res->prs_rc     = rc;
		} else {
			res->prs_result = discarded ? POOL_PREP_RES_DONE : POOL_PREP_RES_NOT_NEEDED;
		}
	}
}

bool
pool_prep_res_current(struct pool_prep_rank *rank, const struct pool_prep_params *params,
		      uint64_t instance, const uint64_t *gens, uint32_t gen_nr)
{
	struct pool_prep_res *res;
	uint32_t              idx;
	uint32_t              i;

	if (params->ppp_op == POOL_PREP_DISCARD)
		return true;
	for (i = 0; i < params->ppp_tgt_nr; i++) {
		idx = params->ppp_tgts[i].ppt_idx;
		res = prep_res_find(rank, idx);
		if (res == NULL || res->prs_instance != instance ||
		    (res->prs_result != POOL_PREP_RES_DONE &&
		     res->prs_result != POOL_PREP_RES_NOT_NEEDED))
			continue;
		if (idx >= gen_nr || gens[idx] == 0 || gens[idx] != res->prs_gen)
			return false;
	}
	return true;
}

enum pool_prep_result
pool_prep_res_get(struct pool_prep_rank *rank, uint32_t idx, uint32_t fseq, uint64_t gen, int *rc)
{
	struct pool_prep_res *res = prep_res_find(rank, idx);

	*rc = 0;
	/* Of another round of the target: nothing is known of this one. */
	if (res == NULL || res->prs_fseq != fseq)
		return POOL_PREP_RES_LOST;
	if (res->prs_result == POOL_PREP_RES_FAILED)
		*rc = res->prs_rc;
	/* It succeeded on another storage than the one which is asked for, or on none. */
	if ((res->prs_result == POOL_PREP_RES_DONE ||
	     res->prs_result == POOL_PREP_RES_NOT_NEEDED) &&
	    (gen == 0 || res->prs_gen != gen))
		return POOL_PREP_RES_LOST;
	return res->prs_result;
}

/* A job which failed is kept for its error only, apart from the job of the pool. */
static void
prep_rank_settle(struct pool_prep_rank *rank)
{
	struct pool_prep_job *job = rank->ppr_job;

	if (job == NULL || job->ppj_phase != POOL_PREP_JOB_FAILED)
		return;

	/* One error is kept: the latest. */
	prep_job_free(rank->ppr_failed);
	D_FREE(job->ppj_cleaned);
	job->ppj_cleaned_nr  = 0;
	job->ppj_cleaned_cap = 0;
	rank->ppr_failed     = job;
	rank->ppr_job        = NULL;
}

/*
 * Whether the request is to be replied the error of the job which failed. Otherwise, with
 * \a stale: it is older than the attempt which was told.
 */
static bool
prep_rank_failed(struct pool_prep_rank *rank, const struct pool_prep_id *id,
		 const struct pool_prep_params *params, bool *stale)
{
	struct pool_prep_job *fj = rank->ppr_failed;
	int                   cmp;

	*stale = false;
	if (fj == NULL || !pool_prep_params_same(&fj->ppj_params, params))
		return false;

	cmp = pool_prep_id_cmp(id, &fj->ppj_id);
	if (cmp < 0) {
		*stale = true;
		return false;
	}
	if (cmp == 0) {
		/*
		 * The attempt of the job itself. It is the one which is told if its request
		 * still waited for the job. If that had replied "still preparing", this is a
		 * late copy of it: it gets the answer, and the error is still owed.
		 */
		if (!fj->ppj_waited && !fj->ppj_told) {
			fj->ppj_told    = true;
			fj->ppj_told_id = *id;
		}
		return true;
	}

	/*
	 * Another manual discard command does not get the error of the one before: that is
	 * with the state of the discard. It does not use it up either.
	 */
	if (params->ppp_op == POOL_PREP_DISCARD)
		return false;

	if (!fj->ppj_told) {
		fj->ppj_told    = true;
		fj->ppj_told_id = *id;
		return true;
	}

	cmp = pool_prep_id_cmp(id, &fj->ppj_told_id);
	if (cmp == 0)
		return true;
	if (cmp < 0) {
		*stale = true;
		return false;
	}

	/* Newer than the attempt which was told: it starts over. */
	prep_job_free(fj);
	rank->ppr_failed = NULL;
	return false;
}

enum pool_prep_act
pool_prep_rank_request(struct pool_prep_rank *rank, const struct pool_prep_id *id,
		       const struct pool_prep_params *params, bool *skip_quiesce)
{
	struct pool_prep_job *job;
	bool                  running;
	bool                  same;
	bool                  stale;
	int                   cmp;

	if (skip_quiesce != NULL)
		*skip_quiesce = false;

	prep_rank_settle(rank);
	job = rank->ppr_job;

	/*
	 * A request of a newer attempt was seen here: the leader gave up the attempt of this
	 * request when it started that one. That holds whatever became of the newer one, so
	 * an attempt which was told an error, or was superseded, never starts to work later.
	 */
	if (pool_prep_id_cmp(id, &rank->ppr_seen_id) < 0)
		return POOL_PREP_ACT_STALE;
	rank->ppr_seen_id = *id;
	D_ASSERT(job == NULL || pool_prep_id_cmp(id, &job->ppj_id) >= 0);

	/* Before anything else is decided: no job is registered for what is told an error. */
	if (prep_rank_failed(rank, id, params, &stale))
		return POOL_PREP_ACT_FAILED;
	if (stale)
		return POOL_PREP_ACT_STALE;

	if (job == NULL)
		return POOL_PREP_ACT_NEW;

	cmp = pool_prep_id_cmp(id, &job->ppj_id);
	/* The request of the attempt again, as sent again by the transport. */
	if (cmp == 0)
		return POOL_PREP_ACT_WAIT_SAME;

	running = pool_prep_job_running(job);

	/*
	 * Another manual discard command. It neither waits for what is running nor cancels
	 * it: it is the same as an active manual discard whose cleanup is with the discard
	 * ULT, or it is refused. What a job left when it exited is not an active one.
	 */
	if (params->ppp_op == POOL_PREP_DISCARD) {
		if (!running)
			goto forget;
		if (job->ppj_params.ppp_op == POOL_PREP_DISCARD &&
		    job->ppj_phase == POOL_PREP_JOB_DISCARDING && !job->ppj_cancel &&
		    job->ppj_params.ppp_quiesce_sec == params->ppp_quiesce_sec)
			return POOL_PREP_ACT_REUSED;
		return POOL_PREP_ACT_BUSY;
	}

	/*
	 * It replied "prepared" and its discard goes on in the background (data_sync, or an
	 * extension): its targets may be UP, canceling it would leave them cleaned in part.
	 */
	if (job->ppj_params.ppp_op != POOL_PREP_DISCARD &&
	    job->ppj_phase == POOL_PREP_JOB_DISCARDING && job->ppj_replied)
		return POOL_PREP_ACT_PREPARING;

	/*
	 * A manual discard which was granted and is running, and a reintegration with
	 * data_sync: let it finish its cleanup, without its optional wait. Once it has, the
	 * request is handled as any other one, and discards again.
	 */
	if (running && job->ppj_params.ppp_op == POOL_PREP_DISCARD &&
	    job->ppj_phase != POOL_PREP_JOB_WAIT_GRANT && !job->ppj_cancel &&
	    params->ppp_op == POOL_PREP_REINT &&
	    params->ppp_reint_mode == DAOS_REINT_MODE_DATA_SYNC) {
		if (skip_quiesce != NULL)
			*skip_quiesce = true;
		return POOL_PREP_ACT_PREPARING;
	}

	same = pool_prep_params_same(&job->ppj_params, params);

	/* An earlier attempt does the same: its progress is kept, not its reply. */
	if (same && running && !job->ppj_cancel)
		return POOL_PREP_ACT_WAIT_OLD;
	if (same && job->ppj_phase == POOL_PREP_JOB_DONE)
		return POOL_PREP_ACT_NEW_INHERIT;

	/* Anything else: it stops, and exits before this request does anything. */
	if (running) {
		job->ppj_cancel = true;
		return POOL_PREP_ACT_CANCEL_WAIT;
	}

forget:
	prep_job_free(job);
	rank->ppr_job = NULL;
	return POOL_PREP_ACT_NEW;
}

int
pool_prep_job_register(struct pool_prep_rank *rank, const struct pool_prep_id *id,
		       const struct pool_prep_params *params, uint64_t instance, bool inherit,
		       struct pool_prep_job **jobp)
{
	struct pool_prep_job *old;
	struct pool_prep_job *job;
	int                   rc;

	prep_rank_settle(rank);
	old = rank->ppr_job;
	D_ASSERT(old == NULL || !pool_prep_job_running(old));
	D_ASSERT(!inherit || (old != NULL && old->ppj_phase == POOL_PREP_JOB_DONE &&
			      pool_prep_params_same(&old->ppj_params, params)));

	D_ALLOC_PTR(job);
	if (job == NULL)
		return -DER_NOMEM;
	rc = pool_prep_params_copy(&job->ppj_params, params);
	if (rc != 0) {
		D_FREE(job);
		return rc;
	}

	job->ppj_instance = instance;
	job->ppj_id       = *id;
	job->ppj_phase    = POOL_PREP_JOB_WAIT_GRANT;
	if (inherit) {
		/* Same pool map version and same exclusions: the records are of this round. */
		job->ppj_cleaned     = old->ppj_cleaned;
		job->ppj_cleaned_nr  = old->ppj_cleaned_nr;
		job->ppj_cleaned_cap = old->ppj_cleaned_cap;
		/* sorted again when the first record is looked up */
		job->ppj_cleaned_sorted = false;
		old->ppj_cleaned        = NULL;
	}

	prep_job_free(old);
	rank->ppr_job = job;
	if (jobp != NULL)
		*jobp = job;
	return 0;
}

int
pool_prep_job_granted(struct pool_prep_rank *rank, uint64_t instance, bool granted)
{
	struct pool_prep_job *job = rank->ppr_job;
	int                   rc;

	/* Its registration is gone: something newer took its place. */
	if (job == NULL || job->ppj_instance != instance)
		return granted ? -DER_STALE : -DER_NO_PERM;
	D_ASSERT(job->ppj_phase == POOL_PREP_JOB_WAIT_GRANT);

	if (!granted)
		rc = -DER_NO_PERM;
	else if (job->ppj_cancel || pool_prep_id_cmp(&rank->ppr_seen_id, &job->ppj_id) > 0)
		/*
		 * A grant which is late does not win over a newer request, canceled by it or
		 * not: e.g. one which was told the error of an earlier job, which this grant
		 * would drop.
		 */
		rc = -DER_STALE;
	else
		rc = 0;

	if (rc != 0) {
		prep_job_free(job);
		rank->ppr_job = NULL;
		return rc;
	}

	job->ppj_phase   = POOL_PREP_JOB_WORKING;
	rank->ppr_max_id = job->ppj_id;
	/* Something else took over: an error which nobody asked for is not kept. */
	prep_job_free(rank->ppr_failed);
	rank->ppr_failed = NULL;
	return 0;
}

void
pool_prep_job_discarding(struct pool_prep_job *job)
{
	D_ASSERT(job->ppj_phase == POOL_PREP_JOB_WORKING);
	job->ppj_phase = POOL_PREP_JOB_DISCARDING;
}

void
pool_prep_job_exit(struct pool_prep_job *job, int rc)
{
	D_ASSERT(job->ppj_phase == POOL_PREP_JOB_WORKING ||
		 job->ppj_phase == POOL_PREP_JOB_DISCARDING);

	if (job->ppj_cancel) {
		/* Also if its last step succeeded: what it did is not relied upon. */
		job->ppj_phase = POOL_PREP_JOB_CANCELED;
	} else if (rc != 0) {
		job->ppj_phase = POOL_PREP_JOB_FAILED;
		job->ppj_rc    = rc;
	} else {
		job->ppj_phase = POOL_PREP_JOB_DONE;
	}
}

static struct pool_prep_tgt *
prep_job_tgt(struct pool_prep_job *job, uint32_t tgt)
{
	struct pool_prep_tgt key = {.ppt_idx = tgt};

	if (job->ppj_params.ppp_tgt_nr == 0)
		return NULL;
	return bsearch(&key, job->ppj_params.ppp_tgts, job->ppj_params.ppp_tgt_nr, sizeof(key),
		       prep_tgt_cmp);
}

bool
pool_prep_discards(const struct pool_prep_params *params, uint64_t stable_epoch)
{
	/* A manual discard, and an extension: all there is on the targets. */
	if (params->ppp_op != POOL_PREP_REINT)
		return true;

	switch (params->ppp_reint_mode) {
	case DAOS_REINT_MODE_NO_DATA_SYNC:
		return false;
	case DAOS_REINT_MODE_INCREMENTAL:
		/*
		 * Nothing of the targets can be kept, or nothing says up to which epoch this
		 * container is complete: it is pulled from the beginning.
		 */
		return params->ppp_reset_all || stable_epoch == 0;
	default:
		return true;
	}
}

/* By all of what identifies a record. */
static int
prep_cleaned_cmp(const void *a, const void *b)
{
	const struct pool_prep_cleaned *ca = a;
	const struct pool_prep_cleaned *cb = b;

	if (ca->pcl_tgt != cb->pcl_tgt)
		return ca->pcl_tgt < cb->pcl_tgt ? -1 : 1;
	if (ca->pcl_map_ver != cb->pcl_map_ver)
		return ca->pcl_map_ver < cb->pcl_map_ver ? -1 : 1;
	if (ca->pcl_fseq != cb->pcl_fseq)
		return ca->pcl_fseq < cb->pcl_fseq ? -1 : 1;
	if (ca->pcl_gen != cb->pcl_gen)
		return ca->pcl_gen < cb->pcl_gen ? -1 : 1;
	return uuid_compare(ca->pcl_cont, cb->pcl_cont);
}

/*
 * The records are appended as they come and sorted when one is looked up: a job records
 * all it cleaned at once, and the next job looks all of them up, each in logarithmic time.
 */
static void
prep_cleaned_sort(struct pool_prep_job *job)
{
	uint32_t nr = 0;
	uint32_t i;

	if (job->ppj_cleaned_sorted || job->ppj_cleaned_nr == 0)
		return;

	qsort(job->ppj_cleaned, job->ppj_cleaned_nr, sizeof(*job->ppj_cleaned), prep_cleaned_cmp);
	/* A record which was added twice is one record. */
	for (i = 1; i < job->ppj_cleaned_nr; i++) {
		if (prep_cleaned_cmp(&job->ppj_cleaned[nr], &job->ppj_cleaned[i]) != 0)
			job->ppj_cleaned[++nr] = job->ppj_cleaned[i];
	}
	job->ppj_cleaned_nr     = nr + 1;
	job->ppj_cleaned_sorted = true;
}

bool
pool_prep_cleaned_has(struct pool_prep_job *job, uint32_t tgt, const uuid_t cont, uint64_t gen)
{
	struct pool_prep_tgt    *ptgt = prep_job_tgt(job, tgt);
	struct pool_prep_cleaned key;

	/* Not known to be the storage anything was cleaned on. */
	if (ptgt == NULL || job->ppj_cleaned_nr == 0 || gen == 0)
		return false;

	memset(&key, 0, sizeof(key));
	key.pcl_gen = gen;

	key.pcl_tgt     = tgt;
	key.pcl_map_ver = job->ppj_params.ppp_map_ver;
	key.pcl_fseq    = ptgt->ppt_fseq;
	uuid_copy(key.pcl_cont, cont);

	prep_cleaned_sort(job);
	return bsearch(&key, job->ppj_cleaned, job->ppj_cleaned_nr, sizeof(key),
		       prep_cleaned_cmp) != NULL;
}

int
pool_prep_cleaned_add(struct pool_prep_job *job, uint32_t tgt, const uuid_t cont, uint64_t gen)
{
	struct pool_prep_tgt     *ptgt = prep_job_tgt(job, tgt);
	struct pool_prep_cleaned *pcl;

	if (ptgt == NULL || gen == 0)
		return -DER_INVAL;

	if (job->ppj_cleaned_nr == job->ppj_cleaned_cap) {
		uint32_t cap = job->ppj_cleaned_cap == 0 ? 16 : job->ppj_cleaned_cap * 2;

		D_REALLOC_ARRAY(pcl, job->ppj_cleaned, job->ppj_cleaned_cap, cap);
		if (pcl == NULL)
			return -DER_NOMEM;
		job->ppj_cleaned     = pcl;
		job->ppj_cleaned_cap = cap;
	}

	pcl              = &job->ppj_cleaned[job->ppj_cleaned_nr++];
	pcl->pcl_tgt     = tgt;
	pcl->pcl_map_ver = job->ppj_params.ppp_map_ver;
	pcl->pcl_fseq    = ptgt->ppt_fseq;
	pcl->pcl_gen     = gen;
	uuid_copy(pcl->pcl_cont, cont);
	job->ppj_cleaned_sorted = false;
	return 0;
}

/*
 * Whether the discard which \a job handed over goes on while its request replies "prepared".
 * An incremental reintegration changes its targets to UP after the discard, and so does one
 * of targets which owe a full preparation. The other ones go on with it in the background:
 * data_sync, an extension, and a manual discard, which is accepted once it is handed over.
 */
static bool
prep_job_discard_in_background(struct pool_prep_job *job)
{
	return !job->ppj_cancel && !job->ppj_params.ppp_sync_discard &&
	       !(job->ppj_params.ppp_op == POOL_PREP_REINT &&
		 job->ppj_params.ppp_reint_mode == DAOS_REINT_MODE_INCREMENTAL);
}

bool
pool_prep_reply_pending(struct pool_prep_rank *rank, const struct pool_prep_id *id)
{
	struct pool_prep_job *job = rank->ppr_job;

	if (job == NULL || pool_prep_id_cmp(&job->ppj_id, id) != 0)
		return false;

	switch (job->ppj_phase) {
	case POOL_PREP_JOB_WAIT_GRANT:
	case POOL_PREP_JOB_WORKING:
		return true;
	case POOL_PREP_JOB_DISCARDING:
		return !prep_job_discard_in_background(job);
	default:
		return false;
	}
}

int
pool_prep_job_reply(struct pool_prep_rank *rank, const struct pool_prep_id *id,
		    enum pool_prep_reply *reply, uint64_t *instance)
{
	struct pool_prep_job *job;
	bool                  stale;

	prep_rank_settle(rank);
	job = rank->ppr_job;

	/* A job of another attempt cannot reply for this one. */
	if (job == NULL || pool_prep_id_cmp(&job->ppj_id, id) != 0) {
		struct pool_prep_job *fj = rank->ppr_failed;

		/* The job of this attempt failed: its request, which waited for it. */
		if (fj != NULL && pool_prep_id_cmp(&fj->ppj_id, id) == 0 &&
		    prep_rank_failed(rank, id, &fj->ppj_params, &stale)) {
			*instance = fj->ppj_instance;
			return fj->ppj_rc;
		}
		return -DER_STALE;
	}

	*instance = job->ppj_instance;
	switch (job->ppj_phase) {
	case POOL_PREP_JOB_DONE:
		*reply = POOL_PREP_REPLY_READY;
		return 0;
	case POOL_PREP_JOB_CANCELED:
		return -DER_OP_CANCELED;
	case POOL_PREP_JOB_DISCARDING:
		if (prep_job_discard_in_background(job)) {
			job->ppj_replied = true;
			job->ppj_waited  = true;
			*reply           = POOL_PREP_REPLY_READY;
			return 0;
		}
		/* fall through */
	default:
		/* Its request is gone from here on: an error is of who asks next. */
		job->ppj_waited = true;
		*reply          = POOL_PREP_REPLY_PREPARING;
		return 0;
	}
}

int
pool_prep_settle_pass(const struct pool_prep_settle_ops *ops, void *arg, uint32_t nr, uint32_t *pos,
		      int batches)
{
	uint32_t i;
	int      rc = 0;

	for (i = *pos; i < nr && rc == 0; i++) {
		enum pool_prep_settle_kind kind = ops->so_kind(arg, i);

		if (kind == POOL_PREP_SETTLE_NONE)
			continue;

		for (;;) {
			/* Nothing is resolved as long as an entry is being modified. */
			rc = ops->so_modifying(arg, i);
			if (rc > 0)
				rc = PREP_STEP_BLOCKED;
			if (rc != 0 || kind == POOL_PREP_SETTLE_KEEP)
				break;
			if (batches == 0) {
				rc = PREP_STEP_MORE;
				break;
			}

			batches--;
			rc = ops->so_resolve(arg, i);
			if (rc == -DER_BUSY)
				rc = PREP_STEP_BLOCKED;
			if (rc != -DER_AGAIN)
				break;
		}
		if (rc != 0)
			break;
	}

	/* The container the pass stopped at is looked at again; those before it are not. */
	if (rc >= 0)
		*pos = i;
	return rc;
}

bool
pool_prep_wait_sleeps(int step_rc)
{
	return !(step_rc & PREP_STEP_MORE);
}

void
pool_prep_wait_charge(uint64_t *waited_ms, int step_rc, uint64_t elapsed_ms)
{
	if (step_rc & PREP_STEP_BLOCKED)
		*waited_ms += elapsed_ms;
}

int
pool_prep_plan_rounds(const struct pool_prep_plan_ops *ops, void *arg, int rounds, int *planned)
{
	int round;
	int rc;

	*planned = 0;
	for (round = 0; round < rounds; round++) {
		(*planned)++;
		rc = ops->po_plan(arg);
		if (rc == 0)
			rc = ops->po_settle(arg);
		if (rc == 0)
			rc = ops->po_recover(arg);
		if (rc != 1)
			return rc;
	}

	/* They keep changing: the leader starts over with a new attempt. */
	return -DER_AGAIN;
}

void
pool_prep_merge_rc(int *rc, int rc1)
{
	if (rc1 == 0)
		return;
	if (*rc == 0 || (daos_rpc_retryable_rc(*rc) && !daos_rpc_retryable_rc(rc1)))
		*rc = rc1;
}

bool
pool_prep_replies_add(struct pool_prep_replies *replies, bool replied, int rc, bool preparing)
{
	if (!replied) {
		pool_prep_merge_rc(&replies->pps_req_rc, rc != 0 ? rc : -DER_MISC);
		return false;
	}
	if (preparing || rc == -DER_REINT_PREPARING) {
		replies->pps_preparing = true;
		return false;
	}
	if (rc == 0)
		return false;

	pool_prep_merge_rc(&replies->pps_rank_rc, rc);
	return true;
}

int
pool_prep_replies_rc(const struct pool_prep_replies *replies)
{
	if (replies->pps_rank_rc != 0)
		return replies->pps_rank_rc;
	if (replies->pps_req_rc != 0)
		return replies->pps_req_rc;
	return replies->pps_preparing ? -DER_REINT_PREPARING : 0;
}
