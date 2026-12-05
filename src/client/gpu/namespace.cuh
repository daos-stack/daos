/*
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef DAOS_GPU_NAMESPACE_CUH
#define DAOS_GPU_NAMESPACE_CUH
#include "dfs.cuh"
#include "oid.cuh"
#include "layout.cuh"
#if defined(__CUDACC__) || defined(__CUDA__)
#include "client.cuh"
#else
namespace crt_gpu
{
struct session_device;
}
#endif
#include "namespace_types.h"
#include "namespace_file.cuh"
#include "directory.cuh"
#include "remove_types.cuh"
#include "rename_types.cuh"
namespace daos_gpu
{
constexpr uint32_t namespace_inode_size = 88;
struct namespace_inode {
	dg_oid   oid;
	uint32_t mode, uid, gid;
	uint64_t chunk_size, mtime, ctime, mtime_ns, ctime_ns, size, hlc;
	uint32_t object_class;
};
DG_HD inline uint64_t
inode_load(const uint8_t *p, unsigned n)
{
	uint64_t v = 0;
	for (unsigned i = 0; i < n; i++)
		v |= uint64_t(p[i]) << (8 * i);
	return v;
}
DG_HD inline void
inode_store(uint8_t *p, uint64_t v, unsigned n)
{
	for (unsigned i = 0; i < n; i++)
		p[i] = uint8_t(v >> (8 * i));
}
DG_HD inline bool
inode_decode(const uint8_t *bytes, namespace_inode &v)
{
	v.mode         = uint32_t(inode_load(bytes, 4));
	v.oid          = {inode_load(bytes + 4, 8), inode_load(bytes + 12, 8)};
	v.mtime        = inode_load(bytes + 20, 8);
	v.ctime        = inode_load(bytes + 28, 8);
	v.chunk_size   = inode_load(bytes + 36, 8);
	v.object_class = uint32_t(inode_load(bytes + 44, 4));
	v.mtime_ns     = inode_load(bytes + 48, 8);
	v.ctime_ns     = inode_load(bytes + 56, 8);
	v.uid          = uint32_t(inode_load(bytes + 64, 4));
	v.gid          = uint32_t(inode_load(bytes + 68, 4));
	v.size         = inode_load(bytes + 72, 8);
	v.hlc          = inode_load(bytes + 80, 8);
	uint32_t type  = v.mode & 0170000;
	return ((type == 0040000 && (v.oid.hi >> 56) == 0) ||
		(type == 0100000 && (v.oid.hi >> 56) == 13)) &&
	       v.mtime_ns < 1000000000 && v.ctime_ns < 1000000000 &&
	       (type != 0100000 || v.chunk_size);
}
DG_HD inline void
inode_encode(const namespace_inode &v, uint8_t *p)
{
	inode_store(p, v.mode, 4);
	inode_store(p + 4, v.oid.lo, 8);
	inode_store(p + 12, v.oid.hi, 8);
	inode_store(p + 20, v.mtime, 8);
	inode_store(p + 28, v.ctime, 8);
	inode_store(p + 36, v.chunk_size, 8);
	inode_store(p + 44, v.object_class, 4);
	inode_store(p + 48, v.mtime_ns, 8);
	inode_store(p + 56, v.ctime_ns, 8);
	inode_store(p + 64, v.uid, 4);
	inode_store(p + 68, v.gid, 4);
	inode_store(p + 72, v.size, 8);
	inode_store(p + 80, v.hlc, 8);
}
struct namespace_handle {
	namespace_inode  inode;
	uint32_t         generation = 1;
	bool             occupied   = false;
	directory_cursor directory{};
};
/* Namespace requests use the same bounded lanes/ticket ownership protocol.
 * Names are a single relative DFS component, not host pointers. */
