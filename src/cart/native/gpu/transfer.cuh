/*
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef CRT_NATIVE_GPU_TRANSFER_CUH
#define CRT_NATIVE_GPU_TRANSFER_CUH
#include "bulk.cuh"
namespace crt_gpu
{
/* Imported descriptors are pinned from begin through fini. Local allocations
 * belong to host setup and stay registered through session teardown. Accepted
 * chunks additionally retain application ownership through their CQEs; neither
 * cancellation nor a partial post failure shortens that lifetime. */
enum class chunk_phase : uint32_t { planned, posted, completed };
struct transfer_chunk {
	uint64_t    local, remote;
	uint32_t    key, bytes;
	chunk_phase phase;
};
struct bulk_transfer {
	transfer_chunk chunks[CRT_NATIVE_BULK_MAX_CHUNKS];
	uint64_t       import_id, total, completed_bytes;
	uint32_t       generation, count, next, pending;
	bool           active, read;
	error          failure;
};
struct transfer_pool {
	bulk_session  *session;
	bulk_transfer *transfers;
	uint32_t       capacity, max_chunk, cursor;
	error          fault;
};
CRT_GPU_HD inline bool
transfer_configuration(const transfer_pool &p)
{
	return p.session && bulk_configuration(*p.session) && p.transfers && p.capacity &&
	       p.capacity <= 32768 && p.max_chunk;
}
CRT_GPU_HD inline bulk_transfer *
find_transfer(transfer_pool &p, uint64_t id)
{
	uint32_t low = static_cast<uint32_t>(id);
	if (!transfer_configuration(p) || !low || low > p.capacity || !(id >> 32))
		return nullptr;
	auto &t = p.transfers[low - 1];
	return t.active && t.generation == (id >> 32) ? &t : nullptr;
}
CRT_GPU_HD inline error
transfer_begin(transfer_pool &p, uint64_t import_id, const buffer_slice *local, uint32_t count,
	       uint64_t local_offset, uint64_t remote_offset, uint64_t bytes, bool read,
	       uint64_t &id)
{
	if (!transfer_configuration(p) || !local || !count ||
	    count > CRT_NATIVE_BULK_MAX_SEGMENTS || !bytes)
		return error::invalid;
	if (p.fault != error::ok || p.session->closing)
		return error::recovery;
	uint64_t local_size = 0;
	for (uint32_t i = 0; i < count; i++) {
		const auto &v = local[i];
		if (v.region_index >= p.session->region_count)
			return error::invalid;
		const auto &m = p.session->regions[v.region_index];
		if (!v.length || v.offset > m.length || v.length > m.length - v.offset ||
		    v.offset > UINT64_MAX - m.address ||
		    v.length > UINT64_MAX - (m.address + v.offset) ||
		    v.length > UINT64_MAX - local_size)
			return error::invalid;
		local_size += v.length;
	}
	if (local_offset > local_size || bytes > local_size - local_offset)
		return error::invalid;
	uint32_t index = 0;
	while (index < p.capacity && p.transfers[index].active)
		index++;
	if (index == p.capacity)
		return error::again;
	auto &t = p.transfers[index];
	if (t.generation == UINT32_MAX)
		return error::recovery;
	const bulk_descriptor *remote = nullptr;
	auto                   rc     = import_get(*p.session, import_id, remote);
	if (rc != error::ok)
		return rc;
	if (remote_offset > remote->length || bytes > remote->length - remote_offset ||
	    !(remote->access & (read ? CRT_NATIVE_REMOTE_READ : CRT_NATIVE_REMOTE_WRITE))) {
		(void)import_put(*p.session, import_id);
		return error::invalid;
	}
	t.count = t.next = t.pending = 0;
	t.completed_bytes            = 0;
	t.failure                    = error::ok;
	uint32_t li = 0, ri = 0;
	while (local_offset >= local[li].length)
		local_offset -= local[li++].length;
	while (remote_offset >= remote->segments[ri].length)
		remote_offset -= remote->segments[ri++].length;
	uint64_t remaining = bytes;
	while (remaining) {
		if (t.count == CRT_NATIVE_BULK_MAX_CHUNKS || !remote->segments[ri].key) {
			(void)import_put(*p.session, import_id);
			return error::invalid;
		}
		const auto &v = local[li];
		const auto &m = p.session->regions[v.region_index];
		const auto &r = remote->segments[ri];
		uint64_t    n = v.length - local_offset;
		if (n > r.length - remote_offset)
			n = r.length - remote_offset;
		if (n > remaining)
			n = remaining;
		if (n > p.max_chunk)
			n = p.max_chunk;
		t.chunks[t.count++] = {m.address + v.offset + local_offset,
				       r.address + remote_offset, r.key, static_cast<uint32_t>(n),
				       chunk_phase::planned};
		remaining -= n;
		local_offset += n;
		remote_offset += n;
		if (remaining && local_offset == v.length) {
			li++;
			local_offset = 0;
		}
		if (remaining && remote_offset == r.length) {
			ri++;
			remote_offset = 0;
		}
	}
	t.import_id = import_id;
	t.total     = bytes;
	t.read      = read;
	t.generation++;
	t.active = true;
	id       = (uint64_t(t.generation) << 32) | (uint64_t(index) + 1);
	return error::ok;
}
CRT_GPU_HD inline error
transfer_status(transfer_pool &p, uint64_t id, uint64_t &bytes, error &operation_error)
{
	auto *t = find_transfer(p, id);
	if (!t)
		return error::stale;
	if (p.fault != error::ok)
		return error::recovery;
	if (t->pending || t->next != t->count)
		return error::again;
	bytes           = t->completed_bytes;
	operation_error = t->failure;
	return error::ok;
}
CRT_GPU_HD inline error
transfer_cancel(transfer_pool &p, uint64_t id)
{
	auto *t = find_transfer(p, id);
	if (!t)
		return error::stale;
	if (p.fault != error::ok)
		return error::recovery;
	if (!t->pending && t->next == t->count)
		return error::ok;
	if (t->failure == error::ok)
		t->failure = error::canceled;
	t->next = t->count;
	return error::ok;
}
CRT_GPU_HD inline error
transfer_fini(transfer_pool &p, uint64_t id)
{
	auto *t = find_transfer(p, id);
	if (!t)
		return error::stale;
	if (p.fault != error::ok || t->pending || t->next != t->count)
		return error::busy;
	auto rc = import_put(*p.session, t->import_id);
	if (rc == error::ok)
		t->active = false;
	return rc;
}
/* Dedicated bulk-QP owner. WQE tags identify a pool slot and chunk, and are not
 * reused until all accepted CQEs have drained. A CQ/connection fault keeps all
 * references pinned for host recovery; there are no synthetic DMA completions.
 * max_chunk is supplied by the actual transport, not a guessed device limit. */
