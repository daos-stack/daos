/**
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
/**
 * ds_pool: What a preparation job does on the xstreams of its targets
 *
 * A job prepares its targets in four steps, in this order (srv_prep_tgt.c::prep_job_run()):
 *
 *   a. Close the gates: set the fence version of the targets, the modification fence of VOS
 *      and the gate of the global stable epochs, and wait for the updates of a stable epoch
 *      which are inside the gate. From then on nothing which relies on an older pool map
 *      starts to modify the targets, and no stable epoch moves.
 *   b. Survey, read-only: the containers of each target and their global stable epochs. The
 *      job decides from it what it keeps, discards, destroys and creates: the plan.
 *   c. Settle the DTXs which were there when the fence was set. In a container which is
 *      kept, none of them is modifying it when it is checked, and the fence keeps a
 *      request of before from starting to; those which are prepared and idle are left to
 *      the DTX resync which runs once the target is UP, and may still be committed or
 *      aborted by who decides for them: nothing here relies on them staying as they are.
 *      In a container which is discarded or destroyed, all of them are resolved here:
 *      nobody else does it on a target which is excluded, and none may commit or abort
 *      after the discard.
 *   d. Only then what cannot be undone: the recovery of the containers, the reset of the
 *      stable epochs, the discard. The recovery holds the lock of the container directory
 *      of the pool on this rank and checks that the targets still have the containers of
 *      the plan: if not, nothing is destroyed or created, and the job starts over at b.
 *      It destroys what the plan destroys and c settled, and creates what the plan
 *      creates; a container counts as empty only if the recovery really created it.
 *
 * A job which fails or is canceled before d has not recovered, reset or discarded anything;
 * the DTXs which c committed or aborted stay so. The fence and the gate stay as they are in
 * any case.
 *
 * The functions here run a step on every target of a plan, each on its own xstream. The plan
 * is written by one target for itself, and by the job between two steps: never by both.
 */
#define D_LOGFAC DD_FAC(pool)

#include <daos_srv/pool.h>
#include <daos_srv/container.h>
#include <daos_srv/vos.h>
#include <daos_srv/daos_engine.h>
#include "srv_internal.h"
#include "srv_prep.h"

/*
 * The gate of the global stable epochs, see struct ds_pool_child.
 */

/* Whether the target is UPIN in a pool map newer than \a fence_ver. */
static bool
prep_tgt_upin_after(struct ds_pool_child *child, uint32_t fence_ver)
{
	struct ds_pool     *pool = child->spc_pool;
	struct pool_target *tgt  = NULL;
	bool                upin = false;

	ABT_rwlock_rdlock(pool->sp_lock);
	if (pool->sp_map != NULL && pool_map_get_version(pool->sp_map) > fence_ver &&
	    pool_map_find_target_by_rank_idx(pool->sp_map, dss_self_rank(),
					     dss_get_module_info()->dmi_tgt_id, &tgt) == 1)
		upin = tgt->ta_comp.co_status == PO_COMP_ST_UPIN;
	ABT_rwlock_unlock(pool->sp_lock);

	return upin;
}

/**
 * Whether work of a rebuild is old for the target of \a child, which was prepared for a
 * reintegration: of an execution which is over, or of another pool service leader. Only if
 * the preparation was told that no rebuild of the pool went on (POOL_PREP_F_ISOLATE) and
 * the target is not UPIN again; the target was discarded, or keeps its data, since.
 * - A migration (\a ver is not 0) of a rebuild of a pool map version which is not newer
 *   than the preparation: the rebuild of a reintegration, and its retries, are newer.
 * - A cleanup (\a ver is 0): its version says nothing, the cleanup of the reintegration
 *   which failed is of a version before it. It is old if its leader term \a term is before
 *   the one of the preparation, or before the one this engine knows from the pool service;
 *   and, in the term of the preparation, if the count of its generation \a gen is not above
 *   the number of executions which the leader had allocated when it screened the
 *   preparation, which the preparation brought: such a cleanup was sent before, or could
 *   have been, whenever it arrives. What the leader authorizes afterwards has a higher
 *   count.
 * On the xstream of the target.
 */
bool
ds_pool_child_rebuild_old(struct ds_pool_child *child, uint32_t ver, uint64_t term, uint32_t gen)
{
	struct pool_prep_old_view v = {
	    .pov_isolate   = child->spc_prep_isolate,
	    .pov_fence_ver = child->spc_prep_fence_ver,
	    .pov_prep_term = child->spc_prep_term,
	    .pov_prep_gen  = child->spc_prep_gen,
	    .pov_iv_term   = child->spc_pool->sp_iv_ns->iv_master_term,
	};
	bool old;

	/* The rule is pool_prep_work_old(); the pool map is only looked at for old work. */
	old = pool_prep_work_old(&v, ver, term, gen);
	if (v.pov_isolate && DAOS_FAIL_CHECK(DAOS_POOL_REBUILD_OLD))
		old = true;
	if (!old)
		return false;
	v.pov_upin_after = prep_tgt_upin_after(child, v.pov_fence_ver);
	return !v.pov_upin_after;
}

