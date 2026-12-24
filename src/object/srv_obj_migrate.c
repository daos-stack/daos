/**
 * (C) Copyright 2019-2024 Intel Corporation.
 * (C) Copyright 2025-2026 Hewlett Packard Enterprise Development LP
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
/**
 * migrate: migrate objects between servers.
 *
 */
#define D_LOGFAC	DD_FAC(server)

#include <daos_srv/pool.h>
#include <daos/btree_class.h>
#include <daos/pool_map.h>
#include <daos/rpc.h>
#include <daos/object.h>
#include <daos/container.h>
#include <daos/pool.h>
#include <daos_srv/container.h>
#include <daos_srv/daos_engine.h>
#include <daos_srv/vos.h>
#include <daos_srv/dtx_srv.h>
#include <daos_srv/srv_csum.h>
#include <daos_srv/rebuild.h>
#include <daos_srv/obj_migrate_slot.h>
#include <daos_srv/object.h>
#include "obj_rpc.h"
#include "srv_internal.h"

#if D_HAS_WARNING(4, "-Wframe-larger-than=")
	#pragma GCC diagnostic ignored "-Wframe-larger-than="
#endif

enum migr_res_type {
	MIGR_OBJ = 0,
	MIGR_KEY,
	MIGR_DATA,
	MIGR_HULK,
	MIGR_MAX,
};

/* Number of concurrent objects being migrated per engine, consider we have 8 resource
 * buckets, this number divided by 8 is the per-bucket concurrency.
 *
 * Default=1600 means an engine can concurrently rebuild 100 EC(16+P) objects, which
 * has high enough concurrency and wouldn't cause network resource exhaustion.
 */
enum {
	MIGR_OBJ_CONCUR_MIN = 800,
	MIGR_OBJ_CONCUR_DEF = 1600,
	MIGR_OBJ_CONCUR_MAX = 3200,
};
#define MIGRATE_OBJ_CONCUR_ENV "D_MIGRATE_OBJ_CONCUR"

/* OBJ_CUR + KEY_CUR is less than 1/3 of HW limit, the reason of being conservative
 * is because we don't have precise control and some data pattern (fragmented RDMA)
 * can lead to peak * workload.
 */
enum {
	MIGR_KEY_CONCUR_MIN = (1600 - MIGR_OBJ_CONCUR_MIN),
	MIGR_KEY_CONCUR_DEF = (4800 - MIGR_OBJ_CONCUR_DEF),
	MIGR_KEY_CONCUR_MAX = (6400 - MIGR_OBJ_CONCUR_MAX),
};
#define MIGRATE_KEY_CONCUR_ENV "D_MIGRATE_KEY_CONCUR"

/* Max in-flight data transfer size (in MB), default is 8GB.
 * Giving there are 8 buckets by default, it's 1GB each bucket.
 */
enum {
	MIGR_DATA_MB_MIN = (2ULL << 10),
	MIGR_DATA_MB_DEF = (8ULL << 10),
	MIGR_DATA_MB_MAX = (16ULL << 10),
};
#define MIGRATE_DATA_MB_ENV "D_MIGRATE_DATA_MB"

static inline bool
migrate_cont_gone(int rc)
{
	return rc == -DER_CONT_NONEXIST || rc == -DER_CONT_DESTROYING;
}

/* An error is turned into success, or something is skipped: see enum ds_rebuild_incomplete. */
static void
migrate_incomplete(struct migrate_pool_tls *tls, uint32_t why)
{
	ds_rebuild_incomplete(tls->mpt_pool_uuid, tls->mpt_version, tls->mpt_generation, why);
}

struct migr_res_manager;

/* resource consumed by migration */
struct migr_resource {
	/* back reference to res_manager */
	struct migr_res_manager *res_rmg;
	/* upper limit of the resource */
	uint64_t                 res_limit;
	/* used resource amount in "unit" */
	uint64_t                 res_used;
	/* last time logging starveling */
	uint64_t                 res_log_since;
	/* my bucket ID */
	int                      res_bkt;
	/* active ULTs */
	int                      res_holders;
	/* number of waiters on this resource */
	int                      res_waiters;
	/* list head of all waiters */
	d_list_t                 res_waitq;
	/* serialization */
	ABT_mutex                res_mutex;
	/* members for specific resource type */
	union {
		/* MIGR_DATA only */
		struct {
			/* total number of occurred memory errors */
			unsigned long mem_err;
			/* waited more than 10 minutes, serious errors */
			unsigned long mem_ser_err;
			/* number of revived ULTs after running into memory error */
			unsigned long mem_revived;
			/* number of waiting ULTs */
			unsigned long mem_waiting;
			/* TODO: add timeout error counter */
		} res_data;
		/* may add other members for MIGR_OBJ and MIGR_KEY */
	};
};

/* Distribute the global resource into 8 buckets to avoid high lock contention, meanwhile,
 * units owned by each bucket can remain the same for engine configuration with different
 * number of targets.
 */
enum {
	MIGR_RES_BKT_MIN = 1,
	MIGR_RES_BKT_DEF = 8,
	MIGR_RES_BKT_MAX = 64,
};
#define MIGRATE_RES_BUCKETS_ENV "D_MIGRATE_RES_BUCKETS"

static unsigned int migr_res_buckets = MIGR_RES_BKT_DEF;

enum {
	MIGR_HULK_INF_MIN = 0, /* disable hulk data */
	MIGR_HULK_INF_DEF = 2,
	MIGR_HULK_INF_MAX = 16,
};
#define MIGRATE_HULK_INF_ENV "D_MIGRATE_HULK_INF"

enum migr_bucket_type {
	MIGR_BUCKET_MAP,    /* shared, N to 1 map */
	MIGR_BUCKET_ROTATE, /* shared, rotating on buckets */
};

/* migration resources manager */
struct migr_res_manager {
	enum migr_res_type    rmg_res_type;
	/* type of bucket, see migr_bucket_type */
	enum migr_bucket_type rmg_bkt_type;
	/* number of resource sharing buckets */
	int                   rmg_bkt_nr;
	/* number of targets sharing the same resource bucket */
	int                   rmg_bkt_size;
	/* round-robin bucket selector */
	ATOMIC int            rmg_bkt_selector;
	/* resource name */
	char                 *rmg_name;
	/* bucket type name */
	char                 *rmg_bkt_tname;
	/* all resource buckets */
	struct migr_resource *rmg_res_buckets;
};

/* per-engine resources */
static struct migr_res_manager migr_res_managers[MIGR_MAX];
static uint64_t                migr_res_wd_since;
static uuid_t                  migr_uuid_null;

static struct migr_resource *
migr_hdl2res(struct migr_res_handle *rsh);
static void
migr_res_wakeup_pool(uuid_t pool_uuid);

struct migrate_one {
	struct migrate_pool_tls  *mo_tls;
	struct iter_obj_arg      *mo_obj_arg;
	struct migr_res_handle    mo_key_rsh;
	struct migr_res_handle    mo_data_rsh;
	daos_key_t		 mo_dkey;
	uint64_t		 mo_dkey_hash;
	uuid_t			 mo_pool_uuid;
	uuid_t			 mo_cont_uuid;
	daos_unit_oid_t		 mo_oid;
	daos_epoch_t		 mo_obj_punch_eph;
	daos_epoch_t		 mo_dkey_punch_eph;

	/* minimum epoch from mo_iods & mo_iods_from_parity, used
	 * as the updated epoch for replication extent rebuild of EC objects.
	 */
	daos_epoch_t             mo_min_epoch;
	/* maximum epoch of the records of mo_iods as they were enumerated, used as the update
	 * epoch of objects which are not EC, see migrate_wr_epoch().
	 */
	daos_epoch_t              mo_max_epoch;
	/* the upper bound of the epoch range this was enumerated in, and the fetch epoch */
	daos_epoch_t             mo_epoch;
	/* mo_iods were enumerated from a parity shard, see migrate_parity_epoch() */
	uint32_t                  mo_from_parity : 1;
	/* test only, a punch of this batch was replayed, see migrate_wr_epoch_check() */
	uint32_t                  mo_punch_done  : 1;

	/* Epochs per recx in mo_iods, used for parity extent rebuild. */
	daos_epoch_t           **mo_iods_update_ephs;

	/* IOD for replicate recxs migration */
	daos_iod_t		*mo_iods;

	/* IOD for recxs gotten from parity rebuild. During EC rebuild, it
	 * will first rebuild mo_iods_from_parity then rebuild mo_iods to
	 * avoid parity corruption.
	*/
	daos_iod_t		*mo_iods_from_parity;
	daos_epoch_t		**mo_iods_update_ephs_from_parity;


	daos_iod_t		*mo_punch_iods;

	daos_epoch_t		*mo_akey_punch_ephs;
	daos_epoch_t		 mo_rec_punch_eph;

	struct dcs_iod_csums	*mo_iods_csums;
	d_sg_list_t		*mo_sgls;
	struct daos_oclass_attr	 mo_oca;
	unsigned int		 mo_iod_num;
	unsigned int		 mo_punch_iod_num;
	unsigned int		 mo_iod_alloc_num;
	unsigned int		 mo_rec_num;
	uint64_t		 mo_size;
	uint64_t		 mo_version;
	uint32_t		 mo_pool_tls_version;
	uint32_t		 mo_iods_num_from_parity;
	uint32_t		 mo_layout_version;
	uint32_t		 mo_generation;
	d_list_t		 mo_list;
	d_iov_t			 mo_csum_iov;
	uint32_t                  mo_opc;
};

struct migrate_obj_key {
	daos_unit_oid_t oid;
	daos_epoch_t	eph;
	uint32_t	tgt_idx;
};

/* Argument for container iteration and migrate */
struct iter_cont_arg {
	struct migrate_pool_tls *pool_tls;
	uuid_t			pool_uuid;
	uuid_t			pool_hdl_uuid;
	uuid_t			cont_uuid;
	uuid_t			cont_hdl_uuid;
	daos_handle_t            cont_hdl;
	struct cont_props        cont_props;
	struct tree_cache_root	*cont_root;
	unsigned int		yield_freq;
	uint64_t		*snaps;
	uint32_t		snap_cnt;
	uint32_t		version;
	uint32_t		ref_cnt;
};

/* Argument for object iteration and migrate */
struct iter_obj_arg {
	struct migrate_pool_tls *pool_tls;
	uuid_t			pool_uuid;
	uuid_t			cont_uuid;
	daos_unit_oid_t		oid;
	struct migr_res_handle   ioa_rsh;
	daos_handle_t            ioa_oh;
	daos_handle_t            ioa_coh;
	int                      ioa_obj_ref;
	struct daos_oclass_attr  ioa_oca;
	/* RPC fanout of degraded I/O and enumeration, it should be deemed as
	 * amplification factor for resource management
	 */
	int                      ioa_fanout;
	daos_epoch_t		epoch;
	daos_epoch_t		punched_epoch;
	unsigned int		shard;
	unsigned int		tgt_idx;
	uint64_t		*snaps;
	uint32_t		snap_cnt;
	uint32_t		version;
	uint32_t		generation;
};

static int
migrate_try_obj_insert(struct migrate_pool_tls *tls, uuid_t co_uuid, daos_unit_oid_t oid,
		       daos_epoch_t epoch, daos_epoch_t punched_epoch, unsigned int shard,
		       unsigned int tgt_idx);
void
migrate_pool_tls_put(struct migrate_pool_tls *tls);

static void
migrate_obj_get(struct iter_obj_arg *arg)
{
	arg->ioa_obj_ref++;
}

static void
obj_iter_arg_free(struct iter_obj_arg *arg)
{
	if (arg->pool_tls)
		migrate_pool_tls_put(arg->pool_tls);
	if (arg->snaps)
		D_FREE(arg->snaps);
	D_FREE(arg);
}

static void
migrate_obj_put(struct iter_obj_arg *arg)
{
	D_ASSERTF(arg->ioa_obj_ref > 0, DF_CONT " obj " DF_UOID " bad ioa_obj_ref %d\n",
		  DP_CONT(arg->pool_uuid, arg->cont_uuid), DP_UOID(arg->oid), arg->ioa_obj_ref);
	arg->ioa_obj_ref--;
	if (arg->ioa_obj_ref == 0) {
		if (daos_handle_is_valid(arg->ioa_oh)) {
			dsc_obj_close(arg->ioa_oh);
			arg->ioa_oh = DAOS_HDL_INVAL;
		}
		obj_iter_arg_free(arg);
	}
}

static int
migrate_cont_open(struct migrate_pool_tls *tls, uuid_t cont_uuid, unsigned int flag,
		  daos_handle_t *coh)
{
	struct migrate_cont_hdl *mch;
	int			rc;

	d_list_for_each_entry(mch, &tls->mpt_cont_hdl_list, mch_list) {
		if (uuid_compare(mch->mch_uuid, cont_uuid) == 0) {
			*coh = mch->mch_hdl;
			return 0;
		}
	}

	rc = dsc_cont_open(tls->mpt_pool_hdl, cont_uuid, tls->mpt_coh_uuid, flag, coh);
	if (rc) {
		D_ERROR("dsc_cont_open failed: "DF_RC"\n", DP_RC(rc));
		return rc;
	}

	D_ALLOC_PTR(mch);
	if (mch == NULL) {
		dsc_cont_close(tls->mpt_pool_hdl, *coh);
		*coh = DAOS_HDL_INVAL;
		return -DER_NOMEM;
	}

	d_list_add(&mch->mch_list, &tls->mpt_cont_hdl_list);
	uuid_copy(mch->mch_uuid, cont_uuid);
	mch->mch_hdl = *coh;

	return 0;
}

static void
migrate_cont_close_all(struct migrate_pool_tls *tls)
{
	struct migrate_cont_hdl *mch;
	struct migrate_cont_hdl *tmp;

	d_list_for_each_entry_safe(mch, tmp, &tls->mpt_cont_hdl_list, mch_list) {
		dsc_cont_close(tls->mpt_pool_hdl, mch->mch_hdl);
		d_list_del(&mch->mch_list);
		D_FREE(mch);
	}
}

void
migrate_pool_tls_destroy(struct migrate_pool_tls *tls)
{
	if (!tls)
		return;

	migrate_cont_close_all(tls);
	if (daos_handle_is_valid(tls->mpt_pool_hdl))
		dsc_pool_close(tls->mpt_pool_hdl);

	d_list_del(&tls->mpt_list);
	D_DEBUG(DB_REBUILD, DF_RB ": TLS destroy\n", DP_RB_MPT(tls));
	if (tls->mpt_pool)
		ds_pool_child_put(tls->mpt_pool);
	if (tls->mpt_svc_list.rl_ranks)
		D_FREE(tls->mpt_svc_list.rl_ranks);
	if (tls->mpt_done_eventual)
		ABT_eventual_free(&tls->mpt_done_eventual);
	if (daos_handle_is_valid(tls->mpt_root_hdl))
		obj_tree_destroy(tls->mpt_root_hdl);
	if (daos_handle_is_valid(tls->mpt_migrated_root_hdl))
		obj_tree_destroy(tls->mpt_migrated_root_hdl);
	D_FREE(tls);
}

void
migrate_pool_tls_get(struct migrate_pool_tls *tls)
{
	if (!tls)
		return;
	tls->mpt_refcount++;
}

void
migrate_pool_tls_put(struct migrate_pool_tls *tls)
{
	if (!tls)
		return;
	tls->mpt_refcount--;
	if (tls->mpt_fini && tls->mpt_refcount == 1)
		ABT_eventual_set(tls->mpt_done_eventual, NULL, 0);
	if (tls->mpt_refcount == 0)
		migrate_pool_tls_destroy(tls);
}

struct migrate_pool_tls *
migrate_pool_tls_lookup(uuid_t pool_uuid, unsigned int ver, uint32_t gen)
{
	struct obj_tls	*tls = obj_tls_get();
	struct migrate_pool_tls *pool_tls;
	struct migrate_pool_tls *found = NULL;

	D_ASSERT(tls != NULL);
	/* Only 1 thread will access the list, no need lock */
	d_list_for_each_entry(pool_tls, &tls->ot_pool_list, mpt_list) {
		if (uuid_compare(pool_tls->mpt_pool_uuid, pool_uuid) == 0 &&
		    (ver == (unsigned int)(-1) || ver == pool_tls->mpt_version) &&
		    (gen == (unsigned int)(-1) || gen == pool_tls->mpt_generation)) {
			migrate_pool_tls_get(pool_tls);
			found = pool_tls;
			break;
		}
	}

	return found;
}

static int
migrate_pool_tls_create(uuid_t pool_uuid, unsigned int version, unsigned int generation,
			uuid_t pool_hdl_uuid, uuid_t co_hdl_uuid, uint64_t max_eph,
			uint32_t new_layout_ver, uint32_t opc, struct migrate_pool_tls **p_tls,
			d_rank_list_t *svc_list, uint8_t tgt_status, uint32_t tgt_in_ver)
{
	struct obj_tls                     *obj_tls         = obj_tls_get();
	uint32_t                            tgt_id          = dss_get_module_info()->dmi_tgt_id;
	struct migrate_pool_tls            *pool_tls        = NULL;
	struct ds_pool_child		   *pool_child = NULL;
	int				    rc = 0;

	D_ASSERT(generation != (unsigned int)(-1));

	if (DAOS_FAIL_CHECK(DAOS_MIGRATE_TLS_CREATE_FAIL)) {
		D_INFO(DF_UUID ": fail the migration state of version %u generation %u\n",
		       DP_UUID(pool_uuid), version, generation);
		return -DER_STALE;
	}

	pool_child = ds_pool_child_lookup(pool_uuid);
	if (pool_child == NULL) {
		/* Local ds_pool_child isn't started yet, return a retry-able error */
		if (dss_get_module_info()->dmi_xs_id != 0) {
			D_INFO(DF_UUID ": Local VOS pool isn't ready yet.\n", DP_UUID(pool_uuid));
			return -DER_STALE;
		}
	} else if (unlikely(pool_child->spc_no_storage)) {
		D_DEBUG(DB_REBUILD, DF_UUID " " DF_UUID " lost pool shard, ver %d, skip.\n",
			DP_UUID(pool_uuid), DP_UUID(pool_hdl_uuid), version);
		D_GOTO(out, rc = -DER_NONEXIST);
	}

	D_ALLOC_PTR(pool_tls);
	if (pool_tls == NULL)
		D_GOTO(out, rc = -DER_NOMEM);

	D_INIT_LIST_HEAD(&pool_tls->mpt_cont_hdl_list);
	pool_tls->mpt_pool_hdl = DAOS_HDL_INVAL;
	D_INIT_LIST_HEAD(&pool_tls->mpt_list);

	rc = ABT_eventual_create(0, &pool_tls->mpt_done_eventual);
	if (rc != ABT_SUCCESS)
		D_GOTO(out, rc = dss_abterr2der(rc));

	uuid_copy(pool_tls->mpt_pool_uuid, pool_uuid);
	uuid_copy(pool_tls->mpt_poh_uuid, pool_hdl_uuid);
	uuid_copy(pool_tls->mpt_coh_uuid, co_hdl_uuid);
	pool_tls->mpt_version        = version;
	pool_tls->mpt_generation     = generation;
	pool_tls->mpt_rec_count = 0;
	pool_tls->mpt_obj_count = 0;
	pool_tls->mpt_size = 0;
	pool_tls->mpt_root_hdl = DAOS_HDL_INVAL;
	pool_tls->mpt_max_eph        = max_eph;
	pool_tls->mpt_new_layout_ver = new_layout_ver;
	pool_tls->mpt_opc            = opc;
	pool_tls->mpt_pool           = ds_pool_child_lookup(pool_uuid);
	if (pool_tls->mpt_pool == NULL)
		D_GOTO(out, rc = -DER_NO_HDL);
	pool_tls->mpt_tgt_obj_ult_cnt   = 0;
	pool_tls->mpt_tgt_dkey_ult_cnt  = 0;

	if (pool_child->spc_pool->sp_incr_reint && opc == RB_OP_REBUILD &&
	    tgt_status == PO_COMP_ST_UP && tgt_in_ver <= pool_tls->mpt_version)
		pool_tls->mpt_reintegrating = 1;
	D_DEBUG(DB_REBUILD, DF_RB " tgt %d status %u in version %u, mpt_reintegrating %d\n",
		DP_RB_MPT(pool_tls), tgt_id, tgt_status, tgt_in_ver, pool_tls->mpt_reintegrating);

	pool_tls->mpt_inflight_size = 0;
	pool_tls->mpt_refcount = 1;
	if (svc_list) {
		rc = daos_rank_list_copy(&pool_tls->mpt_svc_list, svc_list);
		if (rc)
			D_GOTO(out, rc);
	}

	D_DEBUG(DB_REBUILD, DF_RB ": TLS %p create for hdls " DF_UUID "/" DF_UUID " " DF_RC "\n",
		DP_RB_MPT(pool_tls), pool_tls, DP_UUID(pool_hdl_uuid), DP_UUID(co_hdl_uuid),
		DP_RC(rc));
	d_list_add(&pool_tls->mpt_list, &obj_tls->ot_pool_list);
	migrate_pool_tls_get(pool_tls);
out:
	if (pool_child != NULL)
		ds_pool_child_put(pool_child);

	D_DEBUG(DB_TRACE, "create tls " DF_UUID ": " DF_RC "\n", DP_UUID(pool_uuid), DP_RC(rc));
	if (rc != 0) {
		migrate_pool_tls_put(pool_tls);
	} else {
		*p_tls = pool_tls;
	}

	return rc;
}

static void
mrone_recx_daos_vos_internal(struct migrate_one *mrone, bool daos2vos, int shard,
			     daos_iod_t *iods, int iods_num)
{
	daos_iod_t *iod;
	int cell_nr;
	int stripe_nr;
	int j;
	int k;

	D_ASSERT(daos_oclass_is_ec(&mrone->mo_oca));

	cell_nr = obj_ec_cell_rec_nr(&mrone->mo_oca);
	stripe_nr = obj_ec_stripe_rec_nr(&mrone->mo_oca);
	/* Convert the DAOS to VOS EC offset */
	for (j = 0; j < iods_num; j++) {
		iod = &iods[j];
		if (iod->iod_type == DAOS_IOD_SINGLE)
			continue;
		for (k = 0; k < iod->iod_nr; k++) {
			daos_recx_t *recx;

			recx = &iod->iod_recxs[k];
			D_ASSERTF(recx->rx_nr <= cell_nr, DF_U64"/"DF_U64"cell nr %d "DF_UOID"\n",
				  recx->rx_idx, recx->rx_nr, cell_nr, DP_UOID(mrone->mo_oid));
			if (daos2vos)
				recx->rx_idx = obj_ec_idx_daos2vos(recx->rx_idx,
								   stripe_nr,
								   cell_nr);
			else
				recx->rx_idx = obj_ec_idx_vos2daos(recx->rx_idx,
								   stripe_nr,
								   cell_nr,
								   shard);
			D_DEBUG(DB_REBUILD, DF_RB ": j %d k %d " DF_U64 "/" DF_U64 "\n",
				DP_RB_MRO(mrone), j, k, recx->rx_idx, recx->rx_nr);
		}
	}
}

static void
mrone_recx_daos2_vos(struct migrate_one *mrone, daos_iod_t *iods, int iods_num)
{
	mrone_recx_daos_vos_internal(mrone, true, -1, iods, iods_num);
}

static void
mrone_recx_vos2_daos(struct migrate_one *mrone, int shard, daos_iod_t *iods, int iods_num)
{
	shard = obj_ec_shard_off_by_layout_ver(mrone->mo_oid.id_layout_ver, mrone->mo_dkey_hash,
					       &mrone->mo_oca, shard);
	D_ASSERT(shard < obj_ec_data_tgt_nr(&mrone->mo_oca));
	mrone_recx_daos_vos_internal(mrone, false, shard, iods, iods_num);
}

enum {
	MEM_NO_WAIT,
	MEM_WAIT,
	MEM_LONG_WAIT,
};

static int
mrone_obj_fetch_internal(struct migrate_one *mrone, daos_handle_t oh, d_sg_list_t *sgls,
			 daos_iod_t *iods, int iod_num, daos_epoch_t eph, uint32_t flags,
			 d_iov_t *csum_iov_fetch, struct migrate_pool_tls *tls)
{
	struct migr_resource *res       = migr_hdl2res(&mrone->mo_data_rsh);
	uint32_t *extra_arg = NULL;
	uint64_t              then      = 0;
	uint64_t              now;
	int       rc;
	int                   wait = MEM_NO_WAIT;

	/* pass rebuild epoch by extra_arg */
	if (flags & DIOF_FETCH_EPOCH_EC_AGG_BOUNDARY) {
		D_ASSERTF(eph <= mrone->mo_epoch, "bad eph " DF_X64 ", mo_epoch " DF_X64 "\n", eph,
			  mrone->mo_epoch);
		extra_arg = (uint32_t *)mrone->mo_epoch;
	}
	D_ASSERT(res != NULL);
retry:
	rc = dsc_obj_fetch(oh, eph, &mrone->mo_dkey, iod_num, iods, sgls, NULL, flags, extra_arg,
			   csum_iov_fetch);
	if ((rc == -DER_TIMEDOUT || rc == -DER_FETCH_AGAIN || rc == -DER_NOMEM ||
	     rc == -DER_REBUILD_DELAY) &&
	    tls->mpt_version + 1 >= tls->mpt_pool->spc_map_version) {
		if (tls->mpt_fini) {
			DL_ERROR(rc, DF_RB ": dsc_obj_fetch " DF_UOID "failed when mpt_fini",
				 DP_RB_MPT(tls), DP_UOID(mrone->mo_oid));
			return rc;
		}
		/* If pool map does not change, then let's retry for timeout, instead of
		 * fail out.
		 */
		if (rc != -DER_NOMEM) {
			DL_WARN(rc, DF_RB ": retry " DF_UOID, DP_RB_MPT(tls),
				DP_UOID(mrone->mo_oid));
			dss_sleep(rc == -DER_REBUILD_DELAY ? 2000 + d_rand() % 2000 : 1000);
			D_GOTO(retry, rc);
		}

		now = daos_gettime_coarse();
		if (wait == MEM_NO_WAIT) {
			wait = MEM_WAIT;
			res->res_data.mem_waiting++;
			res->res_data.mem_err++;
			then = now;
		}
		/* sleep a few seconds before retry, give other layers a chance to
		 * release resources.
		 */
		dss_sleep((10 + rand() % 20) * 1000);
		if (wait != MEM_LONG_WAIT && now - then >= 600) {
			wait = MEM_LONG_WAIT;        /* flagged as long waiter */
			res->res_data.mem_ser_err++; /* counted as serious error */
			DL_ERROR(rc,
				 DF_RB " waited for 10 minutes, total memory errors: %lu/%lu,"
				       " total waiters: %lu, total revived: %lu",
				 DP_RB_MRO(mrone), res->res_data.mem_ser_err, res->res_data.mem_err,
				 res->res_data.mem_waiting, res->res_data.mem_revived);
		}
		D_GOTO(retry, rc);
	}
	if (wait != MEM_NO_WAIT) {
		D_ASSERT(res->res_data.mem_waiting > 0);
		res->res_data.mem_revived++;
		res->res_data.mem_waiting--;
	}
	return rc;
}

