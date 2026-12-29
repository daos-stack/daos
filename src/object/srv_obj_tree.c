/**
 * (C) Copyright 2019-2024 Intel Corporation.
 * (C) Copyright 2025-2026 Hewlett Packard Enterprise Development LP
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
/**
 * The trees of the objects of a migration, in memory: container, [target,] unit OID.
 *
 * The scan keeps the objects it has to send in one, per target. The target which receives
 * them keeps two: the objects which wait for their migration, and the slots of those whose
 * migration was started, see daos_srv/obj_migrate_slot.h. Nothing here depends on the
 * engine but the trees, so that the functions are unit tested on real trees.
 */
#define D_LOGFAC DD_FAC(server)

#include <daos/common.h>
#include <daos/btree.h>
#include <daos/btree_class.h>
#include <daos_srv/daos_engine.h>
#include <daos_srv/obj_migrate_slot.h>

static int
obj_tree_destory_cb(daos_handle_t ih, d_iov_t *key_iov, d_iov_t *val_iov, void *data)
{
	struct tree_cache_root *root = val_iov->iov_buf;
	int                     rc;

	rc = dbtree_destroy(root->tcr_root_hdl, NULL);
	if (rc)
		D_ERROR("dbtree_destroy, cont " DF_UUID " failed: " DF_RC "\n",
			DP_UUID(*(uuid_t *)key_iov->iov_buf), DP_RC(rc));
	return rc;
}

int
obj_tree_destroy(daos_handle_t btr_hdl)
{
	int rc;

	rc = dbtree_iterate(btr_hdl, DAOS_INTENT_PUNCH, false, obj_tree_destory_cb, NULL);
	if (rc) {
		D_ERROR("dbtree iterate failed: " DF_RC "\n", DP_RC(rc));
		goto out;
	}

	rc = dbtree_destroy(btr_hdl, NULL);

out:
	return rc;
}

static int
obj_tree_create(daos_handle_t toh, void *key, size_t key_size, uint32_t class, uint64_t feats,
		struct tree_cache_root **rootp)
{
	d_iov_t                 key_iov;
	d_iov_t                 val_iov;
	struct umem_attr        uma;
	struct tree_cache_root  root = {0};
	struct tree_cache_root *tmp_root;
	int                     rc, rc2;

	d_iov_set(&key_iov, key, key_size);
	d_iov_set(&val_iov, &root, sizeof(root));
	rc = dbtree_update(toh, &key_iov, &val_iov);
	if (rc)
		return rc;

	d_iov_set(&val_iov, NULL, 0);
	rc = dbtree_lookup(toh, &key_iov, &val_iov);
	if (rc)
		D_GOTO(out, rc);

	tmp_root = val_iov.iov_buf;

	memset(&uma, 0, sizeof(uma));
	uma.uma_id = UMEM_CLASS_VMEM;
	rc         = dbtree_create_inplace(class, feats, 32, &uma, &tmp_root->tcr_btr_root,
					   &tmp_root->tcr_root_hdl);
	if (rc) {
		D_ERROR("failed to create rebuild tree: " DF_RC "\n", DP_RC(rc));
		D_GOTO(out, rc);
	}

	*rootp = tmp_root;
out:
	if (rc < 0) {
		rc2 = dbtree_delete(toh, BTR_PROBE_EQ, &key_iov, NULL);
		if (rc2)
			D_WARN("failed to delete " DF_KEY ": " DF_RC "\n", DP_KEY(&key_iov),
			       DP_RC(rc2));
	}
	return rc;
}

int
obj_tree_lookup(daos_handle_t toh, uuid_t co_uuid, daos_unit_oid_t oid, d_iov_t *val_iov)
{
	struct tree_cache_root *cont_root = NULL;
	d_iov_t                 key_iov;
	d_iov_t                 tmp_iov;
	int                     rc;

	/* locate the container first */
	d_iov_set(&key_iov, co_uuid, sizeof(uuid_t));
	d_iov_set(&tmp_iov, NULL, 0);
	rc = dbtree_lookup(toh, &key_iov, &tmp_iov);
	if (rc < 0) {
		if (rc != -DER_NONEXIST)
			D_ERROR("lookup cont " DF_UUID " failed, " DF_RC "\n", DP_UUID(co_uuid),
				DP_RC(rc));
		else
			D_DEBUG(DB_TRACE, "Container " DF_UUID " not exist\n", DP_UUID(co_uuid));
		return rc;
	}

	cont_root = tmp_iov.iov_buf;
	/* Then try to lookup the object under the container */
	d_iov_set(&key_iov, &oid, sizeof(oid));
	rc = dbtree_lookup(cont_root->tcr_root_hdl, &key_iov, val_iov);
	if (rc < 0) {
		if (rc != -DER_NONEXIST)
			D_ERROR(DF_UUID "/" DF_UOID " " DF_RC "\n", DP_UUID(co_uuid), DP_UOID(oid),
				DP_RC(rc));
		else
			D_DEBUG(DB_TRACE, DF_UUID "/" DF_UOID " not exist\n", DP_UUID(co_uuid),
				DP_UOID(oid));
	}

	return rc;
}

