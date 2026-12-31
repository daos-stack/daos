/*
 * (C) Copyright 2016-2024 Intel Corporation.
 * (C) Copyright 2025 Google LLC
 * (C) Copyright 2025-2026 Hewlett Packard Enterprise Development LP
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
/**
 * ds_pool: Pool Server Internal Declarations
 */

#ifndef __POOL_SRV_INTERNAL_H__
#define __POOL_SRV_INTERNAL_H__

#include <gurt/list.h>
#include <daos/pool_map.h>
#include <daos_srv/daos_engine.h>
#include <daos_srv/vos.h>
#include <daos_security.h>
#include <gurt/telemetry_common.h>

extern uint32_t pw_rf;
extern uint32_t ps_cache_intvl;

/*
 * The preparation protocol of a reintegration, an extension and a manual discard, with the
 * incremental reintegration windows, the record of reintegrations which did not complete
 * (srv_recov.h) and the marker of the rebuild chain, is used for a pool which is enabled for
 * the incremental reintegration (ds_pool_prop_incr_enabled) AND whose reintegration mode is
 * incremental, see pool_svc_protocol(). In such a pool also a reintegration which becomes a
 * full one, and an extension, go by it.
 *
 * Any other pool - not enabled, or of mode data_sync or no_data_sync - is handled as on
 * master: POOL_RECOV_CONT and POOL_TGT_DISCARD, no windows, no debts, no marker; with what
 * master does not have: no fences or gates of a preparation, no container recovery by the
 * preparation, no verification of the discard, no check of the storage generation, no
 * manual discard job, no delete barrier, and no debt of a reintegration which did not
 * complete.
 *
 * A change of the mode looks at both modes, see pool_incr_win_prop_set(): out of incremental
 * the windows are removed and the record of the debts is left as it is, read-only (it only
 * refuses a no_data_sync reintegration of a target which owes); to incremental the whole
 * pool is put in debt. Nothing fences a
 * request of the mode before against the change: the mode is to be changed only while no
 * reintegration, extension, rebuild or manual discard of the pool is in progress.
 */

/**
 * Global pool metrics
 */
struct pool_metrics {
	struct d_tm_node_t	*connect_total;
	struct d_tm_node_t	*disconnect_total;
	struct d_tm_node_t	*query_total;
	struct d_tm_node_t	*query_space_total;
	struct d_tm_node_t	*evict_total;

	/* service metrics */
	struct d_tm_node_t      *service_leader;
	struct d_tm_node_t      *map_version;
	struct d_tm_node_t      *open_handles;
	struct d_tm_node_t      *total_targets;
	struct d_tm_node_t      *disabled_targets;
	struct d_tm_node_t      *draining_targets;
	struct d_tm_node_t      *total_ranks;
	struct d_tm_node_t      *degraded_ranks;
};

/* Pool thread-local storage */
struct pool_tls {
	struct d_list_head	dt_pool_list;	/* of ds_pool_child objects */
};

extern struct dss_module_key pool_module_key;

static inline struct pool_tls *
pool_tls_get()
{
	struct pool_tls			*tls;
	struct dss_thread_local_storage	*dtc;

	dtc = dss_tls_get();
	tls = dss_module_key_get(dtc, &pool_module_key);
	return tls;
}

static inline bool
ds_pool_skip_for_check(struct ds_pool *pool)
{
	return engine_in_check() && !pool->sp_cr_checked;
}

struct pool_iv_map {
	d_rank_t	piv_master_rank;
	uint32_t	piv_pool_map_ver;
	struct pool_buf	piv_pool_buf;
};