static inline int
migrate_pool_tls_get_status(struct migrate_pool_tls *tls)
{
	if (tls && tls->mpt_status)
		return tls->mpt_status;
	if (tls == NULL || tls->mpt_fini)
		return -DER_SHUTDOWN;

	return 0;
}

static int
mrone_obj_fetch(struct migrate_one *mrone, daos_handle_t oh, d_sg_list_t *sgls,
		daos_iod_t *iods, int iod_num, daos_epoch_t eph, uint32_t flags,
		d_iov_t *csum_iov_fetch)
{
	struct migrate_pool_tls *tls = mrone->mo_tls;
	int			rc = 0;

	if (tls->mpt_fini) {
		D_WARN(DF_RB " someone aborted the rebuild", DP_RB_MRO(mrone));
		D_GOTO(out, rc = migrate_pool_tls_get_status(tls));
	}

	if (daos_oclass_grp_size(&mrone->mo_oca) > 1)
		flags |= DIOF_TO_LEADER;

	rc = mrone_obj_fetch_internal(mrone, oh, sgls, iods, iod_num, eph,
				      flags, csum_iov_fetch, tls);
	if (rc != 0)
		D_GOTO(out, rc);

	if (csum_iov_fetch != NULL &&
	    csum_iov_fetch->iov_len > csum_iov_fetch->iov_buf_len) {
		/** retry dsc_obj_fetch with appropriate csum_iov
		 * buf length
		 */
		void *p;

		D_REALLOC(p, csum_iov_fetch->iov_buf,
			  csum_iov_fetch->iov_buf_len, csum_iov_fetch->iov_len);
		if (p == NULL)
			D_GOTO(out, rc = -DER_NOMEM);
		csum_iov_fetch->iov_buf_len = csum_iov_fetch->iov_len;
		csum_iov_fetch->iov_len = 0;
		csum_iov_fetch->iov_buf = p;

		rc = mrone_obj_fetch_internal(mrone, oh, sgls, iods, iod_num,
					      eph, flags, csum_iov_fetch, tls);
	}

out:
	return rc;
}

static int
migrate_csum_calc(struct daos_csummer *csummer, struct migrate_one *mrone, daos_iod_t *iods,
		  int iod_num, d_sg_list_t *sgls, d_iov_t *csum_iov,
		  struct dcs_iod_csums **iod_csums)
{
	int		rc;

	if (daos_oclass_is_ec(&mrone->mo_oca)) {
		D_DEBUG(DB_CSUM, DF_RB ": " DF_C_UOID_DKEY ": Calculating csums. IOD count: %d\n",
			DP_RB_MRO(mrone), DP_C_UOID_DKEY(mrone->mo_oid, &mrone->mo_dkey), iod_num);
		rc = daos_csummer_calc_iods(csummer, sgls, iods, NULL, iod_num, false, NULL,
					    -1, iod_csums);
		return rc;
	}

	D_DEBUG(DB_CSUM, DF_RB ": " DF_C_UOID_DKEY ": Using packed csums\n", DP_RB_MRO(mrone),
		DP_C_UOID_DKEY(mrone->mo_oid, &mrone->mo_dkey));
	/*
	 * The packed checksum iov is consumed as iod csums are unpacked, so
	 * callers that need to preserve the original iov must pass a mutable copy.
	 */
	D_ASSERT(csum_iov != NULL);
	rc = daos_csummer_alloc_iods_csums_with_packed(csummer, iods, iod_num, csum_iov, iod_csums);
	if (rc != 0)
		DL_ERROR(rc, DF_RB ": failed to alloc iod csums", DP_RB_MRO(mrone));

	return rc;
}

#define MIGRATE_STACK_SIZE	131072
#define MAX_BUF_SIZE		2048
#define CSUM_BUF_SIZE		256

/**
 * allocate the memory for the iods_csums and unpack the csum_iov into the
 * into the iods_csums.
 * Note: the csum_iov is modified so a shallow copy should be sent instead of
 * the original.
 */
/* Test only: whether \a dkey is the one selected by the fail value, see DAOS_REBUILD_DKEY_HANG. */
static bool
migrate_fail_dkey(daos_key_t *dkey)
{
	return dkey->iov_len == 1 && *(uint8_t *)dkey->iov_buf == (uint8_t)daos_fail_value_get();
}

/*
 * Epoch at which the records of \a mrone are written to the local VOS.
 *
 * The records of one migrate_one (one dkey, one enumeration view, one packed pool map version)
 * are written by one update, at one epoch, whatever their own epochs are.
 *
 * - Objects which are not EC: the highest epoch of the records. Each record is then written
 *   at or above its own epoch, so that it cannot be hidden by an older value, or by an older
 *   punch, which the target already has between the lowest and the highest epoch of the
 *   batch: for example a value it kept through an exclusion, or one a former try of this
 *   rebuild left there. All of the records were visible together at mo_epoch, the highest
 *   epoch is not above it, and nothing else enumerated in the same range can sit between a
 *   record and the highest epoch on the source and be lost on the target. The spare which
 *   is built this way is a valid source of a later rebuild, although its epochs differ from
 *   those of the other replicas.
 * - EC objects: the lowest epoch, as before. EC aggregation and the parity depend on the
 *   epochs of the replicated extents, see migrate_parity_epoch().
 */
static inline daos_epoch_t
migrate_wr_epoch(struct migrate_one *mrone)
{
	if (daos_oclass_is_ec(&mrone->mo_oca))
		return mrone->mo_min_epoch;

	return mrone->mo_max_epoch;
}

/*
 * Check the write epoch of \a mrone before anything of it is written: a batch with data of
 * an object which is not EC has 0 < highest epoch <= the upper bound of its range. If not,
 * the enumeration and the range do not fit: fail the object. -DER_INVAL is not an error for
 * which a rebuild is retried: an upgrade ends with it, and of any other rebuild the targets
 * which are reintegrated or drained are taken back; they are not reintegrated again by it.
 */
static int
migrate_wr_epoch_check(struct migrate_pool_tls *tls, struct migrate_one *mrone)
{
	int i;

	if (daos_oclass_is_ec(&mrone->mo_oca) || mrone->mo_iod_num == 0)
		return 0;

	if (unlikely(migrate_fail_dkey(&mrone->mo_dkey) &&
		     DAOS_FAIL_CHECK(DAOS_REBUILD_WR_EPOCH))) {
		/* the second byte of the fail value: 1 for no epoch, 2 for one above the range */
		if ((daos_fail_value_get() >> 8) == 1)
			mrone->mo_max_epoch = 0;
		else if ((daos_fail_value_get() >> 8) == 2)
			mrone->mo_max_epoch = mrone->mo_epoch + 1;
		/*
		 * 4 for no epoch, of a batch with an akey punch which would be replayed
		 * only. If a punch of the batch was replayed before this check the error
		 * is another one, so that a test sees it.
		 */
		for (i = 0; (daos_fail_value_get() >> 8) == 4 && i < mrone->mo_iod_num; i++) {
			if (mrone->mo_akey_punch_ephs[i] == 0 ||
			    mrone->mo_akey_punch_ephs[i] > tls->mpt_max_eph)
				continue;
			D_INFO(DF_RB ": " DF_UOID " dkey " DF_KEY " akey " DF_KEY " punch " DF_X64
				     ", a punch was replayed: %s\n",
			       DP_RB_MPT(tls), DP_UOID(mrone->mo_oid), DP_KEY(&mrone->mo_dkey),
			       DP_KEY(&mrone->mo_iods[i].iod_name), mrone->mo_akey_punch_ephs[i],
			       mrone->mo_punch_done ? "yes" : "no");
			if (mrone->mo_punch_done)
				return -DER_IO;
			mrone->mo_max_epoch = 0;
			break;
		}
	}

	D_DEBUG(DB_REBUILD,
		DF_RB ": " DF_UOID " dkey " DF_KEY " iod_num %d write at " DF_U64 ", lowest " DF_U64
		      ", range up to " DF_U64 "\n",
		DP_RB_MPT(tls), DP_UOID(mrone->mo_oid), DP_KEY(&mrone->mo_dkey), mrone->mo_iod_num,
		mrone->mo_max_epoch, mrone->mo_min_epoch, mrone->mo_epoch);

	if (mrone->mo_max_epoch == 0 || mrone->mo_max_epoch > mrone->mo_epoch) {
		D_ERROR(DF_RB ": " DF_UOID " dkey " DF_KEY " bad write epoch " DF_X64
			      ", range up to " DF_X64 "\n",
			DP_RB_MPT(tls), DP_UOID(mrone->mo_oid), DP_KEY(&mrone->mo_dkey),
			mrone->mo_max_epoch, mrone->mo_epoch);
		return -DER_INVAL;
	}

	return 0;
}

static int
migrate_fetch_update_inline(struct migrate_one *mrone, daos_handle_t oh,
			    struct ds_cont_child *ds_cont)
{
	d_sg_list_t		 sgls[OBJ_ENUM_UNPACK_MAX_IODS];
	d_iov_t			 iov[OBJ_ENUM_UNPACK_MAX_IODS];
	struct daos_csummer	*csummer = NULL;
	struct dcs_iod_csums	*iod_csums = NULL;
	int			 iod_cnt = 0;
	int			 start;
	char                     iov_buf[OBJ_ENUM_UNPACK_MAX_IODS][MAX_BUF_SIZE];
	daos_iod_t               drop_iod;
	int                      drop  = -1;
	/* the items which had something to migrate before the fetch */
	bool                     had[OBJ_ENUM_UNPACK_MAX_IODS] = {0};
	bool			 fetch = false;
	int			 i;
	int			 rc = 0;
	d_iov_t			*p_csum_iov = NULL;
	d_iov_t			 csum_iov = {0};
	d_iov_t                  packed_csum_iov = {0};
	uint64_t                 ts              = daos_gettime_coarse();

	D_ASSERT(mrone->mo_iod_num <= OBJ_ENUM_UNPACK_MAX_IODS);
	for (i = 0; i < mrone->mo_iod_num; i++) {
		if (mrone->mo_iods[i].iod_size == 0)
			continue;
		had[i] = true;

		/* Let's do real fetch for all EC object, since the
		 * checksum needs to be re-calculated for EC rebuild,
		 * and we do not have checksum information yet.
		 */
		if ((mrone->mo_sgls != NULL && mrone->mo_sgls[i].sg_nr > 0) &&
		     !daos_oclass_is_ec(&mrone->mo_oca)) {
			sgls[i] = mrone->mo_sgls[i];
		} else {
			sgls[i].sg_nr = 1;
			sgls[i].sg_nr_out = 1;
			d_iov_set(&iov[i], iov_buf[i], MAX_BUF_SIZE);
			sgls[i].sg_iovs = &iov[i];
			fetch = true;
		}
	}

	D_DEBUG(DB_REBUILD,
		DF_RB ": " DF_UOID " mrone %p dkey " DF_KEY " nr %d eph " DF_U64 " fetch %s\n",
		DP_RB_MRO(mrone), DP_UOID(mrone->mo_oid), mrone, DP_KEY(&mrone->mo_dkey),
		mrone->mo_iod_num, mrone->mo_epoch, fetch ? "yes" : "no");

	if (DAOS_FAIL_CHECK(DAOS_REBUILD_NO_UPDATE))
		return 0;

	if (DAOS_FAIL_CHECK(DAOS_REBUILD_UPDATE_FAIL))
		return -DER_INVAL;

	if (fetch) {
		if (!daos_oclass_is_ec(&mrone->mo_oca)) {
			rc = daos_iov_alloc(&csum_iov, CSUM_BUF_SIZE, false);
			if (rc != 0)
				D_GOTO(out, rc);

			p_csum_iov = &csum_iov;
		}

		rc = mrone_obj_fetch(mrone, oh, sgls, mrone->mo_iods, mrone->mo_iod_num,
				     mrone->mo_epoch, DIOF_FOR_MIGRATION, p_csum_iov);

		if (rc) {
			DL_ERROR(rc, DF_RB ": mrone_obj_fetch", DP_RB_MRO(mrone));
			D_GOTO(out, rc);
		}
	}

	if (daos_oclass_is_ec(&mrone->mo_oca) &&
	    !is_ec_parity_shard_by_layout_ver(mrone->mo_oid.id_layout_ver, mrone->mo_dkey_hash,
					      &mrone->mo_oca, mrone->mo_oid.id_shard))
		mrone_recx_daos2_vos(mrone, mrone->mo_iods, mrone->mo_iod_num);

	/*
	 * Test only, the second byte of the fail value is 3: the akey in the middle is taken as
	 * not fetched, so that the akeys before it and after it are written by two updates. Its
	 * packed checksum is skipped below, where its turn is.
	 */
	if (unlikely(mrone->mo_iod_num >= 3 && (daos_fail_value_get() >> 8) == 3 &&
		     migrate_fail_dkey(&mrone->mo_dkey) &&
		     DAOS_FAIL_CHECK(DAOS_REBUILD_WR_EPOCH))) {
		drop                          = mrone->mo_iod_num / 2;
		drop_iod                      = mrone->mo_iods[drop];
		mrone->mo_iods[drop].iod_size = 0;
	}

	/*
	 * An item which was enumerated with a value and comes back empty from a fetch which
	 * succeeded is skipped below, the other items are written and the result is success:
	 * what was to be migrated for it is not there. An item which was empty from the
	 * start is not one of these.
	 */
	for (i = 0; i < mrone->mo_iod_num; i++) {
		if (!had[i] || mrone->mo_iods[i].iod_size != 0)
			continue;
		D_WARN(DF_RB ": " DF_UOID " dkey " DF_KEY " akey " DF_KEY ": nothing was fetched "
			     "for an item which had a value, it is skipped\n",
		       DP_RB_MRO(mrone), DP_UOID(mrone->mo_oid), DP_KEY(&mrone->mo_dkey),
		       DP_KEY(&mrone->mo_iods[i].iod_name));
		migrate_incomplete(mrone->mo_tls, DS_RB_INC_DATA_LOSS);
	}

	if (!daos_oclass_is_ec(&mrone->mo_oca))
		packed_csum_iov = fetch ? csum_iov : mrone->mo_csum_iov;

	csummer = dsc_cont2csummer(dc_obj_hdl2cont_hdl(oh));
	for (i = 0, start = 0; i < mrone->mo_iod_num; i++) {
		daos_iod_t *iods = mrone->mo_iods;

		if (iods[i].iod_size > 0) {
			iod_cnt++;
			continue;
		}

		/* skip empty record */
		if (iod_cnt == 0) {
			D_DEBUG(DB_TRACE, DF_RB ": i %d iod_size = 0\n", DP_RB_MRO(mrone), i);
			start = i + 1;
			if (unlikely(i == drop)) {
				rc = migrate_csum_calc(csummer, mrone, &drop_iod, 1, &sgls[i],
						       &packed_csum_iov, &iod_csums);
				daos_csummer_free_ic(csummer, &iod_csums);
				if (rc != 0)
					break;
			}
			continue;
		}

		D_DEBUG(DB_TRACE, DF_RB ": update start %d cnt %d\n", DP_RB_MRO(mrone), start,
			iod_cnt);

		rc = migrate_csum_calc(csummer, mrone, &iods[start], iod_cnt, &sgls[start],
				       &packed_csum_iov, &iod_csums);
		if (rc != 0) {
			DL_ERROR(rc, DF_RB ": error calculating checksums", DP_RB_MRO(mrone));
			break;
		}

again1:
		rc = vos_obj_update(ds_cont->sc_hdl, mrone->mo_oid, migrate_wr_epoch(mrone),
				    mrone->mo_version, VOS_OF_REBUILD, &mrone->mo_dkey, iod_cnt,
				    &iods[start], iod_csums, &sgls[start]);

		OBJ_CHECK_EAGAIN(rc, ts, "vos_obj_update (1)", mrone->mo_oid, again1);

		daos_csummer_free_ic(csummer, &iod_csums);
		if (rc) {
			DL_ERROR(rc, DF_RB ": migrate failed", DP_RB_MRO(mrone));
			break;
		}
		iod_cnt = 0;
		start = i + 1;
		if (unlikely(i == drop)) {
			rc = migrate_csum_calc(csummer, mrone, &drop_iod, 1, &sgls[i],
					       &packed_csum_iov, &iod_csums);
			daos_csummer_free_ic(csummer, &iod_csums);
			if (rc != 0)
				break;
		}
	}

	if (iod_cnt > 0) {
		rc = migrate_csum_calc(csummer, mrone, &mrone->mo_iods[start], iod_cnt,
				       &sgls[start], &packed_csum_iov, &iod_csums);
		if (rc != 0) {
			DL_ERROR(rc, DF_RB ": error calculating checksums", DP_RB_MRO(mrone));
			D_GOTO(out, rc);
		}

again2:
		rc = vos_obj_update(ds_cont->sc_hdl, mrone->mo_oid, migrate_wr_epoch(mrone),
				    mrone->mo_version, VOS_OF_REBUILD, &mrone->mo_dkey, iod_cnt,
				    &mrone->mo_iods[start], iod_csums, &sgls[start]);

		OBJ_CHECK_EAGAIN(rc, ts, "vos_obj_update (2)", mrone->mo_oid, again2);

		daos_csummer_free_ic(csummer, &iod_csums);
		if (rc) {
			DL_ERROR(rc, DF_RB ": migrate failed", DP_RB_MRO(mrone));
			D_GOTO(out, rc);
		}
	}

out:
	if (csum_iov.iov_buf != NULL)
		D_FREE(csum_iov.iov_buf);

	return rc;
}

static int
migrate_update_parity(struct migrate_one *mrone, daos_epoch_t parity_eph,
		      struct ds_cont_child *ds_cont, unsigned char *buffer,
		      daos_off_t offset, daos_size_t size, daos_iod_t *iod,
		      unsigned char *p_bufs[], struct daos_csummer *csummer, bool encode)
{
	struct daos_oclass_attr	*oca = &mrone->mo_oca;
	daos_size_t		 stride_nr = obj_ec_stripe_rec_nr(oca);
	daos_size_t		 cell_nr = obj_ec_cell_rec_nr(oca);
	daos_size_t		split_size;
	daos_recx_t		 tmp_recx;
	d_iov_t			 tmp_iov;
	d_sg_list_t		 tmp_sgl;
	daos_size_t		 write_nr;
	struct dcs_iod_csums	*iod_csums = NULL;
	int                      rc        = 0;
	uint64_t                 ts        = daos_gettime_coarse();

	split_size = encode ? stride_nr : cell_nr;
	tmp_sgl.sg_nr = tmp_sgl.sg_nr_out = 1;
	while (size > 0) {
		if (offset % split_size != 0)
			write_nr = min(roundup(offset, split_size) - offset, size);
		else
			write_nr = min(split_size, size);

		if (write_nr == stride_nr) {
			unsigned int shard;

			D_ASSERT(encode);
			shard = obj_ec_shard_off_by_layout_ver(mrone->mo_oid.id_layout_ver,
							       mrone->mo_dkey_hash, &mrone->mo_oca,
							       mrone->mo_oid.id_shard);
			D_ASSERT(shard >= obj_ec_data_tgt_nr(oca));
			shard -= obj_ec_data_tgt_nr(oca);
			D_ASSERT(shard < obj_ec_parity_tgt_nr(oca));
			rc = obj_ec_encode_buf(mrone->mo_oid.id_pub,
					       oca, iod->iod_size, buffer,
					       p_bufs);
			if (rc)
				D_GOTO(out, rc);
			tmp_recx.rx_idx = obj_ec_idx_daos2vos(offset, stride_nr,
							      cell_nr);
			tmp_recx.rx_idx |= PARITY_INDICATOR;
			tmp_recx.rx_nr = cell_nr;
			d_iov_set(&tmp_iov, p_bufs[shard],
				  cell_nr * iod->iod_size);
			D_DEBUG(DB_IO, DF_RB ": parity " DF_X64 "/" DF_U64 " " DF_U64 "\n",
				DP_RB_MRO(mrone), tmp_recx.rx_idx, tmp_recx.rx_nr, iod->iod_size);
		} else {
			tmp_recx.rx_idx = offset;
			tmp_recx.rx_nr = write_nr;
			d_iov_set(&tmp_iov, buffer, write_nr * iod->iod_size);
			D_DEBUG(DB_IO, DF_RB ": replicate " DF_U64 "/" DF_U64 " " DF_U64 "\n",
				DP_RB_MRO(mrone), tmp_recx.rx_idx, tmp_recx.rx_nr, iod->iod_size);
		}

		tmp_sgl.sg_iovs = &tmp_iov;
		iod->iod_recxs = &tmp_recx;
		iod->iod_nr = 1;
		rc = daos_csummer_calc_iods(csummer, &tmp_sgl, iod, NULL, 1,
					    false, NULL, 0, &iod_csums);
		if (rc != 0) {
			DL_ERROR(rc, DF_RB ": drror calculating checksums", DP_RB_MRO(mrone));
			D_GOTO(out, rc);
		}

again:
		rc = vos_obj_update(ds_cont->sc_hdl, mrone->mo_oid,
				    parity_eph, mrone->mo_version,
				    VOS_OF_REBUILD, &mrone->mo_dkey, 1, iod, iod_csums,
				    &tmp_sgl);

		OBJ_CHECK_EAGAIN(rc, ts, "vos_obj_update", mrone->mo_oid, again);

		if (rc != 0)
			D_GOTO(out, rc);

		size -= write_nr;
		offset += write_nr;
		buffer += write_nr * iod->iod_size;
	}
out:
	daos_csummer_free_ic(csummer, &iod_csums);
	return rc;
}

/*
 * Epoch at which an extent is written to the rebuilt parity shard.
 *
 * - Parity extents (@encode) are re-encoded at the enumerated epoch.
 * - Replica extents enumerated from a healthy parity shard (mo_from_parity,
 *   partial stripe updates not yet EC aggregated) keep their enumerated
 *   epoch as well: the same update lives at that epoch on the data shards
 *   and on the other parity shards, and this copy is the enumeration source
 *   of later rebuilds. Writing them at mo_epoch instead inflates the epoch of
 *   every data shard rebuilt from this copy; EC aggregation led by another
 *   parity shard then produces parity at the original epoch, below those
 *   data records, and a later from-parity migration fetch at the parity
 *   epoch finds nothing on the healthy data shard (DER_DATA_LOSS).
 * - Extents enumerated from the data shards (no parity shard alive, see
 *   migrate_enum_unpack_cb()) may be below the EC aggregation boundary since
 *   the parity that covered them is gone. They are written as replicas at
 *   mo_epoch so that EC aggregation sees them and re-generates the parity.
 */
static inline daos_epoch_t
migrate_parity_epoch(struct migrate_one *mrone, daos_epoch_t epoch, bool encode)
{
	if (encode || mrone->mo_from_parity)
		return epoch;

	return mrone->mo_epoch;
}

static int
__migrate_fetch_update_parity(struct migrate_one *mrone, daos_handle_t oh, daos_iod_t *iods,
			      daos_epoch_t fetch_eph, daos_epoch_t **ephs, uint32_t iods_num,
			      struct ds_cont_child *ds_cont, uint32_t flags, bool encode)
{
	d_sg_list_t	 sgls[OBJ_ENUM_UNPACK_MAX_IODS];
	d_iov_t		 iov[OBJ_ENUM_UNPACK_MAX_IODS] = { 0 };
	char		*data;
	daos_size_t	 size;
	unsigned int	 p = obj_ec_parity_tgt_nr(&mrone->mo_oca);
	daos_size_t	stride_nr = obj_ec_stripe_rec_nr(&mrone->mo_oca);
	unsigned char	*p_bufs[OBJ_EC_MAX_P] = { 0 };
	struct daos_csummer	*csummer = NULL;
	unsigned char	*ptr;
	int		 i;
	int		 rc;

	D_ASSERT(iods_num <= OBJ_ENUM_UNPACK_MAX_IODS);
	for (i = 0; i < iods_num; i++) {
		size = daos_iods_len(&iods[i], 1);
		D_ALLOC(data, size);
		if (data == NULL)
			D_GOTO(out, rc = -DER_NOMEM);

		d_iov_set(&iov[i], data, size);
		sgls[i].sg_nr = 1;
		sgls[i].sg_nr_out = 1;
		sgls[i].sg_iovs = &iov[i];
	}

	D_DEBUG(DB_REBUILD,
		DF_RB ": " DF_UOID " mrone %p dkey " DF_KEY " nr %d eph " DF_U64
		      " encode %d from_parity %d\n",
		DP_RB_MRO(mrone), DP_UOID(mrone->mo_oid), mrone, DP_KEY(&mrone->mo_dkey), iods_num,
		mrone->mo_epoch, encode, mrone->mo_from_parity);

	rc = mrone_obj_fetch(mrone, oh, sgls, iods, iods_num, fetch_eph, flags, NULL);
	if (rc) {
		DL_ERROR(rc, DF_RB ": migrate dkey " DF_KEY " failed", DP_RB_MRO(mrone),
			 DP_KEY(&mrone->mo_dkey));
		D_GOTO(out, rc);
	}

	csummer = dsc_cont2csummer(dc_obj_hdl2cont_hdl(oh));
	for (i = 0; i < iods_num; i++) {
		daos_off_t	offset;
		daos_iod_t	tmp_iod;
		daos_epoch_t	parity_eph;
		int		j;

		offset = iods[i].iod_recxs[0].rx_idx;
		size = iods[i].iod_recxs[0].rx_nr;
		/* see migrate_parity_epoch() */
		parity_eph = migrate_parity_epoch(mrone, ephs[i][0], encode);
		tmp_iod = iods[i];
		ptr = iov[i].iov_buf;
		for (j = 1; j < iods[i].iod_nr; j++) {
			daos_recx_t	*recx = &iods[i].iod_recxs[j];
			daos_epoch_t     eph  = migrate_parity_epoch(mrone, ephs[i][j], encode);

			/* Merge contiguous recxs in the same stripe only when they are
			 * written at the same epoch, so that replica extents enumerated
			 * from a parity shard keep their own epochs.
			 */
			if (offset + size == recx->rx_idx &&
			    offset / stride_nr == recx->rx_idx / stride_nr && eph == parity_eph) {
				size += recx->rx_nr;
				continue;
			}

			rc = migrate_update_parity(mrone, parity_eph, ds_cont, ptr, offset,
						   size, &tmp_iod, p_bufs, csummer, encode);
			if (rc)
				D_GOTO(out, rc);
			ptr += size * iods[i].iod_size;
			offset = recx->rx_idx;
			size = recx->rx_nr;
			parity_eph = eph;
		}

		if (size > 0) {
			rc = migrate_update_parity(mrone, parity_eph, ds_cont, ptr, offset,
						   size, &tmp_iod, p_bufs, csummer, encode);
			if (rc)
				D_GOTO(out, rc);
		}
	}
out:
	for (i = 0; i < iods_num; i++) {
		if (iov[i].iov_buf)
			D_FREE(iov[i].iov_buf);
	}

	for (i = 0; i < p; i++) {
		if (p_bufs[i] != NULL)
			D_FREE(p_bufs[i]);
	}

	return rc;
}

static int
migrate_fetch_update_parity(struct migrate_one *mrone, daos_handle_t oh,
			    struct ds_cont_child *ds_cont)
{
	int i;
	int j;
	int rc = 0;

