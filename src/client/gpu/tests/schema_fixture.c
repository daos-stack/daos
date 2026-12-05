/*
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define D_LOGFAC DD_FAC(object)
#include <daos/common.h>
#include "../../../object/gpu/schema.h"
#include "../../../object/obj_rpc.h"
#include "../../../object/obj_internal.h"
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
	return dg_directory_reference(p, id, shard, anchor, UINT64_MAX, out, cap, used);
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

/* Build a real CPU CPD request with detached OIDs. The callback, not the GPU
 * codec, decides every scalar, raw struct, IOD and SGL wire representation. */
int
dg_schema_transaction_plan(struct dg_transaction_plan *p)
{
	struct dg_object_snapshot s = {0};
	s.version                   = 19;
	s.oid.id_layout_ver         = 2;
	for (unsigned i = 0; i < 16; i++) {
		s.pool[i]      = i + 1;
		s.coh[i]       = i + 17;
		s.container[i] = i + 33;
	}
	return dg_transaction_build(&s, p);
}
int
dg_schema_transaction(const struct dg_transaction_plan *p, const struct dg_transaction *t,
		      void *output, size_t capacity, size_t *used)
{
	struct work {
		struct obj_cpd_in        request;
		struct daos_cpd_sg       scatter[4];
		struct daos_cpd_sub_head head;
		struct daos_cpd_sub_req  ops[DG_TRANSACTION_OPS];
		struct dc_object         objects[DG_TRANSACTION_OPS];
		struct daos_cpd_disp_ent dispatch[DG_TRANSACTION_TARGETS];
		struct daos_cpd_req_idx  indices[DG_TRANSACTION_TARGETS][DG_TRANSACTION_OPS];
		struct daos_shard_tgt    targets[DG_TRANSACTION_TARGETS];
		daos_iod_t               iods[DG_TRANSACTION_OPS];
		daos_recx_t              recxs[DG_TRANSACTION_OPS];
		d_sg_list_t              sgls[DG_TRANSACTION_OPS];
		d_iov_t                  iovs[DG_TRANSACTION_OPS];
		_Alignas(8) uint8_t membership[16 + DG_TRANSACTION_TARGETS * 20];
		uint8_t encoded[512 * 1024];
	};
	if (!p || !t || !output || !used || !t->target_count ||
	    t->target_count > DG_TRANSACTION_TARGETS || !t->op_count ||
	    t->op_count > DG_TRANSACTION_OPS)
		return -DER_INVAL;
	struct work *w = calloc(1, sizeof(*w));
	if (!w)
		return -DER_NOMEM;
	struct obj_cpd_in *r = &w->request;
	uuid_copy(r->oci_pool_uuid, p->pool);
	uuid_copy(r->oci_co_hdl, p->coh);
	uuid_copy(r->oci_co_uuid, p->container);
	r->oci_map_ver = p->version;
	r->oci_flags   = ORF_LEADER | ORF_DTX_SYNC;
	uuid_copy(w->head.dcsh_xid.dti_uuid, t->uuid);
	w->head.dcsh_xid.dti_hlc                = t->stamp;
	w->head.dcsh_epoch.oe_value             = t->epoch;
	w->head.dcsh_epoch.oe_first             = t->epoch;
	struct dtx_memberships *m               = (void *)w->membership;
	w->head.dcsh_mbs                        = m;
	m->dm_tgt_cnt                           = t->target_count;
	uint32_t counts[DG_TRANSACTION_TARGETS] = {0};
	uint32_t writes[DG_TRANSACTION_TARGETS] = {0};
	bool     have_leader                    = false;
	for (uint32_t i = 0; i < t->op_count; i++) {
		const struct dg_transaction_op *o = &t->ops[i];
		if (o->target >= t->target_count || o->name_length > 255) {
			free(w);
			return -DER_INVAL;
		}
		struct daos_cpd_sub_req *s = &w->ops[i];
		s->dcsr_opc                = o->kind == DG_TX_READ_DKEY      ? DCSO_READ
					     : o->kind == DG_TX_XATTR_UPDATE ? DCSO_UPDATE
									     : o->kind;
		s->dcsr_oid.id_pub.lo      = o->oid.lo;
		s->dcsr_oid.id_pub.hi      = o->oid.hi;
		s->dcsr_oid.id_shard       = o->shard;
		s->dcsr_oid.id_layout_ver  = 2;
		if (!have_leader && (o->kind != DG_TX_READ && o->kind != DG_TX_READ_DKEY)) {
			w->head.dcsh_leader_oid = s->dcsr_oid;
			have_leader             = true;
		}
		d_iov_set(&s->dcsr_dkey, (void *)o->name, o->name_length);
		s->dcsr_dkey_hash =
		    o->name_length ? d_hash_murmur64(o->name, o->name_length, 5731) : 0;
		if (o->kind == DG_TX_INODE_UPDATE || o->kind == DG_TX_XATTR_UPDATE ||
		    (o->kind == DG_TX_READ && o->name_length)) {
			s->dcsr_nr       = 1;
			daos_iod_t *iod  = &w->iods[i];
			bool        attr = o->kind == DG_TX_XATTR_UPDATE;
			d_iov_set(&iod->iod_name, attr ? (void *)o->akey : "DFS_INODE",
				  attr ? o->akey_length : 9);
			iod->iod_type     = attr ? DAOS_IOD_SINGLE : DAOS_IOD_ARRAY;
			iod->iod_size     = attr ? o->value_length : 1;
			iod->iod_nr       = 1;
			iod->iod_recxs    = attr ? NULL : &w->recxs[i];
			w->recxs[i].rx_nr = 88;
			if (o->kind == DG_TX_READ)
				s->dcsr_read.dcr_iods = iod;
			else {
				s->dcsr_update.dcu_iod_array.oia_iod_nr = 1;
				s->dcsr_update.dcu_iod_array.oia_iods   = iod;
				s->dcsr_update.dcu_start_shard          = o->shard;
				s->dcsr_update.dcu_sgls                 = &w->sgls[i];
				w->sgls[i].sg_nr                        = 1;
				w->sgls[i].sg_nr_out = attr && !o->value_length ? 0 : 1;
				w->sgls[i].sg_iovs   = &w->iovs[i];
				d_iov_set(&w->iovs[i],
					  attr ? (o->value_length
						      ? (void *)(t->values + o->value_offset)
						      : NULL)
					       : (void *)o->inode,
					  attr ? o->value_length : 88);
			}
		}
		struct daos_cpd_req_idx *idx = &w->indices[o->target][counts[o->target]++];
		idx->dcri_shard_off = idx->dcri_shard_id = o->shard;
		idx->dcri_req_idx                        = i;
		writes[o->target] += (o->kind != DG_TX_READ && o->kind != DG_TX_READ_DKEY);
		w->objects[i].cob_md.omd_id      = (daos_obj_id_t){o->oid.lo, o->oid.hi};
		w->objects[i].cob_layout_version = 2;
		s->dcsr_obj                      = &w->objects[i];
	}
	for (uint32_t i = 0; i < t->target_count; i++)
		m->dm_grp_cnt += !!writes[i];
	m->dm_flags     = DMF_CONTAIN_LEADER | (m->dm_grp_cnt == 1 ? DMF_SRDG_REP : 0);
	m->dm_data_size = t->target_count * sizeof(struct dtx_daos_target);
	for (uint32_t i = 0; i < t->target_count; i++) {
		m->dm_tgts[i].ddt_id          = t->targets[i].id;
		m->dm_tgts[i].ddt_flags       = writes[i] ? 0 : DTF_RDONLY;
		w->dispatch[i].dcde_write_cnt = writes[i];
		w->dispatch[i].dcde_read_cnt  = counts[i] - writes[i];
		w->dispatch[i].dcde_reqs      = w->indices[i];
		w->targets[i].st_rank         = t->targets[i].rank;
		w->targets[i].st_tgt_id       = t->targets[i].id;
		w->targets[i].st_tgt_idx      = t->targets[i].tag;
	}
	if (m->dm_grp_cnt > 1)
		for (uint32_t i = 0; i < t->target_count; i++)
			if (writes[i]) {
				struct dtx_redundancy_group *g =
				    (void *)(m->dm_data + m->dm_data_size);
				g->drg_tgt_cnt = g->drg_redundancy = 1;
				g->drg_ids[0]                      = t->targets[i].id;
				m->dm_data_size += sizeof(*g) + sizeof(uint32_t);
			}
	w->scatter[0] =
	    (struct daos_cpd_sg){.dcs_type = DCST_HEAD, .dcs_nr = 1, .dcs_buf = &w->head};
	w->scatter[1] = (struct daos_cpd_sg){
	    .dcs_type = DCST_REQ_CLI, .dcs_nr = t->op_count, .dcs_buf = w->ops};
	w->scatter[2] = (struct daos_cpd_sg){
	    .dcs_type = DCST_ENT, .dcs_nr = t->target_count, .dcs_buf = w->dispatch};
	w->scatter[3] = (struct daos_cpd_sg){
	    .dcs_type = DCST_TGT, .dcs_nr = t->target_count, .dcs_buf = w->targets};
	r->oci_sub_heads.ca_count = r->oci_sub_reqs.ca_count = 1;
	r->oci_disp_ents.ca_count = r->oci_disp_tgts.ca_count = 1;
	r->oci_sub_heads.ca_arrays                            = &w->scatter[0];
	r->oci_sub_reqs.ca_arrays                             = &w->scatter[1];
	r->oci_disp_ents.ca_arrays                            = &w->scatter[2];
	r->oci_disp_tgts.ca_arrays                            = &w->scatter[3];
	size_t bytes                                          = 0;
	int    rc = crt_native_cart_run(CQF_obj_cpd.crf_proc_in, r, CRT_PROC_ENCODE, w->encoded,
					sizeof(w->encoded), NULL, NULL, &bytes);
	if (!rc && bytes > capacity)
		rc = -DER_TRUNC;
	if (!rc) {
		memcpy(output, w->encoded, bytes);
		*used = bytes;
	}
	free(w);
	return rc;
}
int
dg_schema_transaction_reply(int32_t rc, uint32_t version, uint64_t epoch, int32_t sub,
			    unsigned count, void *output, size_t capacity, size_t *used)
{
	struct obj_cpd_out r      = {0};
	r.oco_ret                 = rc;
	r.oco_map_version         = version;
	r.oco_sub_epochs.ca_count = r.oco_sub_rets.ca_count = count;
	r.oco_sub_epochs.ca_arrays                          = &epoch;
	r.oco_sub_rets.ca_arrays                            = &sub;
	if (count > 1)
		return -DER_INVAL;
	return crt_native_cart_run(CQF_obj_cpd.crf_proc_out, &r, CRT_PROC_ENCODE, output, capacity,
				   NULL, NULL, used);
}