/* The structure to serialize the prop for IV */
struct pool_iv_prop {
	char		pip_label[DAOS_PROP_MAX_LABEL_BUF_LEN];
	char		pip_owner[DAOS_ACL_MAX_PRINCIPAL_BUF_LEN];
	char		pip_owner_grp[DAOS_ACL_MAX_PRINCIPAL_BUF_LEN];
	uint64_t	pip_data_thresh;
	uint64_t	pip_space_rb;
	uint64_t	pip_self_heal;
	uint64_t	pip_scrub_mode;
	uint64_t	pip_scrub_freq;
	uint64_t	pip_scrub_thresh;
	uint64_t	pip_reclaim;
	uint64_t	pip_ec_cell_sz;
	uint64_t	pip_redun_fac;
	uint32_t	pip_ec_pda;
	uint32_t	pip_rp_pda;
	uint32_t	pip_global_version;
	uint32_t	pip_upgrade_status;
	uint64_t	pip_svc_redun_fac;
	uint32_t	pip_checkpoint_mode;
	uint32_t	pip_checkpoint_freq;
	uint32_t	pip_checkpoint_thresh;
	uint32_t	pip_obj_version;
	struct daos_acl	*pip_acl;
	d_rank_list_t   pip_svc_list;
	uint32_t	pip_acl_offset;
	uint32_t	pip_svc_list_offset;
	uint32_t	pip_perf_domain;
	uint32_t	pip_reint_mode;
	uint32_t         pip_svc_ops_enabled;
	uint32_t         pip_svc_ops_entry_age;
	/*
	 * enum ds_pool_enabled. DS_POOL_ENABLED_UNKNOWN, which is 0, is what an entry which
	 * was not filled by a pool service leader of this version has: not an answer.
	 */
	uint32_t         pip_incr_enabled;
	/*
	 * The generation of the entry: the term of the pool service leader which sent it and
	 * the number that leader gave it. Both 0 in an entry of a leader which does not know
	 * the fields.
	 */
	uint32_t         pip_prop_seq;
	uint64_t         pip_prop_term;
	char		pip_iv_buf[0];
};

struct pool_iv_conn {
	uuid_t		pic_hdl;
	uint64_t	pic_flags;
	uint64_t	pic_capas;
	uint32_t	pic_cred_size;
	uint32_t	pic_global_ver;
	uint32_t	pic_obj_ver;
	char		pic_creds[0];
};

struct pool_iv_conns {
	uint32_t		pic_size;
	uint32_t		pic_buf_size;
	struct pool_iv_conn	pic_conns[0];
};

/*
 * For IV_POOL_CONN updates, the value has all connections of the pool, without
 * duplicates. Receivers replace their cached connections with the value instead
 * of merging the value into them.
 */
#define POOL_IV_KEY_CONNS_ALL (1U << 0)

struct pool_iv_key {
	uuid_t		pik_uuid;
	uint32_t	pik_entry_size; /* IV entry size */
	uint32_t        pik_flags;      /* POOL_IV_KEY_* */
	daos_epoch_t	pik_eph;
	uint64_t	pik_term;
};

struct pool_iv_hdl {
	uuid_t		pih_pool_hdl;
	uuid_t		pih_cont_hdl;
};

struct pool_iv_entry {
	union {
		struct pool_iv_map	piv_map;
		struct pool_iv_prop	piv_prop;
		struct pool_iv_hdl	piv_hdl;
		struct pool_iv_conns	piv_conn_hdls;
	};
};

static inline size_t
pool_iv_conn_size(size_t cred_size)
{
	return sizeof(struct pool_iv_conn) + cred_size;
}

static inline struct pool_iv_conn *
pool_iv_conn_next(struct pool_iv_conn *conn)
{
	return (struct pool_iv_conn *)((char *)conn + pool_iv_conn_size(conn->pic_cred_size));
}

static inline size_t
pool_iv_conn_ent_size(size_t cred_size)
{
	return sizeof(struct pool_iv_entry) + pool_iv_conn_size(cred_size);
}

struct pool_map_refresh_ult_arg {
	uint32_t	iua_pool_version;
	uuid_t		iua_pool_uuid;
	ABT_eventual	iua_eventual;
};

/*
 * srv_pool.c
 */
void ds_pool_rsvc_class_register(void);
void ds_pool_rsvc_class_unregister(void);
uint32_t ds_pool_get_vos_df_version(uint32_t pool_global_version);
char *ds_pool_svc_rdb_path(const uuid_t pool_uuid);
int ds_pool_svc_load(struct rdb_tx *tx, uuid_t uuid, rdb_path_t *root, uint32_t *global_version_out,
		     struct pool_buf **map_buf_out, uint32_t *map_version_out);
