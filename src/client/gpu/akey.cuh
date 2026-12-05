/*
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef DAOS_GPU_AKEY_CUH
#define DAOS_GPU_AKEY_CUH
#include "directory.cuh"
#include "xattr_types.h"
namespace daos_gpu
{
DG_HD inline bool
akey_plan_valid(const dg_akey_plan &p)
{
	if (p.request.opcode != 0x040a0003 || !directory_shape_valid(p.request) || !p.key_length ||
	    p.key_length > 255 || p.key_offset < 8 || p.key_offset > p.request.size ||
	    p.key_length > p.request.size - p.key_offset)
		return false;
	uint32_t offsets[3] = {p.request.oid_offset, p.request.epoch_offset,
			       p.request.anchor_offset};
	uint32_t widths[3]  = {24, 8, DG_DIRECTORY_ANCHOR_SIZE};
	for (unsigned i = 0; i < 3; i++)
		if (p.key_offset < offsets[i] + widths[i] &&
		    offsets[i] < p.key_offset + p.key_length)
			return false;
	return true;
}
DG_HD inline bool
akey_encode(const dg_akey_plan &p, dg_oid oid, uint32_t shard, const dg_layout_target &target,
	    const uint8_t *key, const uint8_t *anchor, uint64_t epoch, uint64_t stamp, uint64_t id,
	    uint32_t timeout, void *output, uint32_t capacity, uint32_t &used)
{
	if (!key || !akey_plan_valid(p) || !epoch || epoch == UINT64_MAX ||
	    !directory_encode(p.request, oid, shard, target, anchor, stamp, id, timeout, output,
			      capacity, used, epoch))
		return false;
	auto *bytes = static_cast<uint8_t *>(output);
	for (uint32_t i = 0; i < p.key_length; i++)
		bytes[40 + p.key_offset + i] = key[i];
	return true;
}
/* Inspect the complete source dkey before rename. DFS xattr keys are collected into bounded owner
 * storage; unknown metadata is rejected, never dropped. CPD subsequently revalidates the dkey read.
 */
