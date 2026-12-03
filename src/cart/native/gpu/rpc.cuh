/*
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef CRT_NATIVE_GPU_RPC_CUH
#define CRT_NATIVE_GPU_RPC_CUH
#include "bulk.cuh"
namespace crt_gpu
{
enum class call_state : uint32_t { free, encoding, queued, sending, waiting, done };
struct call {
	uint64_t   id;
	uint32_t   opcode, bytes, reply_bytes, remote_status;
	call_state state;
	bool       sent, replied;
	error      result;
	uint32_t   lease_count;
	uint64_t   leases[CRT_NATIVE_BULK_MAX_SEGMENTS];
};
struct receive {
	bool posted;
};
struct rpc {
	call         *calls;
	receive      *receives;
	uint8_t      *tx, *rx, *replies;
	uint32_t      depth, receive_count, frame_size;
	uint64_t      next_id;
	error         fault;
	bulk_session *bulk         = nullptr;
	uint8_t      *ack_frame    = nullptr;
	uint32_t      ack_capacity = 0;
	bool          ack_sending  = false;
};
/* Owner-serialized API: app work reaches this owner via daos_gpu lanes. The
 * application supplies all GPU allocations once; no device malloc or host
 * callbacks. TX and RX slabs are registered for the lifetime of the endpoint.
 * Reply payloads are copied to a per-call slab so RQ replenishment cannot
 * overwrite a response before the consumer releases it. Bulk payloads are
 * never part of these control-message copies.
 */
CRT_GPU_HD inline bool
configuration(const rpc &r)
{
	return r.calls && r.receives && r.tx && r.rx && r.replies && r.depth && r.depth <= 16384 &&
	       r.receive_count >= 2 * r.depth && r.receive_count <= 32768 && r.frame_size >= 64 &&
	       r.frame_size <= 1048576 && r.next_id &&
	       (!r.bulk ||
		(bulk_configuration(*r.bulk) && r.ack_frame &&
		 r.ack_capacity >= CRT_NATIVE_HEADER_SIZE && r.ack_capacity <= r.frame_size));
}
/* Attach one draft export per serialized bulk field before committing an
 * RPC. Publication is transactional with accepted SEND; a rejected post never
 * makes a key visible. Each lease belongs to exactly one RPC until release(). */
