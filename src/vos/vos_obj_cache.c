/**
 * (C) Copyright 2016-2024 Intel Corporation.
 * (C) Copyright 2025-2026 Hewlett Packard Enterprise Development LP
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
/**
 * Object cache for VOS OI table.
 * Object index is in Persistent memory. This cache in DRAM
 * maintains an LRU which is accessible in the I/O path. The object
 * index API defined for PMEM are used here by the cache..
 *
 * LRU cache implementation:
 * Simple LRU based object cache for Object index table
 * Uses a hashtable and a doubly linked list to set and get
 * entries. The size of both hashtable and linked list are
 * fixed length.
 *
 * Author: Vishwanath Venkatesan <vishwanath.venkatesan@intel.com>
 */
#define D_LOGFAC	DD_FAC(vos)

#include <stdint.h>
#include <stdbool.h>
#include <inttypes.h>
#include "vos_obj.h"
#include "vos_internal.h"
#include <daos_errno.h>

/**
 * Local type for VOS LRU key
 * VOS LRU key must consist of
 * Object ID and container UUID
 */
struct obj_lru_key {
	/* container the object belongs to */
	struct vos_container	*olk_cont;
	/* Object ID */
	daos_unit_oid_t		 olk_oid;
};

static inline void
init_object(struct vos_object *obj, daos_unit_oid_t oid, struct vos_container *cont)
{
	/**
	 * Saving a copy of oid to avoid looking up in vos_obj_df, which
	 * is a direct pointer to pmem data structure
	 */
	obj->obj_id	= oid;
	obj->obj_cont	= cont;
	vos_cont_addref(cont);
	vos_ilog_fetch_init(&obj->obj_ilog_info);
}

static int
obj_lop_alloc(void *key, unsigned int ksize, void *args,
	      struct daos_llink **llink_p)
{
	struct vos_object	*obj;
	struct obj_lru_key	*lkey;
	struct vos_container	*cont;
	struct vos_tls		*tls;
	int			 rc;

	cont = (struct vos_container *)args;
	D_ASSERT(cont != NULL);

	tls = vos_tls_get(cont->vc_pool->vp_sysdb);
	lkey = (struct obj_lru_key *)key;
	D_ASSERT(lkey != NULL);

	D_DEBUG(DB_TRACE, "cont="DF_UUID", obj="DF_UOID"\n",
		DP_UUID(cont->vc_id), DP_UOID(lkey->olk_oid));

	D_ALLOC_PTR(obj);
	if (!obj)
		return -DER_NOMEM;

	rc = ABT_mutex_create(&obj->obj_mutex);
	if (rc != ABT_SUCCESS) {
		rc = dss_abterr2der(rc);
		goto failed;
	}

	rc = ABT_cond_create(&obj->obj_wait_alloting);
	if (rc != ABT_SUCCESS) {
		rc = dss_abterr2der(rc);
		goto free_mutex;
	}

	rc = ABT_cond_create(&obj->obj_wait_loading);
	if (rc != ABT_SUCCESS) {
		rc = dss_abterr2der(rc);
		goto free_alloting;
	}

	init_object(obj, lkey->olk_oid, cont);
	d_tm_inc_gauge(tls->vtl_obj_cnt, 1);
	*llink_p = &obj->obj_llink;
	return 0;

free_alloting:
	ABT_cond_free(&obj->obj_wait_alloting);
free_mutex:
	ABT_mutex_free(&obj->obj_mutex);
failed:
	D_FREE(obj);
	return rc;
}

static bool
obj_lop_cmp_key(const void *key, unsigned int ksize, struct daos_llink *llink)
{
	struct vos_object	*obj;
	struct obj_lru_key	*lkey = (struct obj_lru_key *)key;

	D_ASSERT(ksize == sizeof(struct obj_lru_key));

	obj = container_of(llink, struct vos_object, obj_llink);
	return lkey->olk_cont == obj->obj_cont &&
	       !memcmp(&lkey->olk_oid, &obj->obj_id, sizeof(obj->obj_id));
}

static uint32_t
obj_lop_rec_hash(struct daos_llink *llink)
{
	struct obj_lru_key	 lkey;
	struct vos_object	*obj;

	obj = container_of(llink, struct vos_object, obj_llink);

	/* Create the key for obj cache */
	lkey.olk_cont = obj->obj_cont;
	lkey.olk_oid  = obj->obj_id;

	return d_hash_string_u32((const char *)&lkey, sizeof(lkey));
}

static inline void
obj_bkt_nodes_free(struct vos_object *obj)
{
	struct vos_obj_bkt_node *node = obj->obj_bkt_nodes, *next;

	while (node != NULL) {
		next = node->bn_next;
		D_FREE(node);
		node = next;
	}
	obj->obj_bkt_nodes = NULL;
}

static inline void
clean_object(struct vos_object *obj)
{
	vos_ilog_fetch_finish(&obj->obj_ilog_info);
	if (obj->obj_cont != NULL)
		vos_cont_decref(obj->obj_cont);

	obj_bkt_nodes_free(obj);
	obj_tree_fini(obj);
}

static void
obj_lop_free(struct daos_llink *llink)
{
	struct vos_object	*obj;
	struct vos_tls		*tls;

	D_DEBUG(DB_TRACE, "lru free callback for vos_obj_cache\n");

	obj = container_of(llink, struct vos_object, obj_llink);
	tls = vos_tls_get(obj->obj_cont->vc_pool->vp_sysdb);
	d_tm_dec_gauge(tls->vtl_obj_cnt, 1);
	clean_object(obj);
	ABT_cond_free(&obj->obj_wait_loading);
	ABT_cond_free(&obj->obj_wait_alloting);
	ABT_mutex_free(&obj->obj_mutex);
	D_FREE(obj);
}

static void
obj_lop_print_key(void *key, unsigned int ksize)
{
	struct obj_lru_key	*lkey = (struct obj_lru_key *)key;
	struct vos_container	*cont = lkey->olk_cont;

	D_DEBUG(DB_TRACE, "pool="DF_UUID" cont="DF_UUID", obj="DF_UOID"\n",
		DP_UUID(cont->vc_pool->vp_id),
		DP_UUID(cont->vc_id), DP_UOID(lkey->olk_oid));
}

static struct daos_llink_ops obj_lru_ops = {
	.lop_free_ref	= obj_lop_free,
	.lop_alloc_ref	= obj_lop_alloc,
	.lop_cmp_keys	= obj_lop_cmp_key,
	.lop_rec_hash	= obj_lop_rec_hash,
	.lop_print_key	= obj_lop_print_key,
};

int
vos_obj_cache_create(int32_t cache_size, struct daos_lru_cache **occ)
{
	int	rc;

	D_DEBUG(DB_TRACE, "Creating an object cache %d\n", (1 << cache_size));
	rc = daos_lru_cache_create(cache_size, D_HASH_FT_NOLOCK,
				   &obj_lru_ops, occ);
	if (rc)
		D_ERROR("Error in creating lru cache: "DF_RC"\n", DP_RC(rc));
	return rc;
}

void
vos_obj_cache_destroy(struct daos_lru_cache *occ)
{
	D_ASSERT(occ != NULL);
	daos_lru_cache_destroy(occ);
}

static bool
obj_cache_evict_cond(struct daos_llink *llink, void *args)
{
	struct vos_container	*cont = (struct vos_container *)args;
	struct vos_object	*obj;

	if (cont == NULL)
		return true;

	obj = container_of(llink, struct vos_object, obj_llink);
	return obj->obj_cont == cont;
}

void
vos_obj_cache_evict(struct vos_container *cont)
{
	struct daos_lru_cache	*occ;

	occ = vos_obj_cache_get(cont->vc_pool->vp_sysdb);
	D_ASSERT(occ != NULL);

	daos_lru_cache_evict(occ, obj_cache_evict_cond, cont);
}

