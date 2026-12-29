/**
 * Copyright 2016-2024 Intel Corporation.
 * Copyright 2025-2026 Hewlett Packard Enterprise Development LP
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
/**
 * rebuild: rebuild service
 *
 * Rebuild service module api.
 */
#define D_LOGFAC	DD_FAC(rebuild)

#include <daos/rpc.h>
#include <daos/pool.h>
#include <daos_srv/daos_engine.h>
#include <daos_srv/daos_mgmt_srv.h>
#include <daos_srv/object.h>
#include <daos_srv/pool.h>
#include <daos_srv/container.h>
#include <daos_srv/iv.h>
#include <daos_srv/rebuild.h>
#include <daos_srv/security.h>
#include <daos_mgmt.h>
#include "rpc.h"
#include "rebuild_internal.h"
#include "rebuild_queue.h"

#define RBLD_CHECK_INTV	 2000	/* milliseconds interval to check*/
/* the same while the tracker of a strict execution applies for it, and how long it does */
#define RBLD_APPLY_INTV    200
#define RBLD_APPLY_TIMEOUT 600    /* seconds */
#define RBLD_LOG_INTV     300    /* seconds interval to print logs */
#define RBLD_LOG_INTV_CNT (RBLD_LOG_INTV * 1000 / RBLD_CHECK_INTV)
struct rebuild_global	rebuild_gst;
unsigned int            rebuild_wait_ec_pause = 0;

struct pool_map *
rebuild_pool_map_get(struct ds_pool *pool)
{
	struct pool_map *map = NULL;

	D_ASSERT(pool);
	D_ASSERT(pool->sp_map != NULL);
	ABT_rwlock_rdlock(pool->sp_lock);
	map = pool->sp_map;
	pool_map_addref(map);
	ABT_rwlock_unlock(pool->sp_lock);
	return map;
}

void
rebuild_pool_map_put(struct pool_map *map)
{
	pool_map_decref(map);
}

/**
 * Check whether the RPT is stale (new rebuild started).
 * Only used in rebuild_tgt_status_check_ult(), the ULT only can exit when rebuild abort
 * or globally done. When rebuild done, the leader notifies each target server by IV LAZY SYNC
 * (see rebuild_leader_status_notify), so possibly the rebuild globally done but the async IV
 * notification lost due to some network issue and lead to dangling rebuild_tgt_status_check_ult().
 */
bool
rpt_stale(struct rebuild_tgt_pool_tracker *rpt)
{
	struct rebuild_tls      *tls = rebuild_tls_get();
	struct rebuild_pool_tls *pool_tls;
	bool                     found = false;

	D_ASSERT(tls != NULL);
	/* Only 1 thread will access the list, no need lock */
	d_list_for_each_entry(pool_tls, &tls->rebuild_pool_list, rebuild_pool_list) {
		if (uuid_compare(pool_tls->rebuild_pool_uuid, rpt->rt_pool_uuid) != 0)
			continue;

		if (rpt->rt_rebuild_ver == pool_tls->rebuild_pool_ver &&
		    rpt->rt_rebuild_gen == pool_tls->rebuild_pool_gen)
			found = true;

		if ((rpt->rt_rebuild_ver < pool_tls->rebuild_pool_ver) ||
		    (rpt->rt_rebuild_ver == pool_tls->rebuild_pool_ver &&
		     rpt->rt_rebuild_gen < pool_tls->rebuild_pool_gen)) {
			D_ERROR(DF_RB ": found new rebuild ver %d, gen %d\n", DP_RB_RPT(rpt),
				pool_tls->rebuild_pool_ver, pool_tls->rebuild_pool_gen);
			return true;
		}
	}

	if (!found)
		D_ERROR(DF_RB ": rebuild_tls not found\n", DP_RB_RPT(rpt));
	return !found;
}

enum {
	RPT_ABORT_NONE = 0,
	RPT_ABORT_ORPHANED_RECLAIM,
	RPT_ABORT_GENERAL_STALE,
};

static int
rpt_should_abort(struct rebuild_tgt_pool_tracker *rpt, struct ds_iv_ns *ns, struct rebuild_iv *iv)
{
	/* Abort orphaned rpt whose leader is gone. After PS leader switch,
	 * reclaim tasks are not regenerated (UPIN not in DOWN/UP/DRAIN),
	 * so this rpt has no matching rgt on the new leader and IV updates
	 * are silently dropped.
	 */
	if (rpt->rt_leader_term < ns->iv_master_term && rpt->rt_scan_done &&
	    (rpt->rt_rebuild_op == RB_OP_FAIL_RECLAIM || rpt->rt_rebuild_op == RB_OP_RECLAIM)) {
		D_ERROR(DF_UUID " ver %d gen %u op %s: stale term " DF_U64 " < " DF_U64
				", abort orphaned rpt\n",
			DP_UUID(rpt->rt_pool_uuid), rpt->rt_rebuild_ver, rpt->rt_rebuild_gen,
			RB_OP_STR(rpt->rt_rebuild_op), rpt->rt_leader_term, ns->iv_master_term);

		return RPT_ABORT_ORPHANED_RECLAIM;
	}

	if (iv->riv_pull_done && rpt_stale(rpt)) {
		D_ERROR(DF_RB " is stale, exit the ULT.\n", DP_RB_RPT(rpt));
		return RPT_ABORT_GENERAL_STALE;
	}

	return RPT_ABORT_NONE;
}

struct rebuild_pool_tls *
rebuild_pool_tls_lookup(uuid_t pool_uuid, unsigned int ver, uint32_t gen)
{
	struct rebuild_tls *tls = rebuild_tls_get();
	struct rebuild_pool_tls *pool_tls;
	struct rebuild_pool_tls *found = NULL;

	D_ASSERT(tls != NULL);
	/* Only 1 thread will access the list, no need lock */
	d_list_for_each_entry(pool_tls, &tls->rebuild_pool_list,
			      rebuild_pool_list) {
		if (uuid_compare(pool_tls->rebuild_pool_uuid, pool_uuid) == 0 &&
		    (ver == (unsigned int)(-1) || ver == pool_tls->rebuild_pool_ver) &&
		    (gen == (uint32_t)(-1) || gen == pool_tls->rebuild_pool_gen)) {
			found = pool_tls;
			break;
		}
	}

	return found;
}

static struct rebuild_pool_tls *
rebuild_pool_tls_create(struct rebuild_tgt_pool_tracker *rpt)
{
	struct rebuild_pool_tls *rebuild_pool_tls;
	struct rebuild_tls *tls = rebuild_tls_get();

	rebuild_pool_tls =
	    rebuild_pool_tls_lookup(rpt->rt_pool_uuid, rpt->rt_rebuild_ver, rpt->rt_rebuild_gen);
	D_ASSERT(rebuild_pool_tls == NULL);

	D_ALLOC_PTR(rebuild_pool_tls);
	if (rebuild_pool_tls == NULL)
		return NULL;

	rebuild_pool_tls->rebuild_pool_ver = rpt->rt_rebuild_ver;
	rebuild_pool_tls->rebuild_pool_gen = rpt->rt_rebuild_gen;
	uuid_copy(rebuild_pool_tls->rebuild_pool_uuid, rpt->rt_pool_uuid);
	rebuild_pool_tls->rebuild_pool_scanning = 1;
	rebuild_pool_tls->rebuild_pool_scan_done = 0;
	rebuild_pool_tls->rebuild_pool_obj_count = 0;
	rebuild_pool_tls->rebuild_pool_obj_send_pending  = 0;
	rebuild_pool_tls->rebuild_pool_reclaim_obj_count = 0;
	rebuild_pool_tls->rebuild_tree_hdl = DAOS_HDL_INVAL;
	/* Only 1 thread will access the list, no need lock */
	d_list_add(&rebuild_pool_tls->rebuild_pool_list,
		   &tls->rebuild_pool_list);

	D_DEBUG(DB_REBUILD, DF_RB " TLS create\n", DP_RB_RPT(rpt));
	return rebuild_pool_tls;
}

static void
rebuild_pool_tls_destroy(struct rebuild_pool_tls *tls)
{
	/* log format derived from DF_RB format definition (don't have leader rank, opcode here) */
	D_DEBUG(DB_REBUILD, DF_UUID "/%u/%u/op=? TLS destroy\n", DP_UUID(tls->rebuild_pool_uuid),
		tls->rebuild_pool_ver, tls->rebuild_pool_gen);
	if (daos_handle_is_valid(tls->rebuild_tree_hdl))
		rebuild_obj_tree_destroy(tls->rebuild_tree_hdl);
	d_list_del(&tls->rebuild_pool_list);
	D_FREE(tls);
}

static void *
rebuild_tls_init(int tags, int xs_id, int tgt_id)
{
	struct rebuild_tls *tls;

	D_ALLOC_PTR(tls);
	if (tls == NULL)
		return NULL;

	D_INIT_LIST_HEAD(&tls->rebuild_pool_list);
	return tls;
}

static bool
is_rebuild_global_pull_done(struct rebuild_global_pool_tracker *rgt)
{
	int i;

	D_ASSERT(rgt->rgt_servers_number > 0);
	D_ASSERT(rgt->rgt_servers != NULL);

	for (i = 0; i < rgt->rgt_servers_number; i++)
		if (!rgt->rgt_servers[i].pull_done)
			return false;
	return true;
}

static bool
is_rebuild_global_scan_done(struct rebuild_global_pool_tracker *rgt)
{
	int i;

	D_ASSERT(rgt->rgt_servers_number > 0);
	D_ASSERT(rgt->rgt_servers != NULL);

	for (i = 0; i < rgt->rgt_servers_number; i++)
		if (!rgt->rgt_servers[i].scan_done)
			return false;
	return true;
}

static bool
is_rebuild_global_done(struct rebuild_global_pool_tracker *rgt)
{
	return is_rebuild_global_scan_done(rgt) &&
	       is_rebuild_global_pull_done(rgt);

}

/* determine if "most" engines are done with their current rebuild phase (scan or pull) */
static bool
is_rebuild_phase_mostly_done(int engines_done_ct, int engines_total_ct)
{
	const int MIN_WAIT_CT = 2;
	const int MAX_WAIT_CT = 20;
	int       wait_ct_threshold;
	int       engines_waiting_ct = engines_total_ct - engines_done_ct;

	/* When is the global operation "mostly done" (e.g., waiting for 20 or fewer engines)? */
	wait_ct_threshold = .05 * engines_total_ct;
	wait_ct_threshold = max(MIN_WAIT_CT, wait_ct_threshold);
	wait_ct_threshold = min(MAX_WAIT_CT, wait_ct_threshold);

	return (engines_waiting_ct <= wait_ct_threshold);
}

#define SCAN_DONE	0x1
#define PULL_DONE	0x2

static void
servers_sop_swap(void *array, int a, int b)
{
	struct rebuild_server_status **servers = (struct rebuild_server_status **)array;
	struct rebuild_server_status  *tmp;

	tmp        = servers[a];
	servers[a] = servers[b];
	servers[b] = tmp;
}

static int
servers_sop_cmp(void *array, int a, int b)
{
	struct rebuild_server_status **servers = (struct rebuild_server_status **)array;

	if (servers[a]->rank > servers[b]->rank)
		return 1;
	if (servers[a]->rank < servers[b]->rank)
		return -1;
	return 0;
}

static int
servers_sop_cmp_key(void *array, int i, uint64_t key)
{
	struct rebuild_server_status **servers = (struct rebuild_server_status **)array;
	d_rank_t                       rank    = (d_rank_t)key;

	if (servers[i]->rank > rank)
		return 1;
	if (servers[i]->rank < rank)
		return -1;
	return 0;
}

static daos_sort_ops_t servers_sort_ops = {
    .so_swap    = servers_sop_swap,
    .so_cmp     = servers_sop_cmp,
    .so_cmp_key = servers_sop_cmp_key,
};

static struct rebuild_server_status *
rebuild_server_get_status(struct rebuild_global_pool_tracker *rgt, d_rank_t rank)
{
	int idx;

	idx = daos_array_find(rgt->rgt_servers_sorted, rgt->rgt_servers_number, rank,
			      &servers_sort_ops);
	if (idx < 0)
		return NULL;
	return rgt->rgt_servers_sorted[idx];
}

static void
rebuild_leader_set_status(struct rebuild_global_pool_tracker *rgt,
			  d_rank_t rank, uint32_t resync_ver, unsigned flags)
{
	struct rebuild_server_status *status = NULL;

	D_ASSERT(rgt->rgt_servers_number > 0);
	D_ASSERT(rgt->rgt_servers != NULL);
	status = rebuild_server_get_status(rgt, rank);
	if (status == NULL) {
		D_INFO("rank %u is not included in this rebuild.\n", rank);
		return;
	}

	if (status->dtx_resync_version != resync_ver)
		D_DEBUG(DB_REBUILD, DF_RB " rank %d, update dtx_resync_version from %d to %d",
			DP_RB_RGT(rgt), rank, status->dtx_resync_version, resync_ver);
	status->dtx_resync_version = resync_ver;
	if ((flags & SCAN_DONE) && !status->scan_done) {
		D_DEBUG(DB_REBUILD, DF_RB " rank %d is scan_done", DP_RB_RGT(rgt), rank);
		status->scan_done = 1;
	}
	if ((flags & PULL_DONE) && !status->pull_done) {
		D_DEBUG(DB_REBUILD, DF_RB " rank %d is pull_done", DP_RB_RGT(rgt), rank);
		status->pull_done = 1;
	}
}

static void
rebuild_leader_set_update_time(struct rebuild_global_pool_tracker *rgt, d_rank_t rank)
{
	struct rebuild_server_status *status;

	status = rebuild_server_get_status(rgt, rank);
	if (status != NULL) {
		status->last_update = ABT_get_wtime();
		return;
	}
	D_INFO("rank %u is not included in this rebuild.\n", rank);
}

#define RB_DTX_RESYNC_VER_SKIP ((uint32_t)-1)
static uint32_t
rebuild_get_global_dtx_resync_ver(struct rebuild_global_pool_tracker *rgt)
{
	uint32_t	min = -1;
	int		i;

	D_ASSERT(rgt->rgt_servers_number > 0);
	D_ASSERT(rgt->rgt_servers != NULL);
	for (i = 0; i < rgt->rgt_servers_number; i++) {
		if (rgt->rgt_servers[i].dtx_resync_version == RB_DTX_RESYNC_VER_SKIP)
			continue;

		if (min > rgt->rgt_servers[i].dtx_resync_version)
			min = rgt->rgt_servers[i].dtx_resync_version;
	}

	return min;
}

static void
rpt_insert(struct rebuild_tgt_pool_tracker *rpt)
{
	D_ASSERT(dss_get_module_info()->dmi_xs_id == 0);

	rpt_get(rpt);
	ABT_rwlock_wrlock(rebuild_gst.rg_ttl_rwlock);
	d_list_add(&rpt->rt_list, &rebuild_gst.rg_tgt_tracker_list);
	ABT_rwlock_unlock(rebuild_gst.rg_ttl_rwlock);
}

void
rpt_delete(struct rebuild_tgt_pool_tracker *rpt)
{
	D_ASSERT(dss_get_module_info()->dmi_xs_id == 0);
	D_ASSERT(!d_list_empty(&rpt->rt_list));

	ABT_rwlock_wrlock(rebuild_gst.rg_ttl_rwlock);
	d_list_del_init(&rpt->rt_list);
	ABT_rwlock_unlock(rebuild_gst.rg_ttl_rwlock);

	rpt_put(rpt);
}

struct rebuild_tgt_pool_tracker *
rpt_lookup(uuid_t pool_uuid, uint32_t opc, unsigned int ver, unsigned int gen)
{
	struct rebuild_tgt_pool_tracker	*rpt;
	struct rebuild_tgt_pool_tracker	*found = NULL;
	bool				 locked = false;

	/* System XS or VOS target XS (obj_inflight_io_check() -> ds_rebuild_running_query())
	 * possibly access the list, need to hold rdlock only for VOS XS.
	 */
	if (dss_get_module_info()->dmi_xs_id != 0) {
		ABT_rwlock_rdlock(rebuild_gst.rg_ttl_rwlock);
		locked = true;
	}
	d_list_for_each_entry(rpt, &rebuild_gst.rg_tgt_tracker_list, rt_list) {
		if (uuid_compare(rpt->rt_pool_uuid, pool_uuid) == 0 && rpt->rt_finishing == 0 &&
		    (ver == (unsigned int)(-1) || rpt->rt_rebuild_ver == ver) &&
		    (gen == (unsigned int)(-1) || rpt->rt_rebuild_gen == gen) &&
		    (opc == (unsigned int)(-1) || rpt->rt_rebuild_op == opc)) {
			rpt_get(rpt);
			found = rpt;
			break;
		}
	}
	if (locked)
		ABT_rwlock_unlock(rebuild_gst.rg_ttl_rwlock);

	return found;
}

static void
update_and_warn_for_slow_engines(struct rebuild_global_pool_tracker *rgt)
{
	int    i;
	int    scan_ct = 0;
	int    pull_ct = 0;
	int    done_ct;
	int    wait_ct;
	bool   scan_gl = false;
	bool   pull_gl = false;
	bool   do_warn = false;
	double now     = ABT_get_wtime();
	double tw      = now - rgt->rgt_last_warn_ts; /* time since last warning logged */
	bool   warned  = false;

	/* Throttle warnings to not more often than once per 2 minutes */
	do_warn = (tw >= 120);

	/* Count scan/pull progress and warn for any ranks that haven't provided updates recently */
	for (i = 0; i < rgt->rgt_servers_number; i++) {
		double   tu = now - rgt->rgt_servers[i].last_update;
		d_rank_t r  = rgt->rgt_servers[i].rank;

		if (rgt->rgt_servers[i].scan_done) {
			scan_ct++;
			if (rgt->rgt_servers[i].pull_done) {
				pull_ct++;
				continue;
			}
		}

		if (!do_warn)
			continue;

		if (tu > 30) {
			D_WARN(DF_RB ": no updates from rank %u in %8.3f seconds. "
				     "scan_done=%d pull_done=%d\n",
			       DP_RB_RGT(rgt), r, tu, rgt->rgt_servers[i].scan_done,
			       rgt->rgt_servers[i].pull_done);
			warned = true;
		}
	}

	scan_gl = (scan_ct == rgt->rgt_servers_number);
	pull_gl = (pull_ct == rgt->rgt_servers_number);
	if (scan_gl && pull_gl)
		return;

	/* Determine if scan/pull progress is almost done; mark the time and warn on possible stall.
	 */
	done_ct = scan_gl ? pull_ct : scan_ct;
	wait_ct = rgt->rgt_servers_number - done_ct;
#if 0
	D_DEBUG(DB_TRACE, DF_RB ": s_done=%s, s_ct=%d, p_done=%s, p_ct=%d, servers=%d, d_ct=%d, "
			" almost=%s\n", DP_RB_RGT(rgt), scan_gl ? "yes" : "no", scan_ct, pull_gl ? "yes" : "no",
			pull_ct, rgt->rgt_servers_number, done_ct,
			is_rebuild_phase_mostly_done(done_ct, rgt->rgt_servers_number) ? "yes" : "no");
#endif
	if (is_rebuild_phase_mostly_done(done_ct, rgt->rgt_servers_number)) {
		if (!scan_gl && rgt->rgt_scan_warn_deadline_ts == 0.0) {
			rgt->rgt_scan_warn_deadline_ts = now + 120.0;
			D_DEBUG(DB_REBUILD, DF_RB ": scan almost done, %d/%d engines\n",
				DP_RB_RGT(rgt), done_ct, rgt->rgt_servers_number);
		} else if (!pull_gl && rgt->rgt_pull_warn_deadline_ts == 0.0) {
			rgt->rgt_pull_warn_deadline_ts = now + 120.0;
			D_DEBUG(DB_REBUILD, DF_RB ": pull almost done, %d/%d engines\n",
				DP_RB_RGT(rgt), done_ct, rgt->rgt_servers_number);
		}

		if (!do_warn)
			return;

		if (!scan_gl && now > rgt->rgt_scan_warn_deadline_ts) {
			D_WARN(DF_RB ": scan hung? waiting for %d/%d engines:\n", DP_RB_RGT(rgt),
			       wait_ct, rgt->rgt_servers_number);
			for (i = 0; i < rgt->rgt_servers_number; i++)
				if (!rgt->rgt_servers[i].scan_done)
					D_WARN(DF_RB ": rank %u not finished scanning!\n",
					       DP_RB_RGT(rgt), rgt->rgt_servers[i].rank);
			warned = true;
		} else if (!pull_gl && now > rgt->rgt_pull_warn_deadline_ts) {
			D_WARN(DF_RB ": pull hung? waiting for %d/%d engines:\n", DP_RB_RGT(rgt),
			       wait_ct, rgt->rgt_servers_number);
			for (i = 0; i < rgt->rgt_servers_number; i++)
				if (!rgt->rgt_servers[i].pull_done)
					D_WARN(DF_RB ": rank %u not finished pulling!\n",
					       DP_RB_RGT(rgt), rgt->rgt_servers[i].rank);
			warned = true;
		}

		if (warned)
			rgt->rgt_last_warn_ts = now;
	}
}

int
rebuild_global_status_update(struct rebuild_global_pool_tracker *rgt,
			     struct rebuild_iv *iv)
{
	struct rebuild_server_status *srv = rebuild_server_get_status(rgt, iv->riv_rank);

	rebuild_leader_set_update_time(rgt, iv->riv_rank);
	/* Kept from every report: a later one which says nothing does not clear it. */
	if (srv != NULL && (iv->riv_complete & RIV_CPL_VALID)) {
		srv->incomplete |= (uint32_t)iv->riv_complete & DS_RB_INC_ALL;
		if (iv->riv_pull_done)
			srv->cpl_final = 1;
	}

	D_DEBUG(DB_REBUILD, DF_RB ": iv rank %d scan_done %d pull_done %d resync dtx %u\n",
		DP_RB_RGT(rgt), iv->riv_rank, iv->riv_scan_done, iv->riv_pull_done,
		iv->riv_dtx_resyc_version);

	if (!iv->riv_scan_done) {
		rebuild_leader_set_status(rgt, iv->riv_rank, iv->riv_dtx_resyc_version, 0);
		return 0;
	}

	if (!is_rebuild_global_scan_done(rgt)) {
		rebuild_leader_set_status(rgt, iv->riv_rank, iv->riv_dtx_resyc_version,
					  SCAN_DONE);
		D_DEBUG(DB_REBUILD, DF_RB ": rank %d scan done\n", DP_RB_RGT(rgt), iv->riv_rank);
		/* If global scan is not done, then you can not trust
		 * pull status. But if the rebuild on that target is
		 * failed(riv_status != 0), then the target will report
		 * both scan and pull status to the leader, i.e. they
		 * both can be trusted.
		 */
		if (iv->riv_status == 0) {
			/* test only: update_and_warn_for_slow_engines(rgt); */
			return 0;
		}
	}

	/* Only trust pull done if scan errored or is done globally */
	if (iv->riv_pull_done) {
		rebuild_leader_set_status(rgt, iv->riv_rank, iv->riv_dtx_resyc_version, PULL_DONE);
		D_DEBUG(DB_REBUILD, DF_RB ": rank %d pull done\n", DP_RB_RGT(rgt), iv->riv_rank);
		if (iv->riv_status != 0)
			DL_WARN(iv->riv_status, DF_RB ": rank %u update with failure",
				DP_RB_RGT(rgt), iv->riv_rank);
	}

	/* test only: update_and_warn_for_slow_engines(rgt); */

	return 0;
}

/* What an application of a rank is answered now, see rebuild_admit(). */
static enum rebuild_gate
rebuild_gate(struct rebuild_global_pool_tracker *rgt)
{
	if (rgt->rgt_abort || rgt->rgt_leader_cancel || rgt->rgt_reverting ||
	    rgt->rgt_status.rs_errno != 0 || rgt->rgt_finish != RB_FINISH_NONE ||
	    rebuild_gst.rg_abort)
		return REBUILD_GATE_CLOSED;
	return rgt->rgt_open ? REBUILD_GATE_OPEN : REBUILD_GATE_PENDING;
}

/**
 * Decide on a report or an application which a rank sent for the execution of \a rgt, found
 * by pool, version and generation; the term was compared. Called on the system xstream by
 * the IV update, it does not yield: what it reads, decides and records is one step.
 *
 * \return	0 the report is to be counted; 1 it is answered with success and not counted
 *		(an application which is granted); -DER_AGAIN or -DER_STALE as the answer.
 */
int
rebuild_leader_admit(struct rebuild_global_pool_tracker *rgt, struct rebuild_iv *iv)
{
	struct rebuild_server_status *srv;
	struct rebuild_admit_in       in = {0};

	/* The report of an execution which is not strict, as it always was: nothing to look up. */
	if (!rgt->rgt_strict && !(iv->riv_complete & (RIV_STRICT | RIV_APPLY)))
		return 0;

	srv              = rebuild_server_get_status(rgt, iv->riv_rank);
	in.ai_rgt_strict = rgt->rgt_strict;
	in.ai_msg_strict = (iv->riv_complete & RIV_STRICT) != 0;
	in.ai_apply      = (iv->riv_complete & RIV_APPLY) != 0;
	in.ai_stop_only  = rgt->rgt_stop_only;
	in.ai_has_entry  = srv != NULL;
	in.ai_gate       = rebuild_gate(rgt);
	in.ai_rgt_op     = rgt->rgt_opc;
	in.ai_msg_op     = (uint32_t)iv->riv_op;
	in.ai_instance   = iv->riv_instance;
	in.ai_status     = iv->riv_status;
	if (srv != NULL) {
		in.ai_scan_sent  = srv->scan_sent;
		in.ai_rank_final = srv->pull_done;
		in.ai_granted    = srv->granted;
	}
	/* Only what a first application of a strict execution is decided by. */
	if (in.ai_rgt_strict && in.ai_msg_strict && in.ai_apply && srv != NULL && srv->granted == 0)
		in.ai_global_scan_done = is_rebuild_global_scan_done(rgt);

	switch (rebuild_admit(&in)) {
	case REBUILD_ADMIT_PASS:
	case REBUILD_ADMIT_REPORT:
		return 0;
	case REBUILD_ADMIT_GRANT:
		if (srv->granted == 0)
			D_INFO(DF_RB ": rank %u is granted, instance " DF_X64 "\n", DP_RB_RGT(rgt),
			       iv->riv_rank, iv->riv_instance);
		srv->granted = iv->riv_instance;
		return 1;
	case REBUILD_ADMIT_AGAIN:
		return -DER_AGAIN;
	case REBUILD_ADMIT_FAIL:
		/* The gate is not closed here: nothing was decided on this execution yet. */
		rgt->rgt_status.rs_errno     = iv->riv_status != 0 ? iv->riv_status : -DER_STALE;
		rgt->rgt_status.rs_fail_rank = iv->riv_rank;
		rgt->rgt_abort               = 1;
		DL_ERROR(rgt->rgt_status.rs_errno,
			 DF_RB ": rank %u, instance " DF_X64 " (granted " DF_X64 "): the execution "
			       "fails",
			 DP_RB_RGT(rgt), iv->riv_rank, iv->riv_instance, in.ai_granted);
		return -DER_STALE;
	case REBUILD_ADMIT_STALE:
	default:
		D_INFO(DF_RB ": rank %u %s refused: strict %d/%d op %u/%u instance " DF_X64
			     " granted " DF_X64 " entry %d sent %d final %d gate %d\n",
		       DP_RB_RGT(rgt), iv->riv_rank, in.ai_apply ? "application" : "report",
		       in.ai_rgt_strict, in.ai_msg_strict, in.ai_rgt_op, in.ai_msg_op,
		       in.ai_instance, in.ai_granted, in.ai_has_entry, in.ai_scan_sent,
		       in.ai_rank_final, in.ai_gate);
		return -DER_STALE;
	}
}