int ds_pool_svc_start(uuid_t uuid);
int ds_pool_svc_stop(uuid_t pool_uuid);
int ds_pool_start_all(void);
int ds_pool_stop_all(void);
int ds_pool_hdl_is_from_srv(struct ds_pool *pool, uuid_t hdl);
int ds_pool_svc_upgrade_vos_pool(struct ds_pool *pool);
void ds_pool_create_handler(crt_rpc_t *rpc);
void
ds_pool_connect_handler(crt_rpc_t *rpc);
void
ds_pool_disconnect_handler(crt_rpc_t *rpc);
void
     ds_pool_query_handler(crt_rpc_t *rpc);
void ds_pool_prop_get_handler(crt_rpc_t *rpc);
void ds_pool_prop_set_handler(crt_rpc_t *rpc);
void ds_pool_acl_update_handler(crt_rpc_t *rpc);
void ds_pool_acl_delete_handler(crt_rpc_t *rpc);
void
     ds_pool_update_handler(crt_rpc_t *rpc);
void ds_pool_extend_handler(crt_rpc_t *rpc);
void ds_pool_evict_handler(crt_rpc_t *rpc);
void
ds_pool_svc_stop_handler(crt_rpc_t *rpc);
void
ds_pool_attr_list_handler(crt_rpc_t *rpc);
void
ds_pool_attr_get_handler(crt_rpc_t *rpc);
void
ds_pool_attr_set_handler(crt_rpc_t *rpc);
void
ds_pool_attr_del_handler(crt_rpc_t *rpc);
void
ds_pool_list_cont_handler(crt_rpc_t *rpc);
void
ds_pool_filter_cont_handler(crt_rpc_t *rpc);
void
     ds_pool_query_info_handler(crt_rpc_t *rpc);
void ds_pool_ranks_get_handler(crt_rpc_t *rpc);
void ds_pool_upgrade_handler(crt_rpc_t *rpc);
void
     ds_pool_eval_self_heal_handler(crt_rpc_t *rpc);

/*
 * srv_target.c
 */
int ds_pool_cache_init(void);
void
ds_pool_cache_fini(void);
int
ds_pool_lookup_internal(const uuid_t uuid, struct ds_pool **pool);
int
ds_pool_hdl_hash_init(void);
void
ds_pool_hdl_hash_fini(void);
void
ds_pool_tgt_disconnect_handler(crt_rpc_t *rpc);
int
ds_pool_tgt_disconnect_aggregator(crt_rpc_t *source, crt_rpc_t *result, void *priv);
void
ds_pool_tgt_query_handler(crt_rpc_t *rpc);
int
     ds_pool_tgt_query_aggregator(crt_rpc_t *source, crt_rpc_t *result, void *priv);
int
ds_pool_recov_cont_aggregator(crt_rpc_t *source, crt_rpc_t *result, void *priv);
int
     ds_pool_tgt_discard_aggregator(crt_rpc_t *source, crt_rpc_t *result, void *priv);
void ds_pool_replicas_update_handler(crt_rpc_t *rpc);
int ds_pool_tgt_prop_update(struct ds_pool *pool, struct pool_iv_prop *iv_prop);
int ds_pool_tgt_connect(struct ds_pool *pool, struct pool_iv_conn *pic);
void ds_pool_tgt_query_map_handler(crt_rpc_t *rpc);
void ds_pool_tgt_discard_handler(crt_rpc_t *rpc);
void
ds_pool_tgt_discard_manual_handler(crt_rpc_t *rpc);
void
ds_pool_tgt_discard_query_handler(crt_rpc_t *rpc);
void
ds_pool_discard_handler(crt_rpc_t *rpc);
void
ds_pool_discard_query_handler(crt_rpc_t *rpc);
void
ds_pool_rebuild_stop_handler(crt_rpc_t *rpc);
void
ds_pool_rebuild_start_handler(crt_rpc_t *rpc);
void
ds_pool_recov_cont_handler(crt_rpc_t *rpc);
void
ds_pool_tgt_warmup_handler(crt_rpc_t *rpc);