static __thread struct vos_object	 obj_local = {0};

static inline void
obj_put(struct daos_lru_cache *occ, struct vos_object *obj, bool evict)
{
	if (evict)
		daos_lru_ref_evict(occ, &obj->obj_llink);
	daos_lru_ref_release(occ, &obj->obj_llink);
}

static int
obj_get(struct daos_lru_cache *occ, struct vos_container *cont, daos_unit_oid_t oid,
	bool create, struct vos_object **obj_p)
{
	struct vos_object	*obj;
	struct daos_llink	*lret;
	struct obj_lru_key	 lkey;
	int			 rc;
	void			*create_flag;

	if (cont->vc_pool->vp_dying)
		D_GOTO(out, rc = -DER_SHUTDOWN);

	create_flag = create ? cont : NULL;
	lkey.olk_cont = cont;
	lkey.olk_oid = oid;

	rc = daos_lru_ref_hold(occ, &lkey, sizeof(lkey), create_flag, &lret);
	if (rc == 0) {
		obj = container_of(lret, struct vos_object, obj_llink);
		*obj_p = obj;
		return 0;
	}
out:
	if (rc == -DER_NONEXIST) {
		D_ASSERT(create_flag == NULL);
		D_DEBUG(DB_TRACE, DF_CONT": Object "DF_UOID" doesn't exist.\n",
			DP_CONT(cont->vc_pool->vp_id, cont->vc_id), DP_UOID(oid));
	} else if (rc) {
		DL_ERROR(rc, DF_CONT": Failed to find object "DF_UOID".",
			 DP_CONT(cont->vc_pool->vp_id, cont->vc_id), DP_UOID(oid));
	}

	return rc;
}

static inline void
vos_obj_unpin(struct vos_object *obj)
{
	struct vos_pool		*pool = vos_obj2pool(obj);
	struct umem_store	*store = vos_pool2store(pool);

	if (obj->obj_pin_hdl != NULL && daos_lru_is_last_user(&obj->obj_llink)) {
		umem_cache_unpin(store, obj->obj_pin_hdl);
		obj->obj_pin_hdl = NULL;
	}
}

/* The primary bucket must be shared bucket */
static inline void
set_primary_bkt(struct vos_object *obj, uint32_t bkt_id)
{
	D_ASSERT(obj->obj_bkt_cnt == 0);
	obj->obj_bkt_cnt = 1;
	/*
	 * To keep compatibility issue simpler, always use primary bucket as shared
	 * bucket without setting shared flag.
	 */
	obj->obj_bkt_id0 = bkt_id;
}

/* Load the durable bucket chain of an existing object into the in-memory chain */
static int
obj_load_bkts(struct vos_pool *pool, struct vos_object *obj, struct vos_obj_p2_df *p2)
{
	umem_off_t                  next = p2->p2_bkt_extra;
	struct vos_obj_bkt_node_df *node_df;
	struct vos_obj_bkt_node    *node, *last = NULL;
	int                         i;

	obj->obj_bkt_id0 = p2->p2_bkt_id0;
	/*
	 * Legacy pool only persists the primary bucket, p2_bkt_cnt & p2_bkt_extra are
	 * overlapped with the reserved fields of old layout, don't trust them.
	 */
	if (!(pool->vp_feats & VOS_POOL_FEAT_MULTI_EBKT)) {
		obj->obj_bkt_cnt = (p2->p2_bkt_id0 != UMEM_DEFAULT_MBKT_ID) ? 1 : 0;
		return 0;
	}

	obj->obj_bkt_cnt = p2->p2_bkt_cnt;
	/* Object created before the pool being upgraded, p2_bkt_cnt was never persisted */
	if (obj->obj_bkt_cnt == 0 && p2->p2_bkt_id0 != UMEM_DEFAULT_MBKT_ID) {
		D_ASSERT(UMOFF_IS_NULL(next));
		obj->obj_bkt_cnt = 1;
	}

	while (!UMOFF_IS_NULL(next)) {
		node_df = umem_off2ptr(vos_pool2umm(pool), next);

		D_ALLOC_PTR(node);
		if (node == NULL) {
			obj_bkt_nodes_free(obj);
			return -DER_NOMEM;
		}

		node->bn_bkt_cnt = node_df->bn_bkt_cnt;
		for (i = 0; i < node_df->bn_bkt_cnt; i++)
			node->bn_bkt_ids[i] = node_df->bn_bkt_ids[i];

		if (last == NULL)
			obj->obj_bkt_nodes = node;
		else
			last->bn_next = node;

		last = node;
		next = node_df->bn_next;
	}
	return 0;
}

static int
obj_allot_bkt(struct vos_pool *pool, struct vos_object *obj)
{
	struct dtx_handle	*cur_dth;
	int                      rc = 0;

	D_ASSERT(umem_tx_none(vos_pool2umm(pool)));

	if (obj->obj_bkt_alloting) {
		cur_dth = clear_cur_dth(pool);

		ABT_mutex_lock(obj->obj_mutex);
		ABT_cond_wait(obj->obj_wait_alloting, obj->obj_mutex);
		ABT_mutex_unlock(obj->obj_mutex);

		restore_cur_dth(pool, cur_dth);

		return obj->obj_bkt_alloted ? 0 : -DER_NOMEM;
	}
	obj->obj_bkt_alloting = 1;

	if (!obj->obj_df) {
		cur_dth = clear_cur_dth(pool);
		obj->obj_bkt_id0 = umem_allot_mb_evictable(vos_pool2umm(pool), 0);
		if (obj->obj_bkt_id0 != UMEM_DEFAULT_MBKT_ID)
			set_primary_bkt(obj, obj->obj_bkt_id0);
		restore_cur_dth(pool, cur_dth);
	} else {
		struct vos_obj_p2_df *p2 = (struct vos_obj_p2_df *)obj->obj_df;
		rc                       = obj_load_bkts(pool, obj, p2);
	}

	if (rc == 0)
		obj->obj_bkt_alloted = 1;
	obj->obj_bkt_alloting = 0;

	ABT_mutex_lock(obj->obj_mutex);
	ABT_cond_broadcast(obj->obj_wait_alloting);
	ABT_mutex_unlock(obj->obj_mutex);

	return rc;
}

/* Get all object shared buckets from in-memory vos_object */
static int
obj_shared_bkts(struct vos_pool *pool, struct vos_object *obj, struct vos_bkt_array *bkts)
{
	struct vos_obj_bkt_node *node, *next = NULL;
	int                      i, rc;

	if (obj->obj_bkt_id0 != UMEM_DEFAULT_MBKT_ID) {
		rc = vos_bkt_array_add(bkts, obj->obj_bkt_id0);
		if (rc != 0)
			return rc;
	}

	next = obj->obj_bkt_nodes;
	while (next != NULL) {
		node = next;
		for (i = 0; i < node->bn_bkt_cnt; i++) {
			D_ASSERT(node->bn_bkt_ids[i] != UMEM_DEFAULT_MBKT_ID);
			if (!vos_bkt_id_is_shared(node->bn_bkt_ids[i]))
				continue;
			rc = vos_bkt_array_add(bkts, vos_bkt_id_raw(node->bn_bkt_ids[i]));
			if (rc != 0)
				return rc;
		}
		next = node->bn_next;
	}
	return 0;
}

