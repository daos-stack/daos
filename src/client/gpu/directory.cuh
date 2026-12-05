/*
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef DAOS_GPU_DIRECTORY_CUH
#define DAOS_GPU_DIRECTORY_CUH
#include "directory_types.h"
#include "namespace_file.cuh"
namespace daos_gpu
{
struct directory_cursor {
	uint32_t version = 0, shard = 0;
	uint8_t  anchor[DG_DIRECTORY_ANCHOR_SIZE]{};
};
DG_HD inline bool
directory_anchor_valid(const uint8_t *p)
{
	if (!p || p[1] || p[0] > 3)
		return false;
	// This non-EC, no-special-flags path never transmits host sub-anchor pointers.
	for (unsigned i = 2; i < 16; i++)
		if (p[i])
			return false;
	return true;
}
DG_HD inline bool
directory_shape_valid(const dg_directory_plan &p)
{
	if (p.abi != DG_OBJECT_ABI || !p.version ||
	    (p.opcode != 0x040a0002 && p.opcode != 0x040a0003) || p.size < 8 ||
	    p.size > DG_OBJECT_TEMPLATE_SIZE)
		return false;
	uint32_t offsets[3] = {p.oid_offset, p.epoch_offset, p.anchor_offset};
	uint32_t widths[3]  = {24, 8, DG_DIRECTORY_ANCHOR_SIZE};
	for (unsigned i = 0; i < 3; i++) {
		if (offsets[i] < 8 || offsets[i] > p.size || widths[i] > p.size - offsets[i])
			return false;
		for (unsigned j = 0; j < i; j++)
			if (offsets[i] < offsets[j] + widths[j] &&
			    offsets[j] < offsets[i] + widths[i])
				return false;
	}
	const uint8_t prefix[8] = {'C', 'R', 'T', 'P', 1, 0, 0, 0};
	for (unsigned i = 0; i < 8; i++)
		if (p.bytes[i] != prefix[i])
			return false;
	return true;
}
DG_HD inline bool
directory_plan_valid(const dg_directory_plan &p)
{
	return p.opcode == 0x040a0002 && directory_shape_valid(p);
}
DG_HD inline bool
directory_encode(const dg_directory_plan &p, dg_oid oid, uint32_t shard,
		 const dg_layout_target &target, const uint8_t *anchor, uint64_t stamp, uint64_t id,
		 uint32_t deadline, void *output, uint32_t capacity, uint32_t &used,
		 uint64_t snapshot_epoch = UINT64_MAX)
{
	if (!directory_shape_valid(p) || !directory_anchor_valid(anchor) || !output ||
	    capacity < p.size + 40 || !stamp || !id || !deadline || !snapshot_epoch ||
	    target.rank > 0xffffff || target.tag > 255)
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
	h.integer((target.rank << 8) | target.tag, 4);
	h.integer(deadline, 4);
	for (uint32_t i = 8; i < p.size; i++)
		out[i + 40] = p.bytes[i];
	if (!rebind_oid(out + 40, p.size, p.oid_offset, oid, shard))
		return false;
	for (unsigned i = 0; i < DG_DIRECTORY_ANCHOR_SIZE; i++)
		out[p.anchor_offset + 40 + i] = anchor[i];
	crt_gpu::codec epoch(out + p.epoch_offset + 40, 8, false);
	epoch.integer(snapshot_epoch, 8);
	used = p.size + 40;
	return h.finish() && epoch.finish();
}
struct directory_reply {
	int32_t            rc      = 0;
	uint32_t           version = 0, count = 0;
	uint64_t           hlc = 0, epoch = 0;
	uint8_t            anchor[DG_DIRECTORY_ANCHOR_SIZE]{};
	dg_directory_entry entry{};
};
DG_HD inline bool
directory_decode(void *payload, uint32_t bytes, uint64_t id, directory_reply &r, bool akeys = false)
{
	crt_gpu::codec c(payload, bytes, true);
	if (!c.prefix() || c.integer(0, 1) != 1 || c.integer(0, 1) || c.integer(0, 2) != 24)
		return false;
	r     = {};
	r.hlc = c.integer(0, 8);
	if (c.integer(0, 8) != id)
		return false;
	r.rc = int32_t(c.integer(0, 4));
	if (r.rc)
		return r.rc < 0 && c.finish();
	r.rc      = int32_t(c.integer(0, 4));
	r.version = uint32_t(c.integer(0, 4));
	r.epoch   = c.integer(0, 8);
	r.count   = uint32_t(c.integer(0, 4));
	if (r.rc > 0 || r.count > 1 || c.integer(0, 4))
		return false;
	uint64_t size = c.integer(0, 8);
	for (unsigned a = 0; a < 3; a++) {
		auto *p = c.span(DG_DIRECTORY_ANCHOR_SIZE);
		if (!p || !directory_anchor_valid(p))
			return false;
		if (a == (akeys ? 2u : 1u))
			for (unsigned i = 0; i < DG_DIRECTORY_ANCHOR_SIZE; i++)
				r.anchor[i] = p[i];
	}
	uint64_t kds = c.integer(0, 8), length = 0;
	if (kds > 1 || kds != r.count)
		return false;
	if (kds) {
		length = c.integer(0, 8);
		(void)c.integer(0, 4);
	}
	uint64_t nr = c.integer(0, 4), out = c.integer(0, 4), used = 0;
	if (nr > 1 || out > nr)
		return false;
	if (nr) {
		used = c.integer(0, 8);
		if (used > (akeys ? 257u : 255u))
			return false;
		auto *name = c.span(uint32_t(used));
		if (!name)
			return false;
		if (!r.rc) {
			if (used != length || (used && !out))
				return false;
			for (unsigned i = 0; i < used; i++) {
				if (!akeys && (!name[i] || name[i] == '/'))
					return false;
				r.entry.name[i] = char(name[i]);
			}
		}
	}
	// Checksums, recxs and epoch arrays are absent for this dkey-only subset.
	if (c.integer(0, 8) || c.integer(0, 8) || c.integer(0, 8))
		return false;
	(void)c.integer(0, 8);
	(void)c.integer(0, 4);
	if (c.integer(0, 4) || (c.integer(0, 4) & ~1u))
		return false;
	(void)c.integer(0, 4);
	if (c.integer(0, 8) || c.integer(0, 8) || !c.finish())
		return false;
	if (!r.rc) {
		if (size != used || (r.count && (!length || length > (akeys ? 257u : 255u))) ||
		    (!nr && r.count))
			return false;
		if (!akeys && ((length == 1 && r.entry.name[0] == '.') ||
			       (length == 2 && r.entry.name[0] == '.' && r.entry.name[1] == '.')))
			return false;
		r.entry.length = uint32_t(length);
	}
	return true;
}
struct directory_state {
	const dg_directory_plan *plan     = nullptr;
	const dg_layout_map     *map      = nullptr;
	namespace_route         *sessions = nullptr;
	object_engine           *owner    = nullptr;
	dg_directory_entry      *output   = nullptr;
	dg_oid                   oid{};
	directory_cursor         cursor{};
	uint32_t                 layout[DG_LAYOUT_TARGETS]{}, shards = 0, capacity = 0, written = 0;
	crt_gpu::rpc            *rpc   = nullptr;
	uint32_t                 index = 0;
	uint64_t                 id = 0, deadline = 0, epoch = UINT64_MAX;
	bool                     waiting = false;
};
DG_HD inline result
directory_result(const directory_state &s, status code, int32_t backend = 0, uint32_t flags = 0)
{
	if (s.cursor.shard == s.shards)
		flags |= directory_eof;
	if (s.written && (code != status::ok || (flags & needs_recovery)))
		flags |= partial_io;
	return {code, backend, uint64_t(s.written) * sizeof(dg_directory_entry), flags, s.written};
}
/* finished=false on uncertain transport failure or timeout: the owning request
 * and its output allocation remain retained until explicit QP revocation. */
