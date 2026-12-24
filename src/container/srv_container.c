/*
 * (C) Copyright 2016-2024 Intel Corporation.
 * (C) Copyright 2025-2026 Hewlett Packard Enterprise Development LP
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
/**
 * \file
 *
 * ds_cont: Container Operations
 *
 * This file contains the server API methods and the RPC handlers that are both
 * related container metadata.
 */

#define D_LOGFAC DD_FAC(container)

#include <daos_srv/container.h>

#include <daos_api.h>	/* for daos_prop_alloc/_free() */
#include <daos/rpc.h>
#include <daos/pool.h>
#include <daos_srv/pool.h>
#include <daos_srv/rdb.h>
#include <daos_srv/vos.h>
#include <daos_srv/security.h>
#include "rpc.h"
#include "srv_internal.h"
#include "srv_layout.h"
#include <gurt/telemetry_common.h>
#include <gurt/telemetry_producer.h>

#define DAOS_POOL_GLOBAL_VERSION_WITH_CONT_MDTIMES 2
#define DAOS_POOL_GLOBAL_VERSION_WITH_CONT_NHANDLES 2
#define DAOS_POOL_GLOBAL_VERSION_WITH_CONT_EX_EVICT 2
#define DAOS_POOL_GLOBAL_VERSION_WITH_OIT_OID_KVS 2

static int
cont_prop_read(struct rdb_tx *tx, struct cont *cont, uint64_t bits,
	       daos_prop_t **prop_out, bool ignore_not_set);

/** Container Property knowledge */

/**
 * This function verifies that the container meets it's redundancy requirements
 * based on the current pool map. The redundancy requirement is measured
 * checking a domain level and counting how many downstream failures it has.
 * if there are more failures for that domain type then allowed restrict
 * container opening.
 *
 * \param[in] pmap      The pool map referenced by the container.
 * \param[in] props     The container properties, used to get redundancy factor
 *                      and level.
 *
 * \return	0 if the container meets the requirements, negative error code
 *		if it does not.
 * XXX: obsoleted, to be removed later.
 */
int
cont_verify_redun_req(struct pool_map *pmap, daos_prop_t *props)
{
	int		num_failed;
	int		num_allowed_failures;
	int		redun_fac = daos_cont_prop2redunfac(props);
	uint32_t	redun_lvl = daos_cont_prop2redunlvl(props);
	int		rc = 0;

	rc = pool_map_get_failed_cnt(pmap, redun_lvl);
	if (rc < 0)
		return rc;

	/**
	 * A pool with a redundancy factor of n can have at most n failures
	 * before pool_open fails and an error is reported.
	 */
	num_failed = rc;
	num_allowed_failures = daos_cont_rf2allowedfailures(redun_fac);
	if (num_allowed_failures < 0)
		return num_allowed_failures;

	if (num_allowed_failures >= num_failed)
		return 0;

	D_ERROR("Domain contains %d failed components, allows at most %d\n", num_failed,
		num_allowed_failures);
	return -DER_INVAL;
}

static int
cont_destroyer_init(struct cont_destroyer *destroyer)
{
	int rc;

	D_INIT_LIST_HEAD(&destroyer->csd_idle);
	D_INIT_LIST_HEAD(&destroyer->csd_bcasting);
	D_INIT_LIST_HEAD(&destroyer->csd_bcasted);
	destroyer->csd_ult      = ABT_THREAD_NULL;
	destroyer->csd_inflight = 0;
	destroyer->csd_stop     = false;

	rc = ABT_mutex_create(&destroyer->csd_mutex);
	if (rc != ABT_SUCCESS) {
		D_ERROR("failed to create csd_mutex: %d\n", rc);
		return dss_abterr2der(rc);
	}

	rc = ABT_cond_create(&destroyer->csd_cond);
	if (rc != ABT_SUCCESS) {
		D_ERROR("failed to create csd_cond: %d\n", rc);
		ABT_mutex_free(&destroyer->csd_mutex);
		return dss_abterr2der(rc);
	}

	return 0;
}

static void
cont_destroyer_fini(struct cont_destroyer *destroyer)
{
	ABT_cond_free(&destroyer->csd_cond);
	ABT_mutex_free(&destroyer->csd_mutex);
}

static inline struct cont_track_eph_leader *
eph_ldr_hlink2ptr(d_list_t *hlink)
{
	return container_of(hlink, struct cont_track_eph_leader, cte_hlink);
}

static bool
eph_ldr_ht_cmp_keys(struct d_hash_table *ht, d_list_t *hlink, const void *key, unsigned int ksize)
{
	struct cont_track_eph_leader *eph_ldr = eph_ldr_hlink2ptr(hlink);

	D_ASSERT(ksize == sizeof(uuid_t));
	return uuid_compare(eph_ldr->cte_cont_uuid, key) == 0;
}

/* The records are owned by cont_svc::cs_cont_ephs_leader_list, no refcount in the hash table. */
static d_hash_table_ops_t eph_ldr_hops = {
    .hop_key_cmp = eph_ldr_ht_cmp_keys,
};

#define EPH_LDR_HT_BITS 12

static int
cont_svc_init(struct cont_svc *svc, const uuid_t pool_uuid, uint64_t id,
	      struct ds_rsvc *rsvc)
{
	int rc;

	uuid_copy(svc->cs_pool_uuid, pool_uuid);
	svc->cs_id = id;
	svc->cs_rsvc = rsvc;

	rc = ABT_rwlock_create(&svc->cs_lock);
	if (rc != ABT_SUCCESS) {
		D_ERROR("failed to create cs_lock: %d\n", rc);
		D_GOTO(err, rc = dss_abterr2der(rc));
	}

	rc = ABT_mutex_create(&svc->cs_cont_ephs_mutex);
	if (rc != ABT_SUCCESS) {
		D_ERROR("failed to create cs_cont_ephs_mutex: %d\n", rc);
		D_GOTO(err_rwlock, rc = dss_abterr2der(rc));
	}

	/* Only accessed by xstream 0. */
	rc = d_hash_table_create_inplace(D_HASH_FT_NOLOCK, EPH_LDR_HT_BITS, NULL /* priv */,
					 &eph_ldr_hops, &svc->cs_cont_ephs_leader_hash);
	if (rc != 0) {
		DL_ERROR(rc, "failed to create cs_cont_ephs_leader_hash");
		goto err_mutex;
	}

	rc = cont_destroyer_init(&svc->cs_destroyer);
	if (rc != 0)
		goto err_hash;

	/* cs_root */
	rc = rdb_path_init(&svc->cs_root);
	if (rc != 0)
		goto err_destroyer;
	rc = rdb_path_push(&svc->cs_root, &rdb_path_root_key);
	if (rc != 0)
		goto err_root;

	/* cs_uuids */
	rc = rdb_path_clone(&svc->cs_root, &svc->cs_uuids);
	if (rc != 0)
		goto err_root;
	rc = rdb_path_push(&svc->cs_uuids, &ds_cont_prop_cuuids);
	if (rc != 0)
		goto err_uuids;

	/* cs_conts */
	rc = rdb_path_clone(&svc->cs_root, &svc->cs_conts);
	if (rc != 0)
		goto err_uuids;
	rc = rdb_path_push(&svc->cs_conts, &ds_cont_prop_conts);
	if (rc != 0)
		goto err_conts;

	/* cs_hdls */
	rc = rdb_path_clone(&svc->cs_root, &svc->cs_hdls);
	if (rc != 0)
		goto err_conts;
	rc = rdb_path_push(&svc->cs_hdls, &ds_cont_prop_cont_handles);
	if (rc != 0)
		goto err_hdls;

	return 0;

err_hdls:
	rdb_path_fini(&svc->cs_hdls);
err_conts:
	rdb_path_fini(&svc->cs_conts);
err_uuids:
	rdb_path_fini(&svc->cs_uuids);
err_root:
	rdb_path_fini(&svc->cs_root);
err_destroyer:
	cont_destroyer_fini(&svc->cs_destroyer);
err_hash:
	d_hash_table_destroy_inplace(&svc->cs_cont_ephs_leader_hash, true);
err_mutex:
	ABT_mutex_free(&svc->cs_cont_ephs_mutex);
err_rwlock:
	ABT_rwlock_free(&svc->cs_lock);
err:
	return rc;
}

static void
cont_svc_fini(struct cont_svc *svc)
{
	rdb_path_fini(&svc->cs_hdls);
	rdb_path_fini(&svc->cs_conts);
	rdb_path_fini(&svc->cs_uuids);
	rdb_path_fini(&svc->cs_root);
	cont_destroyer_fini(&svc->cs_destroyer);
	d_hash_table_destroy_inplace(&svc->cs_cont_ephs_leader_hash, true);
	ABT_mutex_free(&svc->cs_cont_ephs_mutex);
	ABT_rwlock_free(&svc->cs_lock);
}

int
ds_cont_svc_init(struct cont_svc **svcp, const uuid_t pool_uuid, uint64_t id,
		 struct ds_rsvc *rsvc)
{
	struct cont_svc	       *svc;
	int			rc;

	D_ALLOC_PTR(svc);
	if (svc == NULL)
		return -DER_NOMEM;
	rc = cont_svc_init(svc, pool_uuid, id, rsvc);
	if (rc != 0) {
		D_FREE(svc);
		return rc;
	}
	*svcp = svc;
	return 0;
}

void
ds_cont_svc_fini(struct cont_svc **svcp)
{
	cont_svc_fini(*svcp);
	D_FREE(*svcp);
	*svcp = NULL;
}

static int cont_svc_eph_track_leader_start(struct cont_svc *svc);
static void cont_svc_eph_track_leader_stop(struct cont_svc *svc);
static int
cont_destroyer_start(struct cont_svc *svc);
static bool
cont_destroyer_started(struct cont_svc *svc);
static void
cont_destroyer_stop(struct cont_svc *svc);

int
ds_cont_svc_step_up(struct cont_svc *svc)
{
	int rc;

	D_ASSERT(svc->cs_pool == NULL);
	rc = ds_pool_lookup(svc->cs_pool_uuid, &svc->cs_pool);
	if (rc != 0)  {
		D_ERROR(DF_UUID": pool lookup failed: "DF_RC"\n",
			DP_UUID(svc->cs_pool_uuid), DP_RC(rc));
		goto err;
	}
	D_ASSERT(svc->cs_pool != NULL);

	if (!ds_pool_restricted(svc->cs_pool, false)) {
		rc = cont_destroyer_start(svc);
		if (rc != 0) {
			DL_ERROR(rc, DF_UUID ": start cont destroyer failed",
				 DP_UUID(svc->cs_pool_uuid));
			goto err_pool;
		}
	}

	rc = cont_svc_eph_track_leader_start(svc);
	if (rc != 0) {
		D_ERROR(DF_UUID": start ec agg leader failed: "DF_RC"\n",
			DP_UUID(svc->cs_pool_uuid), DP_RC(rc));
		goto err_destroyer;
	}

	return 0;

err_destroyer:
	if (cont_destroyer_started(svc))
		cont_destroyer_stop(svc);
err_pool:
	ds_pool_put(svc->cs_pool);
	svc->cs_pool = NULL;
err:
	return rc;
}

void
ds_cont_svc_step_down(struct cont_svc *svc)
{
	cont_svc_eph_track_leader_stop(svc);
	if (cont_destroyer_started(svc))
		cont_destroyer_stop(svc);
	D_ASSERT(svc->cs_pool != NULL);
	ds_pool_put(svc->cs_pool);
	svc->cs_pool = NULL;
}

int
cont_svc_lookup_leader(uuid_t pool_uuid, uint64_t id, struct cont_svc **svcp,
		       struct rsvc_hint *hint)
{
	struct cont_svc	       *p;
	int			rc;

	D_ASSERTF(id == 0, DF_U64"\n", id);
	rc = ds_pool_cont_svc_lookup_leader(pool_uuid, &p, hint);
	if (rc != 0)
		return rc;
	D_ASSERT(p != NULL);
	*svcp = p;
	return 0;
}

void
cont_svc_put_leader(struct cont_svc *svc)
{
	ds_rsvc_put_leader(svc->cs_rsvc);
}

int
ds_cont_bcast_create(crt_context_t ctx, struct cont_svc *svc,
		     crt_opcode_t opcode, crt_rpc_t **rpc)
{
	int     rc;
	uint8_t rpc_ver;

	rc = ds_cont_rpc_protocol(&rpc_ver);
	if (rc)
		return rc;

	return ds_pool_bcast_create(ctx, svc->cs_pool, DAOS_CONT_MODULE, opcode, rpc_ver, rpc, NULL,
				    NULL, NULL);
}

void
ds_cont_wrlock_metadata(struct cont_svc *svc)
{
	ABT_rwlock_wrlock(svc->cs_lock);
}

void
ds_cont_rdlock_metadata(struct cont_svc *svc)
{
	ABT_rwlock_rdlock(svc->cs_lock);
}

void
ds_cont_unlock_metadata(struct cont_svc *svc)
{
	ABT_rwlock_unlock(svc->cs_lock);
}

/**
 * Initialize the container metadata in the combined pool/container service.
 *
 * \param[in]	tx		transaction
 * \param[in]	kvs		root KVS for container metadata
 * \param[in]	pool_uuid	pool UUID
 */
int
ds_cont_init_metadata(struct rdb_tx *tx, const rdb_path_t *kvs,
		      const uuid_t pool_uuid)
{
	struct rdb_kvs_attr	attr;
	int			rc;

	attr.dsa_class = RDB_KVS_GENERIC;
	attr.dsa_order = 16;
	rc = rdb_tx_create_kvs(tx, kvs, &ds_cont_prop_cuuids, &attr);
	if (rc != 0) {
		D_ERROR(DF_UUID": failed to create container UUIDs KVS: %d\n",
			DP_UUID(pool_uuid), rc);
		return rc;
	}

	attr.dsa_class = RDB_KVS_GENERIC;
	attr.dsa_order = 16;
	rc = rdb_tx_create_kvs(tx, kvs, &ds_cont_prop_conts, &attr);
	if (rc != 0) {
		D_ERROR(DF_UUID": failed to create container KVS: %d\n",
			DP_UUID(pool_uuid), rc);
		return rc;
	}

	attr.dsa_class = RDB_KVS_GENERIC;
	attr.dsa_order = 16;
	rc = rdb_tx_create_kvs(tx, kvs, &ds_cont_prop_cont_handles, &attr);
	if (rc != 0) {
		D_ERROR(DF_UUID": failed to create container handle KVS: %d\n",
			DP_UUID(pool_uuid), rc);
		return rc;
	}

	return rc;
}


/* Update container open and metadata modify times, if the co_md_times key exists in rdb */
static int
get_metadata_times(struct rdb_tx *tx, struct cont *cont, bool update_otime, bool update_mtime,
		   struct co_md_times *times)
{
	struct co_md_times	mdtimes = {0};
	d_iov_t			value;
	bool			do_update = (update_otime || update_mtime);
	int			rc;

	if ((cont == NULL) || (!do_update && (times == NULL)))
		return 0;

	/* Lookup most recent metadata times (may need to keep the mtime in the update below) */
	d_iov_set(&value, &mdtimes, sizeof(mdtimes));
	rc = rdb_tx_lookup(tx, &cont->c_prop, &ds_cont_prop_co_md_times, &value);
	if (rc == -DER_NONEXIST) {
		rc = 0;			/* pool/container has old layout without metadata times */
		goto out;
	} else if (rc != 0) {
		DL_ERROR(rc, DF_CONT ": rdb_tx_lookup co_md_times failed",
			 DP_CONT(cont->c_svc->cs_pool_uuid, cont->c_uuid));
		goto out;
	}

	if (do_update) {
		uint64_t		cur_hlc;

		cur_hlc = d_hlc_get();
		mdtimes.otime = update_otime ? cur_hlc : mdtimes.otime;
		mdtimes.mtime = update_mtime ? cur_hlc : mdtimes.mtime;

		rc = rdb_tx_update(tx, &cont->c_prop, &ds_cont_prop_co_md_times, &value);
		if (rc != 0) {
			DL_ERROR(rc, DF_CONT ": failed to update metadata times",
				 DP_CONT(cont->c_svc->cs_pool_uuid, cont->c_uuid));
			goto out;
		}
	}

	D_DEBUG(DB_MD, DF_CONT": metadata times: open(%s)="DF_X64", modify(%s)="DF_X64"\n",
		DP_CONT(cont->c_svc->cs_pool_uuid, cont->c_uuid),
		update_otime ? "updated" : "unchanged", mdtimes.otime,
		update_mtime ? "updated" : "unchanged", mdtimes.mtime);

out:
	if ((rc == 0) && (times != NULL))
		*times = mdtimes;

	return rc;
}

enum nhandles_op {
	NHANDLES_GET = 0,
	NHANDLES_PRE_INCREMENT,
	NHANDLES_PRE_DECREMENT
};

/** Number of handles hash table record - cache rdb num_handles within one tx closing a batch. */
struct nhandles_ht_rec {
	uuid_t		nhr_cuuid;
	uint32_t	nhr_nhandles;
	uint32_t	nhr_ref;
	d_list_t	nhr_hlink;
};

static inline struct nhandles_ht_rec *
nhandles_rec_obj(d_list_t *rlink)
{
	return container_of(rlink, struct nhandles_ht_rec, nhr_hlink);
}

static void
nhandles_ht_rec_addref(struct d_hash_table *ht, d_list_t *link)
{
	struct nhandles_ht_rec *rec = nhandles_rec_obj(link);

	rec->nhr_ref++;
	D_DEBUG(DB_TRACE, "rec=%p, incremented nhr_ref to %u\n", rec, rec->nhr_ref);
}

static bool
nhandles_ht_rec_decref(struct d_hash_table *ht, d_list_t *link)
{
	struct nhandles_ht_rec *rec = nhandles_rec_obj(link);

	rec->nhr_ref--;
	D_DEBUG(DB_TRACE, "rec=%p, decremented nhr_ref to %u\n", rec, rec->nhr_ref);
	return (rec->nhr_ref == 0);
}

static bool
nhandles_ht_cmp_keys(struct d_hash_table *ht, d_list_t *rlink, const void *key, unsigned int ksize)
{
	struct nhandles_ht_rec *rec = nhandles_rec_obj(rlink);

	return uuid_compare(key, rec->nhr_cuuid) == 0;
}

static void
nhandles_ht_rec_free(struct d_hash_table *htable, d_list_t *link)
{
	struct nhandles_ht_rec *rec = nhandles_rec_obj(link);

	D_ASSERT(d_hash_rec_unlinked(&rec->nhr_hlink));
	D_DEBUG(DB_MD, "Free rec=%p\n", rec);
	D_FREE(rec);
}

static d_hash_table_ops_t nhandles_hops = {
	.hop_key_cmp = nhandles_ht_cmp_keys,
	.hop_rec_addref = nhandles_ht_rec_addref,
	.hop_rec_decref = nhandles_ht_rec_decref,
	.hop_rec_free = nhandles_ht_rec_free,
};

static int
nhandles_ht_create(struct d_hash_table *nht)
{
	return d_hash_table_create_inplace(D_HASH_FT_NOLOCK, 6 /* bits */, NULL /* priv */,
					   &nhandles_hops, nht);
}

static int
nhandles_ht_destroy(struct d_hash_table *nht)
{
	int rc;

	rc = d_hash_table_destroy_inplace(nht, true);
	if (rc)
		DL_ERROR(rc, "d_hash_table_destroy_inplace() failed");
	return rc;
}

/* Get, optionally update container number of handles. Use "nhandles cache" (nhc) if provided. */
static int
get_nhandles(struct rdb_tx *tx, struct d_hash_table *nhc, struct cont *cont, enum nhandles_op op,
	     uint32_t *nhandles)
{
	uint32_t		result = 0;
	d_iov_t			value;
	uint32_t		lookup_val;		/* value from DRAM cache or rdb */
	struct nhandles_ht_rec *rec = NULL;
	bool			do_update = true;
	uint32_t		pool_global_version = cont->c_svc->cs_pool->sp_global_version;
	int			rc = 0;

	/* Test if pool/container has old layout without nhandles */
	if (pool_global_version < DAOS_POOL_GLOBAL_VERSION_WITH_CONT_NHANDLES)
		goto out;

	/* Caller performing multiple updates in the tx: insert into, or get value from HT cache. */
	if (nhc) {
		d_list_t *hlink = d_hash_rec_find(nhc, cont->c_uuid, sizeof(uuid_t));

		if (hlink) {
			rec = nhandles_rec_obj(hlink);
			lookup_val = rec->nhr_nhandles;
		}
	}

	/* If no cache, or miss, lookup value in rdb. */
	if (rec == NULL) {
		d_iov_set(&value, &lookup_val, sizeof(lookup_val));
		rc = rdb_tx_lookup(tx, &cont->c_prop, &ds_cont_prop_nhandles, &value);
		if (rc) {
			DL_ERROR(rc, DF_CONT ": rdb_tx_lookup nhandles failed",
				 DP_CONT(cont->c_svc->cs_pool_uuid, cont->c_uuid));
			goto out;
		}

		/* ... and cache it, if applicable. */
		if (nhc) {
			D_ALLOC_PTR(rec);
			if (rec == NULL)
				D_GOTO(out, rc = -DER_NOMEM);
			rec->nhr_ref = 1;
			D_DEBUG(DB_MD, DF_CONT": alloc rec=%p\n",
				DP_CONT(cont->c_svc->cs_pool_uuid, cont->c_uuid), rec);
			uuid_copy(rec->nhr_cuuid, cont->c_uuid);
			rec->nhr_nhandles = lookup_val;
			rc = d_hash_rec_insert(nhc, rec->nhr_cuuid, sizeof(uuid_t), &rec->nhr_hlink,
					       true);
			if (rc != 0) {
				DL_ERROR(rc, DF_CONT ": error inserting into nhandles cache",
					 DP_CONT(cont->c_svc->cs_pool_uuid, cont->c_uuid));
				D_FREE(rec);
				goto out;
			}
		}
	}

	switch (op) {
	case NHANDLES_GET:
		do_update = false;
		result = lookup_val;
		break;
	case NHANDLES_PRE_INCREMENT:
		result = lookup_val + 1;
		break;
	case NHANDLES_PRE_DECREMENT:
		result = lookup_val - 1;
		break;
	default:
		D_ASSERTF(0, "invalid op=%d\n", op);
		break;
	}

	/* Update persistent and, if applicable, cached nhandles value */
	if (do_update) {
		d_iov_set(&value, &result, sizeof(result));
		rc = rdb_tx_update(tx, &cont->c_prop, &ds_cont_prop_nhandles, &value);
		if (rc != 0) {
			DL_ERROR(rc, DF_CONT ": rdb_tx_update nhandles failed",
				 DP_CONT(cont->c_svc->cs_pool_uuid, cont->c_uuid));
			goto out;
		}

		if (rec)
			rec->nhr_nhandles = result;
	}

out:
	if (rec)
		d_hash_rec_decref(nhc, &rec->nhr_hlink);
	/* Note: if rc != 0, and rec was allocated/inserted, it will be freed in HT destroy. */
	if ((rc == 0) && (nhandles != NULL))
		*nhandles = result;
	return rc;
}

/* check if container exists by UUID and (if applicable) non-default label */
static int
cont_create_existence_check(struct rdb_tx *tx, struct cont_svc *svc, uuid_t puuid, uuid_t cuuid,
			    char *clabel)
{
	d_iov_t		key;
	d_iov_t		val;
	bool		may_exist = false;
	uuid_t		match_cuuid;
	int		rc;

	/* Find by UUID in cs_conts KVS. */
	d_iov_set(&key, cuuid, sizeof(uuid_t));
	d_iov_set(&val, NULL /* buf */, 0 /* size */);
	rc = rdb_tx_lookup(tx, &svc->cs_conts, &key, &val);
	if (rc != -DER_NONEXIST) {
		if (rc != 0)
			return rc;	/* other lookup failure */
		may_exist = true;
	}

	/* If no label in request, return cs_conts lookup result */
	if (clabel == NULL) {
		D_DEBUG(DB_MD, DF_CONT": no label, lookup by UUID "DF_UUIDF
			" "DF_RC"\n", DP_CONT(puuid, cuuid), DP_UUID(cuuid),
			DP_RC(rc));

		/* UUID found is an "already exists" error */
		if (may_exist)
			return -DER_EXIST;

		return rc;
	}

	/* Label provided in request - search for it in cs_uuids KVS
	 * and perform additional sanity checks.
	 */
	d_iov_set(&key, clabel, strnlen(clabel, DAOS_PROP_MAX_LABEL_BUF_LEN));
	d_iov_set(&val, match_cuuid, sizeof(uuid_t));
	rc = rdb_tx_lookup(tx, &svc->cs_uuids, &key, &val);
	if (rc != -DER_NONEXIST) {
		if (rc != 0)
			return rc;	/* other lookup failure */

		/* not found by UUID, but label matched - invalid */
		if (!may_exist) {
			D_ERROR(DF_CONT ": non-unique label: %s\n", DP_CONT(puuid, cuuid), clabel);
			return -DER_EXIST;
		}

		/* found by UUID, and found by label: make sure the
		 * label lookup returned same UUID as the request UUID.
		 */
		if (uuid_compare(cuuid, match_cuuid)) {
			D_ERROR(DF_CONT": label=%s -> "DF_UUID" (mismatch)\n",
				DP_CONT(puuid, cuuid), clabel,
				DP_UUID(match_cuuid));
			return -DER_INVAL;
		}

		/* UUID and label found and associate. "already exists" error. */
		return -DER_EXIST;
	}

	/* not found by UUID, and not found by label - legitimate "non-exist" */
	if (!may_exist)
		return rc;	/* -DER_NONEXIST */

	/* found by UUID, not found by label - invalid label input */
	D_ERROR(DF_CONT": found by UUID but not by label: %s\n",
		DP_CONT(puuid, cuuid), clabel);
	return -DER_INVAL;
}

/* copy \a prop to \a prop_def (duplicated default prop) for cont_create */
static int
cont_create_prop_prepare(struct ds_pool_hdl *pool_hdl,
			 daos_prop_t *prop_def, daos_prop_t *prop)
{
	struct daos_prop_entry	*entry;
	struct daos_prop_entry	*entry_def;
	int			 i;
	int			 rc;
	bool			 inherit_redunc_fac = true;

	if (prop == NULL || prop->dpp_nr == 0 || prop->dpp_entries == NULL)
		return 0;

	for (i = 0; i < prop->dpp_nr; i++) {
		entry = &prop->dpp_entries[i];
		/* skip not set property entry */
		if (!daos_prop_is_set(entry))
			continue;
		entry_def = daos_prop_entry_get(prop_def, entry->dpe_type);
		if (entry_def == NULL) {
			D_ERROR("type: %d not supported in default prop.\n",
				entry->dpe_type);
			return -DER_INVAL;
		}
		switch (entry->dpe_type) {
		case DAOS_PROP_CO_LABEL:
			D_FREE(entry_def->dpe_str);
			D_STRNDUP(entry_def->dpe_str, entry->dpe_str,
				  DAOS_PROP_LABEL_MAX_LEN);
			if (entry_def->dpe_str == NULL)
				return -DER_NOMEM;
			break;
		case DAOS_PROP_CO_LAYOUT_TYPE:
		case DAOS_PROP_CO_LAYOUT_VER:
		case DAOS_PROP_CO_CSUM:
		case DAOS_PROP_CO_CSUM_CHUNK_SIZE:
		case DAOS_PROP_CO_CSUM_SERVER_VERIFY:
		case DAOS_PROP_CO_REDUN_LVL:
		case DAOS_PROP_CO_SNAPSHOT_MAX:
		case DAOS_PROP_CO_COMPRESS:
		case DAOS_PROP_CO_ENCRYPT:
		case DAOS_PROP_CO_DEDUP:
		case DAOS_PROP_CO_EC_CELL_SZ:
		case DAOS_PROP_CO_ALLOCED_OID:
		case DAOS_PROP_CO_DEDUP_THRESHOLD:
		case DAOS_PROP_CO_EC_PDA:
		case DAOS_PROP_CO_RP_PDA:
		case DAOS_PROP_CO_PERF_DOMAIN:
		case DAOS_PROP_CO_SCRUBBER_DISABLED:
			entry_def->dpe_val = entry->dpe_val;
			break;
		case DAOS_PROP_CO_REDUN_FAC:
			inherit_redunc_fac = false;
			entry_def->dpe_val = entry->dpe_val;
			break;
		case DAOS_PROP_CO_ACL:
			if (entry->dpe_val_ptr != NULL) {
				struct daos_acl *acl = entry->dpe_val_ptr;

				D_FREE(entry_def->dpe_val_ptr);
				rc = daos_prop_entry_dup_ptr(entry_def, entry,
							     daos_acl_get_size(acl));
				if (rc)
					return rc;
			}
			break;
		case DAOS_PROP_CO_OWNER:
		case DAOS_PROP_CO_OWNER_GROUP:
			D_FREE(entry_def->dpe_str);
			D_STRNDUP(entry_def->dpe_str, entry->dpe_str,
				  DAOS_ACL_MAX_PRINCIPAL_LEN);
			if (entry_def->dpe_str == NULL)
				return -DER_NOMEM;
			break;
		case DAOS_PROP_CO_ROOTS:
			if (entry->dpe_val_ptr) {
				rc = daos_prop_entry_dup_co_roots(entry_def,
								  entry);
				if (rc)
					return rc;
			}
			break;
		case DAOS_PROP_CO_GLOBAL_VERSION:
			D_ERROR("container global %u version could be not set\n", entry->dpe_type);
			return -DER_INVAL;
		case DAOS_PROP_CO_OBJ_VERSION:
			entry_def->dpe_val = entry->dpe_val;
			break;
		default:
			D_ASSERTF(0, "bad dpt_type %d.\n", entry->dpe_type);
			break;
		}
	}

	entry_def = daos_prop_entry_get(prop_def, DAOS_PROP_CO_EC_CELL_SZ);
	D_ASSERT(entry_def != NULL);
	if (entry_def->dpe_val == 0) {
		/* No specified cell size from container, inherit from pool */
		D_ASSERT(pool_hdl->sph_pool->sp_ec_cell_sz != 0);
		entry_def->dpe_val = pool_hdl->sph_pool->sp_ec_cell_sz;
	}

	if (pool_hdl->sph_global_ver > 0 && inherit_redunc_fac) {
		entry_def = daos_prop_entry_get(prop_def, DAOS_PROP_CO_REDUN_FAC);
		D_ASSERT(entry_def != NULL);
		/* No specified redun fac from container, inherit from pool */
		entry_def->dpe_val = pool_hdl->sph_pool->sp_redun_fac;
	}

	entry_def = daos_prop_entry_get(prop_def, DAOS_PROP_CO_EC_PDA);
	if (pool_hdl->sph_global_ver > 0)
		D_ASSERT(entry_def != NULL);
	if (entry_def && entry_def->dpe_val == 0) {
		/* No specified ec pda from container, inherit from pool */
		D_ASSERT(pool_hdl->sph_pool->sp_ec_pda != 0);
		entry_def->dpe_val = pool_hdl->sph_pool->sp_ec_pda;
	}

	entry_def = daos_prop_entry_get(prop_def, DAOS_PROP_CO_RP_PDA);
	if (pool_hdl->sph_global_ver > 0)
		D_ASSERT(entry_def != NULL);
	if (entry_def && entry_def->dpe_val == 0) {
		/* No specified ec pda from container, inherit from pool */
		D_ASSERT(pool_hdl->sph_pool->sp_rp_pda != 0);
		entry_def->dpe_val = pool_hdl->sph_pool->sp_rp_pda;
	}

	entry_def = daos_prop_entry_get(prop_def, DAOS_PROP_CO_PERF_DOMAIN);
	if (pool_hdl->sph_global_ver > 2)
		D_ASSERT(entry_def != NULL);
	if (entry_def && entry_def->dpe_val == 0) {
		/* No specified perf_domain from container, inherit from pool */
		entry_def->dpe_val = pool_hdl->sph_pool->sp_perf_domain;
	}

	/* inherit global version from pool*/
	entry_def = daos_prop_entry_get(prop_def, DAOS_PROP_CO_GLOBAL_VERSION);
	if (entry_def)
		entry_def->dpe_val = pool_hdl->sph_global_ver;

	/*
	 * New container creation by clients will specify the object version.
	 * If not specified (dpe_val == 0), it indicates a client from before
	 * DAOS 2.6.4, so use VERSION 1 for backward compatibility.
	 */
	entry_def = daos_prop_entry_get(prop_def, DAOS_PROP_CO_OBJ_VERSION);
	if (entry_def && entry_def->dpe_val == 0)
		entry_def->dpe_val = DAOS_POOL_OBJ_VERSION_1;

	/* for new container set HEALTHY status with current pm ver */
	entry_def = daos_prop_entry_get(prop_def, DAOS_PROP_CO_STATUS);
	D_ASSERT(entry_def != NULL);
	entry_def->dpe_val = DAOS_PROP_CO_STATUS_VAL(DAOS_PROP_CO_HEALTHY, 0,
				ds_pool_get_version(pool_hdl->sph_pool));

	/* Validate the result */
	if (!daos_prop_valid(prop_def, false /* pool */, true /* input */)) {
		D_ERROR("properties validation check failed\n");
		return -DER_INVAL;
	}

	return 0;
}

static int
cont_prop_write(struct rdb_tx *tx, const rdb_path_t *kvs, daos_prop_t *prop,
		bool create)
{
	struct daos_prop_entry	*entry;
	d_iov_t			value;
	struct daos_co_status	stat;
	int			i;
	int			rc = 0;

	if (prop == NULL || prop->dpp_nr == 0 || prop->dpp_entries == NULL)
		return 0;

	for (i = 0; i < prop->dpp_nr; i++) {
		entry = &prop->dpp_entries[i];
		if (!create && (entry->dpe_type == DAOS_PROP_CO_EC_CELL_SZ)) {
			/* TODO: add more properties that can only be set
			 * on creation.
			 */
			rc = -DER_NO_PERM;
			break;
		}

		switch (entry->dpe_type) {
		case DAOS_PROP_CO_LABEL:
			d_iov_set(&value, entry->dpe_str,
				  strlen(entry->dpe_str));
			rc = rdb_tx_update(tx, kvs, &ds_cont_prop_label,
					   &value);
			break;
		case DAOS_PROP_CO_LAYOUT_TYPE:
			d_iov_set(&value, &entry->dpe_val,
				  sizeof(entry->dpe_val));
			rc = rdb_tx_update(tx, kvs, &ds_cont_prop_layout_type,
					   &value);
			break;
		case DAOS_PROP_CO_LAYOUT_VER:
			d_iov_set(&value, &entry->dpe_val,
				  sizeof(entry->dpe_val));
			rc = rdb_tx_update(tx, kvs, &ds_cont_prop_layout_ver,
					   &value);
			break;
		case DAOS_PROP_CO_CSUM:
			d_iov_set(&value, &entry->dpe_val,
				  sizeof(entry->dpe_val));
			rc = rdb_tx_update(tx, kvs, &ds_cont_prop_csum, &value);
			break;
		case DAOS_PROP_CO_CSUM_CHUNK_SIZE:
			d_iov_set(&value, &entry->dpe_val,
				  sizeof(entry->dpe_val));
			rc = rdb_tx_update(tx, kvs,
					   &ds_cont_prop_csum_chunk_size,
					   &value);
			break;
		case DAOS_PROP_CO_CSUM_SERVER_VERIFY:
			d_iov_set(&value, &entry->dpe_val,
				  sizeof(entry->dpe_val));
			rc = rdb_tx_update(tx, kvs,
					   &ds_cont_prop_csum_server_verify,
					   &value);
			break;
		case DAOS_PROP_CO_DEDUP:
			d_iov_set(&value, &entry->dpe_val,
				  sizeof(entry->dpe_val));
			rc = rdb_tx_update(tx, kvs,
					   &ds_cont_prop_dedup, &value);
			break;
		case DAOS_PROP_CO_DEDUP_THRESHOLD:
			d_iov_set(&value, &entry->dpe_val,
				  sizeof(entry->dpe_val));
			rc = rdb_tx_update(tx, kvs,
					   &ds_cont_prop_dedup_threshold,
					   &value);
			break;
		case DAOS_PROP_CO_REDUN_FAC:
			d_iov_set(&value, &entry->dpe_val,
				  sizeof(entry->dpe_val));
			rc = rdb_tx_update(tx, kvs, &ds_cont_prop_redun_fac,
					   &value);
			break;
		case DAOS_PROP_CO_REDUN_LVL:
			d_iov_set(&value, &entry->dpe_val,
				  sizeof(entry->dpe_val));
			rc = rdb_tx_update(tx, kvs, &ds_cont_prop_redun_lvl,
					   &value);
			break;
		case DAOS_PROP_CO_SNAPSHOT_MAX:
			d_iov_set(&value, &entry->dpe_val,
				  sizeof(entry->dpe_val));
			rc = rdb_tx_update(tx, kvs, &ds_cont_prop_snapshot_max,
					   &value);
			break;
		case DAOS_PROP_CO_COMPRESS:
			d_iov_set(&value, &entry->dpe_val,
				  sizeof(entry->dpe_val));
			rc = rdb_tx_update(tx, kvs, &ds_cont_prop_compress,
					   &value);
			break;
		case DAOS_PROP_CO_ENCRYPT:
			d_iov_set(&value, &entry->dpe_val,
				  sizeof(entry->dpe_val));
			rc = rdb_tx_update(tx, kvs, &ds_cont_prop_encrypt,
					   &value);
			break;
		case DAOS_PROP_CO_EC_CELL_SZ:
			if (!daos_ec_cs_valid(entry->dpe_val)) {
				D_ERROR("Invalid EC cell size=%u\n",
					(uint32_t)entry->dpe_val);
				rc = -DER_INVAL;
				break;
			}
			d_iov_set(&value, &entry->dpe_val,
				  sizeof(entry->dpe_val));
			rc = rdb_tx_update(tx, kvs, &ds_cont_prop_ec_cell_sz,
					   &value);
			break;
		case DAOS_PROP_CO_EC_PDA:
			d_iov_set(&value, &entry->dpe_val,
				  sizeof(entry->dpe_val));
			rc = rdb_tx_update(tx, kvs, &ds_cont_prop_ec_pda,
					   &value);
			break;
		case DAOS_PROP_CO_RP_PDA:
			d_iov_set(&value, &entry->dpe_val,
				  sizeof(entry->dpe_val));
			rc = rdb_tx_update(tx, kvs, &ds_cont_prop_rp_pda,
					   &value);
			break;
		case DAOS_PROP_CO_PERF_DOMAIN:
			d_iov_set(&value, &entry->dpe_val,
				  sizeof(entry->dpe_val));
			rc = rdb_tx_update(tx, kvs, &ds_cont_prop_perf_domain,
					   &value);
			break;
		case DAOS_PROP_CO_GLOBAL_VERSION:
			/* type of the property in rdb is uint32_t */
			if (entry->dpe_val <= UINT_MAX) {
				uint32_t cont_ver = (uint32_t)entry->dpe_val;

				d_iov_set(&value, &cont_ver, sizeof(cont_ver));
				rc = rdb_tx_update(tx, kvs,
						   &ds_cont_prop_cont_global_version, &value);
				D_DEBUG(DB_MD, "wrote cont_global_version = %u\n", cont_ver);
			} else {
				rc = -DER_INVAL;
			}
			break;
		case DAOS_PROP_CO_OBJ_VERSION:
			if (entry->dpe_val <= UINT_MAX) {
				uint32_t obj_ver = (uint32_t)entry->dpe_val;

				d_iov_set(&value, &obj_ver, sizeof(obj_ver));
				rc = rdb_tx_update(tx, kvs, &ds_cont_prop_cont_obj_version,
						   &value);
				D_DEBUG(DB_MD, "update obj_version = %u\n", obj_ver);
			} else {
				rc = -DER_INVAL;
			}
			break;
		case DAOS_PROP_CO_OWNER:
			d_iov_set(&value, entry->dpe_str,
				  strlen(entry->dpe_str));
			rc = rdb_tx_update(tx, kvs, &ds_cont_prop_owner,
					   &value);
			break;
		case DAOS_PROP_CO_OWNER_GROUP:
			d_iov_set(&value, entry->dpe_str,
				  strlen(entry->dpe_str));
			rc = rdb_tx_update(tx, kvs, &ds_cont_prop_owner_group,
					   &value);
			break;
		case DAOS_PROP_CO_ACL:
			if (entry->dpe_val_ptr != NULL) {
				struct daos_acl *acl = entry->dpe_val_ptr;

				d_iov_set(&value, acl, daos_acl_get_size(acl));
				rc = rdb_tx_update(tx, kvs, &ds_cont_prop_acl,
						   &value);
			}
			break;
		case DAOS_PROP_CO_ROOTS:
			if (entry->dpe_val_ptr != NULL) {
				struct daos_prop_co_roots *roots;

				roots = entry->dpe_val_ptr;
				d_iov_set(&value, roots, sizeof(*roots));
				rc = rdb_tx_update(tx, kvs, &ds_cont_prop_roots,
						   &value);
			}
			break;
		case DAOS_PROP_CO_STATUS:
			/* DAOS_PROP_CO_CLEAR only used for iv_prop_update */
			daos_prop_val_2_co_status(entry->dpe_val, &stat);
			stat.dcs_flags = 0;
			entry->dpe_val = daos_prop_co_status_2_val(&stat);
			d_iov_set(&value, &entry->dpe_val,
				  sizeof(entry->dpe_val));
			rc = rdb_tx_update(tx, kvs, &ds_cont_prop_co_status,
					   &value);
			break;
		case DAOS_PROP_CO_ALLOCED_OID:
			d_iov_set(&value, &entry->dpe_val,
				  sizeof(entry->dpe_val));
			rc = rdb_tx_update(tx, kvs, &ds_cont_prop_alloced_oid,
					   &value);
			break;
		case DAOS_PROP_CO_SCRUBBER_DISABLED:
			d_iov_set(&value, &entry->dpe_val,
				  sizeof(entry->dpe_val));
			rc = rdb_tx_update(tx, kvs,
					   &ds_cont_prop_scrubber_disabled,
					   &value);
			if (rc)
				return rc;
			break;
		default:
			D_ERROR("bad dpe_type %d.\n", entry->dpe_type);
			return -DER_INVAL;
		}
		if (rc) {
			DL_ERROR(rc, "Failed to update property=%d", entry->dpe_type);
			break;
		}
	}

	return rc;
}

