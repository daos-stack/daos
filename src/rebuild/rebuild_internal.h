/**
 * (C) Copyright 2017-2024 Intel Corporation.
 * (C) Copyright 2025-2026 Hewlett Packard Enterprise Development LP
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
/**
 * rebuild: rebuild internal.h
 *
 */

#ifndef __REBUILD_INTERNAL_H__
#define __REBUILD_INTERNAL_H__

#include <stdint.h>
#include <abt.h>
#include <uuid/uuid.h>
#include <daos/rpc.h>
#include <daos/btree.h>
#include <daos/pool_map.h>
#include <daos_srv/daos_engine.h>
#include <daos_srv/rebuild.h>

/* Track the pool rebuild status on each target, which exists on
 * all server targets. Then each target will report its rebuild
 * status to the global pool tracker(see below) on the master node,
 * which is used to track the rebuild status globally.
 */
struct rebuild_tgt_pool_tracker {
	/** pin the pool during the rebuild */
	struct ds_pool		*rt_pool;
	struct sched_request	*rt_ult;

	/** the current version being rebuilt, only used by leader */
	uint32_t		rt_rebuild_ver;

	/* rebuild generation, will increase for each re-schedule */
	uint32_t		rt_rebuild_gen;

	/** the current rebuild operation */
	daos_rebuild_opc_t	rt_rebuild_op;

	/** rebuild pool/container hdl uuid */
	uuid_t			rt_poh_uuid;
	uuid_t			rt_coh_uuid;

	/* Link it to the rebuild_global tracker_list */
	d_list_t		rt_list;
	ABT_mutex		rt_lock;
	uuid_t			rt_pool_uuid;
	/* to be rebuilt tree */
	struct btr_root		rt_tobe_rb_root;
	daos_handle_t		rt_tobe_rb_root_hdl;
	/* already rebuilt tree, only used for initiator */
	struct btr_root		rt_rebuilt_root;
	daos_handle_t		rt_rebuilt_root_hdl;
	/* number of obj records in rebuilt tree */
	unsigned int		rt_rebuilt_obj_cnt;
	d_rank_list_t		*rt_svc_list;
	d_rank_t                 rt_rank;
	int			rt_refcount;
	uint32_t		rt_tgts_num;
	uint64_t		rt_leader_term;
	/* Wait for other to release the rpt, so the target
	 * can be go ahead to finish the rebuild.
	 */
	ABT_cond		rt_fini_cond;

	/* # to-be-rebuilt objs */
	uint64_t		rt_reported_toberb_objs;
	/* reported # rebuilt objs */
	uint64_t		rt_reported_obj_cnt;
	uint64_t		rt_reported_rec_cnt;
	uint64_t		rt_reported_size;
	/* global stable epoch to use for rebuilding the data */
	uint64_t		rt_stable_epoch;
	/*
	 * enum ds_rebuild_incomplete: why this execution is not known to be complete on this
	 * rank. Set by any xstream, never cleared; gone with the tracker.
	 */
	ATOMIC uint32_t          rt_incomplete;
	/*
	 * Objects which the scan of a target hands to another target of this rank, see
	 * rebuild_object_local(), and which the migration did not take over yet: the scan of
	 * the rank is not done before. And the first error of one of them.
	 */
	ATOMIC uint32_t          rt_local_pending;
	ATOMIC int32_t           rt_local_status;
	/*
	 * REBUILD_SCAN_STRICT of the scan which created the tracker: set before the tracker
	 * can be found, never changed. And whether it was prepared to the end: a request of
	 * a strict execution is not let in before, see ds_rebuild_exec_hold().
	 */
	bool                     rt_strict;
	bool                     rt_ready;
	/*
	 * Of a strict execution: the pool service leader granted this very tracker its
	 * execution, by its answer to an application, see rebuild_admit(). Before, no
	 * migration request is let in, nothing is scanned and nothing is reported.
	 */
	bool                     rt_confirmed;
	/*
	 * What tells this tracker from another one of the same execution on this rank: an
	 * HLC taken when it is created, never 0.
	 */
	uint64_t                 rt_instance;