	/* If it is parity recxs from another replica, then let's encode it anyway */
	for (i = 0; i < mrone->mo_iods_num_from_parity; i++) {
		for (j = 0; j < mrone->mo_iods_from_parity[i].iod_nr; j++) {
			daos_iod_t iod = mrone->mo_iods_from_parity[i];
			daos_epoch_t fetch_eph;
			daos_epoch_t update_eph;
			daos_epoch_t *update_eph_p;

			iod.iod_nr = 1;
			iod.iod_recxs = &mrone->mo_iods_from_parity[i].iod_recxs[j];
			/* If the epoch is higher than EC aggregate boundary, then
			 * it should use stable epoch to fetch the data, since
			 * the data could be aggregated independently on parity
			 * and data shard, so it should select the minimum epoch
			 * between stable epoch and boundary epoch as the recovery
			 * epoch to make sure parity data rebuilt will not be interfered
			 * by the newer update.
			 *
			 * Otherwise there might be partial update on this rebuilding
			 * shard, so let's use the epoch from the parity shard to fetch
			 * the data here, which will make sure partial update will not
			 * be fetched here. And also EC aggregation is being disabled
			 * at the moment, so there should not be any vos aggregation
			 * impact this process as well.
			 */
			if (ds_cont->sc_ec_agg_eph_boundary >
			    mrone->mo_iods_update_ephs_from_parity[i][j])
				fetch_eph = min(ds_cont->sc_ec_agg_eph_boundary, mrone->mo_epoch);
			else
				fetch_eph = mrone->mo_iods_update_ephs_from_parity[i][j];

			update_eph = mrone->mo_iods_update_ephs_from_parity[i][j];
			update_eph_p = &update_eph;
			rc           = __migrate_fetch_update_parity(
                            mrone, oh, &iod, fetch_eph, &update_eph_p, 1, ds_cont,
                            DIOF_FOR_MIGRATION | DIOF_FETCH_EPOCH_EC_AGG_BOUNDARY, true);
			if (rc)
				return rc;
		}
	}

	/* Otherwise, keep it as replicate recx */
	if (mrone->mo_iod_num > 0) {
		rc = __migrate_fetch_update_parity(mrone, oh, mrone->mo_iods, mrone->mo_epoch,
						   mrone->mo_iods_update_ephs, mrone->mo_iod_num,
						   ds_cont, DIOF_FOR_MIGRATION, false);
	}

	return rc;
}

static void
mrone_dump_info(struct migrate_one *mrone, daos_handle_t oh, daos_iod_t *iod)
{
	int i;

	if (daos_is_dkey_uint64(mrone->mo_oid.id_pub) && mrone->mo_dkey.iov_len == 8)
		D_INFO(DF_RB ": " DF_UOID " int dkey " DF_U64 ", akey " DF_KEY ", iod_type %d, "
			     " iod_nr %d, iod_size " DF_U64,
		       DP_RB_MPT(mrone->mo_tls), DP_UOID(mrone->mo_oid),
		       *(uint64_t *)mrone->mo_dkey.iov_buf, DP_KEY(&iod->iod_name), iod->iod_type,
		       iod->iod_nr, iod->iod_size);
	else
		D_INFO(DF_RB ": " DF_UOID " dkey " DF_KEY ", akey " DF_KEY ", iod_type %d, "
			     " iod_nr %d, iod_size " DF_U64,
		       DP_RB_MPT(mrone->mo_tls), DP_UOID(mrone->mo_oid), DP_KEY(&mrone->mo_dkey),
		       DP_KEY(&iod->iod_name), iod->iod_type, iod->iod_nr, iod->iod_size);
	if (iod->iod_type == DAOS_IOD_ARRAY)
		for (i = 0; i < min(8, iod->iod_nr); i++)
			D_INFO("recxs[%d] - " DF_RECX, i, DP_RECX(iod->iod_recxs[i]));
	obj_dump_grp_layout(oh, mrone->mo_oid.id_shard);
}

static int
migrate_fetch_update_single(struct migrate_one *mrone, daos_handle_t oh,
			    struct ds_cont_child *ds_cont)
{
	d_sg_list_t		 sgls[OBJ_ENUM_UNPACK_MAX_IODS];
	d_iov_t			 iov[OBJ_ENUM_UNPACK_MAX_IODS] = { 0 };
	struct dcs_layout	 los[OBJ_ENUM_UNPACK_MAX_IODS] = { 0 };
	char			*data;
	daos_size_t		 size;
	d_iov_t			 csum_iov = {0};
	d_iov_t                  packed_csum_iov = {0};
	d_iov_t			*p_csum_iov = NULL;
	struct daos_csummer	*csummer = NULL;
	struct dcs_iod_csums	*iod_csums = NULL;
	uint64_t		 update_flags = VOS_OF_REBUILD;
	uint32_t		tgt_off = 0;
	int			 i;
	int			 rc;
	uint64_t                 ts = daos_gettime_coarse();

	D_ASSERT(mrone->mo_iod_num <= OBJ_ENUM_UNPACK_MAX_IODS);
	for (i = 0; i < mrone->mo_iod_num; i++) {
		D_ASSERT(mrone->mo_iods[i].iod_type == DAOS_IOD_SINGLE);

		size = daos_iods_len(&mrone->mo_iods[i], 1);
		D_ASSERT(size != -1);
		D_ALLOC(data, size);
		if (data == NULL)
			D_GOTO(out, rc = -DER_NOMEM);

		d_iov_set(&iov[i], data, size);
		sgls[i].sg_nr = 1;
		sgls[i].sg_nr_out = 1;
		sgls[i].sg_iovs = &iov[i];
	}

	D_DEBUG(DB_REBUILD, DF_RB ": " DF_UOID " mrone %p dkey " DF_KEY " nr %d eph " DF_U64 "\n",
		DP_RB_MRO(mrone), DP_UOID(mrone->mo_oid), mrone, DP_KEY(&mrone->mo_dkey),
		mrone->mo_iod_num, mrone->mo_epoch);

	if (!daos_oclass_is_ec(&mrone->mo_oca)) {
		rc = daos_iov_alloc(&csum_iov, CSUM_BUF_SIZE, false);
		if (rc != 0)
			D_GOTO(out, rc);
		p_csum_iov = &csum_iov;
	}

	rc = mrone_obj_fetch(mrone, oh, sgls, mrone->mo_iods, mrone->mo_iod_num,
			     mrone->mo_epoch, DIOF_FOR_MIGRATION, p_csum_iov);
	/* migrate_csum_calc() may change csum_iov->iov_buf, so make a copy as original csum_iov
	 * will be freed by daos_iov_free() below.
	 */
	packed_csum_iov = csum_iov;
	if (rc == -DER_CSUM) {
		DL_ERROR(rc,
			 DF_RB ": migrate dkey " DF_KEY " failed because of checksum error. "
			       "Don't fail whole rebuild",
			 DP_RB_MRO(mrone), DP_KEY(&mrone->mo_dkey));
		migrate_incomplete(mrone->mo_tls, DS_RB_INC_CSUM);
		D_GOTO(out, rc = 0);
	}
	if (rc) {
		DL_ERROR(rc, DF_RB ": migrate dkey " DF_KEY " failed", DP_RB_MRO(mrone),
			 DP_KEY(&mrone->mo_dkey));
		D_GOTO(out, rc);
	}

	if (daos_oclass_is_ec(&mrone->mo_oca))
		tgt_off = obj_ec_shard_off_by_layout_ver(mrone->mo_oid.id_layout_ver,
							 mrone->mo_dkey_hash, &mrone->mo_oca,
							 mrone->mo_oid.id_shard);
	for (i = 0; i < mrone->mo_iod_num; i++) {
		daos_iod_t	*iod = &mrone->mo_iods[i];

		if (mrone->mo_iods[i].iod_size == 0) {
			static __thread int log_nr;

			/* Do not pass a zero-sized IOD to VOS: it would trigger an assertion.
			 *
			 * Enumeration found a record, but the fetch returned iod_size == 0.
			 * Possible causes include:
			 * 1. A placement mismatch routes the fetch to a target without the record.
			 * 2. The fetch epoch precedes the epoch at which the record is visible.
			 * 3. An in-flight update was not resolved by DTX resync. For example,
			 *    enumeration may see a committable DTX on a parity shard while the
			 *    corresponding DTX on a data shard is still prepared and its record
			 *    is not visible to the migration fetch.
			 *
			 * No safe recovery is implemented here. Return -DER_DATA_LOSS to stop
			 * this migration attempt; migrate_one_ult() does not propagate this
			 * error to the target's migration status, so it does not fail the
			 * overall rebuild.
			 */
			rc = -DER_DATA_LOSS;
			DL_INFO(rc,
				DF_RB ": cont " DF_UUID " obj " DF_UOID " dkey " DF_KEY " " DF_KEY
				      " nr %d/%d eph " DF_X64,
				DP_RB_MRO(mrone), DP_UUID(mrone->mo_cont_uuid),
				DP_UOID(mrone->mo_oid), DP_KEY(&mrone->mo_dkey),
				DP_KEY(&mrone->mo_iods[i].iod_name), mrone->mo_iod_num, i,
				mrone->mo_epoch);
			if (log_nr <= 128) {
				mrone_dump_info(mrone, oh, &mrone->mo_iods[i]);
				log_nr++;
			}
			D_GOTO(out, rc);
		}

		if (!daos_oclass_is_ec(&mrone->mo_oca))
			continue;

		if (obj_ec_singv_one_tgt(iod->iod_size, &sgls[i], &mrone->mo_oca)) {
			D_DEBUG(DB_REBUILD, DF_RB ": " DF_UOID " one tgt.\n", DP_RB_MRO(mrone),
				DP_UOID(mrone->mo_oid));
			los[i].cs_even_dist = 0;
			continue;
		}

		if (is_ec_parity_shard_by_layout_ver(mrone->mo_oid.id_layout_ver,
						     mrone->mo_dkey_hash,
						     &mrone->mo_oca, mrone->mo_oid.id_shard)) {
			rc = obj_ec_singv_encode_buf(mrone->mo_oid, mrone->mo_oid.id_layout_ver,
						     &mrone->mo_oca, mrone->mo_dkey_hash,
						     iod, &sgls[i],
						     &sgls[i].sg_iovs[0]);
			if (rc)
				D_GOTO(out, rc);
		} else {
			rc = obj_ec_singv_split(mrone->mo_oid, mrone->mo_oid.id_layout_ver,
						&mrone->mo_oca, mrone->mo_dkey_hash,
						iod->iod_size, &sgls[i]);
			if (rc)
				D_GOTO(out, rc);
		}

		obj_singv_ec_rw_filter(mrone->mo_oid, &mrone->mo_oca, tgt_off, iod,
				       NULL, mrone->mo_epoch, ORF_EC, 1, true, false, NULL);
		los[i].cs_even_dist = 1;
		los[i].cs_bytes = obj_ec_singv_cell_bytes(
					mrone->mo_iods[i].iod_size,
					&mrone->mo_oca);
		los[i].cs_nr = obj_ec_tgt_nr(&mrone->mo_oca);
		D_DEBUG(DB_CSUM, DF_RB ": los[%d]: " DF_LAYOUT "\n", DP_RB_MRO(mrone), i,
			DP_LAYOUT(los[i]));
	}

	csummer = dsc_cont2csummer(dc_obj_hdl2cont_hdl(oh));
	rc      = migrate_csum_calc(csummer, mrone, mrone->mo_iods, mrone->mo_iod_num, sgls,
				    &packed_csum_iov, &iod_csums);
	if (rc != 0) {
		DL_ERROR(rc, DF_RB ": unable to calculate iod csums", DP_RB_MRO(mrone));
		goto out;
	}

	if (daos_oclass_is_ec(&mrone->mo_oca))
		update_flags |= VOS_OF_EC;

again:
	rc = vos_obj_update(ds_cont->sc_hdl, mrone->mo_oid, migrate_wr_epoch(mrone),
			    mrone->mo_version, update_flags, &mrone->mo_dkey, mrone->mo_iod_num,
			    mrone->mo_iods, iod_csums, sgls);
	OBJ_CHECK_EAGAIN(rc, ts, "vos_obj_update", mrone->mo_oid, again);
out:
	for (i = 0; i < mrone->mo_iod_num; i++) {
		if (iov[i].iov_buf)
			D_FREE(iov[i].iov_buf);

		/* since iod_recxs is being used by single value update somehow,
		 * let's reset it after update.
		 */
		if (mrone->mo_iods[i].iod_type == DAOS_IOD_SINGLE)
			mrone->mo_iods[i].iod_recxs = NULL;
	}

	daos_csummer_free_ic(csummer, &iod_csums);
	daos_iov_free(&csum_iov);

	return rc;
}

static int
__migrate_fetch_update_bulk(struct migrate_one *mrone, daos_handle_t oh,
			    daos_iod_t *iods, int iod_num, daos_epoch_t fetch_eph,
			    daos_epoch_t update_eph,
			    uint32_t flags, struct ds_cont_child *ds_cont)
{
	d_sg_list_t           sgls[OBJ_ENUM_UNPACK_MAX_IODS];
	daos_handle_t         ioh;
	int                   sgl_cnt    = 0;
	d_iov_t               csum_iov   = {0};
	d_iov_t               packed_csum_iov = {0};
	struct daos_csummer  *csummer    = NULL;
	struct dcs_iod_csums *iod_csums  = NULL;
	d_iov_t              *p_csum_iov = NULL;
	int                   rc, rc1, i;
	uint64_t              ts = daos_gettime_coarse();

	if (daos_oclass_is_ec(&mrone->mo_oca))
		mrone_recx_daos2_vos(mrone, iods, iod_num);

	D_ASSERT(iod_num <= OBJ_ENUM_UNPACK_MAX_IODS);

again:
	rc = vos_update_begin(ds_cont->sc_hdl, mrone->mo_oid, update_eph, VOS_OF_REBUILD,
			      &mrone->mo_dkey, iod_num, iods, mrone->mo_iods_csums,
			      0, &ioh, NULL);
	if (rc != 0) {
		DL_ERROR(rc, DF_RB ": " DF_UOID ": preparing update failed", DP_RB_MRO(mrone),
			 DP_UOID(mrone->mo_oid));
		return rc;
	}

	rc = bio_iod_prep(vos_ioh2desc(ioh), BIO_CHK_TYPE_REBUILD, NULL,
			  CRT_BULK_RW);
	if (rc) {
		DL_ERROR(rc, DF_RB ": prepare EIOD for " DF_UOID " error", DP_RB_MRO(mrone),
			 DP_UOID(mrone->mo_oid));
		goto end;
	}

	for (i = 0; i < iod_num; i++) {
		struct bio_sglist	*bsgl;

		bsgl = vos_iod_sgl_at(ioh, i);
		D_ASSERT(bsgl != NULL);

		rc = bio_sgl_convert(bsgl, &sgls[i]);
		if (rc)
			goto post;
		sgl_cnt++;
	}

	D_DEBUG(DB_REBUILD,
		DF_RB ": " DF_UOID " mrone %p dkey " DF_KEY " nr %d eph " DF_X64 "/" DF_X64 "\n",
		DP_RB_MRO(mrone), DP_UOID(mrone->mo_oid), mrone, DP_KEY(&mrone->mo_dkey), iod_num,
		mrone->mo_epoch, update_eph);

	if (daos_oclass_is_ec(&mrone->mo_oca))
		mrone_recx_vos2_daos(mrone, mrone->mo_oid.id_shard, iods, iod_num);

	if (!daos_oclass_is_ec(&mrone->mo_oca)) {
		rc = daos_iov_alloc(&csum_iov, CSUM_BUF_SIZE, false);
		if (rc != 0)
			D_GOTO(post, rc);
		p_csum_iov = &csum_iov;
	}

	rc = mrone_obj_fetch(mrone, oh, sgls, iods, iod_num, fetch_eph, flags, p_csum_iov);
	/* migrate_csum_calc() may change csum_iov->iov_buf, so make a copy as original csum_iov
	 * will be freed by daos_iov_free() below.
	 */
	packed_csum_iov = csum_iov;
	if (rc) {
		DL_ERROR(rc, DF_RB ": migrate dkey " DF_KEY " failed", DP_RB_MRO(mrone),
			 DP_KEY(&mrone->mo_dkey));
		D_GOTO(post, rc);
	}

	/*
	 * Convert recxs back to VOS-space before computing checksums, so that
	 * csum chunk boundaries match the VOS offsets where data and csums will
	 * be stored. Must happen after fetch (needs DAOS-space) and before
	 * migrate_csum_calc().
	 */
	if (daos_oclass_is_ec(&mrone->mo_oca))
		mrone_recx_daos2_vos(mrone, iods, iod_num);

	csummer = dsc_cont2csummer(dc_obj_hdl2cont_hdl(oh));
	rc = migrate_csum_calc(csummer, mrone, iods, iod_num, sgls, &packed_csum_iov, &iod_csums);
	if (rc != 0) {
		DL_ERROR(rc, DF_RB ": failed to calculate iod csums", DP_RB_MRO(mrone));
		D_GOTO(post, rc);
	}

	vos_set_io_csum(ioh, iod_csums);
post:
	for (i = 0; i < sgl_cnt; i++)
		d_sgl_fini(&sgls[i], false);

	rc = bio_iod_post(vos_ioh2desc(ioh), rc);
	if (rc)
		DL_ERROR(rc, DF_RB ": post EIOD for " DF_UOID " error", DP_RB_MRO(mrone),
			 DP_UOID(mrone->mo_oid));

	for (i = 0; rc == 0 && i < iod_num; i++) {
		if (iods[i].iod_size == 0) {
			static __thread int log_nr;

			/* Do not pass a zero-sized IOD to VOS: it would trigger an assertion.
			 *
			 * Enumeration found a record, but the fetch returned iod_size == 0.
			 * Possible causes include:
			 * 1. A placement mismatch routes the fetch to a target without the record.
			 * 2. The fetch epoch precedes the epoch at which the record is visible.
			 * 3. An in-flight update was not resolved by DTX resync. For example,
			 *    enumeration may see a committable DTX on a parity shard while the
			 *    corresponding DTX on a data shard is still prepared and its record
			 *    is not visible to the migration fetch.
			 *
			 * No safe recovery is implemented here. Return -DER_DATA_LOSS to stop
			 * this migration attempt; migrate_one_ult() does not propagate this
			 * error to the target's migration status, so it does not fail the
			 * overall rebuild.
			 */
			rc = -DER_DATA_LOSS;
			DL_INFO(rc,
				DF_RB ": cont " DF_UUID " obj " DF_UOID " dkey " DF_KEY " " DF_KEY
				      " nr %d/%d mo_epoch " DF_X64 " fetch_eph " DF_X64,
				DP_RB_MRO(mrone), DP_UUID(mrone->mo_cont_uuid),
				DP_UOID(mrone->mo_oid), DP_KEY(&mrone->mo_dkey),
				DP_KEY(&iods[i].iod_name), iod_num, i, mrone->mo_epoch, fetch_eph);
			if (log_nr <= 128) {
				mrone_dump_info(mrone, oh, &iods[i]);
				log_nr++;
			}
			D_GOTO(end, rc);
		}
	}
end:
	rc1 = vos_update_end(ioh, mrone->mo_version, &mrone->mo_dkey, rc, NULL,
			     NULL);
	daos_csummer_free_ic(csummer, &iod_csums);
	daos_iov_free(&csum_iov);
	if (rc == 0)
		rc = rc1;

	OBJ_CHECK_EAGAIN(rc, ts, "vos_update_end", mrone->mo_oid, again);

	if (rc)
		DL_ERROR(rc, DF_RB ": " DF_UOID " migrate error", DP_RB_MRO(mrone),
			 DP_UOID(mrone->mo_oid));

	return rc;
}

static int
migrate_fetch_update_bulk(struct migrate_one *mrone, daos_handle_t oh,
			  struct ds_cont_child *ds_cont)
{
	int i;
	int j;
	int rc = 0;

	if (!daos_oclass_is_ec(&mrone->mo_oca))
		return __migrate_fetch_update_bulk(mrone, oh, mrone->mo_iods, mrone->mo_iod_num,
						   mrone->mo_epoch, migrate_wr_epoch(mrone),
						   DIOF_FOR_MIGRATION, ds_cont);

	/* For EC object, if the migration include both extent from parity rebuild
	 * and extent from replicate rebuild, let rebuild the extent with parity first,
	 * then extent from replication.
	 */
	for (i = 0; i < mrone->mo_iods_num_from_parity; i++) {
		for (j = 0; j < mrone->mo_iods_from_parity[i].iod_nr; j++) {
			daos_iod_t iod = mrone->mo_iods_from_parity[i];
			daos_epoch_t fetch_eph;

			iod.iod_nr = 1;
			iod.iod_recxs = &mrone->mo_iods_from_parity[i].iod_recxs[j];

			/* If the epoch is higher than EC aggregate boundary, then
			 * it should use stable epoch to fetch the data, since
			 * the data could be aggregated independently on parity
			 * and data shard, so using stable epoch could make sure
			 * the consistency view during rebuild. And also EC aggregation
			 * should already aggregate the parity, so there should not
			 * be any partial update on the parity as well.
			 *
			 * Otherwise there might be partial update on this rebuilding
			 * shard, so let's use the epoch from the parity shard to fetch
			 * the data here, which will make sure partial update will not
			 * be fetched here. And also EC aggregation is being disabled
			 * at the moment, so there should not be any vos aggregation
			 * impact this process as well.
			 */
			if (ds_cont->sc_ec_agg_eph_boundary >
			    mrone->mo_iods_update_ephs_from_parity[i][j])
				fetch_eph = min(ds_cont->sc_ec_agg_eph_boundary, mrone->mo_epoch);
			else
				fetch_eph = mrone->mo_iods_update_ephs_from_parity[i][j];
			rc = __migrate_fetch_update_bulk(
			    mrone, oh, &iod, 1, fetch_eph,
			    mrone->mo_iods_update_ephs_from_parity[i][j],
			    DIOF_EC_RECOV_FROM_PARITY | DIOF_FOR_MIGRATION |
				DIOF_FETCH_EPOCH_EC_AGG_BOUNDARY,
			    ds_cont);
			if (rc != 0)
				D_GOTO(out, rc);
		}
	}

	/* The data, rebuilt from replication, needs to keep the same epoch during rebuild,
	 * otherwise it may mess up the relationship between parity epoch vs data shard epoch,
	 * which might cause data corruption during degraded fetch. Since VOS update does not
	 * support multiple epoch, so it can only do fetch/update recx each time.
	 */
	for (i = 0; i < mrone->mo_iod_num; i++) {
		daos_iod_t	iod;

		for (j = 0; j < mrone->mo_iods[i].iod_nr; j++) {
			iod = mrone->mo_iods[i];
			iod.iod_nr = 1;
			iod.iod_recxs = &mrone->mo_iods[i].iod_recxs[j];
			rc = __migrate_fetch_update_bulk(mrone, oh, &iod, 1,
							 mrone->mo_epoch,
							 mrone->mo_iods_update_ephs[i][j],
							 DIOF_FOR_MIGRATION, ds_cont);
			if (rc < 0) {
				if (rc == -DER_VOS_PARTIAL_UPDATE) {
					/* In some cases, EC aggregation failed to delete the
					 * replicate recx, then during rebuild these replicate
					 * recx might be rebuilt again. Since the data rebuilt
					 * from parity will be rebuilt first. so let's ignore
					 * this replicate recx for now.
					 */
					D_WARN(DF_RB ": " DF_UOID " " DF_RECX "/" DF_X64 " already "
						     "rebuilt\n",
					       DP_RB_MRO(mrone), DP_UOID(mrone->mo_oid),
					       DP_RECX(iod.iod_recxs[0]),
					       mrone->mo_iods_update_ephs[i][j]);
					/* Nothing here shows that what is there is right. */
					migrate_incomplete(mrone->mo_tls, DS_RB_INC_PARTIAL);
					rc = 0;
				} else {
					D_GOTO(out, rc);
				}
			}
		}
	}
out:
	return rc;
}

/**
 * Punch dkeys/akeys before migrate.
 */
static int
migrate_punch(struct migrate_pool_tls *tls, struct migrate_one *mrone,
	      struct ds_cont_child *cont)
{
	uint64_t ts = daos_gettime_coarse();
	int      rc = 0;
	int      i;

	/* Punch dkey */
	if (mrone->mo_dkey_punch_eph != 0 && mrone->mo_dkey_punch_eph <= tls->mpt_max_eph) {
		D_DEBUG(DB_REBUILD, DF_RB ": " DF_UOID " punch dkey " DF_KEY "/" DF_U64 "\n",
			DP_RB_MPT(tls), DP_UOID(mrone->mo_oid), DP_KEY(&mrone->mo_dkey),
			mrone->mo_dkey_punch_eph);
		mrone->mo_punch_done = 1;
		rc = vos_obj_punch(cont->sc_hdl, mrone->mo_oid,
				   mrone->mo_dkey_punch_eph,
				   tls->mpt_version, VOS_OF_REPLAY_PC,
				   &mrone->mo_dkey, 0, NULL, NULL);
		if (rc) {
			DL_ERROR(rc, DF_RB ": " DF_UOID " punch dkey failed", DP_RB_MPT(tls),
				 DP_UOID(mrone->mo_oid));
			return rc;
		}
	}

	for (i = 0; i < mrone->mo_iod_num; i++) {
		daos_epoch_t eph;

		eph = mrone->mo_akey_punch_ephs[i];
		D_ASSERT(eph != DAOS_EPOCH_MAX);
		if (eph == 0 || eph > tls->mpt_max_eph) {
			D_DEBUG(DB_REBUILD,
				DF_RB ": " DF_UOID " skip mrone %p punch dkey " DF_KEY
				      " akey " DF_KEY " eph " DF_X64 " current " DF_X64 "\n",
				DP_RB_MPT(tls), DP_UOID(mrone->mo_oid), mrone,
				DP_KEY(&mrone->mo_dkey), DP_KEY(&mrone->mo_iods[i].iod_name), eph,
				mrone->mo_epoch);
			continue;
		}

		D_DEBUG(DB_REBUILD,
			DF_RB ": " DF_UOID " mrone %p punch dkey " DF_KEY "akey " DF_KEY
			      " eph " DF_U64 "\n",
			DP_RB_MPT(tls), DP_UOID(mrone->mo_oid), mrone, DP_KEY(&mrone->mo_dkey),
			DP_KEY(&mrone->mo_iods[i].iod_name), eph);

		mrone->mo_punch_done = 1;
		rc = vos_obj_punch(cont->sc_hdl, mrone->mo_oid,
				   eph, tls->mpt_version,
				   VOS_OF_REPLAY_PC, &mrone->mo_dkey,
				   1, &mrone->mo_iods[i].iod_name,
				   NULL);
		if (rc) {
			D_ERROR(DF_UOID" punch akey failed: "DF_RC"\n",
				DP_UOID(mrone->mo_oid), DP_RC(rc));
			return rc;
		}
	}

