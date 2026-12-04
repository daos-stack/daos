/*
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef DAOS_GPU_REMOVE_CUH
#define DAOS_GPU_REMOVE_CUH
#include "namespace.cuh"
namespace daos_gpu
{
DG_HD inline bool
remove_same_oid(dg_oid a, dg_oid b)
{
	return a.lo == b.lo && a.hi == b.hi;
}
DG_HD inline status
remove_halt(namespace_engine &e, status reason)
{
	store(e.queue->accepting, 0);
	return object_fail(*e.object, reason);
}
DG_HD inline status
remove_finish(namespace_engine &e, result r)
{
	bool recover = (r.flags & needs_recovery) != 0;
	auto rc      = namespace_complete(e, r);
	if (rc != status::ok)
		return rc;
	return recover ? remove_halt(e, status::recovery) : status::ok;
}
DG_HD inline status
namespace_remove_start(namespace_engine &e, namespace_handle &parent, uint64_t timer)
{
	(void)timer;
	const auto &q = e.active->req;
	if (!e.removal || !e.transaction_plan || !e.directory_plan)
		return namespace_complete(e, {status::unsupported, 0, 0});
	if (!e.writable)
		return namespace_complete(e, {status::backend, -1001, 0});
	if ((parent.inode.mode & 0170000) != 0040000)
		return namespace_complete(e, {status::not_directory, 0, 0});
	if (!q.dkey_length || q.dkey_length > 255 || q.length)
		return namespace_complete(e, {status::invalid, 0, 0});
	for (uint32_t i = 0; i < q.dkey_length; i++)
		if (!q.dkey[i] || q.dkey[i] == '/')
			return namespace_complete(e, {status::invalid, 0, 0});
	if ((q.dkey_length == 1 && q.dkey[0] == '.') ||
	    (q.dkey_length == 2 && q.dkey[0] == '.' && q.dkey[1] == '.'))
		return namespace_complete(e, {status::invalid, 0, 0});
	if (!layout_valid(*e.map) || !directory_plan_valid(*e.directory_plan) ||
	    e.transaction_plan->abi != DG_TRANSACTION_ABI)
		return namespace_complete(e, {status::invalid, 0, 0});
	if (e.transaction_plan->version != e.map->version ||
	    e.directory_plan->version != e.map->version)
		return remove_finish(e, {status::recovery, 0, 0, needs_recovery});
	// Endpoint indices are placement-local. CPD recovery needs global IDs.
	for (uint32_t i = 0; i < e.map->target_count; i++) {
		if (!e.sessions[i].requests)
			return namespace_complete(e, {status::invalid, 0, 0});
		for (uint32_t j = 0; j < i; j++)
			if (e.map->targets[i].id == e.map->targets[j].id ||
			    (e.map->targets[i].rank == e.map->targets[j].rank &&
			     e.map->targets[i].tag == e.map->targets[j].tag))
				return namespace_complete(e, {status::invalid, 0, 0});
	}
	auto &s                    = *e.removal;
	s.parent                   = parent.inode.oid;
	s.transaction.target_count = s.transaction.op_count = 0;
	s.transaction.epoch                                 = 0;
	s.commit                                            = {};
	auto rc =
	    layout_place(*e.map, s.parent, e.map->version, s.layout, DG_LAYOUT_TARGETS, s.shards);
	if (rc != status::ok)
		return namespace_complete(e, {rc, 0, 0});
	s.parent_shard     = placement_group(object_hash(q.dkey, q.dkey_length), s.shards);
	s.parent_target    = s.layout[s.parent_shard];
	const auto &source = e.templates[q.dkey_length - 1];
	e.binding          = source.binding;
	if (!namespace_rebind_plan(e.binding.fetch, source.fetch, s.parent, s.parent_shard,
				   e.map->targets[s.parent_target]) ||
	    !namespace_rebind_plan(e.binding.update, source.update, s.parent, s.parent_shard,
				   e.map->targets[s.parent_target]))
		return namespace_complete(e, {status::invalid, 0, 0});
	auto &base         = *e.object;
	base.bindings      = &e.binding;
	base.binding_count = 1;
	base.rpc           = e.sessions[s.parent_target].requests;
	if (!object_engine_valid(base) || e.buffer >= base.rpc->bulk->region_count)
		return namespace_complete(e, {status::invalid, 0, 0});
	const auto &region = base.rpc->bulk->regions[e.buffer];
	if (!region.address || region.length < namespace_inode_size || (region.access & 3) != 3)
		return namespace_complete(e, {status::invalid, 0, 0});
	auto *bytes = reinterpret_cast<uint8_t *>(uintptr_t(region.address));
	for (unsigned i = 0; i < namespace_inode_size; i++)
		bytes[i] = 0;
	request child{};
	child.operation   = opcode::fetch;
	child.length      = namespace_inode_size;
	child.buffer      = e.buffer;
	child.dkey_length = q.dkey_length;
	child.akey_length = 9;
	for (uint32_t i = 0; i < q.dkey_length; i++)
		child.dkey[i] = q.dkey[i];
	const char key[10] = "DFS_INODE";
	for (unsigned i = 0; i < 9; i++)
		child.akey[i] = uint8_t(key[i]);
	if (submit(*base.queue, 0, child, s.child) != status::ok)
		return remove_halt(e, status::protocol);
	s.phase = remove_phase::fetch;
	return status::again;
}
DG_HD inline uint32_t
remove_member(namespace_engine &e, uint32_t endpoint)
{
	auto &s = *e.removal;
	auto &t = s.transaction;
	for (uint32_t i = 0; i < t.target_count; i++)
		if (s.endpoints[i] == endpoint)
			return i;
	if (endpoint >= e.map->target_count || t.target_count == DG_TRANSACTION_TARGETS)
		return UINT32_MAX;
	uint32_t i         = t.target_count++;
	s.endpoints[i]     = endpoint;
	const auto &source = e.map->targets[endpoint];
	t.targets[i]       = {source.id, source.rank, source.tag};
	return i;
}
DG_HD inline bool
remove_append(namespace_engine &e, uint32_t kind, dg_oid oid, uint32_t shard, uint32_t endpoint,
	      const uint8_t *name = nullptr, uint32_t length = 0)
{
	auto &t = e.removal->transaction;
	if (t.op_count == DG_TRANSACTION_OPS || length > 255)
		return false;
	uint32_t member = remove_member(e, endpoint);
	if (member == UINT32_MAX)
		return false;
	auto &o       = t.ops[t.op_count++];
	o             = {};
	o.kind        = kind;
	o.oid         = oid;
	o.shard       = shard;
	o.target      = member;
	o.name_length = length;
	for (uint32_t i = 0; i < length; i++)
		o.name[i] = name[i];
	return true;
}
DG_HD inline bool
remove_assemble(namespace_engine &e)
{
	auto       &s          = *e.removal;
	const auto &q          = e.active->req;
	s.transaction.op_count = s.transaction.target_count = 0;
	// First mutation is the victim's logical shard zero, so it leads CPD.
	if (remove_member(e, s.layout[0]) != 0 ||
	    !remove_append(e, DG_TX_READ, s.parent, s.parent_shard, s.parent_target, q.dkey,
			   q.dkey_length))
		return false;
	// Empty-directory enumeration read the whole object on every shard.
	// Revalidate those reads during commit to reject concurrent insertions.
	if (s.directory)
		for (uint32_t i = 0; i < s.shards; i++)
			if (!remove_append(e, DG_TX_READ, s.victim, i, s.layout[i]))
				return false;
	for (uint32_t i = 0; i < s.shards; i++)
		if (!remove_append(e, DG_TX_PUNCH_OBJECT, s.victim, i, s.layout[i]))
			return false;
	return remove_append(e, DG_TX_PUNCH_DKEY, s.parent, s.parent_shard, s.parent_target, q.dkey,
			     q.dkey_length);
}
DG_HD inline void
remove_invalidate(namespace_engine &e)
{
	auto &s = *e.removal;
	for (uint32_t i = 1; i < e.handle_count; i++) {
		auto &h = e.handles[i];
		if (h.occupied && remove_same_oid(h.inode.oid, s.victim)) {
			h.occupied   = false;
			h.directory  = {};
			h.generation = h.generation < 65535 ? h.generation + 1 : 0;
		}
	}
	// Rebinding cached file plans must never resurrect the removed object.
	if (e.files && remove_same_oid(e.files->bound_oid, s.victim))
		e.files->bound_valid = false;
}
DG_HD inline status
namespace_remove_drive(namespace_engine &e, uint64_t timer, uint32_t budget)
{
	auto &s        = *e.removal;
	auto &base     = *e.object;
	bool  canceled = load(e.active->cancel) != 0;
	if (s.phase == remove_phase::fetch) {
		if (canceled)
			(void)cancel(*base.queue, s.child);
		result r{};
		auto   rc = poll(*base.queue, s.child, r);
		if (rc == status::again) {
			rc = object_drive(base, timer, budget);
			if (rc != status::ok && rc != status::again) {
				if (poll(*base.queue, s.child, r) == status::ok) {
					(void)release(*base.queue, s.child);
					(void)namespace_complete(e, r);
				}
				store(e.queue->accepting, 0);
			}
			return rc;
		}
		if (rc != status::ok)
			return remove_halt(e, status::protocol);
		(void)release(*base.queue, s.child);
		if (r.code != status::ok)
			return remove_finish(e, r);
		if (canceled)
			return namespace_complete(e, {status::canceled, 0, 0});
		const auto &region = base.rpc->bulk->regions[e.buffer];
		if (r.bytes != namespace_inode_size || !r.epoch || r.epoch == UINT64_MAX ||
		    !inode_decode(reinterpret_cast<const uint8_t *>(uintptr_t(region.address)),
				  e.entry))
			return remove_finish(e, {status::protocol, 0, 0, needs_recovery});
		s.victim    = e.entry.oid;
		s.directory = (e.entry.mode & 0170000) == 0040000;
		if (remove_same_oid(s.victim, e.handles[0].inode.oid) ||
		    remove_same_oid(s.victim, s.parent))
			return namespace_complete(e, {status::invalid, 0, 0});
		if (s.directory && e.active->req.operation == opcode::unlink)
			return namespace_complete(e, {status::is_directory, 0, 0});
		if (!s.directory && e.active->req.operation == opcode::rmdir)
			return namespace_complete(e, {status::not_directory, 0, 0});
		s.transaction.epoch = r.epoch;
		rc = layout_place(*e.map, s.victim, e.map->version, s.layout, DG_LAYOUT_TARGETS,
				  s.shards);
		if (rc != status::ok)
			return namespace_complete(e, {rc, 0, 0});
		if (s.directory) {
			auto &d          = s.enumeration;
			d                = {};
			d.plan           = e.directory_plan;
			d.map            = e.map;
			d.sessions       = e.sessions;
			d.owner          = &base;
			d.output         = &s.entry;
			d.oid            = s.victim;
			d.epoch          = r.epoch;
			d.capacity       = 1;
			d.cursor.version = e.map->version;
			d.shards         = s.shards;
			for (uint32_t i = 0; i < s.shards; i++)
				d.layout[i] = s.layout[i];
			s.phase = remove_phase::enumerate;
		} else
			s.phase = remove_phase::assemble;
	}
	if (s.phase == remove_phase::enumerate) {
		result r{};
		bool   finished = false;
		auto   rc       = directory_drive(s.enumeration, timer, canceled, r, finished);
		if (!finished) {
			if (rc != status::ok && rc != status::again)
				return remove_halt(e, status::recovery);
			return rc;
		}
		if (rc != status::ok || r.code != status::ok)
			return remove_finish(e, r);
		if (r.value)
			return namespace_complete(e, {status::not_empty, 0, 0});
		if (!(r.flags & directory_eof))
			return remove_finish(e, {status::protocol, 0, 0, needs_recovery});
		s.phase = remove_phase::assemble;
	}
	if (s.phase == remove_phase::assemble || s.phase == remove_phase::commit) {
		if (canceled)
			return namespace_complete(e, {status::canceled, 0, 0});
		if (s.phase == remove_phase::assemble) {
			if (!remove_assemble(e))
				return namespace_complete(e, {status::unsupported, 0, 0});
			s.phase = remove_phase::commit;
		}
		auto rc = tx_start(s.commit, *e.transaction_plan, s.transaction,
				   *e.sessions[s.endpoints[0]].requests, *base.clock, timer,
				   base.timeout_seconds);
		if (rc == status::again)
			return rc;
		if (rc != status::ok)
			return remove_finish(
			    e, {rc, 0, 0, rc == status::recovery ? needs_recovery : 0});
		s.phase = remove_phase::wait;
	}
	if (s.phase == remove_phase::wait) {
		result r{};
		bool   finished = false;
		auto   rc       = tx_drive(s.commit, timer, canceled, r, finished);
		if (!finished) {
			if (rc != status::ok && rc != status::again)
				return remove_halt(e, status::recovery);
			return rc;
		}
		if (rc == status::ok && r.code == status::ok)
			remove_invalidate(e);
		return remove_finish(e, r);
	}
	return remove_halt(e, status::protocol);
}
} // namespace daos_gpu
#endif
