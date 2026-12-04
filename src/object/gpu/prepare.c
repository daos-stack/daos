/*
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define D_LOGFAC DD_FAC(object)
#include "../obj_internal.h"
#include <daos/container.h>
#include <daos/pool.h>
#include <daos/mgmt.h>
#include "schema.h"
#include "../../client/gpu/object_host.h"

struct dg_object_export {
	struct dc_object         *object;
	struct dg_object_snapshot snapshot;
};
static int
supported(struct dc_object *o, bool array)
{
	const struct cont_props *p = &o->cob_co->dc_props;
	if (dc_obj_proto_version != 10 || DAOS_OBJ_VERSION != 10 ||
	    (!o->cob_shards_nr || o->cob_shards_nr > DG_MAX_SHARDS) || o->cob_grp_size != 1 ||
	    obj_is_ec(o) ||
	    daos_obj_id2type(o->cob_md.omd_id) !=
		(array ? DAOS_OT_ARRAY_BYTE : DAOS_OT_MULTI_HASHED) ||
	    p->dcp_csum_enabled || p->dcp_dedup_enabled || p->dcp_compress_enabled ||
	    p->dcp_encrypt_enabled)
		return -DER_NOTSUPPORTED;
	return 0;
}
static int
prepare(daos_handle_t oh, uint32_t dlen, uint32_t alen, struct dg_object_export **out,
	struct dg_object_binding *binding, bool array, uint32_t index, uint32_t routes)
{
	if (!out || !binding)
		return -DER_INVAL;
	*out = NULL;
	memset(binding, 0, sizeof(*binding));
	const uint16_t endian = 1;
	if (!dlen || !alen || dlen > 64 || alen > 64 || *(const uint8_t *)&endian != 1)
		return -DER_NOTSUPPORTED;
	struct dg_object_export *e;
	D_ALLOC_PTR(e);
	if (!e)
		return -DER_NOMEM;
	e->object         = obj_hdl2ptr(oh);
	e->snapshot.dlen  = dlen;
	e->snapshot.alen  = alen;
	e->snapshot.array = array;
	if (!e->object) {
		D_FREE(e);
		return -DER_NO_HDL;
	}
	struct dc_object *o = e->object;
	D_RWLOCK_RDLOCK(&o->cob_lock);
	int rc = supported(o, array);
	if (!rc && (o->cob_shards_nr != routes || index >= routes))
		rc = -DER_STALE;
	D_RWLOCK_UNLOCK(&o->cob_lock);
	if (rc)
		goto failed;
	/* Metadata-only fetch resolves the exact rank:tag URI without modifying
	 * application data. This is setup, not a CPU I/O fallback. */
	uint8_t    dk[64] = {0}, ak[64] = {0};
	daos_key_t key;
	daos_iod_t iod = {0};
	d_iov_set(&key, dk, dlen);
	d_iov_set(&iod.iod_name, ak, alen);
	iod.iod_type     = DAOS_IOD_SINGLE;
	iod.iod_nr       = 1;
	iod.iod_size     = DAOS_REC_ANY;
	daos_recx_t recx = {0, 1};
	if (array) {
		dk[0]         = 1;
		ak[0]         = '0';
		iod.iod_type  = DAOS_IOD_ARRAY;
		iod.iod_size  = 1;
		iod.iod_recxs = &recx;
	}
	bool found = false;
	for (uint64_t probe = 1; probe <= 1048576; probe++) {
		for (uint32_t b = 0; b < dlen; b++)
			dk[b] = b < 8 ? (uint8_t)(probe >> (8 * b)) : 0;
		uint64_t hash = array ? probe : d_hash_murmur64(dk, dlen, 5731);
		if (d_hash_jump(hash, routes) == index) {
			found = true;
			break;
		}
	}
	if (!found) {
		rc = -DER_NOTSUPPORTED;
		goto failed;
	}
	rc = daos_obj_fetch(oh, DAOS_TX_NONE, 0, &key, 1, &iod, NULL, NULL, NULL);
	if (rc)
		goto failed;
	D_RWLOCK_RDLOCK(&o->cob_lock);
	e->snapshot.version = o->cob_version;
	D_RWLOCK_UNLOCK(&o->cob_lock);
	struct dc_obj_shard *shard = NULL;
	rc                         = obj_shard_open(o, index, e->snapshot.version, &shard);
	if (rc)
		goto failed;
	D_RWLOCK_RDLOCK(&o->cob_lock);
	rc = supported(o, array);
	if (!rc &&
	    (o->cob_version != e->snapshot.version || &o->cob_shards->do_shards[index] != shard ||
	     o->cob_shards_nr != routes || shard->do_rebuilding || shard->do_reintegrating))
		rc = -DER_STALE;
	if (!rc) {
		e->snapshot.oid  = shard->do_id;
		e->snapshot.rank = shard->do_target_rank;
		e->snapshot.tag  = shard->do_target_idx;
		uuid_copy(e->snapshot.pool, o->cob_pool->dp_pool);
		uuid_copy(e->snapshot.coh, o->cob_co->dc_cont_hdl);
		uuid_copy(e->snapshot.container, o->cob_co->dc_uuid);
		binding->writable = (o->cob_mode & DAOS_OO_RW) != 0;
	}
	D_RWLOCK_UNLOCK(&o->cob_lock);
	obj_shard_close(shard);
	if (rc)
		goto failed;
	char *uri = NULL;
	rc = crt_rank_uri_get(o->cob_pool->dp_sys->sy_group, e->snapshot.rank, e->snapshot.tag,
			      &uri);
	if (rc)
		goto failed;
	if (strlen(uri) >= sizeof(binding->uri) || strncmp(uri, "doca+rc://", 10))
		rc = -DER_NOTSUPPORTED;
	else
		strcpy(binding->uri, uri);
	D_FREE(uri);
	if (rc)
		goto failed;
	rc = dg_object_build(&e->snapshot, DG_FETCH, &binding->fetch);
	if (!rc)
		rc = dg_object_build(&e->snapshot, DG_UPDATE, &binding->update);
	if (!rc && array) {
		e->snapshot.control = 1;
		rc                  = dg_object_build(&e->snapshot, DG_UPDATE, &binding->punch);
		e->snapshot.control = 0;
	}
	if (rc > 0)
		rc = d_errno2der(rc);
	if (rc)
		goto failed;
	*out = e;
	return 0;