static int
cont_create(struct rdb_tx *tx, struct ds_pool_hdl *pool_hdl, struct cont_svc *svc, crt_rpc_t *rpc)
{
	struct cont_op_in      *in       = crt_req_get(rpc);
	daos_prop_t	       *prop_dup = NULL;
	d_iov_t			key;
	d_iov_t			value;
	struct rdb_kvs_attr	attr;
	rdb_path_t		kvs;
	uint64_t		ghce = 0;
	uint64_t		alloced_oid = 0;
	struct daos_prop_entry *lbl_ent;
	struct daos_prop_entry *def_lbl_ent;
	d_string_t		lbl = NULL;
	uint32_t		nsnapshots = 0;
	daos_prop_t            *cprop      = NULL;
	int			rc;

	D_DEBUG(DB_MD, DF_CONT ": processing rpc %p\n",
		DP_CONT(pool_hdl->sph_pool->sp_uuid, in->ci_uuid), rpc);

	/* Verify the pool handle capabilities. */
	if (!ds_sec_pool_can_create_cont(pool_hdl->sph_sec_capas)) {
		D_ERROR(DF_CONT ": permission denied to create cont\n",
			DP_CONT(pool_hdl->sph_pool->sp_uuid, in->ci_uuid));
		D_GOTO(out, rc = -DER_NO_PERM);
	}

	cont_create_in_get_data(rpc, &cprop);

	/* Determine if the label property was supplied, and if so,
	 * verify that it is not the default unset label.
	 */
	def_lbl_ent = daos_prop_entry_get(&cont_prop_default, DAOS_PROP_CO_LABEL);
	D_ASSERT(def_lbl_ent != NULL);
	lbl_ent = daos_prop_entry_get(cprop, DAOS_PROP_CO_LABEL);
	if (lbl_ent != NULL && lbl_ent->dpe_str != NULL) {
		if (strncmp(def_lbl_ent->dpe_str, lbl_ent->dpe_str,
			    DAOS_PROP_LABEL_MAX_LEN) == 0) {
			D_ERROR(DF_CONT ": label is the same as default label\n",
				DP_CONT(pool_hdl->sph_pool->sp_uuid, in->ci_uuid));
			D_GOTO(out, rc = -DER_INVAL);
		}
		lbl = lbl_ent->dpe_str;
	}

	/* duplicate the default properties, overwrite it with cont create
	 * parameter (write to rdb below).
	 */
	if (pool_hdl->sph_global_ver < 1)
		prop_dup = daos_prop_dup(&cont_prop_default_v0, false, false);
	else
		prop_dup = daos_prop_dup(&cont_prop_default, false, false);
	if (prop_dup == NULL) {
		D_ERROR(DF_CONT " daos_prop_dup failed.\n",
			DP_CONT(pool_hdl->sph_pool->sp_uuid, in->ci_uuid));
		D_GOTO(out, rc = -DER_NOMEM);
	}
	rc = cont_create_prop_prepare(pool_hdl, prop_dup, cprop);
	if (rc != 0) {
		D_ERROR(DF_CONT " cont_create_prop_prepare failed: " DF_RC "\n",
			DP_CONT(pool_hdl->sph_pool->sp_uuid, in->ci_uuid), DP_RC(rc));
		D_GOTO(out, rc);
	}

	/* Check if a container with this UUID and label already exists */
	rc = cont_create_existence_check(tx, svc, pool_hdl->sph_pool->sp_uuid, in->ci_uuid, lbl);
	if (rc != -DER_NONEXIST) {
		if (rc == -DER_EXIST)
			D_ERROR(DF_CONT ": container already exists\n",
				DP_CONT(pool_hdl->sph_pool->sp_uuid, in->ci_uuid));
		else
			D_ERROR(DF_CONT ": container lookup failed: " DF_RC "\n",
				DP_CONT(pool_hdl->sph_pool->sp_uuid, in->ci_uuid), DP_RC(rc));
		D_GOTO(out, rc);
	}

	/*
	 * Target-side creations (i.e., vos_cont_create() calls) are
	 * deferred to the time when the container is first successfully
	 * opened.
	 */

	/*
	 * The list of the containers changes: who recovers containers by one has to retry.
	 * Only now that the request is known to be valid, right before the list is changed:
	 * one which is refused does not make a preparation start over.
	 */
	rc = ds_pool_cont_dir_changed(tx, svc->cs_rsvc);
	if (rc != 0)
		goto out;

	/* Create the container property KVS under the container KVS. */
	d_iov_set(&key, in->ci_uuid, sizeof(uuid_t));
	attr.dsa_class = RDB_KVS_GENERIC;
	attr.dsa_order = 16;
	rc = rdb_tx_create_kvs(tx, &svc->cs_conts, &key, &attr);
	if (rc != 0) {
		D_ERROR(DF_CONT " failed to create container attribute KVS: "
				"" DF_RC "\n",
			DP_CONT(pool_hdl->sph_pool->sp_uuid, in->ci_uuid), DP_RC(rc));
		D_GOTO(out, rc);
	}

	/* Create a path to the container property KVS. */
	rc = rdb_path_clone(&svc->cs_conts, &kvs);
	if (rc != 0)
		D_GOTO(out, rc);
	rc = rdb_path_push(&kvs, &key);
	if (rc != 0)
		D_GOTO(out_kvs, rc);

	/* Create the GHCE property. */
	d_iov_set(&value, &ghce, sizeof(ghce));
	rc = rdb_tx_update(tx, &kvs, &ds_cont_prop_ghce, &value);
	if (rc != 0) {
		DL_ERROR(rc, DF_CONT ": create ghce property failed",
			 DP_CONT(pool_hdl->sph_pool->sp_uuid, in->ci_uuid));
		D_GOTO(out_kvs, rc);
	}

	/* Create the ALLOCED_OID property. */
	d_iov_set(&value, &alloced_oid, sizeof(alloced_oid));
	rc = rdb_tx_update(tx, &kvs, &ds_cont_prop_alloced_oid, &value);
	if (rc != 0) {
		DL_ERROR(rc, DF_CONT ": create alloced_oid prop failed",
			 DP_CONT(pool_hdl->sph_pool->sp_uuid, in->ci_uuid));
		D_GOTO(out_kvs, rc);
	}

	/* Set initial container open and metadata modify times. */
	if (pool_hdl->sph_global_ver >= DAOS_POOL_GLOBAL_VERSION_WITH_CONT_MDTIMES) {
		struct co_md_times	mdtimes;

		mdtimes.otime = 0;
		mdtimes.mtime = d_hlc_get();
		d_iov_set(&value, &mdtimes, sizeof(mdtimes));
		rc = rdb_tx_update(tx, &kvs, &ds_cont_prop_co_md_times, &value);
		if (rc != 0) {
			DL_ERROR(rc, DF_CONT ": create co_md_times failed",
				 DP_CONT(pool_hdl->sph_pool->sp_uuid, in->ci_uuid));
			D_GOTO(out_kvs, rc);
		}
		D_DEBUG(DB_MD, DF_CONT ": set metadata times: open=" DF_X64 ", modify=" DF_X64 "\n",
			DP_CONT(pool_hdl->sph_pool->sp_uuid, in->ci_uuid), mdtimes.otime,
			mdtimes.mtime);
	}

	/* Number of open handles */
	if (pool_hdl->sph_global_ver >= DAOS_POOL_GLOBAL_VERSION_WITH_CONT_NHANDLES) {
		uint32_t	nhandles = 0;

		d_iov_set(&value, &nhandles, sizeof(nhandles));
		rc = rdb_tx_update(tx, &kvs, &ds_cont_prop_nhandles, &value);
		if (rc != 0) {
			DL_ERROR(rc, DF_CONT ": create nhandles failed",
				 DP_CONT(pool_hdl->sph_pool->sp_uuid, in->ci_uuid));
			goto out_kvs;
		}
	}

	/* write container properties to rdb. */
	rc = cont_prop_write(tx, &kvs, prop_dup, true);
	if (rc != 0) {
		D_ERROR(DF_CONT " cont_prop_write failed: " DF_RC "\n",
			DP_CONT(pool_hdl->sph_pool->sp_uuid, in->ci_uuid), DP_RC(rc));
		D_GOTO(out_kvs, rc);
	}

	/* If non-default label provided, add it in container UUIDs KVS */
	if (lbl) {
		/* If we have come this far (see existence check), there must
		 * not be an entry with this label in cs_uuids. Just update.
		 */
		d_iov_set(&key, lbl, strnlen(lbl, DAOS_PROP_MAX_LABEL_BUF_LEN));
		d_iov_set(&value, in->ci_uuid, sizeof(uuid_t));
		rc = rdb_tx_update(tx, &svc->cs_uuids, &key, &value);
		if (rc != 0) {
			DL_ERROR(rc, DF_CONT ": update cs_uuids failed",
				 DP_CONT(pool_hdl->sph_pool->sp_uuid, in->ci_uuid));
			D_GOTO(out_kvs, rc);
		}
		D_DEBUG(DB_MD, DF_CONT ": creating container, label: %s\n",
			DP_CONT(svc->cs_pool_uuid, in->ci_uuid), lbl);
	}

	/* Create the snapshot KVS. */
	d_iov_set(&value, &nsnapshots, sizeof(nsnapshots));
	rc = rdb_tx_update(tx, &kvs, &ds_cont_prop_nsnapshots, &value);
	if (rc != 0) {
		DL_ERROR(rc, DF_CONT ": failed to update nsnapshots",
			 DP_CONT(pool_hdl->sph_pool->sp_uuid, in->ci_uuid));
		D_GOTO(out_kvs, rc);
	}
	attr.dsa_class = RDB_KVS_INTEGER;
	attr.dsa_order = 16;
	rc = rdb_tx_create_kvs(tx, &kvs, &ds_cont_prop_snapshots, &attr);
	if (rc != 0) {
		D_ERROR(DF_CONT " failed to create container snapshots KVS: " DF_RC "\n",
			DP_CONT(pool_hdl->sph_pool->sp_uuid, in->ci_uuid), DP_RC(rc));
		D_GOTO(out_kvs, rc);
	}

	/* Create the user attribute KVS. */
	attr.dsa_class = RDB_KVS_GENERIC;
	attr.dsa_order = 16;
	rc = rdb_tx_create_kvs(tx, &kvs, &ds_cont_attr_user, &attr);
	if (rc != 0) {
		D_ERROR(DF_CONT " failed to create container user attr KVS: "
				"" DF_RC "\n",
			DP_CONT(pool_hdl->sph_pool->sp_uuid, in->ci_uuid), DP_RC(rc));
		D_GOTO(out_kvs, rc);
	}

	/* Create the handle index KVS. */
	attr.dsa_class = RDB_KVS_GENERIC;
	attr.dsa_order = 16;
	rc = rdb_tx_create_kvs(tx, &kvs, &ds_cont_prop_handles, &attr);
	if (rc != 0) {
		D_ERROR(DF_CONT " failed to create container handle index KVS: "
				"" DF_RC "\n",
			DP_CONT(pool_hdl->sph_pool->sp_uuid, in->ci_uuid), DP_RC(rc));
		D_GOTO(out_kvs, rc);
	}

	/* Create the oit oids index KVS. */
	if (pool_hdl->sph_global_ver >= DAOS_POOL_GLOBAL_VERSION_WITH_OIT_OID_KVS) {
		attr.dsa_class = RDB_KVS_GENERIC;
		attr.dsa_order = 16;
		rc = rdb_tx_create_kvs(tx, &kvs, &ds_cont_prop_oit_oids, &attr);
		if (rc != 0) {
			D_ERROR(DF_CONT " failed to create container oit oids KVS: "
					"" DF_RC "\n",
				DP_CONT(pool_hdl->sph_pool->sp_uuid, in->ci_uuid), DP_RC(rc));
			D_GOTO(out_kvs, rc);
		}
	}

out_kvs:
	rdb_path_fini(&kvs);
out:
	daos_prop_free(prop_dup);
	return rc;
}

/* Magic number for cont_dbl_op_val.cdv_magic */
#define CONT_DBL_OP_VAL_MAGIC 0xd23f93ba

/*
 * CONT_DESTROY_BYLABEL ds_pool_svc_op_val.ov_resvd type
 *
 * A duplicate CONT_DESTROY_BYLABEL request must use cdv_uuid instead of looking
 * up the container UUID by label again, for the original container may have
 * been destroyed already and the label reused by another container.
 *
 * We need cdv_magic because the reserved bytes (ov_resvd) used to store this
 * struct were not zeroed properly in previous versions.
 */
struct cont_dbl_op_val {
	uint32_t cdv_magic;
	uuid_t   cdv_uuid;
};
D_CASSERT(sizeof(struct cont_dbl_op_val) <= sizeof(((struct ds_pool_svc_op_val *)0)->ov_resvd));
D_CASSERT(offsetof(struct cont_dbl_op_val, cdv_uuid) == sizeof(uint32_t));

static int
cont_destroy_bcast_create(struct cont_svc *svc, const uuid_t cont_uuid, crt_rpc_t **rpc_out)
{
	struct cont_tgt_destroy_in *in;
	crt_rpc_t                  *rpc;
	int                         rc;

	D_DEBUG(DB_MD, DF_CONT ": bcasting\n", DP_CONT(svc->cs_pool_uuid, cont_uuid));

	if (DAOS_FAIL_CHECK(DAOS_CONT_DESTROY_FAIL_POST))
		return -DER_NOMEM;
	if (DAOS_FAIL_CHECK(DAOS_CONT_DESTROY_FAIL_POST_NEWLDR)) {
		rdb_resign(svc->cs_rsvc->s_db, svc->cs_rsvc->s_term);
		return -DER_NOMEM;
	}

	rc = ds_cont_bcast_create(dss_get_module_info()->dmi_ctx, svc, CONT_TGT_DESTROY, &rpc);
	if (rc != 0)
		return rc;

	in = crt_req_get(rpc);
	uuid_copy(in->tdi_pool_uuid, svc->cs_pool_uuid);
	uuid_copy(in->tdi_uuid, cont_uuid);

	*rpc_out = rpc;
	return 0;
}

/* Interpret the completion status (rc) and the reply of a CONT_TGT_DESTROY bcast. */
static int
cont_destroy_bcast_process_rc(struct cont_svc *svc, const uuid_t cont_uuid, crt_rpc_t *rpc, int rc)
{
	struct cont_tgt_destroy_out *out;

	if (rc == 0 && DAOS_FAIL_CHECK(DAOS_CONT_DESTROY_FAIL_CORPC))
		rc = -DER_TIMEDOUT;
	if (rc != 0)
		goto out;

	out = crt_reply_get(rpc);
	rc = out->tdo_rc;
	if (rc == -DER_BUSY) {
		D_INFO(DF_CONT ": some target busy\n", DP_CONT(svc->cs_pool_uuid, cont_uuid));
		/* Return a retryable error, for this is a retryable condition. */
		rc = -DER_TIMEDOUT;
	} else if (rc != 0) {
		DL_ERROR(rc, DF_CONT ": failed to destroy targets",
			 DP_CONT(svc->cs_pool_uuid, cont_uuid));
	}

out:
	D_DEBUG(DB_MD, DF_CONT ": bcasted: %d\n", DP_CONT(svc->cs_pool_uuid, cont_uuid), rc);
	return rc;
}

static int
cont_destroy_bcast(struct cont_svc *svc, const uuid_t cont_uuid)
{
	crt_rpc_t *rpc;
	int        rc;

	rc = cont_destroy_bcast_create(svc, cont_uuid, &rpc);
	if (rc != 0)
		return rc;

	rc = dss_rpc_send(rpc);
	rc = cont_destroy_bcast_process_rc(svc, cont_uuid, rpc, rc);
	crt_req_decref(rpc);
	return rc;
}

/*
 * Doesn't allocate anything new, just passes back pointers to data inside the
 * prop.
 */
static void
get_cont_prop_access_info(daos_prop_t *prop, struct d_ownership *owner,
			  struct daos_acl **acl)
{
	struct daos_prop_entry	*acl_entry;
	struct daos_prop_entry	*owner_entry;
	struct daos_prop_entry	*owner_grp_entry;

	acl_entry = daos_prop_entry_get(prop, DAOS_PROP_CO_ACL);
	D_ASSERT(acl_entry != NULL);
	D_ASSERT(acl_entry->dpe_val_ptr != NULL);

	owner_entry = daos_prop_entry_get(prop, DAOS_PROP_CO_OWNER);
	D_ASSERT(owner_entry != NULL);
	D_ASSERT(owner_entry->dpe_str != NULL);

	owner_grp_entry = daos_prop_entry_get(prop, DAOS_PROP_CO_OWNER_GROUP);
	D_ASSERT(owner_grp_entry != NULL);
	D_ASSERT(owner_grp_entry->dpe_str != NULL);

	owner->user = owner_entry->dpe_str;
	owner->group = owner_grp_entry->dpe_str;

	*acl = acl_entry->dpe_val_ptr;
}

struct recs_buf {
	struct cont_tgt_close_rec      *rb_recs;
	size_t				rb_recs_size;
	int				rb_nrecs;
};

/* Number of recs per yield when growing a recs_buf. See close_iter_cb. */
#define RECS_BUF_RECS_PER_YIELD 128

static int
recs_buf_init(struct recs_buf *buf)
{
	struct cont_tgt_close_rec      *tmp;
	size_t				tmp_size;

	tmp_size = 4096;
	D_ALLOC(tmp, tmp_size);
	if (tmp == NULL)
		return -DER_NOMEM;

	buf->rb_recs = tmp;
	buf->rb_recs_size = tmp_size;
	buf->rb_nrecs = 0;
	return 0;
}

static void
recs_buf_fini(struct recs_buf *buf)
{
	D_FREE(buf->rb_recs);
	buf->rb_recs_size = 0;
	buf->rb_nrecs = 0;
}

/* Make sure buf have enough space for one more element. */
static int
recs_buf_grow(struct recs_buf *buf)
{
	D_ASSERT(buf->rb_recs != NULL);
	D_ASSERT(buf->rb_recs_size > sizeof(*buf->rb_recs));

	if (sizeof(*buf->rb_recs) * (buf->rb_nrecs + 1) > buf->rb_recs_size) {
		struct cont_tgt_close_rec      *recs_tmp;
		size_t				recs_size_tmp;

		recs_size_tmp = buf->rb_recs_size * 2;
		D_ALLOC(recs_tmp, recs_size_tmp);
		if (recs_tmp == NULL)
			return -DER_NOMEM;
		memcpy(recs_tmp, buf->rb_recs, buf->rb_recs_size);
		D_FREE(buf->rb_recs);
		buf->rb_recs = recs_tmp;
		buf->rb_recs_size = recs_size_tmp;
	}

	return 0;
}

struct find_hdls_by_cont_arg {
	struct rdb_tx	       *fha_tx;
	struct cont	       *fha_cont;
	struct recs_buf		fha_buf;
	d_iov_t		       *fha_cred;
};

/*
 * Does the container handle represented by key belong to the user represented
 * by arg->fha_cred? This function may return
 *
 *   - a error,
 *   - zero if "doesn't belong to", or
 *   - a positive integer if "belongs to".
 */
static int
belongs_to_user(d_iov_t *key, struct find_hdls_by_cont_arg *arg)
{
	struct cont	       *cont = arg->fha_cont;
	struct container_hdl   *hdl;
	d_iov_t			value;
	d_iov_t			cred;
	struct ds_pool_hdl     *pool_hdl;
	int			rc;

	d_iov_set(&value, NULL, sizeof(struct container_hdl));
	rc = rdb_tx_lookup(arg->fha_tx, &cont->c_svc->cs_hdls, key, &value);
	if (rc != 0) {
		DL_ERROR(rc, DF_CONT ": look up container handle " DF_UUIDF,
			 DP_CONT(cont->c_svc->cs_pool_uuid, cont->c_uuid), DP_UUID(key->iov_buf));
		return rc;
	}
	hdl = value.iov_buf;

	/* Usually we already have the pool handle in memory. */
	pool_hdl = ds_pool_hdl_lookup_cached(hdl->ch_pool_hdl);
	if (pool_hdl == NULL) {
		/* Otherwise, look it up in the pool metadata via a hack. */
		rc = ds_pool_lookup_hdl_cred(arg->fha_tx, cont->c_svc->cs_pool_uuid,
					     hdl->ch_pool_hdl, &cred);
		if (rc != 0)
			return rc;
	} else {
		cred = pool_hdl->sph_cred;
	}

	rc = ds_sec_creds_are_same_user(&cred, arg->fha_cred);

	if (pool_hdl)
		ds_pool_hdl_put(pool_hdl);
	else
		D_FREE(cred.iov_buf);

	return rc;
}

static int
find_hdls_by_cont_cb(daos_handle_t ih, d_iov_t *key, d_iov_t *val, void *varg)
{
	struct find_hdls_by_cont_arg   *arg = varg;
	struct recs_buf		       *buf = &arg->fha_buf;
	int				rc;

	if (key->iov_len != sizeof(uuid_t) || val->iov_len != sizeof(char)) {
		D_ERROR("invalid key/value size: key="DF_U64" value="DF_U64"\n",
			key->iov_len, val->iov_len);
		return -DER_IO;
	}

	if (arg->fha_cred != NULL) {
		rc = belongs_to_user(key, arg);
		if (rc < 0)
			return rc;
		else if (!rc) /* doesn't belong to */
			return 0;
	}

	rc = recs_buf_grow(buf);
	if (rc != 0)
		return rc;

	uuid_copy(buf->rb_recs[buf->rb_nrecs].tcr_hdl, key->iov_buf);
	buf->rb_recs[buf->rb_nrecs].tcr_hce = 0 /* unused */;
	buf->rb_nrecs++;

	if (buf->rb_nrecs % RECS_BUF_RECS_PER_YIELD == 0) {
		ABT_thread_yield();
		rc = rdb_tx_revalidate(arg->fha_tx);
		if (rc != 0) {
			D_WARN("revalidate RDB TX: "DF_RC"\n", DP_RC(rc));
			return rc;
		}
	}

	return 0;
}

static int
cont_close_hdls(struct cont_svc *svc, struct cont_tgt_close_rec *recs, int nrecs, crt_context_t ctx,
		bool remotely);

static int
evict_hdls(struct rdb_tx *tx, struct cont *cont, bool force, struct ds_pool_hdl *pool_hdl,
	   crt_context_t ctx, bool remotely)
{
	struct find_hdls_by_cont_arg	arg;
	int				rc;

	arg.fha_tx = tx;
	arg.fha_cont = cont;
	rc = recs_buf_init(&arg.fha_buf);
	if (rc != 0)
		return rc;
	arg.fha_cred = (pool_hdl == NULL ? NULL : &pool_hdl->sph_cred);

	rc = rdb_tx_iterate(tx, &cont->c_hdls, false /* !backward */,
			    find_hdls_by_cont_cb, &arg);
	if (rc != 0)
		goto out;

	if (arg.fha_buf.rb_nrecs == 0)
		goto out;

	if (!force) {
		rc = -DER_BUSY;
		DL_INFO(rc, DF_CONT ": not evicting handles",
			DP_CONT(cont->c_svc->cs_pool_uuid, cont->c_uuid));
		goto out;
	}

	rc = cont_close_hdls(cont->c_svc, arg.fha_buf.rb_recs, arg.fha_buf.rb_nrecs, ctx, remotely);

out:
	recs_buf_fini(&arg.fha_buf);
	return rc;
}

static void
cont_track_eph_leader_delete(struct cont_svc *svc, uuid_t cont_uuid);

/* Delete the entry in the container UUIDs KVS (if added during create). */
static int
cont_delete_label(struct rdb_tx *tx, struct cont *cont, const char *label, uuid_t pool_uuid,
		  uuid_t cont_uuid)
{
	d_iov_t key;
	d_iov_t val;
	int     rc;

	d_iov_set(&key, (char *)label, strnlen(label, DAOS_PROP_MAX_LABEL_BUF_LEN));
	d_iov_set(&val, NULL, 0);
	rc = rdb_tx_lookup(tx, &cont->c_svc->cs_uuids, &key, &val);
	if (rc == -DER_NONEXIST)
		return 0;
	else if (rc != 0)
		return rc;

	/* Ensure the label is indeed ours. See the comment in cont_destroy_post. */
	if (val.iov_len != sizeof(uuid_t)) {
		D_ERROR(DF_CONT ": invalid UUID value: label=%s len=%zu\n",
			DP_CONT(pool_uuid, cont_uuid), label, val.iov_len);
		return -DER_IO;
	}
	if (uuid_compare(val.iov_buf, cont_uuid) != 0) {
		D_DEBUG(DB_MD, DF_CONT ": not our label: label=%s uuid=" DF_UUID "\n",
			DP_CONT(pool_uuid, cont_uuid), label, DP_UUID(val.iov_buf));
		return 0;
	}

	rc = rdb_tx_delete(tx, &cont->c_svc->cs_uuids, &key);
	if (rc != 0)
		return rc;

	D_DEBUG(DB_MD, DF_CONT ": deleted label: %s\n", DP_CONT(pool_uuid, cont_uuid), label);
	return 0;
}

static int
cont_destroy(struct rdb_tx *tx, struct ds_pool_hdl *pool_hdl, struct cont *cont, crt_rpc_t *rpc)
{
	d_iov_t				val;
	int				rc;
	container_flags_t               container_flags;
	daos_prop_t                    *prop = NULL;
	struct d_ownership		owner;
	uint32_t                        force;
	struct daos_acl                *acl;
	struct daos_prop_entry         *lbl_ent;

	cont_destroy_in_get_data(rpc, &force, NULL);
	D_DEBUG(DB_MD, DF_CONT ": processing rpc: %p force=%u\n",
		DP_CONT(pool_hdl->sph_pool->sp_uuid, cont->c_uuid), rpc, force);

	d_iov_set(&val, &container_flags, sizeof(container_flags));
	rc = rdb_tx_lookup(tx, &cont->c_prop, &ds_cont_prop_ghce, &val);
	if (rc != 0)
		goto out;

	/* Fetch the container props to check access for delete */
	rc = cont_prop_read(tx, cont,
			    DAOS_CO_QUERY_PROP_ACL |
			    DAOS_CO_QUERY_PROP_OWNER |
			    DAOS_CO_QUERY_PROP_OWNER_GROUP |
			    DAOS_CO_QUERY_PROP_LABEL, &prop, true);
	if (rc != 0)
		D_GOTO(out, rc);
	D_ASSERT(prop != NULL);

	get_cont_prop_access_info(prop, &owner, &acl);

	/*
	 * Two groups of users can delete a container:
	 * - Users who can delete any container in the pool
	 * - Users who have been given access to delete the specific container
	 */
	if (pool_hdl->sph_pool->sp_immutable ||
	    (!ds_sec_pool_can_delete_cont(pool_hdl->sph_sec_capas) &&
	     !ds_sec_cont_can_delete(pool_hdl->sph_flags, &pool_hdl->sph_cred, &owner, acl))) {
		D_ERROR(DF_CONT": permission denied to delete cont\n",
			DP_CONT(pool_hdl->sph_pool->sp_uuid, cont->c_uuid));
		D_GOTO(out_prop, rc = -DER_NO_PERM);
	}

	/*
	 * Delete the handles from the DB. The remote ds_cont_hdl objects will
	 * be destroyed by the CONT_TGT_DESTROY CoRPC.
	 *
	 * Replacing this generic call with a container-destroy-specific one
	 * could optimize away things like the tracking of the number of
	 * handles and the deletion of the entries in the handle index KVS.
	 */
	rc = evict_hdls(tx, cont, force, NULL /* pool_hdl */, rpc->cr_ctx, false /* remotely */);
	if (rc != 0)
		goto out_prop;

	/* Delete the label (if any) in the container UUIDs KVS. */
	lbl_ent = daos_prop_entry_get(prop, DAOS_PROP_CO_LABEL);
	if (lbl_ent != NULL) {
		rc = cont_delete_label(tx, cont, lbl_ent->dpe_str, pool_hdl->sph_pool->sp_uuid,
				       cont->c_uuid);
		if (rc != 0)
			goto out_prop;
	}

	/*
	 * The container leaves the list: who recovers containers by one has to retry. Only
	 * now that nothing refuses the destroy, see cont_create().
	 */
	rc = ds_pool_cont_dir_changed(tx, cont->c_svc->cs_rsvc);
	if (rc != 0)
		goto out_prop;

	container_flags |= CONTAINER_F_DESTROYING;
	d_iov_set(&val, &container_flags, sizeof(container_flags));
	rc = rdb_tx_update_critical(tx, &cont->c_prop, &ds_cont_prop_ghce, &val);

out_prop:
	daos_prop_free(prop);
out:
	return rc;
}

static int
cont_lookup_internal(struct rdb_tx *tx, const struct cont_svc *svc, const uuid_t uuid,
		     bool include_destroying, struct cont **cont);

/*
 * Later half of a destroy attempt: consume the completed bcast of task and,
 * if it succeeded, remove the container from the metadata.
 */
static int
cont_destroy_post(struct cont_svc *svc, struct cont_destroyer_task *task)
{
	struct rdb_tx           tx;
	struct cont            *cont;
	daos_prop_t            *prop = NULL;
	struct daos_prop_entry *lbl_ent;
	d_iov_t                 key;
	uuid_t                  uuid;
	int                     rc;
	bool                    need_destroy_oid_oit_kvs = false;

	uuid_copy(uuid, task->csdt_cont_uuid);

	rc = cont_destroy_bcast_process_rc(svc, uuid, task->csdt_rpc, task->csdt_bcast_rc);
	crt_req_decref(task->csdt_rpc);
	task->csdt_rpc = NULL;
	if (rc != 0)
		goto out;

	rc = rdb_tx_begin(svc->cs_rsvc->s_db, svc->cs_rsvc->s_term, &tx);
	if (rc != 0)
		goto out;
	ABT_rwlock_wrlock(svc->cs_lock);

	rc = cont_lookup_internal(&tx, svc, uuid, true /* include_destroying */, &cont);
	if (rc != 0) {
		if (rc == -DER_NONEXIST) {
			/*
			 * Because we released and reacquired svc->cs_lock
			 * since the bcast was requested...
			 */
			D_DEBUG(DB_MD, DF_CONT ": already destroyed\n",
				DP_CONT(svc->cs_pool_uuid, uuid));
			rc = 0;
		}
		goto out_lock;
	}

	cont_track_eph_leader_delete(cont->c_svc, cont->c_uuid);

	if (svc->cs_pool->sp_global_version >= DAOS_POOL_GLOBAL_VERSION_WITH_OIT_OID_KVS) {
		need_destroy_oid_oit_kvs = true;
	} else {
		d_iov_t value;

		d_iov_set(&value, NULL, 0);
		rc = rdb_tx_lookup(&tx, &cont->c_prop, &ds_cont_prop_oit_oids, &value);
		if (rc && rc != -DER_NONEXIST) {
			DL_ERROR(rc, "failed to lookup oit oid kvs pool/cont: " DF_CONTF,
				 DP_CONT(svc->cs_pool_uuid, cont->c_uuid));
			goto out_cont;
		}
		/* There was a bug that oit oids might be created already see DAOS-14799 */
		if (rc == 0)
			need_destroy_oid_oit_kvs = true;
	}

	/* Destroy oit oids index KVS. */
	if (need_destroy_oid_oit_kvs) {
		rc = rdb_tx_destroy_kvs(&tx, &cont->c_prop, &ds_cont_prop_oit_oids);
		if (rc != 0)
			goto out_cont;
	}

	/* Destroy the handle index KVS. */
	rc = rdb_tx_destroy_kvs(&tx, &cont->c_prop, &ds_cont_prop_handles);
	if (rc != 0)
		goto out_cont;

	/* Destroy the user attribute KVS. */
	rc = rdb_tx_destroy_kvs(&tx, &cont->c_prop, &ds_cont_attr_user);
	if (rc != 0)
		goto out_cont;

	/* Destroy the snapshot KVS. */
	rc = rdb_tx_destroy_kvs(&tx, &cont->c_prop, &ds_cont_prop_snapshots);
	if (rc != 0)
		goto out_cont;

	/*
	 * Previous versions do not delete the label in cont_destroy. On the
	 * other hand, if the label _has_ been deleted in cont_destroy, and
	 * reused by a different container, the cont_delete_label call will
	 * detect that by checking the container UUID, and keep the label
	 * intact.
	 */
	rc = cont_prop_read(&tx, cont, DAOS_CO_QUERY_PROP_LABEL, &prop, true);
	if (rc != 0)
		goto out_cont;
	D_ASSERT(prop != NULL);
	lbl_ent = daos_prop_entry_get(prop, DAOS_PROP_CO_LABEL);
	if (lbl_ent) {
		rc =
		    cont_delete_label(&tx, cont, lbl_ent->dpe_str, svc->cs_pool_uuid, cont->c_uuid);
		if (rc != 0)
			goto out_prop;
	}

	/* Destroy the container attribute KVS. */
	d_iov_set(&key, cont->c_uuid, sizeof(uuid_t));
	rc = rdb_tx_destroy_kvs(&tx, &cont->c_svc->cs_conts, &key);
	if (rc != 0)
		goto out_prop;

	rc = rdb_tx_commit(&tx);

out_prop:
	daos_prop_free(prop);
out_cont:
	cont_put(cont);
out_lock:
	ABT_rwlock_unlock(svc->cs_lock);
	rdb_tx_end(&tx);
out:
	D_DEBUG(DB_MD, DF_CONT ": end: " DF_RC "\n", DP_CONT(svc->cs_pool_uuid, uuid), DP_RC(rc));
	return rc;
}

/* Delay bounds (ms) between attempts of a failing destroy task. */
#define CONT_DESTROYER_BACKOFF_MIN  1000
#define CONT_DESTROYER_BACKOFF_MAX  60000

/* Max number of CONT_TGT_DESTROY bcasts in flight. */
#define CONT_DESTROYER_INFLIGHT_MAX 16