static struct daos_rebuild_status *
rebuild_status_completed_lookup(const uuid_t pool_uuid)
{
	struct rebuild_status_completed	*rsc;
	struct daos_rebuild_status	*rs = NULL;

	d_list_for_each_entry(rsc, &rebuild_gst.rg_completed_list, rsc_list) {
		if (uuid_compare(rsc->rsc_pool_uuid, pool_uuid) == 0) {
			rs = &rsc->rsc_status;
			break;
		}
	}

	return rs;
}

static int
rebuild_status_completed_update(const uuid_t pool_uuid,
				struct daos_rebuild_status *rs)
{
	struct rebuild_status_completed	*rsc;
	struct daos_rebuild_status	*rs_inlist;

	rs_inlist = rebuild_status_completed_lookup(pool_uuid);
	if (rs_inlist != NULL) {
		/* ignore the older version as IV update/refresh in async */
		if (rs->rs_version >= rs_inlist->rs_version)
			memcpy(rs_inlist, rs, sizeof(*rs));
		return 0;
	}

	D_ALLOC_PTR(rsc);
	if (rsc == NULL)
		return -DER_NOMEM;

	uuid_copy(rsc->rsc_pool_uuid, pool_uuid);
	memcpy(&rsc->rsc_status, rs, sizeof(*rs));
	d_list_add(&rsc->rsc_list, &rebuild_gst.rg_completed_list);
	return 0;
}

/*
 * The cleanup of the rebuild of pool map version \a parent_ver is not going to run: if the
 * status of the pool is still the one of that rebuild, done without an error and waiting
 * for its cleanup, it is completed. A status of another rebuild is left alone.
 */
static void
rebuild_status_cleanup_gone(const uuid_t pool_uuid, uint32_t parent_ver)
{
	struct daos_rebuild_status *rs = rebuild_status_completed_lookup(pool_uuid);

	if (rs != NULL && rebuild_status_waits_cleanup(rs, parent_ver))
		rs->rs_state = DRS_COMPLETED;
}

/* for interactive rebuild, partially update  completed status (errno/state) */
static int
rebuild_status_completed_update_partial(const uuid_t pool_uuid, int32_t rs_state, int32_t rs_errno)
{
	struct daos_rebuild_status *rs_inlist;

	rs_inlist = rebuild_status_completed_lookup(pool_uuid);
	if (rs_inlist != NULL) {
		/* possible enhancement: only overwrite rs_inlist->rs_errno if rs_errno != 0
		 * e.g., if marking a failed rebuild as done after Fail_reclaim, keep original
		 * rs_errno.
		 */
		rs_inlist->rs_errno = rs_errno;
		rs_inlist->rs_state = rs_state;
		return 0;
	}

	DL_ERROR(-DER_NONEXIST, DF_UUID ": could not find/update status", DP_UUID(pool_uuid));
	return -DER_NONEXIST;
}

static void
rebuild_status_completed_remove(const uuid_t pool_uuid)
{
	struct rebuild_status_completed	*rsc;
	struct rebuild_status_completed	*next;

	d_list_for_each_entry_safe(rsc, next, &rebuild_gst.rg_completed_list,
				   rsc_list) {
		if (pool_uuid == NULL ||
		    uuid_compare(rsc->rsc_pool_uuid, pool_uuid) == 0) {
			d_list_del(&rsc->rsc_list);
			D_FREE(rsc);
		}
	}
}

static void
rebuild_tls_fini(int tags, void *data)
{
	struct rebuild_tls *tls = data;
	struct rebuild_pool_tls *pool_tls;
	struct rebuild_pool_tls *tmp;

	d_list_for_each_entry_safe(pool_tls, tmp, &tls->rebuild_pool_list,
				   rebuild_pool_list)
		rebuild_pool_tls_destroy(pool_tls);

	D_FREE(tls);
}

struct rebuild_tgt_query_arg {
	struct rebuild_tgt_pool_tracker *rpt;
	struct rebuild_tgt_query_info *status;
};

static int
dss_rebuild_check_one(void *data)
{
	struct rebuild_tgt_query_arg	*arg = data;
	struct rebuild_pool_tls		*pool_tls;
	struct rebuild_tgt_query_info	*status = arg->status;
	struct rebuild_tgt_pool_tracker *rpt    = arg->rpt;

	if (rpt->rt_tgts[dss_get_module_info()->dmi_tgt_id]) {
		ABT_mutex_lock(status->lock);
		status->tgt_nr++;
		ABT_mutex_unlock(status->lock);
	}
	if (!is_rebuild_scanning_tgt(rpt))
		return 0;

	pool_tls = rebuild_pool_tls_lookup(rpt->rt_pool_uuid, rpt->rt_rebuild_ver,
					   rpt->rt_rebuild_gen);
	if (pool_tls == NULL)
		return 0;

	D_DEBUG(DB_REBUILD, DF_RB " scanning %d status: " DF_RC "\n", DP_RB_RPT(rpt),
		pool_tls->rebuild_pool_scanning, DP_RC(pool_tls->rebuild_pool_status));

	ABT_mutex_lock(status->lock);
	if (pool_tls->rebuild_pool_scanning)
		status->scanning = 1;
	if (pool_tls->rebuild_pool_status != 0 && status->status == 0)
		status->status = pool_tls->rebuild_pool_status;

	if (rpt->rt_rebuild_op == RB_OP_RECLAIM || rpt->rt_rebuild_op == RB_OP_FAIL_RECLAIM) {
		status->obj_count += pool_tls->rebuild_pool_reclaim_obj_count;
		/* use rec_count to simulate progress when no object need to be reclaim */
		status->rec_count += pool_tls->rebuild_pool_obj_count;
	}

	status->tobe_obj_count += pool_tls->rebuild_pool_obj_count;
	ABT_mutex_unlock(status->lock);

	return 0;
}

static int
rebuild_tgt_query(struct rebuild_tgt_pool_tracker *rpt,
		  struct rebuild_tgt_query_info *status)
{
	struct ds_migrate_status	dms = { 0 };
	struct rebuild_pool_tls		*tls;
	struct rebuild_tgt_query_arg	arg;
	bool                             global_scan_done;
	bool                             enqueuing;
	int				rc;

	/* Get rt_global_scan_done before querying dms.dm_migrating status */
	global_scan_done = rpt->rt_global_scan_done;

	/*
	 * Once every rank is done with its scan nothing is sent anymore: a request which
	 * arrives from now on is not let in. What was let in before queues what it brought
	 * before the migration is asked below, or is still counted after it; without yielding
	 * between closing and counting, on the xstream on which requests are let in.
	 */
	if (global_scan_done && rpt->rt_strict)
		rpt->rt_admit_closed = true;
	enqueuing = atomic_load(&rpt->rt_enqueuing) > 0;

	arg.rpt = rpt;
	arg.status = status;
	if (rpt->rt_rebuild_op != RB_OP_RECLAIM && rpt->rt_rebuild_op != RB_OP_FAIL_RECLAIM) {
		rc = ds_migrate_query_status(rpt->rt_pool_uuid, rpt->rt_rebuild_ver,
					     rpt->rt_rebuild_gen, rpt->rt_rebuild_op,
					     rpt->rt_global_scan_done, &dms);
		if (rc)
			D_GOTO(out, rc);
	}

	tls = rebuild_pool_tls_lookup(rpt->rt_pool_uuid, rpt->rt_rebuild_ver,
				      rpt->rt_rebuild_gen);
	if (tls != NULL && tls->rebuild_pool_status)
		status->status = tls->rebuild_pool_status;

	/* let's check scanning status on every thread*/
	ABT_mutex_lock(rpt->rt_lock);
	rc = ds_pool_thread_collective(rpt->rt_pool_uuid, PO_COMP_ST_NEW | PO_COMP_ST_DOWN |
				       PO_COMP_ST_DOWNOUT, dss_rebuild_check_one, &arg, 0);
	if (rc) {
		ABT_mutex_unlock(rpt->rt_lock);
		D_GOTO(out, rc);
	}

	/*
	 * After the scans were asked: only a scan hands an object to another target of the
	 * rank, so none is handed over anymore once no scan runs and none is pending.
	 */
	if (atomic_load(&rpt->rt_local_pending) > 0)
		status->scanning = 1;
	if (status->status == 0)
		status->status = atomic_load(&rpt->rt_local_status);

	status->obj_count += dms.dm_obj_count;
	status->rec_count = dms.dm_rec_count;
	status->size = dms.dm_total_size;
	if (!global_scan_done || status->scanning || dms.dm_migrating || enqueuing)
		status->rebuilding = true;
	else
		status->rebuilding = false;

	if (status->status == 0 && dms.dm_status)
		status->status = dms.dm_status;
	/*
	 * A target which is DOWN or DOWNOUT is not asked: what it did for this execution it
	 * took part in, and what it left out, is not reported anymore. Another target which
	 * answers instead does not make up for it.
	 */
	if (status->tgt_nr < rpt->rt_tgts_nr)
		rpt_incomplete(rpt, DS_RB_INC_TGT_GONE);
	status->incomplete = atomic_load(&rpt->rt_incomplete);

	ABT_mutex_unlock(rpt->rt_lock);

	D_DEBUG(DB_REBUILD,
		DF_RB " scanning %d/%d rebuilding=%s, obj_count=" DF_U64 ", "
		      "tobe_obj=" DF_U64 " rec_count=" DF_U64 " size= " DF_U64 "\n",
		DP_RB_RPT(rpt), status->scanning, status->status, status->rebuilding ? "yes" : "no",
		status->obj_count, status->tobe_obj_count, status->rec_count, status->size);
out:
	return rc;
}

/**
 * This execution is not known to be complete on this rank, for \a why (enum
 * ds_rebuild_incomplete). On any xstream; it is not an error and does not fail anything.
 */
void
rpt_incomplete(struct rebuild_tgt_pool_tracker *rpt, uint32_t why)
{
	uint32_t before;

	D_ASSERT(why != 0 && (why & ~DS_RB_INC_ALL) == 0);
	before = atomic_fetch_or(&rpt->rt_incomplete, why);
	/* Once for each reason: the place which sets it logs the object. */
	if ((before & why) != why)
		D_WARN(DF_RB ": not known to be complete on this rank: %#x, was %#x\n",
		       DP_RB_RPT(rpt), why, before);
}

/**
 * The same for who has no tracker: the execution of pool map version \a ver and generation
 * \a gen of the pool. If this rank has no tracker of it, or one which is ending, nothing
 * holds the fact; it is logged, and whoever collects the last reports must not take such a
 * rank for one which reported that it is complete.
 */
void
ds_rebuild_incomplete(uuid_t pool_uuid, uint32_t ver, uint32_t gen, uint32_t why)
{
	struct rebuild_tgt_pool_tracker *rpt;

	rpt = rpt_lookup(pool_uuid, -1, ver, gen);
	if (rpt == NULL) {
		D_WARN(DF_UUID ": rebuild of version %u generation %u is not known to be complete "
			       "on this rank: %#x, and it has no tracker here\n",
		       DP_UUID(pool_uuid), ver, gen, why);
		return;
	}
	rpt_incomplete(rpt, why);
	rpt_put(rpt);
}

static void
ds_rebuild_running_query_adv(uuid_t pool_uuid, uint32_t opc, uint32_t *upper_ver,
			     daos_epoch_t *stable_eph, uint32_t *generation, uint32_t *leader_rank,
			     uint64_t *leader_term)
{
	struct rebuild_tgt_pool_tracker	*rpt;

	if (upper_ver)
		*upper_ver = 0;
	if (stable_eph)
		*stable_eph = 0;
	if (generation)
		*generation = -1;
	if (leader_rank)
		*leader_rank = -1;
	if (leader_term)
		*leader_term = -1;
	rpt = rpt_lookup(pool_uuid, opc, -1 /* ver */, -1 /* gen */);
	if (rpt != NULL && !rpt->rt_global_done && !rpt->rt_abort) {
		D_DEBUG(DB_REBUILD, DF_RB " rebuild %p running eph " DF_X64 "\n", DP_RB_RPT(rpt),
			rpt, rpt->rt_stable_epoch);
		if (stable_eph)
			*stable_eph = rpt->rt_stable_epoch;
		if (upper_ver)
			*upper_ver = rpt->rt_rebuild_ver;
		if (generation)
			*generation = rpt->rt_rebuild_gen;
		if (leader_rank)
			*leader_rank = rpt->rt_leader_rank;
		if (leader_term)
			*leader_term = rpt->rt_leader_term;
	}
	if (rpt)
		rpt_put(rpt);
}

void
ds_rebuild_running_query(uuid_t pool_uuid, uint32_t opc, uint32_t *upper_ver,
			 daos_epoch_t *stable_eph, uint32_t *generation)
{
	ds_rebuild_running_query_adv(pool_uuid, opc, upper_ver, stable_eph, generation, NULL, NULL);
}

/**
 * A migration request of rebuild version \a ver, generation \a gen and leader term \a term
 * (0: one of an execution which is not strict, or of an engine which does not know them)
 * asks to be let in on this engine. It is, if
 * the scan of that very execution was received here and the execution goes on: its tracker
 * is taken a reference of (\a execp), which the caller gives back with
 * ds_rebuild_exec_put() once it has queued what the request brought, so that the execution
 * is not gone in between. A request for the local targets is checked the same way.
 *
 * In a pool whose reintegration is not incremental only the version is looked at, as
 * before: there a new pool service leader takes over the tracker of the one before, under
 * its own generation and term, and the ranks learn of it one after the other.
 *
 * To be called on the system xstream.
 *
 * A request without a term is not let in a pool whose reintegration is incremental, and
 * not yet in one whose mode this engine does not know.
 *
 * \return	0, or -DER_SHUTDOWN if the request is not of an execution which goes on here.
 */
int
ds_rebuild_exec_hold(struct ds_pool *pool, uint32_t ver, uint32_t gen, uint64_t term, void **execp)
{
	struct rebuild_tgt_pool_tracker *rpt;
	bool                             relaxed = false;

	*execp = NULL;
	if (term == 0 && ds_pool_incr_state(pool) != DS_POOL_INCR_NO) {
		int rc =
		    ds_pool_incr_state(pool) == DS_POOL_INCR_YES ? -DER_NOTSUPPORTED : -DER_AGAIN;

		DL_ERROR(rc,
			 DF_UUID ": a migration request of version %u, generation %u without "
				 "a leader term",
			 DP_UUID(pool->sp_uuid), ver, gen);
		return rc;
	}
	d_list_for_each_entry(rpt, &rebuild_gst.rg_tgt_tracker_list, rt_list) {
		if (uuid_compare(rpt->rt_pool_uuid, pool->sp_uuid) != 0 || rpt->rt_finishing ||
		    rpt->rt_global_done || rpt->rt_abort || rpt->rt_rebuild_ver != ver)
			continue;
		/*
		 * An execution which is not strict: a later leader takes its tracker over
		 * under its own generation and term, and the ranks learn of it one after
		 * the other, so only the version is looked at, as before. Not for a request
		 * with a term, which is of a strict execution only.
		 */
		switch (rebuild_exec_match(rpt->rt_strict, rpt->rt_ready, rpt->rt_confirmed,
					   rpt->rt_rebuild_gen, rpt->rt_leader_term, gen, term)) {
		case REBUILD_EXEC_RELAXED:
			relaxed = true;
			break;
		case REBUILD_EXEC_ADMIT:
			/*
			 * The reference may be waited for, see rpt_get(): what was looked at
			 * above is looked at again once it is held, and the request is
			 * counted without yielding after that.
			 */
			rpt_get(rpt);
			if (rpt->rt_admit_closed || rpt->rt_finishing || rpt->rt_global_done ||
			    rpt->rt_abort || !rpt->rt_ready || !rpt->rt_confirmed) {
				D_INFO(DF_RBF ": a migration request is not let in anymore: "
					      "closed %d, finishing %d, done %d, abort %d\n",
				       DP_RBF_RPT(rpt), rpt->rt_admit_closed, rpt->rt_finishing,
				       rpt->rt_global_done, rpt->rt_abort);
				rpt_put(rpt);
				return -DER_SHUTDOWN;
			}
			atomic_fetch_add(&rpt->rt_enqueuing, 1);
			*execp = rpt;
			return 0;
		case REBUILD_EXEC_RETRY:
			return -DER_AGAIN;
		default:
			break;
		}
	}
	if (relaxed)
		return 0;
	D_INFO(DF_UUID ": a migration request of version %u, generation %u, leader term " DF_U64
		       " is not of a rebuild which goes on here\n",
	       DP_UUID(pool->sp_uuid), ver, gen, term);
	return -DER_SHUTDOWN;
}

void
ds_rebuild_exec_put(void *exec)
{
	struct rebuild_tgt_pool_tracker *rpt = exec;

	if (rpt != NULL) {
		atomic_fetch_sub(&rpt->rt_enqueuing, 1);
		rpt_put(rpt);
	}
}

/*
 * Restart rebuild if \a rank's rebuild not finished.
 * Only used for massive failure recovery case, see pool_restart_rebuild_if_rank_wip().
 */
void
ds_rebuild_restart_if_rank_wip(uuid_t pool_uuid, d_rank_t rank, bool up, uint64_t incarnation)
{
	struct rebuild_global_pool_tracker	*rgt;
	int					 i;

	rgt = rebuild_global_pool_tracker_lookup(pool_uuid, -1, -1);
	if (rgt == NULL)
		return;

	if (rgt->rgt_status.rs_state != DRS_IN_PROGRESS) {
		rgt_put(rgt);
		return;
	}

	for (i = 0; i < rgt->rgt_servers_number; i++) {
		if (rgt->rgt_servers[i].rank == rank) {
			/*
			 * A rank which is being reintegrated (\a up): only in a strict
			 * execution, and only if its scan was sent to it. The engine which
			 * came back has no tracker of it and will not apply for it again, see
			 * rebuild_admit(): nothing would end the execution.
			 */
			if (up && (!rgt->rgt_strict || !rgt->rgt_servers[i].scan_sent)) {
				rgt_put(rgt);
				return;
			}
			/* The event of the engine which got the scan, which came late. */
			if (up &&
			    !rebuild_alive_is_new(rgt->rgt_servers[i].incarnation, incarnation)) {
				D_INFO(DF_RB ": rank %u is alive, incarnation " DF_U64 ": the scan "
					     "was sent to incarnation " DF_U64 "\n",
				       DP_RB_RGT(rgt), rank, incarnation,
				       rgt->rgt_servers[i].incarnation);
				rgt_put(rgt);
				return;
			}
			if (!rgt->rgt_servers[i].pull_done) {
				rgt->rgt_status.rs_errno = -DER_STALE;
				rgt->rgt_abort = 1;
				rgt->rgt_status.rs_fail_rank = rank;
				D_INFO(DF_RB ": abort rebuild because rank %d WIP\n",
				       DP_RB_RGT(rgt), rank);
			}
			rgt_put(rgt);
			return;
		}
	}

	D_INFO(DF_RB ": rank %d not in rgt_servers,  rgt_servers_number %d\n",
	       DP_RB_RGT(rgt), rank, rgt->rgt_servers_number);
	rgt_put(rgt);
	return;
}

/* TODO: Add something about what the current operation is for output status */
int
ds_rebuild_query(uuid_t pool_uuid, struct daos_rebuild_status *status)
{
	struct rebuild_global_pool_tracker	*rgt;
	struct daos_rebuild_status		*rs_inlist;
	int					rc = 0;

	memset(status, 0, sizeof(*status));

	rgt = rebuild_global_pool_tracker_lookup(pool_uuid, -1, -1);
	if (rgt == NULL) {
		rs_inlist = rebuild_status_completed_lookup(pool_uuid);
		if (rs_inlist != NULL) {
			memcpy(status, rs_inlist, sizeof(*status));
		} else {
			struct ds_pool *pool;

			/* XXX sigh, no easy way check if pool has been through
			 * rebuild/exclude process, so let's check pool_map_version
			 * for now.
			 */
			rc = ds_pool_lookup(pool_uuid, &pool);
			if (pool == NULL || pool->sp_map_version < 2) {
				status->rs_state = DRS_NOT_STARTED;
			} else {
				status->rs_state = DRS_COMPLETED;
				status->rs_version = ds_pool_get_version(pool);
			}
			if (pool != NULL)
				ds_pool_put(pool);
			rc = 0;
		}
	} else {
		memcpy(status, &rgt->rgt_status, sizeof(*status));
		status->rs_version = rgt->rgt_rebuild_ver;
		/* Report a stop without turning successful migration into a failure. */
		if (rgt->rgt_finish == RB_FINISH_PAUSED) {
			status->rs_state = DRS_NOT_STARTED;
			status->rs_errno = -DER_OP_CANCELED;
			status->rs_flags &= ~DAOS_RSF_FINISH_RETRY;
		}
		rgt_put(rgt);
	}

	/* If there are still rebuild task queued/running for the pool, let's reset
	 * the done status.
	 */
	if (status->rs_state == DRS_COMPLETED &&
	    (!d_list_empty(&rebuild_gst.rg_queue_list) ||
	     !d_list_empty(&rebuild_gst.rg_running_list))) {
		struct rebuild_task *task;

		d_list_for_each_entry(task, &rebuild_gst.rg_queue_list, dst_list) {
			if (uuid_compare(task->dst_pool_uuid, pool_uuid) == 0) {
				status->rs_state = DRS_IN_PROGRESS;
				D_DEBUG(DB_REBUILD, "pool " DF_UUID " in rg_queue_list\n",
					DP_UUID(pool_uuid));
				D_GOTO(out, rc);
			}
		}

		d_list_for_each_entry(task, &rebuild_gst.rg_running_list, dst_list) {
			if (uuid_compare(task->dst_pool_uuid, pool_uuid) == 0) {
				status->rs_state = DRS_IN_PROGRESS;
				D_DEBUG(DB_REBUILD, "pool " DF_UUID " in rg_running_list\n",
					DP_UUID(pool_uuid));
				D_GOTO(out, rc);
			}
		}
	}

out:
	D_DEBUG(DB_REBUILD, "rebuild "DF_UUID" state %d rec "DF_U64" obj "
		DF_U64" ver %d err %d\n", DP_UUID(pool_uuid),
		status->rs_state, status->rs_rec_nr, status->rs_obj_nr,
		status->rs_version, status->rs_errno);

	return rc;
}

static void
rebuild_leader_status_notify(struct rebuild_global_pool_tracker *rgt, struct ds_pool *pool,
			     int op, unsigned int rank)
{
	struct rebuild_iv	iv = { 0 };
	int			rc;

	uuid_copy(iv.riv_pool_uuid, rgt->rgt_pool_uuid);
	iv.riv_rank		= rank;
	iv.riv_master_rank	= pool->sp_iv_ns->iv_master_rank;
	iv.riv_ver		= rgt->rgt_rebuild_ver;
	iv.riv_global_scan_done = is_rebuild_global_scan_done(rgt);
	iv.riv_global_done	= rgt->rgt_abort || is_rebuild_global_done(rgt);
	iv.riv_leader_term	= rgt->rgt_leader_term;
	iv.riv_rebuild_gen	= rgt->rgt_rebuild_gen;
	iv.riv_seconds          = rgt->rgt_status.rs_seconds;
	iv.riv_stable_epoch	= rgt->rgt_stable_epoch;
	iv.riv_sync = 1;
	rgt->rgt_dtx_resync_version = iv.riv_global_dtx_resyc_version =
				rebuild_get_global_dtx_resync_ver(rgt);
	iv.riv_dtx_resyc_version = pool->sp_dtx_resync_version;

	D_DEBUG(DB_REBUILD, DF_RB " dtx %u scan_gd/gd/abort %u/%u/%u: %d\n", DP_RB_RGT(rgt),
		iv.riv_global_dtx_resyc_version, iv.riv_global_scan_done, iv.riv_global_done,
		rgt->rgt_abort, rgt->rgt_status.rs_errno);

	rc = rebuild_iv_update(pool->sp_iv_ns, &iv, CRT_IV_SHORTCUT_NONE,
			       CRT_IV_SYNC_LAZY, true);
	if (rc)
		D_ERROR("iv final update fails"DF_UUID":rc "DF_RC"\n",
			DP_UUID(rgt->rgt_pool_uuid), DP_RC(rc));
}

#define RBLD_SBUF_LEN	356

enum {
	RB_BCAST_NONE,
	RB_BCAST_MAP,
	RB_BCAST_QUERY,
};

static bool
rebuild_is_stoppable(struct rebuild_global_pool_tracker *rgt, bool force, int *rcp)
{
	/* NAK once the targets are being completed or reverted in the pool map: the rebuild is
	 * effectively over, like for Reclaim.
	 */
	if (rgt->rgt_finish != RB_FINISH_NONE || rgt->rgt_reverting) {
		*rcp = -DER_BUSY;
		return false;
	}

	/* NAK if another rebuild is queued for the same pool (it would run after this one stopped)
	 */
	if (!d_list_empty(&rebuild_gst.rg_queue_list)) {
		struct rebuild_task *task;

		d_list_for_each_entry(task, &rebuild_gst.rg_queue_list, dst_list) {
			if (uuid_compare(task->dst_pool_uuid, rgt->rgt_pool_uuid) == 0) {
				*rcp = -DER_NO_PERM;
				return false;
			}
		}
	}

	if ((rgt->rgt_opc == RB_OP_REBUILD) || (rgt->rgt_opc == RB_OP_UPGRADE)) {
		*rcp = 0;
		return true;
	}

	/* Defer stop for many Fail_reclaim cases (until after it finishes). Do not return errors.
	 * Only allow force-stop of repeating failures in Fail_reclaim
	 */
	if (rgt->rgt_opc == RB_OP_FAIL_RECLAIM && force) {
		if (rgt->rgt_num_op_freclaim_fail == 0) {
			D_INFO(DF_RB
			       ": cannot force-stop op:Fail_reclaim with 0 failures - defer stop "
			       "until after it finishes\n",
			       DP_RB_RGT(rgt));
			*rcp = 0;
			return false;
		}
		D_INFO(DF_RB ": force-stop in op:Fail_reclaim after %u failures\n", DP_RB_RGT(rgt),
		       rgt->rgt_num_op_freclaim_fail);
		*rcp = 0;
		return true;
	} else if (rgt->rgt_opc == RB_OP_FAIL_RECLAIM) {
		D_INFO(DF_RB ": defer stop until after op:Fail_reclaim finishes\n", DP_RB_RGT(rgt));
		*rcp = 0;
		return false;
	}

	/* NAK if this rebuild is Reclaim (i.e., it's effectively done) */
	if (rgt->rgt_opc == RB_OP_RECLAIM) {
		*rcp = -DER_BUSY;
		return false;
	}

	/* Not expected */
	*rcp = -DER_MISC;
	return false;
}

/* administrator (via dmg command) asks to stop the currently-running rebuild for pool */
int
ds_rebuild_admin_stop(struct ds_pool *pool, uint32_t force)
{
	struct rebuild_global_pool_tracker *rgt;
	int                                 rc = 0;

	/* look up the running rebuild and mark it as aborted (and by the administrator) */
	rgt = rebuild_global_pool_tracker_lookup(pool->sp_uuid, -1 /* ver */, -1 /* gen */);

	if (rgt == NULL) {
		D_INFO(DF_UUID ": nothing found to stop\n", DP_UUID(pool->sp_uuid));
		return -DER_NONEXIST;
	}
	/* A pause keeps the running task in front of any queued work. Never acknowledge
	 * a pause during a map transaction: it may already have committed.
	 */
	if (force &&
	    (rgt->rgt_finish == RB_FINISH_BACKOFF || rgt->rgt_finish == RB_FINISH_PAUSED)) {
		rgt->rgt_finish = RB_FINISH_PAUSED;
		D_INFO(DF_RB ": paused pool map completion\n", DP_RB_RGT(rgt));
		rgt_put(rgt);
		return 0;
	}
	if (rebuild_is_stoppable(rgt, force, &rc)) {
		D_INFO(DF_RB ": stopping rebuild force=%u opc %u(%s)\n", DP_RB_RGT(rgt), force,
		       rgt->rgt_opc, RB_OP_STR(rgt->rgt_opc));
		rgt->rgt_abort           = 1;
		rgt->rgt_status.rs_errno = -DER_OP_CANCELED;
	} else {
		D_INFO(DF_RB ": NOT stopping rebuild force=%u opc %u(%s), rc=%d\n", DP_RB_RGT(rgt),
		       force, rgt->rgt_opc, RB_OP_STR(rgt->rgt_opc), rc);
	}

	/* Only remember the admin-stop (to suppress retry of the original op:Rebuild) when the
	 * stop was actually honored. A rejected stop (rc != 0, e.g. -DER_NO_PERM because another
	 * rebuild is queued) must NOT latch rgt_stop_admin, also if the task is aborted already
	 * by a failure. */
	if (rebuild_stop_latched(rc, rgt->rgt_finish != RB_FINISH_NONE, rgt->rgt_reverting,
				 rgt->rgt_abort, rgt->rgt_opc == RB_OP_FAIL_RECLAIM))
		rgt->rgt_stop_admin = 1;
	rgt_put(rgt);
	return rc;
}