	/* punch records */
	if (mrone->mo_punch_iod_num > 0 && mrone->mo_rec_punch_eph <= tls->mpt_max_eph) {
		if (daos_oclass_is_ec(&mrone->mo_oca) &&
		    !is_ec_parity_shard_by_layout_ver(mrone->mo_oid.id_layout_ver,
						      mrone->mo_dkey_hash, &mrone->mo_oca,
						      mrone->mo_oid.id_shard))
			mrone_recx_daos2_vos(mrone, mrone->mo_punch_iods, mrone->mo_punch_iod_num);

again:
		mrone->mo_punch_done = 1;
		rc = vos_obj_update(cont->sc_hdl, mrone->mo_oid, mrone->mo_rec_punch_eph,
				    mrone->mo_version, VOS_OF_REBUILD, &mrone->mo_dkey,
				    mrone->mo_punch_iod_num, mrone->mo_punch_iods, NULL, NULL);

		OBJ_CHECK_EAGAIN(rc, ts, "vos_obj_update", mrone->mo_oid, again);

		D_DEBUG(DB_REBUILD,
			DF_RB ": " DF_UOID " mrone %p punch %d eph " DF_U64 "records: " DF_RC "\n",
			DP_RB_MPT(tls), DP_UOID(mrone->mo_oid), mrone, mrone->mo_punch_iod_num,
			mrone->mo_rec_punch_eph, DP_RC(rc));
	}

	return rc;
}

static int
migrate_get_cont_child(struct migrate_pool_tls *tls, uuid_t cont_uuid,
		       struct ds_cont_child **cont_p)
{
	struct ds_cont_child	*cont_child = NULL;
	int			rc;

	*cont_p = NULL;
	if (tls->mpt_pool->spc_pool->sp_stopping) {
		D_DEBUG(DB_REBUILD, DF_RB ": pool is being destroyed.\n", DP_RB_MPT(tls));
		/* Stopped, which is not the same as destroyed: nothing was migrated. */
		migrate_incomplete(tls, DS_RB_INC_STOPPING);
		return 0;
	}

	rc = ds_cont_child_lookup(tls->mpt_pool_uuid, cont_uuid, &cont_child);
	if (rc != 0) {
		if (rc == -DER_CONT_NONEXIST || rc == -DER_CONT_DESTROYING)
			D_DEBUG(DB_REBUILD,
				DF_RB ": container " DF_UUID "already destroyed or destroying\n",
				DP_RB_MPT(tls), DP_UUID(cont_uuid));
		D_ASSERT(cont_child == NULL);
		return rc;
	}

	*cont_p = cont_child;
	return rc;
}

static int
migrate_dkey(struct migrate_pool_tls *tls, struct migrate_one *mrone,
	     daos_size_t data_size)
{
	struct ds_cont_child    *cont = NULL;
	daos_handle_t		 oh  = DAOS_HDL_INVAL;
	bool                     ec_touched = false;
	bool                     entered    = false;
	uint32_t                 cookie     = 0;
	int			 rc;

	D_ASSERT(dss_get_module_info()->dmi_xs_id != 0);
	rc = migrate_get_cont_child(tls, mrone->mo_cont_uuid, &cont);
	if (rc || cont == NULL)
		D_GOTO(out, rc);

	D_ASSERTF(mrone->mo_obj_arg->ioa_obj_ref > 0,
		  DF_RB ": oid " DF_UOID ", bad ioa_obj_ref %d\n", DP_RB_MPT(tls),
		  DP_UOID(mrone->mo_oid), mrone->mo_obj_arg->ioa_obj_ref);
	D_ASSERT(daos_handle_is_valid(mrone->mo_obj_arg->ioa_oh));
	oh            = mrone->mo_obj_arg->ioa_oh;
	mrone->mo_oca = mrone->mo_obj_arg->ioa_oca;

	if (DAOS_FAIL_CHECK(DAOS_REBUILD_TGT_NOSPACE))
		D_GOTO(out, rc = -DER_NOSPACE);

	if (DAOS_FAIL_CHECK(DAOS_REBUILD_NO_REBUILD)) {
		D_DEBUG(DB_REBUILD, DF_RB ": fault injected, disable rebuild\n", DP_RB_MPT(tls));
		D_GOTO(out, rc);
	}

	rc = migrate_wr_epoch_check(tls, mrone);
	if (rc != 0)
		D_GOTO(out, rc);

	/* Not on a target which was prepared for a reintegration since, see the function. */
	rc = ds_pool_child_rebuild_enter(cont->sc_pool, tls->mpt_version, 0, 0, &cookie);
	if (rc != 0)
		D_GOTO(out, rc);
	entered = true;

	/* From here on the EC object can be modified, with or without error. These writes have
	 * no DTX and are not from a client, so nothing else tells EC aggregation to scan.
	 */
	ec_touched = daos_oclass_is_ec(&mrone->mo_oca);

	/* punch the object */
	if (mrone->mo_obj_punch_eph) {
		mrone->mo_punch_done = 1;
		rc = vos_obj_punch(cont->sc_hdl, mrone->mo_oid,
				   mrone->mo_obj_punch_eph,
				   tls->mpt_version, VOS_OF_REPLAY_PC,
				   NULL, 0, NULL, NULL);
		if (rc) {
			DL_ERROR(rc, DF_RB ": " DF_UOID " punch obj failed", DP_RB_MPT(tls),
				 DP_UOID(mrone->mo_oid));
			D_GOTO(out, rc);
		}
	}

	rc = migrate_punch(tls, mrone, cont);
	if (rc)
		D_GOTO(out, rc);

	if (data_size == 0) {
		D_DEBUG(DB_REBUILD, DF_RB ": empty mrone %p\n", DP_RB_MPT(tls), mrone);
		D_GOTO(out, rc);
	}

	if (DAOS_FAIL_CHECK(DAOS_REBUILD_UPDATE_FAIL))
		D_GOTO(out, rc = -DER_INVAL);

	if (mrone->mo_iods[0].iod_type == DAOS_IOD_SINGLE)
		rc = migrate_fetch_update_single(mrone, oh, cont);
	else if (daos_oclass_is_ec(&mrone->mo_oca) &&
		 is_ec_parity_shard_by_layout_ver(mrone->mo_oid.id_layout_ver,
						  mrone->mo_dkey_hash, &mrone->mo_oca,
						  mrone->mo_oid.id_shard))
		rc = migrate_fetch_update_parity(mrone, oh, cont);
	else if (data_size < MAX_BUF_SIZE || data_size == (daos_size_t)(-1))
		rc = migrate_fetch_update_inline(mrone, oh, cont);
	else
		rc = migrate_fetch_update_bulk(mrone, oh, cont);

	tls->mpt_rec_count += mrone->mo_rec_num;
	tls->mpt_size += mrone->mo_size;

out:
	if (cont != NULL) {
		if (entered)
			ds_pool_child_rebuild_exit(cont->sc_pool, cookie);
		if (ec_touched)
			ds_cont_ec_nontx_timestamp_update(cont);
		ds_cont_child_put(cont);
	}
	return rc;
}

static void
migrate_one_destroy(struct migrate_one *mrone)
{
	int i;

	D_ASSERT(d_list_empty(&mrone->mo_list));
	daos_iov_free(&mrone->mo_dkey);
	daos_iov_free(&mrone->mo_csum_iov);

	if (mrone->mo_iods_update_ephs) {
		for (i = 0; i < mrone->mo_iod_alloc_num; i++) {
			if (mrone->mo_iods_update_ephs[i])
				D_FREE(mrone->mo_iods_update_ephs[i]);
		}
		D_FREE(mrone->mo_iods_update_ephs);
	}

	if (mrone->mo_iods_update_ephs_from_parity) {
		for (i = 0; i < mrone->mo_iod_alloc_num; i++) {
			if (mrone->mo_iods_update_ephs_from_parity[i])
				D_FREE(mrone->mo_iods_update_ephs_from_parity[i]);
		}
		D_FREE(mrone->mo_iods_update_ephs_from_parity);
	}

	if (mrone->mo_iods)
		daos_iods_free(mrone->mo_iods, mrone->mo_iod_alloc_num, true);

	if (mrone->mo_iods_from_parity)
		daos_iods_free(mrone->mo_iods_from_parity, mrone->mo_iod_alloc_num, true);

	if (mrone->mo_punch_iods)
		daos_iods_free(mrone->mo_punch_iods, mrone->mo_iod_alloc_num, true);

	if (mrone->mo_akey_punch_ephs)
		D_FREE(mrone->mo_akey_punch_ephs);

	if (mrone->mo_sgls) {
		for (i = 0; i < mrone->mo_iod_alloc_num; i++)
			d_sgl_fini(&mrone->mo_sgls[i], true);
		D_FREE(mrone->mo_sgls);
	}

	if (mrone->mo_iods_csums)
		D_FREE(mrone->mo_iods_csums);
	if (mrone->mo_obj_arg)
		migrate_obj_put(mrone->mo_obj_arg);
	if (mrone->mo_tls)
		migrate_pool_tls_put(mrone->mo_tls);

	D_FREE(mrone);
}

static bool
migr_res_has_starveling(struct migr_resource *res, uint64_t now)
{
	static unsigned int     starving_threshold = 30; /* 30 seconds */
	struct migr_res_waiter *waiter;

	if (res->res_waiters == 0)
		return false;

	D_ASSERT(!d_list_empty(&res->res_waitq));
	waiter = d_list_entry(res->res_waitq.next, struct migr_res_waiter, rw_link);

	if (now - waiter->rw_wait_since < starving_threshold)
		return false;

	/* If someone has already waited for more than 30 seconds, we should prioritize it and
	 * queue the current ULT. Log this waiter every 10 minutes so we can find out if it's
	 * blocked permentally.
	 */
	if (now - res->res_log_since > 600) {
		D_DEBUG(DB_REBUILD,
			DF_RB
			" starving: res=%s, since=%lu, ask:limit=%lu:%lu, holders:waiters=%d:%d\n",
			DP_RB_MPT(waiter->rw_tls), res->res_rmg->rmg_name, waiter->rw_wait_since,
			waiter->rw_units, res->res_limit, res->res_holders, res->res_waiters);
		res->res_log_since = now;
	}
	return true;
}

static void
migr_res_wakeup(struct migr_resource *res, uint64_t units, uuid_t pool_id)
{
	struct migr_res_waiter *waiter, *tmp;

	d_list_for_each_entry_safe(waiter, tmp, &res->res_waitq, rw_link) {
		if (waiter->rw_units > units)
			break;

		if (units == -1ULL) {
			D_ASSERT(!uuid_is_null(pool_id));
			if (uuid_compare(pool_id, waiter->rw_tls->mpt_pool_uuid) != 0)
				continue;
			/* otherwise caller tries to abort rebuild for specified pool */
		} else {
			D_ASSERT(uuid_is_null(pool_id));
			units -= waiter->rw_units;
		}

		/* NB: for -1ULL case we should just wakeup who have the same uuid of the pool,
		 * however, ABT_cond can't support removing waiter from the queue, so we just
		 * wakeup everyone.
		 */
		res->res_waiters--;
		d_list_del_init(&waiter->rw_link);
		ABT_eventual_set(waiter->rw_eventual, NULL, 0);
	}
}

static bool
migr_res_is_hulk(uint64_t size)
{
	return size >= migr_res_managers[MIGR_DATA].rmg_res_buckets[0].res_limit;
}

static struct migr_resource *
migr_type2res(int res_type)
{
	struct migr_res_manager *rmg;
	int                      bkt;

	rmg = &migr_res_managers[res_type];
	if (rmg->rmg_bkt_type == MIGR_BUCKET_MAP) {
		struct dss_module_info *dmi = dss_get_module_info();

		bkt = dmi->dmi_tgt_id / rmg->rmg_bkt_size;
		D_ASSERT(bkt < rmg->rmg_bkt_nr);
	} else {
		/* MIGR_BUCKET_ROTATE */
		bkt = atomic_fetch_add(&rmg->rmg_bkt_selector, 1);
		bkt %= rmg->rmg_bkt_nr;
	}
	return &rmg->rmg_res_buckets[bkt];
}

static struct migr_resource *
migr_hdl2res(struct migr_res_handle *rsh)
{
	struct migr_res_manager *rmg;

	rmg = &migr_res_managers[rsh->rh_type];
	D_ASSERT(rsh->rh_bkt < rmg->rmg_bkt_nr);

	return &rmg->rmg_res_buckets[rsh->rh_bkt];
}

static int
migrate_res_hold(struct migrate_pool_tls *tls, int res_type, long units,
		 struct migr_res_handle *rsh)
{
	struct migr_resource  *res;
	struct migr_res_waiter waiter;
	uint64_t               now;
	bool                   waited = false;
	int                    rc     = 0;

	waiter.rw_tls        = tls;
	waiter.rw_units      = units;
	waiter.rw_wait_since = 0;
	waiter.rw_eventual   = ABT_EVENTUAL_NULL;

	res = migr_type2res(res_type);

	ABT_mutex_lock(res->res_mutex);
	while (1) {
		if (tls->mpt_fini) {
			rc = migrate_pool_tls_get_status(tls);
			D_GOTO(out, rc);
		}

		now = daos_gettime_coarse();
		if ((waited || !migr_res_has_starveling(res, now)) &&
		    (res->res_used + units <= res->res_limit)) {
			res->res_used += units;
			break;
		}

		if (waiter.rw_eventual == ABT_EVENTUAL_NULL)
			rc = ABT_eventual_create(sizeof(*waiter.rw_rc), &waiter.rw_eventual);
		else
			rc = ABT_eventual_reset(waiter.rw_eventual);

		if (rc != ABT_SUCCESS)
			D_GOTO(out, rc = dss_abterr2der(rc));

		res->res_waiters++;
		if (!waited) {
			waiter.rw_wait_since = now;
			waited               = true;
		}
		d_list_add_tail(&waiter.rw_link, &res->res_waitq);
		ABT_mutex_unlock(res->res_mutex);
		/* NB: we've released mutex at here, it's safe because Argobots can guarantee the
		 * wakeup event can be properly detected even if it happened before the wait call.
		 */
		ABT_eventual_wait(waiter.rw_eventual, (void **)&waiter.rw_rc);

		ABT_mutex_lock(res->res_mutex);
		D_ASSERT(d_list_empty(&waiter.rw_link));
	}
	res->res_holders++;

	/* per-pool counters for rebuild status tracking */
	if (res_type == MIGR_OBJ)
		tls->mpt_tgt_obj_ult_cnt++;
	else if (res_type == MIGR_KEY)
		tls->mpt_tgt_dkey_ult_cnt++;
	else if (res_type == MIGR_DATA || res_type == MIGR_HULK)
		tls->mpt_inflight_size += units;

	D_DEBUG(DB_REBUILD,
		DF_RB " "
		      "res=%s units:total:limit=%lu:%lu:%lu waiters:holders=%d:%d, waited=%s, "
		      " obj_ults=%u, key_ults=%u, inf_data=" DF_U64 ")\n",
		DP_RB_MPT(tls), res->res_rmg->rmg_name, units, res->res_used, res->res_limit,
		res->res_waiters, res->res_holders, !!waiter.rw_wait_since ? "yes" : "no",
		tls->mpt_tgt_obj_ult_cnt, tls->mpt_tgt_dkey_ult_cnt, tls->mpt_inflight_size);

	rsh->rh_bkt   = res->res_bkt;
	rsh->rh_type  = res_type;
	rsh->rh_units = units;
out:
	ABT_mutex_unlock(res->res_mutex);
	if (waiter.rw_eventual != ABT_EVENTUAL_NULL)
		ABT_eventual_free(&waiter.rw_eventual);
	return rc;
}

static void
migrate_res_release(struct migrate_pool_tls *tls, struct migr_res_handle *rsh)
{
	struct migr_resource *res;
	int                   res_type = rsh->rh_type;

	res = migr_hdl2res(rsh);
	ABT_mutex_lock(res->res_mutex);

	if (res_type == MIGR_OBJ) {
		D_ASSERT(tls->mpt_tgt_obj_ult_cnt > 0);
		tls->mpt_tgt_obj_ult_cnt--;
	} else if (res_type == MIGR_KEY) {
		D_ASSERT(tls->mpt_tgt_dkey_ult_cnt > 0);
		tls->mpt_tgt_dkey_ult_cnt--;
	} else if (res_type == MIGR_DATA || res_type == MIGR_HULK) {
		D_ASSERT(tls->mpt_inflight_size >= rsh->rh_units);
		tls->mpt_inflight_size -= rsh->rh_units;
	}

	D_ASSERT(res->res_used >= rsh->rh_units);
	res->res_used -= rsh->rh_units;
	D_ASSERT(res->res_holders > 0);
	res->res_holders--;

	D_ASSERT(res->res_waiters > 0 || d_list_empty(&res->res_waitq));
	if (res->res_waiters > 0)
		migr_res_wakeup(res, res->res_limit - res->res_used, migr_uuid_null);
	ABT_mutex_unlock(res->res_mutex);
}

static void
migrate_one_ult(void *arg)
{
	struct migrate_one      *mrone = arg;
	struct iter_obj_arg     *ioa   = mrone->mo_obj_arg;
	struct migrate_pool_tls	*tls;
	daos_size_t              data_size;
	uint64_t                 data_units;
	int			rc = 0;

	while (daos_fail_check(DAOS_REBUILD_TGT_REBUILD_HANG))
		dss_sleep(0);

	tls = mrone->mo_tls;
	if (unlikely(migrate_fail_dkey(&mrone->mo_dkey) &&
		     DAOS_FAIL_CHECK(DAOS_REBUILD_DKEY_HANG))) {
		D_INFO(DF_RB ": hold dkey " DF_KEY " of " DF_UOID "\n", DP_RB_MRO(mrone),
		       DP_KEY(&mrone->mo_dkey), DP_UOID(mrone->mo_oid));
		while (!tls->mpt_fini && DAOS_FAIL_CHECK(DAOS_REBUILD_DKEY_HANG))
			dss_sleep(100);
	}

	if (tls->mpt_fini) {
		D_WARN(DF_RB " someone aborted the rebuild", DP_RB_MRO(mrone));
		goto out;
	}

	data_size = daos_iods_len(mrone->mo_iods, mrone->mo_iod_num);
	data_size += daos_iods_len(mrone->mo_iods_from_parity, mrone->mo_iods_num_from_parity);

	D_DEBUG(DB_TRACE, DF_RB ": mrone %p data size is " DF_U64 " %d/%d\n", DP_RB_MPT(tls), mrone,
		data_size, mrone->mo_iod_num, mrone->mo_iods_num_from_parity);

	D_ASSERT(data_size != (daos_size_t)-1);

	data_units = data_size * ioa->ioa_fanout;
	if (migr_res_is_hulk(data_units))
		rc = migrate_res_hold(tls, MIGR_HULK, 1, &mrone->mo_data_rsh);
	else
		rc = migrate_res_hold(tls, MIGR_DATA, data_units, &mrone->mo_data_rsh);
	if (rc)
		D_GOTO(out, rc);

	if (unlikely(migrate_fail_dkey(&mrone->mo_dkey) &&
		     DAOS_FAIL_CHECK(DAOS_REBUILD_DKEY_FAIL))) {
		dss_sleep(3000);
		rc = -DER_STALE;
		DL_INFO(rc, DF_RB ": fail dkey " DF_KEY " of " DF_UOID, DP_RB_MRO(mrone),
			DP_KEY(&mrone->mo_dkey), DP_UOID(mrone->mo_oid));
	} else {
		rc = migrate_dkey(tls, mrone, data_size);
	}

	migrate_res_release(tls, &mrone->mo_data_rsh);

	D_DEBUG(DB_REBUILD,
		DF_RB ": " DF_UOID " layout %u migrate dkey " DF_KEY " inflight_size " DF_U64
		      ": " DF_RC "\n",
		DP_RB_MPT(tls), DP_UOID(mrone->mo_oid), mrone->mo_oid.id_layout_ver,
		DP_KEY(&mrone->mo_dkey), tls->mpt_inflight_size, DP_RC(rc));

	/* Ignore nonexistent error because puller could race
	 * with user's container destroy:
	 * - puller got the container+oid from a remote scanner
	 * - user destroyed the container
	 * - puller try to open container or pulling data
	 *   (nonexistent)
	 * This is just a workaround...
	 */
	/*
	 * What is ignored here is not migrated. A container which is being destroyed on this
	 * target is known to be; one which is not there may have been destroyed, or not.
	 */
	if (rc == -DER_DATA_LOSS)
		migrate_incomplete(tls, DS_RB_INC_DATA_LOSS);
	else if (rc == -DER_CONT_NONEXIST)
		migrate_incomplete(tls, DS_RB_INC_CONT);
	if (rc != 0 && rc != -DER_CONT_NONEXIST && rc != -DER_CONT_DESTROYING &&
	    rc != -DER_DATA_LOSS && tls->mpt_status == 0) {
		DL_ERROR(rc, DF_RB ": " DF_UOID " rebuild failed, set mpt_fini for tgt %d.",
			 DP_RB_MPT(tls), DP_UOID(mrone->mo_oid), dss_get_module_info()->dmi_tgt_id);
		tls->mpt_status = rc;
		D_ASSERT(dss_get_module_info()->dmi_xs_id != 0);
		tls->mpt_fini = 1;
	}
out:
	migrate_res_release(tls, &mrone->mo_key_rsh);
	migrate_one_destroy(mrone);
}

/* If src_iod is NULL, it will try to merge the recxs inside dst_iod */
static int
migrate_merge_iod_recx(daos_iod_t *dst_iod, uint64_t boundary, daos_epoch_t **p_dst_ephs,
		       daos_recx_t *new_recxs, daos_epoch_t *new_ephs, int new_recxs_nr)
{
	struct obj_auxi_list_recx	*recx;
	struct obj_auxi_list_recx	*tmp;
	daos_epoch_t	*dst_ephs;
	daos_recx_t	*recxs;
	d_list_t	merge_list;
	int		nr_recxs = 0;
	int		i;
	int		rc = 0;

	dst_ephs = p_dst_ephs ? *p_dst_ephs : NULL;
	D_INIT_LIST_HEAD(&merge_list);
	for (i = 0; i < new_recxs_nr; i++) {
		D_DEBUG(DB_REBUILD, "src merge "DF_U64"/"DF_U64" eph "DF_X64"\n",
			new_recxs[i].rx_idx, new_recxs[i].rx_nr, new_ephs ? new_ephs[i] : 0);
		rc = merge_recx(&merge_list, new_recxs[i].rx_idx,
				new_recxs[i].rx_nr, new_ephs ? new_ephs[i] : 0, boundary);
		if (rc)
			D_GOTO(out, rc);
	}

	D_ASSERT(dst_iod != NULL);
	recxs = dst_iod->iod_recxs;
	for (i = 0; i < dst_iod->iod_nr; i++) {
		D_DEBUG(DB_REBUILD, "dst merge "DF_U64"/"DF_U64" %p eph "DF_X64"\n",
			recxs[i].rx_idx, recxs[i].rx_nr, dst_ephs, dst_ephs ? dst_ephs[i] : 0);
		rc = merge_recx(&merge_list, recxs[i].rx_idx, recxs[i].rx_nr,
				dst_ephs ? dst_ephs[i] : 0, boundary);
		if (rc)
			D_GOTO(out, rc);
	}

	d_list_for_each_entry(recx, &merge_list, recx_list)
		nr_recxs++;

	if (nr_recxs > dst_iod->iod_nr) {
		D_ALLOC_ARRAY(recxs, nr_recxs);
		if (recxs == NULL)
			D_GOTO(out, rc = -DER_NOMEM);

		if (p_dst_ephs != NULL) {
			D_ALLOC_ARRAY(dst_ephs, nr_recxs);
			if (dst_ephs == NULL) {
				D_FREE(recxs);
				D_GOTO(out, rc = -DER_NOMEM);
			}
		}
	} else {
		recxs = dst_iod->iod_recxs;
	}

	i = 0;
	d_list_for_each_entry(recx, &merge_list, recx_list) {
		recxs[i] = recx->recx;
		if (dst_ephs)
			dst_ephs[i] = recx->recx_eph;
		i++;
		D_DEBUG(DB_REBUILD, "%d merge recx "DF_U64"/"DF_U64" %p "DF_X64"\n",
			i - 1, recx->recx.rx_idx, recx->recx.rx_nr, dst_ephs,
			recx->recx_eph);
	}

	if (dst_iod->iod_recxs != recxs)
		D_FREE(dst_iod->iod_recxs);

	if (p_dst_ephs && dst_ephs != *p_dst_ephs) {
		D_FREE(*p_dst_ephs);
		*p_dst_ephs = dst_ephs;
	}

	dst_iod->iod_recxs = recxs;
	dst_iod->iod_nr = i;
out:
	d_list_for_each_entry_safe(recx, tmp, &merge_list, recx_list) {
		d_list_del(&recx->recx_list);
		D_FREE(recx);
	}
	return rc;
}

/* Merge new_iod/new_recx/new_ephs into iods which assume @iods has enough space. */
static int
migrate_insert_recxs_sgl(daos_iod_t *iods, daos_epoch_t **iods_ephs, uint32_t *iods_num,
			 daos_iod_t *new_iod, daos_recx_t *new_recxs,
			 daos_epoch_t *new_ephs, int new_recxs_nr, d_sg_list_t *sgls,
			 d_sg_list_t *new_sgl, uint64_t boundary)
{
	int	   rc = 0;
	int	   i;

	for (i = 0; i < *iods_num; i++) {
		if (daos_iov_cmp(&iods[i].iod_name, &new_iod->iod_name))
			break;
	}

	/* This IOD already exists, let's check if iod_size and type matched */
	if (iods[i].iod_type != DAOS_IOD_NONE &&
	    (iods[i].iod_size != new_iod->iod_size ||
	     iods[i].iod_type != new_iod->iod_type ||
	     iods[i].iod_type == DAOS_IOD_SINGLE)) {
		D_ERROR(DF_KEY" dst_iod size "DF_U64" != "DF_U64
			" dst_iod type %d != %d\n",
			DP_KEY(&new_iod->iod_name), iods[i].iod_size,
			new_iod->iod_size, iods[i].iod_type,
			new_iod->iod_type);
		D_GOTO(out, rc = -DER_INVAL);
	}

	/* Insert new IOD */
	if (iods[i].iod_type == DAOS_IOD_NONE) {
		D_ASSERT(i == *iods_num);
		rc = daos_iov_copy(&iods[i].iod_name, &new_iod->iod_name);
		if (rc)
			D_GOTO(out, rc);
		iods[i].iod_type = new_iod->iod_type;
		iods[i].iod_size = new_iod->iod_size;

		if (new_sgl) {
			rc = daos_sgl_alloc_copy_data(&sgls[i], new_sgl);
			if (rc)
				D_GOTO(out, rc);
		}
		(*iods_num)++;
	}

	if (new_iod->iod_type == DAOS_IOD_SINGLE) {
		iods[i].iod_recxs = NULL;
		if (iods_ephs != NULL) {
			D_ALLOC_ARRAY(iods_ephs[i], 1);
			if (iods_ephs[i] == NULL)
				D_GOTO(out, rc = -DER_NOMEM);
			iods_ephs[i][0] = new_ephs[0];
			iods[i].iod_nr = new_recxs_nr;
		}
	} else {
		rc = migrate_merge_iod_recx(&iods[i], boundary, iods_ephs ? &iods_ephs[i] : NULL,
					    new_recxs, new_ephs, new_recxs_nr);
	}

out:
	D_DEBUG(DB_REBUILD, "Merge akey "DF_KEY" at %d: %d\n",
		DP_KEY(&new_iod->iod_name), i, rc);

	return rc;
}