static void
cont_destroyer_task_put(struct cont_destroyer_task *task)
{
	D_ASSERT(task->csdt_ref > 0);
	task->csdt_ref--;
	if (task->csdt_ref == 0)
		D_FREE(task);
}

static void
cont_destroyer_task_remove(struct cont_destroyer_task *task)
{
	struct cont_pool_metrics *metrics = task->csdt_svc->cs_pool->sp_metrics[DAOS_CONT_MODULE];

	d_list_del_init(&task->csdt_link);
	d_tm_dec_gauge(metrics->destroyer_tasks, 1);
	if (task->csdt_rpc != NULL) {
		crt_req_decref(task->csdt_rpc);
		task->csdt_rpc = NULL;
	}
	cont_destroyer_task_put(task);
}

static void
cont_destroyer_task_enqueue(struct cont_destroyer *destroyer, struct cont_destroyer_task *task)
{
	struct cont_destroyer_task *pos;

	if (!d_list_empty(&task->csdt_link))
		d_list_del_init(&task->csdt_link);
	task->csdt_state = CONT_DESTROYER_TASK_IDLE;

	/* Due times mostly increase, so search from the tail. */
	d_list_for_each_entry_reverse(pos, &destroyer->csd_idle, csdt_link) {
		if (pos->csdt_next_attempt <= task->csdt_next_attempt) {
			d_list_add(&task->csdt_link, &pos->csdt_link);
			return;
		}
	}
	d_list_add(&task->csdt_link, &destroyer->csd_idle);
}

static struct cont_destroyer_task *
cont_destroyer_task_lookup(struct cont_destroyer *destroyer, const uuid_t cont_uuid)
{
	d_list_t                   *lists[] = {&destroyer->csd_bcasting, &destroyer->csd_bcasted,
					       &destroyer->csd_idle};
	struct cont_destroyer_task *task;
	int                         i;

	for (i = 0; i < ARRAY_SIZE(lists); i++)
		d_list_for_each_entry(task, lists[i], csdt_link)
			if (uuid_compare(task->csdt_cont_uuid, cont_uuid) == 0)
				return task;
	return NULL;
}

static void
cont_destroyer_task_done(struct cont_destroyer_task *task, int rc)
{
	struct cont_svc *svc = task->csdt_svc;

	task->csdt_rc = rc;
	task->csdt_attempts++;

	if (rc == 0) {
		cont_destroyer_task_remove(task);
	} else {
		DL_CDEBUG(rc == -DER_NOTLEADER || rc == -DER_SHUTDOWN, DB_MD, DLOG_ERR, rc,
			  DF_CONT ": destroy attempt %u failed, retrying in %u ms",
			  DP_CONT(svc->cs_pool_uuid, task->csdt_cont_uuid), task->csdt_attempts,
			  task->csdt_backoff);
		task->csdt_next_attempt = daos_getmtime_coarse() + task->csdt_backoff;
		task->csdt_backoff =
		    min(task->csdt_backoff * 2, (uint32_t)CONT_DESTROYER_BACKOFF_MAX);
		cont_destroyer_task_enqueue(&svc->cs_destroyer, task);
	}
}

static void
cont_destroyer_bcast_cb(const struct crt_cb_info *info)
{
	struct cont_destroyer_task *task      = info->cci_arg;
	struct cont_destroyer      *destroyer = &task->csdt_svc->cs_destroyer;

	ABT_mutex_lock(destroyer->csd_mutex);
	D_ASSERT(task->csdt_state == CONT_DESTROYER_TASK_BCASTING);
	D_ASSERT(info->cci_rpc == task->csdt_rpc);
	task->csdt_bcast_rc = info->cci_rc;
	task->csdt_state    = CONT_DESTROYER_TASK_BCASTED;
	d_list_move_tail(&task->csdt_link, &destroyer->csd_bcasted);
	destroyer->csd_inflight--;
	ABT_cond_broadcast(destroyer->csd_cond);
	cont_destroyer_task_put(task); /* from cont_destroyer_ult */
	ABT_mutex_unlock(destroyer->csd_mutex);
}

static int
cont_destroyer_bcast_send(struct cont_svc *svc, struct cont_destroyer_task *task)
{
	crt_rpc_t *rpc;
	int        rc;

	rc = cont_destroy_bcast_create(svc, task->csdt_cont_uuid, &rpc);
	if (rc != 0)
		return rc;

	crt_req_addref(rpc);
	task->csdt_rpc = rpc;

	rc = crt_req_send(rpc, cont_destroyer_bcast_cb, task);
	if (rc != 0) {
		task->csdt_rpc = NULL;
		crt_req_decref(rpc);
	}

	return rc;
}

static void
cont_destroyer_ult(void *arg)
{
	struct cont_svc            *svc       = arg;
	struct cont_destroyer      *destroyer = &svc->cs_destroyer;
	struct cont_destroyer_task *task;
	struct cont_destroyer_task *tmp;
	struct timespec             deadline;
	uint64_t                    now;
	int                         rc;

	ABT_mutex_lock(destroyer->csd_mutex);

	while (!destroyer->csd_stop) {
		/* First, is there a bcasted task? */
		if (!d_list_empty(&destroyer->csd_bcasted)) {
			task = d_list_entry(destroyer->csd_bcasted.next, struct cont_destroyer_task,
					    csdt_link);
			ABT_mutex_unlock(destroyer->csd_mutex);

			rc = cont_destroy_post(svc, task);

			ABT_mutex_lock(destroyer->csd_mutex);
			cont_destroyer_task_done(task, rc);
			ABT_cond_broadcast(destroyer->csd_cond);
			continue;
		}

		now = daos_getmtime_coarse();

		/* Then, is the earliest idle task due, and is there a free in-flight slot? */
		if (d_list_empty(&destroyer->csd_idle))
			task = NULL;
		else
			task = d_list_entry(destroyer->csd_idle.next, struct cont_destroyer_task,
					    csdt_link);
		if (task != NULL && task->csdt_next_attempt <= now &&
		    destroyer->csd_inflight < CONT_DESTROYER_INFLIGHT_MAX) {
			task->csdt_state = CONT_DESTROYER_TASK_BCASTING;
			task->csdt_ref++; /* for cont_destroyer_bcast_cb */
			d_list_move_tail(&task->csdt_link, &destroyer->csd_bcasting);
			destroyer->csd_inflight++;
			ABT_mutex_unlock(destroyer->csd_mutex);

			rc = cont_destroyer_bcast_send(svc, task);

			ABT_mutex_lock(destroyer->csd_mutex);
			if (rc != 0) {
				destroyer->csd_inflight--;
				cont_destroyer_task_put(task);
				cont_destroyer_task_done(task, rc);
				ABT_cond_broadcast(destroyer->csd_cond);
			}
			continue;
		}

		/* Finally, wait until the earliest idle task is due or for the next event. */
		if (task != NULL && task->csdt_next_attempt > now) {
			clock_gettime(CLOCK_REALTIME, &deadline);
			d_timeinc(&deadline, (task->csdt_next_attempt - now) * NSEC_PER_MSEC);
			ABT_cond_timedwait(destroyer->csd_cond, destroyer->csd_mutex, &deadline);
		} else {
			ABT_cond_wait(destroyer->csd_cond, destroyer->csd_mutex);
		}
	}

	while (destroyer->csd_inflight > 0)
		ABT_cond_wait(destroyer->csd_cond, destroyer->csd_mutex);
	D_ASSERT(d_list_empty(&destroyer->csd_bcasting));
	d_list_for_each_entry_safe(task, tmp, &destroyer->csd_bcasted, csdt_link) {
		D_ASSERTF(task->csdt_ref == 1, "%d\n", task->csdt_ref);
		cont_destroyer_task_remove(task);
	}
	d_list_for_each_entry_safe(task, tmp, &destroyer->csd_idle, csdt_link) {
		D_ASSERTF(task->csdt_ref == 1, "%d\n", task->csdt_ref);
		cont_destroyer_task_remove(task);
	}
	ABT_mutex_unlock(destroyer->csd_mutex);
}

/*
 * Queue a destroy task for cont_uuid (if no existing task for the same UUID).
 * If wait is true, block until a new attempt of the task completes and return
 * its result; otherwise return immediately. A failed attempt does not remove
 * the task: the destroyer keeps retrying it in the background. If the destroyer
 * is not started, return -DER_CONT_DESTROYING.
 */
static int
cont_destroyer_request(struct cont_svc *svc, uuid_t cont_uuid, bool wait)
{
	struct cont_destroyer      *destroyer = &svc->cs_destroyer;
	struct cont_pool_metrics   *metrics   = svc->cs_pool->sp_metrics[DAOS_CONT_MODULE];
	struct cont_destroyer_task *task;
	uint32_t                    attempts;
	int                         rc = 0;

	ABT_mutex_lock(destroyer->csd_mutex);

	if (destroyer->csd_stop) {
		/*
		 * Actually, we should never reach here with the current PS
		 * leader code, which drains all leader references before
		 * stopping the destroyer.
		 */
		rc = -DER_NOTLEADER;
		goto out;
	}

	if (destroyer->csd_ult == ABT_THREAD_NULL) {
		D_DEBUG(DB_MD, DF_CONT ": destroyer not started\n",
			DP_CONT(svc->cs_pool_uuid, cont_uuid));
		rc = -DER_CONT_DESTROYING;
		goto out;
	}

	task = cont_destroyer_task_lookup(destroyer, cont_uuid);
	if (task != NULL)
		goto found;

	D_ALLOC_PTR(task);
	if (task == NULL) {
		rc = -DER_NOMEM;
		goto out;
	}
	D_INIT_LIST_HEAD(&task->csdt_link);
	task->csdt_svc = svc;
	uuid_copy(task->csdt_cont_uuid, cont_uuid);
	task->csdt_ref     = 1; /* the list's */
	task->csdt_backoff = CONT_DESTROYER_BACKOFF_MIN;
	cont_destroyer_task_enqueue(destroyer, task);
	d_tm_inc_gauge(metrics->destroyer_tasks, 1);
	ABT_cond_broadcast(destroyer->csd_cond);

found:
	if (!wait)
		goto out;

	/* Make the task due now. */
	if (task->csdt_state == CONT_DESTROYER_TASK_IDLE &&
	    task->csdt_next_attempt > daos_getmtime_coarse()) {
		task->csdt_next_attempt = 0;
		cont_destroyer_task_enqueue(destroyer, task);
		ABT_cond_broadcast(destroyer->csd_cond);
	}

	/* Wait for a new attempt to complete, so that we have a valid result. */
	task->csdt_ref++;
	attempts = task->csdt_attempts;
	while (task->csdt_attempts == attempts)
		ABT_cond_wait(destroyer->csd_cond, destroyer->csd_mutex);
	rc = task->csdt_rc;
	cont_destroyer_task_put(task);

out:
	ABT_mutex_unlock(destroyer->csd_mutex);
	return rc;
}

struct cont_destroyer_iter_args {
	struct cont_svc *cdia_svc;
	struct rdb_tx   *cdia_tx;
	int              cdia_count;
};

static int
cont_destroyer_iter_cb(daos_handle_t ih, d_iov_t *key, d_iov_t *val, void *varg)
{
	struct cont_destroyer_iter_args *args = varg;
	struct cont_svc                 *svc  = args->cdia_svc;
	uuid_t                           cont_uuid;
	rdb_path_t                       prop;
	container_flags_t                flags;
	d_iov_t                          k;
	d_iov_t                          v;
	int                              rc;

	if (key->iov_len != sizeof(uuid_t)) {
		D_ERROR(DF_UUID ": invalid key size: key=" DF_U64 "\n", DP_UUID(svc->cs_pool_uuid),
			key->iov_len);
		return -DER_IO;
	}
	uuid_copy(cont_uuid, key->iov_buf);

	d_iov_set(&k, cont_uuid, sizeof(uuid_t));
	rc = rdb_path_clone(&svc->cs_conts, &prop);
	if (rc != 0)
		return rc;
	rc = rdb_path_push(&prop, &k);
	if (rc != 0) {
		rdb_path_fini(&prop);
		return rc;
	}

	d_iov_set(&v, &flags, sizeof(flags));
	rc = rdb_tx_lookup(args->cdia_tx, &prop, &ds_cont_prop_ghce, &v);
	rdb_path_fini(&prop);
	if (rc != 0)
		return rc;
	if (!(flags & CONTAINER_F_DESTROYING))
		return 0;

	D_DEBUG(DB_MD, DF_CONT ": request destruction\n", DP_CONT(svc->cs_pool_uuid, cont_uuid));

	rc = cont_destroyer_request(svc, cont_uuid, false /* wait */);
	if (rc != 0) {
		DL_ERROR(rc, DF_CONT ": failed to schedule destruction on step-up",
			 DP_CONT(svc->cs_pool_uuid, cont_uuid));
		return rc;
	}

	args->cdia_count++;

	/* Since we haven't yielded, no need to call rdb_tx_revalidate. */
	return 0;
}

/*
 * Start the destroyer ULT, then scan the container KVS and request the
 * destruction of all DESTROYING containers.
 */
static int
cont_destroyer_start(struct cont_svc *svc)
{
	struct cont_destroyer          *destroyer = &svc->cs_destroyer;
	struct rdb_tx                   tx;
	struct cont_destroyer_iter_args args = {0};
	int                             rc;

	D_DEBUG(DB_MD, DF_UUID ": starting destroyer\n", DP_UUID(svc->cs_pool_uuid));

	ABT_mutex_lock(destroyer->csd_mutex);
	D_ASSERT(!destroyer->csd_stop);
	D_ASSERT(d_list_empty(&destroyer->csd_idle));
	D_ASSERT(d_list_empty(&destroyer->csd_bcasting));
	D_ASSERT(d_list_empty(&destroyer->csd_bcasted));
	D_ASSERT(destroyer->csd_inflight == 0);
	D_ASSERT(destroyer->csd_ult == ABT_THREAD_NULL);
	ABT_mutex_unlock(destroyer->csd_mutex);

	rc = dss_ult_create(cont_destroyer_ult, svc, DSS_XS_SYS, 0, 0, &destroyer->csd_ult);
	if (rc != 0) {
		DL_ERROR(rc, DF_UUID ": failed to start destroyer", DP_UUID(svc->cs_pool_uuid));
		return rc;
	}

	rc = rdb_tx_begin(svc->cs_rsvc->s_db, svc->cs_rsvc->s_term, &tx);
	if (rc != 0)
		goto err_ult;
	ABT_rwlock_rdlock(svc->cs_lock);

	args.cdia_svc   = svc;
	args.cdia_count = 0;
	args.cdia_tx    = &tx;

	rc = rdb_tx_iterate(&tx, &svc->cs_conts, false /* backward */, cont_destroyer_iter_cb,
			    &args);

	ABT_rwlock_unlock(svc->cs_lock);
	rdb_tx_end(&tx);
	if (rc != 0) {
		DL_ERROR(rc, DF_UUID ": failed to scan containers", DP_UUID(svc->cs_pool_uuid));
		goto err_ult;
	}

	if (args.cdia_count > 0)
		D_DEBUG(DB_MD, DF_UUID ": requested %d container destructions\n",
			DP_UUID(svc->cs_pool_uuid), args.cdia_count);
	return 0;

err_ult:
	cont_destroyer_stop(svc);
	return rc;
}

static bool
cont_destroyer_started(struct cont_svc *svc)
{
	struct cont_destroyer *destroyer = &svc->cs_destroyer;
	bool                   started;

	ABT_mutex_lock(destroyer->csd_mutex);
	started = (destroyer->csd_ult != ABT_THREAD_NULL);
	ABT_mutex_unlock(destroyer->csd_mutex);
	return started;
}

static void
cont_destroyer_stop(struct cont_svc *svc)
{
	struct cont_destroyer *destroyer = &svc->cs_destroyer;

	D_DEBUG(DB_MD, DF_UUID ": stopping destroyer\n", DP_UUID(svc->cs_pool_uuid));

	ABT_mutex_lock(destroyer->csd_mutex);
	D_ASSERT(destroyer->csd_ult != ABT_THREAD_NULL);
	destroyer->csd_stop = true;
	ABT_cond_broadcast(destroyer->csd_cond);
	ABT_mutex_unlock(destroyer->csd_mutex);

	/* The ULT drops all tasks on its way out. */
	ABT_thread_free(&destroyer->csd_ult);
	destroyer->csd_ult = ABT_THREAD_NULL;

	ABT_mutex_lock(destroyer->csd_mutex);
	D_ASSERT(d_list_empty(&destroyer->csd_idle));
	D_ASSERT(d_list_empty(&destroyer->csd_bcasted));
	destroyer->csd_stop = false;
	ABT_mutex_unlock(destroyer->csd_mutex);
}

struct cont_track_eph_leader *
cont_track_eph_leader_lookup(struct cont_svc *cont_svc, uuid_t cont_uuid)
{
	d_list_t *hlink;

	/* The deleted ones are not in the hash table, see cont_track_eph_leader_mark_deleted(). */
	hlink = d_hash_rec_find(&cont_svc->cs_cont_ephs_leader_hash, cont_uuid, sizeof(uuid_t));
	if (hlink == NULL)
		return NULL;

	return eph_ldr_hlink2ptr(hlink);
}

/* Set cte_deleted flag to destroy it inside cont_track_eph_leader_ult() to avoid list
 * iteration broken, and make it invisible to cont_track_eph_leader_lookup().
 */
static void
cont_track_eph_leader_mark_deleted(struct cont_svc *svc, struct cont_track_eph_leader *eph_ldr)
{
	if (eph_ldr->cte_deleted)
		return;

	eph_ldr->cte_deleted = 1;
	d_hash_rec_delete_at(&svc->cs_cont_ephs_leader_hash, &eph_ldr->cte_hlink);
}

static int
cont_track_eph_leader_alloc(struct cont_svc *cont_svc, uuid_t cont_uuid,
			    struct cont_track_eph_leader **leader_p)
{
	struct cont_track_eph_leader	*eph_ldr = NULL;
	struct pool_domain		*doms;
	int				 rank_nr;
	int				 rc = 0;
	int			i;

	D_ALLOC_PTR(eph_ldr);
	if (eph_ldr == NULL)
		return -DER_NOMEM;

	D_ASSERT(cont_svc->cs_pool->sp_map != NULL);
	rank_nr = pool_map_find_ranks(cont_svc->cs_pool->sp_map, PO_COMP_ID_ALL, &doms);
	if (rank_nr < 0)
		D_GOTO(out, rc = rank_nr);

	D_ALLOC_ARRAY(eph_ldr->cte_server_ephs, rank_nr);
	if (eph_ldr->cte_server_ephs == NULL)
		D_GOTO(out, rc = -DER_NOMEM);

	uuid_copy(eph_ldr->cte_cont_uuid, cont_uuid);
	eph_ldr->cte_servers_num = rank_nr;
	eph_ldr->cte_current_ec_agg_eph = 0;
	eph_ldr->cte_rdb_ec_agg_eph     = 0;
	eph_ldr->cte_ec_agg_warn_slug_ts = daos_gettime_coarse();
	for (i = 0; i < rank_nr; i++) {
		eph_ldr->cte_server_ephs[i].re_rank = doms[i].do_comp.co_rank;
		eph_ldr->cte_server_ephs[i].re_ec_agg_eph = 0;
		eph_ldr->cte_server_ephs[i].re_stable_eph = 0;
		eph_ldr->cte_server_ephs[i].re_ec_agg_eph_update_ts =
		    eph_ldr->cte_ec_agg_warn_slug_ts;
	}
	D_INIT_LIST_HEAD(&eph_ldr->cte_hlink);
	rc = d_hash_rec_insert(&cont_svc->cs_cont_ephs_leader_hash, eph_ldr->cte_cont_uuid,
			       sizeof(uuid_t), &eph_ldr->cte_hlink, true /* exclusive */);
	if (rc != 0)
		D_GOTO(out, rc);
	d_list_add(&eph_ldr->cte_list, &cont_svc->cs_cont_ephs_leader_list);
	*leader_p = eph_ldr;
out:
	if (rc) {
		if (eph_ldr)
			D_FREE(eph_ldr->cte_server_ephs);
		D_FREE(eph_ldr);
	}

	return rc;
}

static void
cont_track_eph_leader_delete(struct cont_svc *svc, uuid_t cont_uuid)
{
	struct cont_track_eph_leader	*eph_ldr;

	eph_ldr = cont_track_eph_leader_lookup(svc, cont_uuid);
	if (eph_ldr == NULL)
		return;

	cont_track_eph_leader_mark_deleted(svc, eph_ldr);
}

/**
 * Update the epoch (by rank) on the leader of container service, which
 * will be called by IV update on the leader.
 */
int
ds_cont_leader_update_track_eph(uuid_t pool_uuid, uuid_t cont_uuid, d_rank_t rank,
				daos_epoch_t ec_agg_eph, daos_epoch_t stable_eph)
{
	struct cont_svc			*svc;
	struct rdb_tx                    tx;
	struct cont_track_eph_leader	*eph_ldr;
	struct cont                     *cont = NULL;
	int				 rc;
	bool				 retried = false;
	int				 i;

	rc = cont_svc_lookup_leader(pool_uuid, 0 /* id */, &svc, NULL /* hint */);
	if (rc != 0)
		return rc;

retry:
	eph_ldr = cont_track_eph_leader_lookup(svc, cont_uuid);
	if (eph_ldr == NULL) {
		/* check container's existence before creating cont_track_eph_leader */
		rc = rdb_tx_begin(svc->cs_rsvc->s_db, svc->cs_rsvc->s_term, &tx);
		if (rc != 0)
			D_GOTO(out_put, rc);

		ABT_rwlock_rdlock(svc->cs_lock);
		rc = cont_lookup(&tx, svc, cont_uuid, &cont);
		ABT_rwlock_unlock(svc->cs_lock);
		rdb_tx_end(&tx);
		if (rc != 0) {
			DL_CDEBUG(rc == -DER_NONEXIST || rc == -DER_CONT_DESTROYING, DB_MD,
				  DLOG_ERR, rc, DF_CONT " cont_lookup failed",
				  DP_CONT(pool_uuid, cont_uuid));
			D_GOTO(out_put, rc);
		}
		cont_put(cont);

		eph_ldr = cont_track_eph_leader_lookup(svc, cont_uuid);
		if (eph_ldr == NULL) {
			rc = cont_track_eph_leader_alloc(svc, cont_uuid, &eph_ldr);
			if (rc)
				D_GOTO(out_put, rc);
		}
	}

	for (i = 0; i < eph_ldr->cte_servers_num; i++) {
		if (eph_ldr->cte_server_ephs[i].re_rank == rank) {
			/* A zero report means a target of this rank was just (re)started
			 * and waits for the boundary, take it as is.
			 */
			if (eph_ldr->cte_server_ephs[i].re_ec_agg_eph < ec_agg_eph ||
			    ec_agg_eph == 0) {
				eph_ldr->cte_server_ephs[i].re_ec_agg_eph = ec_agg_eph;
				eph_ldr->cte_server_ephs[i].re_ec_agg_eph_update_ts =
				    daos_gettime_coarse();
			}
			if (eph_ldr->cte_server_ephs[i].re_stable_eph < stable_eph)
				eph_ldr->cte_server_ephs[i].re_stable_eph = stable_eph;
			break;
		}
	}

	if (i == eph_ldr->cte_servers_num) {
		if (!retried) {
			D_DEBUG(DB_MD, "rank %u ec_agg_eph "DF_X64", stable_eph "DF_X64
				" retry for"DF_CONT"\n", rank, ec_agg_eph, stable_eph,
				DP_CONT(pool_uuid, cont_uuid));
			retried = true;
			cont_track_eph_leader_mark_deleted(svc, eph_ldr);
			goto retry;
		} else {
			D_WARN("rank %u ec_agg_eph "DF_X64", stable_eph "DF_X64
			       " does not exist for "DF_CONT"\n", rank, ec_agg_eph, stable_eph,
			       DP_CONT(pool_uuid, cont_uuid));
		}
	} else {
		D_DEBUG(DB_MD, DF_CONT" update eph rank %u ec_agg_eph "DF_X64
			", stable_eph "DF_X64".\n", DP_CONT(pool_uuid, cont_uuid),
			rank, ec_agg_eph, stable_eph);
	}

out_put:
	cont_svc_put_leader(svc);
	return rc;
}

struct refresh_track_eph_arg {
	uuid_t		 pool_uuid;
	uuid_t		 cont_uuid;
	daos_epoch_t	 min_ec_agg_eph;
	daos_epoch_t	 min_stable_eph;
	/* Version of the pool map which min_stable_eph was computed with, 0 if unknown. */
	uint32_t         map_ver;
};

/*
 * Whether this target may take a global stable epoch which the leader computed with the pool
 * map of \a map_ver. The epoch is the minimum over the ranks which are not excluded in that
 * map, so it covers this target only if the target is UPIN in a map which is not older:
 * - An excluded target must keep the global stable epoch it had, that is what an incremental
 *   reintegration pulls from.
 * - A target which has not got the map that excludes it still sees itself as UPIN, while the
 *   leader does not wait for its report anymore.
 * A leader which does not send the version (\a map_ver is 0) cannot be checked.
 *
 * Called on the xstream of the target, with the current pool map rather than a copy taken
 * earlier on another xstream.
 */
static bool
cont_stable_eph_allowed(struct ds_pool *pool, uint32_t map_ver)
{
	struct pool_target *tgt     = NULL;
	bool                allowed = false;
	int                 rc;

	if (map_ver == 0)
		return false;

	ABT_rwlock_rdlock(pool->sp_lock);
	if (pool->sp_map != NULL && pool_map_get_version(pool->sp_map) >= map_ver) {
		rc = pool_map_find_target_by_rank_idx(pool->sp_map, dss_self_rank(),
						      dss_get_module_info()->dmi_tgt_id, &tgt);
		if (rc == 1)
			allowed = tgt->ta_comp.co_status == PO_COMP_ST_UPIN;
	}
	ABT_rwlock_unlock(pool->sp_lock);

	return allowed;
}

static int
cont_refresh_track_eph_one(void *data)
{
	struct refresh_track_eph_arg	*arg = data;
	struct ds_cont_child            *cont_child;
	int				 rc;

	rc = ds_cont_child_lookup(arg->pool_uuid, arg->cont_uuid, &cont_child);
	if (rc)
		return rc;

	D_DEBUG(DB_MD, DF_CONT": %s ec agg boundary eph "DF_X64"->"DF_X64", "
		": %s stable eph "DF_X64"->"DF_X64"\n",
		DP_CONT(arg->pool_uuid, arg->cont_uuid),
		cont_child->sc_ec_agg_eph_boundary < arg->min_ec_agg_eph ? "update" : "ignore",
		cont_child->sc_ec_agg_eph_boundary, arg->min_ec_agg_eph,
		cont_child->sc_global_stable_eph < arg->min_stable_eph ? "update" : "ignore",
		cont_child->sc_global_stable_eph, arg->min_stable_eph);

	if (cont_child->sc_ec_agg_eph_boundary < arg->min_ec_agg_eph &&
	    !DAOS_FAIL_CHECK(DAOS_CONT_EC_BOUNDARY_FREEZE))
		cont_child->sc_ec_agg_eph_boundary = arg->min_ec_agg_eph;

	cont_child->sc_ec_agg_eph_valid = 1;

	/*
	 * Only the global stable epoch is skipped if it is not allowed, the EC aggregation
	 * boundary above is always taken.
	 */
	if (cont_child->sc_global_stable_eph < arg->min_stable_eph &&
	    ds_pool_child_stable_gate_enter(cont_child->sc_pool)) {
		/*
		 * Inside the gate from the check to the value in DRAM: the update may yield
		 * before it is stored, and a preparation of the target which starts meanwhile
		 * waits for it before it reads or resets any stable epoch.
		 */
		if (cont_stable_eph_allowed(cont_child->sc_pool->spc_pool, arg->map_ver)) {
			rc = vos_cont_set_global_stable_epoch(cont_child->sc_hdl,
							      arg->min_stable_eph);
			if (rc == 0)
				cont_child->sc_global_stable_eph = arg->min_stable_eph;
			else
				rc = 0;
		}
		ds_pool_child_stable_gate_leave(cont_child->sc_pool);
	}

	ds_cont_child_put(cont_child);
	return rc;
}

/**
 * Refresh the EC aggregation boundary and the global stable epoch of a container on the
 * targets of this engine. \a map_ver is the version of the pool map which \a stable_eph was
 * computed with, see cont_stable_eph_allowed(); pass 0 with a zero \a stable_eph.
 */
int
ds_cont_tgt_refresh_track_eph(uuid_t pool_uuid, uuid_t cont_uuid, daos_epoch_t ec_agg_eph,
			      daos_epoch_t stable_eph, uint32_t map_ver)
{
	struct refresh_track_eph_arg	 arg;
	int                              rc;

	uuid_copy(arg.pool_uuid, pool_uuid);
	uuid_copy(arg.cont_uuid, cont_uuid);
	arg.min_ec_agg_eph = ec_agg_eph;
	arg.min_stable_eph = stable_eph;
	arg.map_ver        = map_ver;

	rc = ds_pool_thread_collective(
	    pool_uuid, PO_COMP_ST_NEW | PO_COMP_ST_DOWN | PO_COMP_ST_DOWNOUT,
	    cont_refresh_track_eph_one, &arg, DSS_ULT_DEEP_STACK | DSS_ULT_FL_PERIODIC);
	DL_CDEBUG(rc != 0 && !cont_gone_rc(rc), DLOG_ERR, DB_MD, rc,
		  DF_CONT ": refresh ec_agg_eph " DF_X64 ", "
			  "stable_eph " DF_X64,
		  DP_CONT(pool_uuid, cont_uuid), ec_agg_eph, stable_eph);

	return rc;
}

static int
cont_agg_eph_load(struct cont_svc *svc, uuid_t cont_uuid, uint64_t *ec_agg_eph)
{
	struct rdb_tx tx;
	struct cont  *cont = NULL;
	uint64_t      agg_eph;
	d_iov_t       value;
	int           rc;

	D_ASSERT(dss_get_module_info()->dmi_xs_id == 0);
	rc = rdb_tx_begin(svc->cs_rsvc->s_db, svc->cs_rsvc->s_term, &tx);
	if (rc != 0) {
		DL_CDEBUG(rc != -DER_NOTLEADER, DLOG_ERR, DB_MD, rc,
			  DF_CONT ": Failed to start rdb tx.",
			  DP_CONT(svc->cs_pool_uuid, cont_uuid));
		return rc;
	}

	ABT_rwlock_rdlock(svc->cs_lock);
	rc = cont_lookup(&tx, svc, cont_uuid, &cont);
	if (rc != 0) {
		DL_CDEBUG(rc != -DER_NONEXIST && rc != -DER_CONT_DESTROYING, DLOG_ERR, DB_MD, rc,
			  DF_CONT ": cont_lookup failed", DP_CONT(svc->cs_pool_uuid, cont_uuid));
		D_GOTO(out_lock, rc);
	}

	d_iov_set(&value, &agg_eph, sizeof(agg_eph));
	rc = rdb_tx_lookup(&tx, &cont->c_prop, &ds_cont_prop_ec_agg_eph, &value);
	DL_CDEBUG(rc != 0 && rc != -DER_NONEXIST && rc != -DER_NOTLEADER, DLOG_ERR, DB_MD, rc,
		  DF_CONT ": rdb_tx_lookup ec_agg_eph " DF_X64,
		  DP_CONT(svc->cs_pool_uuid, cont_uuid), agg_eph);
	if (rc == -DER_NONEXIST) {
		agg_eph = 0;
		rc      = 0;
	}
	if (rc == 0)
		*ec_agg_eph = agg_eph;
	cont_put(cont);

out_lock:
	ABT_rwlock_unlock(svc->cs_lock);
	rdb_tx_end(&tx);
	return rc;
}

int
ds_cont_ec_agg_eph_rdb_lookup(uuid_t pool_uuid, uuid_t cont_uuid, uint64_t *ec_agg_eph)
{
	struct cont_svc *svc;
	int              rc;

	rc = cont_svc_lookup_leader(pool_uuid, 0 /* id */, &svc, NULL);
	if (rc != 0) {
		DL_ERROR(rc, DF_CONT ": find leader failed.", DP_CONT(pool_uuid, cont_uuid));
		return rc;
	}

	rc = cont_agg_eph_load(svc, cont_uuid, ec_agg_eph);
	cont_svc_put_leader(svc);
	if (rc)
		DL_CDEBUG(rc != -DER_NONEXIST && rc != -DER_CONT_DESTROYING, DLOG_ERR, DB_MD, rc,
			  DF_CONT ": cont_agg_eph_load failed", DP_CONT(pool_uuid, cont_uuid));
	return rc;
}

static int
cont_agg_eph_store(struct cont_svc *svc, uuid_t cont_uuid, uint64_t ec_agg_eph, uint64_t *rdb_eph)
{
	struct rdb_tx tx;
	struct cont  *cont = NULL;
	d_iov_t       value;
	uint64_t      old_eph;
	int           rc;

	D_ASSERT(dss_get_module_info()->dmi_xs_id == 0);
	rc = rdb_tx_begin(svc->cs_rsvc->s_db, svc->cs_rsvc->s_term, &tx);
	if (rc != 0) {
		DL_CDEBUG(rc != -DER_NOTLEADER, DLOG_ERR, DB_MD, rc,
			  DF_CONT ": Failed to start rdb tx.",
			  DP_CONT(svc->cs_pool_uuid, cont_uuid));
		return rc;
	}

	ABT_rwlock_wrlock(svc->cs_lock);
	rc = cont_lookup(&tx, svc, cont_uuid, &cont);
	if (rc != 0) {
		DL_CDEBUG(rc != -DER_NONEXIST && rc != -DER_CONT_DESTROYING, DLOG_ERR, DB_MD, rc,
			  DF_CONT ": Failed to look container",
			  DP_CONT(svc->cs_pool_uuid, cont_uuid));
		D_GOTO(out_lock, rc);
	}

	d_iov_set(&value, &old_eph, sizeof(old_eph));
	rc = rdb_tx_lookup(&tx, &cont->c_prop, &ds_cont_prop_ec_agg_eph, &value);
	if (rc == -DER_NONEXIST) {
		rc      = 0;
		old_eph = 0;
	}
	if (rc != 0)
		goto out;

	*rdb_eph = old_eph;
	if (ec_agg_eph > old_eph) {
		d_iov_set(&value, &ec_agg_eph, sizeof(ec_agg_eph));
		rc = rdb_tx_update(&tx, &cont->c_prop, &ds_cont_prop_ec_agg_eph, &value);
		if (rc == 0)
			rc = rdb_tx_commit(&tx);
		if (rc == 0)
			*rdb_eph = ec_agg_eph;
	} else {
		D_DEBUG(DB_MD,
			DF_CONT ": bypass rdb update ec_agg_eph " DF_X64 ", in rdb eph " DF_X64,
			DP_CONT(svc->cs_pool_uuid, cont_uuid), ec_agg_eph, old_eph);
	}

out:
	DL_CDEBUG(rc != 0 && rc != -DER_NOTLEADER, DLOG_ERR, DB_MD, rc,
		  DF_CONT ": rdb_tx_update ec_agg_eph " DF_X64,
		  DP_CONT(svc->cs_pool_uuid, cont_uuid), ec_agg_eph);
	cont_put(cont);
out_lock:
	ABT_rwlock_unlock(svc->cs_lock);
	rdb_tx_end(&tx);
	return rc;
}

#define TRACK_EPH_INTV        (5ULL * 1000) /* ms interval to check */
#define TRACK_EPH_RESEND_INTV 30            /* seconds between resends of unchanged boundary */