/* What ds_pool_tgt_discard_start() starts. */
struct ds_pool_discard_req {
	/* targets of this rank */
	struct pool_target_addr_list *dr_tgts;
	/* seconds to wait after the discard (manual discard), or 0 */
	uint32_t                      dr_quiesce_sec;
	/* reset the stable epoch of each container before it is discarded */
	bool                          dr_reset_stable;
	/* enum ds_pool_discard_source */
	uint32_t                      dr_source;
	uint32_t                      dr_map_version;
	/* called by the discard ULT with its result */
	void (*dr_done_cb)(void *arg, int rc);
	void *dr_done_arg;
	/*
	 * Optional, called on the xstream of a target: whether the container is discarded.
	 * Without it every container of the targets is.
	 */
	bool (*dr_filter)(void *arg, uint32_t tgt_idx, uuid_t cont);
	void *dr_filter_arg;
	/*
	 * Optional, called on the xstream of a target, with the pool child the discard is
	 * about to work on: the generation of the storage the discard was decided for, see
	 * ds_pool_child_storage_gen(). A target which has another one now, or none, is not
	 * discarded, and the discard fails with -DER_NO_HDL: what is there now is not what
	 * was to be discarded.
	 */
	uint64_t (*dr_gen)(void *arg, uint32_t tgt_idx);
	void *dr_gen_arg;
	/*
	 * Optional, called by the discard ULT after a discard which succeeded, before its
	 * result is published: an error is the result of the discard.
	 */
	int (*dr_verify_cb)(void *arg);
	void *dr_verify_arg;
};

int
ds_pool_tgt_discard_start(struct ds_pool *pool, struct ds_pool_discard_req *req);
void
ds_pool_tgt_discard_publish_failed(struct ds_pool *pool, int rc, uint32_t map_version);
void
ds_pool_tgt_discard_skip_quiesce(struct ds_pool *pool);
int
ds_pool_tgt_discard_self_validate(struct ds_pool *pool, uint32_t leader_map_version);

/* srv_prep_freeze.c: what a preparation job does on the xstreams of its targets */

/** What a preparation does with a container on a target. */
enum prep_cont_act {
	/** its data is kept: an incremental reintegration pulls from its stable epoch */
	PREP_CONT_KEEP = 1,
	/** its stable epoch is reset and its objects are discarded */
	PREP_CONT_DISCARD,
	/** it is not a container of the pool anymore: destroyed by the recovery */
	PREP_CONT_DESTROY,
	/** it is not on the target: created by the recovery, and known to be empty */
	PREP_CONT_CREATE,
	/** it was destroyed by the recovery */
	PREP_CONT_GONE,
};

/** A container on a target. */
struct prep_cont {
	uuid_t       pc_uuid;
	/** its global stable epoch when the target was surveyed; 0 if it is not there */
	daos_epoch_t pc_stable;
	/** enum prep_cont_act */
	uint32_t     pc_act;
	/** the discard ULT discarded it */
	bool         pc_discarded;
};

/** The plan of a preparation for one target. */
struct prep_tgt_plan {
	/** target index on the rank */
	uint32_t               ptp_idx;
	uint32_t               ptp_nr;
	uint32_t               ptp_cap;
	/** sorted by UUID */
	struct prep_cont      *ptp_conts;
	/** result of the last step on the target: 0, PREP_STEP_* bits, or < 0 */
	int                    ptp_rc;
	/** the generation of the storage the job works on, see pool_prep_gen_bind(); 0: none yet */
	uint64_t               ptp_gen;
	/** where step c goes on, see pool_prep_settle_pass(); ptp_nr once the target is done */
	uint32_t               ptp_settle_pos;
	/** if ptp_rc is not 0 because of a DTX: its container and the DTX */
	uuid_t                 ptp_blocked_cont;
	struct vos_dtx_blocker ptp_blocker;
};

/** The plan of a preparation job. */
struct prep_plan {
	uuid_t                pp_pool;
	/** pool map version of the preparation: the fence version of its targets */
	uint32_t              pp_map_ver;
	/** the pool service leader granted the incremental mode to the preparation */
	bool                  pp_incr;
	/** POOL_PREP_F_ISOLATE */
	bool                  pp_isolate;
	/** leader term of the request */
	uint64_t              pp_term;
	/** pool_prep_params::ppp_gen_bound */
	uint32_t              pp_gen_bound;
	uint32_t              pp_tgt_nr;
	struct prep_tgt_plan *pp_tgts;
};

int
ds_pool_prep_plan_alloc(struct ds_pool *pool, uint32_t map_ver, bool incr, bool isolate,
			uint64_t term, uint32_t gen_bound, struct pool_target_addr_list *tgts,
			struct prep_plan **planp);