/* For admin stopped reintegration, FAIL_RECLAIM needs to broadcast to reint engines to cleanup
 * space, as following rebuild start will not do pool_discard again.
 */
static bool
rgt_up_dom_included(struct rebuild_global_pool_tracker *rgt, struct pool_domain *dom)
{
	if (dom->do_comp.co_status != PO_COMP_ST_UP)
		return false;

	if (dom->do_comp.co_in_ver <= rgt->rgt_rebuild_ver ||
	    (rgt->rgt_include_up && dom->do_comp.co_in_ver <= rgt->rgt_orig_rb_ver))
		return true;

	return false;
}

/*
 * Check rebuild status on the leader. Every other target sends
 * its own rebuild status by IV.
 */
static void
rebuild_leader_status_check(struct ds_pool *pool, uint32_t op,
			    struct rebuild_global_pool_tracker *rgt)
{
	uint64_t              check_cnt      = 0;
	uint64_t              last_print_cnt = 0;
	uint64_t              log_cnt_intv   = 1;
	unsigned int          total;
	struct sched_req_attr attr = {0};
	d_rank_t              myrank;
	int                   rc;

	rc = crt_group_size(pool->sp_group, &total);
	if (rc)
		return;

	rc = crt_group_rank(pool->sp_group, &myrank);
	if (rc)
		return;

	sched_req_attr_init(&attr, SCHED_REQ_MIGRATE, &rgt->rgt_pool_uuid);
	rgt->rgt_ult = sched_req_get(&attr, ABT_THREAD_NULL);
	if (rgt->rgt_ult == NULL)
		return;

	while (1) {
		struct daos_rebuild_status *rs = &rgt->rgt_status;
		char                        sbuf[RBLD_SBUF_LEN];
		char                       *str;
		d_rank_list_t               rank_list     = {0};
		bool                        rebuild_abort = false;
		int                         i;

		check_cnt++;
		ABT_rwlock_rdlock(pool->sp_lock);
		rc = map_ranks_init(pool->sp_map,
				    PO_COMP_ST_UP | PO_COMP_ST_DOWN | PO_COMP_ST_DOWNOUT |
					PO_COMP_ST_NEW,
				    &rank_list);
		if (rc != 0) {
			D_INFO(DF_RB ": get rank list: %d\n", DP_RB_RGT(rgt), rc);
			ABT_rwlock_unlock(pool->sp_lock);
			goto sleep;
		}

		for (i = 0; i < rank_list.rl_nr; i++) {
			struct pool_domain *dom;

			dom = pool_map_find_dom_by_rank(pool->sp_map, rank_list.rl_ranks[i]);
			D_ASSERT(dom != NULL);

			if (rgt->rgt_opc == RB_OP_REBUILD) {
				if (dom->do_comp.co_status == PO_COMP_ST_UP) {
					if (dom->do_comp.co_in_ver > rgt->rgt_rebuild_ver) {
						D_INFO(DF_RB ": cancel rebuild due to new REINT, "
							     "co_rank %d, co_in_ver %u\n",
						       DP_RB_RGT(rgt), dom->do_comp.co_rank,
						       dom->do_comp.co_in_ver);
						rebuild_abort = true;
						break;
					}
				} else if (dom->do_comp.co_status == PO_COMP_ST_DOWN) {
					if (dom->do_comp.co_fseq > rgt->rgt_rebuild_ver) {
						D_INFO(DF_RB ": cancel rebuild due to new DOWN, "
							     "co_rank %d, co_fseq %u\n",
						       DP_RB_RGT(rgt), dom->do_comp.co_rank,
						       dom->do_comp.co_fseq);
						rebuild_abort = true;
						break;
					}
				}
			}

			if (check_cnt - last_print_cnt >= log_cnt_intv)
				D_INFO(DF_RB " rank %d, status 0x%x.\n", DP_RB_RGT(rgt),
				       dom->do_comp.co_rank, dom->do_comp.co_status);

			/* Some engines don't participate the rebuild that will not report
			 * progress/completion or dtx resync version through IV, mark the complete/
			 * skip.
			 * 1) PO_COMP_ST_DOWN | PO_COMP_ST_DOWNOUT | PO_COMP_ST_NEW ranks
			 * 2) PO_COMP_ST_UP but co_in_ver > rebuild_ver also will be excluded from
			 *    rebuild request, see rebuild_scan_broadcast()/rgt_up_dom_included().
			 */
			if (rgt_up_dom_included(rgt, dom) == false)
				rebuild_leader_set_status(rgt, dom->do_comp.co_rank,
							  RB_DTX_RESYNC_VER_SKIP,
							  SCAN_DONE | PULL_DONE);
		}
		ABT_rwlock_unlock(pool->sp_lock);
		map_ranks_fini(&rank_list);

		/* Abort orphaned rgt if the node is no longer the leader.
		 * After PS leader switch, this rgt becomes orphaned and should be aborted.
		 *
		 * In a pool whose reintegration is incremental no leader takes over the
		 * tracker of the one before, whatever the operation: it is an execution of
		 * its own term. If it stayed, and this engine led the pool again, its task
		 * would keep the new one from running, and from telling the ranks to stop.
		 */
		if (rgt->rgt_leader_term < pool->sp_iv_ns->iv_master_term &&
		    (rgt->rgt_opc == RB_OP_FAIL_RECLAIM || rgt->rgt_opc == RB_OP_RECLAIM ||
		     rgt->rgt_strict)) {
			D_INFO(DF_RB " op %s: stale term " DF_U64 " < " DF_U64
				     ", abort orphaned rgt\n",
			       DP_RB_RGT(rgt), RB_OP_STR(rgt->rgt_opc), rgt->rgt_leader_term,
			       pool->sp_iv_ns->iv_master_term);
			rebuild_abort = true;
		}

		if (rebuild_abort) {
			rgt->rgt_abort = 1;
			rgt->rgt_status.rs_errno = -DER_STALE;
			goto done;
		}

		/* leader send status to target engines if still running */
		if (!rgt->rgt_abort && !is_rebuild_global_done(rgt) &&
		    myrank == pool->sp_iv_ns->iv_master_rank)
			rebuild_leader_status_notify(rgt, pool, op, myrank);

		/* query the current rebuild status */
		if (is_rebuild_global_done(rgt))
			rs->rs_state = DRS_COMPLETED;

	done:
		if (rs->rs_state == DRS_COMPLETED)
			str = rs->rs_errno ? "failed" : "completed";
		else if (rgt->rgt_abort || rebuild_gst.rg_abort)
			str = "aborted";
		else if (rs->rs_obj_nr == 0 && rs->rs_rec_nr == 0)
			str = "scanning";
		else
			str = "pulling";

		rs->rs_seconds =
			(d_timeus_secdiff(0) - rgt->rgt_time_start) / 1e6;
		snprintf(sbuf, RBLD_SBUF_LEN,
			 DF_RB " [%s] (leader %u dtx_gl %u toberb_obj=" DF_U64 ", rb_obj=" DF_U64
			       ", rec=" DF_U64 ", size=" DF_U64 " done %d status %d/%d "
			       "stable " DF_X64 " reclaim " DF_X64 " duration=%d secs)\n",
			 DP_RB_RGT(rgt), str, myrank, rgt->rgt_dtx_resync_version,
			 rs->rs_toberb_obj_nr, rs->rs_obj_nr, rs->rs_rec_nr, rs->rs_size,
			 rs->rs_state, rs->rs_errno, rs->rs_fail_rank, rgt->rgt_stable_epoch,
			 rgt->rgt_reclaim_epoch, rs->rs_seconds);

		if (rs->rs_state == DRS_COMPLETED || rebuild_gst.rg_abort || rgt->rgt_abort) {
			D_INFO("%s", sbuf);
			D_PRINT("%s", sbuf);
			break;
		}

		/* Exponential backoff to print at most every RBLD_LOG_INTV seconds */
		if (check_cnt - last_print_cnt >= log_cnt_intv) {
			last_print_cnt = check_cnt;
			log_cnt_intv   = min(log_cnt_intv * 2, (uint64_t)RBLD_LOG_INTV_CNT);
			D_INFO("%s", sbuf);
			D_PRINT("%s", sbuf);
		}
sleep:
		update_and_warn_for_slow_engines(rgt);
		sched_req_sleep(rgt->rgt_ult, RBLD_CHECK_INTV);
	}

	sched_req_put(rgt->rgt_ult);
	rgt->rgt_ult = NULL;
}

static void
rebuild_global_pool_tracker_destroy(struct rebuild_global_pool_tracker *rgt)
{
	D_ASSERT(rgt->rgt_refcount == 0);
	d_list_del_init(&rgt->rgt_list);
	if (rgt->rgt_servers)
		D_FREE(rgt->rgt_servers);
	if (rgt->rgt_servers_sorted)
		D_FREE(rgt->rgt_servers_sorted);

	if (rgt->rgt_lock)
		ABT_mutex_free(&rgt->rgt_lock);

	if (rgt->rgt_done_cond)
		ABT_cond_free(&rgt->rgt_done_cond);

	D_FREE(rgt);
}

static int
rebuild_global_pool_tracker_create(struct ds_pool *pool, uint32_t ver, uint32_t rebuild_gen,
				   uint64_t leader_term, daos_epoch_t reclaim_eph,
				   uint32_t opc, struct rebuild_global_pool_tracker **p_rgt)
{
	struct rebuild_global_pool_tracker *rgt;
	int rank_nr;
	struct pool_domain *doms;
	double                              now;
	int i;
	int rc = 0;

	D_ALLOC_PTR(rgt);
	if (rgt == NULL)
		return -DER_NOMEM;

	D_INIT_LIST_HEAD(&rgt->rgt_list);
	rank_nr = pool_map_find_ranks(pool->sp_map, PO_COMP_ID_ALL, &doms);
	if (rank_nr < 0)
		D_GOTO(out, rc = rank_nr);

	D_ALLOC_ARRAY(rgt->rgt_servers, rank_nr);
	if (rgt->rgt_servers == NULL)
		D_GOTO(out, rc = -DER_NOMEM);
	D_ALLOC_ARRAY(rgt->rgt_servers_sorted, rank_nr);
	if (rgt->rgt_servers_sorted == NULL)
		D_GOTO(out, rc = -DER_NOMEM);

	now                = ABT_get_wtime();
	rgt->rgt_last_warn_ts = now;
	for (i = 0; i < rank_nr; i++) {
		rgt->rgt_servers_sorted[i]      = &rgt->rgt_servers[i];
		rgt->rgt_servers[i].rank        = doms[i].do_comp.co_rank;
		rgt->rgt_servers[i].last_update = now;
	}
	rgt->rgt_servers_number = rank_nr;

	rc = daos_array_sort(rgt->rgt_servers_sorted, rank_nr, true, &servers_sort_ops);
	D_ASSERT(rc == 0);

	rc = ABT_mutex_create(&rgt->rgt_lock);
	if (rc != ABT_SUCCESS)
		D_GOTO(out, rc = dss_abterr2der(rc));

	rc = ABT_cond_create(&rgt->rgt_done_cond);
	if (rc != ABT_SUCCESS)
		D_GOTO(out, rc = dss_abterr2der(rc));

	uuid_copy(rgt->rgt_pool_uuid, pool->sp_uuid);
	rgt->rgt_rebuild_ver = ver;
	rgt->rgt_status.rs_version = ver;
	rgt->rgt_leader_term = leader_term;
	rgt->rgt_rebuild_gen = rebuild_gen;
	rgt->rgt_time_start = d_timeus_secdiff(0);
	rgt->rgt_reclaim_epoch = reclaim_eph;
	rgt->rgt_opc = opc;
	d_list_add(&rgt->rgt_list, &rebuild_gst.rg_global_tracker_list);
	*p_rgt = rgt;
	rgt->rgt_refcount = 1;
out:
	if (rc)
		rebuild_global_pool_tracker_destroy(rgt);
	return rc;
}

void
rgt_get(struct rebuild_global_pool_tracker *rgt)
{
	rgt->rgt_refcount++;
}

void
rgt_put(struct rebuild_global_pool_tracker *rgt)
{
	rgt->rgt_refcount--;
	if (rgt->rgt_refcount == 0)
		rebuild_global_pool_tracker_destroy(rgt);
}

struct rebuild_global_pool_tracker *
rebuild_global_pool_tracker_lookup(const uuid_t pool_uuid, unsigned int ver, unsigned int gen)
{
	struct rebuild_global_pool_tracker	*rgt;
	struct rebuild_global_pool_tracker	*found = NULL;

	/* Only stream 0 will access the list */
	d_list_for_each_entry(rgt, &rebuild_gst.rg_global_tracker_list, rgt_list) {
		if (uuid_compare(rgt->rgt_pool_uuid, pool_uuid) == 0 &&
		    (ver == (unsigned int)(-1) || rgt->rgt_rebuild_ver == ver) &&
		    (gen == (unsigned int)(-1) || rgt->rgt_rebuild_gen == gen)) {
			rgt_get(rgt);
			found = rgt;
			break;
		}
	}

	return found;
}

/* Whether the targets really need to be rebuilt, by the pool map of now: 1 or 0. */
static int
rebuild_needed(struct ds_pool *pool, uint32_t rebuild_ver, struct pool_target_id_list *tgts,
	       daos_rebuild_opc_t rebuild_op)
{
	int i;

	if (rebuild_op == RB_OP_UPGRADE || rebuild_op == RB_OP_RECLAIM ||
	    rebuild_op == RB_OP_FAIL_RECLAIM)
		return 1;

	D_ASSERT(tgts != NULL && tgts->pti_number > 0);
	/* check the status of the target and decide the rebuild operation, i.e. does
	 * it need rebuild/reintegrate or only changing the target status
	 */
	for (i = 0; i < tgts->pti_number; i++) {
		struct pool_target *target;
		int                 ret;

		ret = pool_map_find_target(pool->sp_map, tgts->pti_ids[i].pti_id, &target);
		if (ret <= 0)
			continue;

		D_ASSERT(target != NULL);
		if ((target->ta_comp.co_status == PO_COMP_ST_UP) &&
		    target->ta_comp.co_in_ver <= rebuild_ver)
			return 1;

		if ((target->ta_comp.co_status & (PO_COMP_ST_DOWN | PO_COMP_ST_DRAIN)) &&
		    target->ta_comp.co_fseq <= rebuild_ver)
			return 1;
	}
	return 0;
}

/* To notify all targets to prepare the rebuild and check if the targets
 * really need to be rebuilt.
 * 1: needs to be rebuilt.
 * 0: does not need to rebuild.
 */
static int
rebuild_prepare(struct ds_pool *pool, uint32_t rebuild_ver,
		uint32_t rebuild_gen, uint64_t leader_term,
		daos_epoch_t reclaim_eph,
		struct pool_target_id_list *tgts,
		daos_rebuild_opc_t rebuild_op,
		struct rebuild_global_pool_tracker **rgt)
{
	int rc;

	D_DEBUG(DB_REBUILD, DF_RB " create rebuild iv\n", DP_UUID(pool->sp_uuid), rebuild_ver,
		rebuild_gen, RB_OP_STR(rebuild_op));

	rc = rebuild_needed(pool, rebuild_ver, tgts, rebuild_op);

	/* Create global rgt on leader to track the rebuild status */
	if (rc == 1) {
		int ret;

		/* Update pool iv ns for the pool */
		ret = rebuild_global_pool_tracker_create(pool, rebuild_ver, rebuild_gen,
							leader_term, reclaim_eph, rebuild_op, rgt);
		if (ret) {
			rc = ret;
			DL_ERROR(rc, DF_RB " rebuild_global_pool_tracker create failed",
				 DP_UUID(pool->sp_uuid), rebuild_ver, rebuild_gen,
				 RB_OP_STR(rebuild_op));
		}
	}

	return rc;
}

/* Broadcast objects scan requests to all server targets to start
 * rebuild.
 */
static int
rebuild_scan_broadcast(struct ds_pool *pool, struct rebuild_global_pool_tracker *rgt,
		       struct pool_target_id_list *tgts_failed, uint32_t layout_version,
		       daos_rebuild_opc_t rebuild_op)
{
	struct rebuild_scan_in	*rsi;
	struct rebuild_scan_out	*rso;
	d_rank_list_t		*excluded = NULL;
	crt_rpc_t		*rpc;
	struct swim_member_state state;
	int			rc;
	int                      i;
	uint8_t                  rebuild_ver;

	rc = rebuild_rpc_protocol(&rebuild_ver);
	if (rc)
		return rc;

	/* There might be some other ranks being queued for reintegration,
	 * but not included in this reintegration, so let's exclude those
	 * ranks from this reintegration.
	 */
	D_DEBUG(DB_REBUILD, DF_RB "\n", DP_RB_RGT(rgt));
	if (rebuild_op == RB_OP_REBUILD || rebuild_op == RB_OP_RECLAIM ||
	    rebuild_op == RB_OP_FAIL_RECLAIM) {
		d_rank_list_t   up_ranks = {0};
		int		nr = 0;

		ABT_rwlock_rdlock(pool->sp_lock);
		rc = map_ranks_init(pool->sp_map, PO_COMP_ST_UP, &up_ranks);
		ABT_rwlock_unlock(pool->sp_lock);
		if (rc != 0) {
			DL_ERROR(rc, DF_RB ": failed to create rank list", DP_RB_RGT(rgt));
			return rc;
		}

		D_DEBUG(DB_REBUILD, DF_RB ": up_ranks %d\n", DP_RB_RGT(rgt), up_ranks.rl_nr);
		excluded = d_rank_list_alloc(up_ranks.rl_nr);
		/* exclude ranks which is scheduled after the current
		 * reintegraion started.
		 */
		if (excluded == NULL) {
			map_ranks_fini(&up_ranks);
			return -DER_NOMEM;
		}

		for (i = 0; i < up_ranks.rl_nr; i++) {
			struct pool_domain *dom;

			dom = pool_map_find_dom_by_rank(pool->sp_map, up_ranks.rl_ranks[i]);
			D_ASSERT(dom != NULL);
			D_DEBUG(DB_REBUILD, DF_RB " rank %u co_in_ver %u, rebuild_ver %u.\n",
				DP_RB_RGT(rgt), up_ranks.rl_ranks[i], dom->do_comp.co_in_ver,
				rgt->rgt_rebuild_ver);
			if (rgt_up_dom_included(rgt, dom))
				continue;

			D_INFO(DF_RB " bypass UP rank %u co_in_ver %u, rebuild_ver %u, "
				     "include_up %d, rebuild_op %d, orig_rb_ver %d",
			       DP_RB_RGT(rgt), up_ranks.rl_ranks[i], dom->do_comp.co_in_ver,
			       rgt->rgt_rebuild_ver, rgt->rgt_include_up, rebuild_op,
			       rgt->rgt_orig_rb_ver);
			excluded->rl_ranks[nr++] = up_ranks.rl_ranks[i];
		}
		excluded->rl_nr = nr;
		map_ranks_fini(&up_ranks);
	}

	/*
	 * Who is sent the scan, as the broadcast below leaves out: recorded before, so that a
	 * rank which is excluded in between counts as one which was sent it.
	 */
	ABT_rwlock_rdlock(pool->sp_lock);
	for (i = 0; i < rgt->rgt_servers_number; i++) {
		struct rebuild_server_status *srv = &rgt->rgt_servers[i];
		struct pool_domain           *dom;

		dom = pool_map_find_dom_by_rank(pool->sp_map, srv->rank);
		if (dom == NULL || (dom->do_comp.co_status &
				    (PO_COMP_ST_DOWN | PO_COMP_ST_DOWNOUT | PO_COMP_ST_NEW)))
			continue;
		if (excluded != NULL && d_rank_in_rank_list(excluded, srv->rank))
			continue;
		srv->scan_sent = 1;
		/*
		 * Which engine of a rank which is reintegrated gets the scan of a strict
		 * execution, see rebuild_alive_is_new(). The members are those of the primary
		 * group, the group of the pool has no state of them; 0 if it is not known.
		 */
		srv->incarnation = 0;
		if (!rgt->rgt_strict || !(dom->do_comp.co_status & PO_COMP_ST_UP))
			continue;
		rc = crt_rank_state_get(crt_group_lookup(NULL), srv->rank, &state);
		if (rc == 0)
			srv->incarnation = state.sms_incarnation;
		DL_CDEBUG(rc != 0, DLOG_WARN, DLOG_INFO, rc,
			  DF_RB ": the scan is sent to rank %u, incarnation " DF_U64,
			  DP_RB_RGT(rgt), srv->rank, srv->incarnation);
	}
	ABT_rwlock_unlock(pool->sp_lock);

	rc = ds_pool_bcast_create(dss_get_module_info()->dmi_ctx, pool, DAOS_REBUILD_MODULE,
				  rgt->rgt_stop_only ? REBUILD_OBJECTS_STOP : REBUILD_OBJECTS_SCAN,
				  rebuild_ver, &rpc, NULL, excluded, NULL);
	if (rc != 0) {
		DL_ERROR(rc, DF_RB " failed to create scan broadcast request", DP_RB_RGT(rgt));
		D_GOTO(out, rc);
	}

	rsi = crt_req_get(rpc);
	uuid_copy(rsi->rsi_pool_uuid, pool->sp_uuid);
	rsi->rsi_ns_id = pool->sp_iv_ns->iv_ns_id;
	rsi->rsi_leader_term = rgt->rgt_leader_term;
	rsi->rsi_rebuild_ver = rgt->rgt_rebuild_ver;
	rsi->rsi_rebuild_gen = rgt->rgt_rebuild_gen;
	if (DAOS_FAIL_CHECK(DAOS_REBUILD_SCAN_TERM)) {
		if (daos_fail_value_get() == 3)
			rsi->rsi_rebuild_gen--;
		else
			rsi->rsi_leader_term =
			    daos_fail_value_get() == 2 ? 0 : rsi->rsi_leader_term - 1;
	}
	if (rebuild_op == RB_OP_RECLAIM || rebuild_op == RB_OP_FAIL_RECLAIM)
		D_ASSERT(rgt->rgt_reclaim_epoch != 0);

	rsi->rsi_reclaim_epoch = rgt->rgt_reclaim_epoch;
	rsi->rsi_layout_ver = layout_version;
	rsi->rsi_tgts_num = tgts_failed->pti_number;
	rsi->rsi_rebuild_op    = rebuild_op;
	if (rgt->rgt_strict)
		rsi->rsi_flags |= REBUILD_SCAN_STRICT;
	crt_group_rank(pool->sp_group,  &rsi->rsi_master_rank);

	/*
	 * The tracker could be found since it was created, and what was done since may have
	 * yielded: a stop or a hand-over which was accepted meanwhile is honored before the
	 * first request leaves, and the task is one which sent nothing.
	 */
	if (rgt->rgt_abort || rgt->rgt_leader_cancel || pool->sp_stopping || rebuild_gst.rg_abort) {
		rc = -DER_OP_CANCELED;
		DL_INFO(rc, DF_RB " is stopped before its scan is sent", DP_RB_RGT(rgt));
		crt_req_decref(rpc);
		D_GOTO(out, rc);
	}

	rc = dss_rpc_send(rpc);
	rso = crt_reply_get(rpc);
	if (rc == 0)
		rc = rso->rso_status;
	else
		DL_ERROR(rc, DF_RB " scan broadcast send failed.", DP_RB_RGT(rgt));

	rgt->rgt_init_scan = 1;
	rgt->rgt_stable_epoch = rso->rso_stable_epoch;
	DL_INFO(rc, DF_RB " got stable/reclaim epoch " DF_X64 "/" DF_X64, DP_RB_RGT(rgt),
		rgt->rgt_stable_epoch, rgt->rgt_reclaim_epoch);
	crt_req_decref(rpc);
out:
	if (excluded)
		d_rank_list_free(excluded);
	return rc;
}

static void
rpt_destroy(struct rebuild_tgt_pool_tracker *rpt)
{
	D_ASSERT(rpt->rt_refcount == 0);
	D_ASSERT(d_list_empty(&rpt->rt_list));
	if (daos_handle_is_valid(rpt->rt_tobe_rb_root_hdl)) {
		dbtree_destroy(rpt->rt_tobe_rb_root_hdl, NULL);
		rpt->rt_tobe_rb_root_hdl = DAOS_HDL_INVAL;
	}
	if (daos_handle_is_valid(rpt->rt_rebuilt_root_hdl)) {
		rebuilt_btr_destroy(rpt->rt_rebuilt_root_hdl);
		rpt->rt_rebuilt_root_hdl = DAOS_HDL_INVAL;
	}

	uuid_clear(rpt->rt_pool_uuid);
	if (rpt->rt_pool != NULL)
		ds_pool_put(rpt->rt_pool);

	if (rpt->rt_svc_list)
		d_rank_list_free(rpt->rt_svc_list);
	D_FREE(rpt->rt_tgts);

	if (rpt->rt_lock)
		ABT_mutex_free(&rpt->rt_lock);

	if (rpt->rt_fini_cond)
		ABT_cond_free(&rpt->rt_fini_cond);

	if (rpt->rt_global_dtx_wait_cond)
		ABT_cond_free(&rpt->rt_global_dtx_wait_cond);

	D_FREE(rpt);
}

void
rpt_get(struct rebuild_tgt_pool_tracker	*rpt)
{
	ABT_mutex_lock(rpt->rt_lock);
	D_ASSERT(rpt->rt_refcount >= 0);
	rpt->rt_refcount++;

	D_DEBUG(DB_REBUILD, DF_RB ": rpt %p ref %d\n", DP_RB_RPT(rpt), rpt, rpt->rt_refcount);
	ABT_mutex_unlock(rpt->rt_lock);
}

static int
rpt_put_destroy(void *data)
{
	struct rebuild_tgt_pool_tracker	*rpt = data;

	rpt_destroy(rpt);
	return 0;
}

void
rpt_put(struct rebuild_tgt_pool_tracker *rpt)
{
	bool	zombie;
	int	rc;

	ABT_mutex_lock(rpt->rt_lock);
	rpt->rt_refcount--;
	D_ASSERT(rpt->rt_refcount >= 0);
	D_DEBUG(DB_REBUILD, DF_RB ": rpt %p ref %d finishing %d\n", DP_RB_RPT(rpt), rpt,
		rpt->rt_refcount, rpt->rt_finishing);
	if (rpt->rt_finishing)
		ABT_cond_signal(rpt->rt_fini_cond);
	zombie = (rpt->rt_refcount == 0);
	ABT_mutex_unlock(rpt->rt_lock);
	if (!zombie)
		return;

	if (dss_get_module_info()->dmi_xs_id == 0) {
		rpt_destroy(rpt);
	} else {
		/* Possibly triggered by VOS target XS by obj_inflight_io_check() ->
		 * ds_rebuild_running_query(), but rpt_destroy() -> ds_pool_put() can only
		 * be called in system XS.
		 * If dss_ult_execute failed that due to fatal system error (no memory
		 * or ABT failure), throw an ERR log.
		 */
		rc = dss_ult_execute(rpt_put_destroy, rpt, NULL, NULL, DSS_XS_SYS, 0, 0);
		if (rc)
			DL_ERROR(rc, "failed to destroy rpt %p", rpt);
	}
}