static void
cont_agg_eph_sync(struct ds_pool *pool, struct cont_svc *svc)
{
	d_rank_list_t                    fail_ranks = {0};
	struct cont_track_eph_leader	*eph_ldr;
	struct cont_track_eph_leader	*tmp;
	uint64_t			 cur_eph, new_eph;
	daos_epoch_t			 min_ec_agg_eph;
	daos_epoch_t			 min_stable_eph;
	uint64_t                         cur_ts;
	bool                             resend;
	int				 i;
	int                              warn_slug_ranks = 8; /* 8 ranks at most */
	int                              cont_num        = 0;
	uint32_t                         map_ver;
	int				 rc = 0;

	/*
	 * The version is of the map which tells the excluded ranks: the targets check it
	 * before they take the global stable epoch, see cont_stable_eph_allowed(). No yield in
	 * between.
	 */
	rc      = map_ranks_failed(pool->sp_map, &fail_ranks);
	map_ver = pool_map_get_version(pool->sp_map);
	if (rc) {
		D_ERROR(DF_UUID ": ranks init failed: %d\n", DP_UUID(pool->sp_uuid), rc);
		return;
	}

	ABT_mutex_lock(svc->cs_cont_ephs_mutex);
	d_list_for_each_entry_safe(eph_ldr, tmp, &svc->cs_cont_ephs_leader_list, cte_list) {
		cont_num++;
		if (eph_ldr->cte_deleted) {
			d_list_del(&eph_ldr->cte_list);
			D_FREE(eph_ldr->cte_server_ephs);
			D_FREE(eph_ldr);
			continue;
		}

		if (eph_ldr->cte_rdb_ec_agg_eph == 0) {
			rc = cont_agg_eph_load(svc, eph_ldr->cte_cont_uuid,
					       &eph_ldr->cte_rdb_ec_agg_eph);
			if (rc) {
				if (rc == -DER_NONEXIST || rc == -DER_CONT_DESTROYING) {
					DL_INFO(rc, DF_CONT " container skipped",
						DP_CONT(svc->cs_pool_uuid, eph_ldr->cte_cont_uuid));
					continue;
				}
				DL_ERROR(rc, DF_CONT ": cont_agg_eph_load failed.",
					 DP_CONT(svc->cs_pool_uuid, eph_ldr->cte_cont_uuid));
			}
		}

		min_ec_agg_eph = DAOS_EPOCH_MAX;
		min_stable_eph = DAOS_EPOCH_MAX;
		cur_ts         = daos_gettime_coarse();
		if (ds_pool_is_rebuilding(pool) || pool->sp_reclaim == DAOS_RECLAIM_DISABLED) {
			eph_ldr->cte_ec_agg_warn_slug_ts = cur_ts;
			resend                           = false;
		} else {
			resend = true;
		}
		for (i = 0; i < eph_ldr->cte_servers_num; i++) {
			d_rank_t rank = eph_ldr->cte_server_ephs[i].re_rank;

			if (d_rank_in_rank_list(&fail_ranks, rank)) {
				D_DEBUG(DB_MD, DF_CONT " skip %u\n",
					DP_CONT(svc->cs_pool_uuid, eph_ldr->cte_cont_uuid), rank);
				continue;
			}

			if (cur_ts > eph_ldr->cte_ec_agg_warn_slug_ts + 600 &&
			    cur_ts > eph_ldr->cte_server_ephs[i].re_ec_agg_eph_update_ts + 600 &&
			    warn_slug_ranks > 0) {
				warn_slug_ranks--;
				D_WARN(DF_CONT ": Sluggish EC boundary report from rank %d, " DF_U64
					       " Seconds.",
				       DP_CONT(svc->cs_pool_uuid, eph_ldr->cte_cont_uuid), rank,
				       cur_ts -
					   eph_ldr->cte_server_ephs[i].re_ec_agg_eph_update_ts);
			}

			if (eph_ldr->cte_server_ephs[i].re_ec_agg_eph < min_ec_agg_eph)
				min_ec_agg_eph = eph_ldr->cte_server_ephs[i].re_ec_agg_eph;
			if (eph_ldr->cte_server_ephs[i].re_stable_eph < min_stable_eph)
				min_stable_eph = eph_ldr->cte_server_ephs[i].re_stable_eph;
		}

		/* A zero epoch means some (re)started target of that rank waits for the
		 * boundary. Periodically resend even an unchanged boundary to it, once
		 * rebuild is done and reclaim is enabled.
		 */
		resend = resend && min_ec_agg_eph == 0 &&
			 cur_ts - eph_ldr->cte_refresh_ts >= TRACK_EPH_RESEND_INTV;

		/* for reboot case the ea_rdb_eph possibly higher than min_eph */
		if (min_ec_agg_eph < eph_ldr->cte_rdb_ec_agg_eph)
			min_ec_agg_eph = eph_ldr->cte_rdb_ec_agg_eph;

		if (min_ec_agg_eph == eph_ldr->cte_current_ec_agg_eph &&
		    min_stable_eph == eph_ldr->cte_current_stable_eph &&
		    eph_ldr->cte_current_ec_agg_eph != 0 && !resend) {
			if (cont_num % 10 == 0)
				dss_sleep(0);
			continue;
		}

		/**
		 * NB: during extending or reintegration, the new
		 * server might cause the minimum epoch is less than
		 * cte_current_ec_agg_eph.
		 */
		D_DEBUG(DB_MD,
			DF_CONT " min_ec_agg_eph " DF_X64 " current " DF_X64
				", min_stable_eph " DF_X64 " current " DF_X64 ".\n",
			DP_CONT(svc->cs_pool_uuid, eph_ldr->cte_cont_uuid), min_ec_agg_eph,
			eph_ldr->cte_current_ec_agg_eph, min_stable_eph,
			eph_ldr->cte_current_stable_eph);

		cur_eph = d_hlc2sec(eph_ldr->cte_current_ec_agg_eph);
		new_eph = d_hlc2sec(min_ec_agg_eph);
		if (cur_eph && (new_eph > cur_eph) && (new_eph - cur_eph) >= 600 &&
		    (cur_ts - eph_ldr->cte_ec_agg_warn_slug_ts) >= (new_eph - cur_eph))
			D_WARN(DF_CONT ": Sluggish EC boundary reporting. "
				       "cur:" DF_U64 " new:" DF_U64 " gap:" DF_U64 "\n",
			       DP_CONT(svc->cs_pool_uuid, eph_ldr->cte_cont_uuid), cur_eph, new_eph,
			       new_eph - cur_eph);

		cur_eph = d_hlc2sec(eph_ldr->cte_current_stable_eph);
		new_eph = d_hlc2sec(min_stable_eph);
		if (cur_eph && new_eph > cur_eph && (new_eph - cur_eph) >= 600)
			D_WARN(DF_CONT ": Sluggish stable epoch reporting. "
				       "cur:" DF_U64 " new:" DF_U64 " gap:" DF_U64 "\n",
			       DP_CONT(svc->cs_pool_uuid, eph_ldr->cte_cont_uuid), cur_eph, new_eph,
			       new_eph - cur_eph);

		if (min_ec_agg_eph > eph_ldr->cte_rdb_ec_agg_eph) {
			rc = cont_agg_eph_store(svc, eph_ldr->cte_cont_uuid, min_ec_agg_eph,
						&eph_ldr->cte_rdb_ec_agg_eph);
			if (rc) {
				if (rc == -DER_NONEXIST || rc == -DER_CONT_DESTROYING) {
					DL_INFO(rc, DF_CONT " container skipped",
						DP_CONT(svc->cs_pool_uuid, eph_ldr->cte_cont_uuid));
					continue;
				}
				DL_ERROR(rc,
					 DF_CONT ": rdb_tx_update ec_agg_eph " DF_X64 " failed.",
					 DP_CONT(svc->cs_pool_uuid, eph_ldr->cte_cont_uuid),
					 min_ec_agg_eph);
			}
		}

		rc = cont_iv_track_eph_refresh(pool->sp_iv_ns, eph_ldr->cte_cont_uuid,
					       min_ec_agg_eph, min_stable_eph, map_ver,
					       svc->cs_cont_ephs_leader_req);
		if (rc) {
			DL_CDEBUG(cont_gone_rc(rc), DB_MD, DLOG_ERR, rc, DF_CONT ": refresh failed",
				  DP_CONT(svc->cs_pool_uuid, eph_ldr->cte_cont_uuid));

			/* If ULT is exiting, break out */
			if (rc == -DER_SHUTDOWN)
				break;

			/* If there are network error or pool map inconsistency,
			 * let's skip the following eph sync, which will fail
			 * anyway.
			 */
			if (daos_crt_network_error(rc) || rc == -DER_GRPVER) {
				D_INFO(DF_UUID ": skip refresh due to: " DF_RC "\n",
				       DP_UUID(svc->cs_pool_uuid), DP_RC(rc));
				break;
			}

			continue;
		}
		eph_ldr->cte_current_ec_agg_eph = min_ec_agg_eph;
		eph_ldr->cte_current_stable_eph = min_stable_eph;
		eph_ldr->cte_refresh_ts         = daos_gettime_coarse();
	}
	ABT_mutex_unlock(svc->cs_cont_ephs_mutex);

	map_ranks_fini(&fail_ranks);
}

int
ds_cont_svc_refresh_agg_eph(uuid_t pool_uuid)
{
	struct cont_svc *svc;
	int              rc;

	rc = cont_svc_lookup_leader(pool_uuid, 0 /* id */, &svc, NULL /* hint */);
	if (rc != 0)
		return rc;

	cont_agg_eph_sync(svc->cs_pool, svc);

	cont_svc_put_leader(svc);
	return 0;
}

static void
cont_track_eph_leader_ult(void *arg)
{
	struct cont_svc              *svc  = arg;
	struct ds_pool               *pool = svc->cs_pool;
	struct cont_track_eph_leader *eph_ldr;
	struct cont_track_eph_leader *tmp;
	int                           rc = 0;

	if (svc->cs_cont_ephs_leader_req == NULL)
		goto out;

	while (!dss_ult_exiting(svc->cs_cont_ephs_leader_req)) {
		cont_agg_eph_sync(pool, svc);

		if (dss_ult_exiting(svc->cs_cont_ephs_leader_req))
			break;

		sched_req_sleep(svc->cs_cont_ephs_leader_req, TRACK_EPH_INTV);
	}

out:
	D_DEBUG(DB_MD, DF_UUID": stop eph ult: rc %d\n",
		DP_UUID(svc->cs_pool_uuid), rc);

	d_list_for_each_entry_safe(eph_ldr, tmp, &svc->cs_cont_ephs_leader_list, cte_list) {
		cont_track_eph_leader_mark_deleted(svc, eph_ldr);
		d_list_del(&eph_ldr->cte_list);
		D_FREE(eph_ldr->cte_server_ephs);
		D_FREE(eph_ldr);
	}
}

static int
cont_svc_eph_track_leader_start(struct cont_svc *svc)
{
	struct sched_req_attr	attr;
	uuid_t			anonym_uuid;

	D_INIT_LIST_HEAD(&svc->cs_cont_ephs_leader_list);

	D_ASSERT(svc->cs_cont_ephs_leader_req == NULL);
	uuid_clear(anonym_uuid);
	sched_req_attr_init(&attr, SCHED_REQ_ANONYM, &anonym_uuid);
	svc->cs_cont_ephs_leader_req =
	    sched_create_ult(&attr, cont_track_eph_leader_ult, svc, DSS_DEEP_STACK_SZ);
	if (svc->cs_cont_ephs_leader_req == NULL) {
		D_ERROR(DF_UUID" Failed to create EC leader eph ULT.\n",
			DP_UUID(svc->cs_pool_uuid));
		return -DER_NOMEM;
	}

	return 0;
}

static void
cont_svc_eph_track_leader_stop(struct cont_svc *svc)
{
	D_DEBUG(DB_MD, DF_UUID" wait for ec agg leader stop\n",
		DP_UUID(svc->cs_pool_uuid));

	if (svc->cs_cont_ephs_leader_req == NULL)
		return;

	D_DEBUG(DB_MD, DF_UUID" Stopping EC query ULT\n",
		DP_UUID(svc->cs_pool_uuid));

	sched_req_wait(svc->cs_cont_ephs_leader_req, true);
	sched_req_put(svc->cs_cont_ephs_leader_req);
	svc->cs_cont_ephs_leader_req = NULL;
}

static int
cont_lookup_internal(struct rdb_tx *tx, const struct cont_svc *svc, const uuid_t uuid,
		     bool include_destroying, struct cont **cont)
{
	struct cont    *p;
	d_iov_t		key;
	d_iov_t		tmp;
	int		rc;

	d_iov_set(&key, (void *)uuid, sizeof(uuid_t));
	d_iov_set(&tmp, NULL, 0);
	/* check if the container exists or not */
	rc = rdb_tx_lookup(tx, &svc->cs_conts, &key, &tmp);
	if (rc != 0)
		D_GOTO(err, rc);

	D_ALLOC_PTR(p);
	if (p == NULL) {
		D_GOTO(err, rc = -DER_NOMEM);
	}

	uuid_copy(p->c_uuid, uuid);
	p->c_svc = (struct cont_svc *)svc;

	/* c_prop */
	rc = rdb_path_clone(&svc->cs_conts, &p->c_prop);
	if (rc != 0)
		D_GOTO(err_p, rc);
	rc = rdb_path_push(&p->c_prop, &key);
	if (rc != 0)
		goto err_prop;

	if (!include_destroying) {
		container_flags_t flags;

		d_iov_set(&tmp, &flags, sizeof(flags));
		rc = rdb_tx_lookup(tx, &p->c_prop, &ds_cont_prop_ghce, &tmp);
		if (rc != 0) {
			if (rc == -DER_NONEXIST) {
				D_ERROR(DF_CONT ": container property ghce not found\n",
					DP_CONT(svc->cs_pool_uuid, p->c_uuid));
				/* It is the property that doesn't exist, not the container. */
				rc = -DER_IO;
			}
			goto err_prop;
		}
		if (flags & CONTAINER_F_DESTROYING) {
			D_DEBUG(DB_MD, DF_CONT ": ignore destroying\n",
				DP_CONT(svc->cs_pool_uuid, p->c_uuid));
			rc = -DER_CONT_DESTROYING;
			goto err_prop;
		}
	}

	/* c_snaps */
	rc = rdb_path_clone(&p->c_prop, &p->c_snaps);
	if (rc != 0)
		goto err_prop;
	rc = rdb_path_push(&p->c_snaps, &ds_cont_prop_snapshots);
	if (rc != 0)
		D_GOTO(err_snaps, rc);

	/* c_user */
	rc = rdb_path_clone(&p->c_prop, &p->c_user);
	if (rc != 0)
		D_GOTO(err_snaps, rc);
	rc = rdb_path_push(&p->c_user, &ds_cont_attr_user);
	if (rc != 0)
		D_GOTO(err_user, rc);

	/* c_hdls */
	rc = rdb_path_clone(&p->c_prop, &p->c_hdls);
	if (rc != 0)
		D_GOTO(err_user, rc);
	rc = rdb_path_push(&p->c_hdls, &ds_cont_prop_handles);
	if (rc != 0)
		D_GOTO(err_hdls, rc);

	/* c_oit_oids */
	rc = rdb_path_clone(&p->c_prop, &p->c_oit_oids);
	if (rc != 0)
		D_GOTO(err_hdls, rc);
	rc = rdb_path_push(&p->c_oit_oids, &ds_cont_prop_oit_oids);
	if (rc != 0)
		D_GOTO(err_oit_oids, rc);

	*cont = p;
	return 0;

err_oit_oids:
	rdb_path_fini(&p->c_oit_oids);
err_hdls:
	rdb_path_fini(&p->c_hdls);
err_user:
	rdb_path_fini(&p->c_user);
err_snaps:
	rdb_path_fini(&p->c_snaps);
err_prop:
	rdb_path_fini(&p->c_prop);
err_p:
	D_FREE(p);
err:
	return rc;
}

int
cont_lookup(struct rdb_tx *tx, const struct cont_svc *svc, const uuid_t uuid, struct cont **cont)
{
	return cont_lookup_internal(tx, svc, uuid, false /* include_destroying */, cont);
}

static int
cont_lookup_bylabel(struct rdb_tx *tx, const struct cont_svc *svc,
		    const char *label, struct cont **cont)
{
	size_t		label_len;
	uuid_t		uuid;
	d_iov_t		key;
	d_iov_t		val;
	int		rc;

	label_len = strnlen(label, DAOS_PROP_MAX_LABEL_BUF_LEN);
	if (!label || (label_len == 0) || (label_len > DAOS_PROP_LABEL_MAX_LEN))
		return -DER_INVAL;

	/* Look up container UUID by label */
	d_iov_set(&key, (void *)label, label_len);
	d_iov_set(&val, (void *)uuid, sizeof(uuid_t));
	rc = rdb_tx_lookup(tx, &svc->cs_uuids, &key, &val);
	D_DEBUG(DB_MD, DF_UUID":lookup (len %zu) label=%s -> cuuid="DF_UUID
		", rc=%d\n", DP_UUID(svc->cs_pool_uuid), key.iov_len, label,
		DP_UUID(uuid), rc);
	if (rc != 0)
		return rc;

	/* Look up container by UUID */
	rc = cont_lookup(tx, svc, uuid, cont);
	if (rc != 0)
		return rc;

	D_DEBUG(DB_MD, DF_CONT": successfully found container %s\n",
		DP_CONT(svc->cs_pool_uuid, (*cont)->c_uuid), label);
	return 0;
}

void
cont_put(struct cont *cont)
{
	rdb_path_fini(&cont->c_oit_oids);
	rdb_path_fini(&cont->c_hdls);
	rdb_path_fini(&cont->c_user);
	rdb_path_fini(&cont->c_snaps);
	rdb_path_fini(&cont->c_prop);
	D_FREE(cont);
}

static bool
cont_status_is_healthy(daos_prop_t *prop, uint32_t *pm_ver)
{
	struct daos_prop_entry	*entry;
	struct daos_co_status	 stat = { 0 };

	entry = daos_prop_entry_get(prop, DAOS_PROP_CO_STATUS);
	D_ASSERT(entry != NULL);

	daos_prop_val_2_co_status(entry->dpe_val, &stat);
	if (pm_ver != NULL)
		*pm_ver = stat.dcs_pm_ver;
	return (stat.dcs_status == DAOS_PROP_CO_HEALTHY);
}

static void
cont_status_set_unclean(daos_prop_t *prop)
{
	struct daos_prop_entry	*pentry;
	struct daos_co_status	 stat;

	pentry = daos_prop_entry_get(prop, DAOS_PROP_CO_STATUS);
	D_ASSERT(pentry != NULL);
	daos_prop_val_2_co_status(pentry->dpe_val, &stat);
	stat.dcs_status = DAOS_PROP_CO_UNCLEAN;
	pentry->dpe_val = daos_prop_co_status_2_val(&stat);
}

static int
check_hdl_compatibility(struct rdb_tx *tx, struct cont *cont, uint64_t flags)
{
	d_iov_t	key;
	d_iov_t	value;
	int	rc;

	/* Is there any existing handle for the container? */
	d_iov_set(&key, NULL, 0);
	d_iov_set(&value, NULL, 0);
	rc = rdb_tx_fetch(tx, &cont->c_hdls, RDB_PROBE_FIRST, NULL /* key_in */, &key, &value);
	if (rc == -DER_NONEXIST) {
		return 0;
	} else if (rc != 0) {
		D_ERROR(DF_CONT": fetch first handle key: "DF_RC"\n",
			DP_CONT(cont->c_svc->cs_pool_uuid, cont->c_uuid), DP_RC(rc));
		return rc;
	}

	if (flags & DAOS_COO_EX) {
		/* An exclusive open is incompatible with any existing handle. */
		D_DEBUG(DB_MD, DF_CONT": found existing handle\n",
			DP_CONT(cont->c_svc->cs_pool_uuid, cont->c_uuid));
		return -DER_BUSY;
	}

	/*
	 * A non-exclusive open is incompatible with an exclusive handle. We
	 * need to look up the flags of the existing handle we've just found.
	 */
	d_iov_set(&value, NULL, sizeof(struct container_hdl));
	rc = rdb_tx_lookup(tx, &cont->c_svc->cs_hdls, &key, &value);
	if (rc != 0) {
		DL_ERROR(rc, DF_CONT ": look up first handle value",
			 DP_CONT(cont->c_svc->cs_pool_uuid, cont->c_uuid));
		return rc;
	}
	if (((struct container_hdl *)value.iov_buf)->ch_flags & DAOS_COO_EX) {
		D_DEBUG(DB_MD, DF_CONT": found existing exclusive handle\n",
			DP_CONT(cont->c_svc->cs_pool_uuid, cont->c_uuid));
		return -DER_BUSY;
	}

	return 0;
}

static int
cont_open(struct rdb_tx *tx, struct ds_pool_hdl *pool_hdl, struct cont *cont, crt_rpc_t *rpc,
	  bool dup_op, struct ds_pool_svc_op_val *op_val)
{
	struct cont_op_in       *in  = crt_req_get(rpc);
	struct cont_open_v8_out *out = crt_reply_get(rpc);
	d_iov_t			key;
	d_iov_t			value;
	daos_prop_t	       *prop = NULL;
	struct container_hdl     chdl;
	char			zero = 0;
	int                     rc   = 0;
	struct d_ownership	owner;
	struct daos_acl	       *acl;
	bool			is_healthy;
	bool			cont_hdl_opened = false;
	uint32_t		stat_pm_ver = 0;
	uint64_t		sec_capas = 0;
	uint32_t		snap_count;
	uint32_t		nhandles;
	struct co_md_times      mdtimes;
	const uint64_t		NOSTAT = (DAOS_COO_RO | DAOS_COO_RO_MDSTATS);
	bool                    update_otime;
	bool                    lookup_out_fields = true;
	uint64_t                flags;
	uint64_t                prop_bits;
	uint32_t		pool_global_version = cont->c_svc->cs_pool->sp_global_version;

	cont_open_in_get_data(rpc, &flags, &prop_bits, NULL);
	update_otime = ((flags & NOSTAT) == NOSTAT) ? false : true;

	D_DEBUG(DB_MD, DF_CONT ": processing rpc: %p hdl=" DF_UUID " flags=" DF_X64 "\n",
		DP_CONT(pool_hdl->sph_pool->sp_uuid, cont->c_uuid), rpc, DP_UUID(in->ci_hdl),
		flags);

	if (dup_op) {
		if (op_val->ov_rc != 0)
			lookup_out_fields = false;
		goto out;
	}

	/* See if this container handle already exists. */
	d_iov_set(&key, in->ci_hdl, sizeof(uuid_t));
	d_iov_set(&value, &chdl, sizeof(chdl));
	rc = rdb_tx_lookup(tx, &cont->c_svc->cs_hdls, &key, &value);
	if (rc != -DER_NONEXIST) {
		D_DEBUG(DB_MD, DF_CONT "/" DF_UUID ": Container handle already open.\n",
			DP_CONT(pool_hdl->sph_pool->sp_uuid, cont->c_uuid), DP_UUID(in->ci_hdl));
		if (rc == 0 && chdl.ch_flags != flags) {
			D_ERROR(DF_CONT": found conflicting container handle\n",
				DP_CONT(cont->c_svc->cs_pool_uuid,
					cont->c_uuid));
			rc = -DER_EXIST;
		}
		D_GOTO(out, rc);
	}

	if (pool_global_version < DAOS_POOL_GLOBAL_VERSION_WITH_CONT_EX_EVICT &&
	    (flags & (DAOS_COO_EX | DAOS_COO_EVICT | DAOS_COO_EVICT_ALL))) {
		D_ERROR(DF_CONT": DAOS_COO_{EX,EVICT,EVICT_ALL} not supported in pool global "
			"version %u: pool global version >= %u required\n",
			DP_CONT(cont->c_svc->cs_pool_uuid, cont->c_uuid), pool_global_version,
			DAOS_POOL_GLOBAL_VERSION_WITH_CONT_EX_EVICT);
		rc = -DER_INVAL;
		goto out;
	}

	if (pool_hdl->sph_pool->sp_immutable && (flags & DAOS_COO_IO_BASE_MASK) != DAOS_COO_RO) {
		rc = -DER_NO_PERM;
		D_ERROR(DF_UUID "/" DF_UUID "/" DF_UUID ": failed to open the immutable "
			"container with flags " DF_X64 ", sec_capas " DF_X64 ": " DF_RC "\n",
			DP_UUID(cont->c_svc->cs_pool_uuid), DP_UUID(pool_hdl->sph_uuid),
			DP_UUID(cont->c_uuid), flags, pool_hdl->sph_sec_capas, DP_RC(rc));
		goto out;
	}

	/*
	 * Need props to check for pool redundancy requirements and access
	 * control.
	 */
	rc = cont_prop_read(tx, cont, DAOS_CO_QUERY_PROP_ALL, &prop, false);
	if (rc != 0)
		D_GOTO(out, rc);
	D_ASSERT(prop != NULL);
	D_ASSERT(prop->dpp_nr <= CONT_PROP_NUM);
	if (!(flags & DAOS_COO_NEW_LAYOUT)) {
		struct daos_prop_entry *entry;

		entry = daos_prop_entry_get(prop, DAOS_PROP_CO_OBJ_VERSION);
		if (entry && entry->dpe_val >= DAOS_POOL_OBJ_VERSION_2) {
			D_ERROR(DF_CONT ": refusing attempt to open with new layout: " DF_X64 "\n",
				DP_CONT(cont->c_svc->cs_pool_uuid, cont->c_uuid), entry->dpe_val);
			rc = -DER_NOTSUPPORTED;
			daos_prop_free(prop);
			D_GOTO(out, rc);
		}
	}

	get_cont_prop_access_info(prop, &owner, &acl);

	rc = ds_sec_cont_get_capabilities(flags, &pool_hdl->sph_cred, &owner, acl, &sec_capas);
	if (rc != 0) {
		D_ERROR(DF_CONT ": refusing attempt to open with flags " DF_X64 " error: " DF_RC
				"\n",
			DP_CONT(cont->c_svc->cs_pool_uuid, cont->c_uuid), flags, DP_RC(rc));
		daos_prop_free(prop);
		D_GOTO(out, rc);
	}

	D_DEBUG(DB_MD, DF_UUID "/" DF_UUID "/" DF_UUID ": opening container with flags "
		DF_X64", sec_capas " DF_X64 "/" DF_X64 "\n",
		DP_UUID(cont->c_svc->cs_pool_uuid), DP_UUID(pool_hdl->sph_uuid),
		DP_UUID(cont->c_uuid), flags, pool_hdl->sph_sec_capas, sec_capas);

	if ((flags & DAOS_COO_EVICT_ALL) && !ds_sec_cont_can_evict_all(sec_capas)) {
		D_ERROR(DF_CONT": permission denied evicting all handles\n",
			DP_CONT(cont->c_svc->cs_pool_uuid, cont->c_uuid));
		daos_prop_free(prop);
		rc = -DER_NO_PERM;
		goto out;
	}

	if (((flags & DAOS_COO_EX) && !ds_sec_cont_can_open_ex(sec_capas)) ||
	    ((flags & DAOS_COO_RW) && !ds_sec_cont_can_modify(sec_capas))) {
		rc = -DER_NO_PERM;
		D_ERROR(DF_UUID "/" DF_UUID "/" DF_UUID ": failed to open the container "
			"with flags " DF_X64 ", capas " DF_X64 "/" DF_X64 ": " DF_RC "\n",
			DP_UUID(cont->c_svc->cs_pool_uuid), DP_UUID(pool_hdl->sph_uuid),
			DP_UUID(cont->c_uuid), flags, pool_hdl->sph_sec_capas, sec_capas,
			DP_RC(rc));
		daos_prop_free(prop);
		goto out;
	}

	if (!ds_sec_cont_can_open(sec_capas)) {
		D_ERROR(DF_CONT ": permission denied opening with flags " DF_X64 "\n",
			DP_CONT(cont->c_svc->cs_pool_uuid, cont->c_uuid), flags);
		daos_prop_free(prop);
		D_GOTO(out, rc = -DER_NO_PERM);
	}

	if (flags & (DAOS_COO_EVICT | DAOS_COO_EVICT_ALL)) {
		rc = evict_hdls(tx, cont, true /* force */,
				(flags & DAOS_COO_EVICT_ALL) ? NULL : pool_hdl, rpc->cr_ctx,
				true /* remotely */);
		if (rc != 0) {
			daos_prop_free(prop);
			goto out;
		}
	}

	rc = check_hdl_compatibility(tx, cont, flags);
	if (rc != 0) {
		daos_prop_free(prop);
		goto out;
	}

	/* Determine pool meets container redundancy factor requirements */
	is_healthy = cont_status_is_healthy(prop, &stat_pm_ver);
	out->coo_op.co_map_version = stat_pm_ver;
	if (is_healthy) {
		int	rf, rlvl;

		rlvl = daos_cont_prop2redunlvl(prop);
		rf = daos_cont_prop2redunfac(prop);
		rc = ds_pool_rf_verify(pool_hdl->sph_pool, stat_pm_ver, rlvl, rf);
		if (rc == -DER_RF) {
			is_healthy = false;
		} else if (rc) {
			daos_prop_free(prop);
			goto out;
		}
	}
	if (!is_healthy && !(flags & DAOS_COO_FORCE)) {
		rc = -DER_RF;
		D_ERROR(DF_CONT ": RF broken, set DAOS_COO_FORCE to force "
				"cont_open, or clear DAOS_PROP_CO_STATUS prop" DF_RC "\n",
			DP_CONT(cont->c_svc->cs_pool_uuid, cont->c_uuid), DP_RC(rc));
		daos_prop_free(prop);
		goto out;
	}

	/* lookup metadata times (and pre-update open time to reflect this open operation.
	 * NB client/engine may have recent (protocol) versions, however the pool may not
	 * have been upgraded to new layout yet. mdtimes will be zeros in that case.
	 */
	rc = get_metadata_times(tx, cont, update_otime, false /* update_mtime */, &mdtimes);
	if (rc != 0) {
		daos_prop_free(prop);
		goto out;
	}

	/* include metadata times in reply (all clients speak protocol as of version 7) */
	if (opc_get(rpc->cr_opc) == CONT_OPEN) {
		out->coo_md_otime = mdtimes.otime;
		out->coo_md_mtime = mdtimes.mtime;
	}

	if (opc_get(rpc->cr_opc) == CONT_OPEN_BYLABEL) {
		struct cont_open_bylabel_v8_out *out_lbl = crt_reply_get(rpc);

		out_lbl->coo_md_otime = mdtimes.otime;
		out_lbl->coo_md_mtime = mdtimes.mtime;
	}

	/* query the container properties from RDB and update to IV */
	rc = cont_iv_prop_update(pool_hdl->sph_pool->sp_iv_ns,
				 cont->c_uuid, prop, true);
	daos_prop_free(prop);
	if (rc != 0) {
		DL_ERROR(rc, DF_CONT ": cont_iv_prop_update failed",
			 DP_CONT(cont->c_svc->cs_pool_uuid, cont->c_uuid));
		D_GOTO(out, rc);
	}

	/* update container capa to IV */
	rc = cont_iv_capability_update(pool_hdl->sph_pool->sp_iv_ns, in->ci_hdl, cont->c_uuid,
				       flags, sec_capas, stat_pm_ver);
	if (rc != 0) {
		DL_ERROR(rc, DF_CONT ": cont_iv_capability_update failed",
			 DP_CONT(cont->c_svc->cs_pool_uuid, cont->c_uuid));
		D_GOTO(out, rc);
	}
	cont_hdl_opened = true;

	if (DAOS_FAIL_CHECK(DAOS_CONT_OPEN_FAIL))
		D_GOTO(out, rc = -DER_IO);

	uuid_copy(chdl.ch_pool_hdl, pool_hdl->sph_uuid);
	uuid_copy(chdl.ch_cont, cont->c_uuid);
	chdl.ch_flags     = flags;
	chdl.ch_sec_capas = sec_capas;

	d_iov_set(&value, &chdl, sizeof(chdl));
	rc = rdb_tx_update(tx, &cont->c_svc->cs_hdls, &key, &value);
	if (rc != 0)
		D_GOTO(out, rc);

	/*
	 * Add the handle to the handle index KVS. The value is unused. (See
	 * the handle index KVS comment in srv_layout.h.)
	 */
	d_iov_set(&value, &zero, sizeof(zero));
	rc = rdb_tx_update(tx, &cont->c_hdls, &key, &value);
	if (rc != 0)
		goto out;

out:
	if (lookup_out_fields && (rc != 0))
		lookup_out_fields = false;

	if (lookup_out_fields) {
		/* Get nsnapshots */
		d_iov_set(&value, &snap_count, sizeof(snap_count));
		rc = rdb_tx_lookup(tx, &cont->c_prop, &ds_cont_prop_nsnapshots, &value);
		if (rc == -DER_SUCCESS) {
			out->coo_snap_count = snap_count;
			D_DEBUG(DB_MD, DF_CONT ": got nsnapshots=%u\n",
				DP_CONT(cont->c_svc->cs_pool_uuid, cont->c_uuid), snap_count);
		} else {
			DL_ERROR(rc, DF_CONT ": failed to lookup nsnapshots",
				 DP_CONT(cont->c_svc->cs_pool_uuid, cont->c_uuid));
		}
	}

	/* Get latest snapshot */
	if (lookup_out_fields && (rc == 0) && (snap_count > 0)) {
		d_iov_t		key_out;

		rc = rdb_tx_query_key_max(tx, &cont->c_snaps, &key_out);
		if (rc == -DER_SUCCESS) {
			out->coo_lsnapshot = *(uint64_t *)key_out.iov_buf;
			D_DEBUG(DB_MD, DF_CONT ": got lsnapshot=" DF_X64 "\n",
				DP_CONT(cont->c_svc->cs_pool_uuid, cont->c_uuid),
				out->coo_lsnapshot);
		} else {
			DL_ERROR(rc, DF_CONT ": failed to query lsnapshot",
				 DP_CONT(cont->c_svc->cs_pool_uuid, cont->c_uuid));
		}
	}

	if (lookup_out_fields && (rc == 0)) {
		enum nhandles_op get_nh_op = dup_op ? NHANDLES_GET : NHANDLES_PRE_INCREMENT;

		/* Get number of open handles (pre-incremented to include any new open) */
		rc = get_nhandles(tx, NULL /* nhc */, cont, get_nh_op, &nhandles);
		if (rc == -DER_SUCCESS) {
			out->coo_nhandles = nhandles;
			D_DEBUG(DB_MD, DF_CONT ": got nhandles=%u\n",
				DP_CONT(cont->c_svc->cs_pool_uuid, cont->c_uuid), nhandles);
		} else {
			DL_ERROR(rc, DF_CONT ": get_nhandles() failed",
				 DP_CONT(cont->c_svc->cs_pool_uuid, cont->c_uuid));
		}
	}

	if (lookup_out_fields && (rc == 0)) {
		/**
		 * Put requested properties in output.
		 * the allocated prop will be freed after rpc replied in
		 * ds_cont_op_handler.
		 */
		rc = cont_prop_read(tx, cont, prop_bits, &prop, true);
		if (rc == -DER_SUCCESS)
			out->coo_prop = prop;
	}
	if (rc != 0 && cont_hdl_opened)
		cont_iv_capability_invalidate(pool_hdl->sph_pool->sp_iv_ns, in->ci_hdl,
					      CRT_IV_SYNC_EAGER);
	D_DEBUG(DB_MD, DF_CONT ": replying rpc: %p " DF_RC "\n",
		DP_CONT(pool_hdl->sph_pool->sp_uuid, cont->c_uuid), rpc, DP_RC(rc));
	return rc;
}

static int
cont_close_recs(crt_context_t ctx, struct cont_svc *svc,
		struct cont_tgt_close_rec recs[], int nrecs)
{
	int	i;
	int	rc = 0;

	D_DEBUG(DB_MD, DF_CONT": closing: recs[0].hdl="DF_UUID
		" recs[0].hce="DF_U64" nrecs=%d\n",
		DP_CONT(svc->cs_pool_uuid, NULL), DP_UUID(recs[0].tcr_hdl),
		recs[0].tcr_hce, nrecs);

	/* update container capa to IV */
	for (i = 0; i < nrecs; i++) {
		rc = cont_iv_capability_invalidate(
				svc->cs_pool->sp_iv_ns,
				recs[i].tcr_hdl, CRT_IV_SYNC_EAGER);
		if (rc == -DER_SHUTDOWN) {
			/* If one of rank is being stopped, it may
			 * return -DER_SHUTDOWN, which can be ignored
			 * during capability invalidate.
			 */
			D_DEBUG(DB_MD, DF_CONT"/"DF_UUID" fail %d",
				DP_CONT(svc->cs_pool_uuid, NULL),
				DP_UUID(recs[i].tcr_hdl), rc);
			rc = 0;
		}
		if (rc)
			D_GOTO(out, rc);
	}

	if (DAOS_FAIL_CHECK(DAOS_CONT_CLOSE_FAIL_CORPC))
		rc = -DER_TIMEDOUT;
out:
	D_DEBUG(DB_MD, DF_CONT": bcasted: hdls[0]="DF_UUID" nhdls=%d: %d\n",
		DP_CONT(svc->cs_pool_uuid, NULL), DP_UUID(recs[0].tcr_hdl),
		nrecs, rc);
	return rc;
}

static int
cont_close_one_hdl(struct rdb_tx *tx, struct d_hash_table *nhc, struct cont_svc *svc,
		   crt_context_t ctx, const uuid_t uuid)
{
	d_iov_t			key;
	d_iov_t			value;
	struct container_hdl	chdl;
	struct cont	       *cont;
	int			rc;

	/* Look up the handle. */
	d_iov_set(&key, (void *)uuid, sizeof(uuid_t));
	d_iov_set(&value, &chdl, sizeof(chdl));
	rc = rdb_tx_lookup(tx, &svc->cs_hdls, &key, &value);
	if (rc != 0)
		return rc;

	rc = cont_lookup(tx, svc, chdl.ch_cont, &cont);
	if (rc != 0)
		return rc;

	/* Get, decrement/update number of open handles. Use nhandles cache if provided. */
	rc = get_nhandles(tx, nhc, cont, NHANDLES_PRE_DECREMENT, NULL /* nhandles */);
	if (rc != 0)
		goto out;

	rc = rdb_tx_delete(tx, &cont->c_hdls, &key);
	if (rc != 0)
		goto out;

	rc = rdb_tx_delete(tx, &svc->cs_hdls, &key);

out:
	cont_put(cont);
	return rc;
}