/**
 * Work of a rebuild is about to modify the target of \a child: a migration which writes or
 * punches, a cleanup which deletes. On the xstream of the target, without yielding between
 * the check and what it protects. Work which is old, see ds_pool_child_rebuild_old(), is
 * refused. Otherwise it enters the register of the requests at work on the target, which
 * the next preparation waits for, and leaves with ds_pool_child_rebuild_exit().
 *
 * \return	0, or -DER_SHUTDOWN if the work is refused.
 */
int
ds_pool_child_rebuild_enter(struct ds_pool_child *child, uint32_t ver, uint64_t term, uint32_t gen,
			    uint32_t *cookie)
{
	if (ds_pool_child_rebuild_old(child, ver, term, gen)) {
		D_INFO(DF_UUID ": work of a rebuild (pool map version %u, term " DF_U64
			       ", generation %u) is refused: the target was prepared at version "
			       "%u, term " DF_U64 ", generation %u, and no rebuild went on then\n",
		       DP_UUID(child->spc_uuid), ver, term, gen, child->spc_prep_fence_ver,
		       child->spc_prep_term, child->spc_prep_gen);
		return -DER_SHUTDOWN;
	}
	/* prep_tgt_upin_after() may have yielded for the lock of the pool map. */
	*cookie = ds_pool_mod_reg_enter(&child->spc_prep_reqs, child->spc_prep_fence_ver);
	return 0;
}

void
ds_pool_child_rebuild_exit(struct ds_pool_child *child, uint32_t cookie)
{
	ds_pool_mod_reg_exit(&child->spc_prep_reqs, cookie, child->spc_prep_fence_ver);
}

/**
 * Whether the target of \a child has to treat its data as a pool whose reintegration is
 * incremental does. Yes once the engine was told so, by the properties of the pool or by a
 * preparation which was granted that mode, and from then on for the life of the pool child,
 * whatever the properties say later: they reach an engine late, and the gate of a
 * preparation, which carries the mode, opens again. Yes, without being remembered, while
 * the properties are not known. On the xstream of the target.
 */
bool
ds_pool_child_incr(struct ds_pool_child *child)
{
	enum ds_pool_incr st = ds_pool_incr_state(child->spc_pool);

	if (st == DS_POOL_INCR_YES)
		child->spc_incr_seen = true;
	return child->spc_incr_seen || st == DS_POOL_INCR_UNKNOWN;
}

/**
 * Whether the rules of a pool whose reintegration is incremental apply to \a pool on this
 * engine, see ds_pool_incr_rule(): the one place which reads what the engine was told. An
 * engine which is only a source of a rebuild, and never gets a preparation, is told as any
 * other: by the properties of the pool, which the pool service leader sends to every engine
 * of the pool and which an engine asks for when it does not have them.
 */
enum ds_pool_incr
ds_pool_incr_state(struct ds_pool *pool)
{
	return ds_pool_incr_rule(pool->sp_prop_known, pool->sp_incr_enabled, pool->sp_reint_mode);
}

/**
 * Whether the VOS and the EC aggregation of the target of \a child may run, see
 * daos_srv/pool_agg_rule.h. To be asked on the xstream of the target, before a round and
 * while one runs: a round which runs when the answer becomes "no" gives up.
 */
bool
ds_pool_child_agg_allowed(struct ds_pool_child *child)
{
	struct ds_pool         *pool = child->spc_pool;
	struct pool_target     *tgt  = NULL;
	struct ds_pool_agg_view view = {0};
	enum ds_pool_incr       st;
	uint32_t                ver = 0;

	/*
	 * Without a lock for the pools which the rule does not change anything for. A gate
	 * which is closed is looked at with the lock, whatever the mode of the engine says.
	 */
	if (!ds_pool_child_incr(child) && !child->spc_stable_gate_closed)
		return true;

	/* For INC_REINT56: an engine which was not told that its rank is excluded. */
	if (DAOS_FAIL_CHECK(DAOS_POOL_AGG_HOLD) &&
	    daos_fail_value_get() >= DAOS_POOL_AGG_HOLD_LET_IN)
		return true;

	ABT_rwlock_rdlock(pool->sp_lock);
	if (pool->sp_map != NULL) {
		ver = pool_map_get_version(pool->sp_map);
		if (pool_map_find_target_by_rank_idx(pool->sp_map, dss_self_rank(),
						     dss_get_module_info()->dmi_tgt_id,
						     &tgt) == 1) {
			view.av_found  = true;
			view.av_status = tgt->ta_comp.co_status;
		}
	}
	ABT_rwlock_unlock(pool->sp_lock);

	/*
	 * What is of the pool child and of the properties is read after the lock, which may
	 * have been waited for, and nothing yields from here to the return: the answer is
	 * of now.
	 */
	st                 = ds_pool_incr_state(pool);
	view.av_mode_known = st != DS_POOL_INCR_UNKNOWN;
	view.av_mode       = (child->spc_incr_seen || st == DS_POOL_INCR_YES)
				 ? DAOS_REINT_MODE_INCREMENTAL
				 : DAOS_REINT_MODE_DATA_SYNC;

	view.av_open_confirmed = !child->spc_open_unconfirmed;
	view.av_gate_closed    = child->spc_stable_gate_closed;
	view.av_gate_incr      = child->spc_gate_incr;
	view.av_upin_after =
	    view.av_found && view.av_status == PO_COMP_ST_UPIN && ver > child->spc_prep_fence_ver;
	return ds_pool_agg_rule(&view);
}