void
ds_pool_prep_plan_free(struct prep_plan *plan);
struct prep_cont *
ds_pool_prep_plan_find(struct prep_tgt_plan *tp, const uuid_t cont);
int
ds_pool_prep_plan_add(struct prep_tgt_plan *tp, const uuid_t cont, daos_epoch_t stable,
		      uint32_t act);
void
ds_pool_prep_plan_sort(struct prep_tgt_plan *tp);
int
ds_pool_prep_close_gates(struct prep_plan *plan);
int
ds_pool_prep_gates_busy(struct prep_plan *plan);
int
ds_pool_prep_survey(struct prep_plan *plan);
int
ds_pool_prep_settle_dtx(struct prep_plan *plan);
int
ds_pool_prep_recover(struct ds_pool *pool, struct prep_plan *plan);
int
ds_pool_prep_reset_stable(struct prep_plan *plan);
bool
ds_pool_prep_discards(void *arg, uint32_t tgt_idx, uuid_t cont);
uint64_t
ds_pool_prep_discard_gen(void *arg, uint32_t tgt_idx);
int
ds_pool_prep_check_discarded(struct prep_plan *plan);
void
ds_pool_prep_log_blocked(struct prep_plan *plan, int rc, const char *what);

/* srv_prep_tgt.c */
int
ds_pool_prep_init(struct ds_pool *pool);
void
ds_pool_prep_fini(struct ds_pool *pool);
void
ds_pool_tgt_prep_handler(crt_rpc_t *rpc);
int
ds_pool_prep_refuse_old(uuid_t pool_uuid, const char *opc_name);

/* srv_pool.c */
void
ds_pool_prep_grant_handler(crt_rpc_t *rpc);
int
ds_pool_lookup_map_bc(struct ds_pool *pool, crt_context_t ctx, struct ds_pool_map_bc **map_bc_out,
		      uint32_t *map_version_out);
void
     ds_pool_put_map_bc(struct ds_pool_map_bc *map_bc);
int
     ds_pool_srv_open(uuid_t pool_uuid, uuid_t cont_hdl_uuid);

/*
 * srv_util.c
 */
bool ds_pool_map_rank_up(struct pool_map *map, d_rank_t rank);
int ds_pool_plan_svc_reconfs(int svc_rf, struct pool_map *map, d_rank_list_t *replicas,
			     d_rank_t self, bool filter_only, d_rank_list_t **to_add_out,
			     d_rank_list_t **to_remove_out);
int
ds_pool_transfer_map_buf(struct ds_pool_map_bc *map_bc, crt_rpc_t *rpc, crt_bulk_t remote_bulk,
			 uint32_t *required_buf_size);
extern struct bio_reaction_ops nvme_reaction_ops;

/*
 * srv_iv.c
 */
uint32_t pool_iv_map_ent_size(int nr);
int ds_pool_iv_init(void);
int ds_pool_iv_fini(void);
void ds_pool_map_refresh_ult(void *arg);

int ds_pool_iv_conn_hdl_update(struct ds_pool *pool, uuid_t hdl_uuid,
			       uint64_t flags, uint64_t capas, d_iov_t *cred,
			       uint32_t global_ver, uint32_t obj_layout_ver);

int
      ds_pool_iv_conn_hdls_update(struct ds_pool *pool, struct pool_iv_conns *conns);

int ds_pool_iv_srv_hdl_update(struct ds_pool *pool, uuid_t pool_hdl_uuid,
			      uuid_t cont_hdl_uuid);

int ds_pool_iv_srv_hdl_invalidate(struct ds_pool *pool);
int ds_pool_iv_conn_hdl_fetch(struct ds_pool *pool);
int ds_pool_iv_conn_hdl_invalidate(struct ds_pool *pool, uuid_t hdl_uuid);

/*
 * srv_metrics.c
 */
void *ds_pool_metrics_alloc(const char *path, int tgt_id);
void ds_pool_metrics_free(void *data);
int ds_pool_metrics_count(void);
int ds_pool_metrics_start(struct ds_pool *pool);
void ds_pool_metrics_stop(struct ds_pool *pool);

#endif /* __POOL_SRV_INTERNAL_H__ */
