/**
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
/**
 * ds_pool: Preparation of a reintegration, an extension or a manual discard, on a rank
 *
 * The handler of POOL_TGT_PREP, and the preparation job it starts. The rules are those of
 * srv_prep.h; this file adds what they leave to their caller:
 *
 * - The preparation lock of the pool on this rank. Every call into srv_prep.c is made under
 *   it, and a decision is acted upon before the lock is released: a request which waited
 *   without the lock asks pool_prep_rank_request() again.
 * - The request for the grant: a job is registered, then the leader is asked, and only a job
 *   which was granted changes anything.
 * - The job itself, a ULT which outlives the request: the request replies "still preparing"
 *   when its wait budget is used up, the job goes on, and the next request finds it.
 *
 * A request waits in two ways. For the steps its own job does by itself (the grant, the
 * recovery of the containers, the reset of the stable epochs) it waits until they are done:
 * a request with no budget left still gets "prepared" if nothing holds its job up. For what
 * the job itself waits for (another job to exit, a discard, a cache which is in use) it only
 * waits within tpi_wait_ms.
 */
#define D_LOGFAC DD_FAC(pool)

#include <daos_srv/pool.h>
#include <daos_srv/container.h>
#include <daos_srv/iv.h>
#include <daos_srv/daos_engine.h>
#include "rpc.h"
#include "srv_internal.h"
#include "srv_prep.h"

/* How often a request which waits looks again, in ms. */
#define PREP_POLL_MS     20
#define PREP_NO_DEADLINE UINT64_MAX

/** ds_pool::sp_prep */
struct pool_prep_tgt_state {
	/** the preparation lock */
	ABT_mutex             pts_lock;
	struct pool_prep_rank pts_rank;
	/** instance of the job which waits for something else than itself, or 0 */
	uint64_t              pts_blocked;
	/**
	 * Instance of the manual discard job which shall skip its wait after the discard, or
	 * 0: asked for by a reintegration, maybe before the job handed its discard over.
	 */
	uint64_t              pts_skip_quiesce;
	/**
	 * The last manual discard which was handed over to the discard ULT: its command is
	 * told "accepted" whatever became of the job since, the result is to be queried.
	 */
	struct pool_prep_id   pts_accepted_id;
	uint64_t              pts_accepted_instance;
};

/*
 * pts_blocked and the cancel flag of a job are read by the job ULT without the preparation
 * lock: the requests, the jobs and the discard ULT all run on the system xstream and do not
 * yield in between. What runs on another xstream must not touch them.
 */

/** A POOL_TGT_PREP request being handled. */
struct prep_req {
	struct ds_pool             *pr_pool;
	struct pool_prep_tgt_state *pr_state;
	struct pool_prep_id         pr_id;
	/** own copy, targets sorted */
	struct pool_prep_params     pr_params;
	/** the pool service leader which sent the request */
	d_rank_t                    pr_leader;
	/** daos_getmtime_coarse() until which the request may wait */
	uint64_t                    pr_deadline;
	uint64_t                    pr_cont_nr;
	struct pool_prep_cont_in   *pr_conts;
};

/** What a preparation job works with, apart from its record struct pool_prep_job. */
struct prep_job_ctx {
	/** holds a reference */
	struct ds_pool              *pjc_pool;
	struct pool_prep_tgt_state  *pjc_state;
	/** valid until the job exited, see prep_job_finish() */
	struct pool_prep_job        *pjc_job;
	/** the targets of the job, as addresses of this rank */
	struct pool_target_addr_list pjc_tgts;
	/** the containers of the pool by the leader, sorted by UUID; none for a manual discard */
	uint64_t                     pjc_cont_nr;
	struct pool_prep_cont_in    *pjc_conts;
	/** what the job does with each container of each target, see srv_prep_freeze.c */
	struct prep_plan            *pjc_plan;
	/** how long the job waited for gates and DTXs so far, see prep_job_wait() */
	uint64_t                     pjc_waited_ms;
};

int
ds_pool_prep_init(struct ds_pool *pool)
{
	struct pool_prep_tgt_state *state;
	int                         rc;

	D_ALLOC_PTR(state);
	if (state == NULL)
		return -DER_NOMEM;

	rc = ABT_mutex_create(&state->pts_lock);
	if (rc != ABT_SUCCESS) {
		D_FREE(state);
		return dss_abterr2der(rc);
	}

	pool->sp_prep = state;
	return 0;
}

/* No job runs anymore: a job holds a reference to the pool. */
void
ds_pool_prep_fini(struct ds_pool *pool)
{
	struct pool_prep_tgt_state *state = pool->sp_prep;

	if (state == NULL)
		return;

	pool_prep_rank_fini(&state->pts_rank);
	ABT_mutex_free(&state->pts_lock);
	D_FREE(state);
	pool->sp_prep = NULL;
}

/*
 * The preparation protocol is used for a pool which is enabled for the incremental
 * reintegration and whose reintegration mode is incremental, and for no other pool: there a
 * reintegration, an extension and a manual discard are what they are on master. The pool
 * service leader decides which it is, by what is stored; an engine knows it by the properties
 * of the pool, see ds_pool_incr_state().
 *
 * The requests which POOL_TGT_PREP replaces (POOL_RECOV_CONT, POOL_TGT_DISCARD and
 * POOL_TGT_DISCARD_MANUAL) change the targets of this rank without an attempt, a grant or a
 * job: in a pool of the protocol one of them which arrives late would do so after a
 * preparation, or after its targets are UP again. An engine which knows the pool as one of
 * the protocol refuses them. One which does not know asks; if it still does not know, as
 * an engine which was started while its rank is excluded, the request is let in.
 *
 * Known limit: nothing fences a request of the mode before against a change of the mode. The
 * reintegration mode is to be changed only while no reintegration, extension, rebuild or
 * manual discard of the pool is in progress, and a request which is refused right after a
 * change is tried again once the engines got the properties.
 */
int
ds_pool_prep_refuse_old(uuid_t pool_uuid, const char *opc_name)
{
	struct ds_pool   *pool;
	enum ds_pool_incr st;
	int               rc;

	rc = ds_pool_lookup(pool_uuid, &pool);
	/* The handler finds out itself that the pool is not there. */
	if (rc != 0)
		return 0;
	st = ds_pool_incr_state_ask(pool);
	ds_pool_put(pool);
	if (st == DS_POOL_INCR_YES) {
		rc = -DER_NOTSUPPORTED;
		DL_ERROR(rc,
			 DF_UUID ": %s refused: the pool is reintegrated by the preparation "
				 "protocol",
			 DP_UUID(pool_uuid), opc_name);
		return rc;
	}
	/*
	 * An engine which was started while its rank is excluded cannot ask: it is not sent
	 * the properties before it is back. The pool service leader sends these requests
	 * only for a pool which is not one of the protocol, and the rank could not be
	 * reintegrated at all if they were refused: they are let in, as on master.
	 */
	if (st == DS_POOL_INCR_UNKNOWN)
		D_INFO(DF_UUID ": %s: this engine does not know whether the pool is "
			       "reintegrated by the preparation protocol: let in\n",
		       DP_UUID(pool_uuid), opc_name);
	return 0;
}

/**
 * Whether the targets of \a pool are prepared by the protocol, for a caller which is going
 * to act on it: an engine which does not know asks, and takes the pool for one of the
 * protocol if it still does not know. On any xstream; may yield.
 */
bool
ds_pool_prep_protocol(struct ds_pool *pool)
{
	return ds_pool_incr_state_ask(pool) != DS_POOL_INCR_NO;
}

/*
 * The round which target \a idx of this rank is reintegrated or extended in, by the pool map
 * of the rank: false if it is not being reintegrated or extended. \a fseq as the leader put it
 * into the request of the preparation, see struct pool_prep_tgt.
 */
static bool
prep_tgt_round(struct ds_pool *pool, uint32_t idx, uint32_t *fseq)
{
	struct pool_target *tgt;
	bool                up = false;

	ABT_rwlock_rdlock(pool->sp_lock);
	if (pool->sp_map != NULL &&
	    pool_map_find_target_by_rank_idx(pool->sp_map, dss_self_rank(), idx, &tgt) == 1 &&
	    tgt->ta_comp.co_status == PO_COMP_ST_UP) {
		up = true;
		/* UP by a reintegration, not by an extension: as pool_recov_kept_rounds(). */
		*fseq = tgt->ta_comp.co_fseq >= tgt->ta_comp.co_ver ? tgt->ta_comp.co_fseq : 0;
	}
	ABT_rwlock_unlock(pool->sp_lock);
	return up;
}