/* Close an array of handles, possibly belonging to different containers. */
static int
cont_close_hdls(struct cont_svc *svc, struct cont_tgt_close_rec *recs, int nrecs, crt_context_t ctx,
		bool remotely)
{
	struct rdb_tx		tx;
	struct d_hash_table	txs_nhc;	/* TX per-container number of handles cache (HT). */
	int			i;
	int			num_tx = 0;
	int			rc;
	int			rc1;

	D_ASSERTF(nrecs > 0, "%d\n", nrecs);
	D_DEBUG(DB_MD, DF_CONT": closing %d recs: recs[0].hdl="DF_UUID
		" recs[0].hce="DF_U64"\n", DP_CONT(svc->cs_pool_uuid, NULL),
		nrecs, DP_UUID(recs[0].tcr_hdl), recs[0].tcr_hce);

	if (remotely) {
		rc = cont_close_recs(ctx, svc, recs, nrecs);
		if (rc != 0) {
			DL_ERROR(rc, DF_CONT ": failed to close %d recs",
				 DP_CONT(svc->cs_pool_uuid, NULL), nrecs);
			goto out;
		}
	}

	rc = rdb_tx_begin(svc->cs_rsvc->s_db, svc->cs_rsvc->s_term, &tx);
	if (rc != 0)
		goto out;
	num_tx++;

	/* TX nhandles cache (for multiple close, tx cannot read back its uncommitted updates. */
	rc = nhandles_ht_create(&txs_nhc);
	if (rc) {
		D_ERROR("failed to create HT txs_nhc, tx %d"DF_RC"\n", num_tx, DP_RC(rc));
		goto out_tx;
	}
	D_DEBUG(DB_TRACE, DF_CONT": created txs_nhc HT, tx batch %d\n",
		DP_CONT(svc->cs_pool_uuid, NULL), num_tx);

	for (i = 0; i < nrecs; i++) {
		rc = cont_close_one_hdl(&tx, &txs_nhc, svc, ctx, recs[i].tcr_hdl);
		if (rc != 0) {
			D_ERROR(DF_CONT": failed to close handle: "DF_UUID", "DF_RC"\n",
				DP_CONT(svc->cs_pool_uuid, NULL), DP_UUID(recs[i].tcr_hdl),
				DP_RC(rc));
			goto out_ht;
		}

		/*
		 * Yield frequently, in order to cope with the slow
		 * vos_obj_punch operations invoked by rdb_tx_commit for
		 * deleting the handles. (If there is no other RDB replica, the
		 * TX operations will not yield, and this loop would occupy the
		 * xstream for too long.). Also, destroy/re-create TX-scoped nhandles HT.
		 */
		if ((i + 1) % 32 == 0) {
			rc = rdb_tx_commit(&tx);
			if (rc != 0)
				goto out_ht;
			rdb_tx_end(&tx);
			rc = nhandles_ht_destroy(&txs_nhc);
			if (rc) {
				D_ERROR(DF_CONT": failed to destroy HT txs_nhc, tx  %d, "DF_RC"\n",
					DP_CONT(svc->cs_pool_uuid, NULL), num_tx, DP_RC(rc));
				goto out;
			}
			D_DEBUG(DB_TRACE, DF_CONT": destroyed txs_nhc HT, tx %d\n",
				DP_CONT(svc->cs_pool_uuid, NULL), num_tx);
			ABT_thread_yield();
			rc = rdb_tx_begin(svc->cs_rsvc->s_db, svc->cs_rsvc->s_term, &tx);
			if (rc != 0)
				goto out;
			num_tx++;
			rc = nhandles_ht_create(&txs_nhc);
			if (rc) {
				D_ERROR(DF_CONT": failed to create HT txs_nhc, tx %d, "DF_RC"\n",
					DP_CONT(svc->cs_pool_uuid, NULL), num_tx, DP_RC(rc));
				goto out_tx;
			}
			D_DEBUG(DB_TRACE, DF_CONT": created txs_nhc HT, tx %d\n",
				DP_CONT(svc->cs_pool_uuid, NULL), num_tx);
		}
	}

	rc = rdb_tx_commit(&tx);

out_ht:
	rc1 = nhandles_ht_destroy(&txs_nhc);
	if (rc1) {
		D_ERROR("failed to destroy HT: txs_nhc: "DF_RC"\n", DP_RC(rc1));
		if (rc == 0)
			rc = rc1;
	} else {
		D_DEBUG(DB_TRACE, DF_CONT": destroyed txs_nhc HT after tx %d and nrecs %d\n",
			DP_CONT(svc->cs_pool_uuid, NULL), num_tx, nrecs);
	}

out_tx:
	rdb_tx_end(&tx);
out:
	if (rc == 0)
		D_INFO(DF_CONT": closed %d recs\n", DP_CONT(svc->cs_pool_uuid, NULL), nrecs);
	return rc;
}

static int
cont_close(struct rdb_tx *tx, struct ds_pool_hdl *pool_hdl, struct cont *cont,
	   crt_rpc_t *rpc, bool *update_mtime)
{
	struct cont_op_in              *in = crt_req_get(rpc);
	d_iov_t				key;
	d_iov_t				value;
	struct container_hdl		chdl;
	struct cont_tgt_close_rec	rec;
	bool				update_mtime_needed = false;
	int				rc;

	D_DEBUG(DB_MD, DF_CONT ": processing rpc: %p hdl=" DF_UUID "\n",
		DP_CONT(pool_hdl->sph_pool->sp_uuid, in->ci_uuid), rpc, DP_UUID(in->ci_hdl));

	/* See if this container handle is already closed. */
	d_iov_set(&key, in->ci_hdl, sizeof(uuid_t));
	d_iov_set(&value, &chdl, sizeof(chdl));
	rc = rdb_tx_lookup(tx, &cont->c_svc->cs_hdls, &key, &value);
	if (rc != 0) {
		if (rc == -DER_NONEXIST) {
			D_DEBUG(DB_MD, DF_CONT ": already closed: " DF_UUID "\n",
				DP_CONT(cont->c_svc->cs_pool->sp_uuid, cont->c_uuid),
				DP_UUID(in->ci_hdl));
			rc = 0;
		}
		D_GOTO(out, rc);
	}

	uuid_copy(rec.tcr_hdl, in->ci_hdl);
	rec.tcr_hce = chdl.ch_hce;

	D_DEBUG(DB_MD, DF_CONT ": closing: hdl=" DF_UUID " hce=" DF_U64 "\n",
		DP_CONT(cont->c_svc->cs_pool_uuid, in->ci_uuid), DP_UUID(rec.tcr_hdl), rec.tcr_hce);

	rc = cont_close_recs(rpc->cr_ctx, cont->c_svc, &rec, 1 /* nrecs */);
	if (rc != 0)
		D_GOTO(out, rc);

	rc = cont_close_one_hdl(tx, NULL /* nhc */, cont->c_svc, rpc->cr_ctx, rec.tcr_hdl);

	/* On success update modify time (except if open specified read-only metadata stats) */
	if (rc == 0 && !(chdl.ch_flags & DAOS_COO_RO_MDSTATS))
		update_mtime_needed = true;

out:
	*update_mtime = update_mtime_needed;
	D_DEBUG(DB_MD, DF_CONT ": replying rpc: %p " DF_RC "\n",
		DP_CONT(pool_hdl->sph_pool->sp_uuid, in->ci_uuid), rpc, DP_RC(rc));
	return rc;
}

/* TODO: decide if tqo_hae is needed at all; and query for more information.
 * Currently this does not do much and is not used. Kept for future expansion.
 */
static int
cont_query_bcast(crt_context_t ctx, struct cont *cont, const uuid_t pool_hdl, const uuid_t cont_hdl)
{
	struct	cont_tgt_query_in	*in;
	struct  cont_tgt_query_out	*out;
	crt_rpc_t			*rpc;
	int				 rc;

	D_DEBUG(DB_MD,
		DF_CONT"bcasting pool_hld="DF_UUID" cont_hdl ="DF_UUID"\n",
		DP_CONT(cont->c_svc->cs_pool_uuid, cont->c_uuid),
		DP_UUID(pool_hdl), DP_UUID(cont_hdl));

	rc = ds_cont_bcast_create(ctx, cont->c_svc, CONT_TGT_QUERY, &rpc);
	if (rc != 0)
		D_GOTO(out, rc);

	in = crt_req_get(rpc);
	uuid_copy(in->tqi_pool_uuid, cont->c_svc->cs_pool_uuid);
	uuid_copy(in->tqi_cont_uuid, cont->c_uuid);
	out = crt_reply_get(rpc);
	out->tqo_hae = DAOS_EPOCH_MAX;

	rc = dss_rpc_send(rpc);
	if (rc == 0 && DAOS_FAIL_CHECK(DAOS_CONT_QUERY_FAIL_CORPC))
		rc = -DER_TIMEDOUT;
	if (rc != 0)
		D_GOTO(out_rpc, rc);

	out = crt_reply_get(rpc);
	rc  = out->tqo_rc;
	if (rc != 0) {
		D_DEBUG(DB_MD, DF_CONT": failed to query %d targets\n",
			DP_CONT(cont->c_svc->cs_pool_uuid, cont->c_uuid), rc);
		D_GOTO(out_rpc, rc = -DER_IO);
	} else {
		/* cqo_hae removed: query_out->cqo_hae = out->tqo_hae; */
	}

out_rpc:
	crt_req_decref(rpc);
out:
	return rc;
}

static int
cont_prop_read(struct rdb_tx *tx, struct cont *cont, uint64_t bits,
	       daos_prop_t **prop_out, bool ignore_not_set)
{
	daos_prop_t	*prop = NULL;
	d_iov_t		 value;
	uint64_t	 val, bitmap;
	uint32_t	 idx = 0, nr = 0;
	int		 rc = 0;
	int		 negative_nr = 0;

	bitmap = bits & DAOS_CO_QUERY_PROP_ALL;
	while (idx < DAOS_CO_QUERY_PROP_BITS_NR) {
		if (bitmap & 0x1)
			nr++;
		idx++;
		bitmap = bitmap >> 1;
	};

	if (nr == 0)
		return 0;
	D_ASSERT(nr <= DAOS_CO_QUERY_PROP_BITS_NR);
	prop = daos_prop_alloc(nr);
	if (prop == NULL)
		return -DER_NOMEM;

	idx = 0;
	if (bits & DAOS_CO_QUERY_PROP_LABEL) {
		d_iov_set(&value, NULL, 0);
		rc = rdb_tx_lookup(tx, &cont->c_prop, &ds_cont_prop_label,
				   &value);
		if (rc != 0)
			D_GOTO(out, rc);
		/* sizeof(DAOS_PROP_CO_LABEL_DEFAULT) includes \0 at the end */
		if (value.iov_len == (sizeof(DAOS_PROP_CO_LABEL_DEFAULT) - 1) &&
		    strncmp(value.iov_buf, DAOS_PROP_CO_LABEL_DEFAULT,
			    sizeof(DAOS_PROP_CO_LABEL_DEFAULT) - 1) == 0 ) {
			prop->dpp_nr--;
		} else {
			if (value.iov_len > DAOS_PROP_LABEL_MAX_LEN) {
				D_ERROR("bad label length %zu (> %d).\n", value.iov_len,
					DAOS_PROP_LABEL_MAX_LEN);
				D_GOTO(out, rc = -DER_NOMEM);
			}
			D_ASSERT(idx < nr);
			prop->dpp_entries[idx].dpe_type = DAOS_PROP_CO_LABEL;
			D_STRNDUP(prop->dpp_entries[idx].dpe_str, value.iov_buf,
				  value.iov_len);
			if (prop->dpp_entries[idx].dpe_str == NULL)
				D_GOTO(out, rc = -DER_NOMEM);
			idx++;
		}
	}
	if (bits & DAOS_CO_QUERY_PROP_LAYOUT_TYPE) {
		d_iov_set(&value, &val, sizeof(val));
		rc = rdb_tx_lookup(tx, &cont->c_prop, &ds_cont_prop_layout_type,
				   &value);
		if (rc != 0)
			D_GOTO(out, rc);
		D_ASSERT(idx < nr);
		prop->dpp_entries[idx].dpe_type = DAOS_PROP_CO_LAYOUT_TYPE;
		prop->dpp_entries[idx].dpe_val = val;
		idx++;
	}
	if (bits & DAOS_CO_QUERY_PROP_LAYOUT_VER) {
		d_iov_set(&value, &val, sizeof(val));
		rc = rdb_tx_lookup(tx, &cont->c_prop, &ds_cont_prop_layout_ver,
				   &value);
		if (rc != 0)
			D_GOTO(out, rc);
		D_ASSERT(idx < nr);
		prop->dpp_entries[idx].dpe_type = DAOS_PROP_CO_LAYOUT_VER;
		prop->dpp_entries[idx].dpe_val = val;
		idx++;
	}
	if (bits & DAOS_CO_QUERY_PROP_CSUM) {
		d_iov_set(&value, &val, sizeof(val));
		rc = rdb_tx_lookup(tx, &cont->c_prop, &ds_cont_prop_csum,
				   &value);
		if (rc != 0)
			D_GOTO(out, rc);
		D_ASSERT(idx < nr);
		prop->dpp_entries[idx].dpe_type = DAOS_PROP_CO_CSUM;
		prop->dpp_entries[idx].dpe_val = val;
		idx++;
	}
	if (bits & DAOS_CO_QUERY_PROP_CSUM_CHUNK) {
		d_iov_set(&value, &val, sizeof(val));
		rc = rdb_tx_lookup(tx, &cont->c_prop,
				   &ds_cont_prop_csum_chunk_size, &value);
		if (rc != 0)
			D_GOTO(out, rc);
		D_ASSERT(idx < nr);
		prop->dpp_entries[idx].dpe_type = DAOS_PROP_CO_CSUM_CHUNK_SIZE;
		prop->dpp_entries[idx].dpe_val = val;
		idx++;
	}
	if (bits & DAOS_CO_QUERY_PROP_CSUM_SERVER) {
		d_iov_set(&value, &val, sizeof(val));
		rc = rdb_tx_lookup(tx, &cont->c_prop,
				   &ds_cont_prop_csum_server_verify, &value);
		if (rc != 0)
			D_GOTO(out, rc);
		D_ASSERT(idx < nr);
		prop->dpp_entries[idx].dpe_type =
			DAOS_PROP_CO_CSUM_SERVER_VERIFY;
		prop->dpp_entries[idx].dpe_val = val;
		idx++;
	}
	if (bits & DAOS_CO_QUERY_PROP_SCRUB_DIS) {
		d_iov_set(&value, &val, sizeof(val));
		rc = rdb_tx_lookup(tx, &cont->c_prop,
				   &ds_cont_prop_scrubber_disabled, &value);
		if (rc == -DER_NONEXIST)
			val = 0;
		else if (rc != 0)
			D_GOTO(out, rc);
		D_ASSERT(idx < nr);
		prop->dpp_entries[idx].dpe_type = DAOS_PROP_CO_SCRUBBER_DISABLED;
		prop->dpp_entries[idx].dpe_val = val;
		idx++;
	}
	if (bits & DAOS_CO_QUERY_PROP_REDUN_FAC) {
		d_iov_set(&value, &val, sizeof(val));
		rc = rdb_tx_lookup(tx, &cont->c_prop, &ds_cont_prop_redun_fac,
				   &value);
		if (rc != 0)
			D_GOTO(out, rc);
		D_ASSERT(idx < nr);
		prop->dpp_entries[idx].dpe_type = DAOS_PROP_CO_REDUN_FAC;
		prop->dpp_entries[idx].dpe_val = val;
		idx++;
	}
	if (bits & DAOS_CO_QUERY_PROP_REDUN_LVL) {
		d_iov_set(&value, &val, sizeof(val));
		rc = rdb_tx_lookup(tx, &cont->c_prop, &ds_cont_prop_redun_lvl,
				   &value);
		if (rc != 0)
			D_GOTO(out, rc);
		D_ASSERT(idx < nr);
		prop->dpp_entries[idx].dpe_type = DAOS_PROP_CO_REDUN_LVL;
		prop->dpp_entries[idx].dpe_val = val;
		idx++;
	}
	if (bits & DAOS_CO_QUERY_PROP_SNAPSHOT_MAX) {
		d_iov_set(&value, &val, sizeof(val));
		rc = rdb_tx_lookup(tx, &cont->c_prop,
				   &ds_cont_prop_snapshot_max, &value);
		if (rc != 0)
			D_GOTO(out, rc);
		D_ASSERT(idx < nr);
		prop->dpp_entries[idx].dpe_type = DAOS_PROP_CO_SNAPSHOT_MAX;
		prop->dpp_entries[idx].dpe_val = val;
		idx++;
	}
	if (bits & DAOS_CO_QUERY_PROP_COMPRESS) {
		d_iov_set(&value, &val, sizeof(val));
		rc = rdb_tx_lookup(tx, &cont->c_prop, &ds_cont_prop_compress,
				   &value);
		if (rc != 0)
			D_GOTO(out, rc);
		D_ASSERT(idx < nr);
		prop->dpp_entries[idx].dpe_type = DAOS_PROP_CO_COMPRESS;
		prop->dpp_entries[idx].dpe_val = val;
		idx++;
	}
	if (bits & DAOS_CO_QUERY_PROP_ENCRYPT) {
		d_iov_set(&value, &val, sizeof(val));
		rc = rdb_tx_lookup(tx, &cont->c_prop, &ds_cont_prop_encrypt,
				   &value);
		if (rc != 0)
			D_GOTO(out, rc);
		D_ASSERT(idx < nr);
		prop->dpp_entries[idx].dpe_type = DAOS_PROP_CO_ENCRYPT;
		prop->dpp_entries[idx].dpe_val = val;
		idx++;
	}
	if (bits & DAOS_CO_QUERY_PROP_ACL) {
		d_iov_set(&value, NULL, 0);
		rc = rdb_tx_lookup(tx, &cont->c_prop, &ds_cont_prop_acl,
				   &value);
		if (rc != 0)
			D_GOTO(out, rc);
		D_ASSERT(idx < nr);
		prop->dpp_entries[idx].dpe_type = DAOS_PROP_CO_ACL;
		D_ALLOC(prop->dpp_entries[idx].dpe_val_ptr, value.iov_buf_len);
		if (prop->dpp_entries[idx].dpe_val_ptr == NULL)
			D_GOTO(out, rc = -DER_NOMEM);
		memcpy(prop->dpp_entries[idx].dpe_val_ptr, value.iov_buf,
		       value.iov_buf_len);
		idx++;
	}
	if (bits & DAOS_CO_QUERY_PROP_OWNER) {
		d_iov_set(&value, NULL, 0);
		rc = rdb_tx_lookup(tx, &cont->c_prop, &ds_cont_prop_owner,
				   &value);
		if (rc != 0)
			D_GOTO(out, rc);
		if (value.iov_len > DAOS_ACL_MAX_PRINCIPAL_LEN) {
			D_ERROR("bad owner length %zu (> %d).\n", value.iov_len,
				DAOS_ACL_MAX_PRINCIPAL_LEN);
			D_GOTO(out, rc = -DER_IO);
		}
		D_ASSERT(idx < nr);
		prop->dpp_entries[idx].dpe_type = DAOS_PROP_CO_OWNER;
		D_STRNDUP(prop->dpp_entries[idx].dpe_str, value.iov_buf,
			  value.iov_len);
		if (prop->dpp_entries[idx].dpe_str == NULL)
			D_GOTO(out, rc = -DER_NOMEM);
		idx++;
	}
	if (bits & DAOS_CO_QUERY_PROP_OWNER_GROUP) {
		d_iov_set(&value, NULL, 0);
		rc = rdb_tx_lookup(tx, &cont->c_prop, &ds_cont_prop_owner_group,
				   &value);
		if (rc != 0)
			D_GOTO(out, rc);
		if (value.iov_len > DAOS_ACL_MAX_PRINCIPAL_LEN) {
			D_ERROR("bad owner group length %zu (> %d).\n",
				value.iov_len,
				DAOS_ACL_MAX_PRINCIPAL_LEN);
			D_GOTO(out, rc = -DER_IO);
		}
		D_ASSERT(idx < nr);
		prop->dpp_entries[idx].dpe_type = DAOS_PROP_CO_OWNER_GROUP;
		D_STRNDUP(prop->dpp_entries[idx].dpe_str, value.iov_buf,
			  value.iov_len);
		if (prop->dpp_entries[idx].dpe_str == NULL)
			D_GOTO(out, rc = -DER_NOMEM);
		idx++;
	}
	if (bits & DAOS_CO_QUERY_PROP_DEDUP) {
		d_iov_set(&value, &val, sizeof(val));
		rc = rdb_tx_lookup(tx, &cont->c_prop, &ds_cont_prop_dedup,
				   &value);
		if (rc != 0)
			D_GOTO(out, rc);
		D_ASSERT(idx < nr);
		prop->dpp_entries[idx].dpe_type = DAOS_PROP_CO_DEDUP;
		prop->dpp_entries[idx].dpe_val = val;
		idx++;
	}
	if (bits & DAOS_CO_QUERY_PROP_DEDUP_THRESHOLD) {
		d_iov_set(&value, &val, sizeof(val));
		rc = rdb_tx_lookup(tx, &cont->c_prop,
				   &ds_cont_prop_dedup_threshold,
				   &value);
		if (rc != 0)
			D_GOTO(out, rc);
		D_ASSERT(idx < nr);
		prop->dpp_entries[idx].dpe_type = DAOS_PROP_CO_DEDUP_THRESHOLD;
		prop->dpp_entries[idx].dpe_val = val;
		idx++;
	}
	if (bits & DAOS_CO_QUERY_PROP_ROOTS) {
		d_iov_set(&value, NULL, 0);
		rc = rdb_tx_lookup(tx, &cont->c_prop, &ds_cont_prop_roots,
				   &value);
		if (rc != 0)
			D_GOTO(out, rc);
		D_ASSERT(idx < nr);
		prop->dpp_entries[idx].dpe_type = DAOS_PROP_CO_ROOTS;
		D_ALLOC(prop->dpp_entries[idx].dpe_val_ptr, value.iov_len);
		if (prop->dpp_entries[idx].dpe_val_ptr == NULL)
			D_GOTO(out, rc = -DER_NOMEM);

		memcpy(prop->dpp_entries[idx].dpe_val_ptr, value.iov_buf,
		       value.iov_len);
		idx++;
	}
	if (bits & DAOS_CO_QUERY_PROP_CO_STATUS) {
		d_iov_set(&value, &val, sizeof(val));
		rc = rdb_tx_lookup(tx, &cont->c_prop, &ds_cont_prop_co_status,
				   &value);
		if (rc != 0)
			D_GOTO(out, rc);
		D_ASSERT(idx < nr);
		prop->dpp_entries[idx].dpe_type = DAOS_PROP_CO_STATUS;
		prop->dpp_entries[idx].dpe_val = val;
		idx++;
	}
	if (bits & DAOS_CO_QUERY_PROP_EC_CELL_SZ) {
		d_iov_set(&value, &val, sizeof(val));
		rc = rdb_tx_lookup(tx, &cont->c_prop, &ds_cont_prop_ec_cell_sz,
				   &value);
		if (rc != 0)
			D_GOTO(out, rc);

		D_ASSERT(idx < nr);
		prop->dpp_entries[idx].dpe_type = DAOS_PROP_CO_EC_CELL_SZ;
		prop->dpp_entries[idx].dpe_val = val;
		idx++;
	}
	if (bits & DAOS_CO_QUERY_PROP_ALLOCED_OID) {
		d_iov_set(&value, &val, sizeof(val));
		rc = rdb_tx_lookup(tx, &cont->c_prop, &ds_cont_prop_alloced_oid,
				   &value);
		if (rc != 0)
			D_GOTO(out, rc);
		D_ASSERT(idx < nr);
		prop->dpp_entries[idx].dpe_type = DAOS_PROP_CO_ALLOCED_OID;
		prop->dpp_entries[idx].dpe_val = val;
		idx++;
	}
	if (bits & DAOS_CO_QUERY_PROP_EC_PDA) {
		d_iov_set(&value, &val, sizeof(val));
		rc = rdb_tx_lookup(tx, &cont->c_prop, &ds_cont_prop_ec_pda,
				   &value);
		if (rc == -DER_NONEXIST)
			val = DAOS_PROP_PO_EC_PDA_DEFAULT;
		else if (rc != 0)
			D_GOTO(out, rc);
		D_ASSERT(idx < nr);
		prop->dpp_entries[idx].dpe_type = DAOS_PROP_CO_EC_PDA;
		prop->dpp_entries[idx].dpe_val = val;
		if (rc == -DER_NONEXIST) {
			prop->dpp_entries[idx].dpe_flags |= DAOS_PROP_ENTRY_NOT_SET;
			negative_nr++;
			rc = 0;
		}
		idx++;
	}
	if (bits & DAOS_CO_QUERY_PROP_PERF_DOMAIN) {
		d_iov_set(&value, &val, sizeof(val));
		rc = rdb_tx_lookup(tx, &cont->c_prop, &ds_cont_prop_perf_domain, &value);
		if (rc == -DER_NONEXIST)
			val = DAOS_PROP_CO_PERF_DOMAIN_DEFAULT;
		else if (rc != 0)
			D_GOTO(out, rc);
		D_ASSERT(idx < nr);
		prop->dpp_entries[idx].dpe_type = DAOS_PROP_CO_PERF_DOMAIN;
		prop->dpp_entries[idx].dpe_val = val;
		if (rc == -DER_NONEXIST) {
			prop->dpp_entries[idx].dpe_flags |= DAOS_PROP_ENTRY_NOT_SET;
			negative_nr++;
			rc = 0;
		}
		idx++;
	}
	if (bits & DAOS_CO_QUERY_PROP_RP_PDA) {
		d_iov_set(&value, &val, sizeof(val));
		rc = rdb_tx_lookup(tx, &cont->c_prop, &ds_cont_prop_rp_pda,
				   &value);
		if (rc == -DER_NONEXIST)
			val = DAOS_PROP_PO_RP_PDA_DEFAULT;
		else if (rc != 0)
			D_GOTO(out, rc);
		D_ASSERT(idx < nr);
		prop->dpp_entries[idx].dpe_type = DAOS_PROP_CO_RP_PDA;
		prop->dpp_entries[idx].dpe_val = val;
		if (rc == -DER_NONEXIST) {
			prop->dpp_entries[idx].dpe_flags |= DAOS_PROP_ENTRY_NOT_SET;
			negative_nr++;
			rc = 0;
		}
		idx++;
	}
	if (bits & DAOS_CO_QUERY_PROP_GLOBAL_VERSION) {
		/* type of the property in rdb is uint32_t */
		uint32_t cont_ver;

		d_iov_set(&value, &cont_ver, sizeof(cont_ver));
		rc = rdb_tx_lookup(tx, &cont->c_prop, &ds_cont_prop_cont_global_version, &value);
		if (rc == 0)
			val = cont_ver;
		else if (rc == -DER_NONEXIST)
			val = 0;
		else
			D_GOTO(out, rc);
		D_ASSERT(idx < nr);
		prop->dpp_entries[idx].dpe_type = DAOS_PROP_CO_GLOBAL_VERSION;
		prop->dpp_entries[idx].dpe_val = val;
		if (rc == -DER_NONEXIST) {
			prop->dpp_entries[idx].dpe_flags |= DAOS_PROP_ENTRY_NOT_SET;
			negative_nr++;
			rc = 0;
		}
		idx++;
	}
	if (bits & DAOS_CO_QUERY_PROP_OBJ_VERSION) {
		uint32_t obj_ver;

		d_iov_set(&value, &obj_ver, sizeof(obj_ver));
		rc = rdb_tx_lookup(tx, &cont->c_prop, &ds_cont_prop_cont_obj_version,
				   &value);
		if (rc == -DER_NONEXIST)
			obj_ver = 0;
		else  if (rc != 0)
			D_GOTO(out, rc);

		D_ASSERT(idx < nr);
		prop->dpp_entries[idx].dpe_type = DAOS_PROP_CO_OBJ_VERSION;
		prop->dpp_entries[idx].dpe_val = obj_ver;
		if (rc == -DER_NONEXIST) {
			prop->dpp_entries[idx].dpe_flags |= DAOS_PROP_ENTRY_NOT_SET;
			negative_nr++;
			rc = 0;
		}
		idx++;
	}

out:
	if (rc == 0) {
		if (negative_nr == nr) {
			daos_prop_free(prop);
			return 0;
		} else if (negative_nr > 0 && ignore_not_set) {
			*prop_out = daos_prop_dup(prop, false, false);
			daos_prop_free(prop);
			if (*prop_out == NULL)
				rc = -DER_NOMEM;
		} else {
			*prop_out = prop;
		}
	} else {
		daos_prop_free(prop);
	}
	return rc;
}

static bool
hdl_has_query_access(struct container_hdl *hdl, struct cont *cont,
		     uint64_t query_bits)
{
	uint64_t	prop_bits;
	uint64_t	ownership_bits;

	if ((query_bits & DAOS_CO_QUERY_PROP_ALL) &&
	    !ds_sec_cont_can_get_props(hdl->ch_sec_capas) &&
	    !ds_sec_cont_can_get_acl(hdl->ch_sec_capas)) {
		D_ERROR(DF_CONT": permission denied, no access to props\n",
			DP_CONT(cont->c_svc->cs_pool_uuid, cont->c_uuid));
		return false;
	}

	/* ACL access is managed separately from the other props */
	if ((query_bits & DAOS_CO_QUERY_PROP_ACL) &&
	    !ds_sec_cont_can_get_acl(hdl->ch_sec_capas)) {
		D_ERROR(DF_CONT": permission denied to get ACL\n",
			DP_CONT(cont->c_svc->cs_pool_uuid, cont->c_uuid));
		return false;
	}

	/*
	 * Ownership can be accessed with either ACL or general prop access.
	 * Don't need both or any particular one, so it's excluded from the
	 * more specific checks.
	 */
	ownership_bits = DAOS_CO_QUERY_PROP_OWNER |
			 DAOS_CO_QUERY_PROP_OWNER_GROUP;

	/* All remaining props */
	prop_bits = (DAOS_CO_QUERY_PROP_ALL &
		     ~(DAOS_CO_QUERY_PROP_ACL | ownership_bits));
	if ((query_bits & prop_bits) &&
	    !ds_sec_cont_can_get_props(hdl->ch_sec_capas)) {
		D_ERROR(DF_CONT": permission denied to get props\n",
			DP_CONT(cont->c_svc->cs_pool_uuid, cont->c_uuid));
		return false;
	}

	return true;
}

static int
cont_status_check(struct rdb_tx *tx, struct ds_pool *pool, struct cont *cont, daos_prop_t *prop,
		  uint32_t last_ver)
{
	struct daos_prop_entry	*entry;
	int			 rf, rlvl;
	int			 rc;

	entry = daos_prop_entry_get(prop, DAOS_PROP_CO_REDUN_LVL);
	D_ASSERT(entry != NULL);
	entry = daos_prop_entry_get(prop, DAOS_PROP_CO_REDUN_FAC);
	D_ASSERT(entry != NULL);
	rlvl = daos_cont_prop2redunlvl(prop);
	rf = daos_cont_prop2redunfac(prop);
	rc = ds_pool_rf_verify(pool, last_ver, rlvl, rf);
	if (rc == -DER_RF) {
		D_ERROR(DF_CONT": RF broken, last_ver %d, rlvl %d, rf %d, "DF_RC"\n",
			DP_CONT(pool->sp_uuid, cont->c_uuid), last_ver, rlvl, rf, DP_RC(rc));
		rc = 0;
		cont_status_set_unclean(prop);
	}

	return rc;
}

static int
cont_info_read(struct rdb_tx *tx, struct cont *cont, int cont_proto_ver, daos_cont_info_t *cinfo) {
	d_iov_t			value;
	int			snap_count;
	struct co_md_times      mdtimes;
	daos_cont_info_t	out = {0};
	int			rc;

	uuid_copy(out.ci_uuid, cont->c_uuid);

	/* Get nsnapshots */
	d_iov_set(&value, &snap_count, sizeof(snap_count));
	rc = rdb_tx_lookup(tx, &cont->c_prop, &ds_cont_prop_nsnapshots, &value);
	if (rc != 0) {
		DL_ERROR(rc, DF_CONT ": failed to lookup nsnapshots",
			 DP_CONT(cont->c_svc->cs_pool_uuid, cont->c_uuid));
		return rc;
	}
	out.ci_nsnapshots = snap_count;

	/* Get latest snapshot */
	if (snap_count > 0) {
		d_iov_t		key_out;

		rc = rdb_tx_query_key_max(tx, &cont->c_snaps, &key_out);
		if (rc != 0) {
			D_ERROR(DF_CONT": failed to query lsnapshot, "DF_RC"\n",
				DP_CONT(cont->c_svc->cs_pool_uuid, cont->c_uuid), DP_RC(rc));
			goto out;
		}
		out.ci_lsnapshot = *(uint64_t *)key_out.iov_buf;
		D_DEBUG(DB_MD, DF_CONT": got lsnapshot="DF_X64"\n",
			DP_CONT(cont->c_svc->cs_pool_uuid, cont->c_uuid), out.ci_lsnapshot);
	}

	/* lookup metadata times */
	D_DEBUG(DB_MD, DF_CONT": cont_proto_ver=%d\n",
		DP_CONT(cont->c_svc->cs_pool_uuid, cont->c_uuid), cont_proto_ver);
	/* NB client/engine may have recent (protocol) versions, however the pool may not
	 * have been upgraded to new layout yet. mdtimes will be zeros in that case.
	 */
	rc = get_metadata_times(tx, cont, false /* update_otime */, false /* mtime */, &mdtimes);
	if (rc != 0)
		goto out;
	out.ci_md_otime = mdtimes.otime;
	out.ci_md_mtime = mdtimes.mtime;

	/* Get number of open handles (without updating it) */
	rc = get_nhandles(tx, NULL /* nhc */, cont, NHANDLES_GET, &out.ci_nhandles);
	if (rc != 0) {
		D_ERROR(DF_CONT ": get_nhandles failed, " DF_RC "\n",
			DP_CONT(cont->c_svc->cs_pool_uuid, cont->c_uuid), DP_RC(rc));
		goto out;
	}

out:
	if (rc == 0)
		*cinfo = out;
	return rc;

}

static int
cont_query(struct rdb_tx *tx, struct ds_pool_hdl *pool_hdl, struct cont *cont,
	   struct container_hdl *hdl, crt_rpc_t *rpc)
{
	struct cont_op_in        *in  = crt_req_get(rpc);
	struct cont_query_v8_out *out = crt_reply_get(rpc);
	daos_cont_info_t          cinfo;
	uint64_t                  qbits;
	daos_prop_t              *prop     = NULL;
	uint32_t                  last_ver = 0;
	int                       rc       = 0;

	D_DEBUG(DB_MD, DF_CONT ": processing rpc: %p hdl=" DF_UUID "\n",
		DP_CONT(pool_hdl->sph_pool->sp_uuid, in->ci_uuid), rpc, DP_UUID(in->ci_hdl));

	cont_query_in_get_data(rpc, &qbits);

	if (!hdl_has_query_access(hdl, cont, qbits))
		return -DER_NO_PERM;

	/* Read container info */
	rc = cont_info_read(tx, cont, opc_get_rpc_ver(rpc->cr_opc), &cinfo);
	if (rc != 0) {
		D_ERROR(DF_CONT": failed to read container info, "DF_RC"\n",
			DP_CONT(cont->c_svc->cs_pool_uuid, cont->c_uuid), DP_RC(rc));
		return rc;
	}
	out->cqo_snap_count = cinfo.ci_nsnapshots;
	if (cinfo.ci_nsnapshots > 0)
		out->cqo_lsnapshot = cinfo.ci_lsnapshot;
	out->cqo_md_otime = cinfo.ci_md_otime;
	out->cqo_md_mtime = cinfo.ci_md_mtime;
	out->cqo_nhandles = cinfo.ci_nhandles;

	/* need RF to process co_status */
	if (qbits & DAOS_CO_QUERY_PROP_CO_STATUS)
		qbits |= (DAOS_CO_QUERY_PROP_REDUN_FAC | DAOS_CO_QUERY_PROP_REDUN_LVL);

	/* Currently DAOS_CO_QUERY_TGT not used; code kept for future expansion. */
	if (qbits & DAOS_CO_QUERY_TGT) {
		/* need RF if user query cont_info */
		qbits |= (DAOS_CO_QUERY_PROP_REDUN_FAC | DAOS_CO_QUERY_PROP_REDUN_LVL);
		rc = cont_query_bcast(rpc->cr_ctx, cont, in->ci_pool_hdl, in->ci_hdl);
		if (rc)
			return rc;
	}

	/* Caller didn't actually ask for any props */
	if ((qbits & DAOS_CO_QUERY_PROP_ALL) == 0)
		return 0;

	/* the allocated prop will be freed after rpc replied in
	 * ds_cont_op_handler.
	 */
	rc            = cont_prop_read(tx, cont, qbits, &prop, true);
	out->cqo_prop = prop;
	if (rc) {
		D_ERROR(DF_CONT ": cont_prop_read failed " DF_RC "\n",
			DP_CONT(pool_hdl->sph_pool->sp_uuid, in->ci_uuid), DP_RC(rc));
		goto out;
	}

	/* if user queries co_status and UNCLEAN flag not set before, check
	 * the cont rf an pool map to verify co_status.
	 */
	if ((qbits & DAOS_CO_QUERY_PROP_CO_STATUS) && cont_status_is_healthy(prop, &last_ver)) {
		D_ASSERT(qbits & DAOS_CO_QUERY_PROP_REDUN_FAC);
		rc = cont_status_check(tx, pool_hdl->sph_pool, cont, prop, last_ver);
		if (rc) {
			D_ERROR(DF_CONT ": cont_status_verify failed " DF_RC "\n",
				DP_CONT(pool_hdl->sph_pool->sp_uuid, in->ci_uuid), DP_RC(rc));
			goto out;
		}
	}

	if (DAOS_FAIL_CHECK(DAOS_FORCE_PROP_VERIFY)) {
		daos_prop_t		*iv_prop = NULL;
		struct daos_prop_entry	*entry, *iv_entry;
		int			 i;

		D_ALLOC_PTR(iv_prop);
		if (iv_prop == NULL)
			return -DER_NOMEM;

		rc = cont_iv_prop_fetch(pool_hdl->sph_pool->sp_uuid, in->ci_uuid, iv_prop);
		if (rc) {
			D_ERROR("cont_iv_prop_fetch failed "DF_RC"\n",
				DP_RC(rc));
			return rc;
		}

		for (i = 0; i < prop->dpp_nr; i++) {
			entry = &prop->dpp_entries[i];
			iv_entry = daos_prop_entry_get(iv_prop,
						       entry->dpe_type);
			D_ASSERT(iv_entry != NULL);
			switch (entry->dpe_type) {
			case DAOS_PROP_CO_LABEL:
				D_ASSERT(strlen(entry->dpe_str) <=
					 DAOS_PROP_LABEL_MAX_LEN);
				if (strncmp(entry->dpe_str, iv_entry->dpe_str,
					    DAOS_PROP_LABEL_MAX_LEN) != 0) {
					D_ERROR("label mismatch %s - %s.\n",
						entry->dpe_str,
						iv_entry->dpe_str);
					rc = -DER_IO;
				}
				break;
			case DAOS_PROP_CO_LAYOUT_TYPE:
			case DAOS_PROP_CO_LAYOUT_VER:
			case DAOS_PROP_CO_CSUM:
			case DAOS_PROP_CO_CSUM_CHUNK_SIZE:
			case DAOS_PROP_CO_CSUM_SERVER_VERIFY:
			case DAOS_PROP_CO_REDUN_FAC:
			case DAOS_PROP_CO_REDUN_LVL:
			case DAOS_PROP_CO_SNAPSHOT_MAX:
			case DAOS_PROP_CO_COMPRESS:
			case DAOS_PROP_CO_ENCRYPT:
			case DAOS_PROP_CO_DEDUP:
			case DAOS_PROP_CO_DEDUP_THRESHOLD:
			case DAOS_PROP_CO_STATUS:
			case DAOS_PROP_CO_EC_CELL_SZ:
			case DAOS_PROP_CO_ALLOCED_OID:
			case DAOS_PROP_CO_EC_PDA:
			case DAOS_PROP_CO_RP_PDA:
			case DAOS_PROP_CO_PERF_DOMAIN:
			case DAOS_PROP_CO_GLOBAL_VERSION:
			case DAOS_PROP_CO_SCRUBBER_DISABLED:
			case DAOS_PROP_CO_OBJ_VERSION:
				if (entry->dpe_val != iv_entry->dpe_val) {
					D_ERROR("type %d mismatch "DF_U64" - "
						DF_U64".\n", entry->dpe_type,
						entry->dpe_val,
						iv_entry->dpe_val);
					rc = -DER_IO;
				}
				break;
			case DAOS_PROP_CO_ACL:
				if (daos_prop_entry_cmp_acl(entry, iv_entry)
				    != 0)
					rc = -DER_IO;
				break;
			case DAOS_PROP_CO_OWNER:
			case DAOS_PROP_CO_OWNER_GROUP:
				D_ASSERT(strlen(entry->dpe_str) <=
					 DAOS_ACL_MAX_PRINCIPAL_LEN);
				if (strncmp(entry->dpe_str, iv_entry->dpe_str,
					    DAOS_ACL_MAX_PRINCIPAL_BUF_LEN)
				    != 0) {
					D_ERROR("mismatch %s - %s.\n",
						entry->dpe_str,
						iv_entry->dpe_str);
					rc = -DER_IO;
				}
				break;
			case DAOS_PROP_CO_ROOTS:
				if (memcmp(entry->dpe_val_ptr,
					   iv_entry->dpe_val_ptr,
					   sizeof(struct daos_prop_co_roots)))
					rc = -DER_IO;
				break;

			default:
				D_ASSERTF(0, "bad dpe_type %d\n",
					  entry->dpe_type);
				break;
			};
		}
		daos_prop_free(iv_prop);
	}

out:
	return rc;
}