/**
 * An aggregation round, VOS or EC, of a container of the target of \a child asks to start;
 * on the xstream of the target. Everything which may yield before the round does its
 * first step was done by the caller before: between the answer and the count nothing
 * yields, so a preparation which closes the gate either sees the round and waits for it,
 * or the round is not let in. ds_pool_child_agg_leave() when the round is over, however
 * it ended.
 *
 * \return	false if the round must not start.
 */
bool
ds_pool_child_agg_enter(struct ds_pool_child *child)
{
	if (!ds_pool_child_agg_allowed(child))
		return false;
	child->spc_agg_rounds++;
	return true;
}

/**
 * Whether the gate of the target, closed by a preparation which was granted the incremental
 * mode, still keeps the aggregation out: the target is not UPIN in a pool map newer than the
 * fence. For the tests: it does not go through ds_pool_child_agg_allowed(), so that it
 * tells when that check was not made, or was made too early. May yield.
 */
bool
ds_pool_child_agg_gate_refuses(struct ds_pool_child *child)
{
	return child->spc_stable_gate_closed && child->spc_gate_incr &&
	       !prep_tgt_upin_after(child, child->spc_prep_fence_ver);
}

void
ds_pool_child_agg_leave(struct ds_pool_child *child)
{
	D_ASSERT(child->spc_agg_rounds > 0);
	child->spc_agg_rounds--;
}

/*
 * Whether an aggregation round runs on the target: the preparation waits until it gave up,
 * which it does once ds_pool_child_agg_allowed() says no.
 */
static bool
prep_tgt_aggregating(struct prep_plan *plan, struct ds_pool_child *child)
{
	/*
	 * By the mode which the pool service leader granted to the preparation, not by the
	 * one this engine has: the properties of the pool may reach it later.
	 */
	if (!plan->pp_incr)
		return false;
	return child->spc_agg_rounds > 0;
}

bool
ds_pool_child_stable_gate_enter(struct ds_pool_child *child)
{
	if (child->spc_stable_gate_closed) {
		uint32_t fence_ver = child->spc_prep_fence_ver;

		/*
		 * It opens when the target serves again, by a pool map the preparation has
		 * not seen. Whatever became of the job which closed it does not open it.
		 */
		if (!prep_tgt_upin_after(child, fence_ver))
			return false;
		/* The pool map was read with a lock: closed again meanwhile? */
		if (child->spc_prep_fence_ver != fence_ver)
			return false;
		child->spc_stable_gate_closed = false;
	}

	child->spc_stable_gate_users++;
	return true;
}

void
ds_pool_child_stable_gate_leave(struct ds_pool_child *child)
{
	D_ASSERT(child->spc_stable_gate_users > 0);
	child->spc_stable_gate_users--;
}

/*
 * The plan.
 */

static int
prep_cont_cmp(const void *a, const void *b)
{
	const struct prep_cont *ca = a;
	const struct prep_cont *cb = b;

	return uuid_compare(ca->pc_uuid, cb->pc_uuid);
}

struct prep_cont *
ds_pool_prep_plan_find(struct prep_tgt_plan *tp, const uuid_t cont)
{
	struct prep_cont key;

	if (tp->ptp_nr == 0)
		return NULL;
	uuid_copy(key.pc_uuid, cont);
	return bsearch(&key, tp->ptp_conts, tp->ptp_nr, sizeof(key), prep_cont_cmp);
}

int
ds_pool_prep_plan_add(struct prep_tgt_plan *tp, const uuid_t cont, daos_epoch_t stable,
		      uint32_t act)
{
	struct prep_cont *pc;

	if (tp->ptp_nr == tp->ptp_cap) {
		uint32_t cap = tp->ptp_cap == 0 ? 16 : tp->ptp_cap * 2;

		D_REALLOC_ARRAY(pc, tp->ptp_conts, tp->ptp_cap, cap);
		if (pc == NULL)
			return -DER_NOMEM;
		tp->ptp_conts = pc;
		tp->ptp_cap   = cap;
	}

	pc = &tp->ptp_conts[tp->ptp_nr++];
	uuid_copy(pc->pc_uuid, cont);
	pc->pc_stable = stable;
	pc->pc_act    = act;
	return 0;
}