static int
rw_iod_pack(struct migrate_one *mrone, struct dc_object *obj, daos_iod_t *iod,
	    daos_epoch_t *ephs, d_sg_list_t *sgl)
{
	uint64_t total_size = 0;
	int	 rec_cnt = 0;
	int	 i;
	int	 rc = 0;

	D_ASSERT(iod->iod_size > 0);

	if (sgl && mrone->mo_sgls == NULL) {
		D_ASSERT(mrone->mo_iod_alloc_num > 0);
		D_ALLOC_ARRAY(mrone->mo_sgls, mrone->mo_iod_alloc_num);
		if (mrone->mo_sgls == NULL)
			return -DER_NOMEM;
	}

	if (iod->iod_type == DAOS_IOD_SINGLE) {
		rec_cnt = 1;
		total_size = iod->iod_size;
		D_DEBUG(DB_REBUILD, DF_RB ": single recx " DF_U64 "\n", DP_RB_MRO(mrone),
			total_size);
		rc = migrate_insert_recxs_sgl(mrone->mo_iods, mrone->mo_iods_update_ephs,
					      &mrone->mo_iod_num, iod, &iod->iod_recxs[0],
					      &ephs[0], 1, mrone->mo_sgls, sgl, 0);
		if (rc != 0)
			D_GOTO(out, rc);
	} else {
		uint64_t	boundary = 0;
		int		parity_nr = 0;
		int		nr = 0;
		int		start = 0;

		if (obj_is_ec(obj))
			boundary = obj_ec_stripe_rec_nr(&obj->cob_oca);

		/* For EC object, let's separate the parity rebuild and replicate rebuild to
		 * make sure both extents are being rebuilt individually.
		 */
		for (i = 0; i < iod->iod_nr; i++) {
			rec_cnt += iod->iod_recxs[i].rx_nr;
			total_size += iod->iod_recxs[i].rx_nr * iod->iod_size;
			if (iod->iod_recxs[i].rx_idx & PARITY_INDICATOR) {
				if (nr > 0) {
					/* Once there are parity extents, let's add previous
					 * accumulated replicate extents.
					 **/
					rc = migrate_insert_recxs_sgl(mrone->mo_iods,
								      mrone->mo_iods_update_ephs,
								      &mrone->mo_iod_num, iod,
								      &iod->iod_recxs[start],
								      &ephs[start], nr,
								      mrone->mo_sgls, sgl,
								      boundary);
					if (rc)
						D_GOTO(out, rc);
					start = i;
					nr = 0;
				}
				parity_nr++;
				D_DEBUG(DB_REBUILD,
					DF_RB ": parity recx " DF_X64 "/" DF_X64 " %d/%d\n",
					DP_RB_MRO(mrone), iod->iod_recxs[i].rx_idx,
					iod->iod_recxs[i].rx_nr, parity_nr, nr);
				iod->iod_recxs[i].rx_idx = iod->iod_recxs[i].rx_idx &
							    ~PARITY_INDICATOR;
			} else {
				if (parity_nr > 0) {
					/* Once there are replicate extents, let's add previous
					 * accumulated parity extents
					 **/
					rc = migrate_insert_recxs_sgl(
							mrone->mo_iods_from_parity,
							mrone->mo_iods_update_ephs_from_parity,
							&mrone->mo_iods_num_from_parity,
							iod, &iod->iod_recxs[start],
							&ephs[start], parity_nr,
							mrone->mo_sgls, sgl, boundary);
					if (rc)
						D_GOTO(out, rc);
					start = i;
					parity_nr = 0;
				}
				nr++;
				D_DEBUG(DB_REBUILD,
					DF_RB ": replicate recx " DF_X64 "/" DF_X64 " %d/%d\n",
					DP_RB_MRO(mrone), iod->iod_recxs[i].rx_idx,
					iod->iod_recxs[i].rx_nr, parity_nr, nr);
			}
		}

		if (parity_nr > 0) {
			rc = migrate_insert_recxs_sgl(mrone->mo_iods_from_parity,
						      mrone->mo_iods_update_ephs_from_parity,
						      &mrone->mo_iods_num_from_parity, iod,
						      &iod->iod_recxs[start],
						      &ephs[start], parity_nr,
						      mrone->mo_sgls, sgl, boundary);
			if (rc)
				D_GOTO(out, rc);
		}

		if (nr > 0) {
			rc = migrate_insert_recxs_sgl(mrone->mo_iods, mrone->mo_iods_update_ephs,
						      &mrone->mo_iod_num, iod,
						      &iod->iod_recxs[start], &ephs[start], nr,
						      mrone->mo_sgls, sgl, boundary);
			if (rc)
				D_GOTO(out, rc);
		}
	}

	mrone->mo_rec_num += rec_cnt;
	mrone->mo_size += total_size;
out:
	D_DEBUG(DB_REBUILD,
		DF_RB ": idx %d akey " DF_KEY " nr %d size " DF_U64 " type %d rec %d total " DF_U64
		      "\n",
		DP_RB_MRO(mrone), mrone->mo_iod_num - 1, DP_KEY(&iod->iod_name), iod->iod_nr,
		iod->iod_size, iod->iod_type, rec_cnt, total_size);

	return rc;
}

static int
punch_iod_pack(struct migrate_one *mrone, struct dc_object *obj, daos_iod_t *iod, daos_epoch_t eph)
{
	uint64_t	boundary = 0;
	int		idx = mrone->mo_punch_iod_num;
	int		rc;

	D_ASSERT(iod->iod_size == 0);

	if (mrone->mo_punch_iods == NULL) {
		D_ALLOC_ARRAY(mrone->mo_punch_iods, mrone->mo_iod_alloc_num);
		if (mrone->mo_punch_iods == NULL)
			return -DER_NOMEM;
	}

	if (obj_is_ec(obj))
		boundary = obj_ec_stripe_rec_nr(&obj->cob_oca);

	rc = migrate_insert_recxs_sgl(mrone->mo_punch_iods, NULL, &mrone->mo_punch_iod_num,
				      iod, iod->iod_recxs, NULL, iod->iod_nr, NULL, NULL, boundary);
	if (rc != 0)
		D_GOTO(out, rc);

	D_DEBUG(DB_TRACE,
		"idx %d akey "DF_KEY" nr %d size "DF_U64" type %d\n",
		idx, DP_KEY(&iod->iod_name), mrone->mo_punch_iods->iod_nr, iod->iod_size,
		iod->iod_type);

	if (mrone->mo_rec_punch_eph < eph)
		mrone->mo_rec_punch_eph = eph;
out:
	return rc;
}

static int
migrate_one_insert_recx(struct migrate_one *mrone, struct dc_object *obj, daos_iod_t *iod,
			daos_epoch_t *recx_ephs, daos_epoch_t punch_eph, d_sg_list_t *sgl)
{
	int i;

	if (iod->iod_size == 0)
		return punch_iod_pack(mrone, obj, iod, punch_eph);

	/*
	 * Update the minimum and the maximum epoch for this migrate one, from the records as
	 * they were enumerated: rw_iod_pack() may merge them.
	 */
	for (i = 0; i < iod->iod_nr; i++) {
		D_DEBUG(DB_REBUILD, DF_UOID " akey " DF_KEY " rec %d epoch " DF_U64 "\n",
			DP_UOID(mrone->mo_oid), DP_KEY(&iod->iod_name), i, recx_ephs[i]);
		if (recx_ephs[i] != 0) {
			mrone->mo_min_epoch = min(mrone->mo_min_epoch, recx_ephs[i]);
			mrone->mo_max_epoch = max(mrone->mo_max_epoch, recx_ephs[i]);
		}
	}

	return rw_iod_pack(mrone, obj, iod, recx_ephs, sgl);
}

/*
 * Try to merge recx from unpack IO into existing migrate IODs.
 *
 * return 0 means all recxs of the IOD are merged.
 * return 1 means not all recxs of the IOD are merged.
 */
static int
migrate_try_merge_recx(struct migrate_one *mo, struct dc_object *obj,
		       struct dc_obj_enum_unpack_io *io)
{
	bool	all_merged = true;
	int	i;
	int	rc = 0;

	for (i = 0; i <= io->ui_iods_top; i++) {
		int j;

		if (io->ui_iods[i].iod_nr == 0)
			continue;

		for (j = 0; j < mo->mo_iod_num; j++) {
			if (mo->mo_iods[j].iod_type == DAOS_IOD_SINGLE)
				continue;

			if (!daos_iov_cmp(&mo->mo_iods[j].iod_name,
					  &io->ui_iods[i].iod_name))
				continue;

			rc = migrate_one_insert_recx(mo, obj, &io->ui_iods[i],
						     io->ui_recx_ephs[i],
						     io->ui_rec_punch_ephs[i], NULL);
			if (rc)
				D_GOTO(out, rc);

			/* If recxs can be merged to other iods, then
			 * it do not need to be processed anymore
			 */
			io->ui_iods[i].iod_nr = 0;
			break;
		}
		if (j == mo->mo_iod_num)
			all_merged = false;
	}

	if (!all_merged)
		rc = 1;
out:
	return rc;
}

struct enum_unpack_arg {
	struct iter_obj_arg	*arg;
	daos_handle_t		oh;
	struct daos_oclass_attr	oc_attr;
	daos_epoch_range_t	epr;
	d_list_t		merge_list;
	uint32_t		version;
	uint32_t		new_layout_ver;	/* New layout version for upgrade */
};

static int
migrate_one_create(struct enum_unpack_arg *arg, struct dc_obj_enum_unpack_io *io)
{
	struct iter_obj_arg	*iter_arg = arg->arg;
	daos_unit_oid_t		oid = io->ui_oid;
	daos_key_t		*dkey = &io->ui_dkey;
	daos_epoch_t		dkey_punch_eph = io->ui_dkey_punch_eph;
	daos_epoch_t		obj_punch_eph = io->ui_obj_punch_eph;
	daos_iod_t		*iods = io->ui_iods;
	daos_epoch_t		*akey_punch_ephs = io->ui_akey_punch_ephs;
	daos_epoch_t		*rec_punch_ephs = io->ui_rec_punch_ephs;
	int			iod_eph_total = io->ui_iods_top + 1;
	d_sg_list_t		*sgls = io->ui_sgls;
	uint32_t		version = io->ui_version;
	struct dc_object	*obj = NULL;
	struct migrate_pool_tls *tls             = iter_arg->pool_tls;
	struct migrate_one	*mrone = NULL;
	bool			inline_copy = true;
	int			i;
	int			rc = 0;

	if (tls->mpt_fini) {
		D_WARN("someone aborted the rebuild " DF_UUID " ver %d, dkey " DF_KEY "iod_nr %d\n",
		       DP_UUID(iter_arg->pool_uuid), version, DP_KEY(dkey), iod_eph_total);
		D_GOTO(out, rc = 0);
	}
	D_DEBUG(DB_REBUILD, DF_RB ": migrate dkey " DF_KEY " iod nr %d\n", DP_RB_MPT(tls),
		DP_KEY(dkey), iod_eph_total);
	if (iod_eph_total == 0 || tls->mpt_fini) {
		D_DEBUG(DB_REBUILD, DF_RB ": no need eph_total %d version %u fini %d\n",
			DP_RB_MPT(tls), iod_eph_total, version, tls->mpt_fini);
		D_GOTO(out, rc = 0);
	}

	D_ALLOC_PTR(mrone);
	if (mrone == NULL)
		D_GOTO(out, rc = -DER_NOMEM);

	D_INIT_LIST_HEAD(&mrone->mo_list);
	D_ALLOC_ARRAY(mrone->mo_iods, iod_eph_total);
	if (mrone->mo_iods == NULL)
		D_GOTO(free, rc = -DER_NOMEM);

	D_ALLOC_ARRAY(mrone->mo_iods_update_ephs, iod_eph_total);
	if (mrone->mo_iods_update_ephs == NULL)
		D_GOTO(free, rc = -DER_NOMEM);

	if (daos_oclass_is_ec(&arg->oc_attr)) {
		D_ALLOC_ARRAY(mrone->mo_iods_from_parity, iod_eph_total);
		if (mrone->mo_iods_from_parity == NULL)
			D_GOTO(free, rc = -DER_NOMEM);

		D_ALLOC_ARRAY(mrone->mo_iods_update_ephs_from_parity, iod_eph_total);
		if (mrone->mo_iods_update_ephs_from_parity == NULL)
			D_GOTO(free, rc = -DER_NOMEM);
	}

	mrone->mo_epoch = arg->epr.epr_hi;
	mrone->mo_obj_punch_eph = obj_punch_eph;
	mrone->mo_dkey_punch_eph = dkey_punch_eph;
	D_ALLOC_ARRAY(mrone->mo_akey_punch_ephs, iod_eph_total);
	if (mrone->mo_akey_punch_ephs == NULL)
		D_GOTO(free, rc = -DER_NOMEM);

	rc = daos_iov_copy(&mrone->mo_dkey, dkey);
	if (rc != 0)
		D_GOTO(free, rc);

	obj = obj_hdl2ptr(arg->oh);
	mrone->mo_oid = oid;
	if (tls->mpt_opc == RB_OP_UPGRADE)
		mrone->mo_oid.id_layout_ver = tls->mpt_new_layout_ver;
	else
		mrone->mo_oid.id_layout_ver = obj->cob_layout_version;

	mrone->mo_oid.id_shard = iter_arg->shard;
	uuid_copy(mrone->mo_cont_uuid, iter_arg->cont_uuid);
	uuid_copy(mrone->mo_pool_uuid, tls->mpt_pool_uuid);
	mrone->mo_pool_tls_version = tls->mpt_version;
	mrone->mo_iod_alloc_num = iod_eph_total;
	mrone->mo_min_epoch = DAOS_EPOCH_MAX;
	mrone->mo_max_epoch        = 0;
	mrone->mo_version = version;
	mrone->mo_generation = tls->mpt_generation;
	mrone->mo_dkey_hash = io->ui_dkey_hash;
	mrone->mo_layout_version = obj->cob_layout_version;
	mrone->mo_opc              = tls->mpt_opc;
	if (daos_oclass_is_ec(&arg->oc_attr)) {
		uint32_t tgt_off = obj_ec_shard_off(obj, io->ui_dkey_hash, io->ui_oid.id_shard);

		mrone->mo_from_parity = is_ec_parity_shard_by_tgt_off(tgt_off, &arg->oc_attr);
	}
	/* only do the copy below when each with inline recx data */
	for (i = 0; i < iod_eph_total; i++) {
		int j;

		if (sgls[i].sg_nr == 0 || sgls[i].sg_iovs == NULL) {
			inline_copy = false;
			break;
		}

		for (j = 0; j < sgls[i].sg_nr; j++) {
			if (sgls[i].sg_iovs[j].iov_len == 0 ||
			    sgls[i].sg_iovs[j].iov_buf == NULL) {
				inline_copy = false;
				break;
			}
		}

		if (!inline_copy)
			break;
	}

	for (i = 0; i < iod_eph_total; i++) {
		if (akey_punch_ephs[i] != 0) {
			mrone->mo_akey_punch_ephs[i] = akey_punch_ephs[i];
			D_DEBUG(DB_REBUILD, DF_RB ": punched %d akey " DF_KEY " " DF_U64 "\n",
				DP_RB_MPT(tls), i, DP_KEY(&iods[i].iod_name), akey_punch_ephs[i]);
		}

		if (iods[i].iod_nr == 0)
			continue;

		rc = migrate_one_insert_recx(mrone, obj, &io->ui_iods[i], io->ui_recx_ephs[i],
					     rec_punch_ephs[i], inline_copy ? &sgls[i] : NULL);
		if (rc) {
			obj_decref(obj);
			D_GOTO(free, rc);
		}
	}
	obj_decref(obj);

	if (inline_copy) {
		rc = daos_iov_copy(&mrone->mo_csum_iov, &io->ui_csum_iov);
		if (rc != 0)
			D_GOTO(free, rc);
	}

	D_DEBUG(DB_REBUILD,
		DF_RB ": " DF_UOID " %p dkey " DF_KEY " migrate on idx %d iod_num %d "
		      "min eph " DF_U64 " max eph " DF_U64 " ver %u\n",
		DP_RB_MPT(tls), DP_UOID(mrone->mo_oid), mrone, DP_KEY(dkey), iter_arg->tgt_idx,
		mrone->mo_iod_num, mrone->mo_min_epoch, mrone->mo_max_epoch, version);

	d_list_add(&mrone->mo_list, &arg->merge_list);

free:
	if (rc != 0 && mrone != NULL) {
		d_list_del_init(&mrone->mo_list);
		migrate_one_destroy(mrone);
	}
out:
	return rc;
}

static int
migrate_enum_unpack_cb(struct dc_obj_enum_unpack_io *io, void *data)
{
	struct enum_unpack_arg	*arg = data;
	struct migrate_pool_tls *tls   = arg->arg->pool_tls;
	uint32_t		shard = arg->arg->shard;
	struct migrate_one	*mo;
	uint32_t		unpack_tgt_off;
	uint32_t		migrate_tgt_off;
	bool			merged = false;
	bool			create_migrate_one = false;
	int                      rc                 = 0;
	struct dc_object	*obj = NULL;
	uint32_t		parity_shard = -1;
	uint32_t		layout_ver;
	int			i;

	/*
	 * The punch of the object which comes with a dkey is the next one after the epoch
	 * the dkey was enumerated at. No client punches at DAOS_EPOCH_MAX: that one was
	 * replayed on the source by a rebuild of an older version, and is not to be replayed
	 * here, nor to make the batch look punched.
	 */
	if (io->ui_obj_punch_eph == DAOS_EPOCH_MAX) {
		D_DEBUG(DB_REBUILD,
			DF_RB ": " DF_UOID " dkey " DF_KEY ": the object punch at DAOS_EPOCH_MAX "
			      "of the source is ignored\n",
			DP_RB_MPT(tls), DP_UOID(io->ui_oid), DP_KEY(&io->ui_dkey));
		io->ui_obj_punch_eph = 0;
	}

	if (!daos_oclass_is_ec(&arg->oc_attr))
		return migrate_one_create(arg, io);

	if (!daos_oclass_is_valid(daos_obj_id2class(io->ui_oid.id_pub))) {
		D_WARN("Skip invalid "DF_UOID".\n", DP_UOID(io->ui_oid));
		migrate_incomplete(tls, DS_RB_INC_OCLASS);
		return 0;
	}

	/**
	 * If parity shard alive for this dkey, then ignore the data shard enumeration
	 * from data shard.
	 */
	rc = obj_ec_parity_alive(arg->oh, io->ui_dkey_hash, &parity_shard);
	if (rc < 0)
		return rc;

	if (tls->mpt_fini) {
		D_WARN(DF_RB " someone aborted the rebuild", DP_RB_MPT(tls));
		D_GOTO(put, rc = 0);
	}

	obj = obj_hdl2ptr(arg->oh);
	if (tls->mpt_opc == RB_OP_UPGRADE)
		layout_ver = arg->new_layout_ver;
	else
		layout_ver = obj->cob_layout_version;

	migrate_tgt_off = obj_ec_shard_off_by_layout_ver(layout_ver, io->ui_dkey_hash,
							 &arg->oc_attr, shard);
	unpack_tgt_off = obj_ec_shard_off(obj, io->ui_dkey_hash, io->ui_oid.id_shard);
	if (rc == 1 &&
	     (is_ec_data_shard_by_tgt_off(unpack_tgt_off, &arg->oc_attr) ||
	     (io->ui_oid.id_layout_ver > 0 && io->ui_oid.id_shard != parity_shard))) {
		if (daos_is_dkey_uint64(io->ui_oid.id_pub) && io->ui_dkey.iov_len == 8)
			D_DEBUG(DB_REBUILD,
				DF_RB ": " DF_UOID " ignore shard, int dkey " DF_U64
				      "/%u/%d/%u/%d.\n",
				DP_RB_MPT(tls), DP_UOID(io->ui_oid),
				*(uint64_t *)io->ui_dkey.iov_buf, shard,
				(int)obj_ec_shard_off(obj, io->ui_dkey_hash, 0), parity_shard, rc);
		else
			D_DEBUG(DB_REBUILD,
				DF_RB ": " DF_UOID " ignore shard " DF_KEY "/%u/%d/%u/%d.\n",
				DP_RB_MPT(tls), DP_UOID(io->ui_oid), DP_KEY(&io->ui_dkey), shard,
				(int)obj_ec_shard_off(obj, io->ui_dkey_hash, 0), parity_shard, rc);
		D_GOTO(put, rc = 0);
	}
	rc = 0;

	/* Convert EC object offset to DAOS offset. */
	for (i = 0; i <= io->ui_iods_top && io->ui_dkey_punch_eph == 0 &&
	     io->ui_obj_punch_eph == 0; i++) {
		daos_iod_t	*iod = &io->ui_iods[i];
		daos_epoch_t	**ephs = &io->ui_recx_ephs[i];

		if (iod->iod_type == DAOS_IOD_SINGLE || io->ui_akey_punch_ephs[i] != 0) {
			create_migrate_one = true;
			continue;
		}

		if (daos_is_dkey_uint64(io->ui_oid.id_pub) && io->ui_dkey.iov_len == 8)
			D_DEBUG(DB_REBUILD,
				DF_RB ": " DF_UOID " unpack int dkey " DF_U64 " for shard "
				      "%u/%u/%u/" DF_X64 "/%u\n",
				DP_RB_MPT(tls), DP_UOID(io->ui_oid),
				*(uint64_t *)io->ui_dkey.iov_buf, shard, unpack_tgt_off,
				migrate_tgt_off, io->ui_dkey_hash, parity_shard);
		else
			D_DEBUG(DB_REBUILD,
				DF_RB ": " DF_UOID " unpack " DF_KEY " for shard "
				      "%u/%u/%u/" DF_X64 "/%u\n",
				DP_RB_MPT(tls), DP_UOID(io->ui_oid), DP_KEY(&io->ui_dkey), shard,
				unpack_tgt_off, migrate_tgt_off, io->ui_dkey_hash, parity_shard);

		/**
		 * Since we do not need split the rebuild into parity rebuild
		 * (by mo_iods_from_parity) and partial update(by mo_iods),
		 * so it does not need keep the PARITY BIT in recx, see rw_iod_pack().
		 */
		rc = obj_recx_ec2_daos(&arg->oc_attr, unpack_tgt_off,
				       &iod->iod_recxs, ephs, &iod->iod_nr, false);
		if (rc != 0) {
			DL_ERROR(rc, DF_RB ": " DF_UOID " ec 2 daos %u failed", DP_RB_MPT(tls),
				 DP_UOID(io->ui_oid), shard);
			D_GOTO(put, rc);
		}

		/* Filter the DAOS recxs to the rebuild data shard */
		if (is_ec_data_shard_by_layout_ver(layout_ver, io->ui_dkey_hash,
						   &arg->oc_attr, shard)) {
			D_DEBUG(DB_REBUILD, DF_RB ": " DF_UOID " convert shard %u tgt %d\n",
				DP_RB_MPT(tls), DP_UOID(io->ui_oid), shard,
				obj_ec_data_tgt_nr(&arg->oc_attr));

			rc = obj_recx_ec_daos2shard(&arg->oc_attr, migrate_tgt_off,
						    &iod->iod_recxs, ephs, &iod->iod_nr);
			if (rc) {
				DL_ERROR(rc, DF_RB ": " DF_UOID " daos to shard %u failed",
					 DP_RB_MPT(tls), DP_UOID(io->ui_oid), shard);
				D_GOTO(put, rc);
			}
		}

		if (iod->iod_nr > 0)
			create_migrate_one = true;
	}

	if (!create_migrate_one) {
		if (daos_is_dkey_uint64(io->ui_oid.id_pub) && io->ui_dkey.iov_len == 8)
			D_DEBUG(DB_REBUILD,
				DF_RB ": " DF_UOID "/int dkey: " DF_U64 " does not need rebuild.",
				DP_RB_MPT(tls), DP_UOID(io->ui_oid),
				*(uint64_t *)io->ui_dkey.iov_buf);
		else
			D_DEBUG(DB_REBUILD, DF_RB ": " DF_UOID "/" DF_KEY " does not need rebuild.",
				DP_RB_MPT(tls), DP_UOID(io->ui_oid), DP_KEY(&io->ui_dkey));

		D_GOTO(put, rc = 0);
	}

	/* Check if some IODs from this unpack can be merged to the exist mrone, mostly for EC
	 * parity rebuilt, since it might enumerate from different data shards, whose recxs might
	 * be able to be merged here.
	 */
	d_list_for_each_entry(mo, &arg->merge_list, mo_list) {
		if (daos_oid_cmp(mo->mo_oid.id_pub, io->ui_oid.id_pub) == 0 &&
		    mo->mo_version == io->ui_version &&
		    mo->mo_from_parity ==
			is_ec_parity_shard_by_tgt_off(unpack_tgt_off, &arg->oc_attr) &&
		    daos_key_match(&mo->mo_dkey, &io->ui_dkey)) {
			rc = migrate_try_merge_recx(mo, obj, io);
			if (rc < 0)
				D_GOTO(put, rc);

			if (rc == 0)
				merged = true; /* merged all recxs already */
			else
				rc = 0; /* Not merge all recxs */

			break;
		}
	}

	if (!merged)
		rc = migrate_one_create(arg, io);
put:
	if (obj)
		obj_decref(obj);
	return rc;
}

static int
migrate_obj_punch_one(void *data)
{
	struct migrate_pool_tls *tls;
	struct iter_obj_arg	*arg = data;
	struct ds_cont_child	*cont;
	uint32_t                 cookie;
	int			rc;

	tls = arg->pool_tls;
	if (tls->mpt_fini) {
		D_WARN(DF_RB " someone aborted the rebuild", DP_RB_MPT(tls));
		D_GOTO(out, rc = 0);
	}

	D_DEBUG(DB_REBUILD, DF_RB ": tls %p version %d punch " DF_U64 " " DF_UOID "\n",
		DP_RB_MPT(tls), tls, arg->version, arg->punched_epoch, DP_UOID(arg->oid));

	rc = migrate_get_cont_child(tls, arg->cont_uuid, &cont);
	if (rc != 0 || cont == NULL)
		D_GOTO(out, rc);

	D_ASSERT(arg->punched_epoch != 0);
	rc = ds_pool_child_rebuild_enter(cont->sc_pool, tls->mpt_version, 0, 0, &cookie);
	if (rc == 0) {
		rc = vos_obj_punch(cont->sc_hdl, arg->oid, arg->punched_epoch, tls->mpt_version,
				   VOS_OF_REPLAY_PC, NULL, 0, NULL, NULL);
		ds_pool_child_rebuild_exit(cont->sc_pool, cookie);
	}
	ds_cont_child_put(cont);
out:
	if (rc)
		DL_ERROR(rc, DF_RB ": " DF_UOID " migrate punch failed", DP_RB_MPT(tls),
			 DP_UOID(arg->oid));

	if (migrate_cont_gone(rc))
		rc = 0;
	if (tls->mpt_status == 0 && rc != 0)
		tls->mpt_status = rc;

	return rc;
}