static bool
has_non_access_props(daos_prop_t *prop)
{
	uint32_t i;

	for (i = 0; i < prop->dpp_nr; i++) {
		uint32_t type = prop->dpp_entries[i].dpe_type;

		if ((type != DAOS_PROP_CO_ACL) &&
		    (type != DAOS_PROP_CO_OWNER) &&
		    (type != DAOS_PROP_CO_OWNER_GROUP))
			return true;
	}

	return false;
}

static bool
capas_can_set_prop(struct cont *cont, uint64_t sec_capas,
		   daos_prop_t *prop)
{
	struct daos_prop_entry	*acl_entry;
	struct daos_prop_entry	*owner_entry;
	struct daos_prop_entry	*grp_entry;

	/*
	 * Changing ACL prop requires special permissions
	 */
	acl_entry = daos_prop_entry_get(prop, DAOS_PROP_CO_ACL);
	if ((acl_entry != NULL) &&
	    !ds_sec_cont_can_set_acl(sec_capas)) {
		D_ERROR(DF_CONT": permission denied for set-ACL\n",
			DP_CONT(cont->c_svc->cs_pool_uuid,
				cont->c_uuid));
		return false;
	}

	/*
	 * Changing ownership-related props requires special permissions
	 */
	owner_entry = daos_prop_entry_get(prop, DAOS_PROP_CO_OWNER);
	grp_entry = daos_prop_entry_get(prop, DAOS_PROP_CO_OWNER_GROUP);
	if (((owner_entry != NULL) || (grp_entry != NULL)) &&
	    !ds_sec_cont_can_set_owner(sec_capas)) {
		D_ERROR(DF_CONT": permission denied for set-owner\n",
			DP_CONT(cont->c_svc->cs_pool_uuid, cont->c_uuid));
		return false;
	}

	/*
	 * General (non-access-related) props requires the general set-prop
	 * permission
	 */
	if (has_non_access_props(prop) &&
	    !ds_sec_cont_can_set_props(sec_capas)) {
		D_ERROR(DF_CONT": permission denied for set-props\n",
			DP_CONT(cont->c_svc->cs_pool_uuid, cont->c_uuid));
		return false;
	}

	return true;
}

/* Sanity check set-prop label, and update cs_uuids KVS */
static int
check_set_prop_label(struct rdb_tx *tx, struct cont *cont,
		     daos_prop_t *prop_in, daos_prop_t *prop_old)
{
	struct daos_prop_entry	*in_ent;
	char			*in_lbl;
	struct daos_prop_entry	*def_ent;
	char			*def_lbl;
	struct daos_prop_entry	*old_ent;
	char			*old_lbl = NULL;
	d_iov_t			 key;
	d_iov_t			 val;
	uuid_t			 match_cuuid;
	int			 rc;

	/* If label property not in the request, nothing more to do */
	in_ent = daos_prop_entry_get(prop_in, DAOS_PROP_CO_LABEL);
	if (in_ent == NULL)
		return 0;

	/* Verify request label conforms to rules */
	in_lbl = in_ent->dpe_str;
	if (!daos_label_is_valid(in_lbl)) {
		D_ERROR(DF_UUID": invalid label: %s\n", DP_UUID(cont->c_uuid),
			in_lbl);
		return -DER_INVAL;
	}

	/* Verify request label is not default. */
	def_ent = daos_prop_entry_get(&cont_prop_default, DAOS_PROP_CO_LABEL);
	D_ASSERT(def_ent != NULL);
	def_lbl = def_ent->dpe_str;
	if (strncmp(def_lbl, in_lbl, DAOS_PROP_LABEL_MAX_LEN) == 0) {
		D_ERROR(DF_UUID": invalid label matches default: %s\n",
			DP_UUID(cont->c_uuid), in_lbl);
		return -DER_INVAL;
	}

	d_iov_set(&val, match_cuuid, sizeof(uuid_t));

	/* If specified label matches existing label, nothing more to do */
	old_ent = daos_prop_entry_get(prop_old, DAOS_PROP_CO_LABEL);
	if (old_ent) {
		old_lbl = old_ent->dpe_str;
		if (strncmp(old_lbl, in_lbl, DAOS_PROP_LABEL_MAX_LEN) == 0)
			return 0;

		d_iov_set(&key, old_lbl, strnlen(old_lbl, DAOS_PROP_MAX_LABEL_BUF_LEN));
		rc = rdb_tx_lookup(tx, &cont->c_svc->cs_uuids, &key, &val);
		if (rc == 0) {
			if (uuid_compare(cont->c_uuid, match_cuuid) != 0) {
				D_ERROR("The old label %s is used for different container "
					DF_UUIDF", cannot be removed when set label %s for "
					DF_UUIDF"\n", old_lbl, DP_UUID(match_cuuid),
					in_lbl, DP_UUID(cont->c_uuid));
				return -DER_NO_PERM;
			}
		} else if (rc == -DER_NONEXIST) {
			/* The old label does not exist, do not need to remove from cs_uuids. */
			old_lbl = NULL;
		} else {
			D_ERROR(DF_UUID": lookup old label (%s) failed: "DF_RC"\n",
				DP_UUID(cont->c_uuid), old_lbl, DP_RC(rc));
			return rc;
		}
	}

	/* Insert new label into cs_uuids KVS, fail if already in use */
	d_iov_set(&key, in_lbl, strnlen(in_lbl, DAOS_PROP_MAX_LABEL_BUF_LEN));
	rc = rdb_tx_lookup(tx, &cont->c_svc->cs_uuids, &key, &val);
	if (rc != -DER_NONEXIST) {
		if (rc != 0) {
			DL_ERROR(rc, DF_UUID ": lookup label (%s) failed", DP_UUID(cont->c_uuid),
				 in_lbl);
			return rc;	/* other lookup failure */
		}
		DL_ERROR(rc, DF_UUID ": non-unique label (%s) matches different container " DF_UUID,
			 DP_UUID(cont->c_uuid), in_lbl, DP_UUID(match_cuuid));
		return -DER_EXIST;
	}

	d_iov_set(&val, cont->c_uuid, sizeof(uuid_t));
	rc = rdb_tx_update(tx, &cont->c_svc->cs_uuids, &key, &val);
	if (rc != 0) {
		DL_ERROR(rc, DF_UUID ": update cs_uuids failed", DP_UUID(cont->c_uuid));
		return rc;
	}
	D_DEBUG(DB_MD, DF_UUID": inserted new label in cs_uuids KVS: %s\n",
		DP_UUID(cont->c_uuid), in_lbl);

	/* Remove old label from cs_uuids KVS, if applicable */
	if (old_lbl == NULL)
		return 0;

	d_iov_set(&key, old_lbl, strnlen(old_lbl, DAOS_PROP_MAX_LABEL_BUF_LEN));
	d_iov_set(&val, match_cuuid, sizeof(uuid_t));
	rc = rdb_tx_lookup(tx, &cont->c_svc->cs_uuids, &key, &val);
	if (rc != -DER_NONEXIST) {
		if (rc != 0) {
			DL_ERROR(rc, DF_UUID ": lookup label (%s) failed", DP_UUID(cont->c_uuid),
				 old_lbl);
			return rc;
		}
		d_iov_set(&val, NULL, 0);
		rc = rdb_tx_delete(tx, &cont->c_svc->cs_uuids, &key);
		if (rc != 0) {
			DL_ERROR(rc, DF_UUID ": delete label (%s) failed", DP_UUID(cont->c_uuid),
				 old_lbl);
			return rc;
		}
		D_DEBUG(DB_MD, DF_UUID": deleted original label in cs_uuids KVS: %s\n",
			DP_UUID(cont->c_uuid), old_lbl);
	}

	return 0;
}

static int
set_prop(struct rdb_tx *tx, struct ds_pool *pool, struct cont *cont, uint64_t sec_capas,
	 daos_prop_t *prop_in)
{
	int			 rc;
	daos_prop_t		*prop_old = NULL;
	daos_prop_t		*prop_iv = NULL;
	struct daos_prop_entry	*entry;

	entry = daos_prop_entry_get(prop_in, DAOS_PROP_CO_GLOBAL_VERSION);
	if (entry) {
		D_ERROR("container global version could be not set\n");
		D_GOTO(out, rc = -DER_INVAL);
	}

	entry = daos_prop_entry_get(prop_in, DAOS_PROP_CO_OBJ_VERSION);
	if (entry) {
		D_ERROR("container object version could be not set\n");
		D_GOTO(out, rc = -DER_INVAL);
	}

	if (!daos_prop_valid(prop_in, false, true))
		D_GOTO(out, rc = -DER_INVAL);

	if (!capas_can_set_prop(cont, sec_capas, prop_in))
		D_GOTO(out, rc = -DER_NO_PERM);

	/* Read all props for prop IV update */
	rc = cont_prop_read(tx, cont, DAOS_CO_QUERY_PROP_ALL, &prop_old, false);
	if (rc != 0) {
		D_ERROR(DF_UUID": failed to read prop for cont, rc=%d\n",
			DP_UUID(cont->c_uuid), rc);
		D_GOTO(out, rc);
	}
	D_ASSERT(prop_old != NULL);
	prop_iv = daos_prop_merge(prop_old, prop_in);
	if (prop_iv == NULL)
		D_GOTO(out, rc = -DER_NOMEM);

	/* If label property given, run sanity checks & update cs_uuids */
	rc = check_set_prop_label(tx, cont, prop_in, prop_old);
	if (rc != 0)
		goto out;

	if (DAOS_FAIL_CHECK(DAOS_CHK_CONT_BAD_LABEL))
		goto out;

	rc = cont_prop_write(tx, &cont->c_prop, prop_in, false);
	if (rc != 0)
		D_GOTO(out, rc);

out:
	daos_prop_free(prop_old);
	daos_prop_free(prop_iv);
	return rc;
}

int
ds_cont_prop_set(struct rdb_tx *tx, struct ds_pool_hdl *pool_hdl, struct cont *cont,
		 struct container_hdl *hdl, crt_rpc_t *rpc)
{
	struct cont_op_in               *in = crt_req_get(rpc);
	daos_prop_t                     *prop_in;

	D_DEBUG(DB_MD, DF_CONT ": processing rpc: %p hdl=" DF_UUID "\n",
		DP_CONT(pool_hdl->sph_pool->sp_uuid, in->ci_uuid), rpc, DP_UUID(in->ci_hdl));

	cont_prop_set_in_get_data(rpc, &prop_in, NULL, NULL, NULL);

	return set_prop(tx, pool_hdl->sph_pool, cont, hdl->ch_sec_capas, prop_in);
}

static int
get_acl(struct rdb_tx *tx, struct cont *cont, struct daos_acl **acl)
{
	int			rc;
	struct daos_prop_entry	*entry;
	daos_prop_t		*acl_prop = NULL;

	rc = cont_prop_read(tx, cont, DAOS_CO_QUERY_PROP_ACL, &acl_prop, true);
	if (rc != 0) {
		D_ERROR(DF_UUID": failed to read ACL prop for cont, rc=%d\n",
			DP_UUID(cont->c_uuid), rc);
		D_GOTO(out, rc);
	}

	entry = daos_prop_entry_get(acl_prop, DAOS_PROP_CO_ACL);
	if (entry == NULL) {
		D_ERROR(DF_UUID": cont prop read didn't return ACL property\n",
			DP_UUID(cont->c_uuid));
		D_GOTO(out, rc = -DER_NONEXIST);
	}

	*acl = daos_acl_dup(entry->dpe_val_ptr);
	if (*acl == NULL) {
		D_ERROR(DF_UUID": couldn't copy container's ACL for "
			"modification\n",
			DP_UUID(cont->c_uuid));
		D_GOTO(out, rc = -DER_NOMEM);
	}

out:
	daos_prop_free(acl_prop);
	return rc;
}

static int
set_acl(struct rdb_tx *tx, struct ds_pool_hdl *pool_hdl,
	struct cont *cont, struct container_hdl *hdl, uuid_t hdl_uuid,
	struct daos_acl *acl)
{
	daos_prop_t	*prop = NULL;
	int		rc;

	prop = daos_prop_alloc(1);
	if (prop == NULL)
		D_GOTO(out, rc = -DER_NOMEM);

	prop->dpp_entries[0].dpe_type = DAOS_PROP_CO_ACL;
	prop->dpp_entries[0].dpe_val_ptr = daos_acl_dup(acl);
	if (prop->dpp_entries[0].dpe_val_ptr == NULL)
		D_GOTO(out_prop, rc = -DER_NOMEM);

	rc = set_prop(tx, pool_hdl->sph_pool, cont, hdl->ch_sec_capas, prop);

out_prop:
	daos_prop_free(prop);
out:
	return rc;
}

int
ds_cont_acl_update(struct rdb_tx *tx, struct ds_pool_hdl *pool_hdl, struct cont *cont,
		   struct container_hdl *hdl, crt_rpc_t *rpc)
{
	struct cont_op_in *in = crt_req_get(rpc);
	int                rc = 0;
	struct daos_acl   *acl_in;
	struct daos_acl   *acl = NULL;
	struct daos_ace   *ace;

	D_DEBUG(DB_MD, DF_CONT ": processing rpc: %p hdl=" DF_UUID "\n",
		DP_CONT(pool_hdl->sph_pool->sp_uuid, in->ci_uuid), rpc, DP_UUID(in->ci_hdl));

	cont_acl_update_in_get_data(rpc, &acl_in);

	if (daos_acl_validate(acl_in) != 0)
		D_GOTO(out, rc = -DER_INVAL);

	rc = get_acl(tx, cont, &acl);
	if (rc != 0)
		D_GOTO(out, rc);

	ace = daos_acl_get_next_ace(acl_in, NULL);
	while (ace != NULL) {
		rc = daos_acl_add_ace(&acl, ace);
		if (rc != 0) {
			D_ERROR(DF_UUID": failed to add/update ACEs\n",
				DP_UUID(cont->c_uuid));
			D_GOTO(out_acl, rc);
		}

		ace = daos_acl_get_next_ace(acl_in, ace);
	}

	/* Just need to re-set the ACL prop with the merged ACL */
	rc = set_acl(tx, pool_hdl, cont, hdl, in->ci_hdl, acl);

out_acl:
	daos_acl_free(acl);
out:
	return rc;
}

int
ds_cont_acl_delete(struct rdb_tx *tx, struct ds_pool_hdl *pool_hdl, struct cont *cont,
		   struct container_hdl *hdl, crt_rpc_t *rpc)
{
	struct cont_op_in *in = crt_req_get(rpc);
	d_string_t         principal_name;
	uint8_t            principal_type;
	struct daos_acl   *acl = NULL;
	int                rc  = 0;

	D_DEBUG(DB_MD, DF_CONT ": processing rpc: %p hdl=" DF_UUID "\n",
		DP_CONT(pool_hdl->sph_pool->sp_uuid, in->ci_uuid), rpc, DP_UUID(in->ci_hdl));

	cont_acl_delete_in_get_data(rpc, &principal_name, &principal_type);
	rc = get_acl(tx, cont, &acl);
	if (rc != 0)
		D_GOTO(out, rc);

	/* remove principal's entry from current ACL */
	rc = daos_acl_remove_ace(&acl, principal_type, principal_name);
	if (rc != 0) {
		D_ERROR("Unable to remove ACE from ACL\n");
		D_GOTO(out_acl, rc);
	}

	/* Re-set the ACL prop with the updated ACL */
	rc = set_acl(tx, pool_hdl, cont, hdl, in->ci_hdl, acl);

out_acl:
	daos_acl_free(acl);
out:
	return rc;
}

static int
cont_attr_set(struct rdb_tx *tx, struct ds_pool_hdl *pool_hdl, struct cont *cont,
	      struct container_hdl *hdl, crt_rpc_t *rpc)
{
	struct cont_op_in               *in = crt_req_get(rpc);
	crt_bulk_t                       bulk;
	uint64_t                         count;

	D_DEBUG(DB_MD, DF_CONT ": processing rpc: %p hdl=" DF_UUID "\n",
		DP_CONT(pool_hdl->sph_pool->sp_uuid, in->ci_uuid), rpc, DP_UUID(in->ci_hdl));

	if (!ds_sec_cont_can_write_data(hdl->ch_sec_capas)) {
		D_ERROR(DF_CONT ": permission denied to set container attr\n",
			DP_CONT(pool_hdl->sph_pool->sp_uuid, in->ci_uuid));
		return -DER_NO_PERM;
	}

	cont_attr_set_in_get_data(rpc, &count, &bulk);

	return ds_rsvc_set_attr(cont->c_svc->cs_rsvc, tx, &cont->c_user, bulk, rpc, count);
}

static int
cont_attr_del(struct rdb_tx *tx, struct ds_pool_hdl *pool_hdl, struct cont *cont,
	      struct container_hdl *hdl, crt_rpc_t *rpc)
{
	struct cont_op_in               *in = crt_req_get(rpc);
	crt_bulk_t                       bulk;
	uint64_t                         count;

	D_DEBUG(DB_MD, DF_CONT ": processing rpc: %p hdl=" DF_UUID "\n",
		DP_CONT(pool_hdl->sph_pool->sp_uuid, in->ci_uuid), rpc, DP_UUID(in->ci_hdl));

	if (!ds_sec_cont_can_write_data(hdl->ch_sec_capas)) {
		D_ERROR(DF_CONT ": permission denied to del container attr\n",
			DP_CONT(pool_hdl->sph_pool->sp_uuid, in->ci_uuid));
		return -DER_NO_PERM;
	}

	cont_attr_del_in_get_data(rpc, &count, &bulk);
	return ds_rsvc_del_attr(cont->c_svc->cs_rsvc, tx, &cont->c_user, bulk, rpc, count);
}

static int
cont_attr_get(struct rdb_tx *tx, struct ds_pool_hdl *pool_hdl, struct cont *cont,
	      struct container_hdl *hdl, crt_rpc_t *rpc)
{
	struct cont_op_in *in = crt_req_get(rpc);
	uint64_t           count;
	uint64_t           key_length;
	crt_bulk_t         bulk;

	D_DEBUG(DB_MD, DF_CONT ": processing rpc: %p hdl=" DF_UUID "\n",
		DP_CONT(pool_hdl->sph_pool->sp_uuid, in->ci_uuid), rpc, DP_UUID(in->ci_hdl));

	if (!ds_sec_cont_can_read_data(hdl->ch_sec_capas)) {
		D_ERROR(DF_CONT ": permission denied to get container attr\n",
			DP_CONT(pool_hdl->sph_pool->sp_uuid, in->ci_uuid));
		return -DER_NO_PERM;
	}

	cont_attr_get_in_get_data(rpc, &count, &key_length, &bulk);
	return ds_rsvc_get_attr(cont->c_svc->cs_rsvc, tx, &cont->c_user, bulk, rpc, count,
				key_length);
}

static int
cont_attr_list(struct rdb_tx *tx, struct ds_pool_hdl *pool_hdl, struct cont *cont,
	       struct container_hdl *hdl, crt_rpc_t *rpc)
{
	struct cont_op_in            *in = crt_req_get(rpc);
	crt_bulk_t                    bulk;
	struct cont_attr_list_v8_out *out = crt_reply_get(rpc);

	D_DEBUG(DB_MD, DF_CONT ": processing rpc: %p hdl=" DF_UUID "\n",
		DP_CONT(pool_hdl->sph_pool->sp_uuid, in->ci_uuid), rpc, DP_UUID(in->ci_hdl));

	cont_attr_list_in_get_data(rpc, &bulk);

	if (!ds_sec_cont_can_read_data(hdl->ch_sec_capas)) {
		D_ERROR(DF_CONT ": permission denied to list container attr\n",
			DP_CONT(pool_hdl->sph_pool->sp_uuid, in->ci_uuid));
		return -DER_NO_PERM;
	}

	return ds_rsvc_list_attr(cont->c_svc->cs_rsvc, tx, &cont->c_user, bulk, rpc,
				 &out->calo_size);
}

struct close_iter_arg {
	struct rdb_tx  *cia_tx;
	struct recs_buf	cia_buf;
	uuid_t	       *cia_pool_hdls;
	int		cia_n_pool_hdls;
};

static int
shall_close(const uuid_t pool_hdl, uuid_t *pool_hdls, int n_pool_hdls)
{
	int i;

	for (i = 0; i < n_pool_hdls; i++) {
		if (uuid_compare(pool_hdls[i], pool_hdl) == 0)
			return 1;
	}
	return 0;
}

static int
close_iter_cb(daos_handle_t ih, d_iov_t *key, d_iov_t *val, void *varg)
{
	struct close_iter_arg  *arg = varg;
	struct recs_buf	       *buf = &arg->cia_buf;
	struct container_hdl   *hdl;
	int			rc;

	if (key->iov_len != sizeof(uuid_t) ||
	    val->iov_len != sizeof(*hdl)) {
		D_ERROR("invalid key/value size: key="DF_U64" value="DF_U64"\n",
			key->iov_len, val->iov_len);
		return -DER_IO;
	}

	hdl = val->iov_buf;

	if (!shall_close(hdl->ch_pool_hdl, arg->cia_pool_hdls, arg->cia_n_pool_hdls))
		return 0;

	rc = recs_buf_grow(buf);
	if (rc != 0)
		return rc;

	uuid_copy(buf->rb_recs[buf->rb_nrecs].tcr_hdl, key->iov_buf);
	buf->rb_recs[buf->rb_nrecs].tcr_hce = hdl->ch_hce;
	buf->rb_nrecs++;

	if (buf->rb_nrecs % RECS_BUF_RECS_PER_YIELD == 0) {
		ABT_thread_yield();
		rc = rdb_tx_revalidate(arg->cia_tx);
		if (rc != 0) {
			D_WARN("revalidate RDB TX: "DF_RC"\n", DP_RC(rc));
			return rc;
		}
	}
	return 0;
}

/*
 * Close container handles that are associated with "pool_hdls[n_pool_hdls]"
 * and managed by local container services.
 */
int
ds_cont_close_by_pool_hdls(uuid_t pool_uuid, uuid_t *pool_hdls, int n_pool_hdls,
			   crt_context_t ctx)
{
	struct cont_svc		       *svc;
	struct rdb_tx			tx;
	struct close_iter_arg		arg;
	int				rc;

	D_DEBUG(DB_MD, DF_CONT": closing by %d pool hdls: pool_hdls[0]="
		DF_UUID"\n", DP_CONT(pool_uuid, NULL), n_pool_hdls,
		DP_UUID(pool_hdls[0]));

	/* TODO: Do the following for all local container services. */
	rc = cont_svc_lookup_leader(pool_uuid, 0 /* id */, &svc,
				    NULL /* hint */);
	if (rc != 0)
		return rc;

	rc = rdb_tx_begin(svc->cs_rsvc->s_db, svc->cs_rsvc->s_term, &tx);
	if (rc != 0)
		D_GOTO(out_svc, rc);

	ABT_rwlock_wrlock(svc->cs_lock);

	arg.cia_tx = &tx;
	rc = recs_buf_init(&arg.cia_buf);
	if (rc != 0)
		goto out_lock;
	arg.cia_pool_hdls = pool_hdls;
	arg.cia_n_pool_hdls = n_pool_hdls;

	/* Iterate through the handles of all containers in this service. */
	rc = rdb_tx_iterate(&tx, &svc->cs_hdls, false /* !backward */,
			    close_iter_cb, &arg);
	if (rc != 0)
		goto out_buf;

	if (arg.cia_buf.rb_nrecs > 0)
		rc = cont_close_hdls(svc, arg.cia_buf.rb_recs, arg.cia_buf.rb_nrecs, ctx,
				     true /* remotely */);

out_buf:
	recs_buf_fini(&arg.cia_buf);
out_lock:
	ABT_rwlock_unlock(svc->cs_lock);
	rdb_tx_end(&tx);
out_svc:
	cont_svc_put_leader(svc);
	return rc;
}

/* argument type for callback function to list containers */
struct list_cont_iter_args {
	uuid_t				 pool_uuid;

	/* Number of containers in pool and conts[] index while counting */
	uint64_t			 ncont;

	/* conts[]: capacity*/
	uint64_t			 conts_len;
	struct daos_pool_cont_info	*conts;
	struct cont_svc			*svc;
	struct rdb_tx			*tx;
	bool                             include_destroying;
};

/* callback function for list containers iteration. */
static int
enum_cont_cb(daos_handle_t ih, d_iov_t *key, d_iov_t *val, void *varg)
{
	struct list_cont_iter_args	*ap = varg;
	struct daos_pool_cont_info	*cinfo;
	uuid_t				 cont_uuid;
	struct cont			*cont;
	daos_prop_t			*prop = NULL;
	int				 rc;
	(void)val;

	if (key->iov_len != sizeof(uuid_t)) {
		D_ERROR(DF_UUID ": invalid key size: key=" DF_U64 "\n", DP_UUID(ap->pool_uuid),
			key->iov_len);
		return -DER_IO;
	}

	uuid_copy(cont_uuid, key->iov_buf);

	D_DEBUG(DB_MD, "pool/cont: "DF_CONTF"\n",
		DP_CONT(ap->pool_uuid, cont_uuid));

	/* Realloc conts[] if needed (double each time starting with 1) */
	if (ap->ncont == ap->conts_len) {
		void	*ptr;
		size_t	realloc_elems = (ap->conts_len == 0) ? 1 :
					ap->conts_len * 2;

		D_REALLOC_ARRAY(ptr, ap->conts, ap->conts_len, realloc_elems);
		if (ptr == NULL)
			return -DER_NOMEM;
		ap->conts = ptr;
		ap->conts_len = realloc_elems;
	}

	/* Get the label property. FIXME: cont_lookup no need to search
	 * in cs_conts, since we're iterating that KVS already.
	 * Isn't val the container properties KVS? Can it be used directly?
	 */
	rc = cont_lookup_internal(ap->tx, ap->svc, cont_uuid, ap->include_destroying, &cont);
	if (rc == -DER_CONT_DESTROYING && !ap->include_destroying) {
		/* Continue iterating. */
		return 0;
	} else if (rc != 0) {
		D_ERROR(DF_CONT": lookup cont failed, "DF_RC"\n",
			DP_CONT(ap->pool_uuid, cont_uuid), DP_RC(rc));
		return rc;
	}
	rc = cont_prop_read(ap->tx, cont, DAOS_CO_QUERY_PROP_LABEL, &prop, true);
	cont_put(cont);
	if (rc != 0) {
		D_ERROR(DF_CONT": cont_prop_read() failed, "DF_RC"\n",
			DP_CONT(ap->pool_uuid, cont_uuid), DP_RC(rc));
		return rc;
	}
	cinfo = &ap->conts[ap->ncont];
	ap->ncont++;
	uuid_copy(cinfo->pci_uuid, cont_uuid);
	if (prop->dpp_entries[0].dpe_str) {
		strncpy(cinfo->pci_label, prop->dpp_entries[0].dpe_str,
			DAOS_PROP_LABEL_MAX_LEN);
		cinfo->pci_label[DAOS_PROP_LABEL_MAX_LEN] = '\0';
	} else {
		cinfo->pci_label[0] = '\0';
	}

	daos_prop_free(prop);
	return 0;
}

struct snap_any_args {
	struct rdb_tx   *saa_tx;
	struct cont_svc *saa_svc;
	uint64_t         saa_nr;
};

static int
snap_any_snap_cb(daos_handle_t ih, d_iov_t *key, d_iov_t *val, void *varg)
{
	struct snap_any_args *args = varg;

	args->saa_nr++;
	return 0;
}

static int
snap_any_cont_cb(daos_handle_t ih, d_iov_t *key, d_iov_t *val, void *varg)
{
	struct snap_any_args *args = varg;
	struct cont          *cont;
	int                   rc;

	if (key->iov_len != sizeof(uuid_t)) {
		D_ERROR("invalid key size: key=" DF_U64 "\n", key->iov_len);
		return -DER_IO;
	}
	/* What is being destroyed counts: its shards may still be there. */
	rc = cont_lookup_internal(args->saa_tx, args->saa_svc, key->iov_buf,
				  true /* include_destroying */, &cont);
	if (rc != 0)
		return rc;
	rc = rdb_tx_iterate(args->saa_tx, &cont->c_snaps, false /* !backward */, snap_any_snap_cb,
			    args);
	cont_put(cont);
	return rc;
}

/**
 * Whether a container of the pool has a snapshot, read under the lock which a snapshot is
 * created under: a creation which holds it has committed or failed before this returns. Only
 * the snapshots of the container service count (not the object ID tables).
 *
 * \param[in]	pool_uuid	pool
 * \param[in]	fence		if not 0: an epoch which every snapshot created from now on
 *				must be later than. The service takes the epoch of a snapshot
 *				from its clock, under the lock: if the clock is not past the
 *				fence, that counts as a snapshot.
 * \param[out]	any		there is a snapshot, or the fence does not hold
 */
int
ds_cont_svc_snap_any(uuid_t pool_uuid, daos_epoch_t fence, bool *any)
{
	struct snap_any_args args = {0};
	struct cont_svc     *svc;
	struct rdb_tx        tx;
	daos_epoch_t         now;
	int                  rc;

	*any = false;
	rc   = cont_svc_lookup_leader(pool_uuid, 0 /* id */, &svc, NULL /* hint */);
	if (rc != 0)
		return rc;
	rc = rdb_tx_begin(svc->cs_rsvc->s_db, svc->cs_rsvc->s_term, &tx);
	if (rc != 0)
		goto out_svc;
	args.saa_tx  = &tx;
	args.saa_svc = svc;
	ABT_rwlock_rdlock(svc->cs_lock);
	rc  = rdb_tx_iterate(&tx, &svc->cs_conts, false /* !backward */, snap_any_cont_cb, &args);
	now = d_hlc_get();
	ABT_rwlock_unlock(svc->cs_lock);
	rdb_tx_end(&tx);
	if (rc == 0) {
		*any = args.saa_nr > 0 || (fence != 0 && now <= fence);
		D_CDEBUG(*any, DLOG_INFO, DB_MD,
			 DF_UUID ": " DF_U64 " snapshots, clock " DF_X64 ", fence " DF_X64 "\n",
			 DP_UUID(pool_uuid), args.saa_nr, now, fence);
	}
out_svc:
	cont_svc_put_leader(svc);
	return rc;
}

/**
 * List all containers in a pool.
 *
 * \param[in]	pool_uuid		Pool UUID.
 * \param[in]	include_destroying	Whether to include containers that are being destroyed.
 * \param[out]	conts			Array of container info structures
 *					to be allocated. Caller must free.
 * \param[out]	ncont			Number of containers in the pool
 *					(number of items populated in conts[]).
 */
int
ds_cont_list(uuid_t pool_uuid, bool include_destroying, struct daos_pool_cont_info **conts,
	     uint64_t *ncont)
{
	int				 rc;
	struct cont_svc			*svc;
	struct rdb_tx			 tx;
	struct list_cont_iter_args	 args;

	*conts = NULL;
	*ncont = 0;

	args.ncont = 0;			/* number of containers in the pool */
	args.conts_len = 0;		/* allocated length of conts[] */
	args.conts = NULL;
	args.include_destroying = include_destroying;

	uuid_copy(args.pool_uuid, pool_uuid);

	rc = cont_svc_lookup_leader(pool_uuid, 0 /* id */, &svc,
				    NULL /* hint **/);
	if (rc != 0)
		D_GOTO(out, rc);
	args.svc = svc;

	rc = rdb_tx_begin(svc->cs_rsvc->s_db, svc->cs_rsvc->s_term, &tx);
	if (rc != 0)
		D_GOTO(out_svc, rc);
	args.tx = &tx;
	ABT_rwlock_rdlock(svc->cs_lock);

	rc = rdb_tx_iterate(&tx, &svc->cs_conts, false /* !backward */,
			    enum_cont_cb, &args);

	/* read-only, so no rdb_tx_commit */
	ABT_rwlock_unlock(svc->cs_lock);
	rdb_tx_end(&tx);

out_svc:
	cont_svc_put_leader(svc);

out:
	D_DEBUG(DB_MD, "iterate rc=%d, args.conts=%p, args.ncont="DF_U64"\n",
		rc, args.conts, args.ncont);

	if (rc != 0) {
		/* Error in iteration */
		D_FREE(args.conts);
	} else {
		*ncont = args.ncont;
		*conts = args.conts;
	}
	return rc;
}

static int
cont_filter_part_match(struct rdb_tx *tx, struct cont *cont, daos_pool_cont_filter_part_t *part,
		       bool *match)
{
	d_iov_t			value;
	uint64_t		val64 = 0;
	uint32_t		val32;
	bool			result = false;
	struct co_md_times	mdtimes;
	int			rc;

	/* Fetch the key's value from rdb */
	switch(part->pcfp_key) {
	case PCF_KEY_MD_OTIME:
	case PCF_KEY_MD_MTIME:
		rc = get_metadata_times(tx, cont, false /* update_otime */, false /* mtime */,
					&mdtimes);
		val64 = (part->pcfp_key == PCF_KEY_MD_OTIME) ? mdtimes.otime : mdtimes.mtime;
		break;
	case PCF_KEY_NUM_SNAPSHOTS:
		d_iov_set(&value, &val32, sizeof(val32));
		rc = rdb_tx_lookup(tx, &cont->c_prop, &ds_cont_prop_nsnapshots, &value);
		val64 = (uint64_t)val32;
		break;
	case PCF_KEY_NUM_HANDLES:
		d_iov_set(&value, &val32, sizeof(val32));
		rc = rdb_tx_lookup(tx, &cont->c_prop, &ds_cont_prop_nhandles, &value);
		val64 = (uint64_t)val32;
		break;
	default:
		/* Should not be here so long as caller verifies. See pool_cont_filter_is_valid() */
		rc = -DER_INVAL;
		break;
	}

	if (rc != 0) {
		DL_ERROR(rc, DF_CONT ": metadata lookup of %s failed",
			 DP_CONT(cont->c_svc->cs_pool_uuid, cont->c_uuid),
			 daos_pool_cont_filter_key_str(part->pcfp_key));
		goto out;
	}

	/* Apply the comparison function to the key */
	switch(part->pcfp_func) {
	case PCF_FUNC_EQ:
		result = (val64 == part->pcfp_val64);
		break;
	case PCF_FUNC_NE:
		result = (val64 != part->pcfp_val64);
		break;
	case PCF_FUNC_LT:
		result = (val64 < part->pcfp_val64);
		break;
	case PCF_FUNC_LE:
		result = (val64 <= part->pcfp_val64);
		break;
	case PCF_FUNC_GT:
		result = (val64 > part->pcfp_val64);
		break;
	case PCF_FUNC_GE:
		result = (val64 >= part->pcfp_val64);
		break;
	default:
		/* Should not be here so long as caller verifies. See pool_cont_filter_is_valid() */
		D_ERROR(DF_CONT": invalid comparison function (%u)\n",
			DP_CONT(cont->c_svc->cs_pool_uuid, cont->c_uuid), part->pcfp_func);
		rc = -DER_INVAL;
		break;	/* goto out */
	}

out:
	if (rc == 0) {
		D_DEBUG(DB_MD, DF_CONT": %s filter part: %s(value "DF_U64") %s "DF_U64")\n",
			DP_CONT(cont->c_svc->cs_pool_uuid, cont->c_uuid),
			result ? "matched" : "did not match",
			daos_pool_cont_filter_key_str(part->pcfp_key), val64,
			daos_pool_cont_filter_func_str(part->pcfp_func), part->pcfp_val64);
		*match = result;
	}
	return rc;
}