static void
rebuild_task_destroy(struct rebuild_task *task)
{
	if (task == NULL)
		return;

	d_list_del(&task->dst_list);
	pool_target_id_list_free(&task->dst_tgts);
	D_FREE(task);
}

/**
 * Print out all of the currently queued rebuild tasks
 */
static void
rebuild_debug_print_queue()
{
	struct rebuild_task *task;
	/* Uninitialized stack buffer to write target list into
	 * This only accumulates the targets in a single task, so it doesn't
	 * need to be very big. 200 bytes is enough for ~30 5-digit target ids
	 */
	char tgts_buf[200] = { 0 };
	int i;
	/* Position in stack buffer where str data should be written next */
	size_t tgts_pos;

	D_DEBUG(DB_REBUILD, "Current rebuild queue:\n");

	d_list_for_each_entry(task, &rebuild_gst.rg_queue_list, dst_list) {
		tgts_pos = 0;
		for (i = 0; i < task->dst_tgts.pti_number; i++) {
			if (tgts_pos > sizeof(tgts_buf) - 10) {
				/* Stop a bit before we get to the end of the
				 * buffer to avoid printing a large target id
				 * that gets cut off. Instead just add an
				 * indication there was more data not printed
				 */
				tgts_pos += snprintf(&tgts_buf[tgts_pos],
						     sizeof(tgts_buf) -
						     tgts_pos, "...");
				break;
			}
			tgts_pos += snprintf(&tgts_buf[tgts_pos],
					     sizeof(tgts_buf) - tgts_pos,
					     "%u ",
					     task->dst_tgts.pti_ids[i].pti_id);
		}
		D_DEBUG(DB_REBUILD, DF_UUID" op=%s ver=%u tgts=%s\n",
			DP_UUID(task->dst_pool_uuid), RB_OP_STR(task->dst_rebuild_op),
			task->dst_map_ver, task->dst_tgts.pti_number > 0 ? tgts_buf : "None");
	}
}

static uint32_t
rebuild_task_get_min_version(struct pool_map *map, struct pool_target_id_list *tgts)
{
	uint32_t min_version = pool_map_get_version(map);
	int i;

	for (i = 0; i < tgts->pti_number; i++) {
		struct pool_target	*tgt = NULL;
		int			rc;

		rc = pool_map_find_target(map, tgts->pti_ids[i].pti_id, &tgt);
		D_ASSERT(rc == 1);
		D_ASSERT(tgt != NULL);
		if (tgt->ta_comp.co_status == PO_COMP_ST_UP)
			min_version = min(min_version, tgt->ta_comp.co_in_ver);
		else if (tgt->ta_comp.co_status == PO_COMP_ST_DOWN ||
			 tgt->ta_comp.co_status == PO_COMP_ST_DRAIN)
			min_version = min(min_version, tgt->ta_comp.co_fseq);
	}

	return min_version;
}

/** Try merge the tasks to the current task.
 *
 * This will only merge tasks that are for sequential/contiguous version
 * operations on the pool map. It is important that the operations are processed
 * in the correct order to maintain data correctness. This means that even if
 * some failure recovery operations are queued already, if there was a
 * reintegration scheduled for after that, new failures will need to be queued
 * after the reintegration to maintain data correctness.
 *
 * return 1 means the rebuild targets were successfully merged to existing task.
 * return 0 means these targets can not merge.
 * Other return value indicates an error.
 */
static int
rebuild_try_merge_tgts(struct ds_pool *pool, uint32_t map_ver, daos_rebuild_opc_t rebuild_op,
		       daos_epoch_t reclaim_eph, struct pool_target_id_list *tgts,
		       uint64_t delay_sec, struct rebuild_task **mergedp)
{
	struct rebuild_task *prev;
	struct rebuild_task *next;
	struct rebuild_task *merge_task;
	int                  rc;

	/* Merge the request into a neighbor of its queue position with the same operation,
	 * see rebuild_queue_merge_target().
	 *
	 * Specifically, a task isn't safe to merge to if another operation of
	 * a different type (with higher pool map version) has been scheduled
	 * after a potential merge target. Merging would cause rebuild to
	 * essentially skip the intermediary different-type step because the
	 * rebuild version is set to the task map version after rebuild is
	 * complete.
	 */
	rebuild_queue_pos(&rebuild_gst.rg_queue_list, pool->sp_uuid, map_ver, rebuild_op, &prev,
			  &next);
	/* Not into an entry of a leader term before: it is not of this queue, see dst_sched_gen. */
	merge_task =
	    rebuild_queue_merge_target_gen(prev, next, rebuild_op, pool->sp_rebuild_sched_gen);

	/* Did not find a suitable target. The task will be added to the @rg_queue_list. */
	if (merge_task == NULL)
		return 0;

	D_DEBUG(DB_REBUILD, "("DF_UUID" ver=%u) id %u merge to task %p op=%s\n",
		DP_UUID(pool->sp_uuid), map_ver, tgts->pti_ids[0].pti_id, merge_task,
		RB_OP_STR(rebuild_op));

	/* Merge the failed ranks to existing rebuild task */
	rc = pool_target_id_list_merge(&merge_task->dst_tgts, tgts);
	if (rc)
		return rc;

	if (merge_task->dst_map_ver < map_ver) {
		D_DEBUG(DB_REBUILD, "rebuild task ver %u --> %u\n",
			merge_task->dst_map_ver, map_ver);
		merge_task->dst_map_ver = map_ver;
	}

	/* So newer non-delay rebuild job arrive, mostly from other pool operation,
	 * then merge the delay rebuild targets with the new job anyway, so those
	 * delay rebuild targets will be rebuilt anyway.
	 */
	merge_task->dst_schedule_time = rebuild_queue_merge_time(merge_task, merge_task == prev,
								 daos_gettime_coarse(), delay_sec);
	merge_task->dst_reclaim_eph   = max(merge_task->dst_reclaim_eph, reclaim_eph);
	/* dst_reclaim_ver is the minimum version of all targets in the task (as set for a new task
	 * in ds_rebuild_schedule()). Merging in targets with a higher version must not raise it.
	 */
	merge_task->dst_reclaim_ver =
	    min(merge_task->dst_reclaim_ver, rebuild_task_get_min_version(pool->sp_map, tgts));
	D_PRINT("%s [%s] (" DF_UUID " ver=%u/%u) id %u\n", RB_OP_STR(rebuild_op),
		merge_task->dst_schedule_time == REBUILD_SCHED_PARKED ? "queued/delayed" : "queued",
		DP_UUID(pool->sp_uuid), map_ver, merge_task->dst_reclaim_ver,
		tgts->pti_ids[0].pti_id);

	/* Print out the current queue to the debug log */
	rebuild_debug_print_queue();

	if (mergedp != NULL)
		*mergedp = merge_task;
	return 1;
}

/* Max retries and interval (seconds) of the IV fetch in rebuild_tgt_prepare() for transient
 * errors, the total time should be less than the RPC timeout of the scan broadcast.
 */
#define REBUILD_PREPARE_RETRY_MAX  30
#define REBUILD_PREPARE_RETRY_INTV 1

/* Transient errors on rebuild start: the PS leader is still stepping up (its IV entries are
 * not valid yet) or a target is not ready (e.g. has not got the new pool map yet). They will
 * be resolved by themselves shortly, so should be retried rather than failing the rebuild.
 */
static bool
rebuild_transient_err(int error)
{
	return error == -DER_NOTLEADER || error == -DER_BUSY;
}

/*
 * Whether the rebuild of \a task reintegrates a target, by the pool map of now: any target of
 * the pool, in the list of the task or not, which rebuild_tgt_reint() tells.
 */
static bool
rebuild_task_reint(struct ds_pool *pool, struct rebuild_task *task)
{
	struct pool_target *tgts  = NULL;
	bool                reint = false;
	int                 nr;
	int                 i;

	ABT_rwlock_rdlock(pool->sp_lock);
	nr = pool_map_find_target(pool->sp_map, PO_COMP_ID_ALL, &tgts);
	for (i = 0; i < nr && !reint; i++) {
		struct pool_component *comp = &tgts[i].ta_comp;

		reint = rebuild_tgt_reint(comp->co_status == PO_COMP_ST_UP, comp->co_in_ver,
					  comp->co_fseq, comp->co_ver, task->dst_map_ver);
	}
	ABT_rwlock_unlock(pool->sp_lock);
	return reint;
}

/*
 * The scan of a strict execution was sent without an error: ranks may be granted it, see
 * rebuild_gate(). With \a kept, targets which are reintegrated kept their data and get one
 * range of epochs, up to the stable epoch of the execution: what a snapshot at or before that
 * epoch needs is not rebuilt for it. None was there when the reintegration was prepared; here
 * it is asked again, under the lock which a snapshot is created under, and that every snapshot
 * from now on is later than the epoch. A snapshot, a clock which is not past the epoch, or no
 * answer (the leader of the pool service changed): the execution is not opened and fails. Its
 * scan was sent, so the reintegration is given up and the next one is in full.
 */
static void
rebuild_leader_open(struct ds_pool *pool, struct rebuild_global_pool_tracker *rgt, bool kept)
{
	bool any = false;
	int  rc  = 0;

	if (kept) {
		/* May yield: what closes the gate meanwhile is looked at afterwards. */
		rc = ds_cont_svc_snap_any(pool->sp_uuid, rgt->rgt_stable_epoch, &any);
		if (DAOS_FAIL_CHECK(DAOS_REBUILD_OPEN_SNAP))
			any = true;
		if (rc == 0 && any)
			rc = -DER_STALE;
	}
	if (rc != 0) {
		DL_ERROR(rc,
			 DF_RB ": not opened: targets kept their data and a snapshot may need "
			       "what is before " DF_X64,
			 DP_RB_RGT(rgt), rgt->rgt_stable_epoch);
		if (rgt->rgt_status.rs_errno == 0)
			rgt->rgt_status.rs_errno = rc;
		rgt->rgt_abort = 1;
		return;
	}
	rgt->rgt_open = 1;
}

/**
 * Initiate the rebuild process, i.e. sending rebuild requests to every target
 * to find out the impacted objects.
 * 0: does not really need rebuild.
 * 1: rebuild job is started successfully.
 * < 0: failed.
 */
static int
rebuild_leader_start(struct ds_pool *pool, struct rebuild_task *task, bool stop_only, bool kept,
		     struct rebuild_global_pool_tracker **p_rgt)
{
	uint64_t        leader_term, rebuild_leader_term;
	uint32_t        leader_rank, rebuild_leader_rank;
	uint32_t	version;
	uint32_t        generation;
	bool            strict;
	int		rc;

	rc = ds_pool_svc_term_get(pool->sp_uuid, &leader_term);
	if (rc) {
		D_ERROR("Get pool service term failed: "DF_RC"\n",
			DP_RC(rc));
		return rc;
	}
	leader_rank = dss_self_rank();

	/*
	 * Whether the execution is a strict one is fixed here, for the whole execution, before
	 * a generation is taken, and is told to the ranks with the scan: the leader knows the
	 * mode of the pool. If it does not yet, nothing is sent.
	 *
	 * In a pool whose reintegration is incremental no tracker of a rank is taken over, see
	 * rebuild_tgt_scan_handler(): each time something is sent it is an execution of its
	 * own, with a generation which no other one has, see rebuild_strict_gen_next(). The
	 * bits of the term are not what makes it unique across terms: a rank refuses whatever
	 * is of a term before the highest one it knows.
	 */
	if (ds_pool_incr_state(pool) == DS_POOL_INCR_UNKNOWN)
		return -DER_AGAIN;
	strict = ds_pool_incr_state(pool) == DS_POOL_INCR_YES;
	if (strict) {
		rc =
		    rebuild_strict_gen_next(&pool->sp_rebuild_strict_gen, leader_term, &generation);
		if (rc != 0) {
			DL_ERROR(rc,
				 DF_UUID
				 ": no rebuild generation is left for this pool on "
				 "this engine: nothing is sent until the pool service leader "
				 "changes or the engine is started again",
				 DP_UUID(pool->sp_uuid));
			return rc;
		}
	} else {
		/* If this happened due to leader switch, then do not need update generation.
		 * If on the same PS leader, it retry the rebuild/reclaim on same version, should
		 * bump the generation.
		 */
		ds_rebuild_running_query_adv(pool->sp_uuid, -1, &version, NULL, &generation,
					     &rebuild_leader_rank, &rebuild_leader_term);
		if (rebuild_op_is_reclaim(task->dst_rebuild_op) || version < task->dst_map_ver ||
		    (version == task->dst_map_ver && leader_rank == rebuild_leader_rank &&
		     leader_term == rebuild_leader_term))
			generation = ++pool->sp_rebuild_gen;
	}

	/*
	 * The chain of the task was recorded by the pool service, see rebuild_task_ult(), or
	 * is the one of the task this cleanup is for. What the pool service did for it may
	 * have yielded: whether the task is still to be sent is looked at here, and from here
	 * to the scan nothing yields. The tracker is created only now: nothing could find it,
	 * to stop it or to wait for it, while it was not to be sent yet.
	 */
	if (pool->sp_stopping || rebuild_gst.rg_abort)
		return -DER_SHUTDOWN;
	/*
	 * An upgrade of a leader term before, see rebuild_task_ult(): this engine was elected
	 * again while the term and the chain of the task were asked for. It is canceled as a
	 * task which has nothing to send is: no tracker, no upgrade status, nothing queued.
	 */
	if (rebuild_queue_upgrade_stale(task, pool->sp_rebuild_sched_gen)) {
		D_INFO(DF_UUID ": %s of version %u is of schedule generation " DF_U64 ", this "
			       "engine became the pool service leader again since (" DF_U64
			       "): not sent\n",
		       DP_UUID(task->dst_pool_uuid), RB_OP_STR(task->dst_rebuild_op),
		       task->dst_map_ver, task->dst_sched_gen, pool->sp_rebuild_sched_gen);
		return 0;
	}
	if (task->dst_chain.pc_seq != 0 && task->dst_chain.pc_term != leader_term)
		return -DER_NOTLEADER;
	/* It was not to be sent when its chain would have been recorded, and is now. */
	if (!rebuild_op_is_reclaim(task->dst_rebuild_op) && !task->dst_chain_begun &&
	    rebuild_needed(pool, task->dst_map_ver, &task->dst_tgts, task->dst_rebuild_op))
		return -DER_AGAIN;

	rc = rebuild_prepare(pool, task->dst_map_ver, generation,
			     leader_term, task->dst_reclaim_eph, &task->dst_tgts,
			     task->dst_rebuild_op, p_rgt);
	if (rc <= 0)
		return rc;

	D_ASSERT(*p_rgt != NULL);
	(*p_rgt)->rgt_stop_only            = stop_only;
	(*p_rgt)->rgt_strict               = strict;
	(*p_rgt)->rgt_num_op_rb            = task->dst_num_op_rb;
	(*p_rgt)->rgt_num_op_freclaim      = task->dst_num_op_freclaim;
	(*p_rgt)->rgt_num_op_rb_fail       = task->dst_num_op_rb_fail;
	(*p_rgt)->rgt_num_op_freclaim_fail = task->dst_num_op_freclaim_fail;
	D_INFO(DF_RB "\n", DP_RB_RGT(*p_rgt));

	/* For admin stopped reintegration, FAIL_RECLAIM needs to broadcast
	 * to reint engines to cleanup space, as following rebuild start will
	 * not do pool_discard again.
	 */
	if (task->dst_stop_admin && task->dst_rebuild_op == RB_OP_FAIL_RECLAIM) {
		(*p_rgt)->rgt_include_up  = true;
		(*p_rgt)->rgt_orig_rb_ver = task->dst_retry_map_ver;
	}
	/*
	 * A pool whose reintegration mode is incremental and which is not enabled for the
	 * incremental reintegration is not reintegrated, see pool_update_handler(): the
	 * migration would keep what the targets have, and nothing removes from them what was
	 * deleted while they were excluded. A rebuild which would complete such a target,
	 * of its task or not (it was accepted before that was refused, or the mode was
	 * changed since), sends nothing. It fails as a scan which cannot be sent does: the
	 * targets which the rebuild covers are reverted.
	 */
	if (!strict && task->dst_rebuild_op == RB_OP_REBUILD && pool->sp_incr_reint &&
	    rebuild_task_reint(pool, task)) {
		rc = -DER_NOTSUPPORTED;
		DL_ERROR(rc,
			 DF_RB ": the pool is not enabled for the incremental reintegration and "
			       "its reintegration mode is incremental: not reintegrated",
			 DP_RB_RGT(*p_rgt));
		return rc;
	}

	rc = rebuild_scan_broadcast(pool, *p_rgt, &task->dst_tgts, task->dst_new_layout_version,
				    task->dst_rebuild_op);
	if (rc) {
		DL_ERROR(rc, DF_RB ": object scan failed", DP_RB_RGT(*p_rgt));
	} else {
		/*
		 * Only now may a rank be granted this execution, see rebuild_gate(): a scan
		 * which was sent with an error opens nothing, though rgt_init_scan is set.
		 */
		if ((*p_rgt)->rgt_strict && !(*p_rgt)->rgt_stop_only)
			rebuild_leader_open(pool, *p_rgt, kept);
		rc = 1;
	}

	return rc;
}

static bool
rebuild_retryable_err(int error)
{
	return (daos_crt_network_error(error) || error == -DER_TIMEDOUT || error == -DER_GRPVER ||
		error == -DER_STALE || error == -DER_VOS_PARTIAL_UPDATE ||
		error == -DER_REBUILD_DELAY || rebuild_transient_err(error));
}

/* Errors telling that this engine is not to go on with the rebuild tasks of the pool. */
static bool
rebuild_err_handover(int rc)
{
	return rc == -DER_NOTLEADER || rc == -DER_NOTREPLICA || rc == -DER_NO_SERVICE ||
	       rc == -DER_SHUTDOWN;
}

/* The rebuild was taken away from this leader. Not rgt_abort: that is also set when the
 * migration fails, which the leader still has to revert and clean up.
 */
static bool
rebuild_handed_over(struct ds_pool *pool, struct rebuild_global_pool_tracker *rgt)
{
	return rgt->rgt_leader_cancel || pool->sp_stopping || rebuild_gst.rg_abort;
}

/*
 * Whether the migration of a rebuild which is done without an error is not known to be
 * complete: a rank which was to report said that it left something out, e.g. a record whose
 * checksum is wrong, or its last report does not say, e.g. a rank of another version, or
 * one which was excluded meanwhile. Only asked in a pool whose reintegration is incremental.
 */
static bool
rebuild_incomplete(struct ds_pool *pool, struct rebuild_global_pool_tracker *rgt)
{
	bool incomplete = false;
	int  i;

	if (!rgt->rgt_strict)
		return false;
	for (i = 0; i < rgt->rgt_servers_number; i++) {
		struct rebuild_server_status *srv = &rgt->rgt_servers[i];

		bool                          unknown;

		/*
		 * A rank which was not sent the scan, see rebuild_scan_broadcast(): it took
		 * no work, and nothing is expected of it. One which was sent it is expected
		 * to report, whatever became of it since.
		 */
		unknown = !srv->cpl_final && srv->scan_sent;
		if (DAOS_FAIL_CHECK(DAOS_REBUILD_INCOMPLETE) &&
		    (daos_fail_value_get() & 0xffff) == srv->rank)
			unknown = true;
		if (!unknown && srv->incomplete == 0)
			continue;
		D_WARN(DF_RB ": rank %u: %s (%#x)\n", DP_RB_RGT(rgt), srv->rank,
		       unknown ? "no last report of what the migration left out"
			       : "the migration is not complete",
		       srv->incomplete);
		incomplete = true;
	}
	return incomplete;
}

/*
 * Whether a rebuild which did not complete gives up the reintegration of its targets which
 * kept their data. The grant of a task is not a record of its own yet: a task counts as
 * granted once its scan was sent, and which of its targets were written to is not known, so
 * a task which was granted is given up, its targets are reverted and owe a full preparation.
 * One whose scan was never sent wrote nothing.
 */
static bool
rebuild_reint_given_up(struct rebuild_task *task, struct rebuild_global_pool_tracker *rgt)
{
	if (!rgt->rgt_reint_incr || task->dst_rebuild_op != RB_OP_REBUILD)
		return false;

	return rgt->rgt_init_scan;
}

/* What became of giving up a reintegration, see rebuild_reint_give_up(). */
enum rebuild_give_up {
	/* closed and reverted, by transactions which are known to be committed */
	RB_GIVE_UP_CONFIRMED,
	/* the task was handed over, see rebuild_handed_over(): nothing is known of it here */
	RB_GIVE_UP_HANDED_OVER,
};

/* Interval (milliseconds) at which giving up a reintegration is tried again: min and max. */
#define REBUILD_GIVE_UP_RETRY_INTV     1000
#define REBUILD_GIVE_UP_RETRY_INTV_MAX 30000

/**
 * Close the rounds of the targets of \a task which kept their data, before the ranks are told
 * to stop working for it: from then on whoever leads the pool neither dispatches nor completes
 * them. Tried again until it is confirmed.
 *
 * \return	0 if closed, an error if the task was handed over, see rebuild_handed_over().
 */
static int
rebuild_reint_close(struct rebuild_task *task, struct ds_pool *pool,
		    struct rebuild_global_pool_tracker *rgt)
{
	uint64_t intv = REBUILD_GIVE_UP_RETRY_INTV;
	uint64_t slept;
	int      fails = 0;
	int      rc;

	while (1) {
		if (rebuild_handed_over(pool, rgt))
			return -DER_NOTLEADER;
		rc = ds_pool_reint_batch_close(task->dst_pool_uuid, rgt->rgt_leader_term,
					       task->dst_map_ver);
		if (rc == 0 || rebuild_err_handover(rc))
			return rc;

		fails++;
		if (fails == 1 || fails % 10 == 0)
			DL_ERROR(rc,
				 DF_RB " the reintegration is given up, its targets are not "
				       "closed, retry %d: the ranks are not told until then",
				 DP_RB_RGT(rgt), fails);
		if (!task->dst_slot_released) {
			task->dst_slot_released = true;
			rebuild_gst.rg_inflight--;
		}

		for (slept = 0; slept < intv && !rebuild_handed_over(pool, rgt);
		     slept += REBUILD_GIVE_UP_RETRY_INTV)
			dss_sleep(REBUILD_GIVE_UP_RETRY_INTV);
		intv = min(intv * 2, (uint64_t)REBUILD_GIVE_UP_RETRY_INTV_MAX);
	}
}

/**
 * Give up the reintegration of the targets of \a task which kept their data: close their
 * rounds durably, so that whoever leads the pool next neither dispatches nor completes them,
 * then revert them, which voids their windows and records that they owe a full preparation.
 *
 * Neither step is skipped, and nothing is assumed of a step which failed or whose result is
 * not known: both read the pool map and the record of the pool service in their transaction
 * and are tried again, from the close, until both are confirmed or the task is handed over.
 * Meanwhile the task stays as it is: its targets stay UP and closed, it keeps its list and
 * its bounds, no cleanup and no retry is scheduled, and no other task of the pool runs. It
 * gives back its rg_inflight slot so that other pools go on.
 */
static enum rebuild_give_up
rebuild_reint_give_up(struct rebuild_task *task, struct ds_pool *pool,
		      struct rebuild_global_pool_tracker *rgt,
		      struct pool_target_id_list *retry_tgts, uint32_t *down_ver)
{
	uint64_t intv = REBUILD_GIVE_UP_RETRY_INTV;
	uint64_t slept;
	int      fails = 0;
	/* by a transaction of this call which is known to be committed */
	bool     closed = false;
	bool     step_close;
	int      rc;

	/* An admin stop is refused from here on, see retry_rebuild_task(). */
	rgt->rgt_reverting = 1;
	while (1) {
		step_close = true;
		if (rebuild_handed_over(pool, rgt)) {
			rc = -DER_NOTLEADER;
			break;
		}
		rc = ds_pool_reint_batch_close(task->dst_pool_uuid, rgt->rgt_leader_term,
					       task->dst_map_ver);
		if (rc == 0) {
			closed     = true;
			step_close = false;
			if (rebuild_handed_over(pool, rgt))
				rc = -DER_NOTLEADER;
			else if (DAOS_FAIL_CHECK(DAOS_REBUILD_REVERT_FAIL))
				rc = -DER_NOMEM;
			else
				rc = ds_pool_rebuild_revert(task->dst_pool_uuid,
							    rgt->rgt_leader_term, task->dst_map_ver,
							    &task->dst_tgts, retry_tgts, down_ver);
		}
		if (rc == 0 || rebuild_err_handover(rc))
			break;

		fails++;
		if (fails == 1 || fails % 10 == 0)
			DL_ERROR(rc,
				 DF_RB " the reintegration is given up, its targets are not "
				       "%s, retry %d: no cleanup and no retry until then",
				 DP_RB_RGT(rgt), step_close ? "closed" : "reverted", fails);
		if (!task->dst_slot_released) {
			task->dst_slot_released = true;
			rebuild_gst.rg_inflight--;
		}

		for (slept = 0; slept < intv && !rebuild_handed_over(pool, rgt);
		     slept += REBUILD_GIVE_UP_RETRY_INTV)
			dss_sleep(REBUILD_GIVE_UP_RETRY_INTV);
		intv = min(intv * 2, (uint64_t)REBUILD_GIVE_UP_RETRY_INTV_MAX);
	}

	if (rc != 0) {
		/* Only what this call knows: whoever leads next reads the map and the record. */
		DL_INFO(rc,
			DF_RB " is handed over in term " DF_U64 ", rebuild version %u: close %s "
			      "here; revert unconfirmed",
			DP_RB_RGT(rgt), rgt->rgt_leader_term, task->dst_map_ver,
			closed ? "confirmed" : "not confirmed");
		return RB_GIVE_UP_HANDED_OVER;
	}
	return RB_GIVE_UP_CONFIRMED;
}

/**
 * Decide how a failed task is retried (\a opc), reverting the pool map if it is not retried
 * as it is.
 *
 * \return	true if the task was handed over, see rebuild_handed_over(): the caller must not
 *		schedule anything for it, neither a Fail_reclaim nor a retry.
 */
static bool
retry_rebuild_task(struct rebuild_task *task, struct ds_pool *pool,
		   struct rebuild_global_pool_tracker *rgt, daos_rebuild_opc_t *opc)
{
	struct pool_target_id_list retry_tgts = {0};
	uint32_t                   down_ver   = 0;
	int                        rc;
	int                        i;
	int                        error = rgt->rgt_status.rs_errno;
	/* The targets which kept their data may have been written to: no retry on them. */
	bool                       give_up = rebuild_reint_given_up(task, rgt);

	/* Only called if task failed. Whether to log is also based on do_map_revert argument */

	/* Do not retry if the administrator manually stopped the rebuild */
	if (rgt->rgt_stop_admin && !give_up) {
		*opc = RB_OP_NONE;
		return false;
	}

	/* retry with network error, since the pool map will be changed accordingly, so
	 * rebuild job can be fixed by the new pool map anyway.
	 */
	if (rebuild_retryable_err(error) && !give_up) {
		DL_CDEBUG(error, DLOG_ERR, DLOG_INFO, error, DF_UUID " opc %u/%u retry",
			  DP_UUID(task->dst_pool_uuid), task->dst_rebuild_op, task->dst_map_ver);
		*opc = task->dst_rebuild_op;
		return false;
	}

	/* Reclaim and exclude task needs to retry indefinitely */
	if (task->dst_rebuild_op == RB_OP_RECLAIM ||
	    task->dst_rebuild_op == RB_OP_FAIL_RECLAIM) {
		DL_CDEBUG(error, DLOG_ERR, DLOG_INFO, error, DF_UUID " opc %u/%u retry",
			  DP_UUID(task->dst_pool_uuid), task->dst_rebuild_op, task->dst_map_ver);
		*opc = task->dst_rebuild_op;
		return false;
	}