/**
 * Before anything is migrated to the target of \a child, on its xstream: if the target is being
 * reintegrated or extended, wait for the preparation of that round and return what became of
 * it. "No discard is running on the rank" is not the answer: the job of this round may have
 * failed and exited before the migration came, and the last job of the rank may have been
 * for other targets or for another round.
 *
 * Only with the preparation protocol: without it nothing on the rank knows the round.
 *
 * \param[in]	should_stop	polled while waiting, with \a stop_arg
 *
 * \return	0		the target is not being reintegrated or extended, or its
 *				preparation succeeded
 *		-DER_SHUTDOWN	\a should_stop said so, or the pool stops
 *		-DER_NO_PERM	the preparation failed, or nothing is known of it (the engine
 *				was restarted since): not an error to try again with as it
 *				is, the target has to be prepared again
 */
int
ds_pool_prep_wait_round(struct ds_pool_child *child, bool (*should_stop)(void *arg), void *stop_arg)
{
	struct ds_pool             *pool  = child->spc_pool;
	uint32_t                    idx   = dss_get_module_info()->dmi_tgt_id;
	struct pool_prep_tgt_state *state = pool->sp_prep;
	enum pool_prep_result       res;
	uint32_t                    waited = 0;
	uint32_t                    fseq   = 0;
	int                         job_rc;
	int                         rc;

	if (!ds_pool_prep_protocol(pool))
		return 0;
	/*
	 * Nothing was prepared on this engine since it started. In a pool of the protocol a
	 * target which is being reintegrated or extended has no proof then.
	 */
	if (state == NULL) {
		if (!prep_tgt_round(pool, idx, &fseq))
			return 0;
		rc = -DER_NO_PERM;
		DL_ERROR(rc,
			 DF_UUID ": target %u, round %u: nothing was prepared on this engine: "
				 "nothing is migrated to it",
			 DP_UUID(pool->sp_uuid), idx, fseq);
		return rc;
	}

	while (1) {
		if (!prep_tgt_round(pool, idx, &fseq))
			return 0;

		ABT_mutex_lock(state->pts_lock);
		res = pool_prep_res_get(&state->pts_rank, idx, fseq,
					ds_pool_child_storage_gen(child), &job_rc);
		ABT_mutex_unlock(state->pts_lock);
		if (DAOS_FAIL_CHECK(DAOS_POOL_PREP_RES_LOST))
			res = POOL_PREP_RES_LOST;

		switch (res) {
		case POOL_PREP_RES_DONE:
		case POOL_PREP_RES_NOT_NEEDED:
			if (waited > 0)
				D_INFO(DF_UUID ": target %u, round %u: prepared after %u seconds\n",
				       DP_UUID(pool->sp_uuid), idx, fseq, waited);
			return 0;
		case POOL_PREP_RES_FAILED:
			rc = -DER_NO_PERM;
			DL_ERROR(job_rc,
				 DF_UUID ": target %u, round %u: its preparation failed: nothing "
					 "is migrated to it",
				 DP_UUID(pool->sp_uuid), idx, fseq);
			return rc;
		case POOL_PREP_RES_LOST:
			rc = -DER_NO_PERM;
			DL_ERROR(rc,
				 DF_UUID ": target %u, round %u: nothing is known of its "
					 "preparation on the storage it has now: nothing is "
					 "migrated to it",
				 DP_UUID(pool->sp_uuid), idx, fseq);
			return rc;
		default:
			break;
		}

		if ((should_stop != NULL && should_stop(stop_arg)) || pool->sp_stopping)
			return -DER_SHUTDOWN;
		if (waited % 60 == 0)
			D_INFO(DF_UUID ": target %u, round %u: waiting for its preparation, %u "
				       "seconds so far\n",
			       DP_UUID(pool->sp_uuid), idx, fseq, waited);
		rc = dss_sleep(1000);
		if (rc != 0)
			return rc;
		waited++;
	}
}

struct prep_gens {
	struct ds_pool *pg_pool;
	uint64_t       *pg_gens;
};

static int
prep_gens_one(void *arg)
{
	struct prep_gens     *pg    = arg;
	struct ds_pool_child *child = ds_pool_child_lookup(pg->pg_pool->sp_uuid);

	if (child == NULL)
		return 0;
	pg->pg_gens[dss_get_module_info()->dmi_tgt_id] = ds_pool_child_storage_gen(child);
	ds_pool_child_put(child);
	return 0;
}

/*
 * The generation of the storage of each target of this rank now, 0 for one which has none:
 * dss_tgt_nr of them, to be freed with D_FREE(). Yields.
 */
static int
prep_gens_now(struct ds_pool *pool, uint64_t **gensp)
{
	struct prep_gens pg = {.pg_pool = pool};
	int              rc;

	D_ALLOC_ARRAY(pg.pg_gens, dss_tgt_nr);
	if (pg.pg_gens == NULL)
		return -DER_NOMEM;
	rc = ds_pool_thread_collective(pool->sp_uuid, 0 /* ex_status */, prep_gens_one, &pg, 0);
	if (rc != 0) {
		D_FREE(pg.pg_gens);
		return rc;
	}
	*gensp = pg.pg_gens;
	return 0;
}

/**
 * Before a rebuild scans on this rank: every target of the rank which is being reintegrated
 * or extended tells what became of its preparation for this round, whether an object will be
 * migrated to it or not. A target with nothing to receive is asked by no migration, and
 * "nothing was sent to it" does not say that it was emptied.
 *
 * What is pending is waited for. A target whose preparation failed, or of which nothing is
 * known, fails the scan of the rank with -DER_NO_PERM, also if the other targets of the rank
 * succeeded: the rebuild fails, and its targets are reverted and prepared again; nothing is
 * discarded on a target which is UP. Only with the preparation protocol.
 *
 * \return	0, -DER_SHUTDOWN (\a should_stop, or the pool stops), -DER_NO_PERM.
 */
int
ds_pool_prep_wait_rank(struct ds_pool *pool, bool (*should_stop)(void *arg), void *stop_arg)
{
	struct pool_prep_tgt_state *state  = pool->sp_prep;
	uint32_t                    waited = 0;
	uint64_t                   *gens;
	enum pool_prep_result       all;
	enum pool_prep_result       res;
	uint32_t                    fseq;
	uint32_t                    idx;
	int                         job_rc;
	int                         rc;

	if (!ds_pool_prep_protocol(pool))
		return 0;
	/* As ds_pool_prep_wait_round(): no proof for a target which is UP. */
	if (state == NULL) {
		for (idx = 0; idx < dss_tgt_nr; idx++) {
			if (!prep_tgt_round(pool, idx, &fseq))
				continue;
			rc = -DER_NO_PERM;
			DL_ERROR(rc,
				 DF_UUID ": target %u, round %u: nothing was prepared on this "
					 "engine: the rank does not scan for the rebuild",
				 DP_UUID(pool->sp_uuid), idx, fseq);
			return rc;
		}
		return 0;
	}

	while (1) {
		rc = prep_gens_now(pool, &gens);
		if (rc != 0)
			return rc;

		all = POOL_PREP_RES_NOT_NEEDED;
		for (idx = 0; idx < dss_tgt_nr; idx++) {
			if (!prep_tgt_round(pool, idx, &fseq))
				continue;
			ABT_mutex_lock(state->pts_lock);
			res = pool_prep_res_get(&state->pts_rank, idx, fseq, gens[idx], &job_rc);
			ABT_mutex_unlock(state->pts_lock);
			if (DAOS_FAIL_CHECK(DAOS_POOL_PREP_RES_LOST))
				res = POOL_PREP_RES_LOST;
			if (res == POOL_PREP_RES_FAILED || res == POOL_PREP_RES_LOST)
				DL_ERROR(res == POOL_PREP_RES_FAILED ? job_rc : -DER_NO_PERM,
					 DF_UUID ": target %u, round %u: %s: the rank does not "
						 "scan for the rebuild",
					 DP_UUID(pool->sp_uuid), idx, fseq,
					 res == POOL_PREP_RES_FAILED
					     ? "its preparation failed"
					     : "nothing is known of its preparation on the "
					       "storage it has now");
			all = pool_prep_res_merge(all, res);
		}
		D_FREE(gens);

		if (all == POOL_PREP_RES_FAILED || all == POOL_PREP_RES_LOST)
			return -DER_NO_PERM;
		if (all != POOL_PREP_RES_PENDING) {
			if (waited > 0)
				D_INFO(DF_UUID ": the targets being reintegrated are prepared "
					       "after %u seconds\n",
				       DP_UUID(pool->sp_uuid), waited);
			return 0;
		}

		if ((should_stop != NULL && should_stop(stop_arg)) || pool->sp_stopping)
			return -DER_SHUTDOWN;
		if (waited % 60 == 0)
			D_INFO(DF_UUID ": waiting for the preparation of the targets being "
				       "reintegrated, %u seconds so far\n",
			       DP_UUID(pool->sp_uuid), waited);
		rc = dss_sleep(1000);
		if (rc != 0)
			return rc;
		waited++;
	}
}

