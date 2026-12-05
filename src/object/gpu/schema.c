/*
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define D_LOGFAC DD_FAC(object)
#include <daos/common.h>
#include "../obj_rpc.h"
#include "schema.h"
#include "../../cart/native/cart_proc.h"
struct encoding {
	struct obj_rw_v10_in request;
	daos_iod_t           iod;
	daos_recx_t          recx;
	crt_bulk_t           token;
	uint8_t              dkey[255], akey[257], field[44];
	uint32_t             bulk_offset;
};
static void
put_be(uint8_t *p, uint64_t value, unsigned width)
{
	for (unsigned i = 0; i < width; i++)
		p[width - i - 1] = value >> (i * 8);
}
static int
bulk_field(crt_proc_t proc, crt_proc_op_t op, crt_bulk_t *handle, void *arg)
{
	struct encoding *w = arg;
	if (op == CRT_PROC_FREE)
		return 0;
	if (op != CRT_PROC_ENCODE || handle != &w->token)
		return -DER_INVAL;
	struct crt_native_proc *cursor = crt_native_cart_cursor(proc);
	if (!cursor || cursor->offset > UINT32_MAX)
		return -DER_PROTO;
	w->bulk_offset = (uint32_t)cursor->offset;
	return crt_native_proc_raw(cursor, w->field, sizeof(w->field)) ? -DER_TRUNC : 0;
}
static int
encode(void *arg, void *buffer, size_t capacity, size_t *used)
{
	struct encoding *source = arg;
	/* Generated object callbacks can FREE prior fields on an encode error.
	 * Give them a private heap-owned IOD, not the relocation source's embedded
	 * IOD; differential probes must be able to restore their source on error. */
	struct encoding  copy = *source;
	D_ALLOC_PTR(copy.request.orw_iod_array.oia_iods);
	if (!copy.request.orw_iod_array.oia_iods)
		return -DER_NOMEM;
	*copy.request.orw_iod_array.oia_iods = source->iod;
	copy.request.orw_bulks.ca_arrays     = &copy.token;
	copy.bulk_offset                     = UINT32_MAX;
	if (source->iod.iod_recxs) {
		D_ALLOC_PTR(copy.request.orw_iod_array.oia_iods->iod_recxs);
		if (!copy.request.orw_iod_array.oia_iods->iod_recxs) {
			D_FREE(copy.request.orw_iod_array.oia_iods);
			return -DER_NOMEM;
		}
		*copy.request.orw_iod_array.oia_iods->iod_recxs = source->recx;
	}
	int rc = crt_native_cart_run(CQF_obj_rw_v10.crf_proc_in, &copy.request, CRT_PROC_ENCODE,
				     buffer, capacity, bulk_field, &copy, used);
	source->bulk_offset = copy.bulk_offset;
	if (copy.request.orw_iod_array.oia_iods)
		D_FREE(copy.request.orw_iod_array.oia_iods->iod_recxs);
	D_FREE(copy.request.orw_iod_array.oia_iods);
	return rc;
}
static void
initialize(struct encoding *w, const struct dg_object_snapshot *e, uint32_t mode)
{
	memset(w, 0, sizeof(*w));
	struct obj_rw_v10_in *r = &w->request;
	r->orw_oid              = e->oid;
	uuid_copy(r->orw_pool_uuid, e->pool);
	uuid_copy(r->orw_co_hdl, e->coh);
	uuid_copy(r->orw_co_uuid, e->container);
	if (mode == DG_FETCH)
		r->orw_epoch = DAOS_EPOCH_MAX;
	r->orw_api_flags   = e->api_flags;
	r->orw_map_ver     = e->version;
	r->orw_nr          = 1;
	r->orw_start_shard = e->oid.id_shard;
	r->orw_flags       = mode == DG_UPDATE ? ORF_DTX_SYNC : 0;
	d_iov_set(&r->orw_dkey, w->dkey, e->dlen);
	d_iov_set(&w->iod.iod_name, w->akey, e->alen);
	w->iod.iod_type = DAOS_IOD_SINGLE;
	w->iod.iod_nr   = 1;
	w->iod.iod_size = mode == DG_UPDATE ? 1 : DAOS_REC_ANY;
	if (e->array) {
		w->iod.iod_type  = DAOS_IOD_ARRAY;
		w->iod.iod_size  = 1;
		w->recx.rx_nr    = 1;
		w->iod.iod_recxs = &w->recx;
		w->akey[0]       = '0';
	}
	r->orw_iod_array.oia_iod_nr = 1;
	r->orw_iod_array.oia_iods   = &w->iod;
	/* A serializer-local identity, never an MR or a handle used for I/O. */
	w->token               = (crt_bulk_t)&w->token;
	r->orw_bulks.ca_count  = 1;
	r->orw_bulks.ca_arrays = &w->token;
	if (e->control) {
		w->iod.iod_size        = 0;
		r->orw_bulks.ca_count  = 0;
		r->orw_bulks.ca_arrays = NULL;
	}
	put_be(w->field, 40, 4);
	memcpy(w->field + 4, "CRTK", 4);
	w->field[8]  = 1;
	w->field[9]  = mode == DG_UPDATE ? CRT_NATIVE_REMOTE_READ : CRT_NATIVE_REMOTE_WRITE;
	w->field[11] = 1;
	put_be(w->field + 12, (1ULL << 32) | 1, 8);
	put_be(w->field + 20, 8, 8);
	put_be(w->field + 28, 1, 8);
	put_be(w->field + 36, 1, 4);
}
int
dg_object_build(const struct dg_object_snapshot *e, uint32_t mode, struct dg_object_plan *p)
{
	if (!e || !p || (e->control && (!e->array || mode != DG_UPDATE)) ||
	    (mode != DG_FETCH && mode != DG_UPDATE) || !e->dlen || e->dlen > 255 || !e->alen ||
	    e->alen > 257 || !e->version || e->rank > 0xffffff || e->tag > 255)
		return -DER_INVAL;
	struct encoding w;
	initialize(&w, e, mode);
	int rc = dg_plan_init(p, encode, &w);
	if (rc)
		return rc;
	uint32_t bulk_offset = w.bulk_offset;
#define RECORD(field, width, kind)                                                                 \
	do {                                                                                       \
		rc = dg_plan_record(p, encode, &w, (field), (width), (kind));                      \
		if (rc)                                                                            \
			return rc;                                                                 \
	} while (0)
	RECORD(&w.request.orw_epoch, 8, DG_EPOCH);
	RECORD(&w.request.orw_epoch_first, 8, DG_EPOCH_FIRST);
	RECORD(&w.request.orw_dkey_hash, 8, DG_DKEY_HASH);
	RECORD(w.dkey, e->dlen, DG_DKEY);
	RECORD(w.akey, e->alen, DG_AKEY);
	if (mode == DG_UPDATE) {
		if (!e->array)
			RECORD(&w.iod.iod_size, 8, DG_VALUE_SIZE);
		RECORD(w.request.orw_dti.dti_uuid, 16, DG_DTI_UUID);
		RECORD(&w.request.orw_dti.dti_hlc, 8, DG_DTI_HLC);
	}
	if (e->array) {
		RECORD(&w.recx.rx_idx, 8, DG_RECX_OFFSET);
		RECORD(&w.recx.rx_nr, 8, DG_RECX_LENGTH);
	}
#undef RECORD
	rc = e->control ? 0 : dg_plan_bulk(p, bulk_offset);
	if (rc)
		return rc;
	p->protocol = DAOS_OBJ_VERSION;
	p->mode     = mode;
	p->opcode   = DAOS_RPC_OPCODE(mode == DG_UPDATE ? DAOS_OBJ_RPC_UPDATE : DAOS_OBJ_RPC_FETCH,
				    DAOS_OBJ_MODULE, DAOS_OBJ_VERSION);
	p->map_version = e->version;
	p->rank        = e->rank;
	p->tag         = e->tag;
	p->dkey_length = e->dlen;
	p->akey_length = e->alen;
	p->array       = e->array;
	p->control     = e->control;
	p->abi         = DG_OBJECT_ABI; /* Publish only a complete manifest. */
	return 0;
}
int
dg_object_reference(const struct dg_object_snapshot *e, uint32_t mode, const void *dk,
		    const void *ak, uint64_t bytes, uint64_t hlc, const uint8_t uuid[16],
		    const void *field, uint32_t field_size, void *output, size_t capacity,
		    size_t *used)
{
	if (!e || e->array || !dk || !ak || !uuid || !field || !output || !used ||
	    field_size != 44 || !bytes || bytes > DG_OBJECT_MAX_VALUE || !e->dlen ||
	    e->dlen > 255 || !e->alen || e->alen > 257 || (mode != DG_UPDATE && mode != DG_FETCH))
		return -DER_INVAL;
	struct crt_native_bulk_remote remote;
	const uint8_t                *prefix = field;
	if (prefix[0] || prefix[1] || prefix[2] || prefix[3] != 40 ||
	    crt_native_bulk_unpack((const uint8_t *)field + 4, 40, &remote))
		return -DER_PROTO;
	struct encoding w;
	initialize(&w, e, mode);
	memcpy(w.dkey, dk, e->dlen);
	memcpy(w.akey, ak, e->alen);
	memcpy(w.field, field, 44);
	w.request.orw_epoch       = mode == DG_FETCH ? DAOS_EPOCH_MAX : hlc;
	w.request.orw_epoch_first = mode == DG_FETCH ? 0 : hlc;
	w.request.orw_dkey_hash   = d_hash_murmur64(w.dkey, e->dlen, 5731);
	if (mode == DG_UPDATE) {
		w.iod.iod_size = bytes;
		uuid_copy(w.request.orw_dti.dti_uuid, uuid);
		w.request.orw_dti.dti_hlc = hlc;
	}
	return encode(&w, output, capacity, used);
}