	/* Do not need retry for upgrade */
	if (task->dst_rebuild_op == RB_OP_UPGRADE) {
		DL_CDEBUG(error, DLOG_ERR, DLOG_INFO, error, DF_UUID " opc %u/%u, no need to retry",
			  DP_UUID(task->dst_pool_uuid), task->dst_rebuild_op, task->dst_map_ver);
		*opc = RB_OP_NONE;
		return false;
	}

	DL_CDEBUG(error, DLOG_ERR, DLOG_INFO, error, DF_UUID " opc %u/%u, revert pool map%s",
		  DP_UUID(task->dst_pool_uuid), task->dst_rebuild_op, task->dst_map_ver,
		  give_up ? ": an incremental reintegration which may have written is given up"
			  : "");

	/*
	 * Closed, then reverted: without both nothing is cleaned up and nothing is retried.
	 */
	if (give_up) {
		if (rebuild_reint_give_up(task, pool, rgt, &retry_tgts, &down_ver) ==
		    RB_GIVE_UP_HANDED_OVER)
			return true;
		goto reverted;
	}

	/* Revert the DRAIN and UP targets covered by the rebuild version, in the task list or
	 * not. An admin stop is refused from here on: one arriving between two tries would be
	 * acknowledged although the targets are reverted anyway.
	 */
	rgt->rgt_reverting = 1;
	for (i = 0;; i++) {
		if (rebuild_handed_over(pool, rgt)) {
			rc = -DER_NOTLEADER;
			break;
		}
		if (DAOS_FAIL_CHECK(DAOS_REBUILD_REVERT_FAIL))
			rc = -DER_NOMEM;
		else
			rc = ds_pool_rebuild_revert(task->dst_pool_uuid, rgt->rgt_leader_term,
						    task->dst_map_ver, &task->dst_tgts, &retry_tgts,
						    &down_ver);
		if (rc == 0 || rebuild_err_handover(rc) || i >= REBUILD_PREPARE_RETRY_MAX)
			break;
		DL_ERROR(rc, DF_UUID " revert pool map, retry %d", DP_UUID(task->dst_pool_uuid), i);
		dss_sleep(REBUILD_PREPARE_RETRY_INTV * 1000);
	}
	if (rebuild_err_handover(rc)) {
		DL_INFO(rc, DF_UUID " opc %u/%u is handed over, not reverted",
			DP_UUID(task->dst_pool_uuid), task->dst_rebuild_op, task->dst_map_ver);
		return true;
	}
	/* not reverted: the retry fails the same way and comes back here */
	if (rc < 0)
		D_ERROR(DF_UUID " revert pool map status: %d\n", DP_UUID(task->dst_pool_uuid), rc);

reverted:
	/* The revert returned the targets for the retry: the task list plus the DOWN targets
	 * covered by the rebuild version. Those still need a rebuild, and the retry only starts
	 * for targets of its list, see rebuild_prepare(). Not all are in the list: e.g. a
	 * target excluded while rebuild was disabled, or one reintegrated while DOWN and
	 * reverted to DOWN. Nothing else would rebuild them.
	 */
	if (retry_tgts.pti_number > 0) {
		uint32_t nr = task->dst_tgts.pti_number;

		pool_target_id_list_free(&task->dst_tgts);
		task->dst_tgts = retry_tgts;

		/* The Fail_reclaim runs at the version before the first event of the task
		 * targets, see rebuild_task_complete_schedule(), and the exclusion of an added
		 * target may be older than the events of the list. The version is from the
		 * pool map of the revert: a target excluded again since has a newer one,
		 * which belongs to a newer rebuild.
		 */
		if (down_ver > 0)
			task->dst_reclaim_ver = min(task->dst_reclaim_ver, down_ver);

		if (task->dst_tgts.pti_number > nr)
			D_INFO(DF_UUID " opc %u/%u/%u, %u DOWN targets added for the retry\n",
			       DP_UUID(task->dst_pool_uuid), task->dst_rebuild_op,
			       task->dst_map_ver, task->dst_reclaim_ver,
			       task->dst_tgts.pti_number - nr);
	}

	/* Though there might be DOWN targets in the list needs to retry anyway,
	 * NB: those drain/extend/reintegration targets have been revert to UPIN
	 * or DOWNOUT status, so during retry, rebuild job will be canceled anyway.
	 * Only those exclude targets will keep retry here.
	 */
	DL_CDEBUG(error, DLOG_ERR, DLOG_INFO, error, DF_UUID " opc %u/%u, retry.",
		  DP_UUID(task->dst_pool_uuid), task->dst_rebuild_op, task->dst_map_ver);
	*opc = RB_OP_REBUILD;
	return false;
}

/* Retry interval (milliseconds) of the completion of a rebuild in the pool map: min and max. */
#define REBUILD_FINISH_RETRY_INTV     1000
#define REBUILD_FINISH_RETRY_INTV_MAX 30000

/**
 * The migration succeeded: complete the targets in the pool map, retrying until that works.
 *
 * Meanwhile the task neither schedules its Reclaim nor fails, as the migrated data must be
 * neither reclaimed around nor discarded. It stays in rg_running_list, so no other task of the
 * pool runs, but gives back its rg_inflight slot while waiting so that other pools go on.
 *
 * \return	0 if the targets are completed; -DER_OP_CANCELED if the pool service refuses to
 *		complete them because their reintegration was given up: the task failed. Any
 *		other negative error if the task was handed over, see rebuild_handed_over():
 *		nothing must be scheduled for it then.
 */
static int
rebuild_finish_wait(struct ds_pool *pool, struct rebuild_task *task,
		    struct rebuild_global_pool_tracker *rgt, uint32_t *reclaim_ver)
{
	uint64_t intv = REBUILD_FINISH_RETRY_INTV;
	uint64_t slept;
	int      fails = 0;
	int      rc;

	while (1) {
		if (rebuild_handed_over(pool, rgt)) {
			rc = -DER_NOTLEADER;
			break;
		}

		if (rgt->rgt_finish == RB_FINISH_PAUSED) {
			uint64_t term;

			/* No finish call to detect a change of leader while paused. */
			rc = ds_pool_svc_term_get(pool->sp_uuid, &term);
			if (rebuild_err_handover(rc) || (rc == 0 && term != rgt->rgt_leader_term)) {
				rc = -DER_NOTLEADER;
				break;
			}
			dss_sleep(REBUILD_FINISH_RETRY_INTV);
			continue;
		}

		/*
		 * A strict execution is completed only if it was open, and with this it is
		 * closed for the ranks: one step, nothing yields in between. Once it is taken
		 * the completion may be tried again as often as it needs.
		 */
		if (rgt->rgt_strict && rgt->rgt_finish == RB_FINISH_NONE &&
		    rebuild_gate(rgt) != REBUILD_GATE_OPEN) {
			rc = -DER_OP_CANCELED;
			DL_ERROR(rc, DF_RB ": not completed, it was never open for its ranks",
				 DP_RB_RGT(rgt));
			break;
		}
		rgt->rgt_finish = RB_FINISH_ACTIVE;
		if (DAOS_FAIL_CHECK(DAOS_REBUILD_FINISH_FAIL))
			rc = -DER_NOMEM;
		else
			rc =
			    ds_pool_rebuild_finish(pool->sp_uuid, rgt->rgt_leader_term,
						   task->dst_map_ver, &task->dst_tgts, reclaim_ver);
		/* -DER_OP_CANCELED: a round of the targets is closed, it is not to be retried. */
		if (rc == 0 || rc == -DER_OP_CANCELED || rebuild_err_handover(rc))
			break;

		/* Keep reporting the retry while the next map update is in flight. */
		rgt->rgt_status.rs_flags |= DAOS_RSF_FINISH_RETRY;
		fails++;
		if (fails == 1 || fails % 10 == 0)
			DL_ERROR(rc,
				 DF_RB
				 " migration is done, targets not completed, retry %d; "
				 "use 'dmg pool rebuild stop --force' between attempts to pause",
				 DP_RB_RGT(rgt), fails);
		if (!task->dst_slot_released) {
			task->dst_slot_released = true;
			rebuild_gst.rg_inflight--;
		}
		/* Sleep in slices: rgt_leader_abort(), on the scan of a new leader or a pool
		 * stop, waits for this ULT.
		 */
		rgt->rgt_finish = RB_FINISH_BACKOFF;
		for (slept = 0; slept < intv && rgt->rgt_finish == RB_FINISH_BACKOFF &&
				!rebuild_handed_over(pool, rgt);
		     slept += REBUILD_FINISH_RETRY_INTV)
			dss_sleep(REBUILD_FINISH_RETRY_INTV);
		intv = min(intv * 2, (uint64_t)REBUILD_FINISH_RETRY_INTV_MAX);
	}

	rgt->rgt_status.rs_flags &= ~DAOS_RSF_FINISH_RETRY;
	if (rc == -DER_OP_CANCELED)
		DL_ERROR(rc, DF_RB " the reintegration was given up, targets not completed",
			 DP_RB_RGT(rgt));
	else if (rc != 0)
		DL_INFO(rc, DF_RB " is handed over, targets not completed", DP_RB_RGT(rgt));

	return rc;
}

static int
rebuild_schedule_from(struct rebuild_task *from, struct rebuild_task **queuedp,
		      struct ds_pool *pool, uint32_t map_ver, daos_epoch_t reclaim_eph,
		      uint32_t layout_version, struct pool_target_id_list *tgts,
		      daos_rebuild_opc_t rebuild_op, daos_rebuild_opc_t retry_rebuild_op,
		      uint32_t retry_map_ver, bool stop_admin, void *cur_taskp, uint64_t delay_sec);

static int
rebuild_task_complete_schedule(struct rebuild_task *task, struct ds_pool *pool,
			       struct rebuild_global_pool_tracker *rgt, uint32_t obj_reclaim_ver,
			       int ret)
{
	struct rebuild_task *queued    = NULL;
	uint64_t             delay_sec = 5; /* reschedule next op at now + 5 seconds time */
	daos_epoch_t         next_eph;
	int          rc  = 0;
	int          rc1 = 0;

	/* The original job is not being started correctly, let's give another chance */
	if (rgt == NULL) {
		/* ret = 0, it do not need any rebuild, only update target status */
		if (ret == 0) {
			D_INFO(DF_UUID " opc %u(%s)/%u only update tgt status: %d\n",
			       DP_UUID(task->dst_pool_uuid), task->dst_rebuild_op,
			       RB_OP_STR(task->dst_rebuild_op), task->dst_map_ver, ret);
			return 0;
		}

		rc = rebuild_schedule_from(
		    task, &queued, pool, task->dst_map_ver, task->dst_reclaim_eph,
		    task->dst_new_layout_version, &task->dst_tgts, task->dst_rebuild_op,
		    task->dst_retry_rebuild_op, task->dst_retry_map_ver, task->dst_stop_admin,
		    rebuild_op_is_reclaim(task->dst_rebuild_op) ? task : NULL /* cur_taskp */,
		    delay_sec);
		DL_CDEBUG(rc, DLOG_ERR, DLOG_INFO, rc, DF_UUID ": reschedule not-started %u(%s)",
			  DP_UUID(task->dst_pool_uuid), task->dst_rebuild_op,
			  RB_OP_STR(task->dst_rebuild_op));
		return rc;
	}

	if (task->dst_rebuild_op == RB_OP_UPGRADE) {
		rc1 = ret;

		if (rgt != NULL && rgt->rgt_status.rs_errno != 0)
			rc1 = rgt->rgt_status.rs_errno;

		rc = ds_pool_mark_upgrade_completed(pool->sp_uuid, rc1);
		DL_CDEBUG(rc, DLOG_ERR, DLOG_INFO, rc, DF_UUID ": mark upgrade complete, " DF_RC,
			  DP_UUID(task->dst_pool_uuid), DP_RC(rc1));
	}

	if (!is_rebuild_global_done(rgt) || rgt->rgt_status.rs_errno != 0) {
		daos_rebuild_opc_t         retry_opc = 0;
		enum rebuild_after_failure after;

		after =
		    rebuild_after_failure(task->dst_rebuild_op, rgt->rgt_init_scan,
					  rgt->rgt_stable_epoch, task->dst_reclaim_eph, &next_eph);

		/* If current job failed */
		if ((rgt->rgt_opc == RB_OP_REBUILD) && (rgt->rgt_status.rs_errno != 0) &&
		    (!rebuild_retryable_err(rgt->rgt_status.rs_errno) ||
		     rebuild_reint_given_up(task, rgt)))
			rgt->rgt_status.rs_state = DRS_COMPLETED;
		else
			rgt->rgt_status.rs_state = DRS_IN_PROGRESS;

		D_DEBUG(DB_REBUILD, DF_RB " rs_errno %d, rs_state %d\n", DP_RB_RGT(rgt),
			rgt->rgt_status.rs_errno, rgt->rgt_status.rs_state);

		/* reclaim or fail_reclaim failed - retry */
		if (after == RB_AFTER_CLEANUP_RETRY) {
			/* carry a stop latched during this Fail_reclaim across its retry so a
			 * later successful pass still parks the original rebuild (delay=-1)
			 */
			rc = rebuild_schedule_from(
			    task, NULL, pool, task->dst_map_ver, next_eph,
			    task->dst_new_layout_version, &task->dst_tgts, task->dst_rebuild_op,
			    task->dst_retry_rebuild_op, task->dst_retry_map_ver,
			    task->dst_stop_admin || rgt->rgt_stop_admin, task, delay_sec);
			DL_CDEBUG(rc, DLOG_ERR, DLOG_INFO, rc,
				  DF_RB ": errno " DF_RC ", schedule retry %u(%s)", DP_RB_RGT(rgt),
				  DP_RC(rgt->rgt_status.rs_errno), task->dst_rebuild_op,
				  RB_OP_STR(task->dst_rebuild_op));
			return rc;
		}

		/* Schedule fail_reclaim to clean up current op. After fail_reclaim, we may retry
		 * original. Scheduling any retry is deferred until fail_reclaim is actually done.
		 */
		if (rgt->rgt_init_scan && after != RB_AFTER_FAIL_RECLAIM)
			D_INFO(DF_RB ": no rebuild epoch, nothing to reclaim\n", DP_RB_RGT(rgt));

		if (after == RB_AFTER_FAIL_RECLAIM) {
			/* NB: dst_reclaim_ver is the minimum rebuild target version, once rebuild
			 * fails, it will be used to discard all of the previous rebuild data
			 * (reclaim - 1 see obj_reclaim()), but keep the in-flight I/O data.
			 */
			if (rgt->rgt_stop_admin) {
				/*
				 * A stop of an incremental reintegration which may have
				 * written gives it up as a failure does: its targets are
				 * reverted before the cleanup, they are not kept UP for a
				 * later start.
				 */
				if (rebuild_reint_given_up(task, rgt) &&
				    retry_rebuild_task(task, pool, rgt, &retry_opc))
					return 0;

				rc = rebuild_schedule_from(
				    task, NULL, pool, task->dst_reclaim_ver - 1 /* map_ver */,
				    next_eph, task->dst_new_layout_version, &task->dst_tgts,
				    RB_OP_FAIL_RECLAIM, task->dst_rebuild_op /* retry_rebuild_op */,
				    task->dst_map_ver /* retry_map_ver */, rgt->rgt_stop_admin,
				    task, delay_sec);
				DL_CDEBUG(rc, DLOG_ERR, DLOG_INFO, rc,
					  DF_RB ": errno " DF_RC ", schedule %u(%s)",
					  DP_RB_RGT(rgt), DP_RC(rgt->rgt_status.rs_errno),
					  RB_OP_FAIL_RECLAIM, RB_OP_STR(RB_OP_FAIL_RECLAIM));
				D_GOTO(complete, rc);
			}

			/* revert pool map and defer scheduling a retry until Fail_reclaim is done
			 */
			if (retry_rebuild_task(task, pool, rgt, &retry_opc))
				return 0;

			rc = rebuild_schedule_from(
			    task, NULL, pool, task->dst_reclaim_ver - 1 /* map_ver */, next_eph,
			    task->dst_new_layout_version, &task->dst_tgts, RB_OP_FAIL_RECLAIM,
			    retry_opc /* retry_rebuild_op */, task->dst_map_ver /* retry_map_ver */,
			    rgt->rgt_stop_admin, task, delay_sec);
			DL_CDEBUG(rc, DLOG_ERR, DLOG_INFO, rc,
				  DF_RB ": errno " DF_RC ", schedule %u(%s)", DP_RB_RGT(rgt),
				  DP_RC(rgt->rgt_status.rs_errno), RB_OP_FAIL_RECLAIM,
				  RB_OP_STR(RB_OP_FAIL_RECLAIM));
			D_GOTO(complete, rc);
		}

		/* Determine if original rebuild needs a retry, and if so revert pool map. */
		if (retry_rebuild_task(task, pool, rgt, &retry_opc))
			return 0;

		/* Schedule a retry if needed (NB: possibly deferred until after a Fail_reclaim is
		 * done) */
		if (retry_opc == RB_OP_NONE)
			D_GOTO(complete, rc);

		rc = rebuild_schedule_from(
		    task, NULL, pool, task->dst_map_ver, next_eph, task->dst_new_layout_version,
		    &task->dst_tgts, retry_opc /* rebuild_op*/, 0 /* retry_rebuild_op */,
		    0 /* retry_map_ver */, false /* stop_admin */, task, delay_sec);
		DL_CDEBUG(rc, DLOG_ERR, DLOG_INFO, rc,
			  DF_RB ": errno " DF_RC ", schedule retry of original %u(%s)",
			  DP_RB_RGT(rgt), DP_RC(rgt->rgt_status.rs_errno), retry_opc,
			  RB_OP_STR(retry_opc));
	} else if ((task->dst_rebuild_op == RB_OP_REBUILD ||
		    task->dst_rebuild_op == RB_OP_UPGRADE) &&
		   !DAOS_FAIL_CHECK(DAOS_REBUILD_NO_CLEANUP) &&
		   !(DAOS_FAIL_CHECK(DAOS_REBUILD_TASK_HOLD) && (daos_fail_value_get() & 4))) {
		/* Schedule reclaim for successful op:Rebuild
		 * (exclude/drain/reintegrate/extend/upgrade). */
		obj_reclaim_ver = obj_reclaim_ver > 0 ? obj_reclaim_ver : task->dst_map_ver;
		rc              = rebuild_schedule_from(task, &queued, pool, obj_reclaim_ver,
							rgt->rgt_reclaim_epoch, task->dst_new_layout_version,
							&task->dst_tgts, RB_OP_RECLAIM,
							RB_OP_NONE /* retry_rebuild_op */, 0 /* retry_map_ver */,
							false /* stop_admin */, task, delay_sec);
		DL_CDEBUG(rc, DLOG_ERR, DLOG_INFO, rc, DF_RB ": errno " DF_RC ", schedule %u(%s)",
			  DP_RB_RGT(rgt), DP_RC(rgt->rgt_status.rs_errno), RB_OP_RECLAIM,
			  RB_OP_STR(RB_OP_RECLAIM));
		/*
		 * "Done, its cleanup follows" once the cleanup is queued. None is for a task
		 * of a schedule generation before, see rebuild_queue_sched_from(): nothing
		 * would ever end that state, it is "completed". A cleanup which could not be
		 * queued because of an error is not that: see rebuild_done_state().
		 */
		rgt->rgt_status.rs_state = rebuild_done_state(queued != NULL, rc);
	}

complete:
	/*
	 * The cleanup of a chain is done, here, without an error, a stop or a hand-over: the
	 * chain is over, and what it left is what a rebuild and its cleanup leave. A chain
	 * which the administrator stopped is not: the stop is on the task of its failure
	 * cleanup, whose tracker is a new one. In every other case the marker of the chain
	 * stays, and the pool service puts the whole pool in debt for it before it trusts a
	 * target again, see ds_pool_rebuild_chain_begin().
	 */
	if (rebuild_op_is_reclaim(task->dst_rebuild_op) && task->dst_chain.pc_seq != 0 &&
	    is_rebuild_global_done(rgt) && rgt->rgt_status.rs_errno == 0 && !rgt->rgt_abort &&
	    !task->dst_stop_admin && !rgt->rgt_stop_admin && !rebuild_handed_over(pool, rgt)) {
		int rc2;

		rc2 = ds_pool_rebuild_chain_end(task->dst_pool_uuid, rgt->rgt_leader_term,
						&task->dst_chain);
		if (rc2 != 0)
			DL_WARN(rc2, DF_RB ": the rebuild chain is done, its marker is not removed",
				DP_RB_RGT(rgt));
	}

	/* Update the rebuild complete status for pool query */
	if (task->dst_rebuild_op != RB_OP_FAIL_RECLAIM) {
		/* update pool query rebuild status: original job is done.
		 * if op:Reclaim scheduled --> DRS_IN_PROGRESS, otherwise DRS_COMPLETED
		 */
		rc1 = rebuild_status_completed_update(task->dst_pool_uuid, &rgt->rgt_status);
		DL_CDEBUG(rc1, DLOG_ERR, DLOG_INFO, rc1, DF_RB ": updated, state %d errno " DF_RC,
			  DP_RB_RGT(rgt), rgt->rgt_status.rs_state,
			  DP_RC(rgt->rgt_status.rs_errno));
	} else if (task->dst_rebuild_op == RB_OP_FAIL_RECLAIM &&
		   (task->dst_stop_admin || rgt->rgt_stop_admin)) {
		/* update pool query rebuild status: either the original job was stopped,
		 * or a stop command was received during Fail_reclaim */
		if (rgt->rgt_stop_admin)
			D_INFO(DF_RB ": stop received during Fail_reclaim, change errno=%d to %d\n",
			       DP_RB_RGT(rgt), rgt->rgt_status.rs_errno, -DER_OP_CANCELED);

		rgt->rgt_status.rs_errno = -DER_OP_CANCELED;
		rgt->rgt_status.rs_state = DRS_NOT_STARTED;
		rc1                      = rebuild_status_completed_update_partial(
                    task->dst_pool_uuid, rgt->rgt_status.rs_state, rgt->rgt_status.rs_errno);
		DL_CDEBUG(rc1, DLOG_ERR, DLOG_INFO, rc1, DF_RB ": updated, state %d errno " DF_RC,
			  DP_RB_RGT(rgt), rgt->rgt_status.rs_state,
			  DP_RC(rgt->rgt_status.rs_errno));

		/* re-schedule the stopped original rebuild task with delay -1, to be merged with
		 * following rebuild task, to avoid losing the task->dst_tgts.
		 */
		if (task->dst_retry_rebuild_op == RB_OP_REBUILD) {
			rc = rebuild_schedule_from(
			    task, NULL, pool, task->dst_retry_map_ver, rgt->rgt_reclaim_epoch,
			    task->dst_new_layout_version, &task->dst_tgts,
			    task->dst_retry_rebuild_op, RB_OP_NONE /* retry_rebuild_op */,
			    0 /* retry_map_ver */, false /* stop_admin */, task,
			    -1 /* delay_sec */);
			DL_CDEBUG(rc, DLOG_ERR, DLOG_INFO, rc,
				  DF_RB ": errno " DF_RC ", schedule retry %u(%s) with delay -1",
				  DP_RB_RGT(rgt), DP_RC(rgt->rgt_status.rs_errno),
				  task->dst_retry_rebuild_op,
				  RB_OP_STR(task->dst_retry_rebuild_op));
		}
	} else if ((task->dst_rebuild_op == RB_OP_FAIL_RECLAIM) &&
		   (task->dst_retry_rebuild_op != RB_OP_NONE)) {
		/* Fail_reclaim done (and a stop command wasn't received during) - retry rebuild. */
		rc1 = rebuild_schedule_from(
		    task, NULL, pool, task->dst_retry_map_ver, rgt->rgt_reclaim_epoch,
		    task->dst_new_layout_version, &task->dst_tgts, task->dst_retry_rebuild_op,
		    RB_OP_NONE /* retry_rebuild_op */, 0 /* retry_map_ver */,
		    false /* stop_admin */, task, delay_sec);
		DL_CDEBUG(rc1, DLOG_ERR, DLOG_INFO, rc,
			  DF_RB ": errno " DF_RC ", schedule retry %u(%s)", DP_RB_RGT(rgt),
			  DP_RC(rgt->rgt_status.rs_errno), task->dst_retry_rebuild_op,
			  RB_OP_STR(task->dst_retry_rebuild_op));
	}

	if ((rc1 != 0) && (rc == 0))
		rc = rc1;
	return rc;
}

/*
 * Nothing of \a task was sent to a rank: its chain, if it began one, is over. If that
 * cannot be recorded the marker stays, and the pool is put in debt for it later.
 */
static void
rebuild_chain_unsent(struct rebuild_task *task, uint64_t term)
{
	int rc;

	if (rebuild_op_is_reclaim(task->dst_rebuild_op) || task->dst_chain.pc_seq == 0)
		return;
	rc = ds_pool_rebuild_chain_end(task->dst_pool_uuid, term, &task->dst_chain);
	if (rc != 0)
		DL_WARN(rc, DF_UUID ": %s of version %u was not sent, its marker is not removed",
			DP_UUID(task->dst_pool_uuid), RB_OP_STR(task->dst_rebuild_op),
			task->dst_map_ver);
	memset(&task->dst_chain, 0, sizeof(task->dst_chain));
}

/*
 * Before a cleanup is sent: the marker of the pool service is still the chain it belongs
 * to. If another chain was recorded since, or the pool was put in debt for this one, the
 * cleanup does not run: what it was for is a debt already. The rebuild which a failure
 * cleanup was to be followed by is still scheduled; it is a chain of its own.
 *
 * \return	0 if it is to be sent, 1 if not, an error if it is not known.
 */
static int
rebuild_cleanup_check(struct rebuild_task *task, struct ds_pool *pool)
{
	uint64_t term;
	bool     current;
	int      rc;

	if (!rebuild_op_is_reclaim(task->dst_rebuild_op) || task->dst_chain.pc_seq == 0)
		return 0;
	rc = ds_pool_svc_term_get(task->dst_pool_uuid, &term);
	if (rc == 0)
		rc = ds_pool_rebuild_chain_current(task->dst_pool_uuid, term, &task->dst_chain,
						   &current);
	if (rc != 0 || current)
		return rc;

	D_INFO(DF_UUID ": %s of version %u is not sent: the rebuild chain " DF_U64 "/" DF_U64
		       " is not the one which is recorded\n",
	       DP_UUID(task->dst_pool_uuid), RB_OP_STR(task->dst_rebuild_op), task->dst_map_ver,
	       task->dst_chain.pc_term, task->dst_chain.pc_seq);
	/* The rebuild it was the cleanup of said "done, its cleanup follows". */
	if (task->dst_rebuild_op == RB_OP_RECLAIM)
		rebuild_status_cleanup_gone(task->dst_pool_uuid, task->dst_parent_ver);
	if (task->dst_rebuild_op == RB_OP_FAIL_RECLAIM &&
	    task->dst_retry_rebuild_op != RB_OP_NONE) {
		rc = rebuild_schedule_from(task, NULL, pool, task->dst_retry_map_ver,
					   task->dst_reclaim_eph, task->dst_new_layout_version,
					   &task->dst_tgts, task->dst_retry_rebuild_op, RB_OP_NONE,
					   0 /* retry_map_ver */, false /* stop_admin */, task,
					   task->dst_stop_admin ? -1 : 5 /* delay_sec */);
		if (rc != 0)
			return rc;
	}
	return 1;
}