/*
 * Whether the "prepared" of job \a instance holds for the storage its targets have now. The
 * preparation lock is held on entry and on return, and released in between.
 */
static int
prep_req_still_prepared(struct prep_req *req, uint64_t instance)
{
	struct pool_prep_tgt_state *state = req->pr_state;
	uint64_t                   *gens  = NULL;
	int                         rc;

	if (req->pr_params.ppp_op == POOL_PREP_DISCARD)
		return 0;

	ABT_mutex_unlock(state->pts_lock);
	rc = prep_gens_now(req->pr_pool, &gens);
	ABT_mutex_lock(state->pts_lock);
	if (rc != 0)
		return rc;

	if (!pool_prep_res_current(&state->pts_rank, &req->pr_params, instance, gens, dss_tgt_nr)) {
		rc = -DER_NO_HDL;
		DL_ERROR(rc,
			 DF_UUID ": attempt " DF_PREP_ID ": job " DF_X64 " prepared targets "
				 "whose storage is not the one they have now",
			 DP_UUID(req->pr_pool->sp_uuid), DP_PREP_ID(&req->pr_id), instance);
	}
	D_FREE(gens);
	return rc;
}

/*
 * Waiting, with the preparation lock held on entry and on return.
 */

/* Release the lock for a moment. False, without doing so, once \a deadline passed. */
static bool
prep_pause(struct pool_prep_tgt_state *state, uint64_t deadline)
{
	if (deadline != PREP_NO_DEADLINE && daos_getmtime_coarse() >= deadline)
		return false;

	ABT_mutex_unlock(state->pts_lock);
	dss_sleep(PREP_POLL_MS);
	ABT_mutex_lock(state->pts_lock);
	return true;
}

/* Wait for the job of the attempt of \a req, see the top of this file. */
static void
prep_wait_own_job(struct prep_req *req)
{
	struct pool_prep_tgt_state *state = req->pr_state;

	while (pool_prep_reply_pending(&state->pts_rank, &req->pr_id)) {
		struct pool_prep_job *job = state->pts_rank.ppr_job;
		bool                  job_waits;

		job_waits = job->ppj_phase == POOL_PREP_JOB_DISCARDING ||
			    state->pts_blocked == job->ppj_instance;
		if (!prep_pause(state, job_waits ? req->pr_deadline : PREP_NO_DEADLINE))
			break;
	}
}

/* Wait until no job is running. False if one still is when the budget is used up. */
static bool
prep_wait_job_exit(struct prep_req *req)
{
	struct pool_prep_tgt_state *state = req->pr_state;

	while (state->pts_rank.ppr_job != NULL && pool_prep_job_running(state->pts_rank.ppr_job)) {
		if (!prep_pause(state, req->pr_deadline))
			return false;
	}
	return true;
}

/*
 * The preparation job.
 */

static void
prep_job_ctx_free(struct prep_job_ctx *ctx)
{
	ds_pool_prep_plan_free(ctx->pjc_plan);
	pool_target_addr_list_free(&ctx->pjc_tgts);
	D_FREE(ctx->pjc_conts);
	ds_pool_put(ctx->pjc_pool);
	D_FREE(ctx);
}

static int
prep_cont_info_cmp(const void *a, const void *b)
{
	const struct pool_prep_cont_in *ca = a;
	const struct pool_prep_cont_in *cb = b;

	return uuid_compare(ca->pci_uuid, cb->pci_uuid);
}

/* The job keeps its own copies: the request may have replied while it still runs. */
static int
prep_job_ctx_alloc(struct prep_req *req, struct prep_job_ctx **ctxp)
{
	struct prep_job_ctx *ctx;
	d_rank_t             rank = dss_self_rank();
	int                  i;
	int                  rc;

	D_ALLOC_PTR(ctx);
	if (ctx == NULL)
		return -DER_NOMEM;

	rc = ds_pool_lookup(req->pr_pool->sp_uuid, &ctx->pjc_pool);
	if (rc != 0) {
		D_FREE(ctx);
		return rc;
	}
	ctx->pjc_state = req->pr_state;

	rc = pool_target_addr_list_alloc(req->pr_params.ppp_tgt_nr, &ctx->pjc_tgts);
	if (rc != 0)
		goto err;
	for (i = 0; i < req->pr_params.ppp_tgt_nr; i++) {
		ctx->pjc_tgts.pta_addrs[i].pta_rank   = rank;
		ctx->pjc_tgts.pta_addrs[i].pta_target = req->pr_params.ppp_tgts[i].ppt_idx;
	}

	if (req->pr_cont_nr > 0) {
		D_ALLOC_ARRAY(ctx->pjc_conts, req->pr_cont_nr);
		if (ctx->pjc_conts == NULL)
			D_GOTO(err, rc = -DER_NOMEM);
		memcpy(ctx->pjc_conts, req->pr_conts, sizeof(*ctx->pjc_conts) * req->pr_cont_nr);
		ctx->pjc_cont_nr = req->pr_cont_nr;
		qsort(ctx->pjc_conts, ctx->pjc_cont_nr, sizeof(*ctx->pjc_conts),
		      prep_cont_info_cmp);
	}

	rc = ds_pool_prep_plan_alloc(ctx->pjc_pool, req->pr_params.ppp_map_ver,
				     req->pr_params.ppp_reint_mode == DAOS_REINT_MODE_INCREMENTAL,
				     req->pr_params.ppp_isolate, req->pr_id.ppi_term,
				     req->pr_params.ppp_gen_bound, &ctx->pjc_tgts, &ctx->pjc_plan);
	if (rc != 0)
		goto err;

	*ctxp = ctx;
	return 0;
err:
	prep_job_ctx_free(ctx);
	return rc;
}

/* Before each step: a job which was canceled, or whose pool stops, does not start it. */
static int
prep_job_check(struct prep_job_ctx *ctx)
{
	if (ctx->pjc_pool->sp_stopping)
		return -DER_SHUTDOWN;
	if (pool_prep_job_canceled(ctx->pjc_job))
		return -DER_OP_CANCELED;
	return 0;
}

/* The job enters, or leaves, a step in which it waits for something else than itself. */
static void
prep_job_set_blocked(struct prep_job_ctx *ctx, bool blocked)
{
	ctx->pjc_state->pts_blocked = blocked ? ctx->pjc_job->ppj_instance : 0;
}

/* The discard of the job succeeded: what its plan discarded is cleaned, for the next job. */
static void
prep_job_record_cleaned(struct prep_job_ctx *ctx)
{
	struct pool_prep_job *job = ctx->pjc_job;
	uint32_t              t;
	uint32_t              i;
	int                   rc;

	/* A manual discard is another operation: a reintegration discards again after it. */
	if (job->ppj_params.ppp_op == POOL_PREP_DISCARD)
		return;

	for (t = 0; t < ctx->pjc_plan->pp_tgt_nr; t++) {
		struct prep_tgt_plan *tp = &ctx->pjc_plan->pp_tgts[t];

		for (i = 0; i < tp->ptp_nr; i++) {
			if (tp->ptp_conts[i].pc_act != PREP_CONT_DISCARD ||
			    !tp->ptp_conts[i].pc_discarded)
				continue;
			rc = pool_prep_cleaned_add(job, tp->ptp_idx, tp->ptp_conts[i].pc_uuid,
						   tp->ptp_gen);
			if (rc != 0) {
				/* What is not recorded is discarded again, nothing else. */
				DL_WARN(rc, DF_UUID ": cleaned containers not recorded",
					DP_UUID(ctx->pjc_pool->sp_uuid));
				return;
			}
		}
	}
}

