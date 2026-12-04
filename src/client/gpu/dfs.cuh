/*
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef DAOS_GPU_DFS_CUH
#define DAOS_GPU_DFS_CUH
#include "placement.cuh"
namespace daos_gpu
{
/* Match dc_array's byte-array layout: dkey = offset/chunk + 1 (native u64),
 * akey = '0', ARRAY IOD of byte records. Shards use the supplied layout. */
DG_HD inline bool
dfs_extent(uint64_t chunk, uint64_t offset, uint64_t remaining, uint64_t &key, uint64_t &record,
	   uint64_t &length)
{
	if (!chunk || !remaining || offset > UINT64_MAX - remaining || offset / chunk == UINT64_MAX)
		return false;
	key    = offset / chunk + 1;
	record = offset % chunk;
	length = chunk - record < remaining ? chunk - record : remaining;
	if (length > DG_OBJECT_MAX_VALUE)
		length = DG_OBJECT_MAX_VALUE;
	return length != 0;
}
DG_HD inline bool
query_valid(const dg_query_plan &p, const dg_object_binding &b)
{
	if (p.abi != DG_OBJECT_ABI || p.opcode != 0x040a0009 || p.size < 8 ||
	    p.size > DG_OBJECT_TEMPLATE_SIZE || p.epoch_offset < 8 || p.epoch_offset > p.size ||
	    p.size - p.epoch_offset < 8 || p.map_version != b.fetch.map_version ||
	    p.rank != b.fetch.rank || p.tag != b.fetch.tag || !b.fetch.array)
		return false;
	const uint8_t prefix[8] = {'C', 'R', 'T', 'P', 1, 0, 0, 0};
	for (unsigned i = 0; i < 8; i++)
		if (p.bytes[i] != prefix[i])
			return false;
	return true;
}
DG_HD inline bool
query_encode(const dg_query_plan &p, uint64_t stamp, uint64_t id, uint32_t deadline, void *output,
	     uint32_t capacity, uint32_t &used, uint64_t epoch = 0)
{
	if (!output || !stamp || !id || !deadline || capacity < p.size + 40)
		return false;
	auto *out = static_cast<uint8_t *>(output);
	for (uint32_t i = 0; i < 8; i++)
		out[i] = p.bytes[i];
	crt_gpu::codec h(out + 8, 40, false);
	h.integer(1, 1);
	h.integer(0, 1);
	h.integer(40, 2);
	h.integer(stamp, 8);
	h.integer(id, 8);
	h.integer(p.opcode, 4);
	h.integer(0, 4);
	h.integer(UINT32_MAX, 4);
	h.integer((p.rank << 8) | p.tag, 4);
	h.integer(deadline, 4);
	for (uint32_t i = 8; i < p.size; i++)
		out[i + 40] = p.bytes[i];
	crt_gpu::codec field(out + p.epoch_offset + 40, 8, false);
	field.integer(epoch ? epoch : UINT64_MAX, 8);
	used = p.size + 40;
	return h.finish();
}
struct dfs_size_reply {
	int32_t  rc;
	uint32_t version;
	uint64_t hlc, epoch, size, max_epoch;
};
DG_HD inline bool
query_decode(void *data, uint32_t bytes, uint64_t id, uint64_t chunk, dfs_size_reply &result)
{
	crt_gpu::codec c(data, bytes, true);
	dfs_size_reply r{};
	if (!chunk || !c.prefix() || c.integer(0, 1) != 1 || c.integer(0, 1) != 0 ||
	    c.integer(0, 2) != 24)
		return false;
	r.hlc = c.integer(0, 8);
	if (c.integer(0, 8) != id || c.integer(0, 4))
		return false;
	r.rc      = int32_t(c.integer(0, 4));
	r.version = uint32_t(c.integer(0, 4));
	r.epoch   = c.integer(0, 8);
	if (c.integer(0, 4) || c.integer(0, 4))
		return false; // no EC query flags/padding
	uint64_t key_length = c.integer(0, 8), key = 0;
	if (key_length != 0 && key_length != 8)
		return false;
	if (key_length) {
		auto *p = c.span(8);
		if (!p)
			return false;
		for (unsigned i = 0; i < 8; i++)
			key |= uint64_t(p[i]) << (8 * i);
	}
	uint64_t akey_length = c.integer(0, 8);
	if (akey_length > 1)
		return false;
	if (akey_length) {
		auto *p = c.span(1);
		if (!p || *p != '0')
			return false;
	}
	uint64_t off = c.integer(0, 8), length = c.integer(0, 8);
	for (unsigned i = 0; i < 4; i++)
		if (c.integer(0, 8))
			return false;  // reserved EC recxs
	r.max_epoch = c.integer(0, 8); // max write epoch
	(void)c.integer(0, 8);
	(void)c.integer(0, 4); // enqueue id, software version
	if (c.integer(0, 4))
		return false;
	if (c.integer(0, 4) & ~1u)
		return false;
	(void)c.integer(0, 4);
	if (c.integer(0, 8) || c.integer(0, 8) || !c.finish() || r.rc > 0)
		return false;
	if (r.rc == -1005)
		r.size = 0; // DER_NONEXIST: empty array, same as dc_array query merge
	else if (!r.rc) {
		if (key_length != 8 || !key || off >= chunk || !length || length > chunk - off ||
		    key - 1 > (UINT64_MAX - off - length) / chunk)
			return false;
		r.size = (key - 1) * chunk + off + length;
	}
	if ((!r.rc || r.rc == -1005) && (!r.epoch || r.epoch == UINT64_MAX))
		return false;
	result = r;
	return true;
}
enum class dfs_phase : uint32_t {
	idle,
	start,
	query_start,
	query,
	zero,
	next,
	resize_next,
	tail_read,
	tail_write,
	finish_control,
	child
};
struct dfs_engine {
	context             *queue;
	object_engine       *objects; // private one-lane child queue, same GPU-owned session
	const dg_query_plan *query;
	uint64_t             chunk_size;
	uint32_t             readable, writable, lane_cursor;
	slot                *active;
	dfs_phase            phase;
	uint64_t             total, finished, epoch, zeroed, chunk_bytes;
	uint32_t             query_index;
	uint64_t             query_id, deadline_ns;
	ticket               child;
	object_engine      **shards      = nullptr;
	const dg_query_plan *queries     = nullptr;
	uint32_t             shard_count = 1, query_cursor = 0;
	uint64_t             file_size = 0, max_epoch = 0;
	uint32_t             scratch_buffer = UINT32_MAX;
	uint64_t             io_start = 0, resize_to = 0;
	bool                 resizing = false, mutated = false, count_child = true;
	dfs_phase            resume          = dfs_phase::next;
	opcode               child_operation = opcode::fetch;
	uint64_t             shard_sizes[DG_MAX_SHARDS]{};
	bool                 metadata_requery = false, zero_epoch_written = false;
};
DG_HD inline bool
dfs_select(dfs_engine &e, uint32_t index)
{
	if (!e.shards)
		return false;
	auto *selected = e.shards[index];
	bool  changed  = e.objects != selected;
	e.objects      = selected;
	e.query        = e.queries + index;
	return changed;
}
DG_HD inline bool
dfs_valid(const dfs_engine &e)
{
	if (e.scratch_buffer != UINT32_MAX) {
		if (!e.objects || !e.objects->rpc || !e.objects->rpc->bulk ||
		    e.scratch_buffer >= e.objects->rpc->bulk->region_count)
			return false;
		const auto &region = e.objects->rpc->bulk->regions[e.scratch_buffer];
		if (!region.address || !region.length || (region.access & 3) != 3)
			return false;
	}
	if (!e.query)
		return false;
	if (!e.shard_count || e.shard_count > DG_MAX_SHARDS ||
	    (e.shard_count > 1 && (!e.shards || !e.queries)))
		return false;
	if (e.shards)
		for (uint32_t i = 0; i < e.shard_count; i++) {
			if (!e.shards[i] || !object_engine_valid(*e.shards[i]) ||
			    !query_valid(e.queries[i], e.shards[i]->bindings[0]) ||
			    e.queries[i].map_version != e.query->map_version)
				return false;
		}
	return e.queue && valid(*e.queue, 0) && e.objects && object_engine_valid(*e.objects) &&
	       e.objects->binding_count == 1 && e.query &&
	       query_valid(*e.query, e.objects->bindings[0]) && e.chunk_size && e.readable <= 1 &&
	       e.writable <= 1 && (e.readable || e.writable) && e.objects->queue != e.queue &&
	       e.objects->queue->lane_count == 1 &&
	       e.query->size + 40 <= e.objects->rpc->frame_size - 32;
}
DG_HD inline status
dfs_finish(dfs_engine &e, result r)
{
	r.bytes = e.active->req.operation == opcode::truncate ? 0 : e.finished;
	if (e.active->req.operation == opcode::punch) {
		const auto &q    = e.active->req;
		uint64_t logical = q.file_offset >= e.file_size ? 0 : e.file_size - q.file_offset;
		if (logical > q.length)
			logical = q.length;
		if (r.bytes > logical)
			r.bytes = logical;
	}
	if (e.resizing && r.code == status::ok && !(r.flags & needs_recovery))
		r.value = e.resize_to;
	if ((e.active->req.operation == opcode::truncate ||
	     e.active->req.operation == opcode::punch) &&
	    e.mutated && (r.code != status::ok || r.flags))
		r.flags |= partial_io | may_have_committed;
	if (e.active->req.operation == opcode::stat) {
		r.value = e.file_size;
		r.epoch = e.max_epoch;
	}
	if (e.finished && e.finished < e.total)
		r.flags |= partial_io;
	if (complete(*e.active, r) != status::ok)
		return object_fail(*e.objects, status::protocol);
	e.active = nullptr;
	e.phase  = dfs_phase::idle;
	return status::ok;
}
DG_HD inline status
dfs_fail(dfs_engine &e, status reason)
{
	store(e.queue->accepting, 0);
	return object_fail(*e.objects, reason);
}
DG_HD inline status
dfs_drive(dfs_engine &e, uint64_t timer, uint32_t budget = 32)
{
	if (!budget)
		return status::invalid;
	auto &base = *e.objects;
	auto &rpc  = *base.rpc;
	// Retire an already completed child even if it stopped the object engine.
	if (e.phase == dfs_phase::child) {
		result r{};
		auto   rc = poll(*base.queue, e.child, r);
		if (rc == status::ok) {
			(void)release(*base.queue, e.child);
			if (r.code != status::ok || r.flags) {
				if (r.code == status::ok && e.count_child)
					e.finished += r.bytes;
				(void)dfs_finish(e, r);
				if (base.fault != status::ok)
					store(e.queue->accepting, 0);
				return base.fault == status::ok ? status::ok : status::recovery;
			}
			if (r.bytes != e.chunk_bytes)
				return dfs_fail(e, status::protocol);
			if (e.count_child)
				e.finished += r.bytes;
			if (e.child_operation != opcode::fetch)
				e.mutated = true;
			e.phase = e.resume;
		} else if (rc != status::again)
			return dfs_fail(e, status::protocol);
	}
	if (base.fault != status::ok || rpc.fault != crt_gpu::error::ok) {
		store(e.queue->accepting, 0);
		return dfs_fail(e, status::recovery);
	}
	uint64_t physical;
	if (!clock_physical(*base.clock, timer, physical)) {
		store(e.queue->accepting, 0);
		return dfs_fail(e, status::recovery);
	}
	if (e.phase == dfs_phase::idle) {
		for (uint32_t n = 0; n < e.queue->lane_count && !e.active; n++) {
			uint32_t lane = e.lane_cursor;
			e.lane_cursor = (lane + 1) % e.queue->lane_count;
			e.active      = claim(*e.queue, lane);
		}
		if (!e.active)
			return status::ok;
		e.metadata_requery = e.zero_epoch_written = false;
		for (uint32_t i = 0; i < e.shard_count; i++)
			e.shard_sizes[i] = 0;
		e.query_cursor = 0;
		e.file_size    = 0;
		e.max_epoch    = 0;
		e.total        = e.active->req.length;
		e.io_start     = e.active->req.file_offset;
		e.resizing = e.mutated = false;
		e.count_child          = true;
		e.finished = e.zeroed = e.epoch = 0;
		e.phase                         = dfs_phase::start;
	}
	auto &q = e.active->req;
	if (e.phase == dfs_phase::start) {
		if (load(e.active->cancel))
			return dfs_finish(e, {status::canceled, 0, 0});
		if (q.operation == opcode::sync) {
			return dfs_finish(e, {q.handle ? status::unsupported : status::ok, 0, 0});
		}
		if (q.operation == opcode::truncate || q.operation == opcode::punch) {
			if (q.handle || !e.writable || e.scratch_buffer >= rpc.bulk->region_count ||
			    !plan_valid(base.bindings[0].punch))
				return dfs_finish(e, {status::unsupported, 0, 0});
			if (q.operation == opcode::punch && !q.length)
				return dfs_finish(e, {status::ok, 0, 0});
			e.phase = dfs_phase::query_start;
			if (dfs_select(e, 0))
				return status::again;
		} else if (q.operation == opcode::stat) {
			if (q.handle)
				return dfs_finish(e, {status::unsupported, 0, 0});
			e.phase = dfs_phase::query_start;
			if (dfs_select(e, 0))
				return status::again;
		} else {
			if (q.handle ||
			    (q.operation != opcode::read && q.operation != opcode::write) ||
			    (q.operation == opcode::read ? !e.readable : !e.writable))
				return dfs_finish(e, {status::unsupported, 0, 0});
			if (!q.length)
				return dfs_finish(e, {status::ok, 0, 0});
			auto &leases = *rpc.bulk;
			if (q.length > DG_OBJECT_MAX_VALUE ||
			    q.file_offset > UINT64_MAX - q.length ||
			    q.buffer >= (e.scratch_buffer == UINT32_MAX ? leases.region_count
									: e.scratch_buffer))
				return dfs_finish(e, {status::invalid, 0, 0});
			const auto &region = leases.regions[q.buffer];
			uint32_t    access = q.operation == opcode::read ? CRT_NATIVE_REMOTE_WRITE
									 : CRT_NATIVE_REMOTE_READ;
			if (q.buffer_offset > region.length ||
			    q.length > region.length - q.buffer_offset || !(region.access & access))
				return dfs_finish(e, {status::invalid, 0, 0});
			if (q.operation == opcode::write)
				e.phase = dfs_phase::next;
			else {
				e.phase = dfs_phase::query_start;
				if (dfs_select(e, 0))
					return status::again;
			}
		}
	}
	if (e.phase == dfs_phase::query_start) {
		uint8_t *payload  = nullptr;
		uint32_t capacity = 0;
		auto rc = crt_gpu::reserve(rpc, e.query->opcode, e.query_index, payload, capacity);
		if (rc == crt_gpu::error::again)
			return status::again;
		if (rc != crt_gpu::error::ok)
			return dfs_fail(e, status::protocol);
		uint64_t stamp = 0;
		uint32_t used  = 0;
		if (!clock_stamp(*base.clock, timer, stamp) ||
		    timer > UINT64_MAX - uint64_t(base.timeout_seconds) * 1000000000ULL)
			return dfs_fail(e, status::recovery);
		e.query_id = rpc.calls[e.query_index].id;
		uint64_t deadline =
		    stamp / 16 / 1000000000ULL + 1609459200ULL + base.timeout_seconds;
		if (deadline > UINT32_MAX ||
		    !query_encode(*e.query, stamp, e.query_id, uint32_t(deadline), payload,
				  capacity, used, e.epoch) ||
		    crt_gpu::commit(rpc, e.query_index, used) != crt_gpu::error::ok)
			return dfs_fail(e, status::protocol);
		e.deadline_ns = timer + uint64_t(base.timeout_seconds) * 1000000000ULL;
		e.phase       = dfs_phase::query;
	}
	if (e.phase == dfs_phase::query) {
		const uint8_t *payload = nullptr;
		uint32_t       bytes = 0, remote = 0;
		auto rc = crt_gpu::result(rpc, e.query_index, e.query_id, payload, bytes, remote);
		if (rc == crt_gpu::error::again) {
			if (timer >= e.deadline_ns)
				return dfs_fail(e, status::recovery);
			return status::again;
		}
		dfs_size_reply reply{};
		if (rc != crt_gpu::error::ok || remote ||
		    !query_decode(const_cast<uint8_t *>(payload), bytes, e.query_id, e.chunk_size,
				  reply))
			return dfs_fail(e, status::protocol);
		if (crt_gpu::release(rpc, e.query_index, e.query_id) != crt_gpu::error::ok)
			return dfs_fail(e, status::protocol);
		if (!clock_observe(*base.clock, timer, reply.hlc) ||
		    reply.version != e.query->map_version || (reply.rc && reply.rc != -1005)) {
			(void)dfs_finish(e, {reply.rc ? status::backend : status::recovery,
					     reply.rc, 0, needs_recovery});
			store(e.queue->accepting, 0);
			return dfs_fail(e, status::recovery);
		}
		if (e.metadata_requery) {
			if (reply.size >= e.shard_sizes[e.query_cursor]) {
				(void)dfs_finish(e, {status::recovery, 0, 0, needs_recovery});
				return dfs_fail(e, status::recovery);
			}
			e.shard_sizes[e.query_cursor] = reply.size;
			e.metadata_requery            = false;
			e.epoch                       = 0;
			e.phase                       = dfs_phase::resize_next;
			return status::again;
		}
		e.shard_sizes[e.query_cursor] = reply.size;
		if (e.epoch && e.epoch != reply.epoch)
			return dfs_fail(e, status::protocol);
		e.epoch = reply.epoch;
		if (reply.max_epoch > e.max_epoch)
			e.max_epoch = reply.max_epoch;
		if (reply.size > e.file_size)
			e.file_size = reply.size;
		if (++e.query_cursor < e.shard_count) {
			(void)dfs_select(e, e.query_cursor);
			e.phase = dfs_phase::query_start;
			return status::again;
		}
		if (q.operation == opcode::stat)
			return dfs_finish(e, {status::ok, 0, 0});
		if (q.operation == opcode::truncate || q.operation == opcode::punch) {
			if (q.operation == opcode::punch && q.file_offset >= e.file_size)
				return dfs_finish(e, {status::ok, 0, 0});
			e.resizing = q.operation == opcode::truncate ||
				     q.length >= e.file_size - q.file_offset;
			e.resize_to = q.file_offset;
			e.io_start  = q.file_offset;
			e.total     = q.file_offset < e.file_size ? e.file_size - q.file_offset : 0;
			if (!e.resizing && q.length < e.total)
				e.total = q.length;
			e.phase = e.resizing ? dfs_phase::resize_next : dfs_phase::next;
		} else {
			e.total = q.file_offset >= e.file_size
				      ? 0
				      : (e.file_size - q.file_offset < q.length
					     ? e.file_size - q.file_offset
					     : q.length);
			e.phase = dfs_phase::zero;
		}
	}
	if (e.phase == dfs_phase::zero) {
		if (load(e.active->cancel))
			return dfs_finish(e, {status::canceled, 0, 0});
		auto &region = rpc.bulk->regions[q.buffer];
		auto *data =
		    reinterpret_cast<uint8_t *>(uintptr_t(region.address + q.buffer_offset));
		// Bound work per progress call. Zero only bytes before EOF; do not
		// overwrite the caller's tail when read() returns short.
		uint64_t end = e.zeroed + 65536;
		if (end > e.total)
			end = e.total;
		for (; e.zeroed < end; e.zeroed++)
			data[e.zeroed] = 0;
		if (e.zeroed < e.total)
			return status::again;
		e.phase = dfs_phase::next;
	}
	if (e.phase == dfs_phase::next) {
		if (e.finished == e.total)
			return dfs_finish(e, {status::ok, 0, 0});
		if (load(e.active->cancel))
			return dfs_finish(e, {status::canceled, 0, 0});
		uint64_t key = 0, record = 0;
		if (!dfs_extent(e.chunk_size, e.io_start + e.finished, e.total - e.finished, key,
				record, e.chunk_bytes))
			return dfs_finish(e, {status::invalid, 0, 0});
		uint32_t group = placement_group(key, e.shard_count);
		if (dfs_select(e, group))
			return status::again;
		request child{};
		child.operation = q.operation == opcode::truncate || q.operation == opcode::punch
				      ? opcode::punch
				  : q.operation == opcode::write ? opcode::update
								 : opcode::fetch;
		child.buffer    = q.buffer;
		child.buffer_offset = q.buffer_offset + e.finished;
		child.length        = e.chunk_bytes;
		child.record_offset = record;
		child.epoch         = e.epoch;
		child.dkey_length   = 8;
		child.akey_length   = 1;
		child.akey[0]       = '0';
		for (unsigned i = 0; i < 8; i++)
			child.dkey[i] = uint8_t(key >> (8 * i));
		auto rc = submit(*base.queue, 0, child, e.child);
		if (rc == status::again)
			return rc;
		if (rc != status::ok)
			return dfs_fail(e, status::protocol);
		e.child_operation = child.operation;
		e.count_child     = true;
		e.resume          = dfs_phase::next;
		e.phase           = dfs_phase::child;
	}
	if (e.phase == dfs_phase::resize_next) {
		if (load(e.active->cancel))
			return dfs_finish(e, {status::canceled, 0, 0});
		uint32_t group = e.shard_count;
		uint64_t high  = e.resize_to;
		for (uint32_t i = 0; i < e.shard_count; i++)
			if (e.shard_sizes[i] > high) {
				high  = e.shard_sizes[i];
				group = i;
			}
		if (group == e.shard_count) {
			e.finished = e.total;
			if (e.resize_to) {
				e.phase = dfs_phase::tail_read;
				return status::again;
			}
			if (e.zero_epoch_written)
				return dfs_finish(e, {status::ok, 0, 0});
			group = placement_group(1, e.shard_count);
		}
		if (dfs_select(e, group))
			return status::again;
		request child{};
		child.operation   = opcode::punch;
		child.dkey_length = 8;
		child.akey_length = 1;
		child.akey[0]     = '0';
		uint64_t key      = 1;
		if (high > e.resize_to) {
			key            = (high - 1) / e.chunk_size + 1;
			uint64_t begin = (key - 1) * e.chunk_size;
			if (begin < e.resize_to)
				begin = e.resize_to;
			if (high - begin > DG_OBJECT_MAX_VALUE)
				begin = high - DG_OBJECT_MAX_VALUE;
			child.record_offset = begin - (key - 1) * e.chunk_size;
			child.length        = high - begin;
			e.query_cursor      = group;
			e.metadata_requery  = true;
			e.epoch             = 0;
			e.resume            = dfs_phase::query_start;
		} else {
			child.record_offset = 0;
			child.length =
			    e.chunk_size < DG_OBJECT_MAX_VALUE ? e.chunk_size : DG_OBJECT_MAX_VALUE;
			e.zero_epoch_written = true;
			e.resume             = dfs_phase::finish_control;
		}
		for (unsigned i = 0; i < 8; i++)
			child.dkey[i] = uint8_t(key >> (8 * i));
		auto rc = submit(*base.queue, 0, child, e.child);
		if (rc == status::again)
			return rc;
		if (rc != status::ok)
			return dfs_fail(e, status::protocol);
		e.chunk_bytes     = child.length;
		e.count_child     = false;
		e.child_operation = child.operation;
		e.phase           = dfs_phase::child;
	}
	if (e.phase == dfs_phase::tail_read || e.phase == dfs_phase::tail_write) {
		if (load(e.active->cancel))
			return dfs_finish(e, {status::canceled, 0, 0});
		uint64_t key = 0, record = 0, length = 0;
		if (!dfs_extent(e.chunk_size, e.resize_to - 1, 1, key, record, length))
			return dfs_fail(e, status::protocol);
		if (dfs_select(e, placement_group(key, e.shard_count)))
			return status::again;
		request child{};
		bool    read        = e.phase == dfs_phase::tail_read;
		child.operation     = read ? opcode::fetch : opcode::update;
		child.buffer        = e.scratch_buffer;
		child.length        = 1;
		child.record_offset = record;
		child.dkey_length   = 8;
		child.akey_length   = 1;
		child.akey[0]       = '0';
		for (unsigned i = 0; i < 8; i++)
			child.dkey[i] = uint8_t(key >> (8 * i));
		if (read)
			*reinterpret_cast<uint8_t *>(
			    uintptr_t(rpc.bulk->regions[e.scratch_buffer].address)) = 0;
		auto rc = submit(*base.queue, 0, child, e.child);
		if (rc == status::again)
			return rc;
		if (rc != status::ok)
			return dfs_fail(e, status::protocol);
		e.chunk_bytes     = 1;
		e.count_child     = false;
		e.child_operation = child.operation;
		e.resume          = read ? dfs_phase::tail_write : dfs_phase::finish_control;
		e.phase           = dfs_phase::child;
	}
	if (e.phase == dfs_phase::finish_control)
		return dfs_finish(e, {status::ok, 0, 0});
	auto rc = object_drive(base, timer, budget);
	if (rc != status::ok && rc != status::again) {
		// object_drive may have safely completed a failed child before
		// stopping its engine. Publish that file result before returning
		// recovery to the kernel; do not require another progress call.
		result r{};
		if (e.phase == dfs_phase::child && poll(*base.queue, e.child, r) == status::ok) {
			(void)release(*base.queue, e.child);
			if (r.code == status::ok && e.count_child)
				e.finished += r.bytes;
			(void)dfs_finish(e, r);
		}
		store(e.queue->accepting, 0);
	}
	return rc;
}
} // namespace daos_gpu
#endif