void
ds_pool_prep_plan_sort(struct prep_tgt_plan *tp)
{
	if (tp->ptp_nr > 1)
		qsort(tp->ptp_conts, tp->ptp_nr, sizeof(*tp->ptp_conts), prep_cont_cmp);
}

void
ds_pool_prep_plan_free(struct prep_plan *plan)
{
	uint32_t i;

	if (plan == NULL)
		return;
	for (i = 0; i < plan->pp_tgt_nr; i++)
		D_FREE(plan->pp_tgts[i].ptp_conts);
	D_FREE(plan->pp_tgts);
	D_FREE(plan);
}

int
ds_pool_prep_plan_alloc(struct ds_pool *pool, uint32_t map_ver, bool incr, bool isolate,
			uint64_t term, uint32_t gen_bound, struct pool_target_addr_list *tgts,
			struct prep_plan **planp)
{
	struct prep_plan *plan;
	int               i;

	D_ALLOC_PTR(plan);
	if (plan == NULL)
		return -DER_NOMEM;
	D_ALLOC_ARRAY(plan->pp_tgts, tgts->pta_number);
	if (plan->pp_tgts == NULL) {
		D_FREE(plan);
		return -DER_NOMEM;
	}

	uuid_copy(plan->pp_pool, pool->sp_uuid);
	plan->pp_map_ver   = map_ver;
	plan->pp_incr      = incr;
	plan->pp_isolate   = isolate;
	plan->pp_term      = term;
	plan->pp_gen_bound = gen_bound;

	plan->pp_tgt_nr = tgts->pta_number;
	for (i = 0; i < tgts->pta_number; i++)
		plan->pp_tgts[i].ptp_idx = tgts->pta_addrs[i].pta_target;

	*planp = plan;
	return 0;
}

/* The plan of the target of this xstream, or NULL if it is not one of the plan. */
static struct prep_tgt_plan *
prep_plan_self(struct prep_plan *plan)
{
	uint32_t idx = dss_get_module_info()->dmi_tgt_id;
	uint32_t i;

	for (i = 0; i < plan->pp_tgt_nr; i++) {
		if (plan->pp_tgts[i].ptp_idx == idx)
			return &plan->pp_tgts[i];
	}
	return NULL;
}

/*
 * Running a step on the targets of a plan.
 *
 * A step returns 0, PREP_STEP_* bits if it is to be run again, or a negative error.
 */
typedef int (*prep_step_fn_t)(struct prep_plan *plan, struct prep_tgt_plan *tp,
			      struct ds_pool_child *child);

struct prep_step {
	struct prep_plan *ps_plan;
	prep_step_fn_t    ps_fn;
};

static int
prep_step_one(void *arg)
{
	struct prep_step     *step = arg;
	struct prep_tgt_plan *tp   = prep_plan_self(step->ps_plan);
	struct ds_pool_child *child;

	if (tp == NULL)
		return 0;

	/* As for a discard: the target may not be started yet. */
	child = ds_pool_child_lookup(step->ps_plan->pp_pool);
	if (child == NULL) {
		tp->ptp_rc = -DER_AGAIN;
		return tp->ptp_rc;
	}

	/* No step touches a target which has no VOS pool to work on. */
	tp->ptp_rc = ds_pool_child_usable(child);
	/*
	 * Nor one whose pool child was restarted, or whose storage was replaced, since the
	 * first step of the job: what the job did there before is not there. The job fails,
	 * and the next attempt starts from its first step.
	 */
	if (tp->ptp_rc == 0) {
		tp->ptp_rc = pool_prep_gen_bind(&tp->ptp_gen, ds_pool_child_storage_gen(child));
		if (tp->ptp_rc != 0)
			D_ERROR(DF_UUID ": target %u: its storage is not the one the job "
					"started on (generation " DF_X64 ")\n",
				DP_UUID(step->ps_plan->pp_pool), tp->ptp_idx, tp->ptp_gen);
	}
	if (tp->ptp_rc == 0)
		tp->ptp_rc = step->ps_fn(step->ps_plan, tp, child);
	else
		DL_ERROR(tp->ptp_rc, DF_UUID ": target %u cannot be prepared",
			 DP_UUID(step->ps_plan->pp_pool), tp->ptp_idx);
	ds_pool_child_put(child);
	return tp->ptp_rc < 0 ? tp->ptp_rc : 0;
}

static int
prep_step_run(struct prep_plan *plan, prep_step_fn_t fn)
{
	struct prep_step step = {.ps_plan = plan, .ps_fn = fn};
	uint32_t         i;
	int              rc;

	rc = ds_pool_thread_collective(plan->pp_pool, 0 /* ex_status */, prep_step_one, &step,
				       DSS_ULT_DEEP_STACK);
	if (rc != 0)
		return rc;

	/* What any of the targets asks for. */
	for (i = 0; i < plan->pp_tgt_nr; i++) {
		if (plan->pp_tgts[i].ptp_rc > 0)
			rc |= plan->pp_tgts[i].ptp_rc;
	}
	return rc;
}

