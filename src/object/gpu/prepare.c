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
#include <daos/placement.h>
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

/* Export topology, not an OID->layout cache. Device code places arbitrary
 * subsequently encountered supported OIDs against this immutable version. */
static int
layout_domain_export(const struct pool_domain *root, const struct pool_domain *d, uint32_t fdom,
		     uint32_t index, struct dg_layout_map *m, uint32_t depth)
{
	if (depth > 8 || d->do_comp.co_status != PO_COMP_ST_UPIN || !d->do_target_nr)
		return -DER_NOTSUPPORTED;
	struct dg_layout_domain *out = &m->domains[index];
	out->id                      = d->do_comp.co_id;
	out->targets                 = d->do_targets - root->do_targets;
	out->target_count            = d->do_target_nr;
	if (d->do_comp.co_type == fdom)
		return 0;
	if (!d->do_children || !d->do_child_nr ||
	    d->do_child_nr > DG_LAYOUT_DOMAINS - m->domain_count)
		return -DER_NOTSUPPORTED;
	out->children    = m->domain_count;
	out->child_count = d->do_child_nr;
	m->domain_count += d->do_child_nr;
	for (uint32_t i = 0; i < d->do_child_nr; i++) {
		int rc = layout_domain_export(root, &d->do_children[i], fdom, out->children + i, m,
					      depth + 1);
		if (rc)
			return rc;
	}
	return 0;
}
int
daos_gpu_layout_export(daos_handle_t oh, struct dg_layout_map *m)
{
	if (!m)
		return -DER_INVAL;
	memset(m, 0, sizeof(*m));
	struct dc_object *o = obj_hdl2ptr(oh);
	if (!o)
		return -DER_NO_HDL;
	struct pl_map *map = pl_map_find(o->cob_pool->dp_pool, o->cob_md.omd_id);
	int            rc  = -DER_NOTSUPPORTED;
	if (!map)
		goto out;
	if (map->pl_type != PL_TYPE_JUMP_MAP || o->cob_layout_version != 2 ||
	    (o->cob_md.omd_pda && o->cob_md.omd_pdom_lvl == PO_COMP_TP_PERF))
		goto out;
	struct pool_domain *root = NULL;
	if (pool_map_find_domain(map->pl_poolmap, PO_COMP_TP_ROOT, PO_COMP_ID_ALL, &root) != 1 ||
	    !root->do_target_nr || root->do_target_nr > DG_LAYOUT_TARGETS)
		goto out;
	m->version      = pool_map_get_version(map->pl_poolmap);
	m->domain_count = 1;
	m->target_count = root->do_target_nr;
	uint32_t fdom   = o->cob_md.omd_fdom_lvl;
	if (!fdom) {
		struct pl_map_attr attr = {0};
		rc                      = pl_map_query(o->cob_pool->dp_pool, &attr);
		if (rc)
			goto out;
		fdom = attr.pa_domain;
	}
	fdom = pool_map_failure_domain_level(map->pl_poolmap, fdom);
	rc   = layout_domain_export(root, root, fdom, 0, m, 0);
	if (rc)
		goto out;
	for (uint32_t i = 0; i < m->target_count; i++) {
		const struct pool_component *c = &root->do_targets[i].ta_comp;
		if (c->co_status != PO_COMP_ST_UPIN || c->co_rank > 0xffffff) {
			rc = -DER_NOTSUPPORTED;
			goto out;
		}
		m->targets[i].rank = c->co_rank;
		m->targets[i].tag  = c->co_index;
		m->targets[i].id   = c->co_id;
	}
	/* Warm every target's URI through normal CPU discovery during setup.
	 * SX spans each healthy target exactly once, with no data modification. */
	daos_handle_t coh;
	dc_cont2hdl_noref(o->cob_co, &coh);
	daos_obj_id_t probe = {0};
	rc                  = daos_cont_alloc_oids(coh, 1, &probe.lo, NULL);
	if (!rc)
		rc = daos_obj_generate_oid(coh, &probe, DAOS_OT_MULTI_HASHED, OC_SX, 0, 0);
	daos_handle_t warm = DAOS_HDL_INVAL;
	if (!rc)
		rc = daos_obj_open(coh, probe, DAOS_OO_RO, &warm, NULL);
	struct dg_object_binding *binding = NULL;
	if (!rc) {
		D_ALLOC_PTR(binding);
		if (!binding)
			rc = -DER_NOMEM;
	}
	for (uint32_t i = 0; !rc && i < m->target_count; i++) {
		struct dg_object_export *hold = NULL;
		rc = prepare(warm, 1, 1, &hold, binding, false, i, m->target_count);
		if (!rc && binding->fetch.map_version != m->version)
			rc = -DER_STALE;
		if (!rc) {
			bool found = false;
			for (uint32_t t = 0; t < m->target_count; t++)
				if (m->targets[t].rank == binding->fetch.rank &&
				    m->targets[t].tag == binding->fetch.tag) {
					strcpy(m->targets[t].uri, binding->uri);
					found = true;
				}
			if (!found)
				rc = -DER_STALE;
		}
		daos_gpu_object_release(hold);
	}
	D_FREE(binding);
	if (daos_handle_is_valid(warm)) {
		int close_rc = daos_obj_close(warm, NULL);
		if (!rc)
			rc = close_rc;
	}
	if (!rc && dc_pool_get_version(o->cob_pool) != m->version)
		rc = -DER_STALE;
	for (uint32_t i = 0; !rc && i < m->target_count; i++)
		if (!m->targets[i].uri[0])
			rc = -DER_STALE;
	if (!rc)
		m->abi = DG_LAYOUT_ABI;
out:
	if (map)
		pl_map_decref(map);
	obj_decref(o);
	if (rc)
		memset(m, 0, sizeof(*m));
	return rc;
}

