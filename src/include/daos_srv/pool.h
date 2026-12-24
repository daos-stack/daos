/*
 * (C) Copyright 2016-2024 Intel Corporation.
 * (C) Copyright 2025-2026 Hewlett Packard Enterprise Development LP
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
/**
 * \file
 *
 * ds_pool: Pool Server API
 */

#ifndef __DAOS_SRV_POOL_H__
#define __DAOS_SRV_POOL_H__

#include <endian.h>

#include <abt.h>
#include <daos/common.h>
#include <daos/lru.h>
#include <daos/pool_map.h>
#include <daos/rpc.h>
#include <daos/placement.h>
#include <daos_srv/vos_types.h>
#include <daos_pool.h>
#include <daos_security.h>
#include <gurt/telemetry_common.h>
#include <gurt/atomic.h>
#include <daos_srv/rdb.h>
#include <daos_srv/rsvc.h>
#include <daos_srv/pool_mod_reg.h>
#include <daos_srv/pool_agg_rule.h>

/* Pool service (opaque) */
struct ds_pool_svc;

/* age of an entry in svc_ops KVS before it may be evicted */
#define DEFAULT_SVC_OPS_ENTRY_AGE_SEC_MAX 300ULL

/* Pool map buffer cache */
struct ds_pool_map_bc {
	struct pool_buf *pmc_buf;
	crt_bulk_t       pmc_bulk;
	uint32_t         pmc_ref;
};

/*
 * Phase of the local pool discard flow (ds_pool.sp_discard_phase). Also the
 * wire/user-facing "phase" of the discard queries (pool_discard_rank_state
 * and "dmg pool query-discard"): a completed discard parks in DONE or FAILED
 * until the engine restarts (back to NEVER) or a new discard starts over.
 * The recorded source and map version identify the context of that discard,
 * not completion for the current exclusion/reintegration cycle.
 */
enum ds_pool_discard_phase {
	DS_POOL_DISCARD_NEVER = 0,  /* no discard since the engine started */
	DS_POOL_DISCARD_DISCARDING, /* VOS discard in progress */
	DS_POOL_DISCARD_QUIESCING,  /* discard done, waiting for NVMe GC to settle */
	DS_POOL_DISCARD_DONE,       /* cleanup succeeded; quiesce ended or was skipped */
	DS_POOL_DISCARD_FAILED,     /* last discard failed (see sp_discard_status) */
};

enum ds_pool_discard_source {
	DS_POOL_DISCARD_SOURCE_UNKNOWN = 0,
	DS_POOL_DISCARD_SOURCE_MANUAL,
	DS_POOL_DISCARD_SOURCE_AUTOMATIC,
};

/*
 * Pool object
 *
 * Caches per-pool information, such as the pool map.
 */
struct ds_pool {
	struct daos_llink	sp_entry;
	uuid_t			sp_uuid;	/* pool UUID */
	d_list_t		sp_hdls;
	ABT_rwlock		sp_lock;
	struct pool_map         *sp_map;
	struct ds_pool_map_bc   *sp_map_bc;
	uint32_t		sp_map_version;	/* temporary */
	uint32_t		sp_ec_cell_sz;
	uint64_t		sp_reclaim;
	uint64_t		sp_redun_fac;
	/* Performance Domain Affinity Level of EC object. */
	uint32_t		sp_ec_pda;
	/* Performance Domain Affinity Level of replicated object */
	uint32_t		sp_rp_pda;
	/* Performance Domain level */
	uint32_t		sp_perf_domain;
	uint32_t		sp_global_version;
	uint32_t		sp_space_rb;
	crt_group_t	       *sp_group;
	/* Size threshold to store data on backend bdev */
	uint32_t		sp_data_thresh;
	uint64_t                 sp_self_heal;
	ABT_mutex		sp_mutex;
	ABT_cond                 sp_fetch_hdls_cond;
	struct ds_iv_ns		*sp_iv_ns;
	uint32_t		*sp_states;	/* pool child state array */

	/* Used for EC aggregation epoch reporting */
	d_list_t		sp_ec_ephs_list;
	struct sched_request	*sp_ec_ephs_req;

