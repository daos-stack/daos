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
	rebuild_leader_set_update_time(rgt, iv->riv_rank);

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
	int				rc;

	/* Get rt_global_scan_done before querying dms.dm_migrating status */
	global_scan_done = rpt->rt_global_scan_done;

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

	status->obj_count += dms.dm_obj_count;
	status->rec_count = dms.dm_rec_count;
	status->size = dms.dm_total_size;
	if (!global_scan_done || status->scanning || dms.dm_migrating)
		status->rebuilding = true;
	else
		status->rebuilding = false;

	if (status->status == 0 && dms.dm_status)
		status->status = dms.dm_status;

	ABT_mutex_unlock(rpt->rt_lock);

	D_DEBUG(DB_REBUILD,
		DF_RB " scanning %d/%d rebuilding=%s, obj_count=" DF_U64 ", "
		      "tobe_obj=" DF_U64 " rec_count=" DF_U64 " size= " DF_U64 "\n",
		DP_RB_RPT(rpt), status->scanning, status->status, status->rebuilding ? "yes" : "no",
		status->obj_count, status->tobe_obj_count, status->rec_count, status->size);
out:
	return rc;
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

/*
 * Whether this engine takes a request to migrate objects for the rebuild of version
 * \a rebuild_ver of the pool, see rebuild_migrate_req_check(). Called on the system xstream.
 *
 * An engine which was started again during a rebuild has no tracker of it. A source which
 * still has objects for it must not get an error for which the rebuild is ended and its
 * pool map changes are reverted, a drain for instance: the rebuild is to be tried again.
 */
int
ds_rebuild_migrate_check(uuid_t pool_uuid, uint32_t rebuild_ver)
{
	struct rebuild_tgt_pool_tracker *rpt;
	uint32_t                         running_ver;
	bool                             tracked = false;
	int                              rc;

	ds_rebuild_running_query(pool_uuid, -1, &running_ver, NULL, NULL);
	/* Also one which is finishing, which rpt_lookup() does not return. */
	d_list_for_each_entry(rpt, &rebuild_gst.rg_tgt_tracker_list, rt_list) {
		if (uuid_compare(rpt->rt_pool_uuid, pool_uuid) == 0) {
			tracked = true;
			break;
		}
	}

	rc = rebuild_migrate_req_check(tracked, running_ver, rebuild_ver);
	if (rc == -DER_STALE)
		DL_INFO(rc,
			DF_UUID ": objects to migrate for the rebuild of version %u, but "
				"this engine has no rebuild of the pool: started again?",
			DP_UUID(pool_uuid), rebuild_ver);
	return rc;
}

/*
 * Restart rebuild if \a rank, which is alive (again), was started again during the rebuild:
 * while its own part was not finished, or while other ranks may still read from it.
 *
 * An engine which is started again has no tracker of the rebuild: its own part of the rebuild
 * is lost; it does not get the rebuild epoch, so it refuses the reads of the migration for
 * ever (see check_read_rebuild_fense()), and nothing pauses its EC aggregation for the
 * rebuild. That it had reported its pull done does not help the ranks which still pull from
 * it. So the rebuild is given up and tried again, with a new scan on participating engines
 * when the same leader retries with a new generation.
 *
 * But the event does not prove that the engine was started again: a rank which refuted a
 * suspicion gets a newer incarnation too. So nothing is given up here, whether \a rank
 * reported pull done or not. Nothing is done if
 * - all the ranks have reported pull done: nobody reads from \a rank for this rebuild any
 *   more; or
 * - the event is not of a newer incarnation than the one \a rank had when this rebuild began:
 *   it is the engine which got the scan (an event which is repeated, or which arrives late).
 * Otherwise the rank is marked. From then on the leader observes the status updates of the
 * rank and gives the rebuild up if it gets none for REBUILD_ALIVE_GRACE seconds, see
 * rebuild_leader_alive_observe().
 *
 * \a incarnation is the one of the event, 0 if it is not known. A rebuild which is given up
 * or has failed already is left as it is: its first error and rank decide what follows.
 *
 * See rebuild_alive_decide() and pool_restart_rebuild_if_rank_wip().
 */