/* The job is over, with \a rc; \a discarded if that is the result of its discard ULT. */
static void
prep_job_finish(struct prep_job_ctx *ctx, int rc, bool discarded)
{
	struct pool_prep_tgt_state *state = ctx->pjc_state;
	struct pool_prep_job       *job   = ctx->pjc_job;
	bool                        manual;
	bool                        canceled;
	uint32_t                    map_ver;

	ABT_mutex_lock(state->pts_lock);
	manual   = job->ppj_params.ppp_op == POOL_PREP_DISCARD;
	canceled = pool_prep_job_canceled(job);
	map_ver  = job->ppj_params.ppp_map_ver;

	D_INFO(DF_UUID ": preparation job " DF_X64 " of attempt " DF_PREP_ID " is over%s: " DF_RC
		       "\n",
	       DP_UUID(ctx->pjc_pool->sp_uuid), job->ppj_instance, DP_PREP_ID(&job->ppj_id),
	       canceled ? ", canceled" : "", DP_RC(rc));

	if (rc == 0 && discarded)
		prep_job_record_cleaned(ctx);
	/* For who writes to its targets in this round: a job which was canceled failed. */
	if (ctx->pjc_plan != NULL) {
		uint32_t t;

		for (t = 0; t < ctx->pjc_plan->pp_tgt_nr; t++)
			pool_prep_res_bind(&state->pts_rank, ctx->pjc_plan->pp_tgts[t].ptp_idx,
					   job->ppj_instance, ctx->pjc_plan->pp_tgts[t].ptp_gen);
	}
	pool_prep_res_end(&state->pts_rank, &job->ppj_params, job->ppj_instance,
			  canceled && rc == 0 ? -DER_CANCELED : rc, discarded);
	if (state->pts_blocked == job->ppj_instance)
		state->pts_blocked = 0;
	/* The record of the job is not ours anymore from here on. */
	pool_prep_job_exit(job, rc);
	ctx->pjc_job = NULL;
	ABT_mutex_unlock(state->pts_lock);

	/*
	 * A manual discard which failed before its discard ULT ran: a query shall not report
	 * the discard before it. Not for one which was superseded.
	 */
	if (manual && rc != 0 && !discarded && !canceled)
		ds_pool_tgt_discard_publish_failed(ctx->pjc_pool, rc, map_ver);

	prep_job_ctx_free(ctx);
}

/*
 * Called by the discard ULT after a discard which succeeded, before it publishes the result
 * and lets go of the pool: what was to be discarded was, and no DTX of before the fence came
 * up in it. An error here is the result of the discard, for a query and for who waits for it.
 */
static int
prep_job_discard_verify(void *arg)
{
	struct prep_job_ctx *ctx = arg;
	int                  rc;

	rc = ds_pool_prep_check_discarded(ctx->pjc_plan);
	if (rc == 0 && DAOS_FAIL_CHECK(DAOS_POOL_PREP_VERIFY_FAIL))
		rc = -DER_IO;
	if (rc != 0)
		ds_pool_prep_log_blocked(ctx->pjc_plan, rc, "left after the discard");
	return rc;
}

/* Called by the discard ULT once its result is published. */
static void
prep_job_discard_done(void *arg, int rc)
{
	struct prep_job_ctx *ctx = arg;

	ds_pool_child_restart_test(ctx->pjc_pool->sp_uuid, 4, false);
	prep_job_finish(arg, rc, true /* discarded */);
}

/*
 * The steps of a job, in the order of prep_job_run(). Each returns 0 or the error the job
 * fails with; see srv_prep_freeze.c for what they do on the targets.
 */

/*
 * How long a job waits for the gates and for old DTXs altogether before it fails, as a
 * reclaim does for old DTXs.
 */
#define PREP_FREEZE_WAIT_MS (600 * 1000)
#define PREP_FREEZE_POLL_MS 100

/*
 * Run \a poll on the plan until it is done: it returns PREP_STEP_BLOCKED if something has to
 * be waited for, PREP_STEP_MORE if it has more to do right away, or both. The request only
 * waits for this within its budget; the job goes on, and fails once it was blocked for
 * PREP_FREEZE_WAIT_MS in all its waits together: a wait which times out does not count as
 * done. Work which goes on is not a wait, however long it takes.
 *
 * A poll may resolve DTXs. After the first one the job therefore looks whether it was
 * canceled, whether its pool stops and whether its time is up before each poll, not after.
 */
static int
prep_job_wait(struct prep_job_ctx *ctx, int (*poll)(struct prep_plan *plan), const char *what)
{
	bool again = false;
	int  rc;

	for (;;) {
		uint64_t start = daos_getmtime_coarse();

		if (again) {
			rc = prep_job_check(ctx);
			if (rc != 0)
				break;
			if (ctx->pjc_waited_ms >= PREP_FREEZE_WAIT_MS)
				D_GOTO(out, rc = -DER_TIMEDOUT);
		}

		rc = poll(ctx->pjc_plan);
		if (rc <= 0)
			break;

		/* Only now: a job which is done at once does not hold up its request. */
		prep_job_set_blocked(ctx, true);
		if (pool_prep_wait_sleeps(rc))
			dss_sleep(PREP_FREEZE_POLL_MS);
		else
			ABT_thread_yield();
		/* The time it really took, with the poll: something was blocked all along. */
		pool_prep_wait_charge(&ctx->pjc_waited_ms, rc, daos_getmtime_coarse() - start);
		again = true;
	}
out:
	prep_job_set_blocked(ctx, false);
	if (rc != 0)
		ds_pool_prep_log_blocked(ctx->pjc_plan, rc, what);
	return rc;
}

/* a. Nothing of an older pool map starts to modify the targets, no stable epoch moves. */
static int
prep_job_close_gates(struct prep_job_ctx *ctx)
{
	int rc;

	rc = ds_pool_prep_close_gates(ctx->pjc_plan);
	if (rc != 0)
		return rc;
	return prep_job_wait(ctx, ds_pool_prep_gates_busy,
			     "stable epoch update, request of before the fence or aggregation");
}

/*
 * Drop what this engine caches of the containers by IV: epochs, properties, snapshots. The
 * cache may be in use for a while; the request does not wait for that longer than its budget.
 * Not for a manual discard, which may be long before the reintegration.
 */
static int
prep_job_clear_iv_cache(struct prep_job_ctx *ctx)
{
	int rc;

	if (ctx->pjc_job->ppj_params.ppp_op == POOL_PREP_DISCARD)
		return 0;

	prep_job_set_blocked(ctx, true);
	rc = ds_iv_ns_reint_prep(ctx->pjc_pool->sp_iv_ns);
	prep_job_set_blocked(ctx, false);
	if (rc == -DER_BUSY) {
		/*
		 * The cache was in use for as long as that call waits. The job ends here:
		 * the request is to be repeated, and the next attempt starts a new job.
		 */
		rc = -DER_REINT_PREPARING;
		DL_INFO(rc, DF_UUID ": the IV cache is in use", DP_UUID(ctx->pjc_pool->sp_uuid));
	}

	return rc;
}

/* What the list of the leader has of \a cont: NULL if it is not a container of the pool. */
static struct pool_prep_cont_in *
prep_job_cont_listed(struct prep_job_ctx *ctx, const uuid_t cont)
{
	struct pool_prep_cont_in key;

	if (ctx->pjc_cont_nr == 0)
		return NULL;
	uuid_copy(key.pci_uuid, cont);
	return bsearch(&key, ctx->pjc_conts, ctx->pjc_cont_nr, sizeof(key), prep_cont_info_cmp);
}

/*
 * What the job does with a container which is on target \a tp. Whoever created it, and
 * whenever: only a container which the recovery of this job creates is known to be empty,
 * see ds_pool_prep_recover().
 */
static uint32_t
prep_job_decide_cont(struct prep_job_ctx *ctx, struct prep_tgt_plan *tp, struct prep_cont *pc)
{
	struct pool_prep_job     *job    = ctx->pjc_job;
	bool                      manual = job->ppj_params.ppp_op == POOL_PREP_DISCARD;
	struct pool_prep_cont_in *listed = prep_job_cont_listed(ctx, pc->pc_uuid);

	/* A manual discard has no list: it discards what there is. */
	if (!manual && listed == NULL)
		return PREP_CONT_DESTROY;

	/*
	 * What the preparation discards anyway, and a container which the leader tells to be
	 * in full. Not again what the job before this one discarded, for the same preparation
	 * and on the storage this job is bound to: what was discarded on another storage was
	 * not discarded here.
	 */
	if ((pool_prep_discards(&job->ppj_params, pc->pc_stable) ||
	     (listed != NULL && (listed->pci_flags & POOL_PREP_CONT_F_FULL))) &&
	    !pool_prep_cleaned_has(job, tp->ptp_idx, pc->pc_uuid, tp->ptp_gen))
		return PREP_CONT_DISCARD;

	return PREP_CONT_KEEP;
}