static void
rebuild_task_ult(void *arg)
{
	struct rebuild_task			*task = arg;
	struct ds_pool				*pool;
	uint32_t				map_dist_ver = 0;
	struct rebuild_global_pool_tracker	*rgt = NULL;
	d_rank_t				myrank;
	uint64_t                                 cur_ts          = 0;
	uint32_t                                 obj_reclaim_ver = 0;
	struct ds_pool_reint_batch               batch           = {0};
	uint64_t                                 term            = 0;
	bool                                     give_up         = false;
	int                                      sched_rc;
	int					rc;

	/* For the tests: a task which runs and has not recorded anything yet. */
	while (DAOS_FAIL_CHECK(DAOS_REBUILD_TASK_HOLD) &&
	       (!(daos_fail_value_get() & 2) || rebuild_op_is_reclaim(task->dst_rebuild_op)))
		dss_sleep(500);

	cur_ts = daos_gettime_coarse();
	/* rebuild_ults() prevents dequeuing the task until schedule time is reached. */
	D_ASSERT(task->dst_schedule_time != (uint64_t)-1);
	D_ASSERT(cur_ts >= task->dst_schedule_time);

	rc = ds_pool_lookup(task->dst_pool_uuid, &pool);
	if (pool == NULL) {
		D_ERROR(DF_UUID": failed to look up pool: %d\n",
			DP_UUID(task->dst_pool_uuid), rc);
		D_GOTO(out_task, rc = -DER_NONEXIST);
	}

	rc = ds_cont_svc_refresh_agg_eph(task->dst_pool_uuid);
	if (rc) {
		D_ERROR(DF_UUID ": ds_cont_svc_refresh_agg_eph failed, " DF_RC "\n",
			DP_UUID(task->dst_pool_uuid), DP_RC(rc));
		goto out_pool;
	}

	while (1) {
		/* Check if the leader pool map has been synced to all other targets
		 * to avoid -DER_GRP error.
		 */
		rc = ds_pool_svc_query_map_dist(task->dst_pool_uuid, &map_dist_ver, NULL);
		if (rc) {
			DL_ERROR(rc, DF_UUID ": failed to get pool map distribution version",
				 DP_UUID(task->dst_pool_uuid));
			D_GOTO(out_pool, rc);
		}

		D_DEBUG(DB_REBUILD, "map_dist_ver %u map ver %u\n", map_dist_ver,
			task->dst_map_ver);

		if (pool->sp_stopping)
			D_GOTO(out_pool, rc = -DER_SHUTDOWN);

		if (pool->sp_map_version <= map_dist_ver)
			break;

		dss_sleep(1000);
	}

	/*
	 * An upgrade which left the queue in a leader term before, and waited until this
	 * engine led again: it is not of this term, which made its own from the upgrade
	 * status of the pool. Nothing is sent, and no upgrade status is stored for it.
	 */
	if (rebuild_queue_upgrade_stale(task, pool->sp_rebuild_sched_gen)) {
		D_INFO(DF_UUID ": %s of version %u is of schedule generation " DF_U64 ", this "
			       "engine became the pool service leader again since (" DF_U64
			       "): not sent\n",
		       DP_UUID(task->dst_pool_uuid), RB_OP_STR(task->dst_rebuild_op),
		       task->dst_map_ver, task->dst_sched_gen, pool->sp_rebuild_sched_gen);
		D_GOTO(out_pool, rc = 0);
	}

	rc = crt_group_rank(pool->sp_group, &myrank);
	D_ASSERT(rc == 0);
	rc = rebuild_notify_ras_start(&task->dst_pool_uuid, task->dst_map_ver,
				      RB_OP_STR(task->dst_rebuild_op));
	if (rc)
		D_ERROR(DF_UUID": failed to send RAS event\n",
			DP_UUID(task->dst_pool_uuid));

	/*
	 * A batch of targets which kept their data is dispatched once, by the leader term
	 * which committed its reintegration, and only if nothing of an earlier reintegration
	 * is in it. In any other case nothing vouches for what the targets got meanwhile: the
	 * reintegration is given up. The right to dispatch is taken before anything is sent.
	 *
	 * Before that, and before the task has a tracker which a stop or an abort could find,
	 * the pool service records the chain of the task. If it finds the chain before not
	 * ended cleanly it puts the whole pool in debt: a batch which was prepared before
	 * that kept data which is not trusted anymore, and is given up as well. Not for a
	 * task which has nothing to send, e.g. because its targets were excluded again: it
	 * is no chain, and must not put the pool in debt for the one before.
	 */
	if (rebuild_op_is_reclaim(task->dst_rebuild_op)) {
		rc = rebuild_cleanup_check(task, pool);
		if (rc > 0)
			D_GOTO(output, rc = 0);
		if (rc != 0)
			D_GOTO(try_reschedule, rc);
	} else if (rebuild_needed(pool, task->dst_map_ver, &task->dst_tgts, task->dst_rebuild_op)) {
		bool distrusted = false;

		rc = ds_pool_svc_term_get(task->dst_pool_uuid, &term);
		if (rc == 0)
			rc = ds_pool_rebuild_chain_begin(task->dst_pool_uuid, term,
							 task->dst_rebuild_op, task->dst_map_ver,
							 &task->dst_chain, &distrusted);
		if (rc == 0)
			task->dst_chain_begun = true;
		if (rc == 0 && task->dst_rebuild_op == RB_OP_REBUILD)
			rc = ds_pool_reint_batch_claim(task->dst_pool_uuid, term, task->dst_map_ver,
						       &batch);
		if (rc == 0 && batch.rb_incr &&
		    (!batch.rb_fresh || batch.rb_closed || distrusted)) {
			D_INFO(DF_UUID ": ver %u: the incremental reintegration is not started by "
				       "this leader%s%s: it is given up\n",
			       DP_UUID(task->dst_pool_uuid), task->dst_map_ver,
			       batch.rb_closed ? ", and is closed" : "",
			       distrusted ? ", the pool was put in debt" : "");
			give_up = true;
			rc =
			    ds_pool_reint_batch_close(task->dst_pool_uuid, term, task->dst_map_ver);
		}
		if (rc != 0) {
			/* Not dispatched: looked at again when the task is tried again. */
			DL_ERROR(rc,
				 DF_UUID ": the rebuild chain is not recorded, or the batch "
					 "being reintegrated is not looked at: nothing is sent",
				 DP_UUID(task->dst_pool_uuid));
			rebuild_chain_unsent(task, term);
			D_GOTO(try_reschedule, rc);
		}
	}

	rc = rebuild_leader_start(pool, task, give_up, batch.rb_incr && !give_up, &rgt);
	if (rgt == NULL || !rgt->rgt_init_scan)
		rebuild_chain_unsent(task, term);
	if (rc == 0) {
		D_PRINT("%s [canceled] (pool "DF_UUID" ver=%u/%u)\n",
			RB_OP_STR(task->dst_rebuild_op), DP_UUID(task->dst_pool_uuid),
			task->dst_map_ver, task->dst_reclaim_ver);
		D_GOTO(output, rc);
	}

	/* Whatever becomes of the scan: once a rank may have got it, there is no retry. */
	if (rgt != NULL && batch.rb_incr) {
		rgt->rgt_reint_incr = 1;
		/* The term the batch was claimed for is not the one which sends it. */
		if (rgt->rgt_leader_term != term && !give_up) {
			D_INFO(DF_RB ": the batch was claimed in term " DF_U64 ": the incremental "
				     "reintegration is given up\n",
			       DP_RB_RGT(rgt), term);
			give_up = true;
		}
	}

	if (rgt)
		D_PRINT(DF_RB " [started] reclaim_ver=%u\n", DP_RB_RGT(rgt), task->dst_reclaim_ver);
	else
		D_PRINT("%s [started] (pool " DF_UUID " ver=%u/%u)\n",
			RB_OP_STR(task->dst_rebuild_op), DP_UUID(task->dst_pool_uuid),
			task->dst_map_ver, task->dst_reclaim_ver);

	if (rc < 0) {
		if (rc == -DER_NOTLEADER &&
		    pool->sp_iv_ns->iv_master_rank != (d_rank_t)(-1) &&
		    pool->sp_iv_ns->iv_master_rank != myrank) {
			/* If it is not leader, the new leader will step up
			 * restart rebuild anyway, so do not need reschedule
			 * rebuild on this node anymore.
			 */
			D_DEBUG(DB_REBUILD, "pool "DF_UUID" ver/master %u/%u rebuild is"
				" canceled.\n", DP_UUID(task->dst_pool_uuid),
				task->dst_map_ver, pool->sp_iv_ns->iv_master_rank);
			rc = 0;
			D_PRINT("%s [canceled] (pool "DF_UUID" ver=%u"
				" status="DF_RC")\n",
				DP_UUID(task->dst_pool_uuid),
				RB_OP_STR(task->dst_rebuild_op),
				task->dst_map_ver, DP_RC(rc));
			D_GOTO(output, rc);
		}

		D_PRINT("%s [failed] (pool "DF_UUID" ver=%u status="DF_RC")\n",
			RB_OP_STR(task->dst_rebuild_op),
			DP_UUID(task->dst_pool_uuid), task->dst_map_ver,
			DP_RC(rc));

		D_DEBUG(DB_REBUILD, ""DF_UUID" (ver=%u) rebuild failed: "DF_RC"\n",
			DP_UUID(task->dst_pool_uuid), task->dst_map_ver, DP_RC(rc));
		if (rgt) {
			rgt->rgt_abort = 1;
			rgt->rgt_status.rs_errno = rc;
			D_GOTO(done, rc);
		} else {
			D_GOTO(try_reschedule, rc);
		}
	}

	if (give_up) {
		/*
		 * What was sent was only the notice to stop, for the ranks which still work
		 * for the leader before: nothing was started for this one.
		 */
		rgt->rgt_abort           = 1;
		rgt->rgt_status.rs_errno = -DER_STALE;
		D_GOTO(done, rc = -DER_STALE);
	}

	rc = 0;
	/* Start leader tracking ULT to wait until rebuild finished */
	rebuild_leader_status_check(pool, task->dst_rebuild_op, rgt);
done:
	D_ASSERT(rgt != NULL);
	/*
	 * Done without an error, and not known to be complete: the chain of the rebuild does
	 * not end cleanly, whatever its cleanup does, so the whole pool is in debt; a
	 * reintegration which kept the data of its targets is not completed, it goes the way
	 * of one which failed, and is reverted. Other targets are completed as they always
	 * were.
	 */
	if (task->dst_rebuild_op == RB_OP_REBUILD && is_rebuild_global_done(rgt) &&
	    rgt->rgt_status.rs_errno == 0 && rebuild_incomplete(pool, rgt)) {
		int rc2;

		/*
		 * From here on the chain of this task vouches for nothing: it does not count
		 * as alive anymore, see ds_rebuild_chain_alive(), so whoever would trust a
		 * target finds a chain which nothing ends. Its marker is consumed, and the
		 * debt recorded, at once and together. If that fails the marker stays, and
		 * the rebuild is not completed either: it goes the way of one which failed,
		 * and the pool is put in debt for the marker when the next chain begins.
		 */
		task->dst_incomplete = true;
		if (DAOS_FAIL_CHECK(DAOS_REBUILD_INCOMPLETE) && (daos_fail_value_get() & 0x10000))
			rc2 = -DER_NOSPACE;
		else
			rc2 = ds_pool_rebuild_chain_debt(task->dst_pool_uuid, rgt->rgt_leader_term,
							 &task->dst_chain);
		if (rc2 != 0) {
			DL_ERROR(rc2,
				 DF_RB ": the debt of the pool is not recorded, the rebuild "
				       "is not completed",
				 DP_RB_RGT(rgt));
			rgt->rgt_abort           = 1;
			rgt->rgt_status.rs_errno = rc2;
			rc                       = rc2;
		} else if (rgt->rgt_reint_incr) {
			rgt->rgt_abort           = 1;
			rgt->rgt_status.rs_errno = -DER_STALE;
			rc                       = -DER_STALE;
		}
	}
	if (!is_rebuild_global_done(rgt)) {
		D_DEBUG(DB_REBUILD, DF_RB " rebuild is not done: " DF_RC "\n", DP_RB_RGT(rgt),
			DP_RC(rgt->rgt_status.rs_errno));

		if (rgt->rgt_abort && rgt->rgt_stop_admin) {
			/* Administrator asked to stop rebuild. Notify engines with
			 * rebuild_leader_status_notify().
			 */
			D_INFO(DF_RB ": stop rebuild due to admin command\n", DP_RB_RGT(rgt));
		} else if (rgt->rgt_abort && rgt->rgt_status.rs_errno == 0) {
			/* If the leader rebuild is aborted due to a leader change, then do not
			 * abort the real rebuild(scan/pull ults), because the new leader will
			 * resend the scan requests, which will then become the new leader to track
			 * the rebuild.
			 */
			D_DEBUG(DB_REBUILD, DF_RB " Only stop the leader\n", DP_RB_RGT(rgt));
			D_GOTO(out_pool, rc);
		}
	} else if (rgt->rgt_status.rs_errno == 0) {
		if (task->dst_tgts.pti_number <= 0 || task->dst_rebuild_op == RB_OP_UPGRADE)
			goto iv_stop;

		/* Complete the targets covered by the rebuild version, in the task list or
		 * not, and the DOWN and DRAIN targets of the list.
		 */
		if (task->dst_rebuild_op == RB_OP_REBUILD) {
			rc = rebuild_finish_wait(pool, task, rgt, &obj_reclaim_ver);
			if (rc == -DER_OP_CANCELED) {
				/*
				 * The migration is done, but for a reintegration which was
				 * given up meanwhile: it is not completed, it goes the way
				 * of one which failed, and is reverted.
				 */
				rgt->rgt_reint_incr      = 1;
				rgt->rgt_abort           = 1;
				rgt->rgt_status.rs_errno = -DER_STALE;
				rc                       = -DER_STALE;
				goto iv_stop;
			}
			if (rc != 0)
				D_GOTO(out_pool, rc);
		}
		DL_INFO(rc, DF_RB " finish rebuild %d", DP_RB_RGT(rgt),
			task->dst_tgts.pti_ids[0].pti_id);
	}
iv_stop:
	/* NB: even if there are failures, the leader should notify other engines to abort rebuild
	 */
	if (rgt && rgt->rgt_init_scan) {
		struct rebuild_tgt_pool_tracker *local_rpt;

		if (myrank != pool->sp_iv_ns->iv_master_rank) {
			/* If master has been changed, then let's skip
			 * iv sync, and the new leader will take over
			 * the rebuild process anyway.
			 */
			D_DEBUG(DB_REBUILD, DF_RB " rank %u != master %u\n", DP_RB_RGT(rgt), myrank,
				pool->sp_iv_ns->iv_master_rank);
			D_GOTO(try_reschedule, rc);
		}

		/*
		 * A reintegration which is going to be given up is closed first: a rank
		 * which stops is no reason for anybody to dispatch or complete it again.
		 */
		if ((rgt->rgt_status.rs_errno != 0 || !is_rebuild_global_done(rgt)) &&
		    rebuild_reint_given_up(task, rgt)) {
			/*
			 * The give-up is decided: no stop of the administrator is accepted
			 * from here on, however long the close takes. One which was
			 * accepted before stays.
			 */
			rgt->rgt_reverting = 1;
			if (rebuild_reint_close(task, pool, rgt) != 0)
				D_GOTO(try_reschedule, rc);
		}

		rebuild_leader_status_notify(rgt, pool, task->dst_rebuild_op, myrank);

		local_rpt = rpt_lookup(pool->sp_uuid, task->dst_rebuild_op, rgt->rgt_rebuild_ver,
				       rgt->rgt_rebuild_gen);
		if (local_rpt) {
			local_rpt->rt_abort = 1;
			D_INFO(DF_RB " set rt_abort", DP_RB_RPT(local_rpt));
			rpt_put(local_rpt);
		}
	}

try_reschedule:
	sched_rc = rebuild_task_complete_schedule(task, pool, rgt, obj_reclaim_ver, rc);
	if (sched_rc != 0)
		DL_ERROR(sched_rc,
			 DF_UUID ": %s of version %u: completion or follow-up scheduling failed",
			 DP_UUID(task->dst_pool_uuid), RB_OP_STR(task->dst_rebuild_op),
			 task->dst_map_ver);
output:
	rc = rebuild_notify_ras_end(&task->dst_pool_uuid, task->dst_map_ver,
				    RB_OP_STR(task->dst_rebuild_op),
				    rc);
	if (rc)
		D_ERROR(DF_UUID": failed to send RAS event\n",
			DP_UUID(task->dst_pool_uuid));

out_pool:
	ds_pool_put(pool);
	if (rgt) {
		ABT_mutex_lock(rgt->rgt_lock);
		ABT_cond_signal(rgt->rgt_done_cond);
		ABT_mutex_unlock(rgt->rgt_lock);
		rgt_put(rgt);
	}

out_task:
	if (!task->dst_slot_released)
		rebuild_gst.rg_inflight--;
	rebuild_task_destroy(task);

	return;
}

bool
pool_is_rebuilding(uuid_t pool_uuid)
{
	struct rebuild_task *task;

	d_list_for_each_entry(task, &rebuild_gst.rg_running_list, dst_list) {
		if (uuid_compare(task->dst_pool_uuid, pool_uuid) == 0)
			return true;
	}
	return false;
}

/**
 * Whether a rebuild task of the pool, of any operation, is queued or running on this pool
 * service leader. To be called on the system xstream.
 */
bool
ds_rebuild_pool_busy(uuid_t pool_uuid)
{
	struct rebuild_task *task;

	d_list_for_each_entry(task, &rebuild_gst.rg_queue_list, dst_list) {
		if (uuid_compare(task->dst_pool_uuid, pool_uuid) == 0)
			return true;
	}

	return pool_is_rebuilding(pool_uuid);
}

/**
 * Whether work of a rebuild of the pool is going on or is going to start by itself on this
 * pool service leader: a task runs, or one is queued which is not parked. A parked task
 * waits for the administrator, or for a request to be merged with. To be called on the
 * system xstream.
 */
bool
ds_rebuild_pool_working(uuid_t pool_uuid)
{
	struct rebuild_task *task;

	d_list_for_each_entry(task, &rebuild_gst.rg_queue_list, dst_list) {
		if (uuid_compare(task->dst_pool_uuid, pool_uuid) == 0 &&
		    task->dst_schedule_time != REBUILD_SCHED_PARKED)
			return true;
	}

	return pool_is_rebuilding(pool_uuid);
}

/**
 * Whether the rebuild chain \a term / \a seq of the pool still has, on this leader, who
 * ends it: the task which runs is of it, or a cleanup of it is queued. A task which runs and
 * has not recorded its chain, or is of another one, says nothing about it; and one which was
 * decided to be not known to be complete does not end its chain anymore. To be called on
 * the system xstream.
 */
bool
ds_rebuild_chain_alive(uuid_t pool_uuid, uint64_t term, uint64_t seq)
{
	struct rebuild_task *task;

	d_list_for_each_entry(task, &rebuild_gst.rg_running_list, dst_list) {
		if (uuid_compare(task->dst_pool_uuid, pool_uuid) == 0 && !task->dst_incomplete &&
		    task->dst_chain.pc_term == term && task->dst_chain.pc_seq == seq)
			return true;
	}
	d_list_for_each_entry(task, &rebuild_gst.rg_queue_list, dst_list) {
		if (uuid_compare(task->dst_pool_uuid, pool_uuid) == 0 && !task->dst_incomplete &&
		    rebuild_op_is_reclaim(task->dst_rebuild_op) &&
		    task->dst_chain.pc_term == term && task->dst_chain.pc_seq == seq)
			return true;
	}
	return false;
}

/**
 * Whether the rebuild task of the pool which runs waits for the administrator to start the
 * rebuild again. To be called on the system xstream.
 */
bool
ds_rebuild_pool_paused(uuid_t pool_uuid)
{
	struct rebuild_global_pool_tracker *rgt;
	bool                                paused;

	rgt = rebuild_global_pool_tracker_lookup(pool_uuid, -1 /* ver */, -1 /* gen */);
	if (rgt == NULL)
		return false;
	paused = rgt->rgt_finish == RB_FINISH_PAUSED;
	rgt_put(rgt);
	return paused;
}

/**
 * Whether work of a rebuild of the pool which was sent to the ranks is not over: a task
 * runs, or a cleanup of one which ran is queued. A rebuild which is queued, or waits for
 * the administrator after a stop, was not sent: it is recorded as a chain of its own when
 * it is. To be called on the system xstream.
 */
bool
ds_rebuild_pool_dispatched(uuid_t pool_uuid)
{
	struct rebuild_task *task;

	d_list_for_each_entry(task, &rebuild_gst.rg_queue_list, dst_list) {
		if (uuid_compare(task->dst_pool_uuid, pool_uuid) == 0 &&
		    (task->dst_rebuild_op == RB_OP_RECLAIM ||
		     task->dst_rebuild_op == RB_OP_FAIL_RECLAIM))
			return true;
	}

	return pool_is_rebuilding(pool_uuid);
}

#define REBUILD_MAX_INFLIGHT	10

static void
rebuild_ults(void *arg)
{
	struct rebuild_task *task;
	struct rebuild_task *task_tmp;
	int		    rc;

	D_INFO("starting\n");

	while (DAOS_FAIL_CHECK(DAOS_REBUILD_HANG))
		ABT_thread_yield();

	while (!d_list_empty(&rebuild_gst.rg_queue_list) ||
	       !d_list_empty(&rebuild_gst.rg_running_list)) {
		if (rebuild_gst.rg_abort) {
			D_INFO("abort rebuilds\n");
			break;
		}

		if (d_list_empty(&rebuild_gst.rg_queue_list) ||
		    rebuild_gst.rg_inflight >= REBUILD_MAX_INFLIGHT) {
			D_INFO("in-flight rebuild %u - going to sleep for 5 seconds\n",
			       rebuild_gst.rg_inflight);
			dss_sleep(5000);
			continue;
		}

		task = d_list_entry(rebuild_gst.rg_queue_list.next, struct rebuild_task, dst_list);
		while (&rebuild_gst.rg_queue_list != &task->dst_list) {
			/* If a pool is currently handling a rebuild, wait for it to finish.
			 * Skip this pool now if its rebuild task is scheduled for later
			 * (allow for merging of other tasks into this one in ds_rebuild_schedule().
			 */
			if (pool_is_rebuilding(task->dst_pool_uuid) ||
			    task->dst_schedule_time == (uint64_t)-1 ||
			    (daos_gettime_coarse() < task->dst_schedule_time)) {
				struct rebuild_task *head_task = task;

				/* jump to next pool */
				while(uuid_compare(head_task->dst_pool_uuid,
						   task->dst_pool_uuid) == 0 &&
				      &task->dst_list != &rebuild_gst.rg_queue_list) {
					task = d_list_entry(task->dst_list.next,
							    struct rebuild_task, dst_list);
				}
				continue;
			}

			task_tmp = d_list_entry(task->dst_list.next, struct rebuild_task,
						dst_list);
			rc = dss_ult_create(rebuild_task_ult, task,
					    DSS_XS_SELF, 0, DSS_DEEP_STACK_SZ, NULL);
			if (rc == 0) {
				rebuild_gst.rg_inflight++;
				/* TODO: This needs to be expanded to select the
				 * highest-priority task based on rebuild op,
				 * rather than just the next one in queue
				 */
				d_list_move(&task->dst_list, &rebuild_gst.rg_running_list);
				task = task_tmp;
			} else {
				D_ERROR(DF_UUID" create ult failed: "DF_RC"\n",
					DP_UUID(task->dst_pool_uuid), DP_RC(rc));
				break; /* retry later */
			}

		}
		dss_sleep(0);
	}

	/* If there are still rebuild task in queue and running list, then
	 * it is forced abort, let's delete the queue_list task, but leave
	 * the running task there, either the new leader will tell these
	 * running rebuild to update their leader or just abort the rebuild
	 * task.
	 */
	d_list_for_each_entry_safe(task, task_tmp, &rebuild_gst.rg_queue_list,
				   dst_list)
		rebuild_task_destroy(task);

	ABT_mutex_lock(rebuild_gst.rg_lock);
	ABT_cond_signal(rebuild_gst.rg_stop_cond);
	rebuild_gst.rg_rebuild_running = 0;
	ABT_mutex_unlock(rebuild_gst.rg_lock);
	D_INFO("exiting\n");
}

void
ds_rebuild_abort(uuid_t pool_uuid, unsigned int ver, unsigned int gen, uint64_t term)
{
	struct rebuild_tgt_pool_tracker *rpt;

	rebuild_leader_abort(pool_uuid, ver, gen, term);

	/* Only stream 0 will access the list */
	while(1) {
		bool aborted = true;

		d_list_for_each_entry(rpt, &rebuild_gst.rg_tgt_tracker_list, rt_list) {
			if (uuid_compare(rpt->rt_pool_uuid, pool_uuid) == 0 &&
			    (ver == (unsigned int)(-1) || rpt->rt_rebuild_ver == ver) &&
			    (gen == (unsigned int)(-1) || rpt->rt_rebuild_gen == gen) &&
			    (term == (uint64_t)(-1) || rpt->rt_leader_term == term)) {
				D_INFO(DF_RB " try abort rpt %p\n", DP_RB_RPT(rpt), rpt);
				rpt->rt_abort = 1;
				aborted       = false;
			}
		}

		if (aborted)
			break;

		dss_sleep(1000);
		D_INFO(DF_UUID" wait for rebuild abort.\n", DP_UUID(pool_uuid));
	}
	D_INFO(DF_UUID" rebuild aborted\n", DP_UUID(pool_uuid));
}

static void
rgt_leader_abort(struct rebuild_global_pool_tracker *rgt)
{
	rgt_get(rgt);
	D_DEBUG(DB_REBUILD, DF_RB " begin rebuild abort\n", DP_RB_RGT(rgt));
	rgt->rgt_abort = 1;
	rgt->rgt_leader_cancel = 1;

	/* Remove it from the rgt list to avoid aborting rgt multiple times */
	d_list_del_init(&rgt->rgt_list);

	ABT_mutex_lock(rgt->rgt_lock);
	ABT_cond_wait(rgt->rgt_done_cond, rgt->rgt_lock);
	ABT_mutex_unlock(rgt->rgt_lock);

	D_DEBUG(DB_REBUILD, DF_RB " rebuild aborted.\n", DP_RB_RGT(rgt));

	rgt_put(rgt);
}

/* If this is called on non-leader node, it will do nothing */
void
rebuild_leader_abort(const uuid_t pool_uuid, unsigned int ver, unsigned int gen, uint64_t term)
{
	struct rebuild_global_pool_tracker      *rgt;
	struct rebuild_task			*task;
	struct rebuild_task			*task_tmp;

	/*
	 * Remove the rebuild tasks from queue list. Not for the trackers of one leader
	 * term: a task which is queued has no term, it is of the leader this engine is now,
	 * and a notice about an execution of a term before it, which may arrive late, is no
	 * reason to drop it.
	 */
	d_list_for_each_entry_safe(task, task_tmp, &rebuild_gst.rg_queue_list,
				   dst_list) {
		if (term == (uint64_t)(-1) && uuid_compare(task->dst_pool_uuid, pool_uuid) == 0 &&
		    (ver == (unsigned int)(-1) || task->dst_map_ver == ver))
			rebuild_task_destroy(task);
	}

	/*
	 * Only stream 0 will access the list. rgt_leader_abort() takes the tracker off the
	 * list and waits for its task: whatever was next may be gone by then, so the list is
	 * walked from its head again.
	 */
again:
	d_list_for_each_entry(rgt, &rebuild_gst.rg_global_tracker_list, rgt_list) {
		if (uuid_compare(rgt->rgt_pool_uuid, pool_uuid) == 0 &&
		    (ver == (unsigned int)(-1) || rgt->rgt_rebuild_ver == ver) &&
		    (gen == (unsigned int)(-1) || rgt->rgt_rebuild_gen == gen) &&
		    (term == (uint64_t)(-1) || rgt->rgt_leader_term == term)) {
			rgt_leader_abort(rgt);
			goto again;
		}
	}
}