CRT_GPU_HD inline error
attach_export(rpc &r, uint32_t index, uint64_t id)
{
	if (!r.bulk || index >= r.depth || r.calls[index].state != call_state::encoding)
		return error::invalid;
	auto &c = r.calls[index];
	auto *e = find_export(*r.bulk, id);
	if (!e || e->phase != export_phase::draft || e->owner_rpc ||
	    c.lease_count == CRT_NATIVE_BULK_MAX_SEGMENTS)
		return error::invalid;
	e->owner_rpc              = c.id;
	c.leases[c.lease_count++] = id;
	return error::ok;
}
CRT_GPU_HD inline void
maybe_finish(rpc &r, call &c)
{
	if (!c.sent || !c.replied || c.state == call_state::free)
		return;
	for (uint32_t j = 0; j < c.lease_count; j++) {
		auto *e = r.bulk ? find_export(*r.bulk, c.leases[j]) : nullptr;
		if (!e || e->owner_rpc != c.id) {
			r.fault = error::protocol;
			return;
		}
		if (e->phase != export_phase::acknowledged)
			return;
	}
	c.state = call_state::done;
}
CRT_GPU_HD inline error
validate_exports(rpc &r, call &c, export_phase expected)
{
	for (uint32_t j = 0; j < c.lease_count; j++) {
		auto *e = r.bulk ? find_export(*r.bulk, c.leases[j]) : nullptr;
		if (!e || e->owner_rpc != c.id || e->phase != expected)
			return error::protocol;
	}
	return error::ok;
}
CRT_GPU_HD inline error
reserve(rpc &r, uint32_t opcode, uint32_t &index, uint8_t *&payload, uint32_t &capacity)
{
	payload  = nullptr;
	capacity = 0;
	if (!configuration(r))
		return error::invalid;
	if (r.fault != error::ok || r.next_id > UINT32_MAX || (r.bulk && r.bulk->closing))
		return error::recovery;
	for (uint32_t i = 0; i < r.depth; i++) {
		auto &c = r.calls[i];
		if (c.state != call_state::free)
			continue;
		c = call{};
		/* CPU peer indexes slots from low 32 bits and rejects generation zero. */
		c.id     = (r.next_id++ << 32) | (uint64_t(i) + 1);
		c.opcode = opcode;
		c.state  = call_state::encoding;
		index    = i;
		payload  = r.tx + static_cast<size_t>(i) * r.frame_size + CRT_NATIVE_HEADER_SIZE;
		capacity = r.frame_size - CRT_NATIVE_HEADER_SIZE;
		return error::ok;
	}
	return error::again;
}
CRT_GPU_HD inline error
commit(rpc &r, uint32_t index, uint32_t bytes)
{
	if (index >= r.depth || r.calls[index].state != call_state::encoding ||
	    bytes > r.frame_size - CRT_NATIVE_HEADER_SIZE)
		return error::invalid;
	auto &c = r.calls[index];
	if (validate_exports(r, c, export_phase::draft) != error::ok)
		return error::invalid;
	crt_native_header h{};
	h.type         = CRT_NATIVE_REQUEST;
	h.request_id   = c.id;
	h.opcode       = c.opcode;
	h.payload_size = bytes;
	if (!envelope(r.tx + static_cast<size_t>(index) * r.frame_size, r.frame_size, h, false))
		return error::invalid;
	c.bytes = bytes + CRT_NATIVE_HEADER_SIZE;
	c.state = call_state::queued;
	return error::ok;
}
CRT_GPU_HD inline error
abandon(rpc &r, uint32_t i)
{
	if (i >= r.depth ||
	    (r.calls[i].state != call_state::encoding && r.calls[i].state != call_state::queued))
		return error::busy;
	auto &c = r.calls[i];
	if (validate_exports(r, c, export_phase::draft) != error::ok)
		return error::busy;
	for (uint32_t j = 0; j < c.lease_count; j++)
		(void)export_abort(*r.bulk, c.leases[j], c.id);
	c.lease_count = 0;
	c.state       = call_state::free;
	return error::ok;
}
CRT_GPU_HD inline void
fail(rpc &r, error why)
{
	/* A fault stops submission, but never frees DMA-visible buffers or tells
	 * the application it can reuse them. Host recovery must revoke both QPs. */
	if (r.fault == error::ok)
		r.fault = why == error::ok ? error::recovery : why;
}
CRT_GPU_HD inline error
result(rpc &r, uint32_t i, uint64_t id, const uint8_t *&payload, uint32_t &size,
       uint32_t &remote_status)
{
	payload = nullptr;
	if (i >= r.depth || r.calls[i].id != id || r.calls[i].state == call_state::free)
		return error::stale;
	if (r.fault != error::ok)
		return error::recovery;
	auto &c = r.calls[i];
	if (c.state != call_state::done)
		return error::again;
	payload       = r.replies + static_cast<size_t>(i) * r.frame_size;
	size          = c.reply_bytes;
	remote_status = c.remote_status;
	return c.result;
}
CRT_GPU_HD inline error
release(rpc &r, uint32_t i, uint64_t id)
{
	if (i >= r.depth || r.calls[i].id != id || r.calls[i].state == call_state::free)
		return error::stale;
	if (r.calls[i].state != call_state::done)
		return error::busy;
	auto &c = r.calls[i];
	if (validate_exports(r, c, export_phase::acknowledged) != error::ok)
		return error::busy;
	for (uint32_t j = 0; j < c.lease_count; j++)
		(void)export_retire(*r.bulk, c.leases[j], c.id);
	c.lease_count = 0;
	c.state       = call_state::free;
	return error::ok;
}
/* Transport supplies bounded post_send/post_receive/poll methods, with no
 * waits for remote progress. Successful post transfers buffer ownership until
 * poll returns its completion. again transfers no ownership. One owner polls
 * the CQ, replenishes RQ, matches replies and advances requests on the GPU.
 * Standalone and piggybacked RELEASEs retire only published export generations.
 * Imported keys are acknowledged with an independent, CQ-owned control slab.
 */