DG_HD inline status
directory_drive(directory_state &s, uint64_t timer, bool canceled, result &done, bool &finished)
{
	finished = false;
	if (s.waiting) {
		auto &rpc = *s.rpc;
		if (canceled && rpc.calls[s.index].state == crt_gpu::call_state::queued) {
			if (crt_gpu::abandon(rpc, s.index) != crt_gpu::error::ok)
				return status::recovery;
			s.waiting = false;
			done      = directory_result(s, status::canceled);
			finished  = true;
			return status::ok;
		}
		const uint8_t *payload = nullptr;
		uint32_t       bytes = 0, remote = 0;
		auto           rc = crt_gpu::result(rpc, s.index, s.id, payload, bytes, remote);
		if (rc == crt_gpu::error::again)
			return timer >= s.deadline ? status::recovery : status::again;
		if (rc != crt_gpu::error::ok)
			return status::recovery;
		directory_reply reply{};
		bool            parsed =
		    !remote && directory_decode(const_cast<uint8_t *>(payload), bytes, s.id, reply);
		bool recover = !parsed || !clock_observe(*s.owner->clock, timer, reply.hlc) ||
			       reply.rc || reply.version != s.map->version ||
			       (s.epoch != UINT64_MAX && reply.epoch != s.epoch);
		if (crt_gpu::release(rpc, s.index, s.id) != crt_gpu::error::ok)
			return status::recovery;
		s.waiting = false;
		if (recover) {
			done     = directory_result(s,
                                                !parsed    ? status::protocol
						    : reply.rc ? status::backend
							       : status::recovery,
                                                parsed ? reply.rc : 0, needs_recovery);
			finished = true;
			return status::recovery;
		}
		if (canceled) {
			done     = directory_result(s, status::canceled);
			finished = true;
			return status::ok;
		}
		bool moved = false;
		for (unsigned i = 0; i < DG_DIRECTORY_ANCHOR_SIZE; i++)
			if (s.cursor.anchor[i] != reply.anchor[i])
				moved = true;
		if (!moved && reply.anchor[0] != 3) {
			done     = directory_result(s, status::protocol, 0, needs_recovery);
			finished = true;
			return status::recovery;
		}
		if (reply.count &&
		    placement_group(object_hash(reinterpret_cast<const uint8_t *>(reply.entry.name),
						reply.entry.length),
				    s.shards) != s.cursor.shard) {
			done     = directory_result(s, status::protocol, 0, needs_recovery);
			finished = true;
			return status::recovery;
		}
		if (reply.count)
			s.output[s.written++] = reply.entry;
		for (unsigned i = 0; i < DG_DIRECTORY_ANCHOR_SIZE; i++)
			s.cursor.anchor[i] = reply.anchor[i];
		if (reply.anchor[0] == 3) {
			s.cursor.shard++;
			for (auto &byte : s.cursor.anchor)
				byte = 0;
		}
	}
	if (canceled || s.written == s.capacity || s.cursor.shard == s.shards) {
		done     = directory_result(s, canceled ? status::canceled : status::ok);
		finished = true;
		return status::ok;
	}
	uint64_t stamp;
	if (!clock_stamp(*s.owner->clock, timer, stamp))
		return status::recovery;
	uint64_t seconds = stamp / 16 / 1000000000ULL + 1609459200ULL;
	if (seconds > UINT32_MAX - s.owner->timeout_seconds)
		return status::recovery;
	uint64_t timeout = uint64_t(s.owner->timeout_seconds) * 1000000000ULL;
	if (timer > UINT64_MAX - timeout)
		return status::recovery;
	uint32_t target = s.layout[s.cursor.shard], bytes = 0, capacity = 0;
	auto    &rpc     = *s.sessions[target].requests;
	uint8_t *payload = nullptr;
	auto     rc      = crt_gpu::reserve(rpc, s.plan->opcode, s.index, payload, capacity);
	if (rc == crt_gpu::error::again)
		return status::again;
	if (rc != crt_gpu::error::ok)
		return status::recovery;
	s.id = rpc.calls[s.index].id;
	if (!directory_encode(*s.plan, s.oid, s.cursor.shard, s.map->targets[target],
			      s.cursor.anchor, stamp, s.id,
			      uint32_t(seconds + s.owner->timeout_seconds), payload, capacity,
			      bytes, s.epoch) ||
	    crt_gpu::commit(rpc, s.index, bytes) != crt_gpu::error::ok) {
		(void)crt_gpu::abandon(rpc, s.index);
		return status::recovery;
	}
	s.rpc      = &rpc;
	s.waiting  = true;
	s.deadline = timer + timeout;
	return status::again;
}
} // namespace daos_gpu
#endif