static int
obj_pin_bkt(struct vos_pool *pool, struct vos_object *obj)
{
	struct umem_store	*store = vos_pool2store(pool);
	struct vos_cache_metrics *vcm   = store2cache_metrics(store);
	struct dtx_handle	*cur_dth;
	struct vos_bkt_array     bkts;
	int			 rc;

	vos_bkt_array_init(&bkts);
	rc = obj_shared_bkts(pool, obj, &bkts);
	if (rc)
		goto out;

	if (bkts.vba_cnt == 0) {
		D_ASSERT(obj->obj_pin_hdl == NULL);
		D_ASSERT(!obj->obj_bkt_loading);
		goto out;
	}

	if (obj->obj_bkt_loading) {
		cur_dth = clear_cur_dth(pool);

		ABT_mutex_lock(obj->obj_mutex);
		ABT_cond_wait(obj->obj_wait_loading, obj->obj_mutex);
		ABT_mutex_unlock(obj->obj_mutex);

		restore_cur_dth(pool, cur_dth);
		/* The loader failed on vos_cache_pin() */
		if (obj->obj_pin_hdl == NULL) {
			D_ERROR("Object:"DF_UOID" isn't pinned.\n", DP_UOID(obj->obj_id));
			rc = -DER_BUSY;
			goto out;
		}
	}

	if (obj->obj_pin_hdl != NULL) {
		if (vcm)
			d_tm_inc_counter(vcm->vcm_obj_hit, 1);
		goto out;
	}

	if (vcm)
		d_tm_inc_counter(vcm->vcm_obj_miss, 1);

	obj->obj_bkt_loading = 1;
	rc                   = vos_bkt_array_pin(pool, &bkts, &obj->obj_pin_hdl, true);
	if (rc)
		DL_ERROR(rc, "Failed to pin object:"DF_UOID".", DP_UOID(obj->obj_id));

	obj->obj_bkt_loading = 0;

	ABT_mutex_lock(obj->obj_mutex);
	ABT_cond_broadcast(obj->obj_wait_loading);
	ABT_mutex_unlock(obj->obj_mutex);
out:
	vos_bkt_array_fini(&bkts);
	return rc;
}

static inline int
vos_obj_pin(struct vos_object *obj)
{
	struct vos_pool		*pool = vos_obj2pool(obj);
	int                      rc;

	if (!vos_pool_is_evictable(pool))
		return 0;

	if (!obj->obj_bkt_alloted) {
		rc = obj_allot_bkt(pool, obj);
		if (rc)
			return rc;
	}

	return obj_pin_bkt(pool, obj);
}

static inline void
obj_release(struct daos_lru_cache *occ, struct vos_object *obj, bool evict)
{

	D_ASSERT(obj != NULL);
	vos_obj_unpin(obj);

	if (obj == &obj_local) {
		clean_object(obj);
		memset(obj, 0, sizeof(*obj));
		return;
	}

	obj_put(occ, obj, evict);
}

void
vos_obj_release(struct vos_object *obj, uint64_t flags, bool evict)
{
	struct daos_lru_cache	*occ;

	D_ASSERT(obj != &obj_local);

	occ = vos_obj_cache_get(obj->obj_cont->vc_pool->vp_sysdb);
	D_ASSERT(occ != NULL);

	if (flags & VOS_OBJ_AGGREGATE)
		obj->obj_aggregate = 0;
	else if (flags & VOS_OBJ_DISCARD)
		obj->obj_discard = 0;

	obj_release(occ, obj, evict);
}

/** Move local object to the lru cache */
static inline int
cache_object(struct daos_lru_cache *occ, struct vos_object **objp)
{
	struct vos_object	*obj_new;
	int			 rc;

	D_ASSERT(obj_local.obj_cont != NULL);
	rc = obj_get(occ, obj_local.obj_cont, obj_local.obj_id, true, &obj_new);
	if (rc != 0)
		return rc; /* Can't cache new object */

	/* This object should not be cached */
	D_ASSERT(obj_new != NULL);
	D_ASSERT(obj_new->obj_df == NULL);
	D_ASSERT(!obj_local.obj_bkt_alloting);
	D_ASSERT(!obj_local.obj_bkt_loading);

	vos_ilog_fetch_move(&obj_new->obj_ilog_info, &obj_local.obj_ilog_info);
	obj_new->obj_toh = obj_local.obj_toh;
	obj_new->obj_ih = obj_local.obj_ih;
	obj_new->obj_sync_epoch = obj_local.obj_sync_epoch;
	obj_new->obj_df = obj_local.obj_df;
	obj_new->obj_zombie = obj_local.obj_zombie;
	obj_new->obj_bkt_alloted = obj_local.obj_bkt_alloted;
	obj_new->obj_bkt_id0     = obj_local.obj_bkt_id0;
	obj_new->obj_bkt_cnt     = obj_local.obj_bkt_cnt;
	obj_new->obj_bkt_nodes   = obj_local.obj_bkt_nodes;
	obj_local.obj_bkt_nodes  = NULL;
	obj_new->obj_pin_hdl = obj_local.obj_pin_hdl;
	obj_local.obj_toh = DAOS_HDL_INVAL;
	obj_local.obj_ih = DAOS_HDL_INVAL;

	clean_object(&obj_local);
	memset(&obj_local, 0, sizeof(obj_local));

	*objp = obj_new;

	return 0;
}

static bool
check_discard(struct vos_object *obj, uint64_t flags)
{
	bool discard = flags & VOS_OBJ_DISCARD;
	bool agg     = flags & VOS_OBJ_AGGREGATE;
	bool create  = flags & VOS_OBJ_CREATE;

	/* VOS aggregation is mutually exclusive with VOS discard.
	 * Object discard is mutually exclusive with VOS discard.
	 * EC aggregation is not mutually exclusive with anything.
	 * For simplicity, we do make all of them mutually exclusive on the same
	 * object.
	 */

	if (obj->obj_discard) {
		/** Mutually exclusive with create, discard and aggregation */
		if (create || discard || agg) {
			D_DEBUG(DB_EPC, "Conflict detected, discard already running on object\n");
			return true;
		}
	} else if (obj->obj_aggregate) {
		/** Mutually exclusive with discard */
		if (discard || agg) {
			D_DEBUG(DB_EPC,
				"Conflict detected, aggregation already running on object\n");
			return true;
		}
	}

	return false;
}

int
vos_obj_check_discard(struct vos_container *cont, daos_unit_oid_t oid, uint64_t flags)
{
	struct vos_object	*obj;
	struct daos_lru_cache	*occ;
	int			 rc;

	D_ASSERT(cont != NULL);
	D_ASSERT(cont->vc_pool);

	occ = vos_obj_cache_get(cont->vc_pool->vp_sysdb);
	D_ASSERT(occ != NULL);

	rc = obj_get(occ, cont, oid, false, &obj);
	if (rc == -DER_NONEXIST)
		return 0;
	if (rc)
		return rc;

	if (check_discard(obj, flags))
		/* Update request will retry with this error */
		rc = (flags & VOS_OBJ_CREATE) ? -DER_UPDATE_AGAIN : -DER_BUSY;

	obj_put(occ, obj, false);
	return rc;
}

static inline void
set_bkt_node_df(struct vos_obj_bkt_node_df *node_df, struct vos_obj_bkt_node *node)
{
	int i;

	D_ASSERT(node->bn_bkt_cnt > 0 && node->bn_bkt_cnt <= VOS_OBJ_BKT_NODE_CAP);
	node_df->bn_bkt_cnt = node->bn_bkt_cnt;
	for (i = 0; i < node->bn_bkt_cnt; i++)
		node_df->bn_bkt_ids[i] = node->bn_bkt_ids[i];
}

static inline bool
bkt_node_df_equal(struct vos_obj_bkt_node_df *node_df, struct vos_obj_bkt_node *node)
{
	return node_df->bn_bkt_cnt == node->bn_bkt_cnt &&
	       memcmp(node_df->bn_bkt_ids, node->bn_bkt_ids,
		      sizeof(node->bn_bkt_ids[0]) * node->bn_bkt_cnt) == 0;
}

/*
 * Sync the durable bucket chain with the in-memory one. The in-memory chain only grows,
 * so it's always a superset of the durable chain. The durable chain is compared with the
 * in-memory one instead of relying on in-memory dirty flags, so that a durable change
 * rolled back by tx abort will be re-applied by the next call.
 */