/* Add the containers of the pool which are not on target \a tp: the recovery creates them. */
static int
prep_job_decide_missing(struct prep_job_ctx *ctx, struct prep_tgt_plan *tp)
{
	uint32_t local_nr = tp->ptp_nr;
	uint32_t local    = 0;
	uint64_t i;
	int      rc;

	/* Both are sorted by UUID. */
	for (i = 0; i < ctx->pjc_cont_nr; i++) {
		unsigned char *uuid = ctx->pjc_conts[i].pci_uuid;

		while (local < local_nr && uuid_compare(tp->ptp_conts[local].pc_uuid, uuid) < 0)
			local++;
		if (local < local_nr && uuid_compare(tp->ptp_conts[local].pc_uuid, uuid) == 0)
			continue;

		rc = ds_pool_prep_plan_add(tp, uuid, 0 /* stable */, PREP_CONT_CREATE);
		if (rc != 0)
			return rc;
	}

	ds_pool_prep_plan_sort(tp);
	return 0;
}

/* Decide what the job does with each container of \a plan, which was just surveyed. */
static int
prep_job_decide(struct prep_job_ctx *ctx, struct prep_plan *plan)
{
	uint32_t nr[PREP_CONT_GONE + 1] = {0};
	uint32_t t;
	uint32_t i;
	int      rc = 0;

	/* The records of the job are read under the lock they are written under. */
	ABT_mutex_lock(ctx->pjc_state->pts_lock);
	for (t = 0; t < plan->pp_tgt_nr && rc == 0; t++) {
		struct prep_tgt_plan *tp = &plan->pp_tgts[t];

		for (i = 0; i < tp->ptp_nr; i++) {
			struct prep_cont *pc = &tp->ptp_conts[i];

			pc->pc_act       = prep_job_decide_cont(ctx, tp, pc);
			pc->pc_discarded = false;
			nr[pc->pc_act]++;
			D_DEBUG(DB_MD, DF_CONT ": target %u: stable epoch " DF_X64 ": action %u\n",
				DP_CONT(plan->pp_pool, pc->pc_uuid), tp->ptp_idx, pc->pc_stable,
				pc->pc_act);
		}

		i  = tp->ptp_nr;
		rc = prep_job_decide_missing(ctx, tp);
		nr[PREP_CONT_CREATE] += tp->ptp_nr - i;
	}
	ABT_mutex_unlock(ctx->pjc_state->pts_lock);

	D_INFO(DF_UUID ": preparation job " DF_X64 ": on %u targets: keep %u, discard %u, destroy "
		       "%u, create %u containers: " DF_RC "\n",
	       DP_UUID(plan->pp_pool), ctx->pjc_job->ppj_instance, plan->pp_tgt_nr,
	       nr[PREP_CONT_KEEP], nr[PREP_CONT_DISCARD], nr[PREP_CONT_DESTROY],
	       nr[PREP_CONT_CREATE], DP_RC(rc));
	return rc;
}

/* b. Read what is on the targets, and decide; nothing is changed. */
static int
prep_job_make_plan(struct prep_job_ctx *ctx)
{
	int rc;

	rc = ds_pool_prep_survey(ctx->pjc_plan);
	if (rc != 0)
		return rc;
	return prep_job_decide(ctx, ctx->pjc_plan);
}

static int
prep_job_poll_dtx(struct prep_plan *plan)
{
	int rc;

	/* The fault adds a DTX to wait for to what the targets really have. */
	rc = ds_pool_prep_settle_dtx(plan);
	if (rc >= 0 && DAOS_FAIL_CHECK(DAOS_POOL_PREP_DTX_BUSY))
		rc |= PREP_STEP_BLOCKED;
	return rc;
}

/* c. The DTXs of before the fence, for what is kept and for what is deleted. */
static int
prep_job_settle_dtx(struct prep_job_ctx *ctx)
{
	return prep_job_wait(ctx, prep_job_poll_dtx, "DTX of before the fence");
}

/*
 * d. Destroy the containers which are not of the pool anymore, create those which are missing.
 * Returns 1 if the targets do not have the containers of the plan anymore, see
 * ds_pool_prep_recover(): the job plans again.
 */
static int
prep_job_recover_conts(struct prep_job_ctx *ctx)
{
	if (ctx->pjc_job->ppj_params.ppp_op == POOL_PREP_DISCARD)
		return 0;

	return ds_pool_prep_recover(ctx->pjc_pool, ctx->pjc_plan);
}

static bool
prep_plan_discards(struct prep_plan *plan)
{
	uint32_t t;
	uint32_t i;

	for (t = 0; t < plan->pp_tgt_nr; t++) {
		for (i = 0; i < plan->pp_tgts[t].ptp_nr; i++) {
			if (plan->pp_tgts[t].ptp_conts[i].pc_act == PREP_CONT_DISCARD)
				return true;
		}
	}
	return false;
}

/* d. For every container which is discarded, before the first one is. */
static int
prep_job_reset_stable(struct prep_job_ctx *ctx)
{
	if (DAOS_FAIL_CHECK(DAOS_POOL_PREP_RESET_FAIL))
		return -DER_IO;

	return ds_pool_prep_reset_stable(ctx->pjc_plan);
}

/*
 * d. Hand the discard over to the discard ULT, which finishes the job and frees \a ctx: after
 * a success neither is used here anymore.
 */
static int
prep_job_start_discard(struct prep_job_ctx *ctx)
{
	struct pool_prep_tgt_state *state  = ctx->pjc_state;
	struct pool_prep_job       *job    = ctx->pjc_job;
	bool                        manual = job->ppj_params.ppp_op == POOL_PREP_DISCARD;
	struct ds_pool_discard_req  dr     = {
		 .dr_tgts        = &ctx->pjc_tgts,
		 .dr_quiesce_sec = manual ? job->ppj_params.ppp_quiesce_sec : 0,
            /* done by prep_job_reset_stable(), for all of them before the first discard */
		 .dr_reset_stable = false,
		 .dr_source = manual ? DS_POOL_DISCARD_SOURCE_MANUAL : DS_POOL_DISCARD_SOURCE_AUTOMATIC,
		 .dr_map_version = job->ppj_params.ppp_map_ver,
		 .dr_done_cb     = prep_job_discard_done,
		 .dr_done_arg    = ctx,
		 .dr_filter      = ds_pool_prep_discards,
		 .dr_filter_arg  = ctx->pjc_plan,
		 .dr_gen         = ds_pool_prep_discard_gen,
		 .dr_gen_arg     = ctx->pjc_plan,
		 .dr_verify_cb   = prep_job_discard_verify,
		 .dr_verify_arg  = ctx,
        };
	int rc;

	ABT_mutex_lock(state->pts_lock);
	rc = prep_job_check(ctx);
	if (rc != 0)
		goto out;

	/* A reintegration which found this job at work asked for it. */
	if (state->pts_skip_quiesce == job->ppj_instance)
		dr.dr_quiesce_sec = 0;

	rc = ds_pool_tgt_discard_start(ctx->pjc_pool, &dr);
	if (rc != 0)
		goto out;

	pool_prep_job_discarding(job);
	if (manual) {
		state->pts_accepted_id       = job->ppj_id;
		state->pts_accepted_instance = job->ppj_instance;
	}
out:
	ABT_mutex_unlock(state->pts_lock);
	return rc;
}

/* A job which was canceled, or whose pool stops, does not start a step. */
static int
prep_job_step(struct prep_job_ctx *ctx, int (*step)(struct prep_job_ctx *ctx))
{
	int rc;

	rc = prep_job_check(ctx);
	if (rc != 0)
		return rc;
	return step(ctx);
}

/* Times a job plans again because the containers of its targets changed under its plan. */
#define PREP_PLAN_ROUNDS 4

/* b, c and d as steps of the job, for pool_prep_plan_rounds(). */
static int
prep_plan_step_b(void *arg)
{
	return prep_job_step(arg, prep_job_make_plan);
}

static int
prep_plan_step_c(void *arg)
{
	return prep_job_step(arg, prep_job_settle_dtx);
}

