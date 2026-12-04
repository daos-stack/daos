/*
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef DAOS_GPU_METADATA_CUH
#define DAOS_GPU_METADATA_CUH
#include "namespace.cuh"
namespace daos_gpu
{
/* Mutation dispatchers share this detached topology check and read-only inode
 * fetch. Callers validate names/permissions and retain the child ticket through
 * completion. The removal workspace supplies scratch layout storage only. */
DG_HD inline bool
namespace_mutation_map_valid(const namespace_engine &e)
{
	if (!e.sessions || !layout_valid(*e.map))
		return false;
	for (uint32_t i = 0; i < e.map->target_count; i++) {
		if (!e.sessions[i].requests)
			return false;
		for (uint32_t j = 0; j < i; j++)
			if (e.map->targets[i].id == e.map->targets[j].id ||
			    (e.map->targets[i].rank == e.map->targets[j].rank &&
			     e.map->targets[i].tag == e.map->targets[j].tag))
				return false;
	}
	return true;
}
DG_HD inline status
namespace_entry_fetch(namespace_engine &e, dg_oid parent, const uint8_t *name, uint32_t length,
		      uint64_t epoch, ticket &out, uint32_t &shard, uint32_t &target)
{
	if (!name || !length || length > 255 || !e.removal)
		return status::invalid;
	auto &scratch = *e.removal;
	auto  rc = layout_place(*e.map, parent, e.map->version, scratch.layout, DG_LAYOUT_TARGETS,
				scratch.shards);
	if (rc != status::ok)
		return rc;
	shard         = placement_group(object_hash(name, length), scratch.shards);
	target        = scratch.layout[shard];
	const auto &p = e.templates[length - 1];
	e.binding     = p.binding;
	if (!namespace_rebind_plan(e.binding.fetch, p.fetch, parent, shard,
				   e.map->targets[target]) ||
	    !namespace_rebind_plan(e.binding.update, p.update, parent, shard,
				   e.map->targets[target]))
		return status::invalid;
	auto &base         = *e.object;
	base.bindings      = &e.binding;
	base.binding_count = 1;
	base.rpc           = e.sessions[target].requests;
	if (!object_engine_valid(base) || e.buffer >= base.rpc->bulk->region_count)
		return status::invalid;
	const auto &region = base.rpc->bulk->regions[e.buffer];
	if (!region.address || region.length < namespace_inode_size || (region.access & 3) != 3)
		return status::invalid;
	auto *bytes = reinterpret_cast<uint8_t *>(uintptr_t(region.address));
	for (unsigned i = 0; i < namespace_inode_size; i++)
		bytes[i] = 0;
	request child{};
	child.operation   = opcode::fetch;
	child.length      = namespace_inode_size;
	child.buffer      = e.buffer;
	child.dkey_length = length;
	child.akey_length = 9;
	child.epoch       = epoch;
	for (uint32_t i = 0; i < length; i++)
		child.dkey[i] = name[i];
	const char key[] = "DFS_INODE";
	for (unsigned i = 0; i < 9; i++)
		child.akey[i] = uint8_t(key[i]);
	return submit(*base.queue, 0, child, out) == status::ok ? status::ok : status::protocol;
}
} // namespace daos_gpu
#endif