static int
obj_persist_bkts(struct vos_object *obj)
{
	struct umem_instance       *umm = vos_obj2umm(obj);
	struct vos_obj_p2_df       *p2  = (struct vos_obj_p2_df *)obj->obj_df;
	struct vos_obj_bkt_node_df *node_df;
	struct vos_obj_bkt_node    *node;
	umem_off_t                 *next_df;
	umem_off_t                  off;
	int                         rc;

	if (p2->p2_bkt_id0 == UMEM_DEFAULT_MBKT_ID) {
		rc = umem_tx_add_ptr(umm, &p2->p2_bkt_id0, sizeof(p2->p2_bkt_id0));
		if (rc)
			return rc;
		p2->p2_bkt_id0 = obj->obj_bkt_id0;

	} else {
		D_ASSERT(p2->p2_bkt_id0 == obj->obj_bkt_id0);
	}

	/* Legacy pool only persists the primary bucket */
	if (!(vos_obj2pool(obj)->vp_feats & VOS_POOL_FEAT_MULTI_EBKT)) {
		D_ASSERT(obj->obj_bkt_cnt == 1 && obj->obj_bkt_nodes == NULL);
		return 0;
	}

	D_ASSERT(obj->obj_bkt_cnt >= p2->p2_bkt_cnt);
	if (obj->obj_bkt_cnt != p2->p2_bkt_cnt) {
		rc = umem_tx_add_ptr(umm, &p2->p2_bkt_cnt, sizeof(p2->p2_bkt_cnt));
		if (rc)
			return rc;
		p2->p2_bkt_cnt = obj->obj_bkt_cnt;
	}

	next_df = &p2->p2_bkt_extra;
	for (node = obj->obj_bkt_nodes; node != NULL; node = node->bn_next) {
		if (UMOFF_IS_NULL(*next_df)) {
			/* The new node is covered by the tx, no need to tx_add before writing */
			off = umem_zalloc(umm, sizeof(*node_df));
			if (UMOFF_IS_NULL(off))
				return -DER_NOSPACE;

			rc = umem_tx_add_ptr(umm, next_df, sizeof(*next_df));
			if (rc)
				return rc;
			*next_df = off;

			node_df = umem_off2ptr(umm, off);
			set_bkt_node_df(node_df, node);
		} else {
			node_df = umem_off2ptr(umm, *next_df);
			if (!bkt_node_df_equal(node_df, node)) {
				D_ASSERT(node_df->bn_bkt_cnt <= node->bn_bkt_cnt);
				rc = umem_tx_add_ptr(umm, node_df, sizeof(*node_df));
				if (rc)
					return rc;
				set_bkt_node_df(node_df, node);
			}
		}
		next_df = &node_df->bn_next;
	}

	return 0;
}

int
vos_obj_incarnate(struct vos_object *obj, daos_epoch_range_t *epr, daos_epoch_t bound,
		  uint64_t flags, uint32_t intent, struct vos_ts_set *ts_set)
{
	struct vos_container	*cont = obj->obj_cont;
	uint32_t		 cond_mask = 0;
	int			 rc;

	D_ASSERT((flags & (VOS_OBJ_AGGREGATE | VOS_OBJ_DISCARD)) == 0);
	D_ASSERT(intent == DAOS_INTENT_PUNCH || intent == DAOS_INTENT_UPDATE ||
		 intent == DAOS_INTENT_MARK);

	if (check_discard(obj, flags))
		return -DER_UPDATE_AGAIN;

	/* Lookup OI table if the cached object is negative */
	if (obj->obj_df == NULL) {
		obj->obj_sync_epoch = 0;
		rc                  = vos_oi_find(cont, obj->obj_id, &obj->obj_df, ts_set);
		if (rc == 0) {
			obj->obj_sync_epoch = obj->obj_df->vo_sync;
		} else if (rc == -DER_NONEXIST) {
			if (!(flags & VOS_OBJ_CREATE))
				return -DER_NONEXIST;
			rc = vos_oi_alloc(cont, obj->obj_id, epr->epr_hi, &obj->obj_df, ts_set);
			if (rc) {
				DL_ERROR(rc, DF_CONT ": Failed to allocate OI " DF_UOID ".",
					 DP_CONT(cont->vc_pool->vp_id, cont->vc_id),
					 DP_UOID(obj->obj_id));
				return rc;
			}
			D_ASSERT(obj->obj_df);
		} else if (rc) {
			DL_ERROR(rc, DF_CONT ": Failed to find OI " DF_UOID ".",
				 DP_CONT(cont->vc_pool->vp_id, cont->vc_id), DP_UOID(obj->obj_id));
			return rc;
		}
	} else if (likely(intent != DAOS_INTENT_MARK)) {
		vos_ilog_ts_ignore(vos_obj2umm(obj), &obj->obj_df->vo_ilog);
		rc = vos_ilog_ts_add(ts_set, &obj->obj_df->vo_ilog, &obj->obj_id,
				     sizeof(obj->obj_id));
		D_ASSERT(rc == 0); /* Non-zero only valid for akey */
	}

	/* Check the sync epoch */
	if (intent != DAOS_INTENT_MARK && epr->epr_hi <= obj->obj_sync_epoch &&
	    vos_dth_get(obj->obj_cont->vc_pool->vp_sysdb) != NULL) {
		/* If someone has synced the object against the
		 * obj->obj_sync_epoch, then we do not allow to modify the
		 * object with old epoch. Let's ask the caller to retry with
		 * newer epoch.
		 *
		 * For rebuild case, the @dth will be NULL.
		 */
		D_ASSERT(obj->obj_sync_epoch > 0);

		D_INFO("Refuse %s obj "DF_UOID" because of the epoch "DF_U64
		       " is not newer than the sync epoch "DF_U64"\n",
		       intent == DAOS_INTENT_PUNCH ? "punch" : "update",
		       DP_UOID(obj->obj_id), epr->epr_hi, obj->obj_sync_epoch);
		return -DER_TX_RESTART;
	}

	if (obj->obj_bkt_id0 != UMEM_DEFAULT_MBKT_ID) {
		D_ASSERT(vos_pool_is_evictable(vos_obj2pool(obj)));
		D_ASSERT(obj->obj_bkt_alloted);

		rc = obj_persist_bkts(obj);
		if (rc) {
			DL_ERROR(rc, "Persist object bucket chain failed.");
			return rc;
		}
	}

	/* It's done for DAOS_INTENT_PUNCH or DAOS_INTENT_MARK case */
	if (intent == DAOS_INTENT_PUNCH || intent == DAOS_INTENT_MARK)
		return 0;

	/** If it's a conditional update, we need to preserve the -DER_NONEXIST
	 *  for the caller.
	 */
	if (ts_set && ts_set->ts_flags & VOS_COND_UPDATE_OP_MASK)
		cond_mask = VOS_ILOG_COND_UPDATE;
	rc = vos_ilog_update(cont, &obj->obj_df->vo_ilog, epr, bound, NULL,
			     &obj->obj_ilog_info, cond_mask, ts_set);
	if (rc == -DER_NONEXIST && !cond_mask)
		rc = 0;

	if (rc != 0)
		VOS_TX_LOG_FAIL(rc, "Could not update object "DF_UOID" at "DF_U64": "DF_RC"\n",
				DP_UOID(obj->obj_id), epr->epr_hi, DP_RC(rc));
	return rc;
}

/*
 * The legacy function is being phased out. It is currently used to hold an object for fetch and
 * iteration operations. Update and punch operations use vos_obj_acquire() to hold an object.
 */