	/*
	 * The migration requests which were let in, see ds_rebuild_exec_hold(), and have not
	 * queued yet what they brought. And whether no request is let in anymore: from the
	 * moment every rank is done with its scan, see rebuild_tgt_query(). The last state of
	 * the rank is taken after both.
	 */
	ATOMIC uint32_t          rt_enqueuing;
	bool                     rt_admit_closed;

	/*
	 * The targets of this rank which took part in this execution, by target id, and how
	 * many: fixed when it is prepared. One which joins later is not added.
	 */
	bool                    *rt_tgts;
	uint32_t                 rt_tgts_nr;

	/* Only used by reclaim job to discard those half-rebuild data */
	uint64_t                 rt_reclaim_epoch;
	uint32_t		rt_leader_rank;

	/* Global dtx resync version */
	uint32_t		rt_global_dtx_resync_version;

	ABT_cond		rt_global_dtx_wait_cond;
	/* new layout version for upgrade rebuild */
	uint32_t		rt_new_layout_ver;

	/* clang-format off */
	unsigned int		rt_lead_puller_running:1,
				rt_abort:1,
				/* re-report #rebuilt cnt per master change */
				rt_re_report:1,
				rt_finishing:1,
				rt_scan_done:1,
				rt_global_scan_done:1,
				rt_global_done:1,
				/* EC aggregation paused on all local targets */
				rt_ec_paused:1;
	/* clang-format on */
};

#define RIV_CPL_VALID (1ULL << 63)
/* in riv_complete as well: the report is of a strict execution, see REBUILD_SCAN_STRICT */
#define RIV_STRICT    (1ULL << 62)
/*
 * in riv_complete as well: an application, by which the tracker of a strict execution asks
 * the leader whether it may run it. It carries no progress; riv_status is an error which
 * the tracker met before it was granted.
 */
#define RIV_APPLY     (1ULL << 61)

struct rebuild_server_status {
	d_rank_t	rank;
	double          last_update;
	uint32_t	dtx_resync_version;
	uint32_t        scan_done : 1, pull_done : 1,
	    /* a report with RIV_CPL_VALID came with or after "pull done" */
	    cpl_final : 1,
	    /* the scan of this execution was sent to it, see rebuild_scan_broadcast() */
	    scan_sent : 1;
	/* the instance of the tracker of the rank which was granted this execution, 0: none */
	uint64_t granted;
	/* the incarnation of the rank when the scan was sent to it, 0: not known */
	uint64_t incarnation;
	/* enum ds_rebuild_incomplete of all its reports */
	uint32_t incomplete;
};

/* Track the rebuild status globally */
struct rebuild_global_pool_tracker {
	/* rebuild status */
	struct daos_rebuild_status	rgt_status;

	struct sched_request	*rgt_ult;
	/* link to rebuild_global.rg_global_tracker_list */
	d_list_t	rgt_list;

	/* the pool uuid */
	uuid_t		rgt_pool_uuid;

	/** rebuild status for each server */
	struct rebuild_server_status *rgt_servers;

	/** timestamps for the global operation */
	double rgt_last_warn_ts;          /* time of most recent warning log for "slow engines" */
	double rgt_scan_warn_deadline_ts; /* time after which to warn that scan may be hung */
	double rgt_pull_warn_deadline_ts; /* time after which to warn that pull may be hung */

	/** indirect indices for binary search by rank */
	struct rebuild_server_status  **rgt_servers_sorted;

	/** the current version being rebuilt */
	uint32_t	rgt_rebuild_ver;

	/** global resync dtx version */
	uint32_t	rgt_dtx_resync_version;

	/** number of rgt_server_status */
	uint32_t	rgt_servers_number;