void
ds_rebuild_restart_if_rank_wip(uuid_t pool_uuid, d_rank_t rank, uint64_t incarnation)
{
	struct rebuild_global_pool_tracker	*rgt;
	struct rebuild_server_status            *status;
	bool                                     failed;
	bool                                     all_done;
	int					 i;

	rgt = rebuild_global_pool_tracker_lookup(pool_uuid, -1, -1);
	if (rgt == NULL)
		return;

	if (rgt->rgt_status.rs_state != DRS_IN_PROGRESS) {
		rgt_put(rgt);
		return;
	}

	for (i = 0; i < rgt->rgt_servers_number; i++) {
		status = &rgt->rgt_servers[i];
		if (status->rank != rank)
			continue;

		failed = rgt->rgt_abort || rgt->rgt_status.rs_errno != 0;
		/*
		 * Whether all the ranks are pull done is looked at by the decision only for a
		 * rebuild which has not failed, and it cannot be for a rank which is not pull
		 * done: not walked through otherwise.
		 */
		all_done = !failed && status->pull_done && is_rebuild_global_pull_done(rgt);
		switch (rebuild_alive_decide(failed, all_done,
					     max(status->incarnation, status->alive_incarnation),
					     incarnation)) {
		case RB_ALIVE_OBSERVE:
			/*
			 * Not given up at once: a newer incarnation is also what a rank gets
			 * which refuted a suspicion. See rebuild_leader_alive_observe(). The
			 * largest incarnation seen is what later events are compared with, so
			 * an event which is repeated is ignored above, and a still newer one
			 * does not start the wait again.
			 */
			D_INFO(DF_RB ": rank %d is alive, pull done %d, incarnation " DF_X64
				     " -> " DF_X64 ": its status updates are observed%s\n",
			       DP_RB_RGT(rgt), rank, status->pull_done, status->incarnation,
			       incarnation, status->alive_check == 0 ? "" : " already");
			rebuild_alive_mark(status, ABT_get_wtime(), incarnation);
			break;
		default:
			D_INFO(DF_RB ": rank %d is alive, nothing to do: abort %d, " DF_RC
				     ", pull done %d, incarnation " DF_X64 " -> " DF_X64 "\n",
			       DP_RB_RGT(rgt), rank, rgt->rgt_abort,
			       DP_RC(rgt->rgt_status.rs_errno), status->pull_done,
			       status->incarnation, incarnation);
			break;
		}
		rgt_put(rgt);
		return;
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
		/* Test only: an active rebuild without error tells the pull done of a rank. */
		if (DAOS_FAIL_CHECK(DAOS_REBUILD_QUERY_PULL_DONE) &&
		    rgt->rgt_opc == RB_OP_REBUILD && !rgt->rgt_abort &&
		    status->rs_state == DRS_IN_PROGRESS && status->rs_errno == 0) {
			struct rebuild_server_status *st;

			st = rebuild_server_get_status(rgt, (d_rank_t)daos_fail_value_get());
			if (st != NULL)
				status->rs_fail_rank = st->pull_done
							   ? DAOS_REBUILD_QUERY_PD_DONE
							   : DAOS_REBUILD_QUERY_PD_PENDING;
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
	 * rebuild is queued) must NOT latch rgt_stop_admin. */
	if (rgt->rgt_finish == RB_FINISH_NONE && !rgt->rgt_reverting &&
	    (rgt->rgt_abort || (rgt->rgt_opc == RB_OP_FAIL_RECLAIM && rc == 0)))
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
 * The ranks which were reported alive with a newer incarnation, see
 * ds_rebuild_restart_if_rank_wip(): if the leader got no status update of such a rank for
 * REBUILD_ALIVE_GRACE seconds, the engine is taken as started again (it has no tracker and
 * sends none) and the rebuild is given up, to be tried again. A rank stays observed until
 * then, or until there is nothing to observe any more. See rebuild_alive_observe().
 */
static void
rebuild_leader_alive_observe(struct rebuild_global_pool_tracker *rgt)
{
	struct rebuild_server_status *status;
	double                        now      = ABT_get_wtime();
	bool                          all_done = false;
	bool                          checked  = false;
	bool                          failed;
	int                           i;

	for (i = 0; i < rgt->rgt_servers_number; i++) {
		status = &rgt->rgt_servers[i];
		if (status->alive_check == 0)
			continue;

		/* Looked at for each rank: the first one which gives the rebuild up decides. */
		failed = rgt->rgt_abort || rgt->rgt_status.rs_errno != 0;
		if (!failed && !checked) {
			all_done = is_rebuild_global_pull_done(rgt);
			checked  = true;
		}
		switch (rebuild_alive_observe(failed, all_done, status->alive_check,
					      status->last_update, now)) {
		case RB_OBSERVE_WAIT:
			continue;
		case RB_OBSERVE_ABORT:
			D_INFO(DF_RB ": abort rebuild because rank %d is suspected to have been "
				     "started again, pull done %d: no status update received "
				     "for %.1f seconds, incarnation " DF_X64 " -> " DF_X64 "\n",
			       DP_RB_RGT(rgt), status->rank, status->pull_done,
			       now - max(status->alive_check, status->last_update),
			       status->incarnation, status->alive_incarnation);
			rgt->rgt_status.rs_errno     = -DER_STALE;
			rgt->rgt_abort               = 1;
			rgt->rgt_status.rs_fail_rank = status->rank;
			break;
		default:
			break;
		}
		status->alive_check = 0;
	}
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
		 */
		if (rgt->rgt_leader_term < pool->sp_iv_ns->iv_master_term &&
		    (rgt->rgt_opc == RB_OP_FAIL_RECLAIM || rgt->rgt_opc == RB_OP_RECLAIM)) {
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

		/* A rank which may have been started again. */
		rebuild_leader_alive_observe(rgt);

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
		struct swim_member_state state;

		rgt->rgt_servers_sorted[i]      = &rgt->rgt_servers[i];
		rgt->rgt_servers[i].rank        = doms[i].do_comp.co_rank;
		rgt->rgt_servers[i].last_update = now;
		/* To tell later whether an engine was started again, see
		 * ds_rebuild_restart_if_rank_wip(). */
		if (crt_rank_state_get(crt_group_lookup(NULL), doms[i].do_comp.co_rank, &state) ==
		    0)
			rgt->rgt_servers[i].incarnation = state.sms_incarnation;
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
	int	rc = 0;

	D_DEBUG(DB_REBUILD, DF_RB " create rebuild iv\n", DP_UUID(pool->sp_uuid), rebuild_ver,
		rebuild_gen, RB_OP_STR(rebuild_op));

	if (rebuild_op == RB_OP_UPGRADE || rebuild_op == RB_OP_RECLAIM ||
	    rebuild_op == RB_OP_FAIL_RECLAIM) {
		rc = 1;
	} else {
		int i;

		D_ASSERT(tgts != NULL && tgts->pti_number > 0);
		/* check the status of the target and decide the rebuild operation, i.e. does
		 * it need rebuild/reintegrate or only changing the target status
		 */
		for (i = 0; i < tgts->pti_number; i++) {
			struct pool_target *target;
			int ret;

			ret = pool_map_find_target(pool->sp_map, tgts->pti_ids[i].pti_id,
						   &target);
			if (ret <= 0)
				continue;

			D_ASSERT(target != NULL);
			if ((target->ta_comp.co_status == PO_COMP_ST_UP) &&
			     target->ta_comp.co_in_ver <= rebuild_ver) {
				rc = 1;
				break;
			}

			if ((target->ta_comp.co_status & (PO_COMP_ST_DOWN | PO_COMP_ST_DRAIN)) &&
			     target->ta_comp.co_fseq <= rebuild_ver) {
				rc = 1;
				break;
			}
		}
	}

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
	int			rc;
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
		d_rank_list_t	up_ranks = { 0 };
		int		i;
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

	rc = ds_pool_bcast_create(dss_get_module_info()->dmi_ctx, pool, DAOS_REBUILD_MODULE,
				  REBUILD_OBJECTS_SCAN, rebuild_ver, &rpc, NULL, excluded, NULL);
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
	if (rebuild_op == RB_OP_RECLAIM || rebuild_op == RB_OP_FAIL_RECLAIM)
		D_ASSERT(rgt->rgt_reclaim_epoch != 0);

	rsi->rsi_reclaim_epoch = rgt->rgt_reclaim_epoch;
	rsi->rsi_layout_ver = layout_version;
	rsi->rsi_tgts_num = tgts_failed->pti_number;
	rsi->rsi_rebuild_op = rebuild_op;
	crt_group_rank(pool->sp_group,  &rsi->rsi_master_rank);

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
		       uint64_t delay_sec)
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
	merge_task = rebuild_queue_merge_target(prev, next, rebuild_op);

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

/**
 * Initiate the rebuild process, i.e. sending rebuild requests to every target
 * to find out the impacted objects.
 * 0: does not really need rebuild.
 * 1: rebuild job is started successfully.
 * < 0: failed.
 */
static int
rebuild_leader_start(struct ds_pool *pool, struct rebuild_task *task,
		     struct rebuild_global_pool_tracker **p_rgt)
{
	uint64_t        leader_term, rebuild_leader_term;
	uint32_t        leader_rank, rebuild_leader_rank;
	uint32_t	version;
	uint32_t        generation;
	int		rc;

	rc = ds_pool_svc_term_get(pool->sp_uuid, &leader_term);
	if (rc) {
		D_ERROR("Get pool service term failed: "DF_RC"\n",
			DP_RC(rc));
		return rc;
	}
	leader_rank = dss_self_rank();

	/* If this happened due to leader switch, then do not need update generation.
	 * If on the same PS leader, it retry the rebuild/reclaim on same version, should bump
	 * the generation.
	 */
	ds_rebuild_running_query_adv(pool->sp_uuid, -1, &version, NULL, &generation,
				     &rebuild_leader_rank, &rebuild_leader_term);
	if (task->dst_rebuild_op == RB_OP_RECLAIM || task->dst_rebuild_op == RB_OP_FAIL_RECLAIM ||
	    (version < task->dst_map_ver) ||
	    (version == task->dst_map_ver && leader_rank == rebuild_leader_rank &&
	     leader_term == rebuild_leader_term))
		generation = ++pool->sp_rebuild_gen;

	rc = rebuild_prepare(pool, task->dst_map_ver, generation,
			     leader_term, task->dst_reclaim_eph, &task->dst_tgts,
			     task->dst_rebuild_op, p_rgt);
	if (rc <= 0)
		return rc;

	D_ASSERT(*p_rgt != NULL);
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
	rc = rebuild_scan_broadcast(pool, *p_rgt, &task->dst_tgts, task->dst_new_layout_version,
				    task->dst_rebuild_op);
	if (rc)
		DL_ERROR(rc, DF_RB ": object scan failed", DP_RB_RGT(*p_rgt));
	else
		rc = 1;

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

	/* Only called if task failed. Whether to log is also based on do_map_revert argument */

	/* Do not retry if the administrator manually stopped the rebuild */
	if (rgt->rgt_stop_admin) {
		*opc = RB_OP_NONE;
		return false;
	}

	/* retry with network error, since the pool map will be changed accordingly, so
	 * rebuild job can be fixed by the new pool map anyway.
	 */
	if (rebuild_retryable_err(error)) {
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

	DL_CDEBUG(error, DLOG_ERR, DLOG_INFO, error, DF_UUID " opc %u/%u, revert pool map",
		  DP_UUID(task->dst_pool_uuid), task->dst_rebuild_op, task->dst_map_ver);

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
 * \return	0 if the targets are completed; a negative error if the task was handed over,
 *		see rebuild_handed_over(): nothing must be scheduled for it then.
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

		rgt->rgt_finish = RB_FINISH_ACTIVE;
		if (DAOS_FAIL_CHECK(DAOS_REBUILD_FINISH_FAIL))
			rc = -DER_NOMEM;
		else
			rc =
			    ds_pool_rebuild_finish(pool->sp_uuid, rgt->rgt_leader_term,
						   task->dst_map_ver, &task->dst_tgts, reclaim_ver);
		if (rc == 0 || rebuild_err_handover(rc))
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
	if (rc != 0)
		DL_INFO(rc, DF_RB " is handed over, targets not completed", DP_RB_RGT(rgt));

	return rc;
}

static int
rebuild_task_complete_schedule(struct rebuild_task *task, struct ds_pool *pool,
			       struct rebuild_global_pool_tracker *rgt, uint32_t obj_reclaim_ver,
			       int ret)
{
	uint64_t     delay_sec = 5; /* reschedule next op at now + 5 seconds time */
	daos_epoch_t next_eph;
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

		rc = ds_rebuild_schedule(
		    pool, task->dst_map_ver, task->dst_reclaim_eph, task->dst_new_layout_version,
		    &task->dst_tgts, task->dst_rebuild_op, task->dst_retry_rebuild_op,
		    task->dst_retry_map_ver, task->dst_stop_admin,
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
		    !rebuild_retryable_err(rgt->rgt_status.rs_errno))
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
			rc = ds_rebuild_schedule(
			    pool, task->dst_map_ver, next_eph, task->dst_new_layout_version,
			    &task->dst_tgts, task->dst_rebuild_op, task->dst_retry_rebuild_op,
			    task->dst_retry_map_ver, task->dst_stop_admin || rgt->rgt_stop_admin,
			    task, delay_sec);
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
				rc = ds_rebuild_schedule(
				    pool, task->dst_reclaim_ver - 1 /* map_ver */, next_eph,
				    task->dst_new_layout_version, &task->dst_tgts,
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

			rc = ds_rebuild_schedule(
			    pool, task->dst_reclaim_ver - 1 /* map_ver */, next_eph,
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

		rc = ds_rebuild_schedule(
		    pool, task->dst_map_ver, next_eph, task->dst_new_layout_version,
		    &task->dst_tgts, retry_opc /* rebuild_op*/, 0 /* retry_rebuild_op */,
		    0 /* retry_map_ver */, false /* stop_admin */, task, delay_sec);
		DL_CDEBUG(rc, DLOG_ERR, DLOG_INFO, rc,
			  DF_RB ": errno " DF_RC ", schedule retry of original %u(%s)",
			  DP_RB_RGT(rgt), DP_RC(rgt->rgt_status.rs_errno), retry_opc,
			  RB_OP_STR(retry_opc));
	} else if (task->dst_rebuild_op == RB_OP_REBUILD || task->dst_rebuild_op == RB_OP_UPGRADE) {
		/* Schedule reclaim for successful op:Rebuild
		 * (exclude/drain/reintegrate/extend/upgrade). */
		rgt->rgt_status.rs_state = DRS_IN_PROGRESS;

		obj_reclaim_ver = obj_reclaim_ver > 0 ? obj_reclaim_ver : task->dst_map_ver;
		rc              = ds_rebuild_schedule(
                    pool, obj_reclaim_ver, rgt->rgt_reclaim_epoch, task->dst_new_layout_version,
                    &task->dst_tgts, RB_OP_RECLAIM, RB_OP_NONE /* retry_rebuild_op */,
                    0 /* retry_map_ver */, false /* stop_admin */, task, delay_sec);
		DL_CDEBUG(rc, DLOG_ERR, DLOG_INFO, rc, DF_RB ": errno " DF_RC ", schedule %u(%s)",
			  DP_RB_RGT(rgt), DP_RC(rgt->rgt_status.rs_errno), RB_OP_RECLAIM,
			  RB_OP_STR(RB_OP_RECLAIM));
	}

complete:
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
			rc = ds_rebuild_schedule(
			    pool, task->dst_retry_map_ver, rgt->rgt_reclaim_epoch,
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
		rc1 = ds_rebuild_schedule(pool, task->dst_retry_map_ver, rgt->rgt_reclaim_epoch,
					  task->dst_new_layout_version, &task->dst_tgts,
					  task->dst_retry_rebuild_op,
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
	int					rc;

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

	rc = crt_group_rank(pool->sp_group, &myrank);
	D_ASSERT(rc == 0);
	rc = rebuild_notify_ras_start(&task->dst_pool_uuid, task->dst_map_ver,
				      RB_OP_STR(task->dst_rebuild_op));
	if (rc)
		D_ERROR(DF_UUID": failed to send RAS event\n",
			DP_UUID(task->dst_pool_uuid));

	rc = rebuild_leader_start(pool, task, &rgt);
	if (rc == 0) {
		D_PRINT("%s [canceled] (pool "DF_UUID" ver=%u/%u)\n",
			RB_OP_STR(task->dst_rebuild_op), DP_UUID(task->dst_pool_uuid),
			task->dst_map_ver, task->dst_reclaim_ver);
		D_GOTO(output, rc);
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

	rc = 0;
	/* Start leader tracking ULT to wait until rebuild finished */
	rebuild_leader_status_check(pool, task->dst_rebuild_op, rgt);
done:
	D_ASSERT(rgt != NULL);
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
	rebuild_task_complete_schedule(task, pool, rgt, obj_reclaim_ver, rc);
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
	struct rebuild_global_pool_tracker	*rgt;
	struct rebuild_global_pool_tracker	*rgt_tmp;
	struct rebuild_task			*task;
	struct rebuild_task			*task_tmp;

	/* Remove the rebuild tasks from queue list */
	d_list_for_each_entry_safe(task, task_tmp, &rebuild_gst.rg_queue_list,
				   dst_list) {
		if (uuid_compare(task->dst_pool_uuid, pool_uuid) == 0 &&
		    (ver == (unsigned int)(-1) || task->dst_map_ver == ver))
			rebuild_task_destroy(task);
	}

	/* Only stream 0 will access the list */
	d_list_for_each_entry_safe(rgt, rgt_tmp, &rebuild_gst.rg_global_tracker_list,
				   rgt_list) {
		if (uuid_compare(rgt->rgt_pool_uuid, pool_uuid) == 0 &&
		    (ver == (unsigned int)(-1) || rgt->rgt_rebuild_ver == ver) &&
		    (gen == (unsigned int)(-1) || rgt->rgt_rebuild_gen == gen) &&
		    (term == (uint64_t)(-1) || rgt->rgt_leader_term == term))
			rgt_leader_abort(rgt);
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
	struct rebuild_task     *cur_task = cur_taskp;
	struct rebuild_task     *new_task;
	d_list_t		*inserted_pos;
	int			rc = 0;
	uint64_t		cur_ts = 0;

	D_ASSERT(dss_get_module_info()->dmi_xs_id == 0);
	D_ASSERT(rebuild_op != RB_OP_NONE);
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
		rc =
		    rebuild_try_merge_tgts(pool, map_ver, rebuild_op, reclaim_eph, tgts, delay_sec);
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
	return rc;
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
		if (status.scanning == 0 || rpt->rt_abort ||
		    status.status != 0) {
			iv.riv_scan_done = 1;
			rpt->rt_scan_done = 1;
		}

		/* Only global scan is done, then pull is trustable */
		if ((rpt->rt_global_scan_done && !status.rebuilding) ||
		     rpt->rt_abort)
			iv.riv_pull_done = 1;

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
			iv.riv_dtx_resyc_version =
			    rpt->rt_ec_paused ? rpt->rt_pool->sp_dtx_resync_version : 0;
			/* Cart does not support failure recovery yet, let's
			 * send the status to root for now. FIXME
			 */
			if (DAOS_FAIL_CHECK(DAOS_REBUILD_TGT_IV_UPDATE_FAIL))
				rc = -DER_INVAL;
			else
				rc = rebuild_iv_update(ns, &iv,
						       CRT_IV_SHORTCUT_TO_ROOT,
						       CRT_IV_SYNC_NONE, false);
			if (rc == 0) {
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
				DL_WARN(rc, DF_RB " rebuild iv update failed", DP_RB_RPT(rpt));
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

		sched_req_sleep(rpt->rt_ult, RBLD_CHECK_INTV);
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
int
rebuild_tgt_prepare(struct ds_pool *pool, struct rebuild_scan_in *rsi,
		    struct rebuild_tgt_pool_tracker **p_rpt)
{
	struct rebuild_tgt_pool_tracker	*rpt = NULL;
	struct rebuild_pool_tls		*pool_tls;
	daos_prop_t			prop = { 0 };
	struct daos_prop_entry		*entry;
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
		rebuild_pool_tls_destroy(pool_tls);
		D_GOTO(out, rc);
	}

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
	if (opc_get(rpc->cr_opc) == REBUILD_OBJECTS_SCAN) {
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