static int
cont_filter_match(struct rdb_tx *tx, struct cont *cont, daos_pool_cont_filter_t *filt, bool *match)
{
	int		i;
	bool		whole_match = true;
	uint32_t	combine_op = filt->pcf_combine_func;
	int		rc = 0;

	/* defensive, partially redundant with pool_cont_filter_is_valid() from top-level handler */
	if ((filt->pcf_nparts > 0) && (filt->pcf_parts == NULL)) {
		D_ERROR(DF_CONT": filter has %u parts but pcf_parts is NULL\n",
			DP_CONT(cont->c_svc->cs_pool_uuid, cont->c_uuid), filt->pcf_nparts);
		return -DER_INVAL;
	}

	/* logical OR combining: start with false result, transition to true on first match */
	if ((filt->pcf_parts != NULL) && (combine_op == PCF_COMBINE_LOGICAL_OR))
		whole_match = false;

	for (i = 0; i < filt->pcf_nparts; i++) {
		bool	part_match;

		rc = cont_filter_part_match(tx, cont, filt->pcf_parts[i], &part_match);
		if (rc != 0) {
			D_ERROR(DF_CONT": cont_filter_part_match() failed, "DF_RC"\n",
				DP_CONT(cont->c_svc->cs_pool_uuid, cont->c_uuid), DP_RC(rc));
			goto out;
		} else {
			if (!part_match && (combine_op == PCF_COMBINE_LOGICAL_AND)) {
				D_DEBUG(DB_MD, DF_CONT": logical AND, done due to false compare\n",
					DP_CONT(cont->c_svc->cs_pool_uuid, cont->c_uuid));
				whole_match = false;
				break;
			} else if (part_match && (combine_op == PCF_COMBINE_LOGICAL_OR)) {
				D_DEBUG(DB_MD, DF_CONT": logical OR, done due to true compare\n",
					DP_CONT(cont->c_svc->cs_pool_uuid, cont->c_uuid));
				whole_match = true;
				break;
			}
			/* otherwise, keep testing remaining filter parts */
		}
	}

out:
	if (rc == 0) {
		D_DEBUG(DB_MD, DF_CONT": whole filter %s\n",
			DP_CONT(cont->c_svc->cs_pool_uuid, cont->c_uuid),
			whole_match ? "matched" : "did not match");
		*match = whole_match;
	}

	return rc;
}

/* argument type for callback function to filter containers */
struct filter_cont_iter_args {
	uuid_t				 pool_uuid;

	/* Filter criteria specification */
	daos_pool_cont_filter_t		*filt;

	/* Number of containers in pool and conts[] index while counting */
	uint64_t			 ncont;

	/* conts[]: capacity*/
	uint64_t			 conts_len;
	struct daos_pool_cont_info2	*conts;
	struct cont_svc			*svc;
	struct rdb_tx			*tx;
};

/* callback function for filter containers iteration. */
static int
filter_cont_cb(daos_handle_t ih, d_iov_t *key, d_iov_t *val, void *varg)
{
	struct filter_cont_iter_args	*ap = varg;
	struct daos_pool_cont_info2	*pcinfo;
	uuid_t				 cont_uuid;
	struct cont			*cont;
	daos_prop_t			*prop = NULL;
	bool				 filt_match = false;
	int				 rc;
	(void)val;
	uint8_t proto_ver;

	rc = ds_cont_rpc_protocol(&proto_ver);
	if (rc)
		return rc;

	if (key->iov_len != sizeof(uuid_t)) {
		D_ERROR("invalid key size: key="DF_U64"\n", key->iov_len);
		return -DER_IO;
	}
	uuid_copy(cont_uuid, key->iov_buf);

	D_DEBUG(DB_MD, "pool/cont: "DF_CONTF": ncont=%zu, conts_len=%zu\n",
		DP_CONT(ap->pool_uuid, cont_uuid), ap->ncont, ap->conts_len);

	/* Lookup container, see if it matches filter specification before adding to ap->conts[] */
	rc = cont_lookup(ap->tx, ap->svc, cont_uuid, &cont);
	if (rc == -DER_CONT_DESTROYING) {
		/* Continue iterating. */
		return 0;
	} else if (rc != 0) {
		DL_INFO(rc, DF_CONT ": look up container", DP_CONT(ap->pool_uuid, cont_uuid));
		return rc;
	}

	rc = cont_filter_match(ap->tx, cont, ap->filt, &filt_match);
	if (rc != 0) {
		D_ERROR(DF_CONT": cont_match() failed, "DF_RC"\n",
			DP_CONT(ap->pool_uuid, cont_uuid), DP_RC(rc));
		goto out_cont;
	} else if (filt_match == false) {
		goto out_cont;
	}

	/* The container matches the filter specification: save information */

	/* Realloc conts[] if needed (double each time starting with 1) */
	if (ap->ncont == ap->conts_len) {
		void	*ptr;
		size_t	realloc_elems = (ap->conts_len == 0) ? 1 : ap->conts_len * 2;

		D_REALLOC_ARRAY(ptr, ap->conts, ap->conts_len, realloc_elems);
		if (ptr == NULL)
			D_GOTO(out_cont, rc = -DER_NOMEM);

		ap->conts = ptr;
		ap->conts_len = realloc_elems;
	}

	pcinfo = &ap->conts[ap->ncont];
	uuid_copy(pcinfo->pci_id.pci_uuid, cont_uuid);

	/* TODO: Specify client cont_proto_version. This is invoked from a pool client RPC */
	rc = cont_info_read(ap->tx, cont, proto_ver /* engine protocol version */,
			    &pcinfo->pci_cinfo);
	if (rc != 0) {
		D_ERROR(DF_CONT": read container info failed, "DF_RC"\n",
			DP_CONT(ap->pool_uuid, cont_uuid), DP_RC(rc));
		goto out_cont;
	}

	rc = cont_prop_read(ap->tx, cont, DAOS_CO_QUERY_PROP_LABEL, &prop, true);
	if (rc != 0) {
		D_ERROR(DF_CONT": cont_prop_read() failed, "DF_RC"\n",
			DP_CONT(ap->pool_uuid, cont_uuid), DP_RC(rc));
		memset(&pcinfo->pci_cinfo, 0, sizeof(pcinfo->pci_cinfo));
		goto out_cont;
	}

	memset(pcinfo->pci_id.pci_label, 0, sizeof(pcinfo->pci_id.pci_label));
	if (prop->dpp_entries[0].dpe_str) {
		strncpy(pcinfo->pci_id.pci_label, prop->dpp_entries[0].dpe_str,
			DAOS_PROP_LABEL_MAX_LEN);
		pcinfo->pci_id.pci_label[DAOS_PROP_LABEL_MAX_LEN] = '\0';
	}

	ap->ncont++;

	daos_prop_free(prop);

out_cont:
	cont_put(cont);

	return rc;
}

/**
 * Select/filter from the containers in a pool.
 *
 * \param[in]	pool_uuid	Pool UUID.
 * \param[in]	filt		Filtering criteria specification.
 * \param[out]	conts		Array of container extended info structures
 *				to be allocated. Caller must free.
 * \param[out]	ncont		Number of containers in the pool
 *				(number of items populated in conts[]).
 */
int
ds_cont_filter(uuid_t pool_uuid, daos_pool_cont_filter_t *filt,
	       struct daos_pool_cont_info2 **conts, uint64_t *ncont)
{
	int				 rc;
	struct cont_svc			*svc;
	struct rdb_tx			 tx;
	struct filter_cont_iter_args	 args;

	*conts = NULL;
	*ncont = 0;

	uuid_copy(args.pool_uuid, pool_uuid);
	args.filt = filt;
	args.ncont = 0;			/* number of containers in the pool */
	args.conts_len = 0;		/* allocated length of conts[] */
	args.conts = NULL;

	rc = cont_svc_lookup_leader(pool_uuid, 0 /* id */, &svc, NULL /* hint **/);
	if (rc != 0)
		D_GOTO(out, rc);
	args.svc = svc;

	rc = rdb_tx_begin(svc->cs_rsvc->s_db, svc->cs_rsvc->s_term, &tx);
	if (rc != 0)
		D_GOTO(out_svc, rc);
	args.tx = &tx;
	ABT_rwlock_rdlock(svc->cs_lock);

	rc = rdb_tx_iterate(&tx, &svc->cs_conts, false /* !backward */, filter_cont_cb, &args);

	/* read-only, so no rdb_tx_commit */
	ABT_rwlock_unlock(svc->cs_lock);
	rdb_tx_end(&tx);

out_svc:
	cont_svc_put_leader(svc);

out:
	D_DEBUG(DB_MD, "filter rc=%d, args.conts=%p, args.ncont="DF_U64"\n",
		rc, args.conts, args.ncont);

	if (rc != 0) {
		/* Error in iteration */
		D_FREE(args.conts);
	} else {
		*ncont = args.ncont;
		*conts = args.conts;
	}
	return rc;
}

/* argument type for callback function to upgrade containers */
struct upgrade_cont_iter_args {
	uuid_t				 pool_uuid;

	struct cont_svc			*svc;
	struct rdb_tx			*tx;
	/* total number of containers */
	uint32_t			cont_nrs;
	/* number of upgraded containers */
	uint32_t			cont_upgraded_nrs;
	/* if tx commit is needed after iteration */
	bool				need_commit;
};

/* callback function for upgrading containers iteration. */
static int
upgrade_cont_cb(daos_handle_t ih, d_iov_t *key, d_iov_t *val, void *varg)
{
	struct upgrade_cont_iter_args	*ap = varg;
	uuid_t				 cont_uuid;
	struct cont			*cont;
	d_iov_t				 value;
	uint64_t			 pda;
	uint64_t			 perf_domain;
	int				 rc;
	bool				 upgraded = false;
	uint32_t			 global_ver = 0;
	uint32_t			 from_global_ver;
	uint32_t			 obj_ver = 0;
	uint32_t			 nhandles = 0;
	daos_prop_t			*prop = NULL;
	struct daos_prop_entry		*entry;
	struct co_md_times		 mdtimes;
	(void)val;

	if (key->iov_len != sizeof(uuid_t)) {
		D_ERROR("invalid key size: key="DF_U64"\n", key->iov_len);
		return -DER_IO;
	}

	uuid_copy(cont_uuid, key->iov_buf);
	D_DEBUG(DB_MD, "pool/cont: "DF_CONTF"\n",
		DP_CONT(ap->pool_uuid, cont_uuid));

	rc = cont_lookup(ap->tx, ap->svc, cont_uuid, &cont);
	if (rc == -DER_CONT_DESTROYING) {
		/* Continue iterating. */
		return 0;
	} else if (rc != 0) {
		DL_INFO(rc, DF_CONT ": look up container", DP_CONT(ap->pool_uuid, cont_uuid));
		return rc;
	}

	if (DAOS_FAIL_CHECK(DAOS_FORCE_OBJ_UPGRADE)) {
		obj_ver = DAOS_POOL_OBJ_VERSION;
		d_iov_set(&value, &obj_ver, sizeof(obj_ver));
		rc = rdb_tx_update(ap->tx, &cont->c_prop,
				   &ds_cont_prop_cont_obj_version, &value);
		if (rc) {
			DL_ERROR(rc, "failed to upgrade container obj version pool/cont: " DF_CONTF,
				 DP_CONT(ap->pool_uuid, cont_uuid));
			goto out;
		}
		upgraded = true;
		/* Read all props for prop IV update */
		rc = cont_prop_read(ap->tx, cont, DAOS_CO_QUERY_PROP_ALL, &prop, false);
		if (rc) {
			D_ERROR(DF_CONTF" property fetch: %d\n", DP_CONT(ap->pool_uuid, cont_uuid),
				rc);
			goto out;
		}

		goto out;
	}

	d_iov_set(&value, &global_ver, sizeof(global_ver));
	rc = rdb_tx_lookup(ap->tx, &cont->c_prop,
			   &ds_cont_prop_cont_global_version, &value);
	if (rc && rc != -DER_NONEXIST)
		goto out;
	/* latest container, nothing to update */
	if (rc == 0 && global_ver == DAOS_POOL_GLOBAL_VERSION) {
		D_DEBUG(DB_MD, DF_CONTF" ver %u do not need upgrade.\n",
			DP_CONT(ap->pool_uuid, cont_uuid), global_ver);
		goto out;
	}

	if (global_ver > DAOS_POOL_GLOBAL_VERSION) {
		rc = -DER_NOTSUPPORTED;
		DL_ERROR(rc, "Downgrading pool/cont: " DF_CONTF " not supported",
			 DP_CONT(ap->pool_uuid, cont_uuid));
		goto out;
	}

	/* TODO? make sure global_ver == (DAOS_POOL_GLOBAL_VERSION - 1)? */

	/* Read all props for prop IV update */
	rc = cont_prop_read(ap->tx, cont, DAOS_CO_QUERY_PROP_ALL, &prop, false);
	if (rc)
		goto out;

	entry = daos_prop_entry_get(prop, DAOS_PROP_CO_GLOBAL_VERSION);
	D_ASSERT(entry != NULL);
	if (global_ver == 0) {
		D_ASSERT(daos_prop_is_set(entry) == false);
		entry->dpe_flags &= ~DAOS_PROP_ENTRY_NOT_SET;
	}
	entry->dpe_val = DAOS_POOL_GLOBAL_VERSION;
	D_DEBUG(DB_MD, "pool/cont: "DF_CONTF" upgrading layout %d->%d\n",
		DP_CONT(ap->pool_uuid, cont_uuid), global_ver, DAOS_POOL_GLOBAL_VERSION);

	from_global_ver = global_ver;
	global_ver = DAOS_POOL_GLOBAL_VERSION;
	rc = rdb_tx_update(ap->tx, &cont->c_prop,
			   &ds_cont_prop_cont_global_version, &value);
	if (rc) {
		DL_ERROR(rc, "failed to upgrade container global version pool/cont: " DF_CONTF,
			 DP_CONT(ap->pool_uuid, cont_uuid));
		goto out;
	}

	if (from_global_ver < DAOS_POOL_GLOBAL_VERSION_WITH_OIT_OID_KVS) {
		struct rdb_kvs_attr	attr;

		d_iov_set(&value, NULL, 0);
		rc = rdb_tx_lookup(ap->tx, &cont->c_prop, &ds_cont_prop_oit_oids, &value);
		/* There was a bug that oit oids might be created already see DAOS-14799 */
		if (rc && rc != -DER_NONEXIST) {
			DL_ERROR(rc, "failed to lookup oit oid kvs pool/cont: " DF_CONTF,
				 DP_CONT(ap->pool_uuid, cont_uuid));
			goto out;
		}

		/* Create the oit oids index KVS. */
		if (rc == -DER_NONEXIST) {
			attr.dsa_class = RDB_KVS_GENERIC;
			attr.dsa_order = 16;
			rc = rdb_tx_create_kvs(ap->tx, &cont->c_prop, &ds_cont_prop_oit_oids, &attr);
			if (rc != 0) {
				D_ERROR(DF_CONT" failed to create container oit oids KVS: "
					""DF_RC"\n",
					DP_CONT(ap->pool_uuid, cont_uuid), DP_RC(rc));
				goto out;
			}
		}
	}

	entry = daos_prop_entry_get(prop, DAOS_PROP_CO_OBJ_VERSION);
	D_ASSERT(entry != NULL);
	entry->dpe_val = DAOS_POOL_OBJ_VERSION;
	entry->dpe_flags &= ~DAOS_PROP_ENTRY_NOT_SET;
	obj_ver = DAOS_POOL_OBJ_VERSION;
	d_iov_set(&value, &obj_ver, sizeof(obj_ver));
	rc = rdb_tx_update(ap->tx, &cont->c_prop, &ds_cont_prop_cont_obj_version, &value);
	if (rc) {
		DL_ERROR(rc, "failed to upgrade container obj version pool/cont: " DF_CONTF,
			 DP_CONT(ap->pool_uuid, cont_uuid));
		goto out;
	}

	upgraded = true;

	d_iov_set(&value, &pda, sizeof(pda));
	rc = rdb_tx_lookup(ap->tx, &cont->c_prop,
			   &ds_cont_prop_ec_pda, &value);
	if (rc && rc != -DER_NONEXIST)
		goto out;
	if (rc == -DER_NONEXIST) {
		pda = DAOS_PROP_PO_EC_PDA_DEFAULT;
		rc  = rdb_tx_update(ap->tx, &cont->c_prop, &ds_cont_prop_ec_pda, &value);
		if (rc) {
			DL_ERROR(rc, "failed to upgrade container ec_pda pool/cont: " DF_CONTF,
				 DP_CONT(ap->pool_uuid, cont_uuid));
			goto out;
		}
		upgraded = true;
		entry = daos_prop_entry_get(prop, DAOS_PROP_CO_EC_PDA);
		D_ASSERT(entry != NULL);
		D_ASSERT(daos_prop_is_set(entry) == false);
		entry->dpe_flags &= ~DAOS_PROP_ENTRY_NOT_SET;
		entry->dpe_val = pda;
	}

	rc = rdb_tx_lookup(ap->tx, &cont->c_prop, &ds_cont_prop_rp_pda,
			   &value);
	if (rc && rc != -DER_NONEXIST)
		goto out;
	if (rc == -DER_NONEXIST) {
		pda = DAOS_PROP_PO_RP_PDA_DEFAULT;
		rc  = rdb_tx_update(ap->tx, &cont->c_prop, &ds_cont_prop_rp_pda, &value);
		if (rc) {
			DL_ERROR(rc, "failed to upgrade container rp_pda pool/cont: " DF_CONTF,
				 DP_CONT(ap->pool_uuid, cont_uuid));
			goto out;
		}
		upgraded = true;
		entry = daos_prop_entry_get(prop, DAOS_PROP_CO_RP_PDA);
		D_ASSERT(entry != NULL);
		D_ASSERT(daos_prop_is_set(entry) == false);
		entry->dpe_flags &= ~DAOS_PROP_ENTRY_NOT_SET;
		entry->dpe_val = pda;
	}

	d_iov_set(&value, &perf_domain, sizeof(perf_domain));
	rc = rdb_tx_lookup(ap->tx, &cont->c_prop, &ds_cont_prop_perf_domain, &value);
	if (rc && rc != -DER_NONEXIST)
		goto out;
	if (rc == -DER_NONEXIST) {
		perf_domain = DAOS_PROP_CO_PERF_DOMAIN_DEFAULT;
		rc = rdb_tx_update(ap->tx, &cont->c_prop, &ds_cont_prop_perf_domain, &value);
		if (rc) {
			DL_ERROR(rc, "failed to upgrade container perf_domain pool/cont: " DF_CONTF,
				 DP_CONT(ap->pool_uuid, cont_uuid));
			goto out;
		}
		upgraded = true;
		entry = daos_prop_entry_get(prop, DAOS_PROP_CO_PERF_DOMAIN);
		D_ASSERT(entry != NULL);
		D_ASSERT(daos_prop_is_set(entry) == false);
		entry->dpe_flags &= ~DAOS_PROP_ENTRY_NOT_SET;
		entry->dpe_val = perf_domain;
	}

	rc = rdb_tx_lookup(ap->tx, &cont->c_prop, &ds_cont_prop_scrubber_disabled, &value);
	if (rc && rc != -DER_NONEXIST)
		goto out;
	if (rc == -DER_NONEXIST) {
		pda = 0;
		rc = rdb_tx_update(ap->tx, &cont->c_prop, &ds_cont_prop_scrubber_disabled, &value);
		if (rc) {
			DL_ERROR(rc,
				 "failed to upgrade container scrubbing disabled prop: " DF_CONTF,
				 DP_CONT(ap->pool_uuid, cont_uuid));
			goto out;
		}
		upgraded = true;
	}

	/* Initialize number of open handles to zero */
	d_iov_set(&value, &nhandles, sizeof(nhandles));
	rc = rdb_tx_lookup(ap->tx, &cont->c_prop, &ds_cont_prop_nhandles, &value);
	if (rc && rc != -DER_NONEXIST)
		goto out;
	if (rc == -DER_NONEXIST) {
		rc = rdb_tx_update(ap->tx, &cont->c_prop, &ds_cont_prop_nhandles, &value);
		if (rc) {
			DL_ERROR(rc, "failed to upgrade container nhandles pool/cont: " DF_CONTF,
				 DP_CONT(ap->pool_uuid, cont_uuid));
			goto out;
		}
		upgraded = true;
	}

	/* Initialize or update container open / metadata modify times.
	 * Update modify time even when the container already has co_md_times key in properties KVS.
	 */
	d_iov_set(&value, &mdtimes, sizeof(mdtimes));
	rc = rdb_tx_lookup(ap->tx, &cont->c_prop,
			   &ds_cont_prop_co_md_times, &value);
	if (rc && rc != -DER_NONEXIST)
		goto out;
	else if (rc == -DER_NONEXIST) {
		if (from_global_ver >= DAOS_POOL_GLOBAL_VERSION_WITH_CONT_MDTIMES) {
			D_ERROR(DF_CONT": version %u container metadata is missing co_md_times!\n",
				DP_CONT(ap->pool_uuid, cont_uuid), from_global_ver);
			goto out;
		}

		mdtimes.otime = 0;
	}

	mdtimes.mtime = d_hlc_get();
	rc = rdb_tx_update(ap->tx, &cont->c_prop, &ds_cont_prop_co_md_times, &value);
	if (rc) {
		DL_ERROR(rc, "failed to upgrade container co_md_times/cont: " DF_CONTF,
			 DP_CONT(ap->pool_uuid, cont_uuid));
		goto out;
	}
	upgraded = true;
	D_DEBUG(DB_MD, DF_CONT": set metadata times: open="DF_X64", modify="DF_X64"\n",
		DP_CONT(ap->pool_uuid, cont_uuid), mdtimes.otime, mdtimes.mtime);

out:
	if (rc == 0) {
		ap->cont_nrs++;
		if (upgraded) {
			/* Yield in case there are too many containers. */
			if ((ap->cont_upgraded_nrs + 1) % 32 == 0) {
				rc = rdb_tx_commit(ap->tx);
				ap->need_commit = false;
				if (rc)
					goto out_free_prop;
				rdb_tx_end(ap->tx);
				ABT_thread_yield();
				rc = rdb_tx_begin(ap->svc->cs_rsvc->s_db,
						  ap->svc->cs_rsvc->s_term, ap->tx);
				if (rc)
					goto out_free_prop;
			} else {
				ap->need_commit = true;
			}
			ap->cont_upgraded_nrs++;
			rc = cont_iv_prop_update(ap->svc->cs_pool->sp_iv_ns,
						 cont_uuid, prop, true);
			if (rc)
				D_ERROR(DF_UUID": failed to update prop IV for cont, "
					DF_RC"\n", DP_UUID(cont_uuid), DP_RC(rc));
		}
	}
out_free_prop:
	D_DEBUG(DB_MD, "pool/cont: "DF_CONTF" upgrade: "DF_RC"\n",
		DP_CONT(ap->pool_uuid, cont_uuid), DP_RC(rc));
	if (prop)
		daos_prop_free(prop);
	cont_put(cont);
	return rc;
}

/**
 * upgrade all containers in a pool.
 *
 * \param[in]	pool_uuid	Pool UUID.
 */
int
ds_cont_upgrade(uuid_t pool_uuid, struct cont_svc *svc)
{
	int				rc;
	struct rdb_tx			tx;
	struct upgrade_cont_iter_args	args = { 0 };
	bool				need_put_leader = false;

	uuid_copy(args.pool_uuid, pool_uuid);

	if (!svc) {
		rc = cont_svc_lookup_leader(pool_uuid, 0 /* id */, &svc,
					    NULL /* hint **/);
		if (rc != 0)
			D_GOTO(out_svc, rc);
		need_put_leader = true;
	}

	args.svc = svc;
	rc = rdb_tx_begin(svc->cs_rsvc->s_db, svc->cs_rsvc->s_term, &tx);
	if (rc != 0)
		D_GOTO(out_svc, rc);
	args.tx = &tx;
	args.need_commit = false;
	ABT_rwlock_wrlock(svc->cs_lock);

	rc = rdb_tx_iterate(&tx, &svc->cs_conts, false /* !backward */,
			    upgrade_cont_cb, &args);
	if (rc == 0 && args.need_commit)
		rc = rdb_tx_commit(&tx);

	ABT_rwlock_unlock(svc->cs_lock);
	rdb_tx_end(&tx);

out_svc:
	D_DEBUG(DB_MD, DF_UUID" upgrade all container: rc %d\n", DP_UUID(pool_uuid), rc);
	if (need_put_leader)
		cont_svc_put_leader(svc);

	return rc;
}

int
ds_cont_rf_check(uuid_t pool_uuid, uuid_t cont_uuid, struct rdb_tx *tx)
{
	struct cont_svc		*svc = NULL;
	struct cont		*cont = NULL;
	struct ds_pool		*pool;
	daos_prop_t		*prop = NULL;
	daos_prop_t		*stat_prop = NULL;
	struct daos_prop_entry	*entry;
	struct daos_co_status	stat = { 0 };
	int			rc;

	rc = cont_svc_lookup_leader(pool_uuid, 0 /* id */, &svc, NULL /* hint **/);
	if (rc != 0)
		D_GOTO(out, rc);

	rc = cont_lookup(tx, svc, cont_uuid, &cont);
	if (rc != 0) {
		DL_INFO(rc, DF_CONT ": look up container", DP_CONT(pool_uuid, cont_uuid));
		D_GOTO(out, rc);
	}

	pool = svc->cs_pool;
	rc = cont_prop_read(tx, cont, DAOS_CO_QUERY_PROP_ALL, &prop, false);
	if (rc != 0) {
		D_ERROR(DF_CONT ": failed to read prop for cont: " DF_RC "\n",
			DP_CONT(pool_uuid, cont_uuid), DP_RC(rc));
		D_GOTO(out, rc);
	}

	entry = daos_prop_entry_get(prop, DAOS_PROP_CO_STATUS);
	D_ASSERT(entry != NULL);
	daos_prop_val_2_co_status(entry->dpe_val, &stat);
	if (stat.dcs_status == DAOS_PROP_CO_UNCLEAN) {
		D_DEBUG(DB_MD, DF_CONT" %u status %u is unhealthy.\n",
			DP_CONT(pool_uuid, cont_uuid), stat.dcs_pm_ver, stat.dcs_status);
		D_GOTO(out, rc = -DER_RF);
	}

	rc = ds_pool_rf_verify(pool, stat.dcs_pm_ver, daos_cont_prop2redunlvl(prop),
			       daos_cont_prop2redunfac(prop));
	if (rc != -DER_RF) {
		DL_CDEBUG(rc == 0, DB_MD, DLOG_ERR, rc, DF_CONT ", verify",
			  DP_CONT(pool_uuid, cont_uuid));
		D_GOTO(out, rc);
	}

	D_DEBUG(DB_MD, DF_CONT" ver %u set unhealthy.\n",
		DP_CONT(pool_uuid, cont_uuid), ds_pool_get_version(pool));
	stat_prop = daos_prop_alloc(1);
	if (stat_prop == NULL)
		D_GOTO(out, rc = -DER_NOMEM);

	stat.dcs_pm_ver = ds_pool_get_version(pool);
	stat.dcs_status = DAOS_PROP_CO_UNCLEAN;

	/* Update healthy status RDB property */
	stat_prop->dpp_entries[0].dpe_val = daos_prop_co_status_2_val(&stat);
	stat_prop->dpp_entries[0].dpe_type = DAOS_PROP_CO_STATUS;
	rc = cont_prop_write(tx, &cont->c_prop, stat_prop, false);
	if (rc != 0)
		D_GOTO(out, rc);

	/* Update prop IV with merged prop */
	entry->dpe_val = daos_prop_co_status_2_val(&stat);
	rc = cont_iv_prop_update(pool->sp_iv_ns, cont_uuid, prop, false);
	if (rc) {
		D_ERROR(DF_UUID": failed to update prop IV for cont, "
			DF_RC"\n", DP_UUID(cont_uuid), DP_RC(rc));
		goto out;
	}
out:
	if (cont != NULL)
		cont_put(cont);
	if (prop != NULL)
		daos_prop_free(prop);
	if (stat_prop != NULL)
		daos_prop_free(stat_prop);
	if (svc != NULL)
		cont_svc_put_leader(svc);

	D_DEBUG(DB_MD, "check pool/cont: "DF_CONT": "DF_RC"\n",
		DP_CONT(pool_uuid, cont_uuid), DP_RC(rc));

	return rc;
}

struct cont_rdb_iter_arg {
	struct cont_svc	*svc;
	struct rdb_tx	*tx;
	cont_rdb_iter_cb_t iter_cb;
	void		*cb_arg;
};

static int
cont_rdb_iter_cb(daos_handle_t ih, d_iov_t *key, d_iov_t *val, void *varg)
{
	struct cont_rdb_iter_arg *args = varg;
	uuid_t			 cont_uuid;
	int			 rc;

	uuid_copy(cont_uuid, key->iov_buf);

	rc = args->iter_cb(args->svc->cs_pool->sp_uuid, cont_uuid, args->tx, args->cb_arg);

	return rc;
}

int
ds_cont_rdb_iterate(struct cont_svc *svc, cont_rdb_iter_cb_t iter_cb, void *cb_arg)
{
	struct cont_rdb_iter_arg	args = { 0 };
	struct rdb_tx			tx;
	int				rc;

	args.svc = svc;
	rc = rdb_tx_begin(svc->cs_rsvc->s_db, svc->cs_rsvc->s_term, &tx);
	if (rc != 0)
		D_GOTO(out_svc, rc);

	args.tx = &tx;
	args.cb_arg = cb_arg;
	args.iter_cb = iter_cb;
	ABT_rwlock_wrlock(svc->cs_lock);
	rc = rdb_tx_iterate(&tx, &svc->cs_conts, false /* !backward */, cont_rdb_iter_cb, &args);
	ABT_rwlock_unlock(svc->cs_lock);
	if (rc < 0) {
		D_ERROR(DF_UUID" iterate error: %d\n", DP_UUID(svc->cs_pool_uuid), rc);
		D_GOTO(tx_end, rc);
	}

	rc = rdb_tx_commit(&tx);
	if (rc)
		D_ERROR("rdb tx commit error: %d\n", rc);
tx_end:
	rdb_tx_end(&tx);

out_svc:
	D_DEBUG(DB_MD, DF_UUID" container iter: rc %d\n", DP_UUID(svc->cs_pool_uuid), rc);

	return rc;
}

static int
cont_op_with_hdl(struct rdb_tx *tx, struct ds_pool_hdl *pool_hdl, struct cont *cont,
		 struct container_hdl *hdl, crt_rpc_t *rpc, bool dup_op,
		 struct ds_pool_svc_op_val *op_val, bool *update_mtime)
{
	struct cont_pool_metrics *metrics;
	int			  rc;

	*update_mtime = false;

	switch (opc_get(rpc->cr_opc)) {
	case CONT_QUERY:
		rc = cont_query(tx, pool_hdl, cont, hdl, rpc);
		if (likely(rc == 0)) {
			metrics = pool_hdl->sph_pool->sp_metrics[DAOS_CONT_MODULE];
			d_tm_inc_counter(metrics->query_total, 1);
		}
		return rc;
	case CONT_ATTR_LIST:
		return cont_attr_list(tx, pool_hdl, cont, hdl, rpc);
	case CONT_ATTR_GET:
		return cont_attr_get(tx, pool_hdl, cont, hdl, rpc);
	case CONT_ATTR_SET:
		if (dup_op)
			return 0; /* reply rc will be op_val->ov_rc */
		*update_mtime = true;
		return cont_attr_set(tx, pool_hdl, cont, hdl, rpc);
	case CONT_ATTR_DEL:
		if (dup_op)
			return 0; /* reply rc will be op_val->ov_rc */
		*update_mtime = true;
		return cont_attr_del(tx, pool_hdl, cont, hdl, rpc);
	case CONT_EPOCH_AGGREGATE:
		/* dead code? */
		*update_mtime = true;
		return ds_cont_epoch_aggregate(tx, pool_hdl, cont, hdl, rpc);
	case CONT_SNAP_LIST:
		return ds_cont_snap_list(tx, pool_hdl, cont, hdl, rpc);
	case CONT_SNAP_CREATE:
		if (dup_op) {
			struct cont_epoch_op_v8_out *out = crt_reply_get(rpc);

			out->ceo_epoch = *(daos_epoch_t *)op_val->ov_resvd;
			return 0; /* reply rc will be op_val->ov_rc; */
		}
		*update_mtime = true;
		return ds_cont_snap_create(tx, pool_hdl, cont, hdl, rpc, op_val);
	case CONT_SNAP_DESTROY:
		if (dup_op)
			return 0; /* reply rc will be op_val->ov_rc */
		*update_mtime = true;
		return ds_cont_snap_destroy(tx, pool_hdl, cont, hdl, rpc);
	case CONT_PROP_SET:
		if (dup_op)
			return 0; /* reply rc will be op_val->ov_rc */
		*update_mtime = true;
		return ds_cont_prop_set(tx, pool_hdl, cont, hdl, rpc);
	case CONT_ACL_UPDATE:
		if (dup_op)
			return 0; /* reply rc will be op_val->ov_rc */
		*update_mtime = true;
		return ds_cont_acl_update(tx, pool_hdl, cont, hdl, rpc);
	case CONT_ACL_DELETE:
		if (dup_op)
			return 0; /* reply rc will be op_val->ov_rc */
		*update_mtime = true;
		return ds_cont_acl_delete(tx, pool_hdl, cont, hdl, rpc);
	case CONT_SNAP_OIT_OID_GET:
		return ds_cont_snap_oit_oid_get(tx, pool_hdl, cont, hdl, rpc);
	case CONT_SNAP_OIT_CREATE:
		if (dup_op)
			return 0; /* reply rc will be op_val->ov_rc */
		*update_mtime = true;
		return ds_cont_snap_oit_create(tx, pool_hdl, cont, hdl, rpc);
	case CONT_SNAP_OIT_DESTROY:
		if (dup_op)
			return 0; /* reply rc will be op_val->ov_rc */
		*update_mtime = true;
		return ds_cont_snap_oit_destroy(tx, pool_hdl, cont, hdl, rpc);
	default:
		D_ASSERT(0);
	}

	return 0;
}

/*
 * Look up the container handle, or if the RPC does not need this, call the
 * final handler.
 */
static int
cont_op_with_cont(struct rdb_tx *tx, struct ds_pool_hdl *pool_hdl, struct cont *cont,
		  crt_rpc_t *rpc, bool *update_mtime, bool dup_op,
		  struct ds_pool_svc_op_val *op_val)
{
	struct cont_op_in		*in = crt_req_get(rpc);
	d_iov_t				 key;
	d_iov_t				 value;
	struct container_hdl		 hdl;
	struct cont_pool_metrics	*metrics;
	bool				 update_mtime_needed = false;
	int                              rc                  = 0;

	metrics = pool_hdl->sph_pool->sp_metrics[DAOS_CONT_MODULE];

	switch (opc_get(rpc->cr_opc)) {
	case CONT_OPEN:
	case CONT_OPEN_BYLABEL:
		rc = cont_open(tx, pool_hdl, cont, rpc, dup_op, op_val);
		if ((rc == 0) && !dup_op)
			d_tm_inc_counter(metrics->open_total, 1);
		break;
	case CONT_CLOSE:
		if (dup_op)
			break;
		rc = cont_close(tx, pool_hdl, cont, rpc, &update_mtime_needed);
		if (likely(rc == 0))
			d_tm_inc_counter(metrics->close_total, 1);
		break;
	case CONT_DESTROY:
	case CONT_DESTROY_BYLABEL:
		if (dup_op)
			break;
		rc = cont_destroy(tx, pool_hdl, cont, rpc);
		if (likely(rc == 0))
			d_tm_inc_counter(metrics->destroy_total, 1);
		break;
	default:
		/* Look up the container handle. */
		d_iov_set(&key, in->ci_hdl, sizeof(uuid_t));
		d_iov_set(&value, &hdl, sizeof(hdl));
		rc = rdb_tx_lookup(tx, &cont->c_svc->cs_hdls, &key, &value);
		if (rc != 0) {
			if (rc == -DER_NONEXIST) {
				rc = -DER_NO_HDL;
				DL_ERROR(rc, DF_CONT ": rejecting unauthorized operation: " DF_UUID,
					 DP_CONT(cont->c_svc->cs_pool_uuid, cont->c_uuid),
					 DP_UUID(in->ci_hdl));
			} else {
				DL_ERROR(rc,
					 DF_CONT ": failed to look up container handle " DF_UUID,
					 DP_CONT(cont->c_svc->cs_pool_uuid, cont->c_uuid),
					 DP_UUID(in->ci_hdl));
			}
			goto out;
		}
		rc = cont_op_with_hdl(tx, pool_hdl, cont, &hdl, rpc, dup_op, op_val,
				      &update_mtime_needed);
		if (rc != 0)
			goto out;
	}
out:
	if (rc == 0)
		*update_mtime = update_mtime_needed;

	return rc;
}

void
ds_cont_prop_iv_update(struct cont_svc *svc, uuid_t cont_uuid)
{
	struct rdb_tx	tx;
	struct cont	*cont = NULL;
	daos_prop_t	*prop = NULL;
	int		rc;

	/* Only happens on xstream 0 */
	D_ASSERT(dss_get_module_info()->dmi_xs_id == 0);
	rc = rdb_tx_begin(svc->cs_rsvc->s_db, svc->cs_rsvc->s_term, &tx);
	if (rc != 0) {
		D_ERROR(DF_UUID": Failed to start rdb tx: %d\n",
			DP_UUID(svc->cs_pool_uuid), rc);
		return;
	}

	ABT_rwlock_rdlock(svc->cs_lock);
	rc = cont_lookup(&tx, svc, cont_uuid, &cont);
	if (rc != 0) {
		DL_INFO(rc, DF_CONT ": look up container", DP_CONT(svc->cs_pool_uuid, cont_uuid));
		D_GOTO(out_lock, rc);
	}

	rc = cont_prop_read(&tx, cont, DAOS_CO_QUERY_PROP_ALL, &prop, false);
	if (rc)
		D_ERROR(DF_CONT": prop read failed:"DF_RC"\n",
			DP_CONT(svc->cs_pool_uuid, cont_uuid), DP_RC(rc));
	cont_put(cont);

out_lock:
	ABT_rwlock_unlock(svc->cs_lock);
	rdb_tx_end(&tx);
	if (rc == 0) {
		/* Update prop IV with merged prop */
		rc = cont_iv_prop_update(svc->cs_pool->sp_iv_ns, cont_uuid, prop, true);
		if (rc)
			D_ERROR(DF_CONT": failed to update prop IV for cont, "
				DF_RC"\n", DP_CONT(svc->cs_pool_uuid, cont_uuid),
				DP_RC(rc));
	}

	if (prop != NULL)
		daos_prop_free(prop);
}

static bool
cont_op_is_write(crt_opcode_t opc)
{
	bool is_write;

	switch (opc) {
	case CONT_QUERY:
	case CONT_ATTR_GET:
	case CONT_ATTR_LIST:
	case CONT_SNAP_LIST:
	case CONT_SNAP_OIT_OID_GET:
		is_write = false;
		break;
	default:
		is_write = true;
		break;
	}
	return is_write;
}