/* The target waits for \a blocker of \a cont: kept for who reports it. */
static int
prep_tgt_blocked(struct prep_tgt_plan *tp, const uuid_t cont, struct vos_dtx_blocker *blocker)
{
	uuid_copy(tp->ptp_blocked_cont, cont);
	tp->ptp_blocker = *blocker;
	return PREP_STEP_BLOCKED;
}

void
ds_pool_prep_log_blocked(struct prep_plan *plan, int rc, const char *what)
{
	uint32_t i;

	for (i = 0; i < plan->pp_tgt_nr; i++) {
		struct prep_tgt_plan   *tp  = &plan->pp_tgts[i];
		struct vos_dtx_blocker *blk = &tp->ptp_blocker;

		if (tp->ptp_rc == 0)
			continue;
		if (uuid_is_null(tp->ptp_blocked_cont)) {
			DL_ERROR(rc, DF_UUID ": rank %u target %u: %s: %d", DP_UUID(plan->pp_pool),
				 dss_self_rank(), tp->ptp_idx, what, tp->ptp_rc);
			continue;
		}
		DL_ERROR(rc,
			 DF_CONT ": rank %u target %u: %s: DTX " DF_DTI " epoch " DF_X64
				 " pool map version %u flags %#x state %#x, started " DF_U64,
			 DP_CONT(plan->pp_pool, tp->ptp_blocked_cont), dss_self_rank(), tp->ptp_idx,
			 what, DP_DTI(&blk->vdb_xid), blk->vdb_epoch, blk->vdb_ver, blk->vdb_flags,
			 blk->vdb_state, blk->vdb_start_time);
	}
}

/*
 * a. Close the gates.
 */

static int
prep_tgt_close_gates(struct prep_plan *plan, struct prep_tgt_plan *tp, struct ds_pool_child *child)
{
	/* The object requests which are at work now entered below the fence. */
	ds_pool_mod_reg_fence(&child->spc_prep_reqs, child->spc_prep_fence_ver, plan->pp_map_ver);
	if (child->spc_prep_fence_ver < plan->pp_map_ver)
		child->spc_prep_fence_ver = plan->pp_map_ver;
	child->spc_stable_gate_closed = true;
	/* Of the preparation which closed it last: a mode is not changed while a target is UP. */
	child->spc_gate_incr = plan->pp_incr;
	if (plan->pp_incr)
		child->spc_incr_seen = true;
	/* Of the preparation which raised the fence last, as the fence is what it is for. */
	child->spc_prep_isolate = plan->pp_isolate;
	child->spc_prep_term    = plan->pp_term;
	child->spc_prep_gen     = plan->pp_gen_bound;

	/*
	 * The target is not UPIN in pool map version pp_map_ver: a DTX of that version or of
	 * an older one was not meant for it, or is of before it was excluded. What is sent to
	 * it once it is UP has a newer version.
	 */
	vos_pool_mod_fence_set(child->spc_hdl, plan->pp_map_ver + 1);
	return 0;
}

int
ds_pool_prep_close_gates(struct prep_plan *plan)
{
	return prep_step_run(plan, prep_tgt_close_gates);
}

static int
prep_tgt_gate_busy(struct prep_plan *plan, struct prep_tgt_plan *tp, struct ds_pool_child *child)
{
	if (child->spc_stable_gate_users > 0)
		return PREP_STEP_BLOCKED;
	/*
	 * An object request which entered before the fence was raised: a read, or a
	 * modification which the fence of VOS does not see. Nothing is surveyed, destroyed
	 * or discarded under it.
	 */
	if (ds_pool_mod_reg_busy(&child->spc_prep_reqs))
		return PREP_STEP_BLOCKED;
	/*
	 * An aggregation round of the target, in a pool whose reintegration is incremental:
	 * it gives up now that the gate is closed, and nothing is written to the target for
	 * its reintegration before it has.
	 */
	if (prep_tgt_aggregating(plan, child)) {
		child->spc_agg_test_busy_seen++;
		return PREP_STEP_BLOCKED;
	}
	/* For INC_REINT52: a round which the test holds after it entered is waited for. */
	D_ASSERTF(!plan->pp_incr || child->spc_agg_test_held_in == 0,
		  DF_UUID ": target %u: the preparation does not wait for %u aggregation rounds "
			  "which entered\n",
		  DP_UUID(plan->pp_pool), tp->ptp_idx, child->spc_agg_test_held_in);
	return 0;
}

/*
 * Whether an update of a global stable epoch is still inside the gate of a target, or an
 * object request which entered below the fence is still at work on it.
 */
int
ds_pool_prep_gates_busy(struct prep_plan *plan)
{
	return prep_step_run(plan, prep_tgt_gate_busy);
}

/*
 * b. Survey.
 */

struct prep_survey_arg {
	struct prep_plan     *psa_plan;
	struct prep_tgt_plan *psa_tp;
};