int
dg_array_reference(const struct dg_object_snapshot *e, uint32_t mode, uint64_t dkey,
		   uint64_t offset, uint64_t length, uint64_t epoch, uint64_t stamp,
		   const uint8_t uuid[16], const void *bulk, void *out, size_t capacity,
		   size_t *used)
{
	if (!e || !e->array || e->dlen != 8 || e->alen != 1 || !uuid || !bulk || !length ||
	    offset > UINT64_MAX - length ||
	    (mode != DG_UPDATE && mode != DG_FETCH && mode != DG_PUNCH))
		return -DER_INVAL;
	struct dg_object_snapshot snapshot = *e;
	if (mode == DG_PUNCH) {
		snapshot.control = 1;
		mode             = DG_UPDATE;
	}
	struct encoding w;
	initialize(&w, &snapshot, mode);
	memcpy(w.dkey, &dkey, 8);
	memcpy(w.field, bulk, 44);
	w.request.orw_dkey_hash   = dkey;
	w.request.orw_epoch       = mode == DG_FETCH ? epoch : stamp;
	w.request.orw_epoch_first = mode == DG_FETCH ? 0 : stamp;
	w.recx.rx_idx             = offset;
	w.recx.rx_nr              = length;
	if (mode == DG_UPDATE) {
		uuid_copy(w.request.orw_dti.dti_uuid, uuid);
		w.request.orw_dti.dti_hlc = stamp;
	}
	return encode(&w, out, capacity, used);
}
static int
query_body_encode(void *arg, void *buffer, size_t capacity, size_t *used)
{
	return crt_native_cart_run(CQF_obj_query_key_v10.crf_proc_in, arg, CRT_PROC_ENCODE, buffer,
				   capacity, NULL, NULL, used);
}
int
dg_query_build(const struct dg_object_snapshot *e, struct dg_query_plan *p)
{
	if (!e || !p || !e->array)
		return -DER_INVAL;
	struct obj_query_key_v10_in q    = {0};
	char                        akey = '0';
	size_t                      n    = 0;
	q.okqi_oid                       = e->oid;
	q.okqi_map_ver                   = e->version;
	q.okqi_epoch                     = DAOS_EPOCH_MAX;
	q.okqi_api_flags                 = DAOS_GET_DKEY | DAOS_GET_RECX | DAOS_GET_MAX;
	uuid_copy(q.okqi_pool_uuid, e->pool);
	uuid_copy(q.okqi_co_hdl, e->coh);
	uuid_copy(q.okqi_co_uuid, e->container);
	d_iov_set(&q.okqi_akey, &akey, 1);
	memset(p, 0, sizeof(*p));
	int rc = crt_native_cart_run(CQF_obj_query_key_v10.crf_proc_in, &q, CRT_PROC_ENCODE,
				     p->bytes, sizeof(p->bytes), NULL, NULL, &n);
	if (rc)
		return rc;
	uint8_t probe[DG_OBJECT_TEMPLATE_SIZE];
	size_t  probe_size = 0;
	q.okqi_epoch       = 0;
	rc = crt_native_cart_run(CQF_obj_query_key_v10.crf_proc_in, &q, CRT_PROC_ENCODE, probe,
				 sizeof(probe), NULL, NULL, &probe_size);
	if (rc || probe_size != n)
		return rc ? rc : -DER_PROTO;
	uint32_t changed = 0;
	for (uint32_t i = 0; i < n; i++)
		if (probe[i] != p->bytes[i]) {
			if (!changed)
				p->epoch_offset = i;
			if (i != p->epoch_offset + changed || probe[i] || p->bytes[i] != 255)
				return -DER_PROTO;
			changed++;
		}
	if (changed != 8 || p->epoch_offset < 8)
		return -DER_PROTO;
	p->opcode      = DAOS_RPC_OPCODE(DAOS_OBJ_RPC_QUERY_KEY, DAOS_OBJ_MODULE, DAOS_OBJ_VERSION);
	p->map_version = e->version;
	p->rank        = e->rank;
	p->tag         = e->tag;
	p->size        = n;
	struct dg_object_plan *locator;
	D_ALLOC_PTR(locator);
	if (!locator)
		return -DER_NOMEM;
	locator->size = n;
	memcpy(locator->bytes, p->bytes, n);
	q.okqi_epoch = DAOS_EPOCH_MAX;
	rc = dg_plan_locate(locator, query_body_encode, &q, &q.okqi_oid, sizeof(q.okqi_oid),
			    &p->oid_offset);
	D_FREE(locator);
	if (rc)
		return rc;
	p->abi = DG_OBJECT_ABI;
	return 0;
}