struct akey_guard {
	dg_xattrs              *xattrs = nullptr;
	const dg_akey_plan     *plan   = nullptr;
	const dg_layout_target *target = nullptr;
	crt_gpu::rpc           *rpc    = nullptr;
	dg_clock               *clock  = nullptr;
	dg_oid                  oid{};
	uint32_t                shard = 0, version = 0, timeout_seconds = 0, index = 0, pages = 0;
	uint8_t                 key[255]{}, anchor[DG_DIRECTORY_ANCHOR_SIZE]{};
	uint64_t                epoch = 0, id = 0, deadline = 0;
	bool                    waiting = false, seen = false, eof = false;
};
DG_HD inline status
akey_guard_drive(akey_guard &s, uint64_t timer, bool canceled, result &done, bool &finished)
{
	finished = false;
	if (s.waiting) {
		if (canceled && s.rpc->calls[s.index].state == crt_gpu::call_state::queued) {
			if (crt_gpu::abandon(*s.rpc, s.index) != crt_gpu::error::ok)
				return status::recovery;
			s.waiting = false;
			done      = {status::canceled, 0, 0};
			finished  = true;
			return status::ok;
		}
		const uint8_t *payload = nullptr;
		uint32_t       bytes = 0, remote = 0;
		auto           rc = crt_gpu::result(*s.rpc, s.index, s.id, payload, bytes, remote);
		if (rc == crt_gpu::error::again)
			return timer >= s.deadline ? status::recovery : status::again;
		if (rc != crt_gpu::error::ok)
			return status::recovery;
		directory_reply reply{};
		bool parsed  = !remote && directory_decode(const_cast<uint8_t *>(payload), bytes,
							   s.id, reply, true);
		bool recover = !parsed || !clock_observe(*s.clock, timer, reply.hlc) || reply.rc ||
			       reply.version != s.version || reply.epoch != s.epoch;
		if (crt_gpu::release(*s.rpc, s.index, s.id) != crt_gpu::error::ok)
			return status::recovery;
		s.waiting = false;
		if (recover) {
			done = {parsed ? (reply.rc ? status::backend : status::recovery)
				       : status::protocol,
				parsed ? reply.rc : 0, 0, needs_recovery};
			finished = true;
			return status::recovery;
		}
		if (canceled) {
			done     = {status::canceled, 0, 0};
			finished = true;
			return status::ok;
		}
		bool moved = false;
		for (unsigned i = 0; i < DG_DIRECTORY_ANCHOR_SIZE; i++)
			moved = moved || s.anchor[i] != reply.anchor[i];
		if (!moved && reply.anchor[0] != 3) {
			done     = {status::protocol, 0, 0, needs_recovery};
			finished = true;
			return status::recovery;
		}
		if (reply.count) {
			const char inode[] = "DFS_INODE";
			bool       known   = reply.entry.length == 9;
			for (unsigned i = 0; known && i < 9; i++)
				known = reply.entry.name[i] == inode[i];
			if (!known) {
				auto &key = reply.entry;
				if (!s.xattrs || key.length < 2 || key.length > DG_XATTR_KEY ||
				    key.name[0] != 'x' || key.name[1] != ':') {
					done     = {status::unsupported, 0, 0};
					finished = true;
					return status::ok;
				}
				for (uint32_t i = 0; i < key.length; i++)
					if (!key.name[i]) {
						done     = {status::unsupported, 0, 0};
						finished = true;
						return status::ok;
					}
				auto &attrs = *s.xattrs;
				if (attrs.count == DG_XATTR_COUNT) {
					done     = {status::exhausted, 0, 0};
					finished = true;
					return status::ok;
				}
				for (uint32_t i = 0; i < attrs.count; i++) {
					const auto &old  = attrs.entries[i];
					bool        same = old.key_length == key.length;
					for (uint32_t b = 0; same && b < key.length; b++)
						same = old.key[b] == uint8_t(key.name[b]);
					if (same) {
						done     = {status::protocol, 0, 0, needs_recovery};
						finished = true;
						return status::recovery;
					}
				}
				auto &attr        = attrs.entries[attrs.count++];
				attr.key_length   = key.length;
				attr.value_length = 0;
				for (uint32_t b = 0; b < key.length; b++)
					attr.key[b] = uint8_t(key.name[b]);
			} else {
				if (s.seen) {
					done     = {status::protocol, 0, 0, needs_recovery};
					finished = true;
					return status::recovery;
				}
				s.seen = true;
			}
		}
		for (unsigned i = 0; i < DG_DIRECTORY_ANCHOR_SIZE; i++)
			s.anchor[i] = reply.anchor[i];
		s.eof = s.anchor[0] == 3;
	}
	if (canceled || s.eof || s.pages == 1024) {
		done = {canceled ? status::canceled
			: !s.eof ? status::unsupported
			: s.seen ? status::ok
				 : status::protocol,
			0, 0};
		finished = true;
		if (!canceled && s.eof && !s.seen) {
			done.flags = needs_recovery;
			return status::recovery;
		}
		return status::ok;
	}
	uint64_t stamp;
	if (!clock_stamp(*s.clock, timer, stamp))
		return status::recovery;
	uint64_t seconds = stamp / 16 / 1000000000ULL + 1609459200ULL;
	uint64_t timeout = uint64_t(s.timeout_seconds) * 1000000000ULL;
	if (!s.timeout_seconds || s.timeout_seconds > 3600 ||
	    seconds > UINT32_MAX - s.timeout_seconds || timer > UINT64_MAX - timeout)
		return status::recovery;
	uint8_t *payload  = nullptr;
	uint32_t capacity = 0, bytes = 0;
	auto     rc = crt_gpu::reserve(*s.rpc, 0x040a0003, s.index, payload, capacity);
	if (rc == crt_gpu::error::again)
		return status::again;
	if (rc != crt_gpu::error::ok)
		return status::recovery;
	s.id = s.rpc->calls[s.index].id;
	if (!akey_encode(*s.plan, s.oid, s.shard, *s.target, s.key, s.anchor, s.epoch, stamp, s.id,
			 uint32_t(seconds + s.timeout_seconds), payload, capacity, bytes) ||
	    crt_gpu::commit(*s.rpc, s.index, bytes) != crt_gpu::error::ok) {
		(void)crt_gpu::abandon(*s.rpc, s.index);
		return status::recovery;
	}
	s.waiting  = true;
	s.deadline = timer + timeout;
	s.pages++;
	return status::again;
}
} // namespace daos_gpu
#endif