template <class Transport>
CRT_GPU_HD error
transfer_progress(transfer_pool &p, Transport &transport, uint32_t budget = 32)
{
	if (!transfer_configuration(p) || !budget)
		return error::invalid;
	if (p.fault != error::ok)
		return error::recovery;
	for (uint32_t n = 0; n < budget; n++) {
		completion done{};
		auto       rc = transport.poll(done);
		if (rc == error::again)
			break;
		uint32_t index = done.index / CRT_NATIVE_BULK_MAX_CHUNKS;
		uint32_t chunk = done.index % CRT_NATIVE_BULK_MAX_CHUNKS;
		if (rc != error::ok || done.receive || index >= p.capacity) {
			p.fault            = error::transport;
			p.session->closing = true;
			return error::recovery;
		}
		auto &t = p.transfers[index];
		if (!t.active || chunk >= t.count || t.chunks[chunk].phase != chunk_phase::posted ||
		    !t.pending || done.bytes > t.chunks[chunk].bytes ||
		    (done.result == error::ok && done.bytes != t.chunks[chunk].bytes)) {
			p.fault            = error::protocol;
			p.session->closing = true;
			return error::recovery;
		}
		t.chunks[chunk].phase = chunk_phase::completed;
		t.pending--;
		if (done.result == error::ok)
			t.completed_bytes += done.bytes;
		else {
			if (t.failure == error::ok)
				t.failure = done.result;
			t.next = t.count;
		}
	}
	if (p.session->closing)
		return error::recovery;
	uint32_t posted = 0;
	for (uint32_t visited = 0; visited < p.capacity && posted < budget; visited++) {
		uint32_t index = p.cursor;
		p.cursor       = (p.cursor + 1) % p.capacity;
		auto &t        = p.transfers[index];
		if (!t.active || t.failure != error::ok)
			continue;
		while (t.next < t.count && posted < budget) {
			auto &c  = t.chunks[t.next];
			auto  rc = transport.post_rdma(
                            index * CRT_NATIVE_BULK_MAX_CHUNKS + t.next,
                            reinterpret_cast<void *>(static_cast<uintptr_t>(c.local)), c.bytes,
                            c.remote, c.key, t.read);
			if (rc == error::again)
				break;
			if (rc != error::ok) {
				t.failure = rc;
				t.next    = t.count;
				break;
			}
			c.phase = chunk_phase::posted;
			t.pending++;
			t.next++;
			posted++;
		}
	}
	return error::ok;
}
} // namespace crt_gpu
#endif