/** vos_iter_cb_t */
static int
prep_survey_cont_cb(daos_handle_t ih, vos_iter_entry_t *entry, vos_iter_type_t type,
		    vos_iter_param_t *iter_param, void *cb_arg, unsigned int *acts)
{
	struct prep_survey_arg *arg = cb_arg;
	struct ds_cont_child   *cont;
	int                     rc;

	D_ASSERT(type == VOS_ITER_COUUID);
	rc = ds_cont_child_lookup(arg->psa_plan->pp_pool, entry->ie_couuid, &cont);
	if (rc != 0) {
		DL_ERROR(rc, DF_CONT ": failed to open the container",
			 DP_CONT(arg->psa_plan->pp_pool, entry->ie_couuid));
		return rc;
	}

	/* What is stored, which is what a reintegration pulls from. */
	rc = ds_pool_prep_plan_add(arg->psa_tp, entry->ie_couuid,
				   vos_cont_get_global_stable_epoch(cont->sc_hdl), 0 /* act */);
	ds_cont_child_put(cont);
	return rc;
}

static int
prep_tgt_survey(struct prep_plan *plan, struct prep_tgt_plan *tp, struct ds_pool_child *child)
{
	struct prep_survey_arg  arg    = {.psa_plan = plan, .psa_tp = tp};
	vos_iter_param_t        param  = {0};
	struct vos_iter_anchors anchor = {0};
	int                     rc;

	tp->ptp_nr         = 0;
	tp->ptp_settle_pos = 0;
	param.ip_hdl       = child->spc_hdl;
	rc = vos_iterate(&param, VOS_ITER_COUUID, false, &anchor, prep_survey_cont_cb, NULL, &arg,
			 NULL);
	if (rc == 0)
		ds_pool_prep_plan_sort(tp);
	return rc;
}

/* Read the containers of each target and their stable epochs into the plan. */
int
ds_pool_prep_survey(struct prep_plan *plan)
{
	return prep_step_run(plan, prep_tgt_survey);
}

/*
 * c. Settle the DTXs.
 */

/*
 * Calls of vos_dtx_fence_resolve() on a target in one pass of step c, each of a bounded number
 * of entries. Then the target goes back to the job, which looks whether it was canceled before
 * it comes again: see pool_prep_settle_pass().
 */
#define PREP_RESOLVE_BATCHES 16

/* What the callbacks of pool_prep_settle_pass() work on: the target of this xstream. */
struct prep_settle_arg {
	struct prep_plan     *sa_plan;
	struct prep_tgt_plan *sa_tp;
};

static enum pool_prep_settle_kind
prep_settle_kind(void *arg, uint32_t i)
{
	struct prep_settle_arg *sa = arg;

	switch (sa->sa_tp->ptp_conts[i].pc_act) {
	case PREP_CONT_CREATE:
	case PREP_CONT_GONE:
		return POOL_PREP_SETTLE_NONE;
	case PREP_CONT_KEEP:
		return POOL_PREP_SETTLE_KEEP;
	default:
		return POOL_PREP_SETTLE_DELETE;
	}
}

static int
prep_settle_modifying(void *arg, uint32_t i)
{
	struct prep_settle_arg *sa = arg;
	struct prep_cont       *pc = &sa->sa_tp->ptp_conts[i];
	struct ds_cont_child   *cont;
	/* VOS does not fill it for every error. */
	struct vos_dtx_blocker  blocker = {0};
	int                     rc;

	rc = ds_cont_child_lookup(sa->sa_plan->pp_pool, pc->pc_uuid, &cont);
	if (rc != 0)
		return rc;
	if (vos_dtx_fence_modifying(cont->sc_hdl, &blocker))
		rc = prep_tgt_blocked(sa->sa_tp, pc->pc_uuid, &blocker);
	ds_cont_child_put(cont);
	return rc;
}

static int
prep_settle_resolve(void *arg, uint32_t i)
{
	struct prep_settle_arg *sa = arg;
	struct prep_cont       *pc = &sa->sa_tp->ptp_conts[i];
	struct ds_cont_child   *cont;
	/* VOS does not fill it for every error. */
	struct vos_dtx_blocker  blocker = {0};
	int                     rc;

	rc = ds_cont_child_lookup(sa->sa_plan->pp_pool, pc->pc_uuid, &cont);
	if (rc != 0)
		return rc;
	rc = vos_dtx_fence_resolve(cont->sc_hdl, &blocker);
	ds_cont_child_put(cont);

	if (rc == -DER_AGAIN) {
		ABT_thread_yield();
		return rc;
	}
	if (rc != 0)
		prep_tgt_blocked(sa->sa_tp, pc->pc_uuid, &blocker);
	/*
	 * An entry of a pool map newer than the one of this preparation is ahead of the fence:
	 * the target was UP since. It is not ours to resolve, and waiting does not help: the
	 * attempt is outdated.
	 */
	if (rc == -DER_BUSY && blocker.vdb_ver > sa->sa_plan->pp_map_ver)
		rc = -DER_STALE;
	return rc;
}