int
dg_namespace_build(const struct dg_object_snapshot *source, struct dg_namespace_plan *out)
{
	if (!source || !out || source->array != 2 || source->alen != 9)
		return -DER_INVAL;
	memset(out, 0, sizeof(*out));
	struct dg_object_snapshot s  = *source;
	int                       rc = 0;
	for (uint32_t mode = DG_FETCH; mode <= DG_UPDATE && !rc; mode++) {
		s.api_flags = mode == DG_FETCH ? DAOS_COND_DKEY_FETCH : DAOS_COND_DKEY_INSERT;
		struct dg_object_plan *p =
		    mode == DG_FETCH ? &out->binding.fetch : &out->binding.update;
		struct dg_rebind_offsets *o = mode == DG_FETCH ? &out->fetch : &out->update;
		rc                          = dg_object_build(&s, mode, p);
		if (rc)
			break;
		struct encoding w;
		initialize(&w, &s, mode);
		rc = dg_plan_locate(p, encode, &w, &w.request.orw_oid, sizeof(w.request.orw_oid),
				    &o->oid);
		if (!rc)
			rc = dg_plan_locate(p, encode, &w, &w.request.orw_start_shard, 4,
					    &o->start_shard);
	}
	if (!rc)
		out->binding.writable = 1;
	return rc;
}