int
daos_gpu_namespace_plan(daos_handle_t oh, uint32_t length, struct dg_namespace_plan *out)
{
	if (!out || !length || length > 255)
		return -DER_INVAL;
	struct dc_object *o = obj_hdl2ptr(oh);
	if (!o)
		return -DER_NO_HDL;
	struct dg_object_snapshot s = {0};
	D_RWLOCK_RDLOCK(&o->cob_lock);
	int rc = supported(o, false);
	if (!rc && o->cob_layout_version != 2)
		rc = -DER_NOTSUPPORTED;
	if (!rc) {
		s.version           = o->cob_version;
		s.oid.id_pub        = o->cob_md.omd_id;
		s.oid.id_layout_ver = o->cob_layout_version;
		s.dlen              = length;
		s.alen              = 9;
		s.array             = 2;
		uuid_copy(s.pool, o->cob_pool->dp_pool);
		uuid_copy(s.coh, o->cob_co->dc_cont_hdl);
		uuid_copy(s.container, o->cob_co->dc_uuid);
	}
	D_RWLOCK_UNLOCK(&o->cob_lock);
	if (!rc)
		rc = dg_namespace_build(&s, out);
	obj_decref(o);
	return rc;
}

int
daos_gpu_file_plan(daos_handle_t oh, struct dg_file_plan *out)
{
	if (!out)
		return -DER_INVAL;
	struct dc_object *o = obj_hdl2ptr(oh);
	if (!o)
		return -DER_NO_HDL;
	struct dg_object_snapshot s = {0};
	D_RWLOCK_RDLOCK(&o->cob_lock);
	int rc = supported(o, false);
	if (!rc && o->cob_layout_version != 2)
		rc = -DER_NOTSUPPORTED;
	if (!rc) {
		s.version           = o->cob_version;
		s.oid.id_pub        = o->cob_md.omd_id;
		s.oid.id_layout_ver = o->cob_layout_version;
		s.dlen              = 8;
		s.alen              = 1;
		s.array             = 1;
		uuid_copy(s.pool, o->cob_pool->dp_pool);
		uuid_copy(s.coh, o->cob_co->dc_cont_hdl);
		uuid_copy(s.container, o->cob_co->dc_uuid);
	}
	D_RWLOCK_UNLOCK(&o->cob_lock);
	if (!rc)
		rc = dg_file_build(&s, out);
	if (rc > 0)
		rc = d_errno2der(rc);
	obj_decref(o);
	return rc;
}