static inline void
free_mrones(struct enum_unpack_arg *unpack_arg)
{
	struct migrate_one *mrone, *tmp;

	d_list_for_each_entry_safe(mrone, tmp, &unpack_arg->merge_list, mo_list) {
		d_list_del_init(&mrone->mo_list);
		migrate_one_destroy(mrone);
	}
}

static int
migrate_start_ult(struct enum_unpack_arg *unpack_arg)
{
	struct iter_obj_arg	*arg = unpack_arg->arg;
	struct migrate_pool_tls *tls = arg->pool_tls;
	struct migrate_one	*mrone;
	struct migrate_one	*tmp;
	int			rc = 0;

	if (tls->mpt_fini) {
		D_WARN(DF_RB " someone aborted the rebuild", DP_RB_MPT(tls));
		D_GOTO(out, rc = 0);
	}
	d_list_for_each_entry_safe(mrone, tmp, &unpack_arg->merge_list,
				   mo_list) {
		D_DEBUG(DB_REBUILD,
			DF_RB ": " DF_UOID " %p dkey " DF_KEY " migrate on idx %d"
			      " iod_num %d\n",
			DP_RB_MPT(tls), DP_UOID(mrone->mo_oid), mrone, DP_KEY(&mrone->mo_dkey),
			arg->tgt_idx, mrone->mo_iod_num);

		if (tls->mpt_status != 0) {
			DL_ERROR(tls->mpt_status, DF_RB ": " DF_UOID " rebuild failed already",
				 DP_RB_MPT(tls), DP_UOID(mrone->mo_oid));
			d_list_del_init(&mrone->mo_list);
			migrate_one_destroy(mrone);
			continue;
		}

		rc = migrate_res_hold(tls, MIGR_KEY, arg->ioa_fanout, &mrone->mo_key_rsh);
		if (rc)
			break;
		d_list_del_init(&mrone->mo_list);

		migrate_obj_get(arg);
		mrone->mo_obj_arg = arg;
		migrate_pool_tls_get(tls);
		mrone->mo_tls = tls;

		D_ASSERT(arg->tgt_idx == dss_get_module_info()->dmi_tgt_id);
		rc = dss_ult_create(migrate_one_ult, mrone, DSS_XS_SELF, 0, MIGRATE_STACK_SIZE,
				    NULL);
		if (rc) {
			migrate_res_release(tls, &mrone->mo_key_rsh);
			migrate_one_destroy(mrone);
			break;
		}
	}
out:
	return rc;
}

#define KDS_NUM		96
#define ITER_BUF_SIZE	2048

/**
 * Iterate akeys/dkeys of the object
 */
static int
migrate_obj_epoch(struct migrate_pool_tls *tls, struct iter_obj_arg *arg, daos_epoch_range_t *epr)
{
	daos_anchor_t		 anchor;
	daos_anchor_t		 dkey_anchor;
	daos_anchor_t		 akey_anchor;
	char			 stack_buf[ITER_BUF_SIZE] = {0};
	char			*buf = NULL;
	daos_size_t		 buf_len;
	daos_key_desc_t		 kds[KDS_NUM] = {0};
	d_iov_t			 csum = {0};
	d_iov_t			 *p_csum;
	uint8_t                   stack_csum_buf[CSUM_BUF_SIZE] = {0};
	struct enum_unpack_arg	 unpack_arg = { 0 };
	d_iov_t			 iov = { 0 };
	d_sg_list_t               sgl                           = {0};
	uint32_t		 minimum_nr;
	uint32_t		 enum_flags;
	uint32_t		 num;
	int                       waited = 0;
	bool                      pinned = false;
	int			 rc = 0;

	D_DEBUG(DB_REBUILD, DF_RB ": migrate obj " DF_UOID " shard %u eph " DF_X64 "-" DF_X64 "\n",
		DP_RB_MPT(tls), DP_UOID(arg->oid), arg->shard, epr->epr_lo, epr->epr_hi);

	if (tls->mpt_fini) {
		D_DEBUG(DB_REBUILD, DF_RB ": migration is aborted.\n", DP_RB_MPT(tls));
		return 0;
	}

	D_ASSERT(dss_get_module_info()->dmi_xs_id != 0);

	D_ASSERT(daos_handle_is_valid(arg->ioa_oh));
	unpack_arg.arg = arg;
	unpack_arg.epr = *epr;
	unpack_arg.oh      = arg->ioa_oh;
	unpack_arg.version = tls->mpt_version;
	D_INIT_LIST_HEAD(&unpack_arg.merge_list);
	buf = stack_buf;
	buf_len = ITER_BUF_SIZE;
	unpack_arg.oc_attr = arg->ioa_oca;

	memset(&anchor, 0, sizeof(anchor));
	memset(&akey_anchor, 0, sizeof(akey_anchor));
	memset(&dkey_anchor, 0, sizeof(dkey_anchor));
	if (tls->mpt_opc == RB_OP_UPGRADE)
		unpack_arg.new_layout_ver = tls->mpt_new_layout_ver;

	enum_flags = DIOF_TO_LEADER | DIOF_WITH_SPEC_EPOCH |
		     DIOF_FOR_MIGRATION;

	/* Upgrade needs to iterate all of the group, since dkey might be
	 * in different group after upgrade, otherwise only iterate the
	 * specific group.
	 */
	if (tls->mpt_opc != RB_OP_UPGRADE) {
		dc_obj_shard2anchor(&dkey_anchor, arg->shard);
		enum_flags |= DIOF_TO_SPEC_GROUP;
	}

	if (unlikely(tls->mpt_opc != RB_OP_UPGRADE && !daos_oclass_is_ec(&unpack_arg.oc_attr))) {
		uint64_t shard = UINT64_MAX;

		/*
		 * The shard is the value of DAOS_REBUILD_ENUM_SHARD, or, one more than it, the
		 * second byte of the value of DAOS_REBUILD_DKEY_FAIL: one fail_loc at a time.
		 */
		if (DAOS_FAIL_CHECK(DAOS_REBUILD_ENUM_SHARD))
			shard = daos_fail_value_get();
		else if ((daos_fail_value_get() >> 8) != 0 &&
			 DAOS_FAIL_CHECK(DAOS_REBUILD_DKEY_FAIL))
			shard = (daos_fail_value_get() >> 8) - 1;

		if (shard != UINT64_MAX) {
			dc_obj_shard2anchor(&dkey_anchor, shard);
			enum_flags = DIOF_TO_SPEC_SHARD | DIOF_WITH_SPEC_EPOCH | DIOF_FOR_MIGRATION;
			D_INFO(DF_RB ": enumerate " DF_UOID " from shard " DF_U64 "\n",
			       DP_RB_MPT(tls), DP_UOID(arg->oid), shard);
		}
	}

	if (daos_oclass_is_ec(&unpack_arg.oc_attr)) {
		p_csum = NULL;
		/* EC rotate needs to fetch from all shards, at least with data_tgt_nr alive,
		 * at least one shard should get 2 KDs.
		 */
		if (obj_ec_parity_rotate_enabled_by_version(arg->oid.id_layout_ver))
			minimum_nr = obj_ec_data_tgt_nr(&unpack_arg.oc_attr) + 1;
		else
			minimum_nr = 2;
		enum_flags |= DIOF_RECX_REVERSE;
	} else {
		minimum_nr = 2;
		p_csum = &csum;
		d_iov_set(&csum, stack_csum_buf, CSUM_BUF_SIZE);
	}

	while (!tls->mpt_fini) {
		memset(buf, 0, buf_len);
		memset(kds, 0, KDS_NUM * sizeof(*kds));
		iov.iov_len = 0;
		iov.iov_buf = buf;
		iov.iov_buf_len = buf_len;

		sgl.sg_nr = 1;
		sgl.sg_nr_out = 1;
		sgl.sg_iovs = &iov;

		if (p_csum != NULL)
			p_csum->iov_len = 0;

		daos_anchor_set_flags(&dkey_anchor, enum_flags);
		num = KDS_NUM;
		rc  = dsc_obj_list_obj(arg->ioa_oh, epr, NULL, NULL, NULL, &num, kds, &sgl, &anchor,
				       &dkey_anchor, &akey_anchor, p_csum);

		if (rc == -DER_KEY2BIG) {
			D_DEBUG(DB_REBUILD,
				DF_RB ": migrate obj " DF_UOID " got -DER_KEY2BIG, "
				      "key_len " DF_U64 "\n",
				DP_RB_MPT(tls), DP_UOID(arg->oid), kds[0].kd_key_len);
			/* For EC parity migration, it will enumerate from all data
			 * shards, so buffer needs to time grp_size to make sure
			 * retry buffer will be large enough.
			 */
			if (daos_oclass_is_ec(&unpack_arg.oc_attr))
				buf_len = roundup(kds[0].kd_key_len * 2 *
						  daos_oclass_grp_size(&unpack_arg.oc_attr), 8);
			else
				buf_len = roundup(kds[0].kd_key_len * 2, 8);

			if (buf != stack_buf)
				D_FREE(buf);
			D_ALLOC(buf, buf_len);
			if (buf == NULL) {
				rc = -DER_NOMEM;
				break;
			}
			continue;
		} else if (rc == -DER_TRUNC && p_csum != NULL &&
			   p_csum->iov_len > p_csum->iov_buf_len) {
			D_DEBUG(DB_REBUILD,
				DF_RB ": migrate obj csum buf not large enough. "
				      "Increase and try again\n",
				DP_RB_MPT(tls));
			if (p_csum->iov_buf != stack_csum_buf)
				D_FREE(p_csum->iov_buf);

			p_csum->iov_buf_len = p_csum->iov_len;
			p_csum->iov_len = 0;
			D_ALLOC(p_csum->iov_buf, p_csum->iov_buf_len);
			if (p_csum->iov_buf == NULL) {
				rc = -DER_NOMEM;
				break;
			}
			continue;
		} else if (rc == -DER_REBUILD_DELAY) {
			waited++;
			dss_sleep(2000 + d_rand() % 2000);
			if ((waited & (waited - 1)) == 0)
				D_DEBUG(DB_REBUILD, DF_RB ": " DF_UOID " retry %d times as delay\n",
					DP_RB_MPT(tls), DP_UOID(arg->oid), waited);
			rc = 0;
			continue;
		} else if (rc && rc != -DER_SHUTDOWN && !pinned &&
			   daos_anchor_get_flags(&dkey_anchor) & DIOF_TO_LEADER) {
			if (rc != -DER_INPROGRESS) {
				enum_flags &= ~DIOF_TO_LEADER;
				D_DEBUG(DB_REBUILD,
					DF_RB ": retry to non leader " DF_UOID ": " DF_RC "\n",
					DP_RB_MPT(tls), DP_UOID(arg->oid), DP_RC(rc));
			} else {
				/* Keep retry on leader if it is inprogress or shutdown,
				 * since the new dtx leader might still resync the
				 * uncommitted records, or it will choose a new leader
				 * once the pool map is updated.
				 */
				D_DEBUG(DB_REBUILD, DF_RB ": retry leader " DF_UOID ": " DF_RC "\n",
					DP_RB_MPT(tls), DP_UOID(arg->oid), DP_RC(rc));
			}
			continue;
		} else if (rc == -DER_UPDATE_AGAIN) {
			/* -DER_UPDATE_AGAIN means the remote target does not parse EC
			 * aggregation yet, so let's retry.
			 */
			waited++;
			dss_sleep(5000);
			D_DEBUG(DB_REBUILD, DF_RB ": " DF_UOID " retry %d secs with %d \n",
				DP_RB_MPT(tls), DP_UOID(arg->oid), waited * 5, rc);
			rc = 0;
			continue;
		} else if (rc) {
			/* To avoid reclaim and retry rebuild, let's retry until the pool map
			 * being changed due to further failure.
			 *
			 * Once the enumeration is pinned to a shard (see below) it must not
			 * fall back to another replica, so a leader that is still resyncing
			 * (-DER_INPROGRESS) is retried in place as well.
			 */
			if ((rc == -DER_TIMEDOUT || (pinned && rc == -DER_INPROGRESS)) &&
			    tls->mpt_version + 1 >= tls->mpt_pool->spc_map_version) {
				D_WARN(DF_RB ": retry " DF_UOID " " DF_RC "\n", DP_RB_MPT(tls),
				       DP_UOID(arg->oid), DP_RC(rc));
				rc = 0;
				continue;
			}

			/* container might have been destroyed. Or there is
			 * no spare target left for this object see
			 * obj_grp_valid_shard_get()
			 */
			/* DER_DATA_LOSS means it can not find any replicas
			 * to rebuild the data, see obj_list_common.
			 */
			/* If the container is being destroyed, it may return
			 * -DER_CONT_NONEXIST or -DER_CONT_DESTROYING, see obj_ioc_init().
			 */
			if (rc == -DER_DATA_LOSS || rc == -DER_CONT_NONEXIST ||
			    rc == -DER_CONT_DESTROYING) {
				D_WARN(DF_RB ": mo replicas for " DF_UOID " %d\n", DP_RB_MPT(tls),
				       DP_UOID(arg->oid), rc);
				/* A container which is being destroyed is known to be. */
				if (rc == -DER_DATA_LOSS)
					migrate_incomplete(tls, DS_RB_INC_ENUM_LOSS);
				else if (rc == -DER_CONT_NONEXIST)
					migrate_incomplete(tls, DS_RB_INC_CONT);
				num = 0;
				rc = 0;
			}
			D_DEBUG(DB_REBUILD, DF_RB ": cannot rebuild " DF_UOID " " DF_RC " spc %u\n",
				DP_RB_MPT(tls), DP_UOID(arg->oid), DP_RC(rc),
				tls->mpt_pool->spc_map_version);
			break;
		}

		/* Each object enumeration RPC will at least one OID */
		if (num < minimum_nr && (enum_flags & DIOF_TO_SPEC_GROUP)) {
			D_INFO(DF_RB ": enumeration buffer %u empty" DF_UOID, DP_RB_MPT(tls), num,
			       DP_UOID(arg->oid));
			/* Less than a reply must have, and not the end of the enumeration. */
			if (!daos_anchor_is_eof(&dkey_anchor))
				migrate_incomplete(tls, DS_RB_INC_SHORT);
			break;
		}

		D_ASSERTF(sgl.sg_iovs[0].iov_len <= buf_len, DF_U64"/"DF_U64" > "DF_U64"\n",
			  sgl.sg_iovs[0].iov_buf_len, sgl.sg_iovs[0].iov_len, buf_len);
		rc = dc_obj_enum_unpack(arg->oid, kds, num, &sgl, p_csum,
					migrate_enum_unpack_cb, &unpack_arg);
		if (rc) {
			DL_ERROR(rc, DF_RB ": migrate " DF_UOID " failed", DP_RB_MPT(tls),
				 DP_UOID(arg->oid));
			break;
		}

		rc = migrate_start_ult(&unpack_arg);
		if (rc) {
			DL_ERROR(rc, DF_RB ": start migrate " DF_UOID " failed", DP_RB_MPT(tls),
				 DP_UOID(arg->oid));
			break;
		}

		if (daos_anchor_is_eof(&dkey_anchor))
			break;

		/*
		 * The anchors (dkey/akey/recx) returned by a replica are only valid on
		 * the shard that produced them: the recx anchor is the last visible
		 * extent and replicas split/merge extents differently, so re-probing
		 * it on another replica silently skips extents (data loss on the
		 * rebuilt shard). The first batch may have come from the leader or,
		 * after a leader error, from a random non-leader replica; from now on
		 * stay on the shard that served it (recorded in dkey_anchor by the
		 * client, see obj_list_obj_cb()) instead of going back to the leader
		 * or picking another random replica.
		 */
		if (!pinned && !daos_oclass_is_ec(&unpack_arg.oc_attr)) {
			enum_flags &= ~(DIOF_TO_LEADER | DIOF_TO_SPEC_GROUP);
			enum_flags |= DIOF_TO_SPEC_SHARD;
			pinned = true;
			D_DEBUG(DB_REBUILD, DF_RB ": pin enumeration of " DF_UOID " to shard %u\n",
				DP_RB_MPT(tls), DP_UOID(arg->oid),
				dc_obj_anchor2shard(&dkey_anchor));
			continue;
		}

		/* Restore leader flag to always try the leader first */
		enum_flags |= DIOF_TO_LEADER;
	}

	free_mrones(&unpack_arg);

	if (buf != NULL && buf != stack_buf)
		D_FREE(buf);

	if (csum.iov_buf != NULL && csum.iov_buf != stack_csum_buf)
		D_FREE(csum.iov_buf);

	D_DEBUG(DB_REBUILD,
		DF_RB ": obj " DF_UOID " shard %u eph " DF_U64 "-" DF_U64 ": " DF_RC "\n",
		DP_RB_MPT(tls), DP_UOID(arg->oid), arg->shard, epr->epr_lo, epr->epr_hi, DP_RC(rc));

	return rc;
}

struct migrate_stop_arg {
	uuid_t       pool_uuid;
	unsigned int version;
	unsigned int generation;
	unsigned int tls_stopped;
	unsigned int res_stopped;
	ABT_mutex    stop_lock;
};

static int
migrate_fini_one_ult(void *data)
{
	struct migrate_stop_arg *arg = data;
	struct migrate_pool_tls *tls;
	bool                     last_one;
	int			 rc;

	D_ASSERT(dss_get_module_info()->dmi_xs_id != 0);
	tls = migrate_pool_tls_lookup(arg->pool_uuid, arg->version, arg->generation);

	ABT_mutex_lock(arg->stop_lock);
	if (tls != NULL) {
		arg->tls_stopped++;
		tls->mpt_fini = 1;
	}

	/* need to check "last_one" even if TLS of this target is gone (NULL) */
	arg->res_stopped++;
	last_one = (arg->res_stopped == dss_tgt_nr);
	ABT_mutex_unlock(arg->stop_lock);

	if (last_one)
		migr_res_wakeup_pool(arg->pool_uuid);

	if (tls == NULL)
		return 0;

	migrate_pool_tls_put(tls); /* lookup */
	rc = ABT_eventual_wait(tls->mpt_done_eventual, NULL);
	if (rc != ABT_SUCCESS) {
		rc = dss_abterr2der(rc);
		D_WARN("failed to migrate fini one ult "DF_UUID": "DF_RC"\n",
		       DP_UUID(arg->pool_uuid), DP_RC(rc));
	} else {
		rc = 0;
	}

	D_INFO("migrate fini one ult "DF_UUID"\n", DP_UUID(arg->pool_uuid));
	migrate_pool_tls_put(tls); /* destroy */
	return rc;
}

/* stop the migration */
void
ds_migrate_stop(struct ds_pool *pool, unsigned int version, unsigned int generation)
{
	struct migrate_stop_arg arg;
	int                     rc;

	uuid_copy(arg.pool_uuid, pool->sp_uuid);
	arg.version = version;
	arg.generation = generation;
	arg.tls_stopped = 0;
	arg.res_stopped = 0;
	rc             = ABT_mutex_create(&arg.stop_lock);
	if (rc != ABT_SUCCESS) {
		D_ERROR(DF_UUID " migrate stop: %d\n", DP_UUID(pool->sp_uuid), rc);
		return;
	}

	rc = ds_pool_thread_collective(pool->sp_uuid, 0, migrate_fini_one_ult, &arg, 0);
	if (rc != 0)
		D_ERROR(DF_UUID " migrate stop: %d\n", DP_UUID(pool->sp_uuid), rc);

	D_ASSERT(atomic_load(&pool->sp_rebuilding) >= arg.tls_stopped);
	atomic_fetch_sub(&pool->sp_rebuilding, arg.tls_stopped);
	ABT_mutex_free(&arg.stop_lock);

	D_INFO(DF_UUID " ver %d, gen %d migrate stopped\n", DP_UUID(pool->sp_uuid), version,
	       generation);
}

static int
migrate_obj_punch(struct iter_obj_arg *arg)
{
	return dss_ult_execute(migrate_obj_punch_one, arg, NULL, NULL, DSS_XS_VOS,
			       arg->tgt_idx, MIGRATE_STACK_SIZE);
}

/**
 * This ULT manages migration one object ID for one container. It does not do
 * the data migration itself - instead it iterates akeys/dkeys as a client and
 * schedules the actual data migration on their own ULTs
 *
 * If this is reintegration, this ULT will be launched on the target where data
 * is stored so that it can be safely deleted prior to migration. If this is not
 * reintegration, this ULT will be launched on a pseudorandom ULT to increase
 * parallelism by spreading the work among many xstreams.
 *
 * Note that this ULT is guaranteed to only be spawned once per object per
 * container per migration session (using mpt_migrated_root)
 */
/*
 * The number of snapshots whose ranges an object is migrated by, of the \a snap_cnt which
 * the destination knows of. An object which a target kept through a reintegration with the
 * preparation protocol (\a stable_epoch is not 0) is migrated in one range, from that epoch to
 * the epoch of the rebuild: the pool had no snapshot when the rebuild was opened, see
 * rebuild_leader_open(), so the ones in the list are later than what is migrated. Anything
 * else by the ranges of its snapshots, as it always was.
 */
static inline uint32_t
migrate_obj_snap_cnt(bool protocol, daos_epoch_t stable_epoch, uint32_t snap_cnt)
{
	return protocol && stable_epoch != 0 ? 0 : snap_cnt;
}

static void
migrate_obj_ult(void *data)
{
	struct iter_obj_arg	*arg = data;
	struct migrate_pool_tls	*tls = NULL;
	daos_epoch_range_t	epr;
	daos_epoch_t		stable_epoch = 0;
	daos_handle_t            coh          = arg->ioa_coh;
	uint32_t                 snap_cnt;
	int			i;
	int			rc = 0;

	migrate_obj_get(arg);
	tls = arg->pool_tls;
	if (tls->mpt_fini) {
		D_WARN(DF_RB " someone aborted the rebuild", DP_RB_MPT(tls));
		D_GOTO(free_notls, rc);
	}

	if (tls->mpt_reintegrating) {
		struct ds_cont_child *cont_child = NULL;

		/* check again to see if the container is being destroyed. */
		migrate_get_cont_child(tls, arg->cont_uuid, &cont_child);
		if (cont_child != NULL && !cont_child->sc_stopping) {
			if (vos_oi_exist(cont_child->sc_hdl, arg->oid)) {
				stable_epoch = vos_cont_get_global_stable_epoch(cont_child->sc_hdl);
			} else {
				/* If the object does not exist on the local target at all,
				 * it is either created after stable epoch or migrated to this
				 * target due to co-location. let's set stable epoch to 0,
				 * migrate the whole object.
				 */
				stable_epoch = 0;
			}
			D_DEBUG(DB_REBUILD, DF_CONT " reint from stable epoch "DF_X64"\n",
				DP_CONT(arg->pool_uuid, arg->cont_uuid), stable_epoch);
		}

		if (cont_child)
			ds_cont_child_put(cont_child);
	}

	rc = dsc_obj_open(coh, arg->oid.id_pub, DAOS_OO_RO, &arg->ioa_oh);
	if (rc) {
		DL_ERROR(rc, DF_RB ": dsc_obj_open failed", DP_RB_MPT(tls));
		D_GOTO(out, rc);
	}

	snap_cnt = migrate_obj_snap_cnt(ds_pool_prep_protocol(tls->mpt_pool->spc_pool),
					stable_epoch, arg->snap_cnt);
	for (i = 0; i < snap_cnt; i++) {
		daos_epoch_t lower_epoch = 0;

		if (arg->snaps[i] < stable_epoch) {
			D_DEBUG(DB_REBUILD, DF_CONT " obj " DF_UOID " skip snap "DF_X64
				" < stable " DF_X64 "\n", DP_CONT(arg->pool_uuid, arg->cont_uuid),
				DP_UOID(arg->oid), arg->snaps[i], stable_epoch);
			continue;
		}

		if (i == 0)
			lower_epoch = stable_epoch;
		else
			lower_epoch = max(stable_epoch, arg->snaps[i - 1]);

		epr.epr_lo = lower_epoch;
		epr.epr_hi = arg->snaps[i];
		D_DEBUG(DB_REBUILD, DF_RB ": rebuild_snap %d " DF_X64 "-" DF_X64 "\n",
			DP_RB_MPT(tls), i, epr.epr_lo, epr.epr_hi);
		rc = migrate_obj_epoch(tls, arg, &epr);
		if (rc)
			D_GOTO(free, rc);
	}

	/*
	 * Replay the punch which covers the object, at its own epoch. A report with a punch at
	 * DAOS_EPOCH_MAX is refused when it arrives, see migrate_try_obj_insert(); it is never
	 * replayed.
	 */
	if (arg->snap_cnt > 0 && arg->punched_epoch != 0 && arg->punched_epoch != DAOS_EPOCH_MAX &&
	    arg->punched_epoch > stable_epoch) {
		if (unlikely(DAOS_FAIL_CHECK(DAOS_REBUILD_PUNCH_REPLAY_HANG))) {
			D_INFO(DF_RB ": hold the punch " DF_X64 " of " DF_UOID "\n", DP_RB_MPT(tls),
			       arg->punched_epoch, DP_UOID(arg->oid));
			while (!tls->mpt_fini && DAOS_FAIL_CHECK(DAOS_REBUILD_PUNCH_REPLAY_HANG))
				dss_sleep(100);
		}
		rc = migrate_obj_punch(arg);
		if (rc)
			D_GOTO(free, rc);
	}

	if (unlikely(arg->snap_cnt > 0 && DAOS_FAIL_CHECK(DAOS_REBUILD_OBJ_HEAD_FAIL))) {
		dss_sleep(3000);
		rc = -DER_STALE;
		DL_INFO(rc, DF_RB ": fail " DF_UOID " after its %d snapshots", DP_RB_MPT(tls),
			DP_UOID(arg->oid), arg->snap_cnt);
		D_GOTO(free, rc);
	}

	epr.epr_lo = snap_cnt > 0 ? arg->snaps[snap_cnt - 1] + 1 : 0;
	epr.epr_lo = max(epr.epr_lo, stable_epoch);
	D_ASSERT(tls->mpt_max_eph != 0);
	epr.epr_hi = tls->mpt_max_eph;
	if (arg->epoch > 0) {
		rc = migrate_obj_epoch(tls, arg, &epr);
	} else {
		/* The obj has been punched for this range */
		D_DEBUG(DB_REBUILD,
			DF_RB ": punched obj " DF_UOID " epoch " DF_U64 "/" DF_U64 "/" DF_U64 "\n",
			DP_RB_MPT(tls), DP_UOID(arg->oid), arg->epoch, arg->punched_epoch,
			epr.epr_hi);
		arg->epoch = DAOS_EPOCH_MAX;
	}
free:
	if (arg->epoch == DAOS_EPOCH_MAX)
		tls->mpt_obj_count++;

	if (DAOS_FAIL_CHECK(DAOS_REBUILD_OBJ_FAIL) &&
	    tls->mpt_obj_count >= daos_fail_value_get())
		rc = -DER_IO;

out:
	if (migrate_cont_gone(rc))
		rc = 0;
	if (tls->mpt_status == 0 && rc < 0)
		tls->mpt_status = rc;

	D_DEBUG(DB_REBUILD,
		DF_RB ": stop migrate obj " DF_UOID "for shard %u ult %u/%u " DF_U64 " : " DF_RC
		      "\n",
		DP_RB_MPT(tls), DP_UOID(arg->oid), arg->shard, tls->mpt_tgt_obj_ult_cnt,
		tls->mpt_tgt_dkey_ult_cnt, tls->mpt_obj_count, DP_RC(rc));
free_notls:
	migrate_res_release(tls, &arg->ioa_rsh);
	migrate_obj_put(arg);
}