static int
prep_plan_step_d(void *arg)
{
	return prep_job_step(arg, prep_job_recover_conts);
}

/*
 * b to d, up to the recovery of the containers: plan, settle the DTXs for that plan, and
 * recover by it. If the targets do not have the containers of the plan when the recovery
 * holds the lock of the directory, all three are done again: what is destroyed is what the
 * DTXs were settled for.
 */
static int
prep_job_plan_and_recover(struct prep_job_ctx *ctx)
{
	static const struct pool_prep_plan_ops ops = {
	    .po_plan    = prep_plan_step_b,
	    .po_settle  = prep_plan_step_c,
	    .po_recover = prep_plan_step_d,
	};
	int planned;
	int rc;

	rc = pool_prep_plan_rounds(&ops, ctx, PREP_PLAN_ROUNDS, &planned);
	if (planned > 1)
		DL_INFO(rc,
			DF_UUID ": preparation job " DF_X64 ": the containers of its targets "
				"changed, planned %d times",
			DP_UUID(ctx->pjc_pool->sp_uuid), ctx->pjc_job->ppj_instance, planned);
	return rc;
}

/*
 * The steps of a job which was granted, in the order a to d of the top of srv_prep_freeze.c:
 *
 *   a  prep_job_close_gates()
 *      prep_job_clear_iv_cache()
 *   b  prep_job_make_plan()         \
 *   c  prep_job_settle_dtx()         } prep_job_plan_and_recover()
 *   d  prep_job_recover_conts()     /
 *      prep_job_reset_stable()
 *      prep_job_start_discard()     the discard ULT discards, runs prep_job_discard_verify()
 *                                   before it publishes its result, and ends the job with
 *                                   prep_job_discard_done()
 *
 * Before d no container is destroyed or created, no stable epoch is reset and nothing is
 * discarded; c does commit or abort DTXs.
 *
 * \param[out]	handed_over	the discard ULT finishes the job
 */
static int
prep_job_run(struct prep_job_ctx *ctx, bool *handed_over)
{
	int rc;

	ds_pool_child_restart_test(ctx->pjc_pool->sp_uuid, 1, false);
	ds_pool_child_restart_test(ctx->pjc_pool->sp_uuid, 5, false);
	ds_pool_child_restart_test(ctx->pjc_pool->sp_uuid, 6, false);
	rc = prep_job_step(ctx, prep_job_close_gates);
	if (rc == 0)
		rc = prep_job_step(ctx, prep_job_clear_iv_cache);
	if (rc == 0)
		rc = prep_job_plan_and_recover(ctx);
	if (rc != 0)
		return rc;
	ds_pool_child_restart_test(ctx->pjc_pool->sp_uuid, 2, false);

	/*
	 * Nothing to discard: done, unless the job was canceled or the pool stops meanwhile.
	 * A manual discard goes on: its command is accepted when its discard ULT runs, and
	 * it is queried and waited for by the state of that ULT.
	 */
	if (ctx->pjc_job->ppj_params.ppp_op != POOL_PREP_DISCARD &&
	    !prep_plan_discards(ctx->pjc_plan))
		return prep_job_check(ctx);

	rc = prep_job_step(ctx, prep_job_reset_stable);
	if (rc == 0)
		rc = prep_job_start_discard(ctx);
	if (rc == 0)
		*handed_over = true;
	return rc;
}

static void
prep_job_ult(void *arg)
{
	struct prep_job_ctx *ctx         = arg;
	bool                 handed_over = false;
	int                  rc;

	rc = prep_job_run(ctx, &handed_over);
	if (!handed_over)
		prep_job_finish(ctx, rc, false /* discarded */);
}

/* Ask the leader whether job \a instance may work for the attempt of \a req. */
static int
prep_grant_ask(struct prep_req *req, uint64_t instance)
{
	struct pool_prep_grant_in  *in;
	struct pool_prep_grant_out *out;
	crt_endpoint_t              ep  = {.ep_rank = req->pr_leader};
	crt_opcode_t                opc = POOL_PREP_GRANT;
	crt_rpc_t                  *rpc;
	int                         rc;

	/* Not an error which the control plane retries by itself, as -DER_TIMEDOUT is. */
	if (DAOS_FAIL_CHECK(DAOS_POOL_PREP_GRANT_DROP))
		return -DER_IO;

	rc = ds_pool_encode_opc(&opc);
	if (rc != 0)
		return rc;
	rc = crt_req_create(dss_get_module_info()->dmi_ctx, &ep, opc, &rpc);
	if (rc != 0)
		return rc;

	in = crt_req_get(rpc);
	uuid_copy(in->pgi_uuid, req->pr_pool->sp_uuid);
	in->pgi_term     = req->pr_id.ppi_term;
	in->pgi_seq      = req->pr_id.ppi_seq;
	in->pgi_rank     = dss_self_rank();
	in->pgi_instance = instance;

	rc = dss_rpc_send(rpc);
	if (rc == 0) {
		out = crt_reply_get(rpc);
		rc  = out->pgo_rc;
	}
	crt_req_decref(rpc);
	return rc;
}

/*
 * Register a job for \a req, ask for its grant, and start it. The preparation lock is held
 * on entry and on return, and released in between.
 *
 * \return	0: the job runs. Otherwise no job of this request is registered, and nothing
 *		was changed.
 */
static int
prep_job_start(struct prep_req *req, bool inherit)
{
	struct pool_prep_tgt_state *state = req->pr_state;
	struct prep_job_ctx        *ctx;
	struct pool_prep_job       *job;
	/* Never used twice, also not after a restart of the engine. */
	uint64_t                    instance = d_hlc_get();
	int                         grant_rc;
	int                         rc;

	/* Everything which can fail by itself comes before the grant is asked. */
	rc = prep_job_ctx_alloc(req, &ctx);
	if (rc != 0)
		return rc;

	rc = pool_prep_res_reserve(&state->pts_rank, &req->pr_params);
	if (rc != 0)
		goto err;

	rc = pool_prep_job_register(&state->pts_rank, &req->pr_id, &req->pr_params, instance,
				    inherit, &job);
	if (rc != 0)
		goto err;

	ABT_mutex_unlock(state->pts_lock);
	grant_rc = prep_grant_ask(req, instance);
	ABT_mutex_lock(state->pts_lock);

	/* Without an answer the job is not granted: the leader starts over with a new attempt. */
	rc = pool_prep_job_granted(&state->pts_rank, instance, grant_rc == 0);
	if (rc != 0) {
		DL_INFO(rc,
			DF_UUID ": attempt " DF_PREP_ID ": job " DF_X64
				" may not work: grant " DF_RC,
			DP_UUID(req->pr_pool->sp_uuid), DP_PREP_ID(&req->pr_id), instance,
			DP_RC(grant_rc));
		if (rc == -DER_NO_PERM && grant_rc == -DER_NO_PERM)
			/* The leader gave the attempt up: as any request of the past. */
			rc = -DER_STALE;
		else if (rc == -DER_NO_PERM && grant_rc != 0)
			/* Why it is not known whether it was granted says more. */
			rc = grant_rc;
		goto err;
	}

	/* Granted, so still registered: no pointer was kept across the request above. */
	job = state->pts_rank.ppr_job;
	D_ASSERT(job != NULL && job->ppj_instance == instance);
	ctx->pjc_job = job;
	/* It may change its targets from here on: what was known of them is not anymore. */
	pool_prep_res_begin(&state->pts_rank, &job->ppj_params, instance);

	rc = dss_ult_create(prep_job_ult, ctx, DSS_XS_SYS, 0, 0, NULL);
	if (rc != 0) {
		pool_prep_res_end(&state->pts_rank, &job->ppj_params, instance, rc, false);
		pool_prep_job_exit(job, rc);
		/* As prep_job_finish() does for a manual discard which failed. */
		if (req->pr_params.ppp_op == POOL_PREP_DISCARD)
			ds_pool_tgt_discard_publish_failed(req->pr_pool, rc,
							   req->pr_params.ppp_map_ver);
		goto err;
	}

	D_INFO(DF_UUID ": attempt " DF_PREP_ID ": preparation job " DF_X64 " started: op %u mode "
		       "%u map version %u, %u targets, reset_all %d, inherit %d\n",
	       DP_UUID(req->pr_pool->sp_uuid), DP_PREP_ID(&req->pr_id), instance,
	       req->pr_params.ppp_op, req->pr_params.ppp_reint_mode, req->pr_params.ppp_map_ver,
	       req->pr_params.ppp_tgt_nr, req->pr_params.ppp_reset_all, inherit);
	return 0;
err:
	prep_job_ctx_free(ctx);
	return rc;
}