DG_HD inline status
namespace_request(context &q, uint32_t lane, opcode op, uint32_t parent, const char *name,
		  uint32_t length, uint32_t mode, ticket &out)
{
	if (!name || !length || length > 255 ||
	    (op != opcode::lookup && op != opcode::create && op != opcode::mkdir &&
	     op != opcode::unlink && op != opcode::rmdir))
		return status::invalid;
	request r{};
	r.operation   = op;
	r.handle      = parent;
	r.file_offset = mode;
	r.dkey_length = length;
	for (uint32_t i = 0; i < length; i++) {
		if (!name[i] || name[i] == '/')
			return status::invalid;
		r.dkey[i] = uint8_t(name[i]);
	}
	if ((length == 1 && name[0] == '.') || (length == 2 && name[0] == '.' && name[1] == '.'))
		return status::invalid;
	return submit(q, lane, r, out);
}
DG_HD inline status
namespace_lookup(context &q, uint32_t lane, uint32_t parent, const char *name, uint32_t length,
		 ticket &out)
{
	return namespace_request(q, lane, opcode::lookup, parent, name, length, 0, out);
}
DG_HD inline status
namespace_create(context &q, uint32_t lane, uint32_t parent, const char *name, uint32_t length,
		 uint32_t mode, ticket &out)
{
	return namespace_request(q, lane, opcode::create, parent, name, length, mode, out);
}
DG_HD inline status
namespace_mkdir(context &q, uint32_t lane, uint32_t parent, const char *name, uint32_t length,
		uint32_t mode, ticket &out)
{
	return namespace_request(q, lane, opcode::mkdir, parent, name, length, mode, out);
}
/* Unlink removes a regular file. Rmdir removes an empty directory only.
 * Both invalidate local handles to the removed object after confirmed commit.
 * There is no recursive removal or deferred POSIX open-unlink lifetime. */
DG_HD inline status
namespace_unlink(context &q, uint32_t lane, uint32_t parent, const char *name, uint32_t length,
		 ticket &out)
{
	return namespace_request(q, lane, opcode::unlink, parent, name, length, 0, out);
}
DG_HD inline status
namespace_rmdir(context &q, uint32_t lane, uint32_t parent, const char *name, uint32_t length,
		ticket &out)
{
	return namespace_request(q, lane, opcode::rmdir, parent, name, length, 0, out);
}
/* Names are copied into the descriptor. noreplace rejects an existing
 * destination. Xattrs are migrated within configured bounds; cross-parent directory moves
 * remain unsupported. File data objects are retained across rename. */