failed:
	obj_decref(e->object);
	D_FREE(e);
	memset(binding, 0, sizeof(*binding));
	return rc;
}
void
daos_gpu_object_release(struct dg_object_export *e)
{
	if (!e)
		return;
	obj_decref(e->object);
	D_FREE(e);
}
int
daos_gpu_object_reference(struct dg_object_export *e, uint32_t mode, const void *dk, const void *ak,
			  uint64_t bytes, uint64_t hlc, const uint8_t uuid[16], const void *field,
			  uint32_t field_size, void *output, size_t capacity, size_t *used)
{
	if (!e)
		return -DER_INVAL;
	return dg_object_reference(&e->snapshot, mode, dk, ak, bytes, hlc, uuid, field, field_size,
				   output, capacity, used);
}

void
daos_gpu_clock_seed(struct dg_clock *clock)
{
	struct dtx_id dti;
	memset(clock, 0, sizeof(*clock));
	daos_dti_gen_unique(&dti);
	memcpy(clock->uuid, dti.dti_uuid, 16);
	clock->max_skew_hlc = d_hlc_epsilon_get();
}
uint64_t
daos_gpu_clock_read(void)
{
	return d_hlc_get();
}

int
daos_gpu_object_prepare(daos_handle_t oh, uint32_t dk, uint32_t ak, struct dg_object_export **out,
			struct dg_object_binding *b)
{
	return prepare(oh, dk, ak, out, b, false, 0, 1);
}
int
daos_gpu_array_prepare(daos_handle_t oh, struct dg_object_export **out, struct dg_object_binding *b,
		       struct dg_query_plan *query)
{
	if (!query || !out || !b)
		return -DER_INVAL;
	int rc = prepare(oh, 8, 1, out, b, true, 0, 1);
	if (!rc)
		rc = dg_query_build(&(*out)->snapshot, query);
	if (rc && *out) {
		daos_gpu_object_release(*out);
		*out = NULL;
	}
	return rc;
}

int
daos_gpu_layout_count(daos_handle_t oh, uint32_t array, uint32_t *count)
{
	if (!count)
		return -DER_INVAL;
	struct dc_object *o = obj_hdl2ptr(oh);
	if (!o)
		return -DER_NO_HDL;
	D_RWLOCK_RDLOCK(&o->cob_lock);
	int rc = supported(o, array != 0);
	if (!rc)
		*count = o->cob_shards_nr;
	D_RWLOCK_UNLOCK(&o->cob_lock);
	obj_decref(o);
	return rc;
}
int
daos_gpu_route_prepare(daos_handle_t oh, uint32_t dk, uint32_t ak, uint32_t array, uint32_t index,
		       uint32_t count, struct dg_object_export **out,
		       struct dg_object_binding *binding, struct dg_query_plan *query)
{
	if (!out || !binding || (array && !query))
		return -DER_INVAL;
	int rc =
	    prepare(oh, array ? 8 : dk, array ? 1 : ak, out, binding, array != 0, index, count);
	if (!rc && array)
		rc = dg_query_build(&(*out)->snapshot, query);
	if (rc && *out) {
		daos_gpu_object_release(*out);
		*out = NULL;
	}
	return rc;
}