/*
 * The request.
 */

/* What can be told from the request alone. Nothing of this rank is changed for a bad one. */
static int
prep_req_validate(crt_rpc_t *rpc)
{
	struct pool_tgt_prep_in *in  = crt_req_get(rpc);
	struct pool_prep_tgt    *tgt = in->tpi_tgts.ca_arrays;
	uint64_t                 i;

	if (in->tpi_rank != dss_self_rank() || (in->tpi_flags & ~POOL_PREP_F_ALL) != 0 ||
	    in->tpi_seq == 0 || in->tpi_reset_all > 1)
		return -DER_INVAL;
	/* Only the targets of a reintegration owe a full preparation. */
	if ((in->tpi_flags & POOL_PREP_F_SYNC_DISCARD) && in->tpi_op != POOL_PREP_REINT)
		return -DER_INVAL;
	/* The modification fence of VOS is set to the version after it. */
	if (in->tpi_map_ver == UINT32_MAX)
		return -DER_INVAL;
	/* Only a reintegration in incremental mode keeps stable epochs, or resets them all. */
	if (in->tpi_reset_all != 0 &&
	    (in->tpi_op != POOL_PREP_REINT || in->tpi_reint_mode != DAOS_REINT_MODE_INCREMENTAL))
		return -DER_INVAL;

	switch (in->tpi_op) {
	case POOL_PREP_REINT:
	case POOL_PREP_EXTEND:
		if (in->tpi_quiesce_sec != 0)
			return -DER_INVAL;
		break;
	case POOL_PREP_DISCARD:
		/*
		 * Only for a pool whose reintegration discards anyway, without a list, and
		 * for all the targets of the rank.
		 */
		if (in->tpi_reint_mode != DAOS_REINT_MODE_DATA_SYNC || in->tpi_cont_nr != 0 ||
		    in->tpi_quiesce_sec > DAOS_POOL_DISCARD_QUIESCE_MAX_SEC ||
		    in->tpi_tgts.ca_count != dss_tgt_nr)
			return -DER_INVAL;
		break;
	default:
		return -DER_INVAL;
	}

	if (in->tpi_reint_mode != DAOS_REINT_MODE_DATA_SYNC &&
	    in->tpi_reint_mode != DAOS_REINT_MODE_NO_DATA_SYNC &&
	    in->tpi_reint_mode != DAOS_REINT_MODE_INCREMENTAL)
		return -DER_INVAL;

	if (tgt == NULL || in->tpi_tgts.ca_count == 0 || in->tpi_tgts.ca_count > dss_tgt_nr)
		return -DER_INVAL;
	for (i = 0; i < in->tpi_tgts.ca_count; i++) {
		if (tgt[i].ppt_idx >= dss_tgt_nr)
			return -DER_INVAL;
	}

	if (in->tpi_cont_nr > 0 && in->tpi_cont_bulk == CRT_BULK_NULL)
		return -DER_INVAL;

	return 0;
}

static int
prep_bulk_cb(const struct crt_bulk_cb_info *cb_info)
{
	ABT_eventual *eventual = cb_info->bci_arg;

	ABT_eventual_set(*eventual, (void *)&cb_info->bci_rc, sizeof(cb_info->bci_rc));
	return 0;
}

/* Fetch the list of containers of the request. */
static int
prep_req_fetch_conts(crt_rpc_t *rpc, struct prep_req *req)
{
	struct pool_tgt_prep_in *in         = crt_req_get(rpc);
	crt_bulk_t               bulk_local = CRT_BULK_NULL;
	ABT_eventual             eventual;
	struct crt_bulk_desc     desc = {0};
	crt_bulk_opid_t          opid;
	uint64_t                 size;
	uint64_t                 len;
	uint64_t                 i;
	d_sg_list_t              sgl;
	d_iov_t                  iov;
	int                     *status;
	int                      rc;

	if (in->tpi_cont_nr == 0)
		return 0;

	rc = crt_bulk_get_len(in->tpi_cont_bulk, &len);
	if (rc != 0)
		return rc;
	size = in->tpi_cont_nr * sizeof(*req->pr_conts);
	if (in->tpi_cont_nr > UINT32_MAX || len != size)
		return -DER_INVAL;

	D_ALLOC(req->pr_conts, size);
	if (req->pr_conts == NULL)
		return -DER_NOMEM;

	d_iov_set(&iov, req->pr_conts, size);
	sgl.sg_nr     = 1;
	sgl.sg_nr_out = 0;
	sgl.sg_iovs   = &iov;
	rc            = crt_bulk_create(rpc->cr_ctx, &sgl, CRT_BULK_RW, &bulk_local);
	if (rc != 0)
		return rc;

	rc = ABT_eventual_create(sizeof(*status), &eventual);
	if (rc != ABT_SUCCESS)
		D_GOTO(out_bulk, rc = dss_abterr2der(rc));

	desc.bd_rpc        = rpc;
	desc.bd_bulk_op    = CRT_BULK_GET;
	desc.bd_remote_hdl = in->tpi_cont_bulk;
	desc.bd_local_hdl  = bulk_local;
	desc.bd_len        = size;
	rc                 = crt_bulk_transfer(&desc, prep_bulk_cb, &eventual, &opid);
	if (rc == 0) {
		rc = ABT_eventual_wait(eventual, (void **)&status);
		rc = rc != ABT_SUCCESS ? dss_abterr2der(rc) : *status;
	}
	ABT_eventual_free(&eventual);
	/* What this engine does not know of a container is refused, not ignored. */
	for (i = 0; rc == 0 && i < in->tpi_cont_nr; i++) {
		if (!pool_prep_cont_in_valid(&req->pr_conts[i]))
			rc = -DER_INVAL;
	}
	if (rc == 0)
		req->pr_cont_nr = in->tpi_cont_nr;
out_bulk:
	crt_bulk_free(bulk_local);
	return rc;
}

static void
prep_req_fini(struct prep_req *req)
{
	pool_prep_params_fini(&req->pr_params);
	D_FREE(req->pr_conts);
	if (req->pr_pool != NULL)
		ds_pool_put(req->pr_pool);
}

static int
prep_req_init(crt_rpc_t *rpc, struct prep_req *req)
{
	struct pool_tgt_prep_in *in     = crt_req_get(rpc);
	struct pool_prep_params  params = {
	     .ppp_op           = in->tpi_op,
	     .ppp_reint_mode   = in->tpi_reint_mode,
	     .ppp_debt_seq     = in->tpi_debt_seq,
	     .ppp_policy_seq   = in->tpi_policy_seq,
	     .ppp_map_ver      = in->tpi_map_ver,
	     .ppp_reset_all    = in->tpi_reset_all != 0,
	     .ppp_sync_discard = (in->tpi_flags & POOL_PREP_F_SYNC_DISCARD) != 0,
	     .ppp_isolate      = (in->tpi_flags & POOL_PREP_F_ISOLATE) != 0,
	     .ppp_gen_bound    = (uint32_t)in->tpi_gen_bound,
	     .ppp_quiesce_sec  = in->tpi_quiesce_sec,
	     .ppp_tgt_nr       = in->tpi_tgts.ca_count,
	     .ppp_tgts         = in->tpi_tgts.ca_arrays,
        };
	int rc;

	memset(req, 0, sizeof(*req));
	req->pr_id.ppi_term = in->tpi_term;
	req->pr_id.ppi_seq  = in->tpi_seq;
	req->pr_deadline    = daos_getmtime_coarse() + in->tpi_wait_ms;

	/* The grant is asked of who sent the request. */
	rc = crt_req_src_rank_get(rpc, &req->pr_leader);
	if (rc != 0)
		return rc;

	rc = ds_pool_lookup(in->tpi_uuid, &req->pr_pool);
	if (rc != 0)
		return rc;
	req->pr_state = req->pr_pool->sp_prep;

	rc = pool_prep_params_copy(&req->pr_params, &params);
	if (rc != 0)
		return rc;

	return prep_req_fetch_conts(rpc, req);
}

/*
 * A reintegration: its targets by the pool map of this rank. A rank which is excluded may
 * have no pool map, or an old one in which its targets are still in, and may never get a new
 * one: neither is a reason to refuse. The grant covers these, see pool_prep_job_granted().
 */