int
dg_schema_directory_epoch_reference(void *p, struct dg_oid id, uint32_t shard,
				    const uint8_t *anchor, uint64_t epoch, void *out, size_t cap,
				    size_t *used)
{
	return dg_directory_reference(p, id, shard, anchor, epoch, out, cap, used);
}
int
dg_schema_akey(uint32_t length, struct dg_akey_plan *out, void **fixture)
{
	struct dg_directory_plan directory;
	int                      rc = dg_schema_directory(&directory, fixture);
	if (rc)
		return rc;
	struct dg_object_snapshot *s = *fixture;
	s->dlen                      = length;
	rc                           = dg_akey_build(s, out);
	if (rc) {
		dg_schema_fixture_free(*fixture);
		*fixture = NULL;
	}
	return rc;
}
int
dg_schema_akey_reference(void *fixture, struct dg_oid oid, uint32_t shard, const uint8_t *key,
			 const uint8_t *anchor, uint64_t epoch, void *out, size_t cap, size_t *used)
{
	return dg_akey_reference(fixture, oid, shard, key, anchor, epoch, out, cap, used);
}
int
dg_schema_akey_reply(const char *key, uint32_t length, const uint8_t *anchor, void *out, size_t cap,
		     size_t *used)
{
	struct obj_key_enum_v10_out r  = {0};
	daos_key_desc_t             kd = {0};
	d_iov_t                     iov;
	r.oeo_map_version = 19;
	r.oeo_epoch       = 1234567;
	r.oeo_num         = key ? 1 : 0;
	r.oeo_size        = length;
	memcpy(&r.oeo_akey_anchor, anchor, sizeof(daos_anchor_t));
	kd.kd_key_len       = length;
	r.oeo_kds.ca_count  = r.oeo_num;
	r.oeo_kds.ca_arrays = key ? &kd : NULL;
	d_iov_set(&iov, (void *)key, length);
	r.oeo_sgl.sg_nr     = 1;
	r.oeo_sgl.sg_nr_out = key ? 1 : 0;
	r.oeo_sgl.sg_iovs   = &iov;
	return crt_native_cart_run(CQF_obj_key_enum_v10.crf_proc_out, &r, CRT_PROC_ENCODE, out, cap,
				   NULL, NULL, used);
}

int
dg_schema_xattr(struct dg_namespace_plan *plan, void **fixture)
{
	int rc = dg_schema_namespace(1, plan, fixture);
	if (!rc)
		rc = dg_xattr_build(*fixture, plan);
	if (rc && *fixture) {
		dg_schema_fixture_free(*fixture);
		*fixture = NULL;
	}
	return rc;
}
int
dg_schema_xattr_reference(void *fixture, struct dg_oid oid, uint32_t shard, const uint8_t *dk,
			  uint32_t dl, const uint8_t *ak, uint32_t al, uint64_t epoch,
			  const void *bulk, void *out, size_t cap, size_t *used)
{
	return dg_xattr_reference(fixture, oid, shard, dk, dl, ak, al, epoch, bulk, out, cap, used);
}