/* This is still running on the main migration ULT */
static int
migrate_object(daos_unit_oid_t oid, daos_epoch_t eph, daos_epoch_t punched_eph, unsigned int shard,
	       unsigned int tgt_idx, struct iter_cont_arg *cont_arg)
{
	struct iter_obj_arg	*obj_arg;
	struct migrate_pool_tls *tls = cont_arg->pool_tls;
	int			 rc;

	D_ALLOC_PTR(obj_arg);
	if (obj_arg == NULL)
		return -DER_NOMEM;

	migrate_pool_tls_get(tls);
	obj_arg->pool_tls      = tls;
	obj_arg->oid = oid;
	obj_arg->ioa_oh        = DAOS_HDL_INVAL;
	obj_arg->ioa_obj_ref   = 0;
	obj_arg->epoch = eph;
	obj_arg->shard = shard;
	obj_arg->punched_epoch = punched_eph;
	obj_arg->tgt_idx = tgt_idx;
	uuid_copy(obj_arg->pool_uuid, cont_arg->pool_tls->mpt_pool_uuid);
	uuid_copy(obj_arg->cont_uuid, cont_arg->cont_uuid);
	obj_arg->version = cont_arg->pool_tls->mpt_version;
	obj_arg->generation = cont_arg->pool_tls->mpt_generation;
	obj_arg->ioa_coh    = cont_arg->cont_hdl;
	if (cont_arg->snaps) {
		D_ALLOC(obj_arg->snaps,
			sizeof(*cont_arg->snaps) * cont_arg->snap_cnt);
		if (obj_arg->snaps == NULL)
			D_GOTO(free, rc = -DER_NOMEM);

		obj_arg->snap_cnt = cont_arg->snap_cnt;
		memcpy(obj_arg->snaps, cont_arg->snaps,
		       sizeof(*obj_arg->snaps) * cont_arg->snap_cnt);
	}

	rc = dsc_obj_id2oc_attr(oid.id_pub, &cont_arg->cont_props, &obj_arg->ioa_oca);
	if (rc) {
		DL_ERROR(rc, DF_RB ": unknown object class: %u", DP_RB_MPT(tls),
			 daos_obj_id2class(oid.id_pub));
		D_GOTO(free, rc);
	}

	if (daos_oclass_is_ec(&obj_arg->ioa_oca)) /* RPC fanout has to be considered */
		obj_arg->ioa_fanout = MIN(16, obj_ec_data_tgt_nr(&obj_arg->ioa_oca));
	else
		obj_arg->ioa_fanout = 1;

	rc = migrate_res_hold(cont_arg->pool_tls, MIGR_OBJ, obj_arg->ioa_fanout, &obj_arg->ioa_rsh);
	if (rc != 0) {
		DL_ERROR(rc, DF_UUID " enter migrate failed.", DP_UUID(cont_arg->cont_uuid));
		goto free;
	}

	D_ASSERT(tgt_idx == dss_get_module_info()->dmi_tgt_id);
	rc = dss_ult_create(migrate_obj_ult, obj_arg, DSS_XS_SELF, 0, MIGRATE_STACK_SIZE, NULL);
	if (rc) {
		migrate_res_release(cont_arg->pool_tls, &obj_arg->ioa_rsh);
		goto free;
	}

	/* The ULT is responsible for the object from here on: its slot becomes accepted. */
	D_DEBUG(DB_REBUILD, DF_RB ": started " DF_UUID "/" DF_UOID ": ult %u/%u\n", DP_RB_MPT(tls),
		DP_UUID(cont_arg->cont_uuid), DP_UOID(oid), tls->mpt_tgt_obj_ult_cnt,
		tls->mpt_tgt_dkey_ult_cnt);

	return 0;
free:
	/* Nobody is: the task fails, and its failed slot keeps it from being queued again. */
	obj_iter_arg_free(obj_arg);
	return rc;
}

#define DEFAULT_YIELD_FREQ	16

/* obj_slot_start_cb_t */
static int
migrate_obj_start(daos_unit_oid_t oid, const struct migrate_obj_val *val, void *arg)
{
	return migrate_object(oid, val->epoch, val->punched_epoch, val->shard, val->tgt_idx, arg);
}

static int
migrate_obj_iter_cb(daos_handle_t ih, d_iov_t *key_iov, d_iov_t *val_iov, void *data)
{
	struct iter_cont_arg		*arg = data;
	daos_unit_oid_t                  oid           = *(daos_unit_oid_t *)key_iov->iov_buf;
	struct migrate_obj_val		*obj_val = val_iov->iov_buf;
	daos_epoch_t			epoch = obj_val->epoch;
	bool                             started;
	int				rc;

	if (arg->pool_tls->mpt_fini)
		return 1;

	D_DEBUG(DB_REBUILD,
		DF_RB ": obj migrate " DF_UUID "/" DF_UOID " %" PRIx64 " eph " DF_U64 " start\n",
		DP_RB_MPT(arg->pool_tls), DP_UUID(arg->cont_uuid), DP_UOID(oid), ih.cookie, epoch);

	/*
	 * The object gets its slot in the tree of the migrated objects before it leaves the
	 * queue: starting its migration may yield, and a report of it which arrives meanwhile
	 * (the reply to the first one was lost, the source sends it again) must find it, or
	 * it is queued and migrated a second time. A slot which cannot be kept fails the task,
	 * as a start which fails does; a failed slot is not queued again.
	 */
	rc = obj_slot_dispatch(ih, arg->pool_tls->mpt_migrated_root_hdl, arg->cont_uuid, oid,
			       obj_val, migrate_obj_start, arg, &started);
	if (rc != 0) {
		DL_ERROR(rc, DF_RB ": obj " DF_UOID " migration failed", DP_RB_MPT(arg->pool_tls),
			 DP_UOID(oid));
		return rc;
	}
	if (!started)
		D_INFO(DF_RB ": " DF_UUID "/" DF_UOID " was queued and has a slot: not migrated "
			     "a second time\n",
		       DP_RB_MPT(arg->pool_tls), DP_UUID(arg->cont_uuid), DP_UOID(oid));

	if (--arg->yield_freq == 0) {
		arg->yield_freq = DEFAULT_YIELD_FREQ;
		dss_sleep(0);
	}

	/* re-probe the dbtree, because it has already deleted an element or yielded */
	rc = dbtree_iter_probe(ih, BTR_PROBE_FIRST, DAOS_INTENT_MIGRATION, NULL, NULL);
	if (rc == -DER_NONEXIST)
		return 1;
	else if (rc != 0)
		DL_ERROR(rc, DF_RB ": dbtree_iter_probe failed", DP_RB_MPT(arg->pool_tls));

	return rc;
}

struct cont_fetch_arg {
	uuid_t          pool_uuid;
	uuid_t          cont_uuid;
	uint64_t       *snapshots;
	int             snap_cnt;
	struct ds_pool *pool;
};

static int
cont_fetch_start_ult(void *arg)
{
	int                    rc;
	struct cont_fetch_arg *fetch_arg = (struct cont_fetch_arg *)arg;

	rc = ds_pool_lookup(fetch_arg->pool_uuid, &fetch_arg->pool);
	if (rc) {
		D_ERROR(DF_UUID " ds_pool_lookup failed: " DF_RC "\n",
			DP_UUID(fetch_arg->pool_uuid), DP_RC(rc));
		return rc;
	}

	rc = ds_cont_fetch_snaps(fetch_arg->pool->sp_iv_ns, fetch_arg->cont_uuid,
				 &fetch_arg->snapshots, &fetch_arg->snap_cnt);
	if (rc) {
		DL_ERROR(rc, DF_CONT ": ds_cont_fetch_snaps failed",
			 DP_CONT(fetch_arg->pool_uuid, fetch_arg->cont_uuid));
		return rc;
	}

	rc = ds_cont_fetch_ec_agg_boundary(fetch_arg->pool->sp_iv_ns, fetch_arg->cont_uuid);
	if (rc) {
		/* Sometime it may too early to fetch the EC boundary,
		 * since EC boundary does not start yet, which is forbidden
		 * during rebuild anyway, so let's continue.
		 */
		D_DEBUG(DB_REBUILD, DF_UUID " fetch agg_boundary failed: " DF_RC "\n",
			DP_UUID(fetch_arg->cont_uuid), DP_RC(rc));
	}

	return rc;
}

static int
cont_fetch_end_ult(void *arg)
{
	struct cont_fetch_arg *fetch_arg = (struct cont_fetch_arg *)arg;

	if (fetch_arg->pool)
		ds_pool_put(fetch_arg->pool);

	D_FREE(fetch_arg->snapshots);
	return 0;
}

/* This iterates the migration database "container", which is different than the
 * similarly identified by container UUID as the actual container in VOS.
 * However, this container only contains object IDs that were specified to be
 * migrated
 */
static int
migrate_cont_iter_cb(daos_handle_t ih, d_iov_t *key_iov,
		     d_iov_t *val_iov, void *data)
{
	struct iter_cont_arg	 arg = { 0 };
	struct tree_cache_root	*root = val_iov->iov_buf;
	struct migrate_pool_tls *tls  = data;
	uuid_t                   cont_uuid;
	d_iov_t			 tmp_iov;
	int			 rc;
	struct cont_fetch_arg    fetch_arg = {0};

	uuid_copy(cont_uuid, *(uuid_t *)key_iov->iov_buf);
	D_DEBUG(DB_REBUILD, DF_RB ": iter cont " DF_UUID "/%" PRIx64 " %" PRIx64 " start\n",
		DP_RB_MPT(tls), DP_UUID(cont_uuid), ih.cookie, root->tcr_root_hdl.cookie);

	uuid_copy(fetch_arg.cont_uuid, cont_uuid);
	uuid_copy(fetch_arg.pool_uuid, tls->mpt_pool_uuid);
	rc = dss_ult_execute(cont_fetch_start_ult, &fetch_arg, NULL, NULL, DSS_XS_SYS, 0,
			     MIGRATE_STACK_SIZE);
	if (rc) {
		DL_ERROR(rc, DF_RB ": cont_fetch_start_ult failed", DP_RB_MPT(tls));
		if (migrate_cont_gone(rc)) {
			DL_ERROR(rc, DF_RB ": " DF_CONT " skip orphan container", DP_RB_MPT(tls),
				 DP_CONT(tls->mpt_pool_uuid, cont_uuid));
			D_GOTO(cont_done, rc = 0);
		}
		if (rc == -DER_SHUTDOWN) {
			tls->mpt_fini = 1;
			DL_ERROR(rc, DF_RB ": set mpt_fini", DP_RB_MPT(tls));
		}
		D_GOTO(free, rc);
	}

	arg.yield_freq	= DEFAULT_YIELD_FREQ;
	arg.cont_root	= root;
	arg.snaps       = fetch_arg.snapshots;
	arg.snap_cnt    = fetch_arg.snap_cnt;
	arg.pool_tls	= tls;
	uuid_copy(arg.cont_uuid, cont_uuid);

	rc = migrate_cont_open(tls, cont_uuid, 0, &arg.cont_hdl);
	if (rc) {
		DL_ERROR(rc, DF_RB ": migrate_cont_open failed", DP_RB_MPT(tls));
		D_GOTO(free, rc);
	}

	dsc_cont_get_props(arg.cont_hdl, &arg.cont_props);
	while (!dbtree_is_empty(root->tcr_root_hdl)) {
		if (tls->mpt_fini)
			break;

		rc = dbtree_iterate(root->tcr_root_hdl, DAOS_INTENT_MIGRATION,
				    false, migrate_obj_iter_cb, &arg);
		if (rc || tls->mpt_fini) {
			if (tls->mpt_status == 0)
				tls->mpt_status = rc ?: -DER_SHUTDOWN;
			break;
		}
	}

cont_done:
	D_DEBUG(DB_REBUILD, DF_RB ": iter cont " DF_UUID "/%" PRIx64 " finish.\n", DP_RB_MPT(tls),
		DP_UUID(cont_uuid), ih.cookie);

	rc = dbtree_destroy(root->tcr_root_hdl, NULL);
	if (rc) {
		/* Ignore the DRAM migrate object tree for the moment, since
		 * it does not impact the migration on the storage anyway
		 */
		DL_ERROR(rc, DF_RB ": dbtree_destroy failed", DP_RB_MPT(tls));
	}

	/* Snapshot fetch will yield the ULT, let's reprobe before delete  */
	d_iov_set(&tmp_iov, cont_uuid, sizeof(uuid_t));
	rc = dbtree_iter_probe(ih, BTR_PROBE_EQ, DAOS_INTENT_MIGRATION,
			       &tmp_iov, NULL);
	if (rc) {
		D_ASSERT(rc != -DER_NONEXIST);
		D_GOTO(free, rc);
	}

	rc = dbtree_iter_delete(ih, NULL);
	if (rc) {
		DL_ERROR(rc, DF_RB ": dbtree_iter_delete failed", DP_RB_MPT(tls));
		D_GOTO(free, rc);
	}

	/* re-probe the dbtree after delete */
	rc = dbtree_iter_probe(ih, BTR_PROBE_FIRST, DAOS_INTENT_MIGRATION,
			       NULL, NULL);

	if (rc == -DER_NONEXIST) {
		rc = 1; /* empty after delete */
		D_GOTO(free, rc);
	}
free:
	D_ASSERT(dss_ult_execute(cont_fetch_end_ult, &fetch_arg, NULL, NULL, DSS_XS_SYS, 0, 0) ==
		 0);
	if (tls->mpt_status == 0 && rc < 0)
		tls->mpt_status = rc;
	return rc;
}

struct migrate_ult_arg {
	uuid_t		pool_uuid;
	uint32_t	version;
};

static bool
migrate_discard_wait_stop(void *arg)
{
	struct migrate_pool_tls *pool_tls = arg;

	return pool_tls->mpt_fini;
}

static void
migrate_ult(void *arg)
{
	struct migrate_pool_tls	*pool_tls = arg;
	struct ds_pool_child    *pool;
	int                      rc = 0;

	D_ASSERT(pool_tls != NULL);
	pool = pool_tls->mpt_pool;
	/*
	 * Until no discard runs on the rank. Its error is that of the last discard of the
	 * rank, of whatever target: with the preparation protocol what became of the
	 * preparation of this target is asked below, by its round, and the error of another
	 * target does not end this migration.
	 */
	rc = ds_pool_wait_discard(pool->spc_pool, 0,
				  !ds_pool_prep_protocol(pool->spc_pool) /* fail_on_error */,
				  migrate_discard_wait_stop, pool_tls, NULL);
	if (rc != 0) {
		/* a finished migration is not an error */
		if (rc == -DER_SHUTDOWN) {
			/* Stopped, the pool or this execution: nothing was migrated. */
			migrate_incomplete(pool_tls, DS_RB_INC_STOPPING);
			rc = 0;
		} else {
			DL_ERROR(rc, DF_RB ": wait for discard failed", DP_RB_MPT(pool_tls));
		}
		D_GOTO(out, rc);
	}

	/*
	 * The discard above is whatever discard runs on the rank now. What became of the
	 * preparation of this target for the round it is being reintegrated in is asked by
	 * the round: it may have failed before this ULT started.
	 */
	rc = ds_pool_prep_wait_round(pool, migrate_discard_wait_stop, pool_tls);
	if (rc != 0) {
		if (rc == -DER_SHUTDOWN) {
			migrate_incomplete(pool_tls, DS_RB_INC_STOPPING);
			rc = 0;
		} else {
			DL_ERROR(rc, DF_RB ": the target is not prepared for this migration",
				 DP_RB_MPT(pool_tls));
		}
		D_GOTO(out, rc);
	}

	rc =
	    dsc_pool_open(pool_tls->mpt_pool_uuid, pool_tls->mpt_poh_uuid, 0, NULL,
			  pool->spc_pool->sp_map, &pool_tls->mpt_svc_list, &pool_tls->mpt_pool_hdl);
	if (rc) {
		DL_ERROR(rc, DF_RB ": dsc_pool_open failed", DP_RB_MPT(pool_tls));
		D_GOTO(out, rc);
	}

	while (!dbtree_is_empty(pool_tls->mpt_root_hdl) && !pool_tls->mpt_fini) {
		rc = dbtree_iterate(pool_tls->mpt_root_hdl,
				    DAOS_INTENT_PURGE, false,
				    migrate_cont_iter_cb, pool_tls);
		if (rc < 0) {
			DL_ERROR(rc, DF_RB ": dbtree iterate failed", DP_RB_MPT(pool_tls));
			goto out;
		}
	}
out:
	if (pool_tls->mpt_status == 0)
		pool_tls->mpt_status = rc;

	pool_tls->mpt_ult_running = 0;
	migrate_pool_tls_put(pool_tls);
}

/**
 * Init migrate objects tree, so the migrating objects are added to
 * to-be-migrated tree(mpt_root/mpt_root_hdl) first, then moved to
 * migrated tree once it is being migrated. (mpt_migrated_root/
 * mpt_migrated_root_hdl). The incoming objects will check both
 * tree to see if the objects being migrated already.
 */
static int
migrate_try_create_object_tree(struct migrate_pool_tls *tls)
{
	struct umem_attr uma;
	int rc;

	if (daos_handle_is_inval(tls->mpt_root_hdl)) {
		/* migrate tree root init */
		memset(&uma, 0, sizeof(uma));
		uma.uma_id = UMEM_CLASS_VMEM;
		rc = dbtree_create_inplace(DBTREE_CLASS_UV, 0, 4, &uma,
					   &tls->mpt_root,
					   &tls->mpt_root_hdl);
		if (rc != 0) {
			DL_ERROR(rc, DF_RB ": failed to create tree", DP_RB_MPT(tls));
			return rc;
		}
	}

	if (daos_handle_is_inval(tls->mpt_migrated_root_hdl)) {
		/* migrate tree root init */
		memset(&uma, 0, sizeof(uma));
		uma.uma_id = UMEM_CLASS_VMEM;
		rc = dbtree_create_inplace(DBTREE_CLASS_UV, 0, 4, &uma,
					   &tls->mpt_migrated_root,
					   &tls->mpt_migrated_root_hdl);
		if (rc != 0) {
			DL_ERROR(rc, DF_RB ": failed to create migrated tree", DP_RB_MPT(tls));
			return rc;
		}
	}

	return 0;
}

/*
 * Every replica reports an object, and the report which enters the trees first decides how
 * the object is migrated. Count and log a later report which says something else: whether
 * the object is visible, or when it was punched.
 */
static void
migrate_obj_report_conflict(struct migrate_pool_tls *tls, uuid_t co_uuid, daos_unit_oid_t oid,
			    struct migrate_obj_val *first, struct migrate_obj_val *later)
{
	/* Counted as before, the first report is used; see DS_RB_INC_CONFLICT. */
	migrate_incomplete(tls, DS_RB_INC_CONFLICT);
	tls->mpt_report_conflicts++;
	D_CDEBUG(tls->mpt_report_conflicts <= 64, DLOG_INFO, DB_REBUILD,
		 DF_RB ": " DF_UUID "/" DF_UOID " conflict " DF_U64 ": the first report (%s) is "
		       "epoch " DF_X64 " punch " DF_X64
		       " shard %u tgt %u, this one is epoch " DF_X64 " punch " DF_X64
		       " shard %u tgt %u, not used\n",
		 DP_RB_MPT(tls), DP_UUID(co_uuid), DP_UOID(oid), tls->mpt_report_conflicts,
		 first->state == OMS_QUEUED ? "to migrate" : "migrated", first->epoch,
		 first->punched_epoch, first->shard, first->tgt_idx, later->epoch,
		 later->punched_epoch, later->shard, later->tgt_idx);
}

/**
 * Only insert objects if the objects does not exist in both
 * tobe-migrated tree and migrated tree.
 */
static int
migrate_try_obj_insert(struct migrate_pool_tls *tls, uuid_t co_uuid,
		       daos_unit_oid_t oid, daos_epoch_t epoch,
		       daos_epoch_t punched_epoch, unsigned int shard,
		       unsigned int tgt_idx)
{
	struct migrate_obj_val	val;
	struct migrate_obj_val  found;
	enum obj_migrate_arrive arrive;
	daos_handle_t		toh = tls->mpt_root_hdl;
	daos_handle_t           migrated_toh = tls->mpt_migrated_root_hdl;
	int			rc;

	D_ASSERT(daos_handle_is_valid(toh));
	D_ASSERT(daos_handle_is_valid(migrated_toh));

	val.epoch = epoch;
	val.punched_epoch = punched_epoch;
	val.shard = shard;
	val.tgt_idx = tgt_idx;
	val.state         = OMS_QUEUED;
	D_DEBUG(DB_REBUILD,
		DF_RB ": insert migrate " DF_UUID "/" DF_UOID " " DF_U64 "/" DF_U64 "/%d/%d\n",
		DP_RB_MPT(tls), DP_UUID(co_uuid), DP_UOID(oid), epoch, punched_epoch, shard,
		tgt_idx);

	/*
	 * A punch at DAOS_EPOCH_MAX is not the punch of an object: the scan of an older version
	 * reports the upper bound of its view for a covered object. With such a report the
	 * object would get no data later than its last snapshot, so the rebuild is to fail and
	 * be tried again rather than go on.
	 */
	if (punched_epoch == DAOS_EPOCH_MAX) {
		D_ERROR(DF_RB ": " DF_UUID "/" DF_UOID " is reported as punched at DAOS_EPOCH_MAX, "
			      "by an engine of an older version: refused\n",
			DP_RB_MPT(tls), DP_UUID(co_uuid), DP_UOID(oid));
		return -DER_STALE;
	}

	/* Queued only if it is neither in the queue nor in its slot. */
	rc = obj_slot_arrive(toh, migrated_toh, co_uuid, oid, &val, &found, &arrive);
	if (rc == -DER_EXIST) {
		D_DEBUG(DB_REBUILD, DF_RB ": " DF_UUID "/" DF_UOID " no insert needed: %d\n",
			DP_RB_MPT(tls), DP_UUID(co_uuid), DP_UOID(oid), arrive);
		if (arrive == OMA_DUP_CONFLICT)
			migrate_obj_report_conflict(tls, co_uuid, oid, &found, &val);
	}

	return rc;
}

struct ds_pool_migrate_arg {
	uuid_t          pma_pool_uuid;
	struct ds_pool *pma_pool;
	uint32_t        pma_rebuild_ver;
	uint32_t        pma_generation;
	uint64_t        pma_leader_term;
	/* the execution the request was let in for, see ds_rebuild_exec_hold() */
	void           *pma_exec;
	daos_prop_t    *pma_prop;
	int             pma_tgt_id;
	uint8_t         pma_tgt_status;
	uint32_t        pma_tgt_in_ver;
	bool            pma_no_iv;
};

static int
ds_migrate_end_ult(void *arg)
{
	struct ds_pool_migrate_arg *pool_arg = (struct ds_pool_migrate_arg *)arg;

	ds_rebuild_exec_put(pool_arg->pma_exec);
	ds_pool_put(pool_arg->pma_pool);
	if (pool_arg->pma_prop)
		daos_prop_free(pool_arg->pma_prop);
	return 0;
}

static int
ds_migrate_prepare_ult(void *arg)
{
	int                         rc;
	struct ds_pool_migrate_arg *pool_arg = (struct ds_pool_migrate_arg *)arg;
	struct pool_target         *tgts;

	rc = ds_pool_lookup(pool_arg->pma_pool_uuid, &pool_arg->pma_pool);
	if (rc != 0) {
		if (rc == -DER_SHUTDOWN) {
			D_DEBUG(DB_REBUILD, DF_UUID " pool service is stopping.\n",
				DP_UUID(pool_arg->pma_pool_uuid));
			/* Replied as a success, and nothing of the request is migrated. */
			ds_rebuild_incomplete(pool_arg->pma_pool_uuid, pool_arg->pma_rebuild_ver,
					      pool_arg->pma_generation, DS_RB_INC_STOPPING);
			rc = 0;
		} else {
			D_DEBUG(DB_REBUILD, DF_UUID " pool service is not started yet. " DF_RC "\n",
				DP_UUID(pool_arg->pma_pool_uuid), DP_RC(rc));
			rc = -DER_AGAIN;
		}
		return rc;
	}

	/*
	 * Let in only for the execution it is of, which is held from here until the caller
	 * has queued what the request brought, see ds_migrate_end_ult().
	 */
	rc = ds_rebuild_exec_hold(pool_arg->pma_pool, pool_arg->pma_rebuild_ver,
				  pool_arg->pma_generation, pool_arg->pma_leader_term,
				  &pool_arg->pma_exec);
	if (rc != 0)
		D_GOTO(out, rc);

	if (DAOS_FAIL_CHECK(DAOS_REBUILD_ENQ_HOLD)) {
		D_INFO(DF_UUID ": a migration request of version %u is held after it was let in\n",
		       DP_UUID(pool_arg->pma_pool_uuid), pool_arg->pma_rebuild_ver);
		while (daos_fail_value_get() == 1)
			dss_sleep(500);
		D_INFO(DF_UUID ": the migration request of version %u goes on\n",
		       DP_UUID(pool_arg->pma_pool_uuid), pool_arg->pma_rebuild_ver);
	}

	if (pool_arg->pma_no_iv)
		D_GOTO(out, rc = 0);

	D_ALLOC_PTR(pool_arg->pma_prop);
	if (pool_arg->pma_prop == NULL)
		D_GOTO(out, rc = -DER_NOMEM);

	rc = ds_pool_iv_prop_fetch(pool_arg->pma_pool, pool_arg->pma_prop);
	if (rc)
		D_GOTO(out, rc);

	rc = pool_map_find_target_by_rank_idx(pool_arg->pma_pool->sp_map, dss_self_rank(), -1,
					      &tgts);
	D_ASSERT(rc == dss_tgt_nr);
	pool_arg->pma_tgt_status = tgts[pool_arg->pma_tgt_id].ta_comp.co_status;
	pool_arg->pma_tgt_in_ver = tgts[pool_arg->pma_tgt_id].ta_comp.co_in_ver;
	rc                   = 0;
out:
	return rc;
}