	uint32_t                 sp_dtx_resync_version;
	uint32_t                 sp_dtx_resync_workers; /* Managed on the system xstream. */
	ATOMIC int               sp_stop_dtx_resync;    /* Also read by target workers. */
	/* Special pool/container handle uuid, which are
	 * created on the pool leader step up, and propagated
	 * to all servers by IV. Then they will be used by server
	 * to access the data on other servers.
	 */
	uuid_t			sp_srv_cont_hdl;
	uuid_t			sp_srv_pool_hdl;
	uint32_t sp_stopping : 1, sp_cr_checked : 1, sp_immutable : 1, sp_disable_rebuild : 1,
	    sp_disable_dtx_resync : 1, sp_incr_reint : 1, sp_hdl_fetched : 1,
	    sp_retry_dtx_resync : 1,
	    /* the properties of the pool reached this engine, see ds_pool_tgt_prop_update() */
	    sp_prop_known       : 1;
	/*
	 * enum ds_pool_enabled: whether the pool is enabled for the incremental
	 * reintegration, as the pool service leader told this engine with the properties,
	 * see ds_pool_tgt_prop_update(). DS_POOL_ENABLED_UNKNOWN from the start of the pool
	 * on this engine. Read it with ds_pool_incr_state().
	 */
	uint32_t                 sp_incr_enabled;
	/* The generation of the properties this engine has, see struct pool_iv_prop. */
	uint32_t                 sp_prop_seq;
	uint64_t                 sp_prop_term;
	/*
	 * The highest leader term of which a strict scan, or a notice to stop, of this pool
	 * reached this engine, and the highest rebuild generation of that term: a scan of a
	 * term before it is refused, see rebuild_tgt_scan_handler(). Written on the system
	 * xstream; they only grow, and are gone with the pool object.
	 */
	uint64_t                 sp_rb_term;
	uint32_t                 sp_rb_gen;
	/* pool_uuid + map version + leader term + rebuild generation define a
	 * rebuild job.
	 */
	uint32_t                 sp_rebuild_gen;
	/* counts the strict executions, see rebuild_strict_gen_next() */
	uint32_t                 sp_rebuild_strict_gen;
	/*
	 * The schedule generation of the rebuild tasks of the pool on this engine: it begins
	 * each time the engine becomes the pool service leader, ds_rebuild_leader_begin().
	 */
	uint64_t                 sp_rebuild_sched_gen;
	ATOMIC int               sp_discarding;
	ATOMIC int               sp_rebuilding;
	/* someone has already messaged this pool to for rebuild object/key enumeration */
	ATOMIC int               sp_rebuild_enum;

	int			sp_discard_status;

	/* Fields sp_discard_* below are protected by sp_mutex and updated by discard handlers/ULT.
	 */
	/* enum ds_pool_discard_phase; DONE/FAILED is retained for later queries. */
	uint32_t                 sp_discard_phase;
	/*
	 * Last success time after quiesce ends or is skipped (daos_getmtime_coarse()).
	 * Retained for DONE age queries; unchanged on start/failure; 0: no success yet.
	 */
	uint64_t                 sp_discard_done_time;
	/* enum ds_pool_discard_source; retained to report MANUAL/AUTOMATIC after completion. */
	uint32_t                 sp_discard_source;
	/*
	 * Manual: leader validation version; automatic: local snapshot; 0: unknown.
	 * Retained after completion to identify the discard's map context in queries.
	 */
	uint32_t                 sp_discard_map_version;
	/*
	 * Skip only the optional quiesce on reintegration.
	 * Reset to false on success, failure, or ULT creation failure.
	 */
	bool                     sp_discard_skip_quiesce;
	/*
	 * Requested quiesce seconds, used to match duplicate manual requests.
	 * Reset to 0 on success, failure, or ULT creation failure.
	 */
	uint32_t                 sp_discard_quiesce_sec;

	/** path to ephemeral metrics */
	char			sp_path[D_TM_MAX_NAME_LEN];

	/**
	 * Per-pool per-module metrics, see ${modname}_pool_metrics for the
	 * actual structure. Initialized only for modules that specified a
	 * set of handlers via dss_module::sm_metrics handlers and reported
	 * DAOS_SYS_TAG.
	 */
	void			*sp_metrics[DAOS_NR_MODULE];
	/** checksum scrubbing properties */
	uint64_t		sp_scrub_mode;
	uint64_t		sp_scrub_freq_sec;
	uint64_t		sp_scrub_thresh;
	/** WAL checkpointing properties */
	uint32_t                 sp_checkpoint_mode;
	uint32_t                 sp_checkpoint_freq;
	uint32_t                 sp_checkpoint_thresh;
	uint32_t		 sp_reint_mode;
	/* Hold wlock when recover container, rlock when handle container create/destroy RPC. */
	ABT_rwlock               sp_recov_lock;
	/* Preparation of the targets of this rank for a reintegration, an extension or a manual
	 * discard: struct pool_prep_tgt_state, see src/pool/srv_prep_tgt.c.
	 */
	void                    *sp_prep;
	/* Highest stable epoch of the rebuilds seen by this engine, set by the rebuild IV and never
	 * reset. Updates at or below it are rejected, see check_update_rebuild_race(), and EC
	 * aggregation rounds below it check for newer updates, see agg_stripe_has_newer().
	 */
	daos_epoch_t             sp_rebuild_epoch;
};

int ds_pool_lookup(const uuid_t uuid, struct ds_pool **pool);
void ds_pool_put(struct ds_pool *pool);
void ds_pool_get(struct ds_pool *pool);

/*
 * Pool handle object
 *
 * Stores per-handle information, such as the capabilities. References the pool
 * object.
 */
struct ds_pool_hdl {
	d_list_t		sph_entry;
	d_list_t		sph_pool_entry;
	uuid_t			sph_uuid;	/* of the pool handle */
	uint64_t		sph_flags;	/* user-provided flags */
	uint64_t		sph_sec_capas;	/* access capabilities */
	uint32_t		sph_global_ver; /* pool global version */
	uint32_t		sph_obj_ver;	/* pool obj layout version */
	struct ds_pool	       *sph_pool;
	int			sph_ref;
	d_iov_t			sph_cred;
};