int
vos_obj_hold(struct vos_container *cont, daos_unit_oid_t oid, daos_epoch_range_t *epr,
	     daos_epoch_t bound, uint64_t flags, uint32_t intent, struct vos_object **obj_p,
	     struct vos_ts_set *ts_set)
{
	struct vos_object	*obj;
	struct daos_lru_cache	*occ;
	int			 rc, tmprc;
	bool			 create = false;

	D_ASSERT(cont != NULL);
	D_ASSERT(cont->vc_pool);
	D_ASSERT(obj_p != NULL);

	*obj_p = NULL;

	occ = vos_obj_cache_get(cont->vc_pool->vp_sysdb);
	D_ASSERT(occ != NULL);

	if (flags & VOS_OBJ_CREATE) {
		D_ASSERT(intent == DAOS_INTENT_UPDATE || intent == DAOS_INTENT_PUNCH ||
			 intent == DAOS_INTENT_MARK);
		create = true;
	}

	D_DEBUG(DB_TRACE, "Try to hold cont="DF_UUID", obj="DF_UOID" "
		"layout=%u create=%d epr="DF_X64"-"DF_X64"\n", DP_UUID(cont->vc_id),
		DP_UOID(oid), oid.id_layout_ver, create, epr->epr_lo, epr->epr_hi);

	/* Lookup object cache */
	rc = obj_get(occ, cont, oid, create, &obj);
	if (rc == -DER_NONEXIST) {
		D_ASSERT(obj_local.obj_cont == NULL);
		obj = &obj_local;
		init_object(obj, oid, cont);
		rc = 0;
	} else if (rc) {
		D_GOTO(fail_log, rc);
	}

	if (obj->obj_zombie)
		D_GOTO(failed, rc = -DER_AGAIN);

	if (check_discard(obj, flags)) {
		/** Cleanup so unit test that triggers doesn't corrupt the state */
		obj_release(occ, obj, false);
		/* Update request will retry with this error */
		rc = create ? -DER_UPDATE_AGAIN : -DER_BUSY;
		goto fail_log;
	}

	/* Lookup OI table if the cached object is negative */
	if (obj->obj_df == NULL) {
		obj->obj_sync_epoch = 0;
		rc = vos_oi_find(cont, oid, &obj->obj_df, ts_set);
		if (rc == 0) {
			obj->obj_sync_epoch = obj->obj_df->vo_sync;
		} else if (rc == -DER_NONEXIST) {
			if (!create)
				goto failed;
		} else if (rc) {
			goto failed;
		}
	} else if (likely(intent != DAOS_INTENT_MARK)) {
		tmprc = vos_ilog_ts_add(ts_set, &obj->obj_df->vo_ilog, &oid, sizeof(oid));
		D_ASSERT(tmprc == 0); /* Non-zero only valid for akey */
	}

	/* For md-on-ssd phase2 pool, add object to cache before yield in vos_obj_pin() */
	if (obj == &obj_local && vos_pool_is_evictable(cont->vc_pool)) {
		rc = cache_object(occ, &obj);
		if (rc != 0)
			goto failed;
	}

	rc = vos_obj_pin(obj);
	if (rc)
		goto failed;

	/*
	 * vos_obj_pin() may yield on md-on-ssd phase2 bucket loading, during which another ULT
	 * can pass the check above and reserve the object, so check again before reserving it.
	 * Update request will retry with -DER_UPDATE_AGAIN.
	 */
	if (check_discard(obj, flags)) {
		obj_release(occ, obj, false);
		rc = create ? -DER_UPDATE_AGAIN : -DER_BUSY;
		goto fail_log;
	}

	if (unlikely(intent == DAOS_INTENT_MARK))
		goto out;

	/* It's done for DAOS_INTENT_UPDATE or DAOS_INTENT_PUNCH or DAOS_INTENT_KILL */
	if (intent == DAOS_INTENT_UPDATE || intent == DAOS_INTENT_PUNCH ||
	    intent == DAOS_INTENT_KILL) {
		D_ASSERT((flags & (VOS_OBJ_AGGREGATE | VOS_OBJ_DISCARD)) == 0);

		if (obj == &obj_local) {
			D_ASSERT(create == false);
			rc = cache_object(occ, &obj);
			if (rc != 0)
				goto failed;
		} else if (intent != DAOS_INTENT_KILL && obj->obj_df != NULL &&
			   unlikely(ilog_is_corrupted(&obj->obj_df->vo_ilog))) {
			D_GOTO(failed, rc = -DER_DATA_LOSS);
		}

		*obj_p = obj;
		return 0;
	}
	D_ASSERT(obj->obj_df != NULL);

	/* It's done for obj discard */
	if ((flags & VOS_OBJ_DISCARD))
		goto out;

	/* Object ilog check */
	rc = vos_ilog_fetch(vos_cont2umm(cont), vos_cont2hdl(cont), intent, &obj->obj_df->vo_ilog,
			    epr->epr_hi, bound, false, /* has_cond: no object level condition. */
			    NULL, NULL, &obj->obj_ilog_info);
	if (rc != 0) {
		if (vos_has_uncertainty(ts_set, &obj->obj_ilog_info, epr->epr_hi, bound))
			rc = -DER_TX_RESTART;
		D_DEBUG(DB_TRACE, "Object "DF_UOID" not found at " DF_U64"\n",
			DP_UOID(oid), epr->epr_hi);
		goto failed;
	}

	rc = vos_ilog_check(&obj->obj_ilog_info, epr, epr, flags & VOS_OBJ_VISIBLE);
	if (rc != 0) {
		D_DEBUG(DB_TRACE, "Object "DF_UOID" not visible at "DF_U64"-"DF_U64"\n",
			DP_UOID(oid), epr->epr_lo, epr->epr_hi);
		if (!vos_has_uncertainty(ts_set, &obj->obj_ilog_info, epr->epr_hi, bound))
			goto failed;

		/** If the creation is uncertain, go ahead and fall
		 *  through as if the object exists so we can do
		 *  actual uncertainty check.
		 */
	}
out:
	if (obj == &obj_local) {
		/** Ok, it's successful, go ahead and cache the object. */
		rc = cache_object(occ, &obj);
		if (rc != 0)
			goto failed;
	}
	*obj_p = obj;

	if (flags & VOS_OBJ_AGGREGATE)
		obj->obj_aggregate = 1;
	else if (flags & VOS_OBJ_DISCARD)
		obj->obj_discard = 1;

	return 0;

failed:
	obj_release(occ, obj, true);
fail_log:
	VOS_TX_LOG_FAIL(rc, "failed to hold object " DF_UOID ", rc=" DF_RC "\n", DP_UOID(oid),
			DP_RC(rc));

	return	rc;
}

void
vos_obj_evict(struct vos_object *obj)
{
	struct daos_lru_cache	*occ;

	D_ASSERT(obj != &obj_local);
	occ = vos_obj_cache_get(obj->obj_cont->vc_pool->vp_sysdb);
	D_ASSERT(occ != NULL);

	daos_lru_ref_evict(occ, &obj->obj_llink);
}

int
vos_obj_evict_by_oid(struct vos_container *cont, daos_unit_oid_t oid)
{
	struct daos_lru_cache	*occ;
	struct vos_object	*obj;
	int			 rc;

	occ = vos_obj_cache_get(cont->vc_pool->vp_sysdb);
	D_ASSERT(occ != NULL);

	rc = obj_get(occ, cont, oid, false, &obj);
	if (rc == 0) {
		obj_put(occ, obj, true);
		return 0;
	}

	return (rc == -DER_NONEXIST || rc == -DER_SHUTDOWN)? 0 : rc;
}

static int
bkt_cmp(void *array, int a, int b)
{
	uint32_t	*bkt_arr = array;

	if (bkt_arr[a] > bkt_arr[b])
		return 1;
	if (bkt_arr[a] < bkt_arr[b])
		return -1;
	return 0;
}