int
ds_migrate_object(uuid_t pool_uuid, uuid_t po_hdl, uuid_t co_hdl, uuid_t co_uuid, uint32_t version,
		  unsigned int generation, uint64_t max_eph, uint32_t opc, daos_unit_oid_t *oids,
		  daos_epoch_t *epochs, daos_epoch_t *punched_epochs, unsigned int *shards,
		  uint32_t count, unsigned int tgt_idx, uint32_t new_layout_ver,
		  uint64_t leader_term)
{
	struct migrate_pool_tls   *tls = NULL;
	int                        i;
	int                        rc;
	d_rank_list_t             *svc_list = NULL;
	struct daos_prop_entry    *entry;
	struct ds_pool_migrate_arg arg    = {0};
	uint32_t                   tgt_id = dss_get_module_info()->dmi_tgt_id;

	tls = migrate_pool_tls_lookup(pool_uuid, version, generation);
	if (tls)
		arg.pma_no_iv = true;

	uuid_copy(arg.pma_pool_uuid, pool_uuid);
	arg.pma_rebuild_ver = version;
	arg.pma_tgt_id      = tgt_id;
	arg.pma_generation  = generation;
	arg.pma_leader_term = leader_term;
	rc = dss_ult_execute(ds_migrate_prepare_ult, &arg, NULL, NULL, DSS_XS_SYS, 0,
			     MIGRATE_STACK_SIZE);
	if (rc || arg.pma_pool == NULL)
		D_GOTO(out, rc);

	if (tls)
		goto skip_create;

	entry = daos_prop_entry_get(arg.pma_prop, DAOS_PROP_PO_SVC_LIST);
	D_ASSERT(entry != NULL);
	svc_list = (d_rank_list_t *)entry->dpe_val_ptr;

	/* prepare might yield */
	tls = migrate_pool_tls_lookup(pool_uuid, version, generation);
	if (tls) {
		goto skip_create;
	}

	atomic_fetch_add(&arg.pma_pool->sp_rebuilding, 1);

	rc = migrate_pool_tls_create(pool_uuid, version, generation, po_hdl, co_hdl, max_eph,
				     new_layout_ver, opc, &tls, svc_list, arg.pma_tgt_status,
				     arg.pma_tgt_in_ver);
	if (rc != 0) {
		/*
		 * No migration state was added, so ds_migrate_stop() does not find it: take
		 * the reference of sp_rebuilding back here, or the pool stays as "rebuilding"
		 * on this engine. Only for this failure, the later ones have the state.
		 */
		atomic_fetch_sub(&arg.pma_pool->sp_rebuilding, 1);
		D_GOTO(out, rc);
	}
skip_create:
	if (tls->mpt_fini)
		D_GOTO(out, rc = migrate_pool_tls_get_status(tls));

	rc = migrate_try_create_object_tree(tls);
	if (rc)
		D_GOTO(out, rc);

	/* Insert these oids/conts into the local tree */
	for (i = 0; i < count; i++) {
		/* firstly insert/check rebuilt tree */
		rc = migrate_try_obj_insert(tls, co_uuid, oids[i], epochs[i], punched_epochs[i],
					    shards[i], tgt_idx);
		if (rc == -DER_EXIST) {
			D_DEBUG(DB_TRACE, DF_RB ": " DF_UOID "/" DF_UUID "exists.\n",
				DP_RB_MPT(tls), DP_UOID(oids[i]), DP_UUID(co_uuid));
			rc = 0;
			continue;
		} else if (rc < 0) {
			DL_ERROR(rc, DF_RB ": " DF_UOID "/" DF_U64 "/" DF_UUID "/%u insert failed",
				 DP_RB_MPT(tls), DP_UOID(oids[i]), epochs[i], DP_UUID(co_uuid),
				 shards[i]);
			break;
		}
	}
	if (rc < 0)
		D_GOTO(out, rc);

	if (tls->mpt_ult_running)
		D_GOTO(out, rc);

	/* Check and create task to iterate the to-be-rebuilt tree */
	tls->mpt_ult_running = 1;
	migrate_pool_tls_get(tls);
	rc = dss_ult_create(migrate_ult, tls, DSS_XS_SELF, 0, MIGRATE_STACK_SIZE, NULL);
	if (rc) {
		DL_ERROR(rc, DF_RB ": create migrate ULT failed", DP_RB_MPT(tls));
		tls->mpt_ult_running = 0;
		migrate_pool_tls_put(tls);
	}

out:
	migrate_pool_tls_put(tls);
	if (arg.pma_pool)
		D_ASSERT(dss_ult_execute(ds_migrate_end_ult, &arg, NULL, NULL, DSS_XS_SYS, 0, 0) ==
			 0);
	return rc;
}

/* Got the object list to migrate objects from remote target to
 * this target.
 */
void
ds_obj_migrate_handler(crt_rpc_t *rpc)
{
	struct obj_migrate_in	*migrate_in;
	struct obj_migrate_out	*migrate_out;
	daos_unit_oid_t		*oids;
	unsigned int		oids_count;
	daos_epoch_t		*ephs;
	daos_epoch_t		*punched_ephs;
	unsigned int		ephs_count;
	uint32_t		*shards;
	unsigned int		shards_count;
	uuid_t			po_uuid;
	uuid_t			po_hdl_uuid;
	uuid_t			co_uuid;
	uuid_t                   co_hdl_uuid;
	uint64_t                 term = 0;
	int			rc;

	migrate_in = crt_req_get(rpc);
	if (opc_get(rpc->cr_opc) == DAOS_OBJ_RPC_MIGRATE_TERM) {
		term = ((struct obj_migrate_term_in *)migrate_in)->om_term;
		if (DAOS_FAIL_CHECK(DAOS_REBUILD_OPC_UNREG) && daos_fail_value_get() == 2)
			D_GOTO(out, rc = -DER_UNREG);
		if (term == 0) {
			D_ERROR(DF_RB ": no leader term\n", DP_RB_OMI(migrate_in));
			D_GOTO(out, rc = -DER_INVAL);
		}
	}
	oids = migrate_in->om_oids.ca_arrays;
	oids_count = migrate_in->om_oids.ca_count;
	ephs = migrate_in->om_ephs.ca_arrays;
	punched_ephs = migrate_in->om_punched_ephs.ca_arrays;
	ephs_count = migrate_in->om_ephs.ca_count;
	shards = migrate_in->om_shards.ca_arrays;
	shards_count = migrate_in->om_shards.ca_count;

	if (oids_count == 0 || shards_count == 0 || ephs_count == 0 ||
	    oids_count != shards_count || oids_count != ephs_count) {
		D_ERROR(DF_RB ": oids %u shards %u ephs %d\n", DP_RB_OMI(migrate_in), oids_count,
			shards_count, ephs_count);
		D_GOTO(out, rc = -DER_INVAL);
	}

	if (migrate_in->om_tgt_idx >= dss_tgt_nr) {
		D_ERROR(DF_RB " wrong tgt idx %d\n", DP_RB_OMI(migrate_in), migrate_in->om_tgt_idx);
		D_GOTO(out, rc = -DER_INVAL);
	}

	uuid_copy(co_uuid, migrate_in->om_cont_uuid);
	uuid_copy(co_hdl_uuid, migrate_in->om_coh_uuid);
	uuid_copy(po_uuid, migrate_in->om_pool_uuid);
	uuid_copy(po_hdl_uuid, migrate_in->om_poh_uuid);

	rc = ds_migrate_object(po_uuid, po_hdl_uuid, co_hdl_uuid, co_uuid, migrate_in->om_version,
			       migrate_in->om_generation, migrate_in->om_max_eph,
			       migrate_in->om_opc, oids, ephs, punched_ephs, shards, oids_count,
			       migrate_in->om_tgt_idx, migrate_in->om_new_layout_ver, term);
out:
	migrate_out = crt_reply_get(rpc);
	migrate_out->om_status = rc;
	dss_rpc_reply(rpc, DAOS_REBUILD_DROP_OBJ);
}

struct migrate_query_arg {
	uuid_t				pool_uuid;
	ABT_mutex                       status_lock;
	struct ds_migrate_status	dms;
	uint32_t			version;
	uint32_t			total_ult_cnt;
	uint32_t			generation;
	uint32_t                        ult_running;
	daos_rebuild_opc_t		rebuild_op;
	uint32_t                        res_watchdog : 1;
};

#define MIGR_STALL_LOG_INTERVAL 120 /* log at most once per 120 s */
#define MIGR_STALL_DETECT_SECS  60  /* declare stall after 60 s without progress */

static bool
migr_tls_trigger_watchdog(struct migrate_pool_tls *tls)
{
	uint64_t now    = daos_gettime_coarse();
	int      tgt_id = dss_get_module_info()->dmi_tgt_id;

	if (tls->mpt_obj_count == 0) { /* no activity */
		tls->mpt_last_progress_ts = now;
		return false;
	}

	/* made some progress */
	if (tls->mpt_obj_count != tls->mpt_last_progress_obj_count ||
	    tls->mpt_rec_count != tls->mpt_last_progress_rec_count) {
		tls->mpt_last_progress_obj_count = tls->mpt_obj_count;
		tls->mpt_last_progress_rec_count = tls->mpt_rec_count;
		tls->mpt_last_progress_ts        = now;
		return false;
	}

	/* no progress, but wait a little longer */
	if (now - tls->mpt_last_progress_ts < MIGR_STALL_DETECT_SECS ||
	    now < migr_res_wd_since + MIGR_STALL_LOG_INTERVAL)
		return false;

	/* If no objects are currently being migrated, there is no need to bump it */
	if (tls->mpt_tgt_obj_ult_cnt == 0 && tls->mpt_tgt_dkey_ult_cnt == 0 &&
	    tls->mpt_inflight_size == 0)
		return false;

	/* time to trigger watchdog */
	D_WARN(DF_RB " TLS res watchdog: tgt=%d no progress for %lu secs (obj/rec both frozen),"
		     " obj_ults=%u key_ults=%u inflight_size=" DF_U64 " obj_count=" DF_U64
		     " rec_count=" DF_U64 "\n",
	       DP_RB_MPT(tls), tgt_id, now - tls->mpt_last_progress_ts, tls->mpt_tgt_obj_ult_cnt,
	       tls->mpt_tgt_dkey_ult_cnt, tls->mpt_inflight_size, tls->mpt_obj_count,
	       tls->mpt_rec_count);
	return true;
}

static void
migr_res_watchdog(void)
{
	uint64_t now;
	int      i;
	int      j;

	now = daos_gettime_coarse();
	D_WARN("Rebuild resource watchdog warning:\n");
	for (i = 0; i < MIGR_MAX; i++) {
		struct migr_res_manager *rmg = &migr_res_managers[i];
		struct migr_resource    *res;
		struct migr_res_waiter  *waiter;

		D_WARN("resource=%s (%s)\n", rmg->rmg_name, rmg->rmg_bkt_tname);
		for (j = 0; j < rmg->rmg_bkt_nr; j++) {
			res = &rmg->rmg_res_buckets[j];

			ABT_mutex_lock(res->res_mutex);
			if (d_list_empty(&res->res_waitq)) {
				D_WARN(" bucket=%d: limit=" DF_U64 ", used=" DF_U64
				       ", waiter=<NULL>\n",
				       j, res->res_limit, res->res_used);
				ABT_mutex_unlock(res->res_mutex);
				continue;
			}

			waiter = d_list_entry(res->res_waitq.next, struct migr_res_waiter, rw_link);
			D_WARN(" bucket=%d: limit=" DF_U64 ", used=" DF_U64 ", waters=%d,"
			       " head=(RB=" DF_RB ", units=" DF_U64 ", waited=" DF_U64 ")\n",
			       j, res->res_limit, res->res_used, res->res_waiters,
			       DP_RB_MPT(waiter->rw_tls), waiter->rw_units,
			       now - waiter->rw_wait_since);
			ABT_mutex_unlock(res->res_mutex);
		}
	}
	migr_res_wd_since = now;
}

static int
migrate_check_one(void *data)
{
	struct migrate_query_arg        *arg = data;
	struct migrate_pool_tls		*tls;
	uint32_t                         ult_cnt;

	tls = migrate_pool_tls_lookup(arg->pool_uuid, arg->version, arg->generation);
	if (tls == NULL)
		return 0;

	ult_cnt = tls->mpt_tgt_obj_ult_cnt + tls->mpt_tgt_dkey_ult_cnt;

	ABT_mutex_lock(arg->status_lock);

	arg->dms.dm_rec_count += tls->mpt_rec_count;
	arg->dms.dm_obj_count += tls->mpt_obj_count;
	arg->dms.dm_total_size += tls->mpt_size;
	if (arg->dms.dm_status == 0)
		arg->dms.dm_status = tls->mpt_status;
	arg->total_ult_cnt += ult_cnt;
	arg->ult_running += tls->mpt_ult_running;
	if (migr_tls_trigger_watchdog(tls))
		arg->res_watchdog = true;

	ABT_mutex_unlock(arg->status_lock);

	D_DEBUG(DB_REBUILD,
		DF_RB " status %d/%d/ ult %u/%u rec/obj/size " DF_U64 "/" DF_U64 "/" DF_U64 "\n",
		DP_RB_MQA(arg), tls->mpt_status, arg->dms.dm_status, tls->mpt_tgt_obj_ult_cnt,
		tls->mpt_tgt_dkey_ult_cnt, tls->mpt_rec_count, tls->mpt_obj_count, tls->mpt_size);

	migrate_pool_tls_put(tls);
	return 0;
}

int
ds_migrate_query_status(uuid_t pool_uuid, uint32_t ver, unsigned int generation, int op,
			bool gl_scan_done, struct ds_migrate_status *dms)
{
	struct migrate_query_arg        arg = {0};
	int				rc;

	uuid_copy(arg.pool_uuid, pool_uuid);
	arg.version = ver;
	arg.generation = generation;
	arg.rebuild_op = op;
	rc = ABT_mutex_create(&arg.status_lock);
	if (rc != ABT_SUCCESS)
		D_GOTO(out, rc);

	rc = ds_pool_thread_collective(pool_uuid, PO_COMP_ST_NEW | PO_COMP_ST_DOWN |
				       PO_COMP_ST_DOWNOUT, migrate_check_one, &arg, 0);
	if (rc)
		D_GOTO(out, rc);

	if (arg.res_watchdog)
		migr_res_watchdog();

	if (!gl_scan_done || arg.total_ult_cnt > 0 || arg.ult_running)
		arg.dms.dm_migrating = 1;
	else
		arg.dms.dm_migrating = 0;

	if (dms != NULL)
		*dms = arg.dms;

	D_DEBUG(DB_REBUILD,
		DF_RB " migrating=%s, obj_count=" DF_U64 ", rec_count=" DF_U64 ", size=" DF_U64
		      " ult_cnt %u, mpt_ult_running %d, status %d\n",
		DP_RB_MQA(&arg), arg.dms.dm_migrating ? "yes" : "no", arg.dms.dm_obj_count,
		arg.dms.dm_rec_count, arg.dms.dm_total_size, arg.total_ult_cnt, arg.ult_running,
		arg.dms.dm_status);

out:
	ABT_mutex_free(&arg.status_lock);
	return rc;
}

/**
 * send the object to the new target to Migrate there (@tgt_id).
 *
 * param pool [in]		ds_pool of the pool.
 * param pool_hdl_uuid [in]	pool_handle uuid.
 * param cont_uuid [in]		container uuid.
 * param cont_hdl_uuid [in]	container handle uuid.
 * param tgt_id [in]		target id where the data to be migrated.
 * param version [in]		rebuild version.
 * param generation [in]	rebuild generation.
 * param max_eph [in]		maxim epoch of the migration.
 * param max_eph [in]		maxim epoch of the migration.
 * param max_eph [in]		maxim epoch of the migration.
 * param oids [in]		array of the objects to be migrated.
 * param ephs [in]		epoch of the objects.
 * param punched_ephs [in]	punched_epoch of objects.
 * param shards [in]		it can be NULL, otherwise it indicates
 *				the source shard of the migration, so it
 *				is only used for replicate objects.
 * param cnt [in]		count of objects.
 * param new_layout_ver [in]	new layout version during upgrade.
 * param migrate_opc [in]	operation which cause the migration.
 *
 * return			0 if it succeeds, otherwise errno.
 */
int
ds_object_migrate_send(struct ds_pool *pool, uuid_t pool_hdl_uuid, uuid_t cont_hdl_uuid,
		       uuid_t cont_uuid, int tgt_id, uint32_t version, unsigned int generation,
		       uint64_t max_eph, daos_unit_oid_t *oids, daos_epoch_t *ephs,
		       daos_epoch_t *punched_ephs, unsigned int *shards, int cnt,
		       uint32_t new_layout_ver, uint32_t migrate_opc, uint64_t leader_term,
		       uint64_t *enqueue_id, uint32_t *max_delay)
{
	struct obj_migrate_in	*migrate_in = NULL;
	struct obj_migrate_out	*migrate_out = NULL;
	struct pool_target	*target;
	crt_endpoint_t		tgt_ep = {0};
	crt_opcode_t		opcode;
	unsigned int		index;
	crt_rpc_t		*rpc;
	int			rc;
	uint32_t		rpc_timeout = 0;
	uint8_t                  rpc_ver;
	/* With a term: of an execution of its own, which an engine must know to take it. */
	bool                     with_term = leader_term != 0;

	rc = ds_obj_rpc_protocol(&rpc_ver);
	if (rc)
		return rc;
	if (DAOS_FAIL_CHECK(DAOS_REBUILD_MIGRATE_TERM)) {
		if (daos_fail_value_get() == 1)
			leader_term = 0;
		else if (daos_fail_value_get() == 2)
			with_term = false;
		else
			leader_term++;
	}

	ABT_rwlock_rdlock(pool->sp_lock);
	rc = pool_map_find_target(pool->sp_map, tgt_id, &target);
	if (rc != 1 || (target->ta_comp.co_status != PO_COMP_ST_UPIN
			&& target->ta_comp.co_status != PO_COMP_ST_UP
			&& target->ta_comp.co_status != PO_COMP_ST_NEW)) {
		/* Remote target has failed, no need retry, but not
		 * report failure as well and next rebuild will handle
		 * it anyway.
		 */
		ABT_rwlock_unlock(pool->sp_lock);
		D_DEBUG(DB_TRACE, "Can not find tgt %d or target is down %d\n",
			tgt_id, target->ta_comp.co_status);
		return -DER_NONEXIST;
	}

	tgt_ep.ep_rank = target->ta_comp.co_rank;
	index = target->ta_comp.co_index;
	ABT_rwlock_unlock(pool->sp_lock);
	tgt_ep.ep_tag = daos_rpc_tag(DAOS_REQ_TGT, index);
	opcode = DAOS_RPC_OPCODE(with_term ? DAOS_OBJ_RPC_MIGRATE_TERM : DAOS_OBJ_RPC_MIGRATE,
				 DAOS_OBJ_MODULE, rpc_ver);
	rc = crt_req_create(dss_get_module_info()->dmi_ctx, &tgt_ep, opcode,
			    &rpc);
	if (rc) {
		D_ERROR("crt_req_create failed: "DF_RC"\n", DP_RC(rc));
		D_GOTO(out, rc);
	}

	migrate_in = crt_req_get(rpc);
	uuid_copy(migrate_in->om_pool_uuid, pool->sp_uuid);
	uuid_copy(migrate_in->om_poh_uuid, pool_hdl_uuid);
	uuid_copy(migrate_in->om_cont_uuid, cont_uuid);
	uuid_copy(migrate_in->om_coh_uuid, cont_hdl_uuid);
	migrate_in->om_version = version;
	migrate_in->om_generation = generation;
	migrate_in->om_max_eph = max_eph,
	migrate_in->om_tgt_idx = index;
	migrate_in->om_new_layout_ver = new_layout_ver;
	migrate_in->om_opc = migrate_opc;
	if (with_term)
		((struct obj_migrate_term_in *)migrate_in)->om_term = leader_term;

	migrate_in->om_oids.ca_arrays = oids;
	migrate_in->om_oids.ca_count = cnt;
	migrate_in->om_ephs.ca_arrays = ephs;
	migrate_in->om_ephs.ca_count = cnt;
	migrate_in->om_punched_ephs.ca_arrays = punched_ephs;
	migrate_in->om_punched_ephs.ca_count = cnt;
	migrate_in->om_comm_in.req_in_enqueue_id = *enqueue_id;
	crt_req_get_timeout(rpc, &rpc_timeout);

	if (shards) {
		migrate_in->om_shards.ca_arrays = shards;
		migrate_in->om_shards.ca_count = cnt;
	}
	rc = dss_rpc_send(rpc);
	if (rc) {
		D_ERROR("dss_rpc_send failed: "DF_RC"\n", DP_RC(rc));
		D_GOTO(out, rc);
	}

	migrate_out = crt_reply_get(rpc);
	rc = migrate_out->om_status;
	if (rc == -DER_OVERLOAD_RETRY) {
		*enqueue_id = migrate_out->om_comm_out.req_out_enqueue_id;
		*max_delay = rpc_timeout;
	}
out:
	D_DEBUG(DB_REBUILD, DF_RB ": rc=%d\n", DP_RB_OMI(migrate_in), rc);
	if (rpc)
		crt_req_decref(rpc);

	return rc;
}

static int
migr_res_init(struct migr_res_manager *rmg, int bkt, uint64_t limit)
{
	struct migr_resource *res = &rmg->rmg_res_buckets[bkt];
	int rc;

	memset(res, 0, sizeof(*res));
	D_INIT_LIST_HEAD(&res->res_waitq);
	res->res_rmg   = rmg;
	res->res_bkt   = bkt;
	res->res_limit = limit;
	rc             = ABT_mutex_create(&res->res_mutex);

	return (rc != ABT_SUCCESS) ? dss_abterr2der(rc) : 0;
}

static void
migr_res_fini(struct migr_resource *res)
{
	D_ASSERT(!res->res_rmg || d_list_empty(&res->res_waitq)); /* unset or drained */
	if (res->res_mutex)
		ABT_mutex_free(&res->res_mutex);
}

static void
migr_res_wakeup_pool(uuid_t pool_uuid)
{
	int i;
	int j;

	for (i = 0; i < MIGR_MAX; i++) {
		struct migr_res_manager *rmg = &migr_res_managers[i];

		/* on behalf of all target xstreams, wakeup ULTs for shared resources. */
		for (j = 0; j < rmg->rmg_bkt_nr; j++) {
			struct migr_resource *res = &rmg->rmg_res_buckets[j];

			/* locking is required by shared resource */
			ABT_mutex_lock(res->res_mutex);
			migr_res_wakeup(res, -1ULL, pool_uuid);
			ABT_mutex_unlock(res->res_mutex);
		}
	}
}

static int
migr_rmg_init(int type, uint64_t units)
{
	struct migr_res_manager *rmg;
	char                    *name;
	int                      bkt_nr;
	int                      i;
	int                      rc;

	if (type == MIGR_OBJ) {
		name = "OBJ";
	} else if (type == MIGR_KEY) {
		name = "KEY";
	} else if (type == MIGR_DATA) {
		name = "DATA";
	} else if (type == MIGR_HULK) {
		name = "HULK";
	} else {
		name = "UNKNOWN";
		D_GOTO(failed, rc = -DER_INVAL);
	}
	bkt_nr = (type == MIGR_HULK) ? 1 : migr_res_buckets;

	rmg               = &migr_res_managers[type];
	rmg->rmg_res_type = type;
	rmg->rmg_name     = name;
	rmg->rmg_bkt_nr   = bkt_nr;
	rmg->rmg_bkt_size = dss_tgt_nr / bkt_nr;
	if (dss_tgt_nr % bkt_nr == 0) {
		rmg->rmg_bkt_type  = MIGR_BUCKET_MAP;
		rmg->rmg_bkt_tname = "map";
	} else {
		rmg->rmg_bkt_type  = MIGR_BUCKET_ROTATE;
		rmg->rmg_bkt_tname = "rotate";
	}

	D_ALLOC(rmg->rmg_res_buckets, bkt_nr * sizeof(*rmg->rmg_res_buckets));
	if (!rmg->rmg_res_buckets)
		D_GOTO(failed, rc = -DER_NOMEM);

	for (i = 0; i < bkt_nr; i++) {
		rc = migr_res_init(rmg, i, units / bkt_nr);
		if (rc)
			D_GOTO(failed, rc);
	}
	return 0;
failed:
	D_ERROR("Failed to initialize resource %s, error=%d\n", name, rc);
	return rc;
}

static void
migr_rmg_fini(int type)
{
	struct migr_res_manager *rmg;
	int                      i;

	rmg = &migr_res_managers[type];
	if (!rmg->rmg_res_buckets)
		return;

	for (i = 0; i < rmg->rmg_bkt_nr; i++)
		migr_res_fini(&rmg->rmg_res_buckets[i]);
	D_FREE(rmg->rmg_res_buckets);
	memset(rmg, 0, sizeof(*rmg));
}

int
obj_migrate_init(void)
{
	uint32_t obj_units = MIGR_OBJ_CONCUR_DEF;
	uint32_t key_units = MIGR_KEY_CONCUR_DEF;
	uint64_t data_mb   = MIGR_DATA_MB_DEF;
	uint32_t hulk_inf  = MIGR_HULK_INF_DEF;
	int      rc;

	uuid_clear(migr_uuid_null);

	rc = d_getenv_uint(MIGRATE_RES_BUCKETS_ENV, &migr_res_buckets);
	if (rc == 0) {
		if (migr_res_buckets < MIGR_RES_BKT_MIN)
			migr_res_buckets = MIGR_RES_BKT_MIN;
		if (migr_res_buckets > MIGR_RES_BKT_MAX)
			migr_res_buckets = MIGR_RES_BKT_MAX;
	}
	D_ASSERT(dss_tgt_nr > 0);
	if (migr_res_buckets > dss_tgt_nr)
		migr_res_buckets = dss_tgt_nr;

	rc = d_getenv_uint(MIGRATE_OBJ_CONCUR_ENV, &obj_units);
	if (rc == 0) {
		if (obj_units < MIGR_OBJ_CONCUR_MIN)
			obj_units = MIGR_OBJ_CONCUR_MIN;
		if (obj_units > MIGR_OBJ_CONCUR_MAX)
			obj_units = MIGR_OBJ_CONCUR_MAX;
	}
	rc = migr_rmg_init(MIGR_OBJ, obj_units);
	if (rc)
		D_GOTO(out, rc);

	rc = d_getenv_uint(MIGRATE_KEY_CONCUR_ENV, &key_units);
	if (rc == 0) {
		if (key_units < MIGR_KEY_CONCUR_MIN)
			key_units = MIGR_KEY_CONCUR_MIN;
		if (key_units > MIGR_KEY_CONCUR_MAX)
			key_units = MIGR_KEY_CONCUR_MAX;
	}
	rc = migr_rmg_init(MIGR_KEY, key_units);
	if (rc)
		D_GOTO(out, rc);

	data_mb = MIGR_DATA_MB_DEF;
	rc      = d_getenv_uint64_t(MIGRATE_DATA_MB_ENV, &data_mb);
	if (rc == 0) {
		if (data_mb < MIGR_DATA_MB_MIN)
			data_mb = MIGR_DATA_MB_MIN;
		if (data_mb > MIGR_DATA_MB_MAX)
			data_mb = MIGR_DATA_MB_MAX;
	}
	rc = migr_rmg_init(MIGR_DATA, (data_mb << 20)); /* convert MiB into bytes */
	if (rc)
		D_GOTO(out, rc);

	rc = d_getenv_uint(MIGRATE_HULK_INF_ENV, &hulk_inf);
	if (rc == 0) {
		/* NB: can be zero */
		if (hulk_inf > MIGR_HULK_INF_MAX)
			hulk_inf = MIGR_HULK_INF_MAX;
	}
	rc = migr_rmg_init(MIGR_HULK, hulk_inf);
	if (rc)
		D_GOTO(out, rc);

	return 0;
out:
	obj_migrate_fini();
	return rc;
}

void
obj_migrate_fini(void)
{
	int i;

	for (i = 0; i < MIGR_MAX; i++)
		migr_rmg_fini(i);
}