static const struct pool_prep_settle_ops prep_settle_ops = {
    .so_kind      = prep_settle_kind,
    .so_modifying = prep_settle_modifying,
    .so_resolve   = prep_settle_resolve,
};

static int
prep_tgt_settle_dtx(struct prep_plan *plan, struct prep_tgt_plan *tp, struct ds_pool_child *child)
{
	struct prep_settle_arg sa = {.sa_plan = plan, .sa_tp = tp};

	uuid_clear(tp->ptp_blocked_cont);
	return pool_prep_settle_pass(&prep_settle_ops, &sa, tp->ptp_nr, &tp->ptp_settle_pos,
				     PREP_RESOLVE_BATCHES);
}

/*
 * One pass over the containers of the plan.
 *
 * \return	0 if they are all settled; PREP_STEP_BLOCKED if a DTX has to be waited for and
 *		PREP_STEP_MORE if there are more DTXs to resolve; -DER_STALE if the
 *		attempt is outdated; -DER_DATA_LOSS for a DTX which is corrupted; or another
 *		error. See ds_pool_prep_log_blocked() for the DTX.
 */
int
ds_pool_prep_settle_dtx(struct prep_plan *plan)
{
	return prep_step_run(plan, prep_tgt_settle_dtx);
}

/*
 * d. What cannot be undone.
 */

struct prep_dir_arg {
	struct prep_tgt_plan *pda_tp;
	uint32_t              pda_found;
	bool                  pda_changed;
};

/** vos_iter_cb_t */
static int
prep_dir_cont_cb(daos_handle_t ih, vos_iter_entry_t *entry, vos_iter_type_t type,
		 vos_iter_param_t *iter_param, void *cb_arg, unsigned int *acts)
{
	struct prep_dir_arg *arg = cb_arg;
	struct prep_cont    *pc  = ds_pool_prep_plan_find(arg->pda_tp, entry->ie_couuid);

	if (pc == NULL || pc->pc_act == PREP_CONT_CREATE || pc->pc_act == PREP_CONT_GONE)
		arg->pda_changed = true;
	else
		arg->pda_found++;
	return 0;
}

/* Whether the target has the containers the plan was made for, no more and no less: 0 or 1. */
static int
prep_tgt_dir_check(struct prep_plan *plan, struct prep_tgt_plan *tp, struct ds_pool_child *child)
{
	struct prep_dir_arg     arg     = {.pda_tp = tp};
	vos_iter_param_t        param   = {0};
	struct vos_iter_anchors anchor  = {0};
	uint32_t                planned = 0;
	uint32_t                i;
	int                     rc;

	for (i = 0; i < tp->ptp_nr; i++) {
		if (tp->ptp_conts[i].pc_act != PREP_CONT_CREATE &&
		    tp->ptp_conts[i].pc_act != PREP_CONT_GONE)
			planned++;
	}

	param.ip_hdl = child->spc_hdl;
	rc = vos_iterate(&param, VOS_ITER_COUUID, false, &anchor, prep_dir_cont_cb, NULL, &arg,
			 NULL);
	if (rc != 0)
		return rc;
	return (arg.pda_changed || arg.pda_found != planned) ? 1 : 0;
}

/* Destroy and create what the plan says, under the lock of the container directory. */
static int
prep_tgt_recover(struct prep_plan *plan, struct prep_tgt_plan *tp, struct ds_pool_child *child)
{
	uint32_t i;
	int      rc = 0;

	for (i = 0; i < tp->ptp_nr && rc == 0; i++) {
		struct prep_cont *pc      = &tp->ptp_conts[i];
		bool              created = false;

		switch (pc->pc_act) {
		case PREP_CONT_DESTROY:
			/* Its DTXs were settled: c took it as a container which is deleted. */
			rc = ds_cont_child_destroy(plan->pp_pool, pc->pc_uuid);
			if (rc == 0)
				pc->pc_act = PREP_CONT_GONE;
			break;
		case PREP_CONT_CREATE:
			rc = ds_cont_child_open_create_new(plan->pp_pool, pc->pc_uuid,
							   true /* locked */, NULL, &created);
			if (rc != 0)
				break;
			/*
			 * Found rather than created: not known to be empty, plan again. What
			 * this pass did so far stays done.
			 */
			if (!created)
				return 1;
			pc->pc_act    = PREP_CONT_KEEP;
			pc->pc_stable = 0;
			break;
		default:
			break;
		}
		if (rc != 0)
			DL_ERROR(rc, DF_CONT ": target %u: failed to recover the container",
				 DP_CONT(plan->pp_pool, pc->pc_uuid), tp->ptp_idx);
	}
	return rc;
}

/*
 * Recover the containers of the targets by the plan: destroy those which are not of the pool
 * anymore, create those which are missing.
 *
 * \return	0; 1 if the plan is to be made again; or a negative error. With 1 either a
 *		target does not have the containers the plan was made for, and nothing was
 *		destroyed or created on any target; or a container to create was found on a
 *		target, after other ones were destroyed or created as planned: the new plan
 *		is made of what is on the targets then.
 */