static int
bkt_cmp_key(void *array, int i, uint64_t key)
{
	uint32_t	*bkt_arr = array;
	uint32_t	 bkt_id = (uint32_t)key;

	if (bkt_arr[i] > bkt_id)
		return 1;
	if (bkt_arr[i] < bkt_id)
		return -1;
	return 0;
}

static void
bkt_swap(void *array, int a, int b)
{
	uint32_t	*bkt_arr = array;
	uint32_t	 tmp;

	tmp = bkt_arr[a];
	bkt_arr[a] = bkt_arr[b];
	bkt_arr[b] = tmp;
}

static daos_sort_ops_t bkt_sort_ops = {
	.so_cmp		= bkt_cmp,
	.so_swap	= bkt_swap,
	.so_cmp_key	= bkt_cmp_key,
};

/* if @sub is a subset of @super */
bool
vos_bkt_array_subset(struct vos_bkt_array *super, struct vos_bkt_array *sub)
{
	int	i, idx;

	D_ASSERT(sub->vba_cnt > 0);
	if (sub->vba_cnt > super->vba_cnt)
		return false;

	for (i = 0; i < sub->vba_cnt; i++) {
		idx = daos_array_find(super->vba_bkts, super->vba_cnt, sub->vba_bkts[i],
				      &bkt_sort_ops);
		if (idx < 0)
			return false;
	}

	return true;
}

int
vos_bkt_array_add(struct vos_bkt_array *bkts, uint32_t bkt_id)
{
	int	idx;

	D_ASSERT(bkt_id != UMEM_DEFAULT_MBKT_ID);

	/* The @bkt_id is already in bucket array */
	if (bkts->vba_cnt > 0) {
		idx = daos_array_find(bkts->vba_bkts, bkts->vba_cnt, bkt_id, &bkt_sort_ops);
		if (idx >= 0)
			return 0;
	}

	/* Bucket array needs be expanded */
	if (bkts->vba_cnt == bkts->vba_tot) {
		uint32_t	*new_bkts;
		size_t		 new_size = bkts->vba_tot * 2;

		if (bkts->vba_tot > VOS_BKTS_INLINE_MAX)
			D_REALLOC_ARRAY(new_bkts, bkts->vba_bkts, bkts->vba_tot, new_size);
		else
			D_ALLOC_ARRAY(new_bkts, new_size);

		if (new_bkts == NULL)
			return -DER_NOMEM;

		if (bkts->vba_tot == VOS_BKTS_INLINE_MAX)
			memcpy(new_bkts, bkts->vba_bkts, sizeof(uint32_t) * bkts->vba_tot);

		bkts->vba_bkts = new_bkts;
		bkts->vba_tot = new_size;
	}

	bkts->vba_bkts[bkts->vba_cnt] = bkt_id;
	bkts->vba_cnt++;

	idx = daos_array_sort(bkts->vba_bkts, bkts->vba_cnt, true, &bkt_sort_ops);
	D_ASSERT(idx == 0);

	return 0;
}

int
vos_bkt_array_pin(struct vos_pool *pool, struct vos_bkt_array *bkts,
		  struct umem_pin_handle **pin_hdl, bool reserve)
{
	struct umem_cache_range	 rg_inline[VOS_BKTS_INLINE_MAX];
	struct umem_cache_range	*ranges;
	int			 i, rc;

	if (bkts->vba_cnt == 0)
		return 0;

	if (bkts->vba_cnt > VOS_BKTS_INLINE_MAX) {
		D_ALLOC_ARRAY(ranges, bkts->vba_cnt);
		if (ranges == NULL)
			return -DER_NOMEM;
	} else {
		ranges = &rg_inline[0];
	}

	for (i = 0; i < bkts->vba_cnt; i++) {
		D_ASSERT(bkts->vba_bkts[i] != UMEM_DEFAULT_MBKT_ID);
		ranges[i].cr_off = umem_get_mb_base_offset(vos_pool2umm(pool), bkts->vba_bkts[i]);
		ranges[i].cr_size = vos_pool2store(pool)->cache->ca_page_sz;
	}

	rc = vos_cache_pin(pool, ranges, bkts->vba_cnt, 0, pin_hdl, reserve);
	if (rc)
		DL_ERROR(rc, "Failed to pin %u ranges.", bkts->vba_cnt);

	if (ranges != &rg_inline[0])
		D_FREE(ranges);

	return rc;
}

int
vos_obj_acquire(struct vos_container *cont, daos_unit_oid_t oid, bool pin,
		struct vos_object **obj_p)
{
	struct vos_object	*obj;
	struct daos_lru_cache	*occ;
	int			 rc;

	D_ASSERT(cont != NULL);
	D_ASSERT(cont->vc_pool);
	D_ASSERT(obj_p != NULL);
	*obj_p = NULL;

	occ = vos_obj_cache_get(cont->vc_pool->vp_sysdb);
	D_ASSERT(occ != NULL);

	/* Lookup object cache, create cache entry if not found */
	rc = obj_get(occ, cont, oid, true, &obj);
	if (rc) {
		DL_ERROR(rc, "Failed to lookup/create object in cache.");
		return rc;
	}

	if (obj->obj_zombie) {
		D_ERROR("The object:"DF_UOID" is already evicted.\n", DP_UOID(oid));
		obj_put(occ, obj, true);
		return -DER_AGAIN;
	}

	/* Lookup OI table if the cached object is negative */
	if (obj->obj_df == NULL) {
		obj->obj_sync_epoch = 0;
		rc = vos_oi_find(cont, oid, &obj->obj_df, NULL);
		if (rc == 0) {
			obj->obj_sync_epoch = obj->obj_df->vo_sync;
		} else if (rc == -DER_NONEXIST) {
			rc = 0;
		} else if (rc) {
			DL_ERROR(rc, "Failed to lookup OI table.");
			obj_put(occ, obj, false);
			return rc;
		}
	}

	if (vos_pool_is_evictable(cont->vc_pool)) {
		if (!obj->obj_bkt_alloted) {
			rc = obj_allot_bkt(cont->vc_pool, obj);
			if (rc) {
				obj_put(occ, obj, false);
				return rc;
			}
		}

		if (pin) {
			rc = obj_pin_bkt(cont->vc_pool, obj);
			if (rc) {
				obj_put(occ, obj, false);
				return rc;
			}
		}
	}

	*obj_p = obj;

	return 0;
}

struct vos_pin_handle {
	unsigned int		 vph_acquired;
	struct umem_pin_handle	*vph_pin_hdl;
	struct vos_object	*vph_objs[0];
};

void
vos_unpin_objects(daos_handle_t coh, struct vos_pin_handle *hdl)
{
	struct vos_container	*cont = vos_hdl2cont(coh);
	struct vos_pool		*pool = vos_cont2pool(cont);
	int			 i;

	if (hdl->vph_pin_hdl != NULL)
		umem_cache_unpin(vos_pool2store(pool), hdl->vph_pin_hdl);

	for (i = 0; i < hdl->vph_acquired; i++)
		vos_obj_release(hdl->vph_objs[i], 0, false);

	D_FREE(hdl);
}