static int
prep_req_check_map(struct prep_req *req)
{
	struct ds_pool *pool = req->pr_pool;
	d_rank_t        rank = dss_self_rank();
	uint32_t        ver;
	int             i;
	int             rc = 0;

	ABT_rwlock_rdlock(pool->sp_lock);
	if (pool->sp_map == NULL)
		goto out;

	ver = pool_map_get_version(pool->sp_map);
	if (ver < req->pr_params.ppp_map_ver)
		goto out;
	if (ver > req->pr_params.ppp_map_ver) {
		/* The leader screened the request with a pool map of the past. */
		rc = -DER_AGAIN;
		D_INFO(DF_UUID ": attempt " DF_PREP_ID ": pool map version %u, here %u\n",
		       DP_UUID(pool->sp_uuid), DP_PREP_ID(&req->pr_id), req->pr_params.ppp_map_ver,
		       ver);
		goto out;
	}

	for (i = 0; i < req->pr_params.ppp_tgt_nr; i++) {
		uint32_t            idx = req->pr_params.ppp_tgts[i].ppt_idx;
		struct pool_target *tgt = NULL;

		if (pool_map_find_target_by_rank_idx(pool->sp_map, rank, idx, &tgt) != 1 ||
		    !(tgt->ta_comp.co_status & (PO_COMP_ST_DOWN | PO_COMP_ST_DOWNOUT))) {
			rc = -DER_NO_PERM;
			D_ERROR(DF_UUID ": attempt " DF_PREP_ID ": target %u is not excluded in "
					"pool map version %u, status %u\n",
				DP_UUID(pool->sp_uuid), DP_PREP_ID(&req->pr_id), idx, ver,
				tgt == NULL ? 0 : tgt->ta_comp.co_status);
			goto out;
		}
	}
out:
	ABT_rwlock_unlock(pool->sp_lock);
	return rc;
}

/*
 * What this rank checks by itself, before the request is seen by the rules. These are early
 * answers, not what protects the targets: that is the grant.
 *
 * \return	0; 1 to reply "still preparing"; or a negative error.
 */
static int
prep_req_check_local(struct prep_req *req)
{
	struct ds_pool *pool = req->pr_pool;
	int             rc   = 0;

	switch (req->pr_params.ppp_op) {
	case POOL_PREP_DISCARD:
		rc = ds_pool_tgt_discard_self_validate(pool, req->pr_params.ppp_map_ver);
		if (rc == 0 && ds_pool_is_rebuilding(pool))
			rc = -DER_BUSY;
		return rc;
	case POOL_PREP_REINT:
		rc = prep_req_check_map(req);
		if (rc != 0)
			return rc;
		break;
	default:
		/* An extension: the rank may not be in the pool map of this rank at all. */
		break;
	}

	/*
	 * The leader took the rebuild before as over; this rank may still be finishing it.
	 * It is waited for within the budget.
	 */
	while (ds_pool_is_rebuilding(pool)) {
		if (daos_getmtime_coarse() >= req->pr_deadline)
			return 1;
		dss_sleep(PREP_POLL_MS);
	}
	return 0;
}

/*
 * Handle the request by the rules of srv_prep.h, under the preparation lock.
 *
 * \return	what to reply: 0 with \a statep and \a instancep, or an error.
 */
static int
prep_req_handle(struct prep_req *req, uint32_t *statep, uint64_t *instancep)
{
	struct pool_prep_tgt_state *state = req->pr_state;
	enum pool_prep_reply        reply;
	enum pool_prep_act          act;
	bool                        skip_quiesce;
	int                         rc;

	ABT_mutex_lock(state->pts_lock);
	for (;;) {
		act = pool_prep_rank_request(&state->pts_rank, &req->pr_id, &req->pr_params,
					     &skip_quiesce);
		if (skip_quiesce) {
			/* For the job, which may not have started its discard ULT yet ... */
			state->pts_skip_quiesce = state->pts_rank.ppr_job->ppj_instance;
			/* ... and for the discard ULT, if it runs. */
			ds_pool_tgt_discard_skip_quiesce(req->pr_pool);
		}

		switch (act) {
		case POOL_PREP_ACT_NEW:
		case POOL_PREP_ACT_NEW_INHERIT:
			rc = prep_job_start(req, act == POOL_PREP_ACT_NEW_INHERIT);
			if (rc != 0)
				goto out;
			/* fall through */
		case POOL_PREP_ACT_WAIT_SAME:
			prep_wait_own_job(req);
			rc = pool_prep_job_reply(&state->pts_rank, &req->pr_id, &reply, instancep);
			/*
			 * "Prepared" is the answer of a job which may be over for long: not
			 * for targets whose pool child was restarted, or whose storage was
			 * replaced, since the job worked on them.
			 */
			if (rc == 0 && reply == POOL_PREP_REPLY_READY)
				rc = prep_req_still_prepared(req, *instancep);
			if (rc == 0)
				*statep = reply == POOL_PREP_REPLY_READY ? POOL_TGT_PREP_READY
									 : POOL_TGT_PREP_PREPARING;
			goto out;
		case POOL_PREP_ACT_WAIT_OLD:
		case POOL_PREP_ACT_CANCEL_WAIT:
			/* Then the request is decided again, by what there is then. */
			if (prep_wait_job_exit(req))
				continue;
			/* fall through */
		case POOL_PREP_ACT_PREPARING:
			*statep = POOL_TGT_PREP_PREPARING;
			D_GOTO(out, rc = 0);
		case POOL_PREP_ACT_REUSED:
			*statep = POOL_TGT_PREP_REUSED;
			D_GOTO(out, rc = 0);
		case POOL_PREP_ACT_BUSY:
			D_GOTO(out, rc = -DER_BUSY);
		case POOL_PREP_ACT_STALE:
			D_GOTO(out, rc = -DER_STALE);
		case POOL_PREP_ACT_FAILED:
			/* Read under the lock under which it was decided. */
			D_GOTO(out, rc = pool_prep_rank_failed_rc(&state->pts_rank));
		default:
			D_ASSERTF(0, "action %d\n", act);
		}
	}
out:
	/*
	 * A manual discard which was handed over was accepted, whatever became of its job
	 * since: the job may have failed, or have been replaced by the next one. Whether its
	 * discard succeeded is to be queried, it is not what the command reports.
	 */
	if (rc != 0 && req->pr_params.ppp_op == POOL_PREP_DISCARD &&
	    pool_prep_id_cmp(&state->pts_accepted_id, &req->pr_id) == 0) {
		*statep    = POOL_TGT_PREP_READY;
		*instancep = state->pts_accepted_instance;
		rc         = 0;
	}
	ABT_mutex_unlock(state->pts_lock);
	return rc;
}

void
ds_pool_tgt_prep_handler(crt_rpc_t *rpc)
{
	struct pool_tgt_prep_in  *in  = crt_req_get(rpc);
	struct pool_tgt_prep_out *out = crt_reply_get(rpc);
	struct prep_req           req = {0};
	int                       rc;

	rc = prep_req_validate(rpc);
	if (rc != 0)
		goto out;

	/* The fault injections of the request this one replaces, see ds_pool_recov_cont_handler().
	 */
	if (in->tpi_op != POOL_PREP_DISCARD) {
		if (DAOS_FAIL_CHECK(DAOS_POOL_REINT_SLOW))
			dss_sleep(6000);
		if (DAOS_FAIL_CHECK(DAOS_POOL_RECOV_CONT_FAIL))
			D_GOTO(out, rc = -DER_IO);
	}

	rc = prep_req_init(rpc, &req);
	if (rc != 0)
		goto out;

	rc = prep_req_check_local(&req);
	if (rc > 0) {
		out->tpo_state = POOL_TGT_PREP_PREPARING;
		D_GOTO(out, rc = 0);
	}
	if (rc != 0)
		goto out;

	rc = prep_req_handle(&req, &out->tpo_state, &out->tpo_instance);
out:
	DL_CDEBUG(rc != 0, DLOG_ERR, DLOG_INFO, rc,
		  DF_UUID ": attempt " DF_U64 "." DF_U64 ": op %u, %u targets, map version %u: "
			  "state %u, job " DF_X64,
		  DP_UUID(in->tpi_uuid), in->tpi_term, in->tpi_seq, in->tpi_op,
		  (unsigned int)in->tpi_tgts.ca_count, in->tpi_map_ver, out->tpo_state,
		  out->tpo_instance);
	out->tpo_rc = rc;
	crt_reply_send(rpc);
	prep_req_fini(&req);
}
