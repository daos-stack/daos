/*
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef DAOS_GPU_NAMESPACE_FILE_CUH
#define DAOS_GPU_NAMESPACE_FILE_CUH
#include "rebind.cuh"
#include "layout.cuh"
namespace daos_gpu
{
struct namespace_route {
	crt_gpu::rpc *requests;
};
/* One active logical operation per namespace owner. All per-shard manifests
 * live here until that operation drains. The child object queue/call slots
 * are shared with namespace metadata requests, never used simultaneously. */
struct namespace_files {
	dg_object_binding    bindings[DG_MAX_SHARDS]{};
	dg_query_plan        queries[DG_MAX_SHARDS]{};
	object_engine        engines[DG_MAX_SHARDS]{};
	object_engine       *shards[DG_MAX_SHARDS]{};
	dfs_engine           dispatcher{};
	slot                 request_slot{};
	lane                 request_lane{};
	context              queue{};
	dg_oid               bound_oid{};
	uint64_t             bound_chunk   = 0;
	uint32_t             bound_version = 0, bound_count = 0, bound_scratch = 0;
	bool                 bound_writable = false, bound_valid = false;
	const dg_file_plan  *bound_plan     = nullptr;
	const dg_layout_map *bound_map      = nullptr;
	namespace_route     *bound_sessions = nullptr;
};
DG_HD inline bool
namespace_file_operation(opcode op)
{
	return op == opcode::read || op == opcode::write || op == opcode::stat ||
	       op == opcode::sync || op == opcode::truncate || op == opcode::punch;
}
DG_HD inline status
namespace_file_prepare(namespace_files &f, const dg_file_plan &source, const dg_layout_map &map,
		       dg_oid oid, uint64_t chunk, bool writable, uint32_t scratch,
		       object_engine &base, namespace_route *sessions)
{
	if (!chunk || (oid.hi >> 56) != 13 || !sessions)
		return status::unsupported;
	if (source.binding.fetch.map_version != map.version ||
	    source.query.map_version != map.version)
		return status::recovery;
	if (f.dispatcher.active || f.dispatcher.phase != dfs_phase::idle || base.pending)
		return status::busy;
	for (uint32_t i = 0; i < base.rpc->depth; i++)
		if (base.calls[i].request_slot)
			return status::busy;
	bool cached = f.bound_valid && f.bound_oid.lo == oid.lo && f.bound_oid.hi == oid.hi &&
		      f.bound_version == map.version && f.bound_chunk == chunk &&
		      f.bound_writable == writable && f.bound_scratch == scratch &&
		      f.bound_plan == &source && f.bound_map == &map &&
		      f.bound_sessions == sessions;
	uint32_t count = f.bound_count;
	if (!cached) {
		f.bound_valid = false;
		uint32_t layout[DG_LAYOUT_TARGETS]{};
		auto     rc = layout_place(map, oid, map.version, layout, DG_LAYOUT_TARGETS, count);
		if (rc != status::ok)
			return rc;
		if (count > DG_MAX_SHARDS)
			return status::unsupported;
		for (uint32_t i = 0; i < count; i++) {
			auto target   = layout[i];
			f.bindings[i] = source.binding;
			auto &b       = f.bindings[i];
			b.writable    = writable;
			if (!namespace_rebind_plan(b.fetch, source.fetch, oid, i,
						   map.targets[target]) ||
			    !namespace_rebind_plan(b.update, source.update, oid, i,
						   map.targets[target]) ||
			    !namespace_rebind_plan(b.punch, source.punch, oid, i,
						   map.targets[target]))
				return status::invalid;
			f.queries[i] = source.query;
			if (!rebind_query(f.queries[i], oid, i, map.targets[target], b))
				return status::invalid;
			auto &e         = f.engines[i];
			e               = base;
			e.rpc           = sessions[target].requests;
			e.bindings      = &b;
			e.binding_count = 1;
			e.pending       = nullptr;
			e.fault         = status::ok;
			e.lane_cursor   = 0;
			f.shards[i]     = &e;
		}
	}
	f.dispatcher     = dfs_engine{};
	auto &d          = f.dispatcher;
	d.queue          = &f.queue;
	d.objects        = &f.engines[0];
	d.query          = &f.queries[0];
	d.chunk_size     = chunk;
	d.readable       = 1;
	d.writable       = writable;
	d.shards         = f.shards;
	d.queries        = f.queries;
	d.shard_count    = count;
	d.scratch_buffer = scratch;
	if (!cached && !dfs_valid(d))
		return status::invalid;
	f.bound_oid      = oid;
	f.bound_version  = map.version;
	f.bound_chunk    = chunk;
	f.bound_writable = writable;
	f.bound_scratch  = scratch;
	f.bound_count    = count;
	f.bound_plan     = &source;
	f.bound_map      = &map;
	f.bound_sessions = sessions;
	f.bound_valid    = true;
	return status::ok;
}
} // namespace daos_gpu
#endif