/* clang-format off */
int ds_pool_hdl_lookup(const uuid_t pool_uuid, const uuid_t uuid, struct ds_pool_hdl **hdl_out);
struct ds_pool_hdl *ds_pool_hdl_lookup_cached(const uuid_t uuid);
void ds_pool_hdl_put(struct ds_pool_hdl *hdl);
/* clang-format on */

enum pool_child_state {
	POOL_CHILD_NEW	= 0,
	POOL_CHILD_STARTING,
	POOL_CHILD_STARTED,
	POOL_CHILD_STOPPING,
};

/*
 * Per-thread pool object
 *
 * Stores per-thread, per-pool information, such as the vos pool handle. And,
 * caches per-pool information, such as the pool map version, so that DAOS
 * object I/Os do not need to access global, parent ds_pool objects.
 */
struct ds_pool_child {
	d_list_t		spc_list;
	daos_handle_t		spc_hdl;	/* vos_pool handle */
	struct ds_pool		*spc_pool;
	uuid_t			spc_uuid;	/* pool UUID */
	struct sched_request	*spc_gc_req;	/* Track GC ULT */
	struct sched_request	*spc_flush_req;	/* Dedicated VEA flush ULT */
	struct sched_request	*spc_scrubbing_req; /* Track scrubbing ULT*/
	struct sched_request    *spc_chkpt_req;     /* Track checkpointing ULT*/
	d_list_t		spc_cont_list;
	d_list_t                 spc_srv_cont_hdl; /* Single server cont handle */

	uint32_t	spc_map_version;
	int		spc_ref;
	ABT_eventual	spc_ref_eventual;

	uint64_t                 spc_no_storage : 1; /* The pool shard has no storage. */
	/*
	 * The generation of the storage of the target: given by each start which opened the
	 * VOS pool, never twice, also not after a restart of the engine; 0 while the child is
	 * not started or has no storage. What was found or done on the target under one
	 * generation says nothing of the target under another: the pool child was restarted,
	 * or its storage replaced, in between. Read it with ds_pool_child_storage_gen().
	 */
	uint64_t                 spc_storage_gen;

	uint32_t	spc_reint_mode;
	uint32_t	*spc_state;	/* Pointer to ds_pool->sp_states[i] */
	/**
	 * Per-pool per-module metrics, see ${modname}_pool_metrics for the
	 * actual structure. Initialized only for modules that specified a
	 * set of handlers via dss_module::sm_metrics handlers and reported
	 * DAOS_TGT_TAG.
	 */
	void			*spc_metrics[DAOS_NR_MODULE];

	/* The remaining time (seconds) for waiting container local stable epoch (LSE). */
	int                      spc_remaining_wait_time;

	/*
	 * Set by the preparation of the target for a reintegration, an extension or a manual
	 * discard, see src/pool/srv_prep_freeze.c; read and written on the xstream of the
	 * target only.
	 *
	 * spc_prep_fence_ver: the pool service leader confirmed that the target is not UPIN
	 * in this pool map version, 0 if never. Nothing which relies on an older pool map
	 * may act on the target anymore. It is not reset: it is gone with the pool child.
	 *
	 * The gate of the global stable epochs: closed with the fence, open again once the
	 * target is UPIN in a newer pool map. An update of a global stable epoch is inside
	 * the gate from its checks to its end, see ds_pool_child_stable_gate_enter().
	 */
	uint32_t                 spc_prep_fence_ver;
	/*
	 * See ds_pool_child_rebuild_enter(). spc_prep_term, spc_prep_gen: the leader term of
	 * the preparation which raised the fence last, and the highest rebuild generation of
	 * that term which had reached this engine then.
	 */
	bool                     spc_prep_isolate;
	uint64_t                 spc_prep_term;
	uint32_t                 spc_prep_gen;
	bool                     spc_stable_gate_closed;
	uint32_t                 spc_stable_gate_users;
	/*
	 * The object requests at work on the target, see daos_srv/pool_mod_reg.h: they enter
	 * where spc_prep_fence_ver is checked and leave when their I/O context ends. The
	 * preparation waits for those which entered below its fence.
	 */
	struct ds_pool_mod_reg   spc_prep_reqs;
	/*
	 * The aggregation rounds, VOS and EC, of the containers of the target which were
	 * let in by ds_pool_child_agg_enter() and did not leave yet. The preparation waits
	 * until there is none. A count on the pool child and not the flags of the
	 * containers: a container is taken off the list of the pool child before its
	 * aggregation is stopped, and put on it after it is started.
	 */
	uint32_t                 spc_agg_rounds;
	/*
	 * For the tests of the above only, see DAOS_POOL_AGG_HOLD: rounds which were held
	 * and then not let in; rounds which are held after they entered; how often a
	 * preparation found the target busy with a round.
	 */
	uint32_t                 spc_agg_test_refused;
	uint32_t                 spc_agg_test_held_in;
	uint32_t                 spc_agg_test_busy_seen;
	/* DAOS_POOL_AGG_HOLD_CUT: bit 0 a VOS round, bit 1 an EC round */
	uint32_t                 spc_agg_test_cut;