int
dg_namespace_reference(const struct dg_object_snapshot *source, uint32_t mode, struct dg_oid id,
		       uint32_t shard, const void *name, uint64_t stamp, const uint8_t uuid[16],
		       const void *bulk, void *out, size_t capacity, size_t *used)
{
	if (!source || source->array != 2 || !name || !uuid || !bulk ||
	    (mode != DG_FETCH && mode != DG_UPDATE))
		return -DER_INVAL;
	struct dg_object_snapshot s = *source;
	s.oid.id_pub.lo             = id.lo;
	s.oid.id_pub.hi             = id.hi;
	s.oid.id_shard              = shard;
	s.api_flags = mode == DG_FETCH ? DAOS_COND_DKEY_FETCH : DAOS_COND_DKEY_INSERT;
	struct encoding w;
	initialize(&w, &s, mode);
	memcpy(w.dkey, name, s.dlen);
	memcpy(w.akey, "DFS_INODE", 9);
	memcpy(w.field, bulk, 44);
	w.request.orw_dkey_hash   = d_hash_murmur64(name, s.dlen, 5731);
	w.request.orw_epoch       = mode == DG_FETCH ? DAOS_EPOCH_MAX : stamp;
	w.request.orw_epoch_first = mode == DG_FETCH ? 0 : stamp;
	w.recx.rx_nr              = 88;
	if (mode == DG_UPDATE) {
		uuid_copy(w.request.orw_dti.dti_uuid, uuid);
		w.request.orw_dti.dti_hlc = stamp;
	}
	return encode(&w, out, capacity, used);
}