int
obj_tree_insert(daos_handle_t toh, uuid_t co_uuid, uint64_t tgt_id, daos_unit_oid_t oid,
		d_iov_t *val_iov)
{
	struct tree_cache_root *cont_root = NULL;
	d_iov_t                 key_iov;
	d_iov_t                 tmp_iov;
	int                     rc;

	/* locate the container first */
	d_iov_set(&key_iov, co_uuid, sizeof(uuid_t));
	d_iov_set(&tmp_iov, NULL, 0);
	rc = dbtree_lookup(toh, &key_iov, &tmp_iov);
	if (rc < 0) {
		if (rc != -DER_NONEXIST) {
			D_ERROR("lookup cont " DF_UUID " failed: " DF_RC "\n", DP_UUID(co_uuid),
				DP_RC(rc));
			return rc;
		}

		D_DEBUG(DB_TRACE, "Create cont " DF_UUID " tree\n", DP_UUID(co_uuid));
		if (tgt_id != (uint64_t)(-1))
			rc = obj_tree_create(toh, co_uuid, sizeof(uuid_t), DBTREE_CLASS_IFV,
					     BTR_FEAT_UINT_KEY, &cont_root);
		else
			rc = obj_tree_create(toh, co_uuid, sizeof(uuid_t), DBTREE_CLASS_NV,
					     BTR_FEAT_DIRECT_KEY, &cont_root);
		if (rc) {
			D_ERROR("tree_create cont " DF_UUID " failed: " DF_RC "\n",
				DP_UUID(co_uuid), DP_RC(rc));
			return rc;
		}
	} else {
		cont_root = tmp_iov.iov_buf;
	}

	/* Then try to insert the object under the container */
	if (tgt_id != (uint64_t)(-1)) {
		d_iov_set(&key_iov, &tgt_id, sizeof(tgt_id));
		d_iov_set(&tmp_iov, NULL, 0);
		rc = dbtree_lookup(cont_root->tcr_root_hdl, &key_iov, &tmp_iov);
		if (rc < 0) {
			if (rc != -DER_NONEXIST) {
				D_ERROR("lookup tgt " DF_U64 " failed: " DF_RC "\n", tgt_id,
					DP_RC(rc));
				return rc;
			}

			D_DEBUG(DB_TRACE, "Create tgt " DF_U64 " tree\n", tgt_id);
			rc = obj_tree_create(cont_root->tcr_root_hdl, &tgt_id, sizeof(tgt_id),
					     DBTREE_CLASS_NV, BTR_FEAT_DIRECT_KEY, &cont_root);
			if (rc) {
				D_ERROR("tree_create tgt " DF_U64 " failed: " DF_RC "\n", tgt_id,
					DP_RC(rc));
				return rc;
			}
		} else {
			cont_root = tmp_iov.iov_buf;
		}
	}

	/* Then try to insert the object under the container */
	d_iov_set(&key_iov, &oid, sizeof(oid));
	/* Fail value 1: this lookup; else the one of obj_slot_set(). */
	if (daos_fail_value_get() == 1 && DAOS_FAIL_CHECK(DAOS_OBJ_SLOT_LOOKUP_FAIL))
		rc = -DER_NOMEM;
	else
		rc = dbtree_lookup(cont_root->tcr_root_hdl, &key_iov, val_iov);
	if (rc == 0) {
		D_DEBUG(DB_TRACE, DF_UOID "/" DF_UUID " already exists\n", DP_UOID(oid),
			DP_UUID(co_uuid));
		return -DER_EXIST;
	}
	/* A lookup which failed did not find that the object is not there. */
	if (rc != -DER_NONEXIST) {
		D_ERROR("lookup " DF_UOID "/" DF_UUID " failed: " DF_RC "\n", DP_UOID(oid),
			DP_UUID(co_uuid), DP_RC(rc));
		return rc;
	}

	rc = dbtree_update(cont_root->tcr_root_hdl, &key_iov, val_iov);
	if (rc < 0) {
		D_ERROR("failed to insert " DF_UOID ": " DF_RC "\n", DP_UOID(oid), DP_RC(rc));
		return rc;
	}
	cont_root->tcr_count++;
	D_DEBUG(DB_TRACE,
		"insert " DF_UOID "/" DF_UUID "/" DF_U64 " in"
		" root %p count %d\n",
		DP_UOID(oid), DP_UUID(co_uuid), tgt_id, cont_root, cont_root->tcr_count);

	return rc;
}

int
obj_report_insert(daos_handle_t toh, uuid_t co_uuid, uint64_t tgt_id, daos_unit_oid_t oid,
		  const struct obj_migrate_report *report, struct obj_migrate_report *first,
		  bool *conflict)
{
	struct obj_migrate_report val = *report;
	d_iov_t                   val_iov;
	int                       rc;

	*conflict = false;
	d_iov_set(&val_iov, &val, sizeof(val));
	rc = obj_tree_insert(toh, co_uuid, tgt_id, oid, &val_iov);
	if (rc != -DER_EXIST)
		return rc;

	/* The lookup of obj_tree_insert() copied the report which is there into val. */
	*first    = val;
	*conflict = obj_migrate_report_equiv(first, report) != OME_SAME;
	return rc;
}

