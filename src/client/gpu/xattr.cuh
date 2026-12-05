/*
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef DAOS_GPU_XATTR_CUH
#define DAOS_GPU_XATTR_CUH
#include "namespace.cuh"
namespace daos_gpu
{
DG_HD inline uint32_t
xattr_shift(uint32_t offset, uint32_t dk, uint32_t ak, uint32_t dlen, uint32_t alen)
{
	return offset + (offset > dk ? dlen - 1 : 0) + (offset > ak ? alen - 1 : 0);
}
/* Splice native IOV key fields in the CPU-generated one-byte-key prototype.
 * Only bounded control data is copied. Real CPU serializers verify every
 * relocation and length, including maximum 255/257-byte keys. */
DG_HD inline bool
xattr_resize(const dg_object_plan &source, const dg_rebind_offsets &offsets, uint32_t dlen,
	     uint32_t alen, dg_object_plan &out, dg_rebind_offsets &relocated)
{
	if (!plan_valid(source) || source.array || source.dkey_length != 1 ||
	    source.akey_length != 1 || !dlen || dlen > 255 || !alen || alen > DG_XATTR_KEY ||
	    &source == &out)
		return false;
	uint32_t dk = 0, ak = 0;
	for (uint32_t i = 0; i < source.patch_count; i++) {
		if (source.patches[i].kind == DG_DKEY)
			dk = source.patches[i].offset;
		if (source.patches[i].kind == DG_AKEY)
			ak = source.patches[i].offset;
	}
	if (dk < 16 || ak < dk + 9 || source.size + dlen + alen - 2 > DG_OBJECT_TEMPLATE_SIZE)
		return false;
	for (unsigned which = 0; which < 2; which++) {
		uint32_t p = which ? ak : dk;
		for (unsigned b = 0; b < 8; b++)
			if (source.bytes[p - 8 + b] != (b == 7 ? 1 : 0))
				return false;
	}
	out             = source;
	out.dkey_length = dlen;
	out.akey_length = alen;
	out.size        = source.size + dlen + alen - 2;
	uint32_t n      = 0;
	for (uint32_t i = 0; i < source.size; i++) {
		uint32_t width = i == dk ? dlen : i == ak ? alen : 1;
		for (uint32_t b = 0; b < width; b++)
			out.bytes[n++] = (i == dk || i == ak) ? 0 : source.bytes[i];
	}
	for (uint32_t i = 0; i < out.patch_count; i++) {
		auto &p  = out.patches[i];
		p.offset = xattr_shift(p.offset, dk, ak, dlen, alen);
		if (p.kind == DG_DKEY || p.kind == DG_AKEY) {
			p.width = p.kind == DG_DKEY ? dlen : alen;
			crt_gpu::codec length(out.bytes + p.offset - 8, 8, false);
			length.integer(p.width, 8);
		}
	}
	relocated = {xattr_shift(offsets.oid, dk, ak, dlen, alen),
		     xattr_shift(offsets.start_shard, dk, ak, dlen, alen)};
	return plan_valid(out);
}
DG_HD inline status
xattr_fetch_start(namespace_engine &e)
{
	auto &s = *e.renaming;
	if (!e.xattr_plan || s.value_index >= s.xattrs.count)
		return status::invalid;
	const auto       &attr = s.xattrs.entries[s.value_index];
	dg_rebind_offsets fetch{}, update{};
	const auto       &source = *e.xattr_plan;
	if (!xattr_resize(source.binding.fetch, source.fetch, e.active->req.dkey_length,
			  attr.key_length, e.binding.fetch, fetch) ||
	    !xattr_resize(source.binding.update, source.update, e.active->req.dkey_length,
			  attr.key_length, e.binding.update, update) ||
	    !namespace_rebind_plan(e.binding.fetch, fetch, s.source_parent, s.source_shard,
				   e.map->targets[s.source_target]) ||
	    !namespace_rebind_plan(e.binding.update, update, s.source_parent, s.source_shard,
				   e.map->targets[s.source_target]))
		return status::invalid;
	e.binding.punch    = {};
	e.binding.writable = 0;
	auto &base         = *e.object;
	base.bindings      = &e.binding;
	base.binding_count = 1;
	base.rpc           = e.sessions[s.source_target].requests;
	if (!object_engine_valid(base) || e.buffer >= base.rpc->bulk->region_count)
		return status::invalid;
	const auto &region = base.rpc->bulk->regions[e.buffer];
	if (!region.address || region.length < DG_XATTR_BUFFER_SIZE || (region.access & 3) != 3)
		return status::invalid;
	request child{};
	child.operation     = opcode::fetch;
	child.length        = DG_XATTR_VALUE;
	child.buffer        = e.buffer;
	child.buffer_offset = DG_XATTR_BUFFER_OFFSET + uint64_t(s.value_index) * DG_XATTR_VALUE;
	child.dkey_length   = e.active->req.dkey_length;
	child.akey_length   = attr.key_length;
	child.epoch         = e.removal->transaction.epoch;
	for (uint32_t i = 0; i < child.dkey_length; i++)
		child.dkey[i] = e.active->req.dkey[i];
	for (uint32_t i = 0; i < child.akey_length; i++)
		child.akey[i] = attr.key[i];
	return submit(*base.queue, 0, child, s.child) == status::ok ? status::ok : status::protocol;
}
} // namespace daos_gpu
#endif