int
ds_pool_prep_recover(struct ds_pool *pool, struct prep_plan *plan)
{
	int rc;

	/*
	 * No container is created or destroyed on this rank by anybody else meanwhile, see
	 * ds_pool_recov_cont_handler() for the lock. It is not held over the steps before:
	 * they may wait for a long time.
	 */
	ABT_rwlock_wrlock(pool->sp_recov_lock);
	rc = prep_step_run(plan, prep_tgt_dir_check);
	if (rc == 0 && DAOS_FAIL_CHECK(DAOS_POOL_PREP_DIR_CHANGED))
		rc = 1;
	if (rc == 0)
		rc = prep_step_run(plan, prep_tgt_recover);
	ABT_rwlock_unlock(pool->sp_recov_lock);

	return rc;
}

static int
prep_tgt_reset_stable(struct prep_plan *plan, struct prep_tgt_plan *tp, struct ds_pool_child *child)
{
	uint32_t i;
	int      rc = 0;

	for (i = 0; i < tp->ptp_nr && rc == 0; i++) {
		struct prep_cont     *pc = &tp->ptp_conts[i];
		struct ds_cont_child *cont;

		if (pc->pc_act != PREP_CONT_DISCARD || pc->pc_stable == 0)
			continue;

		rc = ds_cont_child_lookup(plan->pp_pool, pc->pc_uuid, &cont);
		if (rc != 0)
			break;
		rc = ds_cont_child_reset_stable_eph(cont);
		ds_cont_child_put(cont);
		if (rc != 0)
			DL_ERROR(rc, DF_CONT ": failed to reset the stable epoch",
				 DP_CONT(plan->pp_pool, pc->pc_uuid));
	}
	return rc;
}

/*
 * Reset and store the stable epoch of every container which is going to be discarded, before
 * the first one is: a discard keeps the object index, and with a stable epoch left a later
 * incremental reintegration would take the container as complete up to it.
 */
int
ds_pool_prep_reset_stable(struct prep_plan *plan)
{
	return prep_step_run(plan, prep_tgt_reset_stable);
}

/*
 * For the discard ULT: the generation of the storage of the target which the steps of the job
 * worked on, see ds_pool_discard_req::dr_gen. 0 if the job did not work on the target.
 */
uint64_t
ds_pool_prep_discard_gen(void *arg, uint32_t tgt_idx)
{
	struct prep_plan     *plan = arg;
	struct prep_tgt_plan *tp   = prep_plan_self(plan);

	if (tp == NULL)
		return 0;
	D_ASSERT(tp->ptp_idx == tgt_idx);
	return tp->ptp_gen;
}

/* The filter of the discard ULT: only what the plan discards, see ds_pool_discard_req. */
bool
ds_pool_prep_discards(void *arg, uint32_t tgt_idx, uuid_t cont)
{
	struct prep_plan     *plan = arg;
	struct prep_tgt_plan *tp   = prep_plan_self(plan);
	struct prep_cont     *pc;

	if (tp == NULL)
		return false;
	D_ASSERT(tp->ptp_idx == tgt_idx);
	pc = ds_pool_prep_plan_find(tp, cont);
	if (pc == NULL || pc->pc_act != PREP_CONT_DISCARD)
		return false;

	/* The discard ULT goes on to discard it: what the job records as cleaned. */
	pc->pc_discarded = true;
	return true;
}

static int
prep_tgt_check_discarded(struct prep_plan *plan, struct prep_tgt_plan *tp,
			 struct ds_pool_child *child)
{
	struct vos_dtx_blocker blocker;
	uint32_t               i;
	int                    rc = 0;

	uuid_clear(tp->ptp_blocked_cont);
	for (i = 0; i < tp->ptp_nr && rc == 0; i++) {
		struct prep_cont     *pc = &tp->ptp_conts[i];
		struct ds_cont_child *cont;

		if (pc->pc_act != PREP_CONT_DISCARD)
			continue;

		/* The discard ULT did not come by a container it was to discard. */
		if (!pc->pc_discarded) {
			rc = -DER_NONEXIST;
			DL_ERROR(rc, DF_CONT ": target %u: not discarded",
				 DP_CONT(plan->pp_pool, pc->pc_uuid), tp->ptp_idx);
			break;
		}

		rc = ds_cont_child_lookup(plan->pp_pool, pc->pc_uuid, &cont);
		if (rc != 0)
			break;
		if (vos_dtx_fence_busy(cont->sc_hdl, &blocker)) {
			prep_tgt_blocked(tp, pc->pc_uuid, &blocker);
			rc = -DER_BUSY;
		}
		ds_cont_child_put(cont);
	}
	return rc;
}

/*
 * After the discard, before its result is published: every container of the plan was
 * discarded, and no DTX of before the fence is in any of them. One which is means that the
 * discard did not see all of the container: the discard fails.
 */
int
ds_pool_prep_check_discarded(struct prep_plan *plan)
{
	return prep_step_run(plan, prep_tgt_check_discarded);
}