int
dg_file_build(const struct dg_object_snapshot *source, struct dg_file_plan *out)
{
	if (!source || !out)
		return -DER_INVAL;
	memset(out, 0, sizeof(*out));
	struct dg_object_snapshot s = *source;
	s.array                     = 1;
	s.dlen                      = 8;
	s.alen                      = 1;
	s.api_flags                 = 0;
	s.oid.id_pub.hi             = (s.oid.id_pub.hi & ~(255ULL << 56)) | (13ULL << 56);
	int rc                      = 0;
	for (unsigned i = 0; i < 3 && !rc; i++) {
		uint32_t mode               = i ? DG_UPDATE : DG_FETCH;
		s.control                   = i == 2;
		struct dg_object_plan    *p = i == 0   ? &out->binding.fetch
					      : i == 1 ? &out->binding.update
						       : &out->binding.punch;
		struct dg_rebind_offsets *o = i == 0   ? &out->fetch
					      : i == 1 ? &out->update
						       : &out->punch;
		rc                          = dg_object_build(&s, mode, p);
		if (rc)
			break;
		struct encoding w;
		initialize(&w, &s, mode);
		rc = dg_plan_locate(p, encode, &w, &w.request.orw_oid, sizeof(w.request.orw_oid),
				    &o->oid);
		if (!rc)
			rc = dg_plan_locate(p, encode, &w, &w.request.orw_start_shard, 4,
					    &o->start_shard);
	}
	if (!rc)
		rc = dg_query_build(&s, &out->query);
	if (!rc)
		out->binding.writable = 1;
	return rc;
}