void
ds_rebuild_leader_abort_all()
{
	ABT_mutex_lock(rebuild_gst.rg_lock);
	if (!rebuild_gst.rg_rebuild_running) {
		ABT_mutex_unlock(rebuild_gst.rg_lock);
		return;
	}

	/* This will eliminate all of the queued rebuild task, then abort all
	 * running rebuild. Note: this only abort the rebuild tracking ULT
	 * (rebuild_task_ult), and the real rebuild process on each target
	 * triggered by scan/object request are still running. Once the new
	 * leader is elected, it will send those rebuild trigger req with new
	 * term, then each target will only need update its leader information
	 * and report the rebuild status to the new leader.
	 * If the new leader never comes, then those rebuild process can still
	 * finish, but those tracking ULT (rebuild_tgt_status_check_ult) will
	 * keep sending the status report to the stale leader, until it is
	 * aborted.
	 */
	D_DEBUG(DB_REBUILD, "begin rebuilds abort %p\n", &rebuild_gst);
	rebuild_gst.rg_abort = 1;
	if (rebuild_gst.rg_rebuild_running)
		ABT_cond_wait(rebuild_gst.rg_stop_cond,
			      rebuild_gst.rg_lock);
	ABT_mutex_unlock(rebuild_gst.rg_lock);
	if (rebuild_gst.rg_stop_cond)
		ABT_cond_free(&rebuild_gst.rg_stop_cond);
	D_DEBUG(DB_REBUILD, "rebuilds aborted %p\n", &rebuild_gst);
}

static void
rebuild_print_list_update(const uuid_t uuid, const uint32_t map_ver,
			  daos_rebuild_opc_t rebuild_op,
			  struct pool_target_id_list *tgts, uint64_t delay_sec)
{
	int i;

	D_PRINT("%s [%s] (pool=" DF_UUID " ver=%u) %d tgts=", RB_OP_STR(rebuild_op),
		delay_sec == -1 ? "queued/delayed" : "queued", DP_UUID(uuid), map_ver,
		tgts->pti_number);
	for (i = 0; tgts != NULL && i < tgts->pti_number; i++) {
		if (i > 0)
			D_PRINT(",");
		D_PRINT("%u", tgts->pti_ids[i].pti_id);
	}
	D_PRINT("\n");
}

/**
 * Add rebuild task to the rebuild list and another ULT will rebuild the
 * pool.
 */
int
ds_rebuild_schedule(struct ds_pool *pool, uint32_t map_ver, daos_epoch_t reclaim_eph,
		    uint32_t layout_version, struct pool_target_id_list *tgts,
		    daos_rebuild_opc_t rebuild_op, daos_rebuild_opc_t retry_rebuild_op,
		    uint32_t retry_map_ver, bool stop_admin, void *cur_taskp, uint64_t delay_sec)
{
	return rebuild_schedule_from(NULL, NULL, pool, map_ver, reclaim_eph, layout_version, tgts,
				     rebuild_op, retry_rebuild_op, retry_map_ver, stop_admin,
				     cur_taskp, delay_sec);
}

/*
 * ds_rebuild_schedule() for what follows a task which ran: \a from is that task, NULL for a
 * request which is not the consequence of one. \a queuedp, if not NULL, gets the entry of the
 * queue which the request became or was merged into; NULL if nothing was queued.
 *
 * An entry of the queue belongs to the schedule generation of its pool on this engine, which
 * begins each time the engine becomes the pool service leader, see ds_rebuild_leader_begin().
 * What follows a task of a generation before is not queued: the leader this engine is now
 * made its tasks from the pool map, and a task which returns late must not be merged into
 * them, park them, or be tried again in front of them. It is as if another engine had become
 * the leader.
 */
static int
rebuild_schedule_from(struct rebuild_task *from, struct rebuild_task **queuedp,
		      struct ds_pool *pool, uint32_t map_ver, daos_epoch_t reclaim_eph,
		      uint32_t layout_version, struct pool_target_id_list *tgts,
		      daos_rebuild_opc_t rebuild_op, daos_rebuild_opc_t retry_rebuild_op,
		      uint32_t retry_map_ver, bool stop_admin, void *cur_taskp, uint64_t delay_sec)
{
	struct rebuild_task     *cur_task = cur_taskp;
	struct rebuild_task     *new_task;
	d_list_t		*inserted_pos;
	enum rebuild_sched_from  sched;
	int			rc = 0;
	uint64_t		cur_ts = 0;

	D_ASSERT(dss_get_module_info()->dmi_xs_id == 0);
	D_ASSERT(rebuild_op != RB_OP_NONE);
	if (queuedp != NULL)
		*queuedp = NULL;
	sched = rebuild_queue_sched_from(from, pool->sp_rebuild_sched_gen, rebuild_op, map_ver);
	if (sched == RB_SCHED_STALE) {
		D_INFO(DF_UUID ": %s of version %u is not scheduled after %s of version %u, which "
			       "is of schedule generation " DF_U64 ": this engine became the "
			       "pool service leader again since (" DF_U64 ")\n",
		       DP_UUID(pool->sp_uuid), RB_OP_STR(rebuild_op), map_ver,
		       RB_OP_STR(from->dst_rebuild_op), from->dst_map_ver, from->dst_sched_gen,
		       pool->sp_rebuild_sched_gen);
		return 0;
	}
	if (rebuild_op_is_reclaim(rebuild_op) && reclaim_eph == 0) {
		/* It would discard nothing, and the scan of it cannot be sent. */
		D_ERROR(DF_UUID ": no reclaim epoch for %s of version %u\n", DP_UUID(pool->sp_uuid),
			RB_OP_STR(rebuild_op), map_ver);
		return -DER_INVAL;
	}

	if (pool->sp_stopping) {
		D_DEBUG(DB_REBUILD, DF_UUID " is stopping, do not need schedule here\n",
			DP_UUID(pool->sp_uuid));
		return 0;
	}

	if (ds_pool_restricted(pool, false)) {
		D_DEBUG(DB_REBUILD, DF_UUID" skip rebuild under check mode\n",
			DP_UUID(pool->sp_uuid));
		return 0;
	}

	if (tgts != NULL && tgts->pti_number > 0 &&
	    rebuild_op != RB_OP_RECLAIM && rebuild_op != RB_OP_FAIL_RECLAIM) {
		/* Check if the pool already in the queue list */
		rc = rebuild_try_merge_tgts(pool, map_ver, rebuild_op, reclaim_eph, tgts, delay_sec,
					    queuedp);
		if (rc)
			return rc == 1 ? 0 : rc;
	}

	/* No existing task was found - allocate a new one and use it */
	D_ALLOC_PTR(new_task);
	if (new_task == NULL)
		return -DER_NOMEM;

	if (delay_sec == (uint64_t)-1) {
		new_task->dst_schedule_time = -1;
	} else {
		cur_ts = daos_gettime_coarse();
		new_task->dst_schedule_time = cur_ts + delay_sec;
	}

	/*
	 * The retry of a cleanup which the leader term before left stays of that generation,
	 * see rebuild_queue_sched_from(); nothing else does. Whether it is still to be sent
	 * is looked at when it runs, as for the task it is the retry of:
	 * rebuild_cleanup_check().
	 */
	new_task->dst_sched_gen =
	    sched == RB_SCHED_RETRY ? from->dst_sched_gen : pool->sp_rebuild_sched_gen;
	new_task->dst_map_ver = map_ver;
	new_task->dst_reclaim_ver = map_ver;
	new_task->dst_rebuild_op = rebuild_op;
	new_task->dst_reclaim_eph = reclaim_eph;
	new_task->dst_new_layout_version = layout_version;
	if (rebuild_op == RB_OP_FAIL_RECLAIM) {
		new_task->dst_retry_map_ver    = retry_map_ver;
		new_task->dst_retry_rebuild_op = retry_rebuild_op;
		new_task->dst_stop_admin       = stop_admin;
	} else {
		new_task->dst_retry_map_ver    = 0;
		new_task->dst_retry_rebuild_op = RB_OP_NONE;
		new_task->dst_stop_admin       = false;
	}

	/* update operation counts based on this (cur_task->dst_rebuild_op) -> new (rebuild_op),
	 * e.g.: op:Rebuild -> op:Reclaim or op:Fail_reclaim op:Reclaim -> op:Reclaim (unexpected,
	 * not tracked / Reclaim failure) op:Rebuild -> op:Rebuild (retry original rebuild /
	 * scheduled when original Rebuild fails) op:Fail_reclaim -> op:Rebuild (retry original
	 * rebuild / scheduled after Fail_reclaim done) op:Fail_reclaim -> op:Fail_reclaim
	 * (unexpected and tracked / Fail_reclaim failure)
	 */
	/* TODO: does upgrade ever happen with cur_task != NULL? */
	new_task->dst_num_op_rb            = cur_task ? cur_task->dst_num_op_rb : 0;
	new_task->dst_num_op_reclaim       = cur_task ? cur_task->dst_num_op_reclaim : 0;
	new_task->dst_num_op_freclaim      = cur_task ? cur_task->dst_num_op_freclaim : 0;
	new_task->dst_num_op_upgrade       = cur_task ? cur_task->dst_num_op_upgrade : 0;
	new_task->dst_num_op_rb_fail       = cur_task ? cur_task->dst_num_op_rb_fail : 0;
	new_task->dst_num_op_freclaim_fail = cur_task ? cur_task->dst_num_op_freclaim_fail : 0;
	/* A cleanup is of the chain of the task it is scheduled for; nothing else is. */
	if (cur_task != NULL && rebuild_op_is_reclaim(rebuild_op)) {
		/* Not of one which is not known to be complete: nothing ends that chain. */
		if (!cur_task->dst_incomplete)
			new_task->dst_chain = cur_task->dst_chain;
		new_task->dst_incomplete = cur_task->dst_incomplete;
		new_task->dst_parent_ver = rebuild_op_is_reclaim(cur_task->dst_rebuild_op)
					       ? cur_task->dst_parent_ver
					       : cur_task->dst_map_ver;
	}

	switch (rebuild_op) {
	case RB_OP_REBUILD:
		new_task->dst_num_op_rb++;
		break;
	case RB_OP_RECLAIM:
		D_ASSERT(cur_task != NULL);
		new_task->dst_num_op_reclaim++;
		break;
	case RB_OP_FAIL_RECLAIM:
		D_ASSERT(cur_task != NULL);
		new_task->dst_num_op_freclaim++;
		/* NB: update fail count in cur_task in case caller may be scheduling both
		 * Fail_reclaim and retry of op:Rebuild at the same time (i.e., while processing
		 * completion of the original/failed Rebuild).
		 */
		if (cur_task->dst_rebuild_op == RB_OP_REBUILD)
			new_task->dst_num_op_rb_fail = ++cur_task->dst_num_op_rb_fail;

		/* Fail_reclaim failing repeatedly */
		if (cur_task->dst_rebuild_op == RB_OP_FAIL_RECLAIM)
			new_task->dst_num_op_freclaim_fail++;
		break;
	case RB_OP_UPGRADE:
		new_task->dst_num_op_upgrade++;
		break;
	default:
		break;
	}

	D_INFO(DF_UUID
	       ": %s%s%s (ver=%u), counts (rb/reclaim/freclaim/upgrade/rb_fail/freclaim_fail)"
	       "= %u/%u/%u/%u/%u/%u\n",
	       DP_UUID(pool->sp_uuid), cur_task ? RB_OP_STR(cur_task->dst_rebuild_op) : "",
	       cur_task ? "->" : "", RB_OP_STR(new_task->dst_rebuild_op), new_task->dst_map_ver,
	       new_task->dst_num_op_rb, new_task->dst_num_op_reclaim, new_task->dst_num_op_freclaim,
	       new_task->dst_num_op_upgrade, new_task->dst_num_op_rb_fail,
	       new_task->dst_num_op_freclaim_fail);

	uuid_copy(new_task->dst_pool_uuid, pool->sp_uuid);
	D_INIT_LIST_HEAD(&new_task->dst_list);

	if (tgts != NULL && tgts->pti_number > 0) {
		rc = pool_target_id_list_merge(&new_task->dst_tgts, tgts);
		if (rc)
			D_GOTO(free, rc);

		rebuild_print_list_update(pool->sp_uuid, map_ver, rebuild_op, tgts, delay_sec);
		new_task->dst_reclaim_ver = min(new_task->dst_map_ver,
						rebuild_task_get_min_version(pool->sp_map, tgts));
	}
	/* Insert the task into the queue by order to make sure the rebuild
	 * task with smaller version are being executed first. Reclaim task
	 * should always be put to the first, i.e. executed before any other
	 * tasks with same version. The tasks of a pool are kept together,
	 * see rebuild_queue_pos().
	 */
	inserted_pos =
	    rebuild_queue_pos(&rebuild_gst.rg_queue_list, new_task->dst_pool_uuid,
			      new_task->dst_map_ver, new_task->dst_rebuild_op, NULL, NULL);
	d_list_add_tail(&new_task->dst_list, inserted_pos);

	/* Print out the current queue to the debug log */
	rebuild_debug_print_queue();

	if (!rebuild_gst.rg_rebuild_running) {
		rc = ABT_cond_create(&rebuild_gst.rg_stop_cond);
		if (rc != ABT_SUCCESS)
			D_GOTO(free, rc = dss_abterr2der(rc));

		D_DEBUG(DB_REBUILD, "rebuild ult "DF_UUID" ver=%u/%u, op=%s",
			DP_UUID(pool->sp_uuid), map_ver, new_task->dst_reclaim_ver,
			RB_OP_STR(rebuild_op));
		rebuild_gst.rg_rebuild_running = 1;
		rc = dss_ult_create(rebuild_ults, NULL, DSS_XS_SELF,
				    0, 0, NULL);
		if (rc) {
			ABT_cond_free(&rebuild_gst.rg_stop_cond);
			rebuild_gst.rg_rebuild_running = 0;
			D_GOTO(free, rc);
		}
	}
free:
	if (rc)
		rebuild_task_destroy(new_task);
	else if (queuedp != NULL)
		*queuedp = new_task;
	return rc;
}

/**
 * This engine became the pool service leader of \a pool: a schedule generation of the pool
 * begins, before anything is queued for the new term. To be called on the system xstream.
 *
 * Nothing drops the queue when a leader steps down, so entries of the term before may still
 * be there when the same engine leads again. Those which the pool map makes again, the
 * rebuilds, are taken off the queue, parked or not, and put on \a dropped:
 * ds_rebuild_regenerate_task() makes them by the rules of this leader (self healing, delay),
 * and ds_rebuild_leader_requeue(), which the caller must call with \a dropped, queues what
 * it did not make. An upgrade is taken off as well: the leader makes the upgrade of the
 * pool again from its upgrade status, ds_pool_upgrade_if_needed(), and one upgrade of a
 * layout version is run. A cleanup which is queued is not made again by anything: it stays
 * and is run, and tried again if it has to be, but whatever else it leads to is of its
 * generation and is not queued, see rebuild_schedule_from().
 */
void
ds_rebuild_leader_begin(struct ds_pool *pool, d_list_t *dropped)
{
	D_ASSERT(dss_get_module_info()->dmi_xs_id == 0);
	D_INIT_LIST_HEAD(dropped);
	pool->sp_rebuild_sched_gen++;
	rebuild_queue_drop_old(&rebuild_gst.rg_queue_list, pool->sp_uuid,
			       pool->sp_rebuild_sched_gen, dropped);
}

static int
regenerate_task_internal(struct ds_pool *pool, struct pool_target *tgts,
			 unsigned int tgts_cnt, uint64_t delay)
{
	daos_epoch_t	eph = d_hlc_get();
	daos_epoch_t	current_eph;
	unsigned int	i;
	int		rc;

	/* If this rebuild task schedule is due to PS leader switch, then let's
	 * use the stable epoch from current running rebuild task.
	 */
	ds_rebuild_running_query(pool->sp_uuid, RB_OP_REBUILD, NULL, &current_eph, NULL);
	for (i = 0; i < tgts_cnt; i++) {
		struct pool_target		*tgt = &tgts[i];
		struct pool_target_id		tgt_id;
		struct pool_target_id_list	id_list;

		tgt_id.pti_id = tgt->ta_comp.co_id;
		id_list.pti_ids = &tgt_id;
		id_list.pti_number = 1;

		if (tgt->ta_comp.co_status & (PO_COMP_ST_DOWN | PO_COMP_ST_DRAIN)) {
			rc = ds_rebuild_schedule(pool, tgt->ta_comp.co_fseq,
						 current_eph == 0 ? eph : current_eph, 0, &id_list,
						 RB_OP_REBUILD, RB_OP_NONE /* retry_rebuild_op */,
						 0 /* retry_map_ver */, false /* stop_admin */,
						 NULL /* cur_taskp */, delay);
		} else {
			D_ASSERT(tgt->ta_comp.co_status == PO_COMP_ST_UP);
			rc = ds_rebuild_schedule(pool, tgt->ta_comp.co_in_ver,
						 current_eph == 0 ? eph : current_eph, 0, &id_list,
						 RB_OP_REBUILD, RB_OP_NONE /* retry_rebuild_op */,
						 0 /* retry_map_ver */, false /* stop_admin */,
						 NULL /* cur_taskp */, delay);
		}
		if (rc) {
			D_ERROR(DF_UUID" schedule ver %d failed: "DF_RC"\n",
				DP_UUID(pool->sp_uuid), tgt->ta_comp.co_fseq, DP_RC(rc));
			return rc;
		}
	}

	return DER_SUCCESS;
}

static int
regenerate_task_of_type(struct ds_pool *pool, pool_comp_state_t match_states, uint64_t delay)
{
	struct pool_target	*tgts;
	unsigned int		tgts_cnt;
	int			rc;

	rc = pool_map_find_tgts_by_state(pool->sp_map, match_states,
					 &tgts, &tgts_cnt);
	if (rc != 0) {
		D_ERROR("failed to tgt_list: "DF_RC"\n", DP_RC(rc));
		return rc;
	}
	if (tgts_cnt == 0)
		return 0;

	rc = regenerate_task_internal(pool, tgts, tgts_cnt, delay);
	D_FREE(tgts);

	return rc;
}

/**
 * The end of what ds_rebuild_leader_begin() began: the entries on \a dropped are freed. With
 * \a requeue, after ds_rebuild_regenerate_task(): a target of such an entry which no queued
 * rebuild of the pool has, because the regeneration does not make it under the rules of the
 * automatic rebuild, e.g. a drain which the administrator asked for while the self healing
 * does not rebuild, and which still waits for its rebuild in the pool map, gets a task of
 * this generation, made from the map as the regeneration makes one. What was asked for is
 * kept, and only that: an entry which was parked stays stopped. The retry operation and the
 * chain of the entry which was dropped are not kept. An upgrade which was dropped is freed:
 * an upgrade of a leader term before is never run or queued again by a later one.
 */
int
ds_rebuild_leader_requeue(struct ds_pool *pool, d_list_t *dropped, bool requeue)
{
	struct rebuild_task *task;
	struct rebuild_task *tmp;
	int                  rc = 0;
	int                  i;

	D_ASSERT(dss_get_module_info()->dmi_xs_id == 0);
	d_list_for_each_entry_safe(task, tmp, dropped, dst_list) {
		/*
		 * Only what was to run: an entry which was parked, by a stop of the
		 * administrator or by a delay without end, is not started by a change of the
		 * leader. Nothing is queued for it: a start of the administrator makes its task
		 * from the pool map.
		 */
		bool parked = task->dst_schedule_time == REBUILD_SCHED_PARKED;

		for (i = 0; requeue && !parked && rc == 0 && i < task->dst_tgts.pti_number; i++) {
			uint32_t            id  = task->dst_tgts.pti_ids[i].pti_id;
			struct pool_target *tgt = NULL;

			if (rebuild_queue_has_tgt(&rebuild_gst.rg_queue_list, pool->sp_uuid, id))
				continue;
			if (pool_map_find_target(pool->sp_map, id, &tgt) != 1 ||
			    !(tgt->ta_comp.co_status &
			      (PO_COMP_ST_DOWN | PO_COMP_ST_DRAIN | PO_COMP_ST_UP)))
				continue;
			D_INFO(DF_UUID
			       ": target %u of %s of version %u, queued by a leader term "
			       "before, is not made again from the pool map: queued again\n",
			       DP_UUID(pool->sp_uuid), id, RB_OP_STR(task->dst_rebuild_op),
			       task->dst_map_ver);
			rc = regenerate_task_internal(pool, tgt, 1, 0);
		}
		rebuild_task_destroy(task);
	}
	return rc;
}

/* Regenerate rebuild tasks when changing the leader, or manually starting rebuilds.
 * auto_recovery (true for leader change, false for manual) applies to both sys_self_heal and prop.
 */
int
ds_rebuild_regenerate_task(struct ds_pool *pool, daos_prop_t *prop, uint64_t sys_self_heal,
			   bool auto_recovery, uint64_t delay_sec)
{
	struct daos_prop_entry *entry;
	char                   *env;
	int                     rc = 0;

	rebuild_gst.rg_abort = 0;

	if (auto_recovery && !(sys_self_heal & DS_MGMT_SELF_HEAL_POOL_REBUILD)) {
		D_DEBUG(DB_REBUILD, DF_UUID ": pool_rebuild disabled in sys_self_heal\n",
			DP_UUID(pool->sp_uuid));
		return DER_SUCCESS;
	}

	d_agetenv_str(&env, REBUILD_ENV);
	if (env && !strcasecmp(env, REBUILD_ENV_DISABLED)) {
		D_DEBUG(DB_REBUILD, DF_UUID ": Rebuild is disabled for all pools\n",
			DP_UUID(pool->sp_uuid));
		d_freeenv_str(&env);
		return DER_SUCCESS;
	}
	d_freeenv_str(&env);

	if (pool->sp_reint_mode == DAOS_REINT_MODE_NO_DATA_SYNC) {
		D_DEBUG(DB_REBUILD, DF_UUID" No data sync for reintegration\n",
			DP_UUID(pool->sp_uuid));
		return DER_SUCCESS;
	}

	entry = daos_prop_entry_get(prop, DAOS_PROP_PO_SELF_HEAL);
	D_ASSERT(entry != NULL);
	if (is_pool_rebuild_allowed(pool, entry->dpe_val /* self_heal */, auto_recovery)) {
		rc = regenerate_task_of_type(
		    pool, PO_COMP_ST_DOWN,
		    entry->dpe_val & DAOS_SELF_HEAL_DELAY_REBUILD ? -1 : delay_sec);
		if (rc != 0)
			return rc;

		rc = regenerate_task_of_type(pool, PO_COMP_ST_DRAIN, delay_sec);
		if (rc != 0)
			return rc;
	} else {
		D_DEBUG(DB_REBUILD, "Pool " DF_UUID " self healing is disabled\n",
			DP_UUID(pool->sp_uuid));
	}

	/* NB: some of the extending job might be regenerate as reintegrate
	 * job here, but it is ok, since the only difference between reintegrate
	 * and extend job would be
	 * 1. extend job needs to add new targets to the pool map.
	 * 2. reintegrate job needs to discard the existing objects/records on the
	 *    reintegrating targets.
	 * But since the pool map already includes these extending targets, and also
	 * discarding on an empty targets is harmless. So it is ok to use REINT to
	 * do EXTEND here.
	 */
	rc = regenerate_task_of_type(pool, PO_COMP_ST_UP, delay_sec);
	if (rc != 0)
		return rc;

	return DER_SUCCESS;
}

/* administrator (via dmg command) asks to start/resume rebuild for pool */
int
ds_rebuild_admin_start(struct ds_pool *pool, bool resume)
{
	daos_prop_t prop = {0};
	int         rc;

	D_INFO(DF_UUID ": resume/start rebuild\n", DP_UUID(pool->sp_uuid));

	if (resume) {
		struct rebuild_global_pool_tracker *rgt;

		rgt = rebuild_global_pool_tracker_lookup(pool->sp_uuid, -1, -1);
		if (rgt != NULL) {
			if (rgt->rgt_finish == RB_FINISH_PAUSED) {
				rgt->rgt_finish = RB_FINISH_ACTIVE;
				D_INFO(DF_RB ": resuming pool map completion\n", DP_RB_RGT(rgt));
				rgt_put(rgt);
				return 0;
			}
			rgt_put(rgt);
		}
	}

	rc = ds_pool_iv_prop_fetch(pool, &prop);
	if (rc) {
		daos_prop_fini(&prop);
		DL_ERROR(rc, DF_UUID ": cannot fetch properties", DP_UUID(pool->sp_uuid));
		goto out;
	}

	rc = ds_rebuild_regenerate_task(pool, &prop, DS_MGMT_SELF_HEAL_ALL /* sys_self_heal */,
					false /* auto_recovery */, 0 /* delay_sec */);
	daos_prop_fini(&prop);
	if (rc)
		DL_ERROR(rc, DF_UUID ": regenerate rebuild task failed", DP_UUID(pool->sp_uuid));

out:
	return rc;
}

static int
rebuild_fini_one(void *arg)
{
	struct rebuild_tgt_pool_tracker	*rpt = arg;
	struct rebuild_pool_tls		*pool_tls;
	struct ds_pool_child		*dpc;

	pool_tls = rebuild_pool_tls_lookup(rpt->rt_pool_uuid, rpt->rt_rebuild_ver,
					   rpt->rt_rebuild_gen);
	if (pool_tls == NULL)
		return 0;

	rebuild_pool_tls_destroy(pool_tls);
	/* close the opened local ds_cont on main XS */
	D_ASSERT(dss_get_module_info()->dmi_xs_id != 0);

	dpc = ds_pool_child_lookup(rpt->rt_pool_uuid);
	/* The ds_pool_child is already stopped */
	if (dpc == NULL)
		return 0;

	D_DEBUG(DB_REBUILD, DF_RB ": rebuild fini for stable epoch " DF_U64 "\n", DP_RB_RPT(rpt),
		rpt->rt_stable_epoch);
	ds_pool_child_put(dpc);
	return 0;
}

static void
rebuild_tgt_fini(struct rebuild_tgt_pool_tracker *rpt)
{
	struct rebuild_pool_tls	*pool_tls;
	int                      rc;

	D_INFO(DF_RB " finishing rebuild rpt refcount %u, pool refcount %u\n", DP_RB_RPT(rpt),
	       rpt->rt_refcount, daos_lru_ref_count(&rpt->rt_pool->sp_entry));

	D_ASSERT(atomic_load(&rpt->rt_pool->sp_rebuilding) > 0);
	atomic_fetch_sub(&rpt->rt_pool->sp_rebuilding, 1);

	atomic_store(&rpt->rt_pool->sp_rebuild_enum, 0);

	ABT_mutex_lock(rpt->rt_lock);
	ABT_cond_signal(rpt->rt_global_dtx_wait_cond);
	D_ASSERT(rpt->rt_refcount > 0);
	rpt->rt_finishing = 1;
	/* Wait until all ult/tasks finish and release the rpt.
	 * NB: Because rebuild_tgt_fini will be only called in rebuild_tgt_status_check_ult,
	 * which will make sure when rt_refcount reaches to 2 (one by check ULT, the other by
	 * track list), either all rebuild is done or all ult/task has been aborted by rt_abort,
	 * i.e. no new ULT/task will be created after this check. So it is safe to destroy
	 * the rpt after this.
	 */
	while (rpt->rt_refcount > 2)
		ABT_cond_wait(rpt->rt_fini_cond, rpt->rt_lock);
	ABT_mutex_unlock(rpt->rt_lock);

	/*
	 * For INC_REINT26: the test makes a migration of this rank drop an item in the middle
	 * of a fetch, until after its rebuild. The execution which did must know that it is
	 * not complete.
	 */
	if (rpt->rt_rebuild_op == RB_OP_REBUILD && (daos_fail_value_get() >> 8) == 3 &&
	    DAOS_FAIL_CHECK(DAOS_REBUILD_WR_EPOCH))
		D_ASSERTF(atomic_load(&rpt->rt_incomplete) & DS_RB_INC_DATA_LOSS,
			  DF_RB ": an item was dropped and the execution is taken for complete: "
				"%#x\n",
			  DP_RB_RPT(rpt), atomic_load(&rpt->rt_incomplete));

	/* destroy the rebuild pool tls on XS 0 */
	pool_tls = rebuild_pool_tls_lookup(rpt->rt_pool_uuid, rpt->rt_rebuild_ver,
					   rpt->rt_rebuild_gen);
	if (pool_tls != NULL)
		rebuild_pool_tls_destroy(pool_tls);

	/* close the rebuild pool/container on all main XS */
	rc = dss_task_collective(rebuild_fini_one, rpt, 0);
	if (rc != 0)
		DL_WARN(rc, DF_RB " rebuild fini one failed", DP_RB_RPT(rpt));
	/* destroy the migrate_tls of 0-xstream */
	ds_migrate_stop(rpt->rt_pool, rpt->rt_rebuild_ver, rpt->rt_rebuild_gen);
	/* No one should access rpt after rebuild_fini_one. */
	D_INFO(DF_RB " Finalized rebuild\n", DP_RB_RPT(rpt));
	rpt_delete(rpt);
}