	uint32_t	rgt_rebuild_gen;

	/* The term of the current rebuild leader */
	uint64_t	rgt_leader_term;

	uint64_t	rgt_time_start;

	/* Stable epoch of the rebuild, the minimum epoch from
	 * all rebuilding targets
	 */
	uint64_t	rgt_stable_epoch;

	/* reclaim epoch of the rebuild, which is used to discard
	 * the half-rebuild data if rebuild fails
	 */
	uint64_t	rgt_reclaim_epoch;

	ABT_mutex	rgt_lock;
	/* The current rebuild is done on the leader */
	ABT_cond	rgt_done_cond;

	uint32_t	rgt_refcount;

	uint32_t	rgt_opc;
	/* Once migration succeeds, late target errors cannot change its result. */
	enum {
		RB_FINISH_NONE,
		RB_FINISH_ACTIVE,
		RB_FINISH_BACKOFF,
		RB_FINISH_PAUSED,
	} rgt_finish;
	unsigned int rgt_abort : 1,                /* abort: kill rebuild */
	    rgt_init_scan : 1, rgt_stop_admin : 1, /* stop: admin has asked to kill rebuild */
	    rgt_include_up    : 1,                 /* include UP rank domain for FAIL_RECLAIM */
	    /* Migration of op:Rebuild failed and its targets are being reverted in the pool
	     * map: an admin stop is refused, the targets are reverted anyway.
	     */
	    rgt_reverting     : 1,
	    /* targets being reintegrated kept their data: no retry once the scan was sent */
	    rgt_reint_incr    : 1,
	    /* The leader gave this rebuild up, see rgt_leader_abort(). Unlike rgt_abort, which
	     * is also set e.g. when the migration fails.
	     */
	    rgt_leader_cancel : 1,
	    /* only the notice to stop is sent, see REBUILD_OBJECTS_STOP */
	    rgt_stop_only     : 1,
	    /* REBUILD_SCAN_STRICT */
	    rgt_strict        : 1,
	    /* its scan was sent without an error: ranks may be granted, see rebuild_gate() */
	    rgt_open          : 1;

	/* only valid when rgt_include_up is true (FAIL_RECLAIM), the original rebuild version */
	uint32_t rgt_orig_rb_ver;
	uint32_t rgt_num_op_rb;            /* count of op:Rebuild attempts */
	uint32_t rgt_num_op_freclaim;      /* count of op:Fail_reclaim attempts */
	uint32_t rgt_num_op_rb_fail;       /* count of op:Rebuild failures */
	uint32_t rgt_num_op_freclaim_fail; /* count of failed op:Fail_reclaim (not good) */
};

/* Structure on raft replica nodes to serve completed rebuild status querying */
struct rebuild_status_completed {
	/* rebuild status */
	struct daos_rebuild_status	rsc_status;

	/* link to rebuild_global.rg_completed_list */
	d_list_t			rsc_list;

	/* the pool uuid */
	uuid_t				rsc_pool_uuid;
};

/* Structure on all targets to track all pool rebuilding */
struct rebuild_global {
	/* Link rebuild_tgt_pool_tracker on all targets.
	 * Can be inserted/deleted by system XS, be lookup by system XS or VOS target main XS.
	 * Be protected by rg_ttl_rwlock -
	 * system XS takes wrlock to insert/delete, VOS TGT XS takes rdlock to lookup,
	 * no lock needed for system XS to lookup.
	 */
	d_list_t	rg_tgt_tracker_list;

	/* Linked rebuild_global_pool_tracker on the master node,
	 * empty on other nodes.
	 * Only operated by stream 0, no need lock.
	 */
	d_list_t	rg_global_tracker_list;

	/**
	 * Completed rebuild status list on raft replica nodes,
	 * empty on other nodes.
	 * Only operated by stream 0, no need lock.
	 */
	d_list_t	rg_completed_list;