struct directory_encoding {
	struct obj_key_enum_v10_in request;
	d_iov_t                    iov;
	uint8_t                    capacity[257], key[255];
};
static void
directory_initialize(struct directory_encoding *w, const struct dg_object_snapshot *s, bool akeys)
{
	memset(w, 0, sizeof(*w));
	struct obj_key_enum_v10_in *r = &w->request;
	r->oei_oid                    = s->oid;
	uuid_copy(r->oei_pool_uuid, s->pool);
	uuid_copy(r->oei_co_hdl, s->coh);
	uuid_copy(r->oei_co_uuid, s->container);
	r->oei_epr.epr_hi = DAOS_EPOCH_MAX;
	r->oei_flags      = ORF_ENUM_WITHOUT_EPR;
	r->oei_map_ver    = s->version;
	r->oei_nr         = 1;
	if (akeys)
		d_iov_set(&r->oei_dkey, w->key, s->dlen);
	/* Native IOV capacity equals transmitted length. Advertise the bounded
	 * name capacity as zero-filled control bytes, just as d_iov_set does for
	 * the CPU inline enumerate path. No application data is copied here. */
	d_iov_set(&w->iov, w->capacity, akeys ? 257 : 255);
	r->oei_sgl.sg_nr   = 1;
	r->oei_sgl.sg_iovs = &w->iov;
}
static int
directory_encode(void *arg, void *out, size_t cap, size_t *used)
{
	struct directory_encoding *w = arg;
	return crt_native_cart_run(CQF_obj_key_enum_v10.crf_proc_in, &w->request, CRT_PROC_ENCODE,
				   out, cap, NULL, NULL, used);
}
static int
directory_build(const struct dg_object_snapshot *s, struct dg_directory_plan *out, bool akeys,
		uint32_t *key_offset)
{
	_Static_assert(sizeof(daos_anchor_t) == DG_DIRECTORY_ANCHOR_SIZE, "GPU anchor ABI");
	if (!s || !out || !s->version)
		return -DER_INVAL;
	memset(out, 0, sizeof(*out));
	struct directory_encoding w;
	directory_initialize(&w, s, akeys);
	struct dg_object_plan *locator;
	D_ALLOC_PTR(locator);
	if (!locator)
		return -DER_NOMEM;
	int rc = dg_plan_init(locator, directory_encode, &w);
	if (!rc)
		rc = dg_plan_locate(locator, directory_encode, &w, &w.request.oei_oid,
				    sizeof(w.request.oei_oid), &out->oid_offset);
	if (!rc)
		rc = dg_plan_locate(locator, directory_encode, &w, &w.request.oei_epr.epr_hi, 8,
				    &out->epoch_offset);
	if (!rc)
		rc = dg_plan_locate(locator, directory_encode, &w,
				    akeys ? &w.request.oei_akey_anchor : &w.request.oei_dkey_anchor,
				    sizeof(daos_anchor_t), &out->anchor_offset);
	if (!rc && akeys)
		rc = dg_plan_locate(locator, directory_encode, &w, w.key, s->dlen, key_offset);
	if (!rc) {
		memcpy(out->bytes, locator->bytes, locator->size);
		out->size    = locator->size;
		out->version = s->version;
		out->opcode  = DAOS_RPC_OPCODE(akeys ? DAOS_OBJ_AKEY_RPC_ENUMERATE
						     : DAOS_OBJ_DKEY_RPC_ENUMERATE,
					      DAOS_OBJ_MODULE, DAOS_OBJ_VERSION);
		out->abi = DG_OBJECT_ABI;
	}
	D_FREE(locator);
	return rc;
}
int
dg_directory_build(const struct dg_object_snapshot *s, struct dg_directory_plan *out)
{
	return directory_build(s, out, false, NULL);
}
int
dg_akey_build(const struct dg_object_snapshot *s, struct dg_akey_plan *out)
{
	if (!s || !out || !s->dlen || s->dlen > 255)
		return -DER_INVAL;
	memset(out, 0, sizeof(*out));
	out->key_length = s->dlen;
	return directory_build(s, &out->request, true, &out->key_offset);
}
int
dg_akey_reference(const struct dg_object_snapshot *s, struct dg_oid id, uint32_t shard,
		  const uint8_t *key, const uint8_t *anchor, uint64_t epoch, void *out, size_t cap,
		  size_t *used)
{
	if (!s || !key || !anchor || !s->dlen || s->dlen > 255)
		return -DER_INVAL;
	struct directory_encoding w;
	directory_initialize(&w, s, true);
	w.request.oei_oid.id_pub   = (daos_obj_id_t){id.lo, id.hi};
	w.request.oei_oid.id_shard = shard;
	w.request.oei_epr.epr_hi   = epoch;
	memcpy(w.key, key, s->dlen);
	memcpy(&w.request.oei_akey_anchor, anchor, sizeof(daos_anchor_t));
	return directory_encode(&w, out, cap, used);
}
int
dg_directory_reference(const struct dg_object_snapshot *s, struct dg_oid id, uint32_t shard,
		       const uint8_t anchor[DG_DIRECTORY_ANCHOR_SIZE], uint64_t epoch, void *out,
		       size_t cap, size_t *used)
{
	if (!s || !anchor)
		return -DER_INVAL;
	struct directory_encoding w;
	directory_initialize(&w, s, false);
	w.request.oei_oid.id_pub   = (daos_obj_id_t){id.lo, id.hi};
	w.request.oei_oid.id_shard = shard;
	w.request.oei_epr.epr_hi   = epoch;
	memcpy(&w.request.oei_dkey_anchor, anchor, sizeof(daos_anchor_t));
	return directory_encode(&w, out, cap, used);
}

/* The CPD subset transmits raw structures. Reject any CPU ABI drift at build
 * time; test_object_schema additionally compares every encoded byte against
 * the real CPD callback, including dispatch and recovery memberships. */
_Static_assert(sizeof(daos_unit_oid_t) == 24, "GPU CPD unit OID ABI");
_Static_assert(offsetof(daos_unit_oid_t, id_shard) == 16 &&
		   offsetof(daos_unit_oid_t, id_layout_ver) == 20,
	       "GPU CPD OID offsets");
_Static_assert(offsetof(struct daos_shard_tgt, st_tgt_id) == 12 &&
		   offsetof(struct daos_shard_tgt, st_tgt_idx) == 16,
	       "GPU CPD target offsets");