	/*
	 * For the aggregation, see daos_srv/pool_agg_rule.h; on the xstream of the target.
	 *
	 * spc_gate_incr: the preparation which closed the gate last was granted the
	 * incremental mode by the pool service leader.
	 *
	 * spc_open_unconfirmed: the pool child was stopped, and the pool map was not got
	 * from the pool service again since it was started; spc_open_seq counts the stops.
	 * spc_confirming, spc_confirm_time: one ULT at a time asks, not more often than
	 * every few seconds, see ds_pool_child_agg_confirm().
	 */
	bool                     spc_gate_incr;
	/* See ds_pool_child_incr(); never cleared. */
	bool                     spc_incr_seen;
	bool                     spc_open_unconfirmed;

	bool                     spc_confirming;
	uint32_t                 spc_open_seq;
	uint64_t                 spc_confirm_time;
};

/*
 * Enter the gate of the global stable epochs of the target, on its xstream, before one of
 * them is updated; ds_pool_child_stable_gate_leave() after the update is stored and visible.
 *
 * \return	false if the gate is closed: the update is given up, the next one will come.
 */
bool
ds_pool_child_stable_gate_enter(struct ds_pool_child *child);
void
ds_pool_child_stable_gate_leave(struct ds_pool_child *child);

struct ds_pool_svc_op_key {
	uint64_t ok_client_time;
	uuid_t   ok_client_id;
	/* TODO: add a (cart) opcode to the key? */
};

struct ds_pool_svc_op_val {
	int  ov_rc;
	char ov_resvd[60];
};

static inline bool
ds_pool_is_rebuilding(struct ds_pool *pool)
{
	return (atomic_load(&pool->sp_rebuilding) > 0 || atomic_load(&pool->sp_rebuild_enum) > 0);
}

/* encode metadata RPC operation key: HLC time first, in network order, for keys sorted by time.
 * allocates the byte-stream, caller must free with D_FREE().
 */
static inline int
ds_pool_svc_op_key_encode(struct ds_pool_svc_op_key *in, d_iov_t *enc_out)
{
	struct ds_pool_svc_op_key *out;

	/* encoding is simple for this type, just another struct ds_pool_svc_op_key */
	D_ALLOC_PTR(out);
	if (out == NULL)
		return -DER_NOMEM;

	out->ok_client_time = htobe64(in->ok_client_time);
	uuid_copy(out->ok_client_id, in->ok_client_id);
	d_iov_set(enc_out, (void *)out, sizeof(*out));

	return 0;
}

static inline int
ds_pool_svc_op_key_decode(d_iov_t *enc_in, struct ds_pool_svc_op_key *out)
{
	struct ds_pool_svc_op_key *in = enc_in->iov_buf;

	if (enc_in->iov_len < sizeof(struct ds_pool_svc_op_key))
		return -DER_INVAL;

	out->ok_client_time = be64toh(in->ok_client_time);
	uuid_copy(out->ok_client_id, in->ok_client_id);

	return 0;
}

struct rdb_tx;
int
ds_pool_svc_ops_lookup(struct rdb_tx *tx, void *pool_svc, uuid_t pool_uuid, uuid_t *cli_uuidp,
		       uint64_t cli_time, bool *is_dup, struct ds_pool_svc_op_val *valp);
int
ds_pool_svc_ops_save(struct rdb_tx *tx, void *pool_svc, uuid_t pool_uuid, uuid_t *cli_uuidp,
		     uint64_t cli_time, bool dup_op, int rc_in, struct ds_pool_svc_op_val *op_valp);

/* Find ds_pool_child in cache, hold one reference */
struct ds_pool_child *ds_pool_child_find(const uuid_t uuid);
/* Find ds_pool_child in STARTING or STARTED state, hold one reference */
struct ds_pool_child *ds_pool_child_lookup(const uuid_t uuid);
int
	 ds_pool_child_usable(struct ds_pool_child *child);
/* Put the reference held by ds_pool_child_lookup() */
void ds_pool_child_put(struct ds_pool_child *child);
/* Start ds_pool child */
int ds_pool_child_start(uuid_t pool_uuid, bool recreate);
/* Stop ds_pool_child */
int ds_pool_child_stop(uuid_t pool_uuid, bool free);
/* Query pool child state */
uint32_t ds_pool_child_state(uuid_t pool_uuid, uint32_t tgt_id);

int ds_pool_bcast_create(crt_context_t ctx, struct ds_pool *pool,
			 enum daos_module_id module, crt_opcode_t opcode,
			 uint32_t version, crt_rpc_t **rpc, crt_bulk_t bulk_hdl,
			 d_rank_list_t *excluded_list, void *priv);

int ds_pool_map_buf_get(uuid_t uuid, d_iov_t *iov, uint32_t *map_ver);

