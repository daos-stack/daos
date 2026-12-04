/*
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef DAOS_GPU_REBIND_CUH
#define DAOS_GPU_REBIND_CUH
#include "dfs.cuh"
#include "layout_types.h"
#include "namespace_types.h"
namespace daos_gpu
{
/* CPU serializers locate each field. Rebind detached manifests only, never
 * ones still referenced by an accepted RPC or a bulk lease. */
DG_HD inline bool
rebind_oid(uint8_t *bytes, uint32_t size, uint32_t offset, dg_oid id, uint32_t shard)
{
	if (!bytes || offset < 8 || offset > size || size - offset < 24)
		return false;
	auto *u = bytes + offset;
	for (unsigned i = 0; i < 8; i++) {
		u[i]     = uint8_t(id.lo >> (8 * i));
		u[8 + i] = uint8_t(id.hi >> (8 * i));
	}
	for (unsigned i = 0; i < 4; i++)
		u[16 + i] = uint8_t(shard >> (8 * i));
	u[20] = 2;
	u[21] = u[22] = u[23] = 0;
	return true;
}
DG_HD inline bool
namespace_rebind_plan(dg_object_plan &p, const dg_rebind_offsets &o, dg_oid id, uint32_t shard,
		      const dg_layout_target &target)
{
	if (!plan_valid(p) || (p.array != 1 && p.array != 2) || o.oid < 8 || o.oid > p.size ||
	    p.size - o.oid < 24 || o.start_shard < 8 || o.start_shard > p.size ||
	    p.size - o.start_shard < 4 || target.rank > 0xffffff || target.tag > 255)
		return false;
	if (o.oid < o.start_shard + 4 && o.start_shard < o.oid + 24)
		return false;
	for (uint32_t i = 0; i < p.patch_count; i++) {
		const auto &v = p.patches[i];
		if ((o.oid < v.offset + v.width && v.offset < o.oid + 24) ||
		    (o.start_shard < v.offset + v.width && v.offset < o.start_shard + 4))
			return false;
	}
	if (!rebind_oid(p.bytes, p.size, o.oid, id, shard))
		return false;
	for (unsigned i = 0; i < 4; i++)
		p.bytes[o.start_shard + i] = uint8_t(shard >> (24 - 8 * i));
	p.rank = target.rank;
	p.tag  = target.tag;
	return true;
}
DG_HD inline bool
rebind_query(dg_query_plan &q, dg_oid id, uint32_t shard, const dg_layout_target &target,
	     const dg_object_binding &binding)
{
	if (q.size > DG_OBJECT_TEMPLATE_SIZE || q.epoch_offset > q.size ||
	    q.size - q.epoch_offset < 8 || q.oid_offset > q.size || q.size - q.oid_offset < 24 ||
	    (q.oid_offset < q.epoch_offset + 8 && q.epoch_offset < q.oid_offset + 24))
		return false;
	if (!rebind_oid(q.bytes, q.size, q.oid_offset, id, shard))
		return false;
	q.rank = target.rank;
	q.tag  = target.tag;
	return query_valid(q, binding);
}
} // namespace daos_gpu
#endif