int
obj_slot_arrive(daos_handle_t queue_toh, daos_handle_t slot_toh, uuid_t co_uuid,
		daos_unit_oid_t oid, const struct migrate_obj_val *val,
		struct migrate_obj_val *first, enum obj_migrate_arrive *arrive)
{
	struct obj_migrate_report later = migrate_obj_val2report(val);
	struct obj_migrate_report r1;
	struct migrate_obj_val    queued = *val;
	daos_handle_t             tohs[] = {queue_toh, slot_toh};
	d_iov_t                   val_iov;
	int                       i;
	int                       rc;

	/* In the queue, or in its slot: someone is responsible for it, or it failed. */
	for (i = 0; i < 2; i++) {
		d_iov_set(&val_iov, first, sizeof(*first));
		rc = obj_tree_lookup(tohs[i], co_uuid, oid, &val_iov);
		if (rc == 0) {
			r1      = migrate_obj_val2report(first);
			*arrive = obj_migrate_arrive(true, first->state, &r1, &later);
			return -DER_EXIST;
		}
		if (rc != -DER_NONEXIST)
			return rc;
	}

	*arrive      = OMA_QUEUE;
	queued.state = OMS_QUEUED;
	d_iov_set(&val_iov, &queued, sizeof(queued));
	return obj_tree_insert(queue_toh, co_uuid, -1, oid, &val_iov);
}

int
obj_slot_set(daos_handle_t slot_toh, uuid_t co_uuid, daos_unit_oid_t oid,
	     enum obj_migrate_slot_state state)
{
	struct migrate_obj_val *val;
	d_iov_t                 val_iov;
	int                     rc;

	if (daos_fail_value_get() != 1 && DAOS_FAIL_CHECK(DAOS_OBJ_SLOT_LOOKUP_FAIL))
		return -DER_NOMEM;

	/* Without a buffer the lookup returns the value in the tree. */
	d_iov_set(&val_iov, NULL, 0);
	rc = obj_tree_lookup(slot_toh, co_uuid, oid, &val_iov);
	if (rc != 0)
		return rc;

	val = val_iov.iov_buf;
	if (!obj_migrate_slot_next(val->state, state)) {
		D_ERROR(DF_UUID "/" DF_UOID " slot %u cannot become %u\n", DP_UUID(co_uuid),
			DP_UOID(oid), val->state, state);
		return -DER_NO_PERM;
	}
	val->state = state;
	return 0;
}

int
obj_slot_dispatch(daos_handle_t ih, daos_handle_t slot_toh, uuid_t co_uuid, daos_unit_oid_t oid,
		  const struct migrate_obj_val *val, obj_slot_start_cb_t start, void *arg,
		  bool *started)
{
	struct migrate_obj_val slot = *val;
	d_iov_t                val_iov;
	int                    rc;
	int                    rc2;

	*started = false;

	/*
	 * The slot before the object leaves the queue: starting its migration may yield, and
	 * a report of it which arrives meanwhile must find it.
	 */
	slot.state = OMS_DISPATCHING;
	d_iov_set(&val_iov, &slot, sizeof(slot));
	if (DAOS_FAIL_CHECK(DAOS_OBJ_SLOT_INSERT_FAIL))
		rc = -DER_NOMEM;
	else
		rc = obj_tree_insert(slot_toh, co_uuid, -1, oid, &val_iov);
	if (rc != 0 && rc != -DER_EXIST) {
		DL_ERROR(rc, DF_UUID "/" DF_UOID " no slot for the object", DP_UUID(co_uuid),
			 DP_UOID(oid));
		return rc;
	}

	if (DAOS_FAIL_CHECK(DAOS_OBJ_SLOT_DELETE_FAIL))
		rc2 = -DER_NOMEM;
	else
		rc2 = dbtree_iter_delete(ih, NULL);
	if (rc2 != 0) {
		DL_ERROR(rc2, DF_UUID "/" DF_UOID " not taken from the queue", DP_UUID(co_uuid),
			 DP_UOID(oid));
		return rc2;
	}

	/* It had a slot already: whoever holds that one is responsible, nothing is started. */
	if (rc == -DER_EXIST)
		return 0;

	/* \a val is the record of the queue, which is gone: the start gets the copy. */
	*started = true;
	rc       = start(oid, &slot, arg);
	rc2      = obj_slot_set(slot_toh, co_uuid, oid, rc == 0 ? OMS_ACCEPTED : OMS_FAILED);
	if (rc2 != 0)
		DL_ERROR(rc2, DF_UUID "/" DF_UOID " slot not updated", DP_UUID(co_uuid),
			 DP_UOID(oid));
	return rc != 0 ? rc : rc2;
}