int
     ds_pool_tgt_exclude_out(uuid_t pool_uuid, struct pool_target_id_list *list);
int ds_pool_tgt_add_in(uuid_t pool_uuid, struct pool_target_id_list *list);

int
ds_pool_rebuild_revert(uuid_t pool_uuid, uint64_t term, uint32_t rebuild_ver,
		       struct pool_target_id_list *tgts, struct pool_target_id_list *retry_tgts,
		       uint32_t *down_ver);
int
     ds_pool_rebuild_finish(uuid_t pool_uuid, uint64_t term, uint32_t rebuild_ver,
			    struct pool_target_id_list *tgts, uint32_t *reclaim_ver);

/** The batch of targets which is being reintegrated, see ds_pool_reint_batch_claim(). */
struct ds_pool_reint_batch {
	/** targets of it kept their data: an incremental batch */
	bool rb_incr;
	/**
	 * this leader term committed all its rounds by its last reintegration, and nothing
	 * claimed it yet, see ds_pool_reint_batch_claim()
	 */
	bool rb_fresh;
	/** its reintegration was given up: it is neither dispatched again nor completed */
	bool rb_closed;
};

int
ds_pool_reint_batch_claim(uuid_t pool_uuid, uint64_t term, uint32_t rebuild_ver,
			  struct ds_pool_reint_batch *batch);
int
ds_pool_reint_batch_close(uuid_t pool_uuid, uint64_t term, uint32_t rebuild_ver);

/**
 * A chain of rebuild tasks: one dispatch of a rebuild or of an upgrade, its cleanups and
 * their retries. The pool service records the chain which is not over, see
 * ds_pool_rebuild_chain_begin(). pc_seq is 0 for "none": the pool does not keep the marker.
 */
struct ds_pool_rebuild_chain {
	uint64_t pc_term;
	uint64_t pc_seq;
};

int
ds_pool_rebuild_chain_begin(uuid_t pool_uuid, uint64_t term, uint32_t rebuild_op,
			    uint32_t rebuild_ver, struct ds_pool_rebuild_chain *chain,
			    bool *distrusted);
int
ds_pool_rebuild_chain_current(uuid_t pool_uuid, uint64_t term,
			      const struct ds_pool_rebuild_chain *chain, bool *current);
int
ds_pool_rebuild_chain_end(uuid_t pool_uuid, uint64_t term,
			  const struct ds_pool_rebuild_chain *chain);
int
     ds_pool_rebuild_chain_debt(uuid_t pool_uuid, uint64_t term,
				const struct ds_pool_rebuild_chain *chain);
int ds_pool_tgt_map_update(struct ds_pool *pool, struct pool_buf *buf,
			   unsigned int map_version);

bool ds_pool_restricted(struct ds_pool *pool, bool immutable);
int ds_pool_start_after_check(uuid_t uuid, bool immutable);
int ds_pool_start(uuid_t uuid, bool aft_chk, bool immutable);
int ds_pool_stop(uuid_t uuid);
int dsc_pool_svc_extend(uuid_t pool_uuid, d_rank_list_t *svc_ranks, uint64_t deadline, int ntargets,
			const d_rank_list_t *rank_list, int ndomains, const uint32_t *domains);
int
dsc_pool_svc_update_target_state(uuid_t pool_uuid, d_rank_list_t *ranks, uint64_t deadline,
				 struct pool_target_addr_list *target_list, pool_comp_state_t state,
				 bool skip_rf_check, struct pool_target_addr_list *inval_addrs);

int
dsc_pool_svc_discard(uuid_t pool_uuid, d_rank_list_t *svc_ranks, uint64_t deadline,
		     d_rank_list_t *ranks, uint32_t quiesce_sec,
		     struct pool_discard_rank_result *results, uint32_t *result_nr);
int
	 dsc_pool_svc_discard_query(uuid_t pool_uuid, d_rank_list_t *svc_ranks, uint64_t deadline,
				    d_rank_list_t *ranks, struct pool_discard_rank_state *states,
				    uint32_t *states_nr);

uint32_t ds_pool_get_vos_df_version_default(void);
int
    ds_pool_svc_dist_create(const uuid_t pool_uuid, int ntargets, const char *group,
			    d_rank_list_t *target_addrs, int ndomains, uint32_t *domains,
			    daos_prop_t *prop, d_rank_list_t *downout_ranks, d_rank_list_t **svc_addrs);
int ds_pool_svc_rf_to_nreplicas(int svc_rf);
int ds_pool_svc_rf_from_nreplicas(int nreplicas);

int dsc_pool_svc_get_prop(uuid_t pool_uuid, d_rank_list_t *ranks, uint64_t deadline,
			  daos_prop_t *prop);
int dsc_pool_svc_set_prop(uuid_t pool_uuid, d_rank_list_t *ranks, uint64_t deadline,
			  daos_prop_t *prop);
int dsc_pool_svc_update_acl(uuid_t pool_uuid, d_rank_list_t *ranks, uint64_t deadline,
			    struct daos_acl *acl);