int
daos_gpu_directory_plan(daos_handle_t oh, struct dg_directory_plan *out)
{
	if (!out)
		return -DER_INVAL;
	struct dc_object *o = obj_hdl2ptr(oh);
	if (!o)
		return -DER_NO_HDL;
	struct dg_object_snapshot s = {0};
	D_RWLOCK_RDLOCK(&o->cob_lock);
	int rc = supported(o, false);
	if (!rc && o->cob_layout_version != 2)
		rc = -DER_NOTSUPPORTED;
	if (!rc) {
		s.version           = o->cob_version;
		s.oid.id_pub        = o->cob_md.omd_id;
		s.oid.id_layout_ver = o->cob_layout_version;
		s.dlen              = 8;
		s.alen              = 1;
		s.array             = 1;
		uuid_copy(s.pool, o->cob_pool->dp_pool);
		uuid_copy(s.coh, o->cob_co->dc_cont_hdl);
		uuid_copy(s.container, o->cob_co->dc_uuid);
	}
	D_RWLOCK_UNLOCK(&o->cob_lock);
	if (!rc)
		rc = dg_directory_build(&s, out);
	if (rc > 0)
		rc = d_errno2der(rc);
	obj_decref(o);
	return rc;
}

int
daos_gpu_transaction_plan(daos_handle_t oh, struct dg_transaction_plan *out)
{
	if (!out)
		return -DER_INVAL;
	struct dc_object *o = obj_hdl2ptr(oh);
	if (!o)
		return -DER_NO_HDL;
	struct dg_object_snapshot s = {0};
	D_RWLOCK_RDLOCK(&o->cob_lock);
	int rc = supported(o, false);
	if (!rc) {
		s.version           = o->cob_version;
		s.oid.id_layout_ver = o->cob_layout_version;
		uuid_copy(s.pool, o->cob_pool->dp_pool);
		uuid_copy(s.coh, o->cob_co->dc_cont_hdl);
		uuid_copy(s.container, o->cob_co->dc_uuid);
	}
	D_RWLOCK_UNLOCK(&o->cob_lock);
	if (!rc)
		rc = dg_transaction_build(&s, out);
	if (rc > 0)
		rc = d_errno2der(rc);
	obj_decref(o);
	return rc;
}

int
daos_gpu_akey_plan(daos_handle_t oh, uint32_t length, struct dg_akey_plan *out)
{
	if (!out || !length || length > 255)
		return -DER_INVAL;
	struct dc_object *o = obj_hdl2ptr(oh);
	if (!o)
		return -DER_NO_HDL;
	struct dg_object_snapshot s = {0};
	D_RWLOCK_RDLOCK(&o->cob_lock);
	int rc = supported(o, false);
	if (!rc && o->cob_layout_version != 2)
		rc = -DER_NOTSUPPORTED;
	if (!rc) {
		s.version           = o->cob_version;
		s.oid.id_pub        = o->cob_md.omd_id;
		s.oid.id_layout_ver = o->cob_layout_version;
		s.dlen              = length;
		s.alen              = 1;
		s.array             = 1;
		uuid_copy(s.pool, o->cob_pool->dp_pool);
		uuid_copy(s.coh, o->cob_co->dc_cont_hdl);
		uuid_copy(s.container, o->cob_co->dc_uuid);
	}
	D_RWLOCK_UNLOCK(&o->cob_lock);
	if (!rc)
		rc = dg_akey_build(&s, out);
	if (rc > 0)
		rc = d_errno2der(rc);
	obj_decref(o);
	return rc;
}

int
daos_gpu_xattr_plan(daos_handle_t oh, struct dg_namespace_plan *out)
{
	if (!out)
		return -DER_INVAL;
	struct dc_object *o = obj_hdl2ptr(oh);
	if (!o)
		return -DER_NO_HDL;
	struct dg_object_snapshot s = {0};
	D_RWLOCK_RDLOCK(&o->cob_lock);
	int rc = supported(o, false);
	if (!rc && o->cob_layout_version != 2)
		rc = -DER_NOTSUPPORTED;
	if (!rc) {
		s.version           = o->cob_version;
		s.oid.id_pub        = o->cob_md.omd_id;
		s.oid.id_layout_ver = o->cob_layout_version;
		s.dlen              = 1;
		s.alen              = 1;
		s.array             = 1;
		uuid_copy(s.pool, o->cob_pool->dp_pool);
		uuid_copy(s.coh, o->cob_co->dc_cont_hdl);
		uuid_copy(s.container, o->cob_co->dc_uuid);
	}
	D_RWLOCK_UNLOCK(&o->cob_lock);
	if (!rc)
		rc = dg_xattr_build(&s, out);
	if (rc > 0)
		rc = d_errno2der(rc);
	obj_decref(o);
	return rc;
}
