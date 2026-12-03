/*
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef CRT_NATIVE_GPU_RPC_CUH
#define CRT_NATIVE_GPU_RPC_CUH
#include "codec.cuh"
namespace crt_gpu
{
enum class error : uint32_t { ok, again, invalid, stale, busy, protocol, transport, recovery };
enum class call_state : uint32_t { free, encoding, queued, sending, waiting, done };
struct call {
	uint64_t   id;
	uint32_t   opcode, bytes, reply_bytes, remote_status;
	call_state state;
	bool       sent, replied;
	error      result;
};
struct receive {
	bool posted;
};
struct completion {
	bool     receive;
	uint32_t index, bytes;
	error    result;
};
struct rpc {
	call    *calls;
	receive *receives;
	uint8_t *tx, *rx, *replies;
	uint32_t depth, receive_count, frame_size;
	uint64_t next_id;
	error    fault;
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
	       r.frame_size <= 1048576 && r.next_id;
}
CRT_GPU_HD inline error
reserve(rpc &r, uint32_t opcode, uint32_t &index, uint8_t *&payload, uint32_t &capacity)
{
	payload  = nullptr;
	capacity = 0;
	if (!configuration(r))
		return error::invalid;
	if (r.fault != error::ok || r.next_id > UINT32_MAX)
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
	auto             &c = r.calls[index];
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
	r.calls[i].state = call_state::free;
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
	r.calls[i].state = call_state::free;
	return error::ok;
}
/* Transport supplies bounded post_send/post_receive/poll methods, with no
 * waits for remote progress. Successful post transfers buffer ownership until
 * poll returns its completion. again transfers no ownership. One owner polls
 * the CQ, replenishes RQ, matches replies and advances requests on the GPU.
 * RELEASE footers require a bulk-lease implementation; reject them explicitly
 * rather than acknowledging a key whose DMA lifetime is unknown.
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
			if (!envelope(p, done.bytes, h, true) || h.type != CRT_NATIVE_REPLY ||
			    h.release_count) {
				fail(r, error::protocol);
				return error::recovery;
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
			if (c->sent)
				c->state = call_state::done;
		} else {
			if (done.index >= r.depth ||
			    r.calls[done.index].state != call_state::sending) {
				fail(r, error::protocol);
				return error::recovery;
			}
			auto &c = r.calls[done.index];
			c.sent  = true;
			c.state = c.replied ? call_state::done : call_state::waiting;
		}
	}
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
	for (uint32_t i = 0; i < r.depth; i++) {
		auto &c = r.calls[i];
		if (c.state != call_state::queued)
			continue;
		auto rc =
		    transport.post_send(i, r.tx + static_cast<size_t>(i) * r.frame_size, c.bytes);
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