int dsc_pool_svc_delete_acl(uuid_t pool_uuid, d_rank_list_t *ranks, uint64_t deadline,
			    enum daos_acl_principal_type principal_type,
			    const char *principal_name);

int dsc_pool_svc_query(uuid_t pool_uuid, d_rank_list_t *ps_ranks, uint64_t deadline,
		       d_rank_list_t **enabled_ranks, d_rank_list_t **disabled_ranks,
		       d_rank_list_t **dead_ranks, daos_pool_info_t *pool_info,
		       uint32_t *pool_layout_ver, uint32_t *upgrade_layout_ver,
		       uint64_t *mem_file_bytes);
int dsc_pool_svc_query_target(uuid_t pool_uuid, d_rank_list_t *ps_ranks, uint64_t deadline,
			      d_rank_t rank, uint32_t tgt_idx, daos_target_info_t *ti,
			      uint64_t *mem_file_bytes);

int ds_pool_prop_fetch(struct ds_pool *pool, unsigned int bit,
		       daos_prop_t **prop_out);
int dsc_pool_svc_upgrade(uuid_t pool_uuid, d_rank_list_t *ranks, uint64_t deadline);
int
dsc_pool_svc_rebuild_stop(uuid_t pool_uuid, uint32_t force, d_rank_list_t *ps_ranks,
			  uint64_t deadline);
int
     dsc_pool_svc_rebuild_start(uuid_t pool_uuid, d_rank_list_t *ps_ranks, uint64_t deadline);
int
     dsc_pool_svc_eval_self_heal(uuid_t pool_uuid, d_rank_list_t *ranks, uint64_t deadline,
				 uint64_t sys_self_heal);
int ds_pool_failed_add(uuid_t uuid, int rc);
void ds_pool_failed_remove(uuid_t uuid);
int ds_pool_failed_lookup(uuid_t uuid);

/*
 * Called by dmg on the pool service leader to list all pool handles of a pool.
 * Upon successful completion, "buf" returns an array of handle UUIDs if its
 * large enough, while "size" returns the size of all the handle UUIDs assuming
 * "buf" is large enough.
 */
int ds_pool_hdl_list(const uuid_t pool_uuid, uuid_t buf, size_t *size);

/*
 * Called by dmg on the pool service leader to evict one or all pool handles of
 * a pool. If "handle_uuid" is NULL, all pool handles of the pool are evicted.
 */
int ds_pool_hdl_evict(const uuid_t pool_uuid, const uuid_t handle_uuid);

struct cont_svc;
struct rsvc_hint;
int ds_pool_cont_svc_lookup_leader(uuid_t pool_uuid, struct cont_svc **svc,
				   struct rsvc_hint *hint);

void ds_pool_iv_ns_update(struct ds_pool *pool, unsigned int master_rank, uint64_t term);

int ds_pool_iv_map_update(struct ds_pool *pool, struct pool_buf *buf,
		       uint32_t map_ver);
int
ds_pool_iv_prop_refresh(struct ds_pool *pool);
int
ds_pool_iv_prop_update(struct ds_pool *pool, daos_prop_t *prop, bool incr_enabled, uint64_t term,
		       uint32_t seq);
int ds_pool_iv_prop_fetch(struct ds_pool *pool, daos_prop_t *prop);
int ds_pool_iv_svc_fetch(struct ds_pool *pool, d_rank_list_t **svc_p);

int ds_pool_iv_srv_hdl_fetch(struct ds_pool *pool, uuid_t *pool_hdl_uuid,
			     uuid_t *cont_hdl_uuid);

int ds_pool_svc_term_get(uuid_t uuid, uint64_t *term);
int ds_pool_svc_query_map_dist(uuid_t uuid, uint32_t *version, bool *idle);

int
ds_pool_map_refresh_sync(struct ds_pool *pool);
int
ds_pool_child_map_refresh_async(struct ds_pool_child *dpc);

int
map_ranks_init(const struct pool_map *map, unsigned int status, d_rank_list_t *ranks);
int
map_ranks_failed(const struct pool_map *map, d_rank_list_t *ranks);
void
map_ranks_fini(d_rank_list_t *ranks);

int ds_pool_get_ranks(const uuid_t pool_uuid, int status,
		      d_rank_list_t *ranks);
int ds_pool_get_tgt_idx_by_state(const uuid_t pool_uuid, unsigned int status, int **tgts,
				 unsigned int *tgts_cnt);
int ds_pool_get_failed_tgt_idx(const uuid_t pool_uuid, int **failed_tgts,
			       unsigned int *failed_tgts_cnt);
int ds_pool_svc_list_cont(uuid_t uuid, d_rank_list_t *ranks,
			  struct daos_pool_cont_info **containers,
			  uint64_t *ncontainers);

int dsc_pool_svc_check_evict(uuid_t pool_uuid, d_rank_list_t *ranks, uint64_t deadline,
			     uuid_t *handles, size_t n_handles, uint32_t destroy, uint32_t force,
			     char *machine, uint32_t *count);

