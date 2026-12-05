/*
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef DAOS_GPU_RENAME_CUH
#define DAOS_GPU_RENAME_CUH
#include "namespace.cuh"
namespace daos_gpu
{
DG_HD inline bool
rename_name_valid(const uint8_t *p, uint32_t n)
{
	if (!n || n > 255)
		return false;
	for (uint32_t i = 0; i < n; i++)
		if (!p[i] || p[i] == '/')
			return false;
	return !((n == 1 && p[0] == '.') || (n == 2 && p[0] == '.' && p[1] == '.'));
}
DG_HD inline status
namespace_rename_start(namespace_engine &e, namespace_handle &parent, uint64_t)
{
	const auto &q = e.active->req;
	if (!e.renaming || !e.akey_templates || !e.removal || !e.transaction_plan ||
	    !e.directory_plan)
		return namespace_complete(e, {status::unsupported, 0, 0});
	if (!e.writable)
		return namespace_complete(e, {status::backend, -1001, 0});
	auto *destination = namespace_find(e, q.buffer);
	if (!destination)
		return namespace_complete(e, {status::stale, 0, 0});
	if ((parent.inode.mode & 0170000) != 0040000 ||
	    (destination->inode.mode & 0170000) != 0040000)
		return namespace_complete(e, {status::not_directory, 0, 0});
	if (!rename_name_valid(q.dkey, q.dkey_length) ||
	    !rename_name_valid(q.destination, q.akey_length) || q.file_offset > 1 || q.length)
		return namespace_complete(e, {status::invalid, 0, 0});
	const auto &p = e.akey_templates[q.dkey_length - 1];
	if (!akey_plan_valid(p) || p.key_length != q.dkey_length)
		return namespace_complete(e, {status::invalid, 0, 0});
	if (!namespace_mutation_map_valid(e) || !directory_plan_valid(*e.directory_plan) ||
	    e.transaction_plan->abi != DG_TRANSACTION_ABI)
		return namespace_complete(e, {status::invalid, 0, 0});
	if (p.request.version != e.map->version || e.transaction_plan->version != e.map->version ||
	    e.directory_plan->version != e.map->version)
		return remove_finish(e, {status::recovery, 0, 0, needs_recovery});
	auto &s              = *e.renaming;
	s.source_parent      = parent.inode.oid;
	s.destination_parent = destination->inode.oid;
	s.destination_exists = s.destination_directory = false;
	s.attributes                                   = {};
	s.xattrs.count = s.xattrs.bytes    = 0;
	s.value_index                      = 0;
	s.value_active                     = false;
	auto &workspace                    = *e.removal;
	workspace.transaction.target_count = workspace.transaction.op_count = 0;
	workspace.transaction.epoch                                         = 0;
	workspace.commit                                                    = {};
	auto rc = namespace_entry_fetch(e, s.source_parent, q.dkey, q.dkey_length, 0, s.child,
					s.source_shard, s.source_target);
	if (rc == status::protocol)
		return remove_halt(e, rc);
	if (rc != status::ok)
		return namespace_complete(e, {rc, 0, 0});
	s.phase = rename_phase::source;
	return status::again;
}
DG_HD inline status
rename_fetch_destination(namespace_engine &e)
{
	auto       &s = *e.renaming;
	const auto &q = e.active->req;
	return namespace_entry_fetch(e, s.destination_parent, q.destination, q.akey_length,
				     e.removal->transaction.epoch, s.child, s.destination_shard,
				     s.destination_target);
}
DG_HD inline void
rename_attributes_start(namespace_engine &e)
{
	auto &s           = *e.renaming;
	auto &a           = s.attributes;
	a                 = {};
	a.xattrs          = &s.xattrs;
	a.plan            = &e.akey_templates[e.active->req.dkey_length - 1];
	a.target          = &e.map->targets[s.source_target];
	a.rpc             = e.sessions[s.source_target].requests;
	a.clock           = e.object->clock;
	a.oid             = s.source_parent;
	a.shard           = s.source_shard;
	a.version         = e.map->version;
	a.timeout_seconds = e.object->timeout_seconds;
	a.epoch           = e.removal->transaction.epoch;
	for (uint32_t i = 0; i < e.active->req.dkey_length; i++)
		a.key[i] = e.active->req.dkey[i];
	s.phase = rename_phase::attributes;
}
DG_HD inline bool
rename_assemble(namespace_engine &e, uint64_t timer)
{
	auto       &s = *e.renaming;
	auto       &r = *e.removal;
	const auto &q = e.active->req;
	auto       &t = r.transaction;
	t.op_count = t.target_count = 0;
	uint32_t leader             = s.destination_exists ? r.layout[0] : s.destination_target;
	if (remove_member(e, leader) != 0 ||
	    !remove_append(e, DG_TX_READ_DKEY, s.source_parent, s.source_shard, s.source_target,
			   q.dkey, q.dkey_length) ||
	    !remove_append(e, DG_TX_READ_DKEY, s.destination_parent, s.destination_shard,
			   s.destination_target, q.destination, q.akey_length))
		return false;
	if (s.destination_exists && s.destination_directory)
		for (uint32_t i = 0; i < r.shards; i++)
			if (!remove_append(e, DG_TX_READ, s.destination_oid, i, r.layout[i]))
				return false;
	if (s.destination_exists) {
		for (uint32_t i = 0; i < r.shards; i++)
			if (!remove_append(e, DG_TX_PUNCH_OBJECT, s.destination_oid, i,
					   r.layout[i]))
				return false;
		// Clear replacement metadata too: destination xattrs cannot leak into
		// the moved inode. Source xattrs are reinserted below before the old dkey is
		// punched.
		if (!remove_append(e, DG_TX_PUNCH_DKEY, s.destination_parent, s.destination_shard,
				   s.destination_target, q.destination, q.akey_length))
			return false;
	}
	if (!remove_append(e, DG_TX_INODE_UPDATE, s.destination_parent, s.destination_shard,
			   s.destination_target, q.destination, q.akey_length))
		return false;
	uint64_t stamp;
	if (!clock_stamp(*e.object->clock, timer, stamp))
		return false;
	uint64_t unix_ns = stamp / 16 + 1609459200000000000ULL;
	inode_store(s.source_inode + 20, unix_ns / 1000000000, 8);
	inode_store(s.source_inode + 28, unix_ns / 1000000000, 8);
	inode_store(s.source_inode + 48, unix_ns % 1000000000, 8);
	inode_store(s.source_inode + 56, unix_ns % 1000000000, 8);
	for (unsigned i = 0; i < 88; i++)
		t.ops[t.op_count - 1].inode[i] = s.source_inode[i];
	t.values         = nullptr;
	t.value_capacity = 0;
	if (s.xattrs.count) {
		const auto &region = e.object->rpc->bulk->regions[e.buffer];
		if (region.length < DG_XATTR_BUFFER_SIZE || !region.address)
			return false;
		t.values         = reinterpret_cast<const uint8_t *>(uintptr_t(region.address));
		t.value_capacity = region.length;
	}
	for (uint32_t i = 0; i < s.xattrs.count; i++) {
		const auto &attr = s.xattrs.entries[i];
		if (!remove_append(e, DG_TX_XATTR_UPDATE, s.destination_parent, s.destination_shard,
				   s.destination_target, q.destination, q.akey_length))
			return false;
		auto &op        = t.ops[t.op_count - 1];
		op.akey_length  = attr.key_length;
		op.value_length = attr.value_length;
		op.value_offset = DG_XATTR_BUFFER_OFFSET + uint64_t(i) * DG_XATTR_VALUE;
		for (uint32_t b = 0; b < attr.key_length; b++)
			op.akey[b] = attr.key[b];
	}
	return remove_append(e, DG_TX_PUNCH_DKEY, s.source_parent, s.source_shard, s.source_target,
			     q.dkey, q.dkey_length);
}
DG_HD inline status
namespace_rename_drive(namespace_engine &e, uint64_t timer, uint32_t budget)
{
	auto       &s        = *e.renaming;
	auto       &r        = *e.removal;
	auto       &base     = *e.object;
	const auto &q        = e.active->req;
	bool        canceled = load(e.active->cancel) != 0;
	if (s.phase == rename_phase::source || s.phase == rename_phase::destination) {
		if (canceled)
			(void)cancel(*base.queue, s.child);
		result done{};
		auto   rc = poll(*base.queue, s.child, done);
		if (rc == status::again) {
			rc = object_drive(base, timer, budget);
			if (rc != status::ok && rc != status::again) {
				if (poll(*base.queue, s.child, done) == status::ok) {
					(void)release(*base.queue, s.child);
					(void)namespace_complete(e, done);
				}
				store(e.queue->accepting, 0);
			}
			return rc;
		}
		if (rc != status::ok)
			return remove_halt(e, status::protocol);
		(void)release(*base.queue, s.child);
		if (canceled)
			return namespace_complete(e, {status::canceled, 0, 0});
		bool missing = s.phase == rename_phase::destination &&
			       done.code == status::backend && done.backend_rc == -1005 &&
			       !done.flags;
		if (done.code != status::ok && !missing)
			return remove_finish(e, done);
		if (!done.epoch || done.epoch == UINT64_MAX ||
		    (s.phase == rename_phase::destination && done.epoch != r.transaction.epoch))
			return remove_finish(e, {status::protocol, 0, 0, needs_recovery});
		const auto &region = base.rpc->bulk->regions[e.buffer];
		auto       *bytes  = reinterpret_cast<const uint8_t *>(uintptr_t(region.address));
		if (!missing && (done.bytes != 88 || !inode_decode(bytes, e.entry)))
			return remove_finish(e, {status::protocol, 0, 0, needs_recovery});
		if (s.phase == rename_phase::source) {
			s.source_oid       = e.entry.oid;
			s.source_directory = (e.entry.mode & 0170000) == 0040000;
			for (unsigned i = 0; i < 88; i++)
				s.source_inode[i] = bytes[i];
			r.transaction.epoch = done.epoch;
			bool same = remove_same_oid(s.source_parent, s.destination_parent) &&
				    q.dkey_length == q.akey_length;
			for (uint32_t i = 0; same && i < q.dkey_length; i++)
				same = q.dkey[i] == q.destination[i];
			if (same)
				return namespace_complete(
				    e, {q.file_offset ? status::backend : status::ok,
					q.file_offset ? -1004 : 0, 0});
			if (remove_same_oid(s.source_oid, e.handles[0].inode.oid) ||
			    remove_same_oid(s.source_oid, s.source_parent) ||
			    remove_same_oid(s.source_oid, s.destination_parent))
				return namespace_complete(e, {status::invalid, 0, 0});
			if (s.source_directory &&
			    !remove_same_oid(s.source_parent, s.destination_parent))
				return namespace_complete(e, {status::unsupported, 0, 0});
			rc = rename_fetch_destination(e);
			if (rc != status::ok)
				return remove_finish(
				    e, {rc, 0, 0, rc == status::recovery ? needs_recovery : 0});
			s.phase = rename_phase::destination;
			return status::again;
		}
		s.destination_exists = !missing;
		if (!missing) {
			if (q.file_offset)
				return namespace_complete(e, {status::backend, -1004, 0});
			s.destination_oid       = e.entry.oid;
			s.destination_directory = (e.entry.mode & 0170000) == 0040000;
			if (remove_same_oid(s.source_oid, s.destination_oid))
				return namespace_complete(e, {status::ok, 0, 0});
			if (s.source_directory != s.destination_directory)
				return namespace_complete(e, {s.destination_directory
								  ? status::is_directory
								  : status::not_directory,
							      0, 0});
			if (remove_same_oid(s.destination_oid, e.handles[0].inode.oid) ||
			    remove_same_oid(s.destination_oid, s.source_parent) ||
			    remove_same_oid(s.destination_oid, s.destination_parent))
				return namespace_complete(e, {status::invalid, 0, 0});
			r.victim = s.destination_oid;
			rc       = layout_place(*e.map, r.victim, e.map->version, r.layout,
						DG_LAYOUT_TARGETS, r.shards);
			if (rc != status::ok)
				return namespace_complete(e, {rc, 0, 0});
		}
		rename_attributes_start(e);
	}
	if (s.phase == rename_phase::attributes) {
		result done{};
		bool   finished = false;
		auto   rc       = akey_guard_drive(s.attributes, timer, canceled, done, finished);
		if (!finished)
			return (rc == status::ok || rc == status::again)
				   ? rc
				   : remove_halt(e, status::recovery);
		if (done.code != status::ok || rc != status::ok)
			return remove_finish(e, done);
		s.phase = rename_phase::values;
	}
	if (s.phase == rename_phase::values) {
		while (s.value_index < s.xattrs.count) {
			if (!s.value_active) {
				if (canceled)
					return namespace_complete(e, {status::canceled, 0, 0});
				auto rc = xattr_fetch_start(e);
				if (rc == status::protocol)
					return remove_halt(e, rc);
				if (rc != status::ok)
					return remove_finish(
					    e, {rc, 0, 0,
						rc == status::recovery ? needs_recovery : 0});
				s.value_active = true;
				return status::again;
			}
			if (canceled)
				(void)cancel(*base.queue, s.child);
			result done{};
			auto   rc = poll(*base.queue, s.child, done);
			if (rc == status::again) {
				rc = object_drive(base, timer, budget);
				if (rc != status::ok && rc != status::again) {
					if (poll(*base.queue, s.child, done) == status::ok) {
						(void)release(*base.queue, s.child);
						(void)namespace_complete(e, done);
					}
					store(e.queue->accepting, 0);
				}
				return rc;
			}
			if (rc != status::ok)
				return remove_halt(e, status::protocol);
			(void)release(*base.queue, s.child);
			s.value_active = false;
			if (done.code != status::ok)
				return remove_finish(e, done);
			if (canceled)
				return namespace_complete(e, {status::canceled, 0, 0});
			if (done.epoch != r.transaction.epoch || done.bytes > DG_XATTR_VALUE)
				return remove_finish(e, {status::protocol, 0, 0, needs_recovery});
			if (s.xattrs.bytes > s.value_budget ||
			    done.bytes > s.value_budget - s.xattrs.bytes)
				return namespace_complete(e, {status::exhausted, 0, 0});
			s.xattrs.entries[s.value_index].value_length = uint32_t(done.bytes);
			s.xattrs.bytes += uint32_t(done.bytes);
			s.value_index++;
		}
		if (s.destination_exists && s.destination_directory) {
			auto &d          = r.enumeration;
			d                = {};
			d.plan           = e.directory_plan;
			d.map            = e.map;
			d.sessions       = e.sessions;
			d.owner          = &base;
			d.output         = &r.entry;
			d.oid            = s.destination_oid;
			d.epoch          = r.transaction.epoch;
			d.capacity       = 1;
			d.cursor.version = e.map->version;
			d.shards         = r.shards;
			for (uint32_t i = 0; i < r.shards; i++)
				d.layout[i] = r.layout[i];
			s.phase = rename_phase::empty;
		} else
			s.phase = rename_phase::assemble;
	}
	if (s.phase == rename_phase::empty) {
		result done{};
		bool   finished = false;
		auto   rc       = directory_drive(r.enumeration, timer, canceled, done, finished);
		if (!finished)
			return (rc == status::ok || rc == status::again)
				   ? rc
				   : remove_halt(e, status::recovery);
		if (rc != status::ok || done.code != status::ok)
			return remove_finish(e, done);
		if (done.value)
			return namespace_complete(e, {status::not_empty, 0, 0});
		if (!(done.flags & directory_eof))
			return remove_finish(e, {status::protocol, 0, 0, needs_recovery});
		s.phase = rename_phase::assemble;
	}
	if (s.phase == rename_phase::assemble || s.phase == rename_phase::commit) {
		if (canceled)
			return namespace_complete(e, {status::canceled, 0, 0});
		if (s.phase == rename_phase::assemble) {
			if (!rename_assemble(e, timer))
				return namespace_complete(e, {status::unsupported, 0, 0});
			s.phase = rename_phase::commit;
		}
		auto rc = tx_start(r.commit, *e.transaction_plan, r.transaction,
				   *e.sessions[r.endpoints[0]].requests, *base.clock, timer,
				   base.timeout_seconds);
		if (rc == status::again)
			return rc;
		if (rc != status::ok)
			return remove_finish(
			    e, {rc, 0, 0, rc == status::recovery ? needs_recovery : 0});
		s.phase = rename_phase::wait;
	}
	if (s.phase == rename_phase::wait) {
		result done{};
		bool   finished = false;
		auto   rc       = tx_drive(r.commit, timer, canceled, done, finished);
		if (!finished)
			return (rc == status::ok || rc == status::again)
				   ? rc
				   : remove_halt(e, status::recovery);
		if (rc == status::ok && done.code == status::ok) {
			if (s.destination_exists)
				remove_invalidate(e);
			for (uint32_t i = 1; i < e.handle_count; i++)
				if (e.handles[i].occupied &&
				    remove_same_oid(e.handles[i].inode.oid, s.source_oid))
					(void)inode_decode(s.source_inode, e.handles[i].inode);
		}
		return remove_finish(e, done);
	}
	return remove_halt(e, status::protocol);
}
} // namespace daos_gpu
#endif