int
vos_pin_objects(daos_handle_t coh, daos_unit_oid_t oids[], int count, struct vos_pin_handle **hdl)
{
	struct vos_pin_handle	*vos_hdl;
	struct vos_object	*obj;
	struct vos_bkt_array	 bkts;
	struct vos_container	*cont = vos_hdl2cont(coh);
	struct vos_pool		*pool = vos_cont2pool(cont);
	int			 i, rc;

	*hdl = NULL;
	if (!vos_pool_is_evictable(pool))
		return 0;

	D_ASSERT(count > 0);
	D_ALLOC(vos_hdl, sizeof(*vos_hdl) + sizeof(struct vos_object *) * count);
	if (vos_hdl == NULL)
		return -DER_NOMEM;

	vos_bkt_array_init(&bkts);
	for (i = 0; i < count; i++) {
		rc = vos_obj_acquire(cont, oids[i], false, &vos_hdl->vph_objs[i]);
		if (rc) {
			DL_ERROR(rc, "Failed to acquire object:"DF_UOID"", DP_UOID(oids[i]));
			goto error;
		}
		vos_hdl->vph_acquired++;

		obj = vos_hdl->vph_objs[i];
		D_ASSERT(obj->obj_bkt_alloted == 1);
		rc = obj_shared_bkts(pool, obj, &bkts);
		if (rc) {
			DL_ERROR(rc, "Failed to add object buckets to array");
			goto error;
		}
	}

	rc = vos_bkt_array_pin(pool, &bkts, &vos_hdl->vph_pin_hdl, true);
	if (rc) {
		DL_ERROR(rc, "Failed to pin %u objects.", vos_hdl->vph_acquired);
		goto error;
	}

	vos_bkt_array_fini(&bkts);
	*hdl = vos_hdl;
	return 0;
error:
	vos_bkt_array_fini(&bkts);
	vos_unpin_objects(coh, vos_hdl);
	return rc;
}

/* Repin object when spillover happened */
static int
obj_repin_bkt(struct vos_object *obj)
{
	struct vos_pool        *pool  = vos_obj2pool(obj);
	struct umem_store      *store = vos_pool2store(pool);
	struct vos_bkt_array    bkts;
	struct umem_pin_handle *old_hdl = obj->obj_pin_hdl;
	int                     rc;

	vos_bkt_array_init(&bkts);
	rc = obj_shared_bkts(pool, obj, &bkts);
	if (rc)
		goto out;

	D_ASSERT(bkts.vba_cnt > 0);
	obj->obj_pin_hdl = NULL;
	/*
	 * Old buckets are already pinned by object cache, newly added spillover bucket is
	 * pinned also, so following pin operation won't yield.
	 */
	rc = vos_bkt_array_pin(pool, &bkts, &obj->obj_pin_hdl, false);
	if (rc) {
		DL_ERROR(rc, "Failed to repin object:" DF_UOID ".", DP_UOID(obj->obj_id));
		obj->obj_pin_hdl = old_hdl;
		goto out;
	}
	umem_cache_unpin(store, old_hdl);
out:
	vos_bkt_array_fini(&bkts);
	return rc;
}

static inline void
obj_spill_inc(struct vos_object *obj, bool to_ne)
{
	struct vos_cache_metrics *vcm = store2cache_metrics(vos_pool2store(vos_obj2pool(obj)));

	if (vcm != NULL)
		d_tm_inc_counter(to_ne ? vcm->vcm_spill_ne : vcm->vcm_spill_soe, 1);
}

static int
obj_bkt_update(struct vos_object *obj, umem_off_t umoff, bool shared, bool *changed)
{
	struct umem_instance    *umm = vos_obj2umm(obj);
	struct vos_obj_bkt_node *node, *last = NULL, *found_node = NULL;
	uint32_t                 bkt_id;
	int                      i, shared_cnt = 1, idx = 0;

	bkt_id = umem_get_mb_from_offset(umm, umoff);
	if (bkt_id == UMEM_DEFAULT_MBKT_ID) {
		if (obj->obj_bkt_id0 != UMEM_DEFAULT_MBKT_ID)
			obj_spill_inc(obj, true);
		return 0;
	}

	if (obj->obj_bkt_id0 == UMEM_DEFAULT_MBKT_ID) {
		/* The object has no E bucket yet, the spillover bucket becomes the primary one */
		set_primary_bkt(obj, bkt_id);
		*changed = true;
		return obj_repin_bkt(obj);
	}

	if (obj->obj_bkt_id0 == bkt_id)
		return 0;

	for (node = obj->obj_bkt_nodes; node != NULL; node = node->bn_next) {
		last = node;
		for (i = 0; i < node->bn_bkt_cnt; i++) {
			if (vos_bkt_id_is_shared(node->bn_bkt_ids[i]))
				shared_cnt++;
			if (vos_bkt_id_raw(node->bn_bkt_ids[i]) == bkt_id) {
				found_node = node;
				idx        = i;
			}
		}
	}

	if (found_node != NULL)
		goto found;

	obj_spill_inc(obj, false);
	if ((shared_cnt == VOS_OBJ_BKTS_MAX) && shared)
		return -DER_NOTSUPPORTED;

	if (last == NULL || last->bn_bkt_cnt == VOS_OBJ_BKT_NODE_CAP) {
		D_ALLOC_PTR(node);
		if (node == NULL)
			return -DER_NOMEM;
		if (last != NULL)
			last->bn_next = node;
		else
			obj->obj_bkt_nodes = node;
		last = node;
	}

	last->bn_bkt_ids[last->bn_bkt_cnt++] = vos_bkt_id_encode(bkt_id, shared);
	obj->obj_bkt_cnt++;
	*changed = true;

	/* A new spillover bucket is added to object, repin object */
	return obj_repin_bkt(obj);

found:
	/* Change existing dkey bucket to shared bucket */
	if (!(found_node->bn_bkt_ids[idx] & VOS_BKT_ID_SHARED_FLAG) && shared) {
		if (shared_cnt == VOS_OBJ_BKTS_MAX)
			return -DER_NOTSUPPORTED;
		found_node->bn_bkt_ids[idx] |= VOS_BKT_ID_SHARED_FLAG;
		*changed = true;
	}

	return 0;
}

int
vos_obj_persist_bkts(struct vos_object *obj)
{
	/* pmem mode or non-evictable pool, the object isn't bound to any E bucket */
	if (!vos_pool_is_evictable(vos_obj2pool(obj)))
		return 0;

	/* New object being created, the bucket chain will be persisted by incarnate */
	if (obj->obj_df == NULL || obj->obj_bkt_id0 == UMEM_DEFAULT_MBKT_ID)
		return 0;

	D_ASSERT(umem_tx_inprogress(vos_obj2umm(obj)));
	return obj_persist_bkts(obj);
}

int
vos_obj_bkt_update(struct vos_object *obj, umem_off_t umoff, bool shared)
{
	bool changed = false;
	int  rc;

	rc = obj_bkt_update(obj, umoff, shared, &changed);
	if (rc != 0 || !changed)
		return rc;

	/*
	 * Allocation within a tx (e.g. tree nodes allocated after vos_obj_incarnate()) must
	 * persist the bucket chain in the same tx, otherwise the new bucket is lost on restart.
	 * Reservations outside a tx are persisted on publish.
	 */
	if (umem_tx_inprogress(vos_obj2umm(obj)))
		rc = vos_obj_persist_bkts(obj);

	return rc;
}

/* Fill bucket info, the shared flag is encoded in \a ids[] */
static void
obj_bkts_info_fill(struct vos_pool *pool, uint32_t *ids, uint32_t nr, struct vos_obj_bkt_info *info)
{
	struct umem_instance *umm = vos_pool2umm(pool);
	uint32_t              i;
	int                   rc;

	for (i = 0; i < nr; i++) {
		info[i].obi_id     = vos_bkt_id_raw(ids[i]);
		info[i].obi_shared = vos_bkt_id_is_shared(ids[i]);
		rc = umempobj_get_mbusage(umm->umm_pool, info[i].obi_id, &info[i].obi_allocated,
					  &info[i].obi_maxsz);
		if (rc != 0) {
			info[i].obi_allocated = 0;
			info[i].obi_maxsz     = 0;
		}
	}
}