int ds_pool_target_status(struct ds_pool *pool, uint32_t id);

/** Check if the target (all targets of \a rank if \a tgt_idx is -1) is DOWN/DOWNOUT */
bool
		 ds_pool_tgt_excluded(struct ds_pool *pool, d_rank_t rank, int tgt_idx);

int ds_pool_target_status_check(struct ds_pool *pool, uint32_t id,
				uint8_t matched_status, struct pool_target **p_tgt);
int ds_pool_mark_connectable(struct ds_pool_svc *ds_svc);
int ds_pool_svc_load_map(struct ds_pool_svc *ds_svc, struct pool_map **map);
int ds_pool_svc_flush_map(struct ds_pool_svc *ds_svc, struct pool_map *map);
int ds_pool_svc_schedule_reconf(struct ds_pool_svc *svc);
int ds_pool_svc_update_label(struct ds_pool_svc *ds_svc, const char *label);
int ds_pool_svc_evict_all(struct ds_pool_svc *ds_svc);
struct ds_pool *ds_pool_svc2pool(struct ds_pool_svc *ds_svc);
struct cont_svc *ds_pool_ps2cs(struct ds_pool_svc *ds_svc);
void ds_pool_disable_exclude(void);
void ds_pool_enable_exclude(void);
int
ds_pool_rebuild_start(uuid_t pool_uuid, struct rsvc_hint *hint);
int
	    ds_pool_rebuild_stop(uuid_t pool_uuid, uint32_t force, struct rsvc_hint *hint);

extern bool ec_agg_disabled;

int dsc_pool_open(uuid_t pool_uuid, uuid_t pool_hdl_uuid,
		       unsigned int flags, const char *grp,
		       struct pool_map *map, d_rank_list_t *svc_list,
		       daos_handle_t *ph);
int dsc_pool_close(daos_handle_t ph);
int ds_pool_tgt_discard(uuid_t pool_uuid, uint64_t epoch);
uint64_t
ds_pool_child_storage_gen(struct ds_pool_child *child);
void
ds_pool_child_restart_test(uuid_t pool_uuid, uint64_t point, bool self);

int
ds_pool_prep_wait_round(struct ds_pool_child *child, bool (*should_stop)(void *arg),
			void                 *stop_arg);
bool
ds_pool_prep_protocol(struct ds_pool *pool);
enum ds_pool_incr
ds_pool_incr_state(struct ds_pool *pool);
enum ds_pool_incr
ds_pool_incr_state_ask(struct ds_pool *pool);
bool
ds_pool_child_incr(struct ds_pool_child *child);
bool
ds_pool_child_agg_allowed(struct ds_pool_child *child);

bool
ds_pool_child_agg_confirm(struct ds_pool_child *child);
bool
ds_pool_child_agg_enter(struct ds_pool_child *child);

int
ds_pool_child_rebuild_enter(struct ds_pool_child *child, uint32_t ver, uint64_t term, uint32_t gen,
			    uint32_t *cookie);
bool
ds_pool_child_rebuild_old(struct ds_pool_child *child, uint32_t ver, uint64_t term, uint32_t gen);
void
ds_pool_child_rebuild_exit(struct ds_pool_child *child, uint32_t cookie);
bool
ds_pool_child_agg_gate_refuses(struct ds_pool_child *child);
void
ds_pool_child_agg_leave(struct ds_pool_child *child);
int
ds_pool_prep_wait_rank(struct ds_pool *pool, bool (*should_stop)(void *arg), void *stop_arg);
int
ds_pool_wait_discard(struct ds_pool *pool, uint32_t timeout_secs, bool fail_on_error,
		     bool (*should_stop)(void *arg), void *stop_arg, uint32_t *waited_secs);

int
ds_pool_mark_upgrade_completed(uuid_t pool_uuid, int ret);

struct dss_coll_args;
struct dss_coll_ops;

int
ds_pool_thread_collective_reduce(uuid_t pool_uuid, uint32_t ex_status, struct dss_coll_ops *coll_ops,
				 struct dss_coll_args *coll_args, uint32_t flags);
int
ds_pool_task_collective_reduce(uuid_t pool_uuid, uint32_t ex_status, struct dss_coll_ops *coll_ops,
			       struct dss_coll_args *coll_args, uint32_t flags);
int
ds_pool_thread_collective(uuid_t pool_uuid, uint32_t ex_status, int (*coll_func)(void *),
			  void *arg, uint32_t flags);
int
ds_pool_task_collective(uuid_t pool_uuid, uint32_t ex_status, int (*coll_func)(void *),
			void *arg, uint32_t flags);
/**
 * Verify if pool status satisfy Redundancy Factor requirement, by checking
 * pool map device status.
 */
static inline int
ds_pool_rf_verify(struct ds_pool *pool, uint32_t last_ver, uint32_t rlvl, uint32_t rf)
{
	int	rc = 0;

	ABT_rwlock_rdlock(pool->sp_lock);
	if (last_ver < pool_map_get_version(pool->sp_map))
		rc = pool_map_rf_verify(pool->sp_map, last_ver, rlvl, rf);
	ABT_rwlock_unlock(pool->sp_lock);

	return rc;
}