	/* Rebuild task running list */
	d_list_t	rg_running_list;

	/* Rebuild task queued list, on which tasks to be scheduled
	 * are linked.
	 */
	d_list_t	rg_queue_list;

	/* rwlock to protect rg_tgt_tracker_list */
	ABT_rwlock	rg_ttl_rwlock;

	ABT_mutex	rg_lock;
	ABT_cond	rg_stop_cond;
	/* how many pools is being rebuilt */
	unsigned int	rg_inflight;
	unsigned int	rg_rebuild_running:1,
			rg_abort:1;
};

/* Per target structure to track the rebuild status */
extern struct rebuild_global rebuild_gst;
extern unsigned int          rebuild_wait_ec_pause;

struct rebuild_task {
	d_list_t			dst_list;
	uuid_t				dst_pool_uuid;
	struct pool_target_id_list	dst_tgts;
	daos_rebuild_opc_t		dst_rebuild_op;

	/* Epoch to use for reclaim job for discarding the data
	 * of half-rebuild/reintegrated job.
	 */
	daos_epoch_t			dst_reclaim_eph;
	uint64_t			dst_schedule_time;
	uint32_t			dst_map_ver;
	uint32_t			dst_new_layout_version;
	/* Once the task fail, it will use reclaim version to
	 * reclaim those half-rebuild/reintegrated job.
	 */
	uint32_t			dst_reclaim_ver;

	/* For failed tasks that may be retried after RB_OP_FAIL_RECLAIM, original map ver and opc
	 */
	uint32_t                        dst_retry_map_ver;
	daos_rebuild_opc_t              dst_retry_rebuild_op;

	/* For dst_rebuild_op == RB_OP_FAIL_RECLAIM: If true, rebuild was stopped by admin.
	 * Then, on fail_reclaim finish, the pool rebuild state will be set to idle (NOT_STARTED).
	 */
	bool                            dst_stop_admin;

	/* The task gave back its rg_inflight slot while it waits to complete its targets in
	 * the pool map, see rebuild_finish_wait().
	 */
	bool                            dst_slot_released;

	/* Track how many tries for certain daos_rebuild_opc_t */
	uint32_t                        dst_num_op_rb; /* count of tries to run rebuild */
	uint32_t                        dst_num_op_reclaim;
	uint32_t                        dst_num_op_freclaim;
	uint32_t                        dst_num_op_upgrade;
	uint32_t                        dst_num_op_rb_fail; /* count of rebuild failures */
	uint32_t dst_num_op_freclaim_fail;                  /* count of Fail_recliam failures */

	/*
	 * The chain this task belongs to, see ds_pool_rebuild_chain_begin(): given to a
	 * rebuild or an upgrade when it is dispatched, and passed on to the cleanup which is
	 * scheduled for it and to the retries of that cleanup. A rebuild which is tried again
	 * is a chain of its own.
	 */
	struct ds_pool_rebuild_chain dst_chain;
	/* the pool service was asked to record the chain, whether the pool keeps it or not */
	bool                         dst_chain_begun;
	/* a cleanup: the pool map version of the rebuild or the upgrade it is the cleanup of */
	uint32_t                     dst_parent_ver;
	/*
	 * The schedule generation of the pool the task was queued in, see
	 * ds_rebuild_leader_begin(): what follows a task of a generation before is not queued.
	 */
	uint64_t                     dst_sched_gen;
	/* the migration of the chain is not known to be complete, see rebuild_incomplete() */
	bool                         dst_incomplete;
};

/* Per pool structure in TLS to check pool rebuild status
 * per xstream.
 */