DG_HD inline status
namespace_rename(context &q, uint32_t lane, uint32_t parent, const char *name, uint32_t length,
		 uint32_t new_parent, const char *new_name, uint32_t new_length, bool noreplace,
		 ticket &out)
{
	if (!name || !new_name || !length || length > 255 || !new_length || new_length > 255)
		return status::invalid;
	request r{};
	r.operation   = opcode::rename;
	r.handle      = parent;
	r.buffer      = new_parent;
	r.file_offset = noreplace ? 1 : 0;
	r.dkey_length = length;
	r.akey_length = new_length;
	for (unsigned which = 0; which < 2; which++) {
		const char *input  = which ? new_name : name;
		uint32_t    n      = which ? new_length : length;
		uint8_t    *output = which ? r.destination : r.dkey;
		for (uint32_t i = 0; i < n; i++) {
			if (!input[i] || input[i] == '/')
				return status::invalid;
			output[i] = uint8_t(input[i]);
		}
		if ((n == 1 && input[0] == '.') || (n == 2 && input[0] == '.' && input[1] == '.'))
			return status::invalid;
	}
	return submit(q, lane, r, out);
}
DG_HD inline status
namespace_readdir(context &queue, uint32_t lane, uint32_t directory, uint32_t buffer,
		  uint64_t offset, uint32_t capacity, ticket &out)
{
	if (!capacity || capacity > 1024)
		return status::invalid;
	request q{};
	q.operation     = opcode::readdir;
	q.handle        = directory;
	q.buffer        = buffer;
	q.buffer_offset = offset;
	q.length        = uint64_t(capacity) * sizeof(dg_directory_entry);
	q.record_offset = capacity;
	return submit(queue, lane, q, out);
}
DG_HD inline status
namespace_rewinddir(context &queue, uint32_t lane, uint32_t directory, ticket &out)
{
	request q{};
	q.operation = opcode::rewinddir;
	q.handle    = directory;
	return submit(queue, lane, q, out);
}
DG_HD inline status
namespace_close(context &q, uint32_t lane, uint32_t handle, ticket &out)
{
	request r{};
	r.operation = opcode::close;
	r.handle    = handle;
	return submit(q, lane, r, out);
}
struct namespace_engine {
	context                   *queue;
	object_engine             *object;
	const dg_layout_map       *map;
	const dg_namespace_plan   *templates; // indexed by component length minus one
	namespace_route           *sessions;
	namespace_handle          *handles;
	uint32_t                   handle_count, cursor, buffer, uid, gid;
	uint64_t                   chunk_size;
	bool                       writable;
	oid_allocator              allocator;
	dg_object_binding          binding;
	slot                      *active = nullptr;
	ticket                     child{};
	bool                       child_active = false, inserting = false;
	uint32_t                   output_handle = 0;
	namespace_inode            entry{};
	namespace_files           *files     = nullptr;
	const dg_file_plan        *file_plan = nullptr;
	ticket                     file_ticket{};
	bool                       file_active      = false;
	directory_state           *directory        = nullptr;
	const dg_directory_plan   *directory_plan   = nullptr;
	bool                       directory_active = false;
	namespace_removal         *removal          = nullptr;
	const dg_transaction_plan *transaction_plan = nullptr;
	namespace_renaming        *renaming         = nullptr;
	const dg_namespace_plan   *xattr_plan       = nullptr;
	const dg_akey_plan        *akey_templates   = nullptr;
};
DG_HD inline namespace_handle *
namespace_find(namespace_engine &e, uint32_t id)
{
	uint32_t index = id & 65535, generation = id >> 16;
	if (index >= e.handle_count || !e.handles[index].occupied ||
	    generation != e.handles[index].generation)
		return nullptr;
	return &e.handles[index];
}
DG_HD inline status
namespace_complete(namespace_engine &e, result r)
{
	if (!namespace_file_operation(e.active->req.operation) &&
	    e.active->req.operation != opcode::readdir)
		r.bytes = 0;
	if (complete(*e.active, r) != status::ok) {
		store(e.queue->accepting, 0);
		return object_fail(*e.object, status::protocol);
	}
	if (e.removal)
		e.removal->phase = remove_phase::idle;
	if (e.renaming)
		e.renaming->phase = rename_phase::idle;
	e.active       = nullptr;
	e.child_active = e.inserting = e.file_active = e.directory_active = false;
	return status::ok;
}
DG_HD inline status
namespace_remove_start(namespace_engine &, namespace_handle &, uint64_t);
DG_HD inline status
namespace_remove_drive(namespace_engine &, uint64_t, uint32_t);
DG_HD inline status
namespace_rename_start(namespace_engine &, namespace_handle &, uint64_t);
DG_HD inline status
namespace_rename_drive(namespace_engine &, uint64_t, uint32_t);
DG_HD inline status
namespace_drive(namespace_engine &e, uint64_t timer, uint32_t budget = 32)
{
	auto &base = *e.object;
	if (e.renaming && e.renaming->phase != rename_phase::idle)
		return namespace_rename_drive(e, timer, budget);
	if (e.removal && e.removal->phase != remove_phase::idle)
		return namespace_remove_drive(e, timer, budget);
	if (e.directory_active) {
		result r{};
		bool   finished = false;
		auto   rc =
		    directory_drive(*e.directory, timer, load(e.active->cancel) != 0, r, finished);
		if (finished) {
			auto *handle = namespace_find(e, e.active->req.handle);
			if (!handle)
				return object_fail(base, status::protocol);
			handle->directory = e.directory->cursor;
			auto completed    = namespace_complete(e, r);
			if (completed != status::ok)
				return completed;
		}
		if (rc != status::ok && rc != status::again) {
			base.fault = status::recovery;
			store(e.queue->accepting, 0);
		}
		return rc;
	}
	if (e.file_active) {
		auto &f = *e.files;
		if (load(e.active->cancel))
			(void)cancel(f.queue, e.file_ticket);
		result r{};
		auto   rc = poll(f.queue, e.file_ticket, r);
		if (rc == status::again) {
			auto progress = dfs_drive(f.dispatcher, timer, budget);
			if (progress != status::ok && progress != status::again) {
				if (poll(f.queue, e.file_ticket, r) == status::ok) {
					(void)release(f.queue, e.file_ticket);
					(void)namespace_complete(e, r);
				}
				base.fault = status::recovery;
				store(e.queue->accepting, 0);
			}
			return progress;
		}
		if (rc != status::ok)
			return object_fail(base, status::protocol);
		(void)release(f.queue, e.file_ticket);
		return namespace_complete(e, r);
	}
	if (e.child_active) {
		if (load(e.active->cancel))
			(void)cancel(*base.queue, e.child);
		result r{};
		auto   rc = poll(*base.queue, e.child, r);
		if (rc == status::again) {
			auto progress = object_drive(base, timer, budget);
			if (progress != status::ok && progress != status::again) {
				if (poll(*base.queue, e.child, r) == status::ok) {
					(void)release(*base.queue, e.child);
					(void)namespace_complete(e, r);
				}
				store(e.queue->accepting, 0);
			}
			return progress;
		}
		if (rc != status::ok)
			return object_fail(base, status::protocol);
		(void)release(*base.queue, e.child);
		e.child_active = false;
		if (r.code != status::ok)
			return namespace_complete(e, r);
		if (!e.inserting) {
			const auto &region = base.rpc->bulk->regions[e.buffer];
			if (!inode_decode(
				reinterpret_cast<const uint8_t *>(uintptr_t(region.address)),
				e.entry))
				return namespace_complete(e, {status::protocol, 0, 0});
		}
		uint32_t layout[DG_LAYOUT_TARGETS]{}, count = 0;
		auto     placement = layout_place(*e.map, e.entry.oid, e.map->version, layout,
						  DG_LAYOUT_TARGETS, count);
		if (placement != status::ok)
			return namespace_complete(e, {placement, 0, 0});
		auto &h     = e.handles[e.output_handle];
		h.inode     = e.entry;
		h.occupied  = true;
		h.directory = {};
		result done{status::ok, 0, 0};
		done.value = (h.generation << 16) | e.output_handle;
		return namespace_complete(e, done);
	}
	if (base.fault != status::ok) {
		store(e.queue->accepting, 0);
		return status::recovery;
	}
	if (!e.active) {
		for (uint32_t n = 0; n < e.queue->lane_count && !e.active; n++) {
			uint32_t l = e.cursor;
			e.cursor   = (l + 1) % e.queue->lane_count;
			e.active   = claim(*e.queue, l);
		}
	}
	if (!e.active)
		return status::ok;
	const auto &q = e.active->req;
	if (load(e.active->cancel))
		return namespace_complete(e, {status::canceled, 0, 0});
	auto *parent = namespace_find(e, q.handle);
	if (!parent)
		return namespace_complete(e, {status::stale, 0, 0});
	if (q.operation == opcode::rename)
		return namespace_rename_start(e, *parent, timer);
	if (q.operation == opcode::unlink || q.operation == opcode::rmdir)
		return namespace_remove_start(e, *parent, timer);
	if (q.operation == opcode::readdir || q.operation == opcode::rewinddir) {
		if ((parent->inode.mode & 0170000) != 0040000)
			return namespace_complete(e, {status::invalid, 0, 0});
		if (q.operation == opcode::rewinddir) {
			parent->directory = {};
			return namespace_complete(e, {status::ok, 0, 0});
		}
		if (!e.directory || !e.directory_plan || !directory_plan_valid(*e.directory_plan))
			return namespace_complete(e, {status::unsupported, 0, 0});
		if (!q.record_offset || q.record_offset > 1024 ||
		    q.length != q.record_offset * sizeof(dg_directory_entry) ||
		    q.buffer >= e.buffer)
			return namespace_complete(e, {status::invalid, 0, 0});
		auto &bulk = *base.rpc->bulk;
		if (q.buffer >= bulk.region_count)
			return namespace_complete(e, {status::invalid, 0, 0});
		const auto &region = bulk.regions[q.buffer];
		if (!(region.access & CRT_NATIVE_REMOTE_WRITE) || !region.address ||
		    q.buffer_offset > region.length || q.length > region.length - q.buffer_offset ||
		    region.address > UINT64_MAX - q.buffer_offset ||
		    ((region.address + q.buffer_offset) % alignof(dg_directory_entry)))
			return namespace_complete(e, {status::invalid, 0, 0});
		if (e.directory_plan->version != e.map->version ||
		    (parent->directory.version && parent->directory.version != e.map->version)) {
			(void)namespace_complete(e, {status::recovery, 0, 0, needs_recovery});
			base.fault = status::recovery;
			store(e.queue->accepting, 0);
			return status::recovery;
		}
		auto &d    = *e.directory;
		d          = directory_state{};
		d.plan     = e.directory_plan;
		d.map      = e.map;
		d.sessions = e.sessions;
		d.owner    = &base;
		d.output   = reinterpret_cast<dg_directory_entry *>(
                    uintptr_t(region.address + q.buffer_offset));
		d.oid            = parent->inode.oid;
		d.capacity       = uint32_t(q.record_offset);
		d.cursor         = parent->directory;
		d.cursor.version = e.map->version;
		auto rc = layout_place(*e.map, d.oid, e.map->version, d.layout, DG_LAYOUT_TARGETS,
				       d.shards);
		if (rc != status::ok)
			return namespace_complete(e, {rc, 0, 0});
		if (d.cursor.shard > d.shards || !directory_anchor_valid(d.cursor.anchor))
			return namespace_complete(e, {status::protocol, 0, 0});
		e.directory_active = true;
		return status::again;
	}
	if (namespace_file_operation(q.operation)) {
		if (!e.files || !e.file_plan)
			return namespace_complete(e, {status::unsupported, 0, 0});
		if ((parent->inode.mode & 0170000) != 0100000)
			return namespace_complete(e, {status::invalid, 0, 0});
		if (!e.writable &&
		    (q.operation == opcode::write || q.operation == opcode::truncate ||
		     q.operation == opcode::punch))
			return namespace_complete(e, {status::backend, -1001, 0});
		auto rc = namespace_file_prepare(*e.files, *e.file_plan, *e.map, parent->inode.oid,
						 parent->inode.chunk_size, e.writable, e.buffer,
						 base, e.sessions);
		if (rc == status::recovery) {
			(void)namespace_complete(e, {rc, 0, 0, needs_recovery});
			base.fault = status::recovery;
			store(e.queue->accepting, 0);
			return status::recovery;
		}
		if (rc != status::ok)
			return namespace_complete(e, {rc, 0, 0});
		request child = q;
		child.handle  = 0;
		rc            = submit(e.files->queue, 0, child, e.file_ticket);
		if (rc != status::ok)
			return object_fail(base, status::protocol);
		e.file_active = true;
		return status::again;
	}
	if (q.operation == opcode::close) {
		uint32_t i = q.handle & 65535;
		if (!i)
			return namespace_complete(e, {status::invalid, 0, 0});
		parent->occupied = false;
		// Retire slots rather than reuse a wrapped generation.
		if (parent->generation < 65535)
			parent->generation++;
		else
			parent->generation = 0;
		return namespace_complete(e, {status::ok, 0, 0});
	}
	if (q.operation != opcode::lookup && q.operation != opcode::create &&
	    q.operation != opcode::mkdir)
		return namespace_complete(e, {status::unsupported, 0, 0});
	if ((parent->inode.mode & 0170000) != 0040000)
		return namespace_complete(e, {status::invalid, 0, 0});
	if (!q.dkey_length || q.dkey_length > 255)
		return namespace_complete(e, {status::invalid, 0, 0});
	for (uint32_t i = 0; i < q.dkey_length; i++)
		if (!q.dkey[i] || q.dkey[i] == '/')
			return namespace_complete(e, {status::invalid, 0, 0});
	if ((q.dkey_length == 1 && q.dkey[0] == '.') ||
	    (q.dkey_length == 2 && q.dkey[0] == '.' && q.dkey[1] == '.'))
		return namespace_complete(e, {status::invalid, 0, 0});
	bool create = q.operation != opcode::lookup;
	if (create && !e.writable)
		return namespace_complete(e, {status::backend, -1001, 0});
	for (e.output_handle = 1; e.output_handle < e.handle_count; e.output_handle++)
		if (!e.handles[e.output_handle].occupied && e.handles[e.output_handle].generation)
			break;
	if (e.output_handle == e.handle_count)
		return namespace_complete(e, {status::exhausted, 0, 0});
	uint32_t layout[DG_LAYOUT_TARGETS]{}, count = 0;
	auto rc = layout_place(*e.map, parent->inode.oid, e.map->version, layout, DG_LAYOUT_TARGETS,
			       count);
	if (rc != status::ok)
		return namespace_complete(e, {rc, 0, 0});
	uint32_t    shard  = placement_group(object_hash(q.dkey, q.dkey_length), count);
	uint32_t    target = layout[shard];
	const auto &source = e.templates[q.dkey_length - 1];
	e.binding          = source.binding;
	if (!namespace_rebind_plan(e.binding.fetch, source.fetch, parent->inode.oid, shard,
				   e.map->targets[target]) ||
	    !namespace_rebind_plan(e.binding.update, source.update, parent->inode.oid, shard,
				   e.map->targets[target]))
		return namespace_complete(e, {status::invalid, 0, 0});
	base.bindings      = &e.binding;
	base.binding_count = 1;
	base.rpc           = e.sessions[target].requests;
	if (!object_engine_valid(base) || e.buffer >= base.rpc->bulk->region_count)
		return namespace_complete(e, {status::invalid, 0, 0});
	const auto &region = base.rpc->bulk->regions[e.buffer];
	if (region.length < namespace_inode_size || (region.access & 3) != 3)
		return namespace_complete(e, {status::invalid, 0, 0});
	auto *bytes = reinterpret_cast<uint8_t *>(uintptr_t(region.address));
	if (create) {
		dg_oid id{};
		rc = oid_allocate(e.allocator, q.operation == opcode::create, id);
		if (rc != status::ok)
			return namespace_complete(e, {rc, 0, 0});
		uint64_t physical;
		if (!clock_physical(*base.clock, timer, physical))
			return object_fail(base, status::recovery);
		uint64_t unix_ns = physical / 16 + 1609459200000000000ULL;
		e.entry          = {};
		e.entry.oid      = id;
		uint32_t ids[DG_LAYOUT_TARGETS]{}, nr = 0;
		rc = layout_place(*e.map, id, e.map->version, ids, DG_LAYOUT_TARGETS, nr);
		if (rc != status::ok)
			return namespace_complete(e, {rc, 0, 0});
		e.entry.mode = (q.operation == opcode::mkdir ? 0040000u : 0100000u) |
			       (uint32_t(q.file_offset) & 0777);
		e.entry.uid   = e.uid;
		e.entry.gid   = e.gid;
		e.entry.mtime = e.entry.ctime = unix_ns / 1000000000;
		e.entry.mtime_ns = e.entry.ctime_ns = unix_ns % 1000000000;
		e.entry.chunk_size =
		    q.operation == opcode::mkdir
			? parent->inode.chunk_size
			: (parent->inode.chunk_size ? parent->inode.chunk_size : e.chunk_size);
		if (q.operation == opcode::mkdir)
			e.entry.object_class = parent->inode.object_class;
		if (parent->inode.object_class) {
			uint32_t cls =
			    (uint32_t(id.hi >> 48) & 255) << 24 | (uint32_t(id.hi >> 32) & 65535);
			if (cls != parent->inode.object_class)
				return namespace_complete(e, {status::unsupported, 0, 0});
		}
		inode_encode(e.entry, bytes);
	} else
		for (uint32_t i = 0; i < namespace_inode_size; i++)
			bytes[i] = 0;
	request child{};
	child.operation   = create ? opcode::update : opcode::fetch;
	child.length      = namespace_inode_size;
	child.buffer      = e.buffer;
	child.dkey_length = q.dkey_length;
	child.akey_length = 9;
	for (uint32_t i = 0; i < q.dkey_length; i++)
		child.dkey[i] = q.dkey[i];
	const char key[] = "DFS_INODE";
	for (uint32_t i = 0; i < 9; i++)
		child.akey[i] = uint8_t(key[i]);
	rc = submit(*base.queue, 0, child, e.child);
	if (rc != status::ok)
		return object_fail(base, status::protocol);
	e.child_active = true;
	e.inserting    = create;
	return object_drive(base, timer, budget);
}
struct namespace_device {
	namespace_engine        *engine        = nullptr;
	crt_gpu::session_device *sessions      = nullptr;
	uint32_t                 session_count = 0;
};
#if defined(__CUDACC__) || defined(__CUDA__)
__device__ inline status
progress(namespace_device &d, unsigned budget = 32)
{
	if (!d.engine || !d.sessions || !d.session_count)
		return status::invalid;
	auto rc = namespace_drive(*d.engine, timer_ns(), budget);
	if (rc != status::ok && rc != status::again) {
		store(d.engine->queue->accepting, 0);
		return rc;
	}
	for (uint32_t i = 0; i < d.session_count; i++) {
		auto n = crt_gpu::progress(d.sessions[i], budget);
		if (n != crt_gpu::error::ok && n != crt_gpu::error::again) {
			store(d.engine->queue->accepting, 0);
			return object_fail(*d.engine->object, status::recovery);
		}
	}
	rc = namespace_drive(*d.engine, timer_ns(), budget);
	if (rc != status::ok && rc != status::again)
		store(d.engine->queue->accepting, 0);
	return rc;
}
#endif
} // namespace daos_gpu
#include "metadata.cuh"
#include "remove.cuh"
#include "xattr.cuh"
#include "rename.cuh"
#endif