/* Check if this is a duplicate/retry operation that was already done, and if so the stored result.
 * Return the answer in is_dup (when rc == 0). Further when is_dup is true, assign value into valp.
 */
static int
cont_op_lookup(struct rdb_tx *tx, struct ds_pool_hdl *pool_hdl, struct cont_svc *svc,
	       crt_rpc_t *rpc, bool *is_dup, struct ds_pool_svc_op_val *valp)
{
	struct cont_op_v8_in *in8 = crt_req_get(rpc);
	crt_opcode_t          opc = opc_get(rpc->cr_opc);
	int                   rc  = 0;

	/* If client didn't provide a key (old protocol), skip */
	if (opc_get_rpc_ver(rpc->cr_opc) < CONT_PROTO_VER_WITH_SVC_OP_KEY)
		goto out;

	/* If the operation is not a write, skip (read-only ops not tracked for duplicates) */
	if (!cont_op_is_write(opc))
		goto out;

	rc = ds_pool_svc_ops_lookup(tx, NULL /* pool_svc */, pool_hdl->sph_pool->sp_uuid,
				    &in8->ci_cli_id, in8->ci_time, is_dup, valp);

out:
	return rc;
}

/* Save results of the operation in svc_ops KVS, in the existing rdb_tx context. */
static int
cont_op_save(struct rdb_tx *tx, struct ds_pool_hdl *pool_hdl, struct cont_svc *svc, crt_rpc_t *rpc,
	     bool dup_op, int rc_in, struct ds_pool_svc_op_val *op_valp)
{
	struct cont_op_v8_in     *in8 = crt_req_get(rpc);
	crt_opcode_t              opc = opc_get(rpc->cr_opc);
	int                       rc  = 0;

	if (!dup_op)
		op_valp->ov_rc = rc_in;

	/* If client didn't provide a key (old protocol), skip */
	if (opc_get_rpc_ver(rpc->cr_opc) < CONT_PROTO_VER_WITH_SVC_OP_KEY)
		goto out;

	/* If the operation is not a write, skip (read-only ops not tracked for duplicates) */
	if (!cont_op_is_write(opc))
		goto out;

	rc = ds_pool_svc_ops_save(tx, NULL /* pool_svc */, svc->cs_pool_uuid, &in8->ci_cli_id,
				  in8->ci_time, dup_op, rc_in, op_valp);

out:
	return rc;
}

/*
 * Look up the container, or if the RPC does not need this, call the final
 * handler.
 */
static int
cont_op_with_svc(struct ds_pool_hdl *pool_hdl, struct cont_svc *svc, crt_rpc_t *rpc)
{
	bool                             dir_locked = false;
	struct cont_op_in               *in       = crt_req_get(rpc);
	struct cont_op_out              *out      = crt_reply_get(rpc);
	struct cont_open_bylabel_v8_out *olbl_out = NULL;
	struct rdb_tx                    tx;
	crt_opcode_t                     opc  = opc_get(rpc->cr_opc);
	struct cont                     *cont = NULL;
	struct cont_pool_metrics        *metrics;
	bool                             update_mtime    = false;
	const char                      *clbl            = NULL;
	bool                             dup_op          = false;
	struct ds_pool_svc_op_val        op_val          = {0};
	struct cont_dbl_op_val          *cdbl_op_val     = NULL;
	bool                             fi_pass_noreply = DAOS_FAIL_CHECK(DAOS_MD_OP_PASS_NOREPLY);
	bool                             fi_fail_noreply = DAOS_FAIL_CHECK(DAOS_MD_OP_FAIL_NOREPLY);
	bool                             fi_pass_nl_noreply;
	bool                             fi_fail_nl_noreply;
	int                              rc;

	fi_pass_nl_noreply = DAOS_FAIL_CHECK(DAOS_MD_OP_PASS_NOREPLY_NEWLDR);
	fi_fail_nl_noreply = DAOS_FAIL_CHECK(DAOS_MD_OP_FAIL_NOREPLY_NEWLDR);

	rc = rdb_tx_begin(svc->cs_rsvc->s_db, svc->cs_rsvc->s_term, &tx);
	if (rc != 0)
		goto out;

	/* TODO: Implement per-container locking. */
	if (cont_op_is_write(opc))
		ABT_rwlock_wrlock(svc->cs_lock);
	else
		ABT_rwlock_rdlock(svc->cs_lock);

	/*
	 * What changes the container directory holds its read lock until the transaction is
	 * committed, see ds_pool_cont_dir_changed(). After cs_lock, never the other way.
	 */
	dir_locked = (opc == CONT_CREATE || opc == CONT_DESTROY || opc == CONT_DESTROY_BYLABEL);
	if (dir_locked)
		ds_pool_cont_dir_rdlock(svc->cs_rsvc);

	rc = cont_op_lookup(&tx, pool_hdl, svc, rpc, &dup_op, &op_val);
	if (rc != 0)
		goto out_lock;
	else if (fi_fail_noreply || fi_fail_nl_noreply)
		goto out_commit;

	switch (opc) {
	case CONT_CREATE:
		if (dup_op)
			goto out_commit;
		rc = cont_create(&tx, pool_hdl, svc, rpc);
		if (likely(rc == 0)) {
			metrics = pool_hdl->sph_pool->sp_metrics[DAOS_CONT_MODULE];
			d_tm_inc_counter(metrics->create_total, 1);
		}
		break;
	case CONT_OPEN_BYLABEL:
		cont_op_in_get_label(rpc, &clbl);
		olbl_out = crt_reply_get(rpc);
		rc       = cont_lookup_bylabel(&tx, svc, clbl, &cont);
		if (rc != 0)
			goto out_commit;
		/* NB: call common cont_op_with_cont() same as CONT_OPEN case */
		rc = cont_op_with_cont(&tx, pool_hdl, cont, rpc, &update_mtime, dup_op, &op_val);
		uuid_copy(olbl_out->colo_uuid, cont->c_uuid);
		break;
	case CONT_DESTROY_BYLABEL:
		cdbl_op_val = (struct cont_dbl_op_val *)op_val.ov_resvd;
		if (dup_op)
			goto out_commit;
		cont_op_in_get_label(rpc, &clbl);
		rc = cont_lookup_bylabel(&tx, svc, clbl, &cont);
		if (rc != 0)
			goto out_commit;
		cdbl_op_val->cdv_magic = CONT_DBL_OP_VAL_MAGIC;
		uuid_copy(cdbl_op_val->cdv_uuid, cont->c_uuid);
		rc = cont_op_with_cont(&tx, pool_hdl, cont, rpc, &update_mtime, dup_op, &op_val);
		break;
	default:
		if ((opc == CONT_DESTROY) && dup_op)
			goto out_commit;
		rc = cont_lookup(&tx, svc, in->ci_uuid, &cont);
		if (rc != 0)
			goto out_commit;
		rc = cont_op_with_cont(&tx, pool_hdl, cont, rpc, &update_mtime, dup_op, &op_val);
	}

	if (rc != 0)
		goto out_commit;

	/* Update container metadata modified times as applicable
	 * NB: this is a NOOP if the pool has not been upgraded to the layout containing mdtimes.
	 */
	rc = get_metadata_times(&tx, cont, false /* otime */, update_mtime, NULL /* times */);
	if (rc != 0)
		goto out_commit;

out_commit:
	if ((rc == 0) && !dup_op && (fi_fail_noreply || fi_fail_nl_noreply))
		rc = -DER_MISC;
	/*
	 * A create or a destroy which failed commits nothing of what it did before it failed:
	 * the container, its label and the count of the directory change together or not at
	 * all. Otherwise it depends on whether the result is saved below.
	 */
	if (dir_locked && rc != 0 && !dup_op)
		rdb_tx_discard(&tx);
	rc = cont_op_save(&tx, pool_hdl, svc, rpc, dup_op, rc, &op_val);
	if (rc != 0)
		goto out_contref;

	rc = rdb_tx_commit(&tx);
	if (rc != 0) {
		DL_ERROR(rc, DF_CONT ": rpc=%p opc=%u hdl=" DF_UUID " rdb_tx_commit failed",
			 DP_CONT(pool_hdl->sph_pool->sp_uuid, in->ci_uuid), rpc, opc,
			 DP_UUID(in->ci_hdl));
		goto out_contref;
	}
	rc = op_val.ov_rc;

out_contref:
	if (cont)
		cont_put(cont);
out_lock:
	if (dir_locked)
		ds_pool_cont_dir_unlock(svc->cs_rsvc);
	ABT_rwlock_unlock(svc->cs_lock);
	rdb_tx_end(&tx);
	if (rc != 0)
		goto out;

	if (opc == CONT_DESTROY_BYLABEL || opc == CONT_DESTROY) {
		uuid_t *uuid;

		/* Determine the UUID of the container. */
		if (opc == CONT_DESTROY_BYLABEL) {
			/*
			 * Looking up by label again might be unsafe. See the comment for
			 * cont_dbl_op_val.
			 */
			if (dup_op) {
				if (cdbl_op_val->cdv_magic != CONT_DBL_OP_VAL_MAGIC) {
					/*
					 * From a previous version, which should have finished
					 * destroying the container already.
					 */
					D_DEBUG(DB_MD, DF_CONT ": invalid cdv_magic: label=%s\n",
						DP_CONT(pool_hdl->sph_pool->sp_uuid, in->ci_uuid),
						clbl);
					rc = 0;
					goto out;
				}
				if (uuid_is_null(cdbl_op_val->cdv_uuid)) {
					D_ERROR(DF_CONT ": invalid cdv_uuid: label=%s\n",
						DP_CONT(pool_hdl->sph_pool->sp_uuid, in->ci_uuid),
						clbl);
					rc = -DER_IO;
					goto out;
				}
			}
			uuid = &cdbl_op_val->cdv_uuid;
		} else {
			uuid = &in->ci_uuid;
		}

		rc = cont_destroyer_request(svc, *uuid, true /* wait */);
		if (rc != 0) {
			DL_INFO(rc, DF_CONT ": unable to request container destroy",
				DP_CONT(pool_hdl->sph_pool->sp_uuid, *uuid));
			goto out;
		}
	}

out:
	if ((rc == 0) && !dup_op) {
		/* Propagate new snapshot list by IV */
		if (opc == CONT_SNAP_CREATE || opc == CONT_SNAP_DESTROY)
			ds_cont_update_snap_iv(svc, in->ci_uuid);
		else if (opc == CONT_PROP_SET || opc == CONT_ACL_UPDATE || opc == CONT_ACL_DELETE)
			ds_cont_prop_iv_update(svc, in->ci_uuid);
	}

	if ((rc == 0) && !dup_op && fi_pass_noreply) {
		rc = -DER_TIMEDOUT;
		D_DEBUG(DB_MD, DF_CONT ": fault injected: DAOS_MD_OP_PASS_NOREPLY\n",
			DP_CONT(pool_hdl->sph_pool->sp_uuid, in->ci_uuid));
	}
	if ((rc == -DER_MISC) && !dup_op && fi_fail_noreply) {
		rc = -DER_TIMEDOUT;
		D_DEBUG(DB_MD, DF_CONT ": fault injected: DAOS_MD_OP_FAIL_NOREPLY\n",
			DP_CONT(pool_hdl->sph_pool->sp_uuid, in->ci_uuid));
	}
	if ((rc == 0) && !dup_op && fi_pass_nl_noreply) {
		rc = -DER_TIMEDOUT;
		D_DEBUG(DB_MD, DF_CONT ": fault injected: DAOS_MD_OP_PASS_NOREPLY_NEWLDR\n",
			DP_CONT(pool_hdl->sph_pool->sp_uuid, in->ci_uuid));
		rdb_resign(svc->cs_rsvc->s_db, svc->cs_rsvc->s_term);
	}
	if ((rc == -DER_MISC) && !dup_op && fi_fail_nl_noreply) {
		rc = -DER_TIMEDOUT;
		D_DEBUG(DB_MD, DF_CONT ": fault injected: DAOS_MD_OP_FAIL_NOREPLY_NEWLDR\n",
			DP_CONT(pool_hdl->sph_pool->sp_uuid, in->ci_uuid));
		rdb_resign(svc->cs_rsvc->s_db, svc->cs_rsvc->s_term);
	}

	D_DEBUG(DB_MD, DF_CONT": opc=%d returning, "DF_RC"\n",
		DP_CONT(pool_hdl->sph_pool->sp_uuid, in->ci_uuid), opc, DP_RC(rc));
	out->co_rc = rc;

	return rc;
}

static char *
cont_cli_opc_name(crt_opcode_t opc)
{
	switch (opc) {
	case CONT_CREATE:		return "CREATE";
	case CONT_DESTROY:		return "DESTROY";
	case CONT_OPEN:			return "OPEN";
	case CONT_CLOSE:		return "CLOSE";
	case CONT_QUERY:		return "QUERY";
	case CONT_OID_ALLOC:		return "OID_ALLOC";
	case CONT_ATTR_LIST:		return "ATTR_LIST";
	case CONT_ATTR_GET:		return "ATTR_GET";
	case CONT_ATTR_SET:		return "ATTR_SET";
	case CONT_ATTR_DEL:		return "ATTR_DEL";
	case CONT_EPOCH_AGGREGATE:	return "EPOCH_AGGREGATE";
	case CONT_SNAP_LIST:		return "SNAP_LIST";
	case CONT_SNAP_CREATE:		return "SNAP_CREATE";
	case CONT_SNAP_DESTROY:		return "SNAP_DESTROY";
	case CONT_PROP_SET:		return "PROP_SET";
	case CONT_PROP_SET_BYLABEL:
		return "PROP_SET_BYLABEL";
	case CONT_ACL_UPDATE:		return "ACL_UPDATE";
	case CONT_ACL_DELETE:		return "ACL_DELETE";
	case CONT_OPEN_BYLABEL:		return "OPEN_BYLABEL";
	case CONT_DESTROY_BYLABEL:	return "DESTROY_BYLABEL";
	case CONT_SNAP_OIT_OID_GET:	return "SNAP_OIT_OID_GET";
	case CONT_SNAP_OIT_CREATE:	return "SNAP_OIT_CREATE";
	case CONT_SNAP_OIT_DESTROY:	return "SNAP_OIT_DESTROY";
	default:			return "?";
	}
}

/* Look up the pool handle and the matching container service. */
void
ds_cont_op_handler(crt_rpc_t *rpc)
{
	struct cont_op_in  *in  = crt_req_get(rpc);
	struct cont_op_out *out = crt_reply_get(rpc);
	uuid_t              pool_uuid;
	struct ds_pool_hdl *pool_hdl;
	crt_opcode_t        opc  = opc_get(rpc->cr_opc);
	unsigned int        opv  = opc_get_rpc_ver(rpc->cr_opc);
	daos_prop_t        *prop = NULL;
	const char         *lbl;
	struct cont_svc    *svc;
	int                 rc;

	/*
	 * Some mgmt RPCs may come from either client or server (admin/dRPC) calls. RPCs from
	 * servers don't contain pool/cont handles.
	 */
	if (!daos_rpc_from_client(rpc)) {
		switch (opc) {
		case CONT_PROP_SET:
			return ds_cont_set_prop_srv_handler(rpc);
		default:
			D_ASSERTF(false, "unexpected server RPC %s (%d)", cont_cli_opc_name(opc),
				  opc);
		}
	}

	cont_op_in_get_pool_uuid(rpc, pool_uuid);
	rc = ds_pool_hdl_lookup(pool_uuid, in->ci_pool_hdl, &pool_hdl);
	if (rc != 0) {
		D_DEBUG(DB_MD,
			DF_CONT ": ds_pool_hdl_lookup: rpc=%p opc=%u(%s) pool_hdl=" DF_UUID "\n",
			DP_CONT(pool_uuid, in->ci_uuid), rpc, opc, cont_cli_opc_name(opc),
			DP_UUID(in->ci_pool_hdl));
		goto out;
	}

	D_DEBUG(DB_MD, DF_CONT ": processing rpc: %p proto=%d hdl=" DF_UUID ", opc=%u(%s)\n",
		DP_CONT(pool_hdl->sph_pool->sp_uuid, in->ci_uuid), rpc, opv, DP_UUID(in->ci_hdl),
		opc, cont_cli_opc_name(opc));

	/*
	 * TODO: How to map to the correct container service among those
	 * running of this storage node? (Currently, there is only one, with ID
	 * 0, colocated with the pool service.)
	 */
	rc = cont_svc_lookup_leader(pool_hdl->sph_pool->sp_uuid, 0 /* id */,
				    &svc, &out->co_hint);
	if (rc != 0) {
		D_DEBUG(DB_MD, DF_CONT": rpc: %p hdl=" DF_UUID " opc=%u(%s) find leader\n",
			DP_CONT(pool_hdl->sph_pool->sp_uuid, in->ci_uuid), rpc, DP_UUID(in->ci_hdl),
			opc, cont_cli_opc_name(opc));
		D_GOTO(out_pool_hdl, rc);
	}

	rc = cont_op_with_svc(pool_hdl, svc, rpc);

	ds_rsvc_set_hint(svc->cs_rsvc, &out->co_hint);
	cont_svc_put_leader(svc);
out_pool_hdl:
	if (opc == CONT_OPEN_BYLABEL) {
		cont_op_in_get_label(rpc, &lbl);
		struct cont_open_bylabel_v8_out *lout = crt_reply_get(rpc);

		D_DEBUG(DB_MD,
			DF_CONT ":%s: replying rpc: %p hdl=" DF_UUID " opc=%u(%s) " DF_RC "\n",
			DP_CONT(pool_hdl->sph_pool->sp_uuid, lout->colo_uuid), lbl, rpc,
			DP_UUID(in->ci_hdl), opc, cont_cli_opc_name(opc), DP_RC(rc));
	} else if (opc == CONT_DESTROY_BYLABEL) {
		cont_op_in_get_label(rpc, &lbl);
		D_DEBUG(DB_MD, DF_UUID ":%s: replying rpc: %p opc=%u(%s), " DF_RC "\n",
			DP_UUID(pool_hdl->sph_pool->sp_uuid), lbl, rpc, opc, cont_cli_opc_name(opc),
			DP_RC(rc));
	} else {
		D_DEBUG(DB_MD, DF_CONT": replying rpc: %p hdl=" DF_UUID " opc=%u(%s) "DF_RC"\n",
			DP_CONT(pool_hdl->sph_pool->sp_uuid, in->ci_uuid), rpc, DP_UUID(in->ci_hdl),
			opc, cont_cli_opc_name(opc), DP_RC(rc));
	}
	ds_pool_hdl_put(pool_hdl);
out:
	/* cleanup the properties for cont_query */
	if (opc == CONT_QUERY) {
		struct cont_query_v8_out *cqo = crt_reply_get(rpc);

		prop = cqo->cqo_prop;
	} else if ((opc == CONT_OPEN) || (opc == CONT_OPEN_BYLABEL)) {
		struct cont_open_v8_out *co_out = crt_reply_get(rpc);

		prop = co_out->coo_prop;
	}

	out->co_rc = rc;
	crt_reply_send(rpc);
	daos_prop_free(prop);
}

int
ds_cont_oid_fetch_add(uuid_t po_uuid, uuid_t co_uuid, uint64_t num_oids, uint64_t *oid)
{
	struct cont_svc		*svc;
	struct rdb_tx		tx;
	struct cont		*cont = NULL;
	d_iov_t			value;
	uint64_t		alloced_oid;
	int			rc;

	/*
	 * TODO: How to map to the correct container service among those
	 * running of this storage node? (Currently, there is only one, with ID
	 * 0, colocated with the pool service.)
	 */
	rc = cont_svc_lookup_leader(po_uuid, 0, &svc, NULL);
	if (rc != 0)
		return rc;

	rc = rdb_tx_begin(svc->cs_rsvc->s_db, svc->cs_rsvc->s_term, &tx);
	if (rc != 0)
		D_GOTO(out_svc, rc);

	ABT_rwlock_wrlock(svc->cs_lock);

	rc = cont_lookup(&tx, svc, co_uuid, &cont);
	if (rc != 0)
		D_GOTO(out_lock, rc);

	/* Read the max OID from the container metadata */
	d_iov_set(&value, &alloced_oid, sizeof(alloced_oid));
	rc = rdb_tx_lookup(&tx, &cont->c_prop, &ds_cont_prop_alloced_oid, &value);
	if (rc != 0) {
		DL_ERROR(rc, DF_CONT ": failed to lookup alloced_oid",
			 DP_CONT(cont->c_svc->cs_pool_uuid, cont->c_uuid));
		D_GOTO(out_cont, rc);
	}

	/** Set the oid for the caller */
	*oid = alloced_oid;
	/** Increment the alloced_oid by how many oids user requested */
	alloced_oid += num_oids;

	/* Update the max OID */
	rc = rdb_tx_update(&tx, &cont->c_prop, &ds_cont_prop_alloced_oid, &value);
	if (rc != 0) {
		DL_ERROR(rc, DF_CONT ": failed to update alloced_oid",
			 DP_CONT(cont->c_svc->cs_pool_uuid, cont->c_uuid));
		D_GOTO(out_cont, rc);
	}

	rc = rdb_tx_commit(&tx);

out_cont:
	cont_put(cont);
out_lock:
	ABT_rwlock_unlock(svc->cs_lock);
	rdb_tx_end(&tx);
out_svc:
	cont_svc_put_leader(svc);
	return rc;
}

/* Send the RPC from a DAOS server instance to the container service */
int
ds_cont_svc_set_prop(uuid_t pool_uuid, const char *cont_id, d_rank_list_t *ranks, daos_prop_t *prop)
{
	int                          rc;
	struct rsvc_client           client;
	crt_endpoint_t               ep;
	crt_opcode_t                 opc = CONT_PROP_SET;
	uuid_t                       cont_uuid;
	uuid_t                       null_uuid;
	struct dss_module_info      *info = dss_get_module_info();
	crt_rpc_t                   *rpc;
	struct cont_prop_set_v8_out *out;
	uint8_t                      cont_ver;

	rc = ds_cont_rpc_protocol(&cont_ver);
	if (rc)
		return rc;

	D_DEBUG(DB_MGMT, DF_UUID "/%s: Setting container prop\n", DP_UUID(pool_uuid), cont_id);

	/* cont_id may be a UUID or label */
	if (uuid_parse(cont_id, cont_uuid) != 0)
		opc = CONT_PROP_SET_BYLABEL;

	D_DEBUG(DB_MGMT, "using opcode %s (%d)\n", cont_cli_opc_name(opc), opc);

	uuid_clear(null_uuid);
	rc = rsvc_client_init(&client, ranks);
	if (rc != 0)
		D_GOTO(out, rc);

rechoose:
	ep.ep_grp = NULL; /* primary group */
	rc        = rsvc_client_choose(&client, &ep);
	if (rc != 0) {
		DL_ERROR(rc, DF_UUID ": cannot find pool service", DP_UUID(pool_uuid));
		D_GOTO(out_client, rc);
	}

	rc = ds_cont_req_create(info->dmi_ctx, &ep, opc, pool_uuid, null_uuid, null_uuid, null_uuid,
				NULL /* req_timep */, &rpc);
	if (rc != 0) {
		DL_ERROR(rc, DF_UUID "/%s: failed to create cont set prop rpc", DP_UUID(pool_uuid),
			 cont_id);
		D_GOTO(out_client, rc);
	}

	cont_prop_set_in_set_data(rpc, prop, pool_uuid);
	if (opc == CONT_PROP_SET_BYLABEL)
		cont_prop_set_bylabel_in_set_label(rpc, cont_id);
	else /* CONT_PROP_SET */
		cont_prop_set_in_set_cont_uuid(rpc, cont_uuid);

	rc  = dss_rpc_send(rpc);
	out = crt_reply_get(rpc);
	D_ASSERT(out != NULL);

	rc = rsvc_client_complete_rpc(&client, &ep, rc, out->cpso_op.co_rc, &out->cpso_op.co_hint);
	if (rc == RSVC_CLIENT_RECHOOSE) {
		crt_req_decref(rpc);
		dss_sleep(1000 /* ms */);
		D_GOTO(rechoose, rc);
	}

	rc = out->cpso_op.co_rc;
	if (rc != 0) {
		DL_ERROR(rc, DF_UUID ": failed to set prop for container %s", DP_UUID(pool_uuid),
			 cont_id);
	}

	crt_req_decref(rpc);
out_client:
	rsvc_client_fini(&client);
out:
	return rc;
}

void
ds_cont_set_prop_srv_handler(crt_rpc_t *rpc)
{
	int                          rc;
	crt_opcode_t                 opc = opc_get(rpc->cr_opc);
	struct cont_svc             *svc;
	struct cont_prop_set_v8_out *out = crt_reply_get(rpc);
	struct rdb_tx                tx;
	uuid_t                       pool_uuid;
	uuid_t                       cont_uuid;
	const char                  *cont_label                           = NULL;
	char                         cont_id[DAOS_PROP_MAX_LABEL_BUF_LEN] = {0};
	daos_prop_t                 *prop;
	struct cont                 *cont;
	uint8_t                      cont_ver;

	rc = ds_cont_rpc_protocol(&cont_ver);
	if (rc)
		D_GOTO(out, rc);
	/*
	 * Server RPCs don't have pool or container handles. Just need the pool
	 * and container IDs.
	 */
	cont_prop_set_in_get_data(rpc, &prop, &pool_uuid, &cont_uuid, &cont_label);
	if (opc == CONT_PROP_SET_BYLABEL)
		strncpy(cont_id, cont_label, sizeof(cont_id) - 1);
	else /* CONT_PROP_SET */
		uuid_unparse(cont_uuid, cont_id);

	D_DEBUG(DB_MD, DF_UUID "/%s: processing cont set prop (%s) rpc %p\n", DP_UUID(pool_uuid),
		cont_id, cont_cli_opc_name(opc), rpc);

	rc = cont_svc_lookup_leader(pool_uuid, 0, &svc, &out->cpso_op.co_hint);
	if (rc != 0) {
		DL_ERROR(rc, DF_UUID "/%s: failed to look up cont svc", DP_UUID(pool_uuid),
			 cont_id);
		D_GOTO(out, rc);
	}

	rc = rdb_tx_begin(svc->cs_rsvc->s_db, svc->cs_rsvc->s_term, &tx);
	if (rc != 0) {
		DL_ERROR(rc, DF_UUID "/%s: failed to start RDB transaction", DP_UUID(pool_uuid),
			 cont_id);
		D_GOTO(out_svc, rc);
	}

	ABT_rwlock_wrlock(svc->cs_lock);

	/* cont_id may be a UUID or label */
	if (opc == CONT_PROP_SET)
		rc = cont_lookup(&tx, svc, cont_uuid, &cont);
	else /* CONT_PROP_SET_BYLABEL */
		rc = cont_lookup_bylabel(&tx, svc, cont_label, &cont);
	if (rc != 0) {
		DL_INFO(rc, DF_UUID ": failed to look up container '%s'", DP_UUID(pool_uuid),
			cont_id);
		D_GOTO(out_lock, rc);
	}

	rc = set_prop(&tx, svc->cs_pool, cont, ds_sec_get_admin_cont_capabilities(), prop);
	if (rc != 0) {
		DL_ERROR(rc, DF_CONT ": failed to set properties",
			 DP_CONT(svc->cs_pool_uuid, cont->c_uuid));
		D_GOTO(out_cont, rc);
	}

	rc = rdb_tx_commit(&tx);
	if (rc != 0)
		DL_ERROR(rc, DF_CONT ": unable to commit RDB transaction",
			 DP_CONT(svc->cs_pool_uuid, cont->c_uuid));

out_cont:
	cont_put(cont);
out_lock:
	ABT_rwlock_unlock(svc->cs_lock);
	rdb_tx_end(&tx);
out_svc:
	ds_rsvc_set_hint(svc->cs_rsvc, &out->cpso_op.co_hint);
	cont_svc_put_leader(svc);
out:
	D_DEBUG(DB_MD, DF_UUID "/%s: replying rpc: %p rc=%d\n", DP_UUID(pool_uuid), cont_id, rpc,
		rc);

	out->cpso_op.co_rc = rc;
	crt_reply_send(rpc);
}

int
ds_cont_get_prop(uuid_t pool_uuid, uuid_t cont_uuid, daos_prop_t **prop_out)
{
	daos_prop_t	*prop = NULL;
	struct cont_svc	*svc;
	struct rdb_tx	 tx;
	struct cont	*cont = NULL;
	int		 rc;

	D_ASSERT(dss_get_module_info()->dmi_xs_id == 0);
	rc = cont_svc_lookup_leader(pool_uuid, 0, &svc, NULL);
	if (rc != 0) {
		DL_CDEBUG(rc == -DER_NOTLEADER, DLOG_INFO, DLOG_ERR, rc,
			  "pool " DF_UUID " cont_svc_lookup_leader failed", DP_UUID(pool_uuid));
		return rc;
	}

	rc = rdb_tx_begin(svc->cs_rsvc->s_db, svc->cs_rsvc->s_term, &tx);
	if (rc != 0)
		D_GOTO(out_put, rc);

	ABT_rwlock_rdlock(svc->cs_lock);
	rc = cont_lookup(&tx, svc, cont_uuid, &cont);
	if (rc != 0) {
		DL_CDEBUG(rc == -DER_NONEXIST || rc == -DER_CONT_DESTROYING, DLOG_INFO, DLOG_ERR,
			  rc, DF_CONT " cont_lookup failed", DP_CONT(pool_uuid, cont_uuid));
		D_GOTO(out_lock, rc);
	}

	rc = cont_prop_read(&tx, cont, DAOS_CO_QUERY_PROP_ALL, &prop, true);
	cont_put(cont);

	if (rc != 0)
		D_GOTO(out_lock, rc);

	D_ASSERT(prop != NULL);
	D_ASSERT(prop->dpp_nr <= CONT_PROP_NUM);

	*prop_out = prop;

out_lock:
	ABT_rwlock_unlock(svc->cs_lock);
	rdb_tx_end(&tx);
out_put:
	cont_svc_put_leader(svc);
	return rc;
}

int
ds_cont_hdl_rdb_lookup(uuid_t pool_uuid, uuid_t cont_hdl_uuid, struct container_hdl *chdl)
{
	d_iov_t		key;
	d_iov_t		value;
	struct rdb_tx	tx;
	struct cont_svc *svc;
	int		rc;

	rc = cont_svc_lookup_leader(pool_uuid, 0 /* id */, &svc, NULL);
	if (rc != 0) {
		D_ERROR(DF_UUID ": find leader: %d\n", DP_UUID(pool_uuid), rc);
		return rc;
	}

	/* Lookup server handle in container open handle DB indicates a BUG */
	D_ASSERTF(uuid_compare(cont_hdl_uuid, svc->cs_pool->sp_srv_cont_hdl) != 0,
		  "srv hdl:" DF_UUID ", hdl:" DF_UUID "\n", DP_UUID(svc->cs_pool->sp_srv_cont_hdl),
		  DP_UUID(cont_hdl_uuid));

	rc = rdb_tx_begin(svc->cs_rsvc->s_db, svc->cs_rsvc->s_term, &tx);
	if (rc != 0)
		D_GOTO(put, rc);

	ABT_rwlock_rdlock(svc->cs_lock);
	/* See if this container handle already exists. */
	d_iov_set(&key, cont_hdl_uuid, sizeof(uuid_t));
	d_iov_set(&value, chdl, sizeof(*chdl));
	rc = rdb_tx_lookup(&tx, &svc->cs_hdls, &key, &value);
	ABT_rwlock_unlock(svc->cs_lock);
	rdb_tx_end(&tx);

put:
	D_DEBUG(DB_MD, DF_CONT "lookup rc %d.\n", DP_CONT(pool_uuid, cont_hdl_uuid), rc);
	cont_svc_put_leader(svc);
	return rc;
}

/*
 * Check whether the specified container exists in the container service or not.
 * If yes, return the container label via the @prop. If the container is being
 * destroyed, return -DER_CONT_DESTROYING.
 */
int
ds_cont_existence_check(struct cont_svc *svc, uuid_t uuid, daos_prop_t **prop)
{
	struct cont	*cont = NULL;
	daos_prop_t	*tmp = NULL;
	struct rdb_tx	 tx;
	int		 rc;

	rc = rdb_tx_begin(svc->cs_rsvc->s_db, svc->cs_rsvc->s_term, &tx);
	if (rc != 0)
		goto out;

	ABT_rwlock_rdlock(svc->cs_lock);
	rc = cont_lookup(&tx, svc, uuid, &cont);
	if (rc != 0)
		goto out_tx;

	rc = cont_prop_read(&tx, cont, DAOS_CO_QUERY_PROP_LABEL, &tmp, true);
	if (rc != 0)
		D_GOTO(out_cont, rc = (rc == -DER_NONEXIST ? 0 : rc));

	if (tmp->dpp_entries[0].dpe_str == NULL ||
	    strncmp(DAOS_PROP_NO_CO_LABEL, tmp->dpp_entries[0].dpe_str,
		    DAOS_PROP_LABEL_MAX_LEN) == 0)
		daos_prop_free(tmp);
	else
		*prop = tmp;

out_cont:
	cont_put(cont);
out_tx:
	ABT_rwlock_unlock(svc->cs_lock);
	rdb_tx_end(&tx);
out:
	return rc;
}

/*
 * Destroy the orphan container that is not registered
 * to the container service (then without open handle).
 */
int
ds_cont_destroy_orphan(struct cont_svc *svc, uuid_t uuid)
{
	struct rdb_tx	tx;
	d_iov_t		key;
	d_iov_t		tmp;
	int		rc;

	rc = rdb_tx_begin(svc->cs_rsvc->s_db, svc->cs_rsvc->s_term, &tx);
	if (rc != 0)
		goto out;

	ABT_rwlock_rdlock(svc->cs_lock);
	d_iov_set(&key, uuid, sizeof(uuid_t));
	d_iov_set(&tmp, NULL, 0);
	rc = rdb_tx_lookup(&tx, &svc->cs_conts, &key, &tmp);
	ABT_rwlock_unlock(svc->cs_lock);
	rdb_tx_end(&tx);
	if (rc == 0)
		/* Forbid to destroy non-orphan container. */
		D_GOTO(out, rc = -DER_BUSY);

	rc = cont_destroy_bcast(svc, uuid);
	if (rc == 0)
		cont_track_eph_leader_delete(svc, uuid);

out:
	D_CDEBUG(rc != 0, DLOG_ERR, DLOG_INFO,
		 DF_CONT" destroy orphan container: "DF_RC"\n",
		 DP_CONT(svc->cs_pool->sp_uuid, uuid), DP_RC(rc));

	return rc;
}

int
ds_cont_iterate_labels(struct cont_svc *svc, rdb_iterate_cb_t cb, void *arg)
{
	struct rdb_tx	tx;
	int		rc;

	rc = rdb_tx_begin(svc->cs_rsvc->s_db, svc->cs_rsvc->s_term, &tx);
	if (rc == 0) {
		ABT_rwlock_rdlock(svc->cs_lock);
		rc = rdb_tx_iterate(&tx, &svc->cs_uuids, false /* !backward */, cb, arg);
		ABT_rwlock_unlock(svc->cs_lock);
		rdb_tx_end(&tx);
	}

	return rc;
}

int
ds_cont_set_label(struct cont_svc *svc, uuid_t uuid, daos_prop_t *prop_in,
		  daos_prop_t *prop_old, bool for_svc)
{
	struct ds_pool		*pool = svc->cs_pool;
	daos_prop_t		*prop_cur = NULL;
	daos_prop_t		*prop_iv = NULL;
	struct cont		*cont = NULL;
	struct daos_prop_entry	*entry;
	struct rdb_tx		 tx;
	int			 rc = 0;

	D_ASSERT(prop_in != NULL);

	if (!daos_prop_valid(prop_in, false, true))
		D_GOTO(out, rc = -DER_INVAL);

	rc = rdb_tx_begin(svc->cs_rsvc->s_db, svc->cs_rsvc->s_term, &tx);
	if (rc != 0)
		goto out;

	ABT_rwlock_wrlock(svc->cs_lock);
	rc = cont_lookup(&tx, svc, uuid, &cont);
	if (rc != 0)
		goto out_tx;

	if (!for_svc) {
		/* Read all props for prop IV update */
		rc = cont_prop_read(&tx, cont, DAOS_CO_QUERY_PROP_ALL, &prop_cur, true);
		if (rc != 0)
			D_GOTO(out_cont, rc);

		D_ASSERT(prop_cur != NULL);

		entry = daos_prop_entry_get(prop_cur, DAOS_PROP_CO_LABEL);
		D_ASSERT(entry != NULL);

		/* If specified label matches existing label, do nothing. */
		if (strncmp(entry->dpe_str, prop_in->dpp_entries[0].dpe_str,
			    DAOS_PROP_LABEL_MAX_LEN) == 0)
			D_GOTO(out_cont, rc = 1);

		prop_iv = daos_prop_merge(prop_cur, prop_in);
		if (prop_iv == NULL)
			D_GOTO(out_cont, rc = -DER_NOMEM);

		rc = cont_prop_write(&tx, &cont->c_prop, prop_in, false);
		if (rc != 0)
			D_GOTO(out_cont, rc);

		/* Update prop IV with merged prop */
		rc = cont_iv_prop_update(pool->sp_iv_ns, uuid, prop_iv, true);
	} else {
		rc = check_set_prop_label(&tx, cont, prop_in, prop_old);
	}

	if (rc == 0)
		rc = rdb_tx_commit(&tx);

out_cont:
	cont_put(cont);
out_tx:
	ABT_rwlock_unlock(svc->cs_lock);
	rdb_tx_end(&tx);
out:
	daos_prop_free(prop_iv);
	daos_prop_free(prop_cur);

	D_CDEBUG(rc < 0, DLOG_INFO, DLOG_ERR,
		 "set label %s for container "DF_UUIDF", svc %s: rc = %d\n",
		 prop_in->dpp_entries[0].dpe_str, DP_UUID(uuid), for_svc ? "yes" : "no", rc);

	return rc > 0 ? 0 : rc;
}