/* Collect the durable bucket chain, the primary bucket is always tagged as shared */
static int
obj_df_bkts_collect(struct vos_pool *pool, struct vos_obj_p2_df *p2, uint32_t **ids_p,
		    uint32_t *nr_p, uint32_t *cnt_p)
{
	struct umem_instance       *umm = vos_pool2umm(pool);
	struct vos_obj_bkt_node_df *node_df;
	umem_off_t                  next;
	uint32_t                   *ids;
	uint32_t                    nr = 0;
	int                         i;

	*ids_p = NULL;
	*nr_p  = 0;

	if (!(pool->vp_feats & VOS_POOL_FEAT_MULTI_EBKT)) {
		/* Legacy pool, only the primary bucket is persisted */
		*cnt_p = (p2->p2_bkt_id0 != UMEM_DEFAULT_MBKT_ID) ? 1 : 0;
		if (*cnt_p == 0)
			return 0;

		D_ALLOC_PTR(ids);
		if (ids == NULL)
			return -DER_NOMEM;
		ids[0] = vos_bkt_id_encode(p2->p2_bkt_id0, true);
		*ids_p = ids;
		*nr_p  = 1;
		return 0;
	}

	*cnt_p = p2->p2_bkt_cnt;
	/* Object created before the pool being upgraded */
	if (*cnt_p == 0 && p2->p2_bkt_id0 != UMEM_DEFAULT_MBKT_ID)
		*cnt_p = 1;

	if (p2->p2_bkt_id0 != UMEM_DEFAULT_MBKT_ID)
		nr++;
	for (next = p2->p2_bkt_extra; !UMOFF_IS_NULL(next); next = node_df->bn_next) {
		node_df = umem_off2ptr(umm, next);
		nr += node_df->bn_bkt_cnt;
	}
	if (nr == 0)
		return 0;

	D_ALLOC_ARRAY(ids, nr);
	if (ids == NULL)
		return -DER_NOMEM;

	nr = 0;
	if (p2->p2_bkt_id0 != UMEM_DEFAULT_MBKT_ID)
		ids[nr++] = vos_bkt_id_encode(p2->p2_bkt_id0, true);
	for (next = p2->p2_bkt_extra; !UMOFF_IS_NULL(next); next = node_df->bn_next) {
		node_df = umem_off2ptr(umm, next);
		for (i = 0; i < node_df->bn_bkt_cnt; i++)
			ids[nr++] = node_df->bn_bkt_ids[i];
	}

	*ids_p = ids;
	*nr_p  = nr;
	return 0;
}

/* Compare the cached bucket chain (if any) with the durable one */
static void
obj_cached_bkts_check(struct vos_container *cont, struct vos_obj_bkts *bkts, uint32_t *ids,
		      uint32_t nr)
{
	struct daos_lru_cache   *occ = vos_obj_cache_get(cont->vc_pool->vp_sysdb);
	struct vos_object       *obj;
	struct vos_obj_bkt_node *node;
	uint32_t                 idx = 0;
	int                      i;
	int                      rc;

	bkts->ob_cached   = false;
	bkts->ob_mismatch = false;

	rc = obj_get(occ, cont, bkts->ob_oid, false, &obj);
	if (rc != 0)
		return;

	if (!obj->obj_bkt_alloted || obj->obj_bkt_loading || obj->obj_df == NULL)
		goto out;

	bkts->ob_cached     = true;
	bkts->ob_cached_cnt = obj->obj_bkt_cnt;

	if (obj->obj_bkt_cnt != bkts->ob_cnt)
		bkts->ob_mismatch = true;

	if (obj->obj_bkt_id0 != UMEM_DEFAULT_MBKT_ID) {
		if (idx >= nr || ids[idx] != vos_bkt_id_encode(obj->obj_bkt_id0, true))
			bkts->ob_mismatch = true;
		idx++;
	}

	for (node = obj->obj_bkt_nodes; node != NULL; node = node->bn_next) {
		for (i = 0; i < node->bn_bkt_cnt; i++) {
			if (idx >= nr || ids[idx] != node->bn_bkt_ids[i])
				bkts->ob_mismatch = true;
			idx++;
		}
	}

	if (idx != nr)
		bkts->ob_mismatch = true;
out:
	vos_obj_release(obj, 0, false);
}

static int
obj_shard_bkts_query(struct vos_container *cont, daos_unit_oid_t uoid, vos_obj_bkts_cb_t cb,
		     void *arg)
{
	struct vos_pool    *pool = cont->vc_pool;
	struct vos_obj_df  *obj_df;
	struct vos_obj_bkts bkts = {0};
	uint32_t           *ids  = NULL;
	uint32_t            nr   = 0;
	int                 rc;

	rc = vos_oi_find(cont, uoid, &obj_df, NULL);
	if (rc == -DER_NONEXIST)
		return 0; /* Removed by aggregation or GC */
	if (rc != 0)
		return rc;

	bkts.ob_oid = uoid;
	rc = obj_df_bkts_collect(pool, (struct vos_obj_p2_df *)obj_df, &ids, &nr, &bkts.ob_cnt);
	if (rc != 0)
		return rc;

	if (nr != 0) {
		D_ALLOC_ARRAY(bkts.ob_bkts, nr);
		if (bkts.ob_bkts == NULL)
			D_GOTO(out, rc = -DER_NOMEM);
		obj_bkts_info_fill(pool, ids, nr, bkts.ob_bkts);
	}
	bkts.ob_nr = nr;

	obj_cached_bkts_check(cont, &bkts, ids, nr);

	rc = cb(&bkts, arg);
out:
	D_FREE(bkts.ob_bkts);
	D_FREE(ids);
	return rc;
}

int
vos_obj_bkts_query(daos_handle_t coh, daos_obj_id_t oid, vos_obj_bkts_cb_t cb, void *arg)
{
	struct vos_container *cont = vos_hdl2cont(coh);
	struct vos_obj_df    *obj_df;
	daos_unit_oid_t       uoid  = {0};
	daos_unit_oid_t      *uoids = NULL, *tmp;
	daos_handle_t         ih;
	d_iov_t               key_iov, val_iov;
	int                   nr = 0, cap = 0, i;
	int                   rc;

	D_ASSERT(cont != NULL && cb != NULL);
	if (!vos_pool_is_evictable(cont->vc_pool))
		return -DER_NOTSUPPORTED;

	rc = dbtree_iter_prepare(cont->vc_btr_hdl, 0, &ih);
	if (rc != 0)
		return rc;

	/*
	 * OI keys are compared by memcmp, all shards of the object are adjacent and
	 * located after {oid, 0, 0}. Collect the shards first, then query each shard
	 * without holding the iterator.
	 */
	uoid.id_pub = oid;
	d_iov_set(&key_iov, &uoid, sizeof(uoid));
	rc = dbtree_iter_probe(ih, BTR_PROBE_GE, DAOS_INTENT_DEFAULT, &key_iov, NULL);
	while (rc == 0) {
		d_iov_set(&key_iov, NULL, 0);
		d_iov_set(&val_iov, NULL, 0);
		rc = dbtree_iter_fetch(ih, &key_iov, &val_iov, NULL);
		if (rc != 0)
			break;

		obj_df = val_iov.iov_buf;
		if (daos_oid_cmp(obj_df->vo_id.id_pub, oid) != 0)
			break;

		if (nr == cap) {
			cap = cap ? cap * 2 : 8;
			D_REALLOC_ARRAY(tmp, uoids, nr, cap);
			if (tmp == NULL) {
				rc = -DER_NOMEM;
				break;
			}
			uoids = tmp;
		}
		uoids[nr++] = obj_df->vo_id;

		rc = dbtree_iter_next(ih);
	}
	dbtree_iter_finish(ih);

	if (rc == -DER_NONEXIST)
		rc = 0;
	if (rc != 0)
		goto out;

	for (i = 0; i < nr; i++) {
		rc = obj_shard_bkts_query(cont, uoids[i], cb, arg);
		if (rc != 0)
			break;
	}
out:
	D_FREE(uoids);
	return rc;
}