static inline uint32_t
ds_pool_get_version(struct ds_pool *pool)
{
	uint32_t	ver = 0;

	ABT_rwlock_rdlock(pool->sp_lock);
	if (pool->sp_map != NULL)
		ver = pool_map_get_version(pool->sp_map);
	ABT_rwlock_unlock(pool->sp_lock);

	return ver;
}

/**
 * Pool service replica clue
 *
 * Pool service replica info gathered when glancing at a pool.
 */
struct ds_pool_svc_clue {
	struct rdb_clue	psc_db_clue;
	uint32_t	psc_map_version;	/**< if 0, empty DB replica */
};

/** Pool parent directory */
enum ds_pool_dir {
	DS_POOL_DIR_NORMAL,
	DS_POOL_DIR_NEWBORN,
	DS_POOL_DIR_ZOMBIE
};

enum ds_pool_tgt_status {
	DS_POOL_TGT_NONEXIST,
	DS_POOL_TGT_EMPTY,
	DS_POOL_TGT_NORMAL,
	DS_POOL_TGT_ORPHAN
};

int
ds_start_chkpt_ult(struct ds_pool_child *child);
void
    ds_stop_chkpt_ult(struct ds_pool_child *child);
int ds_pool_lookup_hdl_cred(struct rdb_tx *tx, uuid_t pool_uuid, uuid_t pool_hdl_uuid,
			    d_iov_t *cred);

/**
 * Pool clue
 *
 * Pool shard and service replica (if applicable) info gathered when glancing
 * at a pool. The pc_uuid, pc_dir, and pc_rc fields are always valid; the
 * pc_svc_clue field is valid only if pc_rc is positive value.
 */
struct ds_pool_clue {
	uuid_t				 pc_uuid;
	d_rank_t			 pc_rank;
	enum ds_pool_dir		 pc_dir;
	int				 pc_rc;
	int				 pc_tgt_nr;
	uint32_t			 pc_label_len;
	/*
	 * DAOS check phase for current pool shard. Different pool shards may claim different
	 * check phase because some shards may has ever missed the RPC for check phase update.
	 */
	uint32_t			 pc_phase;
	struct ds_pool_svc_clue		*pc_svc_clue;
	char				*pc_label;
	uint32_t			*pc_tgt_status;
};

void ds_pool_clue_init(uuid_t uuid, enum ds_pool_dir dir, struct ds_pool_clue *clue);
void ds_pool_clue_fini(struct ds_pool_clue *clue);

/** Array of ds_pool_clue objects */
struct ds_pool_clues {
	struct ds_pool_clue    *pcs_array;
	int			pcs_len;
	int			pcs_cap;
};

/**
 * If this callback returns 0, the pool with \a uuid will be glanced at;
 * otherwise, the pool with \a uuid will be skipped.
 */
typedef int (*ds_pool_clues_init_filter_t)(uuid_t uuid, void *arg, int *phase);

int ds_pool_clues_init(ds_pool_clues_init_filter_t filter, void *filter_arg,
		       struct ds_pool_clues *clues_out);
void ds_pool_clues_fini(struct ds_pool_clues *clues);
void ds_pool_clues_print(struct ds_pool_clues *clues);

int ds_pool_check_svc_clues(struct ds_pool_clues *clues, int *advice_out);

int ds_pool_svc_lookup_leader(uuid_t uuid, struct ds_pool_svc **ds_svcp, struct rsvc_hint *hint);

void ds_pool_svc_put_leader(struct ds_pool_svc *ds_svc);

/*
 * The container directory of the pool: which containers a list of them returns. A container
 * creation, and the transaction which marks a container as being destroyed, change it.
 *
 * Such a transaction calls ds_pool_cont_dir_changed() for itself, and holds the read lock
 * of the directory from before it to after its commit, taken after the metadata lock of the
 * container service. A reintegration or an extension which recovered the containers by a
 * list then notices, when it changes the pool map, that the list is of the past.
 */
int
ds_pool_cont_dir_changed(struct rdb_tx *tx, struct ds_rsvc *rsvc);
void
ds_pool_cont_dir_rdlock(struct ds_rsvc *rsvc);
void
ds_pool_cont_dir_unlock(struct ds_rsvc *rsvc);

static inline bool
is_pool_rebuild_allowed(struct ds_pool *pool, uint64_t self_heal, bool auto_recovery)
{
	bool auto_rebuild_enabled  = self_heal & DAOS_SELF_HEAL_AUTO_REBUILD;
	bool delay_rebuild_enabled = self_heal & DAOS_SELF_HEAL_DELAY_REBUILD;

	if (pool->sp_disable_rebuild)
		return false;

	/* If auto recovery is requested, only allow if self_heal enables auto or delay_rebuild */
	if (auto_recovery && !(auto_rebuild_enabled || delay_rebuild_enabled))
		return false;

	/* Otherwise, rebuild is allowed */
	return true;
}

#endif /* __DAOS_SRV_POOL_H__ */