struct rebuild_pool_tls {
	uuid_t		rebuild_pool_uuid;
	daos_handle_t	rebuild_tree_hdl; /*hold objects being rebuilt */
	d_list_t	rebuild_pool_list;
	uint64_t	rebuild_pool_obj_count;
	uint64_t	rebuild_pool_reclaim_obj_count;
	/** Upper bound of the epochs discarded by reclaim on this target, see reclaim_eph_init() */
	uint64_t        rebuild_pool_reclaim_eph;
	unsigned int	rebuild_pool_ver;
	uint32_t	rebuild_pool_gen;
	uint64_t        rebuild_pool_leader_term;
	uint64_t        rebuild_pool_obj_send_pending;
	/**
	 * Reports of an object which did not ask for the same work as the first one, seen by
	 * the scan of this xstream. "The task saw a conflict" is the OR of these over the
	 * xstreams, to be taken when they are collected: the tracker of the task is shared by
	 * the target xstreams and holds no flag for it.
	 */
	uint64_t        rebuild_pool_report_conflicts;
	int		rebuild_pool_status;
	unsigned int	rebuild_pool_scanning:1,
			rebuild_pool_scan_done:1;
};

/* per thread structure to track rebuild status for all pools */
struct rebuild_tls {
	/* rebuild_pool_tls will link here */
	d_list_t	rebuild_pool_list;
};

struct rebuild_root {
	struct btr_root	btr_root;
	daos_handle_t	root_hdl;
	unsigned int	count;
};

struct rebuild_tgt_query_info {
	int scanning;
	int status;
	uint64_t obj_count;
	uint64_t tobe_obj_count;
	uint64_t rec_count;
	uint64_t size;
	bool rebuilding;
	/* enum ds_rebuild_incomplete, as rt_incomplete was when it was asked */
	uint32_t  incomplete;
	/* the targets of rt_tgts which answered */
	uint32_t  tgt_nr;
	ABT_mutex lock;
};

void
rpt_incomplete(struct rebuild_tgt_pool_tracker *rpt, uint32_t why);

struct rebuild_iv {
	uuid_t		riv_pool_uuid;
	uint64_t	riv_toberb_obj_count;
	uint64_t	riv_obj_count;
	uint64_t	riv_rec_count;
	uint64_t	riv_size;
	uint64_t	riv_leader_term;
	uint64_t	riv_stable_epoch;
	/*
	 * RIV_CPL_VALID and the enum ds_rebuild_incomplete of the rank for this execution, as
	 * they are when the report is made: they are only set, never cleared. Zero from a
	 * rank which does not report it: nothing is known of what it left out.
	 */
	uint64_t        riv_complete;
	/* of a strict execution: rt_instance of the tracker which reports, and its operation */
	uint64_t        riv_instance;
	uint64_t        riv_op;
	uint32_t	riv_seconds;
	uint32_t	riv_dtx_resyc_version;
	uint32_t	riv_global_dtx_resyc_version;
	uint32_t        riv_rank;
	uint32_t        riv_master_rank;
	uint32_t        riv_ver;
	uint32_t        riv_rebuild_gen;
	uint32_t	riv_global_done:1,
			riv_global_scan_done:1,
			riv_scan_done:1,
			riv_pull_done:1,
			riv_sync:1;
	int32_t  riv_status;
	uint32_t riv_bukid; /* bucket ID */
};

extern struct dss_module_key rebuild_module_key;
static inline struct rebuild_tls *
rebuild_tls_get()
{
	return dss_module_key_get(dss_tls_get(), &rebuild_module_key);
}

void rpt_get(struct rebuild_tgt_pool_tracker *rpt);
void rpt_put(struct rebuild_tgt_pool_tracker *rpt);
void rpt_delete(struct rebuild_tgt_pool_tracker *rpt);

struct rebuild_pool_tls *
rebuild_pool_tls_lookup(uuid_t pool_uuid, unsigned int ver, uint32_t gen);

struct pool_map *rebuild_pool_map_get(struct ds_pool *pool);
void rebuild_pool_map_put(struct pool_map *map);

void rebuild_tgt_scan_handler(crt_rpc_t *rpc);
int rebuild_tgt_scan_aggregator(crt_rpc_t *source, crt_rpc_t *result,
				void *priv);