void
rebuild_tgt_status_check_ult(void *arg)
{
	struct rebuild_tgt_pool_tracker	*rpt = arg;
	struct sched_req_attr	attr = { 0 };
	uint32_t                         reported_dtx_resyc_ver = 0;
	uint64_t                         check_cnt              = 0;
	uint64_t                         log_cnt_intv           = 1;
	uint64_t                         apply_start            = daos_gettime_coarse();
	bool                             new_instance           = false;

	D_ASSERT(rpt != NULL);
	sched_req_attr_init(&attr, SCHED_REQ_MIGRATE, &rpt->rt_pool_uuid);
	rpt->rt_ult = sched_req_get(&attr, ABT_THREAD_NULL);
	if (rpt->rt_ult == NULL) {
		D_ERROR("Can not start rebuild status check\n");
		goto out;
	}

	while (1) {
		struct rebuild_iv		iv;
		struct rebuild_tgt_query_info	status;
		bool                            applying;
		int				rc;

		memset(&status, 0, sizeof(status));
		rc = ABT_mutex_create(&status.lock);
		if (rc != ABT_SUCCESS)
			break;
		rc = rebuild_tgt_query(rpt, &status);
		ABT_mutex_free(&status.lock);
		if (rc || status.status != 0) {
			DL_ERROR(rc == 0 ? status.status : rc, DF_RB " failed", DP_RB_RPT(rpt));
			if (status.status == 0)
				status.status = rc;
		}

		memset(&iv, 0, sizeof(iv));
		uuid_copy(iv.riv_pool_uuid, rpt->rt_pool_uuid);

		/* rebuild_tgt_query above possibly lost some counter
		 * when target being excluded.
		 */
		if (status.obj_count < rpt->rt_reported_obj_cnt)
			status.obj_count = rpt->rt_reported_obj_cnt;
		if (status.rec_count < rpt->rt_reported_rec_cnt)
			status.rec_count = rpt->rt_reported_rec_cnt;
		if (status.size < rpt->rt_reported_size)
			status.size = rpt->rt_reported_size;
		if (status.tobe_obj_count < rpt->rt_reported_toberb_objs)
			status.tobe_obj_count = rpt->rt_reported_toberb_objs;
		if (rpt->rt_re_report) {
			iv.riv_toberb_obj_count = status.tobe_obj_count;
			iv.riv_obj_count = status.obj_count;
			iv.riv_rec_count = status.rec_count;
			iv.riv_size = status.size;
		} else {
			iv.riv_toberb_obj_count = status.tobe_obj_count -
						  rpt->rt_reported_toberb_objs;
			iv.riv_obj_count = status.obj_count -
					   rpt->rt_reported_obj_cnt;
			iv.riv_rec_count = status.rec_count -
					   rpt->rt_reported_rec_cnt;
			iv.riv_size = status.size -
					   rpt->rt_reported_size;
		}
		iv.riv_status = status.status;
		iv.riv_complete =
		    RIV_CPL_VALID | status.incomplete | (rpt->rt_strict ? RIV_STRICT : 0);
		if (status.scanning == 0 || rpt->rt_abort ||
		    status.status != 0) {
			iv.riv_scan_done = 1;
			rpt->rt_scan_done = 1;
		}

		/* Only global scan is done, then pull is trustable */
		if ((rpt->rt_global_scan_done && !status.rebuilding) ||
		     rpt->rt_abort)
			iv.riv_pull_done = 1;

		if (rpt->rt_strict && rpt->rt_confirmed && !new_instance &&
		    DAOS_FAIL_CHECK(DAOS_REBUILD_NEW_INSTANCE)) {
			D_INFO(DF_RBF ": takes another instance\n", DP_RBF_RPT(rpt));
			new_instance      = true;
			rpt->rt_confirmed = false;
			rpt->rt_instance  = d_hlc_get();
		}
		/*
		 * The tracker of a strict execution which its leader did not grant yet only
		 * applies for it, see rebuild_admit(): nothing of what it did, an error which
		 * it met. One which cannot do its part says so, that the leader does not wait
		 * for it.
		 */
		iv.riv_instance = rpt->rt_instance;
		iv.riv_op       = rpt->rt_rebuild_op;
		applying        = rpt->rt_strict && !rpt->rt_confirmed;
		if (applying) {
			iv.riv_toberb_obj_count = 0;
			iv.riv_obj_count        = 0;
			iv.riv_rec_count        = 0;
			iv.riv_size             = 0;
			iv.riv_scan_done        = 0;
			iv.riv_pull_done        = 0;
			iv.riv_complete         = RIV_STRICT | RIV_APPLY;
			if (iv.riv_status == 0 && rpt->rt_abort)
				iv.riv_status = -DER_SHUTDOWN;
			if (iv.riv_status == 0 &&
			    daos_gettime_coarse() - apply_start > RBLD_APPLY_TIMEOUT)
				iv.riv_status = -DER_TIMEDOUT;
		}

		/* Once the rebuild is globally done, the target
		 * does not need update the status, just finish
		 * the rebuild.
		 */
		if (!rpt->rt_global_done) {
			struct ds_iv_ns *ns = rpt->rt_pool->sp_iv_ns;

			iv.riv_master_rank       = ns->iv_master_rank;
			iv.riv_rank = rpt->rt_rank;
			iv.riv_ver = rpt->rt_rebuild_ver;
			iv.riv_rebuild_gen = rpt->rt_rebuild_gen;
			iv.riv_leader_term = rpt->rt_leader_term;
			/*
			 * Report the DTX resync version only after EC aggregation is paused on
			 * all local targets, so the global DTX resync version computed by the
			 * leader also works as the global EC aggregation pause barrier.
			 */
			iv.riv_dtx_resyc_version = rpt->rt_ec_paused && !applying
						       ? rpt->rt_pool->sp_dtx_resync_version
						       : 0;
			/* Cart does not support failure recovery yet, let's
			 * send the status to root for now. FIXME
			 */
			if (DAOS_FAIL_CHECK(DAOS_REBUILD_TGT_IV_UPDATE_FAIL))
				rc = -DER_INVAL;
			else
				rc = rebuild_iv_update(ns, &iv,
						       CRT_IV_SHORTCUT_TO_ROOT,
						       CRT_IV_SYNC_NONE, false);
			if (rc == 0 && applying) {
				/*
				 * The leader granted this tracker the execution. The call
				 * yielded: one which was told to stop meanwhile, or which
				 * the execution went on without, does not start.
				 */
				if (rpt->rt_abort || rpt->rt_finishing || rpt->rt_global_done ||
				    rpt->rt_global_scan_done || iv.riv_status != 0 ||
				    (daos_fail_value_get() == 1 &&
				     DAOS_FAIL_CHECK(DAOS_REBUILD_UNCONFIRMED))) {
					D_INFO(DF_RBF ": granted, not used: abort %d finishing %d "
						      "global done %d/%d status %d\n",
					       DP_RBF_RPT(rpt), rpt->rt_abort, rpt->rt_finishing,
					       rpt->rt_global_scan_done, rpt->rt_global_done,
					       iv.riv_status);
				} else {
					D_INFO(DF_RBF ": the pool service leader granted this "
						      "execution, instance " DF_X64 "\n",
					       DP_RBF_RPT(rpt), rpt->rt_instance);
					rpt->rt_confirmed = true;
				}
			} else if (rc == 0) {
				if (rpt->rt_re_report) {
					rpt->rt_reported_toberb_objs =
						iv.riv_toberb_obj_count;
					rpt->rt_re_report = 0;
				} else {
					rpt->rt_reported_toberb_objs +=
						iv.riv_toberb_obj_count;
				}
				rpt->rt_reported_obj_cnt = status.obj_count;
				rpt->rt_reported_rec_cnt = status.rec_count;
				rpt->rt_reported_size = status.size;
				if (iv.riv_dtx_resyc_version > reported_dtx_resyc_ver) {
					D_DEBUG(DB_REBUILD,
						DF_RB "reported riv_dtx_resyc_version %d",
						DP_RB_RPT(rpt), iv.riv_dtx_resyc_version);
					reported_dtx_resyc_ver = iv.riv_dtx_resyc_version;
				}
			} else {
				if (!applying || rc != -DER_AGAIN)
					DL_WARN(rc, DF_RB " rebuild iv update failed",
						DP_RB_RPT(rpt));
				/* Already finished rebuild, cannot find rebuild status on leader
				 * (see crt_iv_hdlr_xx()). Abort the rebuild
				 */
				if (rc == -DER_NONEXIST && !status.rebuilding) {
					D_INFO(DF_RB ", rc %d, status.rebuilding %d, "
						     "set rt_global_done",
					       DP_RB_RPT(rpt), rc, status.rebuilding);
					rpt->rt_global_done = 1;
				}

				if (ns->iv_stop) {
					D_DEBUG(DB_REBUILD, "abort rebuild " DF_RB "\n",
						DP_RB_RPT(rpt));
					rpt->rt_abort = 1;
				}
				/*
				 * The pool service leader does not run this execution: it is
				 * over there, or it never was of this leader. One which has
				 * nothing left to do ends as it would when told that the
				 * rebuild is done; one which is at work stops.
				 */
				if (applying && rc != -DER_STALE && iv.riv_status != 0 &&
				    !rpt->rt_abort) {
					DL_ERROR(iv.riv_status,
						 DF_RBF ": not granted, and the leader could not "
							"be told why it stops",
						 DP_RBF_RPT(rpt));
					rpt->rt_abort = 1;
				}
				if (rc == -DER_STALE && rpt->rt_strict && !rpt->rt_abort) {
					bool idle = status.scanning == 0 && !status.rebuilding;

					D_INFO(DF_RBF ": not an execution of the pool service "
						      "leader, it %s\n",
					       DP_RBF_RPT(rpt), idle ? "ends" : "stops");
					if (idle)
						rpt->rt_global_done = 1;
					else
						rpt->rt_abort = 1;
				}
			}
		}

		if (check_cnt % log_cnt_intv == 0 || rpt->rt_global_done || rpt->rt_abort) {
			D_INFO(DF_RB
			       " obj " DF_U64 "/" DF_U64 " rec " DF_U64 " size " DF_U64
			       " scan done %d pull done %d scan gl done %d gl done %d status %d "
			       "abort %s\n",
			       DP_RB_RPT(rpt), iv.riv_toberb_obj_count, iv.riv_obj_count,
			       iv.riv_rec_count, iv.riv_size, rpt->rt_scan_done, iv.riv_pull_done,
			       rpt->rt_global_scan_done, rpt->rt_global_done, iv.riv_status,
			       rpt->rt_abort ? "yes" : "no");
			log_cnt_intv = min(log_cnt_intv * 2, (uint64_t)RBLD_LOG_INTV_CNT);
		}
		check_cnt++;
		if (rpt->rt_global_done || rpt->rt_abort)
			break;

		sched_req_sleep(rpt->rt_ult, applying ? RBLD_APPLY_INTV : RBLD_CHECK_INTV);
		if (rpt_should_abort(rpt, rpt->rt_pool->sp_iv_ns, &iv) != RPT_ABORT_NONE)
			break;
	}

	sched_req_put(rpt->rt_ult);
	rpt->rt_ult = NULL;
out:
	rebuild_tgt_fini(rpt);
	rpt_put(rpt);
}

/**
 * To avoid broadcasting during pool_connect and container
 * open for rebuild, let's create a local ds_pool/ds_container
 * and dc_pool/dc_container, so rebuild client will always
 * use the specified pool_hdl/container_hdl uuid during
 * rebuild.
 */
static int
rebuild_prepare_one(void *data)
{
	struct rebuild_tgt_pool_tracker	*rpt = data;
	struct rebuild_pool_tls		*pool_tls;
	struct ds_pool_child		*dpc;
	int				 rc = 0;

	dpc = ds_pool_child_lookup(rpt->rt_pool_uuid);
	/* Local ds_pool_child isn't started yet, return a retry-able error */
	if (dpc == NULL) {
		D_INFO(DF_UUID ": Local VOS pool isn't ready yet.\n", DP_UUID(rpt->rt_pool_uuid));
		return -DER_STALE;
	}

	if (unlikely(dpc->spc_no_storage))
		D_GOTO(put, rc = 0);

	pool_tls = rebuild_pool_tls_create(rpt);
	if (pool_tls == NULL)
		D_GOTO(put, rc = -DER_NOMEM);

	D_ASSERT(dss_get_module_info()->dmi_xs_id != 0);
	/* Each target its own byte: no lock. */
	rpt->rt_tgts[dss_get_module_info()->dmi_tgt_id] = true;

	D_DEBUG(DB_REBUILD, DF_RB " open local container " DF_UUID " stable eph " DF_X64 "\n",
		DP_RB_RPT(rpt), DP_UUID(rpt->rt_coh_uuid), rpt->rt_stable_epoch);

put:
	ds_pool_child_put(dpc);

	return rc;
}

static int
rpt_create(struct ds_pool *pool, uint32_t master_rank, uint32_t pm_ver,
	   uint64_t leader_term, uint32_t rebuild_gen, uint32_t layout_ver,
	   uint64_t reclaim_epoch, uint32_t tgts_num,
	   struct rebuild_tgt_pool_tracker **p_rpt)
{
	struct rebuild_tgt_pool_tracker	*rpt;
	d_rank_t	rank;
	int		rc;

	D_ALLOC_PTR(rpt);
	if (rpt == NULL)
		return -DER_NOMEM;

	D_INIT_LIST_HEAD(&rpt->rt_list);
	D_ALLOC_ARRAY(rpt->rt_tgts, dss_tgt_nr);
	if (rpt->rt_tgts == NULL)
		D_GOTO(free, rc = -DER_NOMEM);
	rc = ABT_mutex_create(&rpt->rt_lock);
	if (rc != ABT_SUCCESS)
		D_GOTO(free, rc = dss_abterr2der(rc));

	rc = ABT_cond_create(&rpt->rt_fini_cond);
	if (rc != ABT_SUCCESS)
		D_GOTO(free, rc = dss_abterr2der(rc));

	rc = ABT_cond_create(&rpt->rt_global_dtx_wait_cond);
	if (rc != ABT_SUCCESS)
		D_GOTO(free, rc = dss_abterr2der(rc));

	/* Pin the pool before the rpt becomes visible via rpt_insert(), the rpt can be looked up
	 * (e.g. by rebuild IV refresh) while rebuild_tgt_prepare() yields. Put in rpt_destroy().
	 */
	ds_pool_get(pool);
	rpt->rt_pool = pool;
	uuid_copy(rpt->rt_pool_uuid, pool->sp_uuid);
	rpt->rt_reported_toberb_objs = 0;
	rpt->rt_reported_obj_cnt = 0;
	rpt->rt_reported_rec_cnt = 0;
	rpt->rt_reported_size = 0;
	rpt->rt_rebuild_ver = pm_ver;
	rpt->rt_new_layout_ver = layout_ver;
	rpt->rt_leader_term = leader_term;
	rpt->rt_rebuild_gen = rebuild_gen;
	rpt->rt_tgts_num = tgts_num;
	rpt->rt_reclaim_epoch = reclaim_epoch;
	crt_group_rank(pool->sp_group, &rank);
	rpt->rt_rank = rank;
	rpt->rt_instance    = d_hlc_get();
	rpt->rt_leader_rank = master_rank;

	rpt->rt_refcount = 1;
	*p_rpt = rpt;
free:
	if (rc != 0)
		rpt_destroy(rpt);
	return rc;
}

/* The IV fetch may hit -DER_NOTLEADER transiently while the new PS leader is still stepping up
 * (or inherit it from a pending fetch of the same key), retry for a while rather than failing
 * the scan, which would fail the whole rebuild on the leader.
 *
 * Returns 0 if the fetch succeeded, otherwise the error of the last fetch attempt.
 */
static int
rebuild_tgt_prepare_fetch(struct ds_pool *pool, struct rebuild_tgt_pool_tracker *rpt,
			  const char *what, int (*fetch)(struct ds_pool *, void *), void *arg)
{
	int retry;
	int rc;

	for (retry = 0;; retry++) {
		if (pool->sp_stopping || rpt->rt_abort || rpt->rt_finishing) {
			D_INFO(DF_RB " cancel %s fetch, pool_stopping %d abort %d finishing %d\n",
			       DP_RB_RPT(rpt), what, pool->sp_stopping, rpt->rt_abort,
			       rpt->rt_finishing);
			return -DER_SHUTDOWN;
		}

		rc = fetch(pool, arg);
		if (rc == 0) {
			if (retry > 0)
				D_INFO(DF_RB " fetched %s after %d retries\n", DP_RB_RPT(rpt), what,
				       retry);
			return 0;
		}

		if (!rebuild_transient_err(rc))
			return rc;

		if (retry >= REBUILD_PREPARE_RETRY_MAX) {
			DL_ERROR(rc, DF_RB " fetch %s failed after %d retries", DP_RB_RPT(rpt),
				 what, retry);
			return rc;
		}

		DL_INFO(rc, DF_RB " fetch %s failed, retry %d/%d", DP_RB_RPT(rpt), what, retry + 1,
			REBUILD_PREPARE_RETRY_MAX);
		dss_sleep(REBUILD_PREPARE_RETRY_INTV * 1000);
	}
}

static int
rebuild_tgt_srv_hdl_fetch(struct ds_pool *pool, void *arg)
{
	struct rebuild_tgt_pool_tracker *rpt = arg;

	return ds_pool_iv_srv_hdl_fetch(pool, &rpt->rt_poh_uuid, &rpt->rt_coh_uuid);
}

static int
rebuild_tgt_fetch_srv_hdl(struct ds_pool *pool, struct rebuild_tgt_pool_tracker *rpt)
{
	return rebuild_tgt_prepare_fetch(pool, rpt, "srv hdl", rebuild_tgt_srv_hdl_fetch, rpt);
}

static int
rebuild_tgt_pool_prop_fetch(struct ds_pool *pool, void *arg)
{
	daos_prop_t *prop = arg;
	int          rc;

	rc = ds_pool_iv_prop_fetch(pool, prop);
	if (rc)
		daos_prop_fini(prop);

	return rc;
}

static int
rebuild_tgt_fetch_prop(struct ds_pool *pool, struct rebuild_tgt_pool_tracker *rpt,
		       daos_prop_t *prop)
{
	return rebuild_tgt_prepare_fetch(pool, rpt, "pool prop", rebuild_tgt_pool_prop_fetch, prop);
}

/* rebuild prepare on each target, which will be called after
 * each target get the scan rpc from the master.
 */
/*
 * Take back what rebuild_tgt_prepare() created for a tracker which is not started: its state
 * on this xstream and on the xstreams of the targets, wherever it was created. The tracker
 * itself is the caller's. On the system xstream.
 */
void
rebuild_tgt_prepare_undo(struct rebuild_tgt_pool_tracker *rpt)
{
	struct rebuild_pool_tls *pool_tls;
	int                      rc;

	pool_tls =
	    rebuild_pool_tls_lookup(rpt->rt_pool_uuid, rpt->rt_rebuild_ver, rpt->rt_rebuild_gen);
	if (pool_tls != NULL)
		rebuild_pool_tls_destroy(pool_tls);
	rc = dss_task_collective(rebuild_fini_one, rpt, 0);
	if (rc != 0)
		DL_ERROR(rc,
			 DF_RB ": the state of a rebuild which is not started is left on a "
			       "target",
			 DP_RB_RPT(rpt));
}

int
rebuild_tgt_prepare(struct ds_pool *pool, struct rebuild_scan_in *rsi, bool strict,
		    struct rebuild_tgt_pool_tracker **p_rpt)
{
	struct rebuild_tgt_pool_tracker	*rpt = NULL;
	struct rebuild_pool_tls		*pool_tls;
	daos_prop_t			prop = { 0 };
	struct daos_prop_entry		*entry;
	int                              i;
	uuid_t                           cont_uuid;
	int				rc;

	D_DEBUG(DB_REBUILD, DF_RB " prepare rebuild\n", DP_RB_RSI(rsi));

	if (ds_pool_get_version(pool) < rsi->rsi_rebuild_ver) {
		D_INFO(DF_RB " map %u < rsi_rebuild_ver %u\n", DP_RB_RSI(rsi),
		       ds_pool_get_version(pool), rsi->rsi_rebuild_ver);
		D_GOTO(out, rc = -DER_BUSY);
	}

	D_ASSERT(pool->sp_group != NULL);
	D_ASSERT(pool->sp_iv_ns != NULL);

	/* Let's invalidate local snapshot cache before
	 * rebuild, so to make sure rebuild will use the updated
	 * snapshot during rebuild fetch, otherwise it may cause
	 * corruption.
	 */
	uuid_clear(cont_uuid);
	rc = ds_cont_revoke_snaps(pool->sp_iv_ns, cont_uuid,
				  CRT_IV_SHORTCUT_NONE,
				  CRT_IV_SYNC_NONE);
	if (rc)
		D_GOTO(out, rc);

	/* Create rpt for the target */
	rc = rpt_create(pool, rsi->rsi_master_rank, rsi->rsi_rebuild_ver,
			rsi->rsi_leader_term, rsi->rsi_rebuild_gen,
			rsi->rsi_layout_ver, rsi->rsi_reclaim_epoch,
			rsi->rsi_tgts_num, &rpt);
	if (rc)
		D_GOTO(out, rc);

	rpt->rt_rebuild_op = rsi->rsi_rebuild_op;
	/* Before it can be found: a request never sees a strict tracker as one which is not. */
	rpt->rt_strict = strict;

	/* Let's add the rpt to the tracker list before IV fetch, which might yield,
	 * to make sure the new coming request can find the rpt in the list.
	 */
	rpt_insert(rpt);

	rc = rebuild_tgt_fetch_srv_hdl(pool, rpt);
	if (rc)
		D_GOTO(out, rc);

	D_DEBUG(DB_REBUILD, DF_RB " coh/poh " DF_UUID "/" DF_UUID "\n", DP_RB_RPT(rpt),
		DP_UUID(rpt->rt_coh_uuid), DP_UUID(rpt->rt_poh_uuid));

	ds_pool_iv_ns_update(pool, rsi->rsi_master_rank, rsi->rsi_leader_term);

	rc = rebuild_tgt_fetch_prop(pool, rpt, &prop);
	if (rc)
		D_GOTO(out, rc);

	entry = daos_prop_entry_get(&prop, DAOS_PROP_PO_SVC_LIST);
	D_ASSERT(entry != NULL);
	rc = daos_rank_list_dup(&rpt->rt_svc_list,
				(d_rank_list_t *)entry->dpe_val_ptr);
	if (rc)
		D_GOTO(out, rc);

	pool_tls = rebuild_pool_tls_create(rpt);
	if (pool_tls == NULL)
		D_GOTO(out, rc = -DER_NOMEM);

	rc = ds_pool_task_collective(rpt->rt_pool_uuid,
				     PO_COMP_ST_NEW | PO_COMP_ST_DOWN | PO_COMP_ST_DOWNOUT,
				     rebuild_prepare_one, rpt, 0);
	if (rc) {
		rebuild_tgt_prepare_undo(rpt);
		D_GOTO(out, rc);
	}
	for (i = 0; i < dss_tgt_nr; i++)
		rpt->rt_tgts_nr += rpt->rt_tgts[i];

	*p_rpt = rpt;
out:
	if (rc && rpt) {
		rpt_delete(rpt);
		rpt_put(rpt);
	}
	daos_prop_fini(&prop);

	return rc;
}

static struct crt_corpc_ops rebuild_tgt_scan_co_ops = {
	.co_aggregate	= rebuild_tgt_scan_aggregator,
};

/* Define for cont_rpcs[] array population below.
 * See REBUILD_PROTO_*_RPC_LIST macro definition
 */
#define X(a, b, c, d, e)	\
{				\
	.dr_opc       = a,	\
	.dr_hdlr      = d,	\
	.dr_corpc_ops = e,	\
}

static struct daos_rpc_handler rebuild_handlers[] = {
	REBUILD_PROTO_SRV_RPC_LIST,
};

#undef X

struct dss_module_key rebuild_module_key = {
	.dmk_tags = DAOS_SERVER_TAG,
	.dmk_index = -1,
	.dmk_init = rebuild_tls_init,
	.dmk_fini = rebuild_tls_fini,
};

static int
init(void)
{
	int rc;

	rc = d_getenv_uint(REBUILD_WAIT_EC_PAUSE_ENV, &rebuild_wait_ec_pause);
	if (rc == 0)
		D_DEBUG(DB_REBUILD, "Set REBUILD_WAIT_EC_PAUSE to %u\n", rebuild_wait_ec_pause);

	D_INIT_LIST_HEAD(&rebuild_gst.rg_tgt_tracker_list);
	D_INIT_LIST_HEAD(&rebuild_gst.rg_global_tracker_list);
	D_INIT_LIST_HEAD(&rebuild_gst.rg_completed_list);
	D_INIT_LIST_HEAD(&rebuild_gst.rg_queue_list);
	D_INIT_LIST_HEAD(&rebuild_gst.rg_running_list);

	rc = ABT_rwlock_create(&rebuild_gst.rg_ttl_rwlock);
	if (rc != ABT_SUCCESS)
		return dss_abterr2der(rc);

	rc = ABT_mutex_create(&rebuild_gst.rg_lock);
	if (rc != ABT_SUCCESS)
		return dss_abterr2der(rc);

	rc = rebuild_iv_init();
	return rc;
}

static int
fini(void)
{
	rebuild_status_completed_remove(NULL);

	if (rebuild_gst.rg_stop_cond)
		ABT_cond_free(&rebuild_gst.rg_stop_cond);

	ABT_mutex_free(&rebuild_gst.rg_lock);
	ABT_rwlock_free(&rebuild_gst.rg_ttl_rwlock);

	rebuild_iv_fini();
	return 0;
}

static int
rebuild_cleanup(void)
{
	/* abort all rebuild process */
	ds_rebuild_leader_abort_all();
	return 0;
}

static int
rebuild_get_req_attr(crt_rpc_t *rpc, struct sched_req_attr *attr)
{
	if (opc_get(rpc->cr_opc) == REBUILD_OBJECTS_SCAN ||
	    opc_get(rpc->cr_opc) == REBUILD_OBJECTS_STOP) {
		struct rebuild_scan_in *rsi = crt_req_get(rpc);

		sched_req_attr_init(attr, SCHED_REQ_MIGRATE, &rsi->rsi_pool_uuid);
	}

	return 0;
}

static struct dss_module_ops rebuild_mod_ops = {
    .dms_get_req_attr = rebuild_get_req_attr,
};

struct dss_module rebuild_module = {
    .sm_name        = "rebuild",
    .sm_mod_id      = DAOS_REBUILD_MODULE,
    .sm_ver         = DAOS_REBUILD_VERSION,
    .sm_proto_count = 1,
    .sm_init        = init,
    .sm_fini        = fini,
    .sm_cleanup     = rebuild_cleanup,
    .sm_proto_fmt   = {&rebuild_proto_fmt},
    .sm_cli_count   = {0},
    .sm_handlers    = {rebuild_handlers},
    .sm_key         = &rebuild_module_key,
    .sm_mod_ops     = &rebuild_mod_ops,
};

DEFINE_RPC_PROTOCOL(rebuild, DAOS_REBUILD_MODULE);