_Static_assert(sizeof(struct dtx_epoch) == 24, "GPU CPD epoch ABI");
_Static_assert(sizeof(struct dtx_memberships) == 16, "GPU CPD membership ABI");
_Static_assert(sizeof(struct daos_shard_tgt) == 20, "GPU CPD target ABI");
_Static_assert(sizeof(struct daos_cpd_req_idx) == 16, "GPU CPD dispatch ABI");
_Static_assert(DCSO_UPDATE == 0 && DCSO_READ == 1 && DCSO_PUNCH_OBJ == 2 && DCSO_PUNCH_DKEY == 3 &&
		   DAOS_IOD_ARRAY == 2,
	       "GPU CPD operation ABI");
_Static_assert(DAOS_RPC_OPCODE(DAOS_OBJ_RPC_CPD, DAOS_OBJ_MODULE, DAOS_OBJ_VERSION) == 0x040a0012,
	       "GPU CPD protocol ABI");
int
dg_transaction_build(const struct dg_object_snapshot *s, struct dg_transaction_plan *p)
{
	if (!s || !p || !s->version)
		return -DER_INVAL;
	if (s->oid.id_layout_ver != 2)
		return -DER_NOTSUPPORTED;
#if __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__
	return -DER_NOTSUPPORTED;
#endif
	memset(p, 0, sizeof(*p));
	p->abi     = DG_TRANSACTION_ABI;
	p->version = s->version;
	p->opcode  = DAOS_RPC_OPCODE(DAOS_OBJ_RPC_CPD, DAOS_OBJ_MODULE, DAOS_OBJ_VERSION);
	uuid_copy(p->pool, s->pool);
	uuid_copy(p->coh, s->coh);
	uuid_copy(p->container, s->container);
	return 0;
}

int
dg_xattr_build(const struct dg_object_snapshot *source, struct dg_namespace_plan *out)
{
	if (!source || !out)
		return -DER_INVAL;
	memset(out, 0, sizeof(*out));
	struct dg_object_snapshot s = *source;
	s.array = s.control = 0;
	s.dlen = s.alen = 1;
	for (unsigned i = 0; i < 2; i++) {
		uint32_t mode                = i ? DG_UPDATE : DG_FETCH;
		s.api_flags                  = i ? 0 : DAOS_COND_AKEY_FETCH;
		struct dg_object_plan    *p  = i ? &out->binding.update : &out->binding.fetch;
		struct dg_rebind_offsets *o  = i ? &out->update : &out->fetch;
		int                       rc = dg_object_build(&s, mode, p);
		if (rc)
			return rc;
		struct encoding w;
		initialize(&w, &s, mode);
		rc = dg_plan_locate(p, encode, &w, &w.request.orw_oid, sizeof(w.request.orw_oid),
				    &o->oid);
		if (!rc)
			rc = dg_plan_locate(p, encode, &w, &w.request.orw_start_shard, 4,
					    &o->start_shard);
		if (rc)
			return rc;
	}
	return 0;
}
int
dg_xattr_reference(const struct dg_object_snapshot *source, struct dg_oid oid, uint32_t shard,
		   const uint8_t *dkey, uint32_t dlen, const uint8_t *akey, uint32_t alen,
		   uint64_t epoch, const void *bulk, void *out, size_t cap, size_t *used)
{
	if (!source || !dkey || !akey || !dlen || dlen > 255 || !alen || alen > 257)
		return -DER_INVAL;
	struct dg_object_snapshot s = *source;
	s.oid.id_pub                = (daos_obj_id_t){oid.lo, oid.hi};
	s.oid.id_shard              = shard;
	s.array = s.control = 0;
	s.dlen              = dlen;
	s.alen              = alen;
	s.api_flags         = DAOS_COND_AKEY_FETCH;
	struct encoding w;
	initialize(&w, &s, DG_FETCH);
	memcpy(w.dkey, dkey, dlen);
	memcpy(w.akey, akey, alen);
	memcpy(w.field, bulk, 44);
	w.request.orw_dkey_hash = d_hash_murmur64(dkey, dlen, 5731);
	w.request.orw_epoch     = epoch;
	return encode(&w, out, cap, used);
}
