/*
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define D_LOGFAC DD_FAC(object)
#include <daos/common.h>
#include "../../../object/gpu/schema.h"
#include "../../../object/obj_rpc.h"
#include "../../../cart/native/cart_proc.h"
#include "schema_fixture.h"
int
dg_schema_fixture(uint32_t dk, uint32_t ak, struct dg_object_binding *binding, void **out)
{
	struct dg_object_snapshot *s = calloc(1, sizeof(*s));
	if (!s)
		return -DER_NOMEM;
	s->oid.id_pub.lo     = 123;
	s->oid.id_pub.hi     = 456;
	s->oid.id_layout_ver = 1;
	for (unsigned i = 0; i < 16; i++) {
		s->pool[i]      = i + 1;
		s->coh[i]       = i + 17;
		s->container[i] = i + 33;
	}
	s->version = 19;
	s->rank    = 7;
	s->tag     = 3;
	s->dlen    = dk;
	s->alen    = ak;
	memset(binding, 0, sizeof(*binding));
	binding->writable = 1;
	int rc            = dg_object_build(s, DG_FETCH, &binding->fetch);
	if (!rc)
		rc = dg_object_build(s, DG_UPDATE, &binding->update);
	if (rc) {
		free(s);
		return rc;
	}
	*out = s;
	return 0;
}
void
dg_schema_fixture_free(void *p)
{
	free(p);
}
int
dg_schema_reference(void *p, uint32_t mode, const void *dk, const void *ak, uint64_t bytes,
		    uint64_t stamp, const uint8_t uuid[16], const void *field, void *out,
		    size_t cap, size_t *used)
{
	return dg_object_reference(p, mode, dk, ak, bytes, stamp, uuid, field, 44, out, cap, used);
}
int
dg_schema_reply(uint32_t mode, int32_t rc, uint32_t version, uint64_t epoch, uint64_t bytes,
		void *out, size_t capacity, size_t *used)
{
	struct obj_rw_v10_out reply = {0};
	uint64_t              sizes = bytes, data = bytes;
	uint32_t              nrs = bytes ? 1 : 0;
	reply.orw_ret             = rc;
	reply.orw_map_version     = version;
	reply.orw_epoch           = epoch;
	if (mode == DG_FETCH) {
		reply.orw_iod_sizes.ca_count   = 1;
		reply.orw_iod_sizes.ca_arrays  = &sizes;
		reply.orw_data_sizes.ca_count  = 1;
		reply.orw_data_sizes.ca_arrays = &data;
		reply.orw_nrs.ca_count         = 1;
		reply.orw_nrs.ca_arrays        = &nrs;
	}
	return crt_native_cart_run(CQF_obj_rw_v10.crf_proc_out, &reply, CRT_PROC_ENCODE, out,
				   capacity, NULL, NULL, used);
}
int
dg_schema_array_fixture(struct dg_object_binding *binding, struct dg_query_plan *query, void **out)
{
	int rc = dg_schema_fixture(8, 1, binding, out);
	if (rc)
		return rc;
	struct dg_object_snapshot *s = *out;
	s->array                     = 1;
	rc                           = dg_object_build(s, DG_FETCH, &binding->fetch);
	if (!rc)
		rc = dg_object_build(s, DG_UPDATE, &binding->update);
	if (!rc) {
		s->control = 1;
		rc         = dg_object_build(s, DG_UPDATE, &binding->punch);
		s->control = 0;
	}
	if (!rc)
		rc = dg_query_build(s, query);
	if (rc) {
		dg_schema_fixture_free(*out);
		*out = NULL;
	}
	return rc;
}
int
dg_schema_array_reference(void *p, uint32_t mode, uint64_t key, uint64_t offset, uint64_t length,
			  uint64_t epoch, uint64_t stamp, const uint8_t uuid[16], const void *bulk,
			  void *out, size_t capacity, size_t *used)
{
	return dg_array_reference(p, mode, key, offset, length, epoch, stamp, uuid, bulk, out,
				  capacity, used);
}
int
dg_schema_query_reply(int32_t rc, uint32_t version, uint64_t epoch, uint64_t key, uint64_t offset,
		      uint64_t length, void *out, size_t capacity, size_t *used)
{
	struct obj_query_key_v10_out q = {0};
	q.okqo_ret                     = rc;
	q.okqo_map_version             = version;
	q.okqo_epoch                   = epoch;
	q.okqo_max_epoch               = epoch - 1;
	if (key)
		d_iov_set(&q.okqo_dkey, &key, 8);
	q.okqo_recx.rx_idx = offset;
	q.okqo_recx.rx_nr  = length;
	return crt_native_cart_run(CQF_obj_query_key_v10.crf_proc_out, &q, CRT_PROC_ENCODE, out,
				   capacity, NULL, NULL, used);
}

uint32_t
dg_schema_group(uint64_t hash, uint32_t count)
{
	return d_hash_jump(hash, count);
}

int
dg_schema_namespace(uint32_t length, struct dg_namespace_plan *p, void **out)
{
	struct dg_object_binding *binding;
	D_ALLOC_PTR(binding);
	if (!binding)
		return -DER_NOMEM;
	int rc = dg_schema_fixture(length, 9, binding, out);
	D_FREE(binding);
	if (rc)
		return rc;
	struct dg_object_snapshot *s = *out;
	s->array                     = 2;
	s->oid.id_layout_ver         = 2;
	rc                           = dg_namespace_build(s, p);
	if (rc) {
		free(s);
		*out = NULL;
	}
	return rc;
}
int
dg_schema_namespace_reference(void *p, uint32_t mode, struct dg_oid id, uint32_t shard,
			      const void *name, uint64_t stamp, const uint8_t uuid[16],
			      const void *bulk, void *out, size_t cap, size_t *used)
{
	return dg_namespace_reference(p, mode, id, shard, name, stamp, uuid, bulk, out, cap, used);
}

int
dg_schema_file(struct dg_file_plan *p, void **out)
{
	struct dg_object_binding *binding;
	struct dg_query_plan      query;
	D_ALLOC_PTR(binding);
	if (!binding)
		return -DER_NOMEM;
	int rc = dg_schema_array_fixture(binding, &query, out);
	D_FREE(binding);
	if (rc)
		return rc;
	struct dg_object_snapshot *s = *out;
	s->oid.id_layout_ver         = 2;
	rc                           = dg_file_build(s, p);
	if (rc) {
		free(s);
		*out = NULL;
	}
	return rc;
}
int
dg_schema_file_reference(void *p, uint32_t mode, struct dg_oid id, uint32_t shard, uint64_t key,
			 uint64_t offset, uint64_t length, uint64_t epoch, uint64_t stamp,
			 const uint8_t uuid[16], const void *bulk, void *out, size_t cap,
			 size_t *used)
{
	struct dg_object_snapshot s = *(struct dg_object_snapshot *)p;
	s.oid.id_pub                = (daos_obj_id_t){id.lo, id.hi};
	s.oid.id_shard              = shard;
	return dg_array_reference(&s, mode, key, offset, length, epoch, stamp, uuid, bulk, out, cap,
				  used);
}
int
dg_schema_file_query(void *p, struct dg_oid id, uint32_t shard, struct dg_query_plan *out)
{
	struct dg_object_snapshot s = *(struct dg_object_snapshot *)p;
	s.oid.id_pub                = (daos_obj_id_t){id.lo, id.hi};
	s.oid.id_shard              = shard;
	return dg_query_build(&s, out);
}

int
dg_schema_directory(struct dg_directory_plan *p, void **out)
{
	struct dg_object_binding *binding;
	D_ALLOC_PTR(binding);
	if (!binding)
		return -DER_NOMEM;
	int rc = dg_schema_fixture(1, 1, binding, out);
	D_FREE(binding);
	if (rc)
		return rc;
	struct dg_object_snapshot *s = *out;
	s->oid.id_layout_ver         = 2;
	rc                           = dg_directory_build(s, p);
	if (rc) {
		free(s);
		*out = NULL;
	}
	return rc;
}
int
dg_schema_directory_reference(void *p, struct dg_oid id, uint32_t shard, const uint8_t *anchor,
			      void *out, size_t cap, size_t *used)
{
	return dg_directory_reference(p, id, shard, anchor, out, cap, used);
}
int
dg_schema_directory_reply(int32_t rc, uint32_t version, uint64_t epoch, const uint8_t *anchor,
			  const char *name, uint32_t length, void *out, size_t cap, size_t *used)
{
	struct obj_key_enum_v10_out r  = {0};
	daos_key_desc_t             kd = {0};
	d_iov_t                     iov;
	r.oeo_ret         = rc;
	r.oeo_map_version = version;
	r.oeo_epoch       = epoch;
	r.oeo_num         = name ? 1 : 0;
	r.oeo_size        = length;
	memcpy(&r.oeo_dkey_anchor, anchor, sizeof(daos_anchor_t));
	kd.kd_key_len       = length;
	r.oeo_kds.ca_count  = r.oeo_num;
	r.oeo_kds.ca_arrays = name ? &kd : NULL;
	d_iov_set(&iov, (void *)name, length);
	r.oeo_sgl.sg_nr     = 1;
	r.oeo_sgl.sg_nr_out = name ? 1 : 0;
	r.oeo_sgl.sg_iovs   = &iov;
	return crt_native_cart_run(CQF_obj_key_enum_v10.crf_proc_out, &r, CRT_PROC_ENCODE, out, cap,
				   NULL, NULL, used);
}