template <class Transport>
CRT_GPU_HD error
progress(rpc &r, Transport &transport, unsigned budget = 32)
{
	if (!configuration(r) || !budget)
		return error::invalid;
	if (r.fault != error::ok)
		return error::recovery;
	for (unsigned n = 0; n < budget; n++) {
		completion done{};
		auto       rc = transport.poll(done);
		if (rc == error::again)
			break;
		if (rc != error::ok || done.result != error::ok) {
			fail(r, error::transport);
			return error::recovery;
		}
		if (done.receive) {
			if (done.index >= r.receive_count || !r.receives[done.index].posted ||
			    done.bytes > r.frame_size) {
				fail(r, error::protocol);
				return error::recovery;
			}
			r.receives[done.index].posted = false;
			auto             *p = r.rx + static_cast<size_t>(done.index) * r.frame_size;
			crt_native_header h{};
			if (!envelope(p, done.bytes, h, true) ||
			    (h.type != CRT_NATIVE_REPLY && h.type != CRT_NATIVE_RELEASE)) {
				fail(r, error::protocol);
				return error::recovery;
			}
			if (h.type == CRT_NATIVE_RELEASE || h.release_count) {
				if (!r.bulk) {
					fail(r, error::protocol);
					return error::recovery;
				}
				error ack = h.type == CRT_NATIVE_RELEASE
						? export_ack(*r.bulk, h.request_id)
						: error::ok;
				codec ids(p + CRT_NATIVE_HEADER_SIZE + h.payload_size,
					  h.release_count * 8, true);
				for (uint32_t j = 0; j < h.release_count && ack == error::ok; j++)
					ack = export_ack(*r.bulk, ids.integer(0, 8));
				if (ack != error::ok) {
					fail(r, error::protocol);
					return error::recovery;
				}
				if (h.type == CRT_NATIVE_RELEASE)
					continue;
			}

			call    *c     = nullptr;
			uint32_t found = 0;
			for (uint32_t i = 0; i < r.depth; i++)
				if ((r.calls[i].state == call_state::sending ||
				     r.calls[i].state == call_state::waiting) &&
				    r.calls[i].id == h.request_id) {
					c     = &r.calls[i];
					found = i;
					break;
				}
			if (!c || c->replied || c->opcode != h.opcode) {
				fail(r, error::protocol);
				return error::recovery;
			}
			for (uint32_t b = 0; b < h.payload_size; b++)
				r.replies[static_cast<size_t>(found) * r.frame_size + b] =
				    p[32 + b];
			c->reply_bytes   = h.payload_size;
			c->remote_status = h.status;
			c->replied       = true;
			maybe_finish(r, *c);
		} else {
			if (done.index == UINT32_MAX) {
				if (!r.ack_sending) {
					fail(r, error::protocol);
					return error::recovery;
				}
				r.ack_sending = false;
				continue;
			}
			if (done.index >= r.depth ||
			    r.calls[done.index].state != call_state::sending) {
				fail(r, error::protocol);
				return error::recovery;
			}
			auto &c = r.calls[done.index];
			c.sent  = true;
			c.state = call_state::waiting;
			maybe_finish(r, c);
		}
	}
	for (uint32_t i = 0; i < r.depth; i++)
		maybe_finish(r, r.calls[i]);
	if (r.fault != error::ok)
		return error::recovery;

	/* Replenish before admitting more requests. */
	for (uint32_t i = 0; i < r.receive_count; i++) {
		if (r.receives[i].posted)
			continue;
		auto rc = transport.post_receive(i, r.rx + static_cast<size_t>(i) * r.frame_size,
						 r.frame_size);
		if (rc == error::again)
			return rc;
		if (rc != error::ok) {
			fail(r, error::transport);
			return error::recovery;
		}
		r.receives[i].posted = true;
	}
	if (r.bulk && !r.ack_sending) {
		uint64_t ids[32];
		uint32_t count = 0, bytes = 0;
		auto     rc = prepare_acks(*r.bulk, r.ack_frame, r.ack_capacity, ids, count, bytes);
		if (rc != error::again) {
			if (rc != error::ok) {
				fail(r, rc);
				return error::recovery;
			}
			rc = transport.post_send(UINT32_MAX, r.ack_frame, bytes);
			if (rc == error::again)
				return rc;
			if (rc != error::ok) {
				fail(r, rc);
				return error::recovery;
			}
			r.ack_sending = true;
			if (commit_acks(*r.bulk, ids, count) != error::ok) {
				fail(r, error::protocol);
				return error::recovery;
			}
		}
	}

	for (uint32_t i = 0; i < r.depth; i++) {
		auto &c = r.calls[i];
		if (c.state != call_state::queued)
			continue;
		if (validate_exports(r, c, export_phase::draft) != error::ok) {
			fail(r, error::protocol);
			return error::recovery;
		}
		for (uint32_t j = 0; j < c.lease_count; j++)
			find_export(*r.bulk, c.leases[j])->phase = export_phase::published;
		auto rc =
		    transport.post_send(i, r.tx + static_cast<size_t>(i) * r.frame_size, c.bytes);
		if (rc != error::ok)
			for (uint32_t j = 0; j < c.lease_count; j++)
				find_export(*r.bulk, c.leases[j])->phase = export_phase::draft;
		if (rc == error::again)
			return rc;
		if (rc != error::ok) {
			fail(r, error::transport);
			return error::recovery;
		}
		c.state = call_state::sending;
	}
	return error::ok;
}
} // namespace crt_gpu
#endif