int rebuild_tgt_scan_pre_forward(crt_rpc_t *rpc, void *arg);

int rebuild_iv_fetch(void *ns, struct rebuild_iv *rebuild_iv);
int rebuild_iv_update(void *ns, struct rebuild_iv *rebuild_iv,
		      unsigned int shortcut, unsigned int sync_mode,
		      bool retry);
int rebuild_iv_ns_create(struct ds_pool *pool, uint32_t map_ver,
			 d_rank_list_t *exclude_tgts,
			 unsigned int master_rank);

int rebuild_iv_init(void);
int rebuild_iv_fini(void);

void
rebuild_tgt_status_check_ult(void *arg);

int
rebuild_tgt_prepare(struct ds_pool *pool, struct rebuild_scan_in *rsi, bool strict,
		    struct rebuild_tgt_pool_tracker **p_rpt);
void
rebuild_tgt_prepare_undo(struct rebuild_tgt_pool_tracker *rpt);

bool
rebuild_status_match(struct rebuild_tgt_pool_tracker *rpt,
		enum pool_comp_state states);

bool
is_rebuild_scanning_tgt(struct rebuild_tgt_pool_tracker *rpt);

typedef int (*rebuild_obj_insert_cb_t)(struct rebuild_root *cont_root,
				       uuid_t co_uuid, daos_unit_oid_t oid,
				       daos_epoch_t epoch, unsigned int shard,
				       unsigned int tgt_idx, unsigned int *cnt,
				       int ref);
int
rebuild_obj_insert_cb(struct rebuild_root *cont_root, uuid_t co_uuid,
		      daos_unit_oid_t oid, daos_epoch_t eph, unsigned int shard,
		      unsigned int tgt_idx, unsigned int *cnt, int ref);

int
rebuild_cont_obj_insert(daos_handle_t toh, uuid_t co_uuid, daos_unit_oid_t oid,
			daos_epoch_t epoch, unsigned int shard,
			unsigned int tgt_idx, unsigned int *cnt, int ref,
			rebuild_obj_insert_cb_t obj_cb);
int
rebuilt_btr_destroy(daos_handle_t btr_hdl);

struct rebuild_tgt_pool_tracker *
rpt_lookup(uuid_t pool_uuid, uint32_t opc, unsigned int ver, unsigned int gen);

void
rgt_get(struct rebuild_global_pool_tracker *rgt);

void
rgt_put(struct rebuild_global_pool_tracker *rgt);

struct rebuild_global_pool_tracker *
rebuild_global_pool_tracker_lookup(const uuid_t pool_uuid, unsigned int ver, unsigned int gen);

int
rebuild_global_status_update(struct rebuild_global_pool_tracker *master_rpt,
			     struct rebuild_iv *iv);

int
rebuild_leader_admit(struct rebuild_global_pool_tracker *rgt, struct rebuild_iv *iv);

int
rebuild_notify_ras_start(uuid_t *pool, uint32_t map_ver, char *op_str);

int
rebuild_notify_ras_end(uuid_t *pool, uint32_t map_ver, char *op_str, int op_rc);

void
rebuild_leader_abort(const uuid_t pool_uuid, unsigned int version, uint32_t rebuild_gen,
		     uint64_t term);
int
rebuild_obj_tree_destroy(daos_handle_t btr_hdl);

int
rebuild_rpc_protocol(uint8_t *protocol);
/*
 * Upper bound of the scan which reports objects to a migration. It is below DAOS_EPOCH_MAX:
 * no client writes or punches there, and a replica can have an object punch at
 * DAOS_EPOCH_MAX which a rebuild of an older version replayed for the object. That entry is
 * not to make the object look punched.
 */
#define REBUILD_SCAN_EPOCH (DAOS_EPOCH_MAX - 1)

#endif /* __REBUILD_INTERNAL_H_ */
