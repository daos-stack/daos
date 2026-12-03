/*
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "../../../cart/native/gpu/rpc.cuh"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <deque>
#include <vector>
using namespace crt_gpu;
struct wire_transport {
	std::deque<completion>            cq;
	std::vector<std::vector<uint8_t>> sent;
	bool                              block = false;
	error
	post_receive(uint32_t, void *, uint32_t)
	{
		return error::ok;
	}
	error
	post_send(uint32_t, void *p, uint32_t n)
	{
		if (block)
			return error::again;
		auto *bytes = static_cast<uint8_t *>(p);
		sent.emplace_back(bytes, bytes + n);
		return error::ok;
	}
	error
	poll(completion &out)
	{
		if (cq.empty())
			return error::again;
		out = cq.front();
		cq.pop_front();
		return error::ok;
	}
};
struct fixture {
	call           calls[2]{};
	receive        receives[4]{};
	uint8_t        tx[256]{}, rx[512]{}, replies[256]{}, ack_frame[128]{}, memory[64]{};
	region         regions[1]{{reinterpret_cast<uintptr_t>(memory), 64, 1, 2, 3}};
	bulk_export    exports[4]{};
	bulk_import    imports[4]{};
	bulk_session   leases{regions, 1, 4, exports, imports, false};
	rpc            r{calls, receives, tx, rx, replies, 2, 4, 128, 1, error::ok};
	wire_transport t;
	fixture()
	{
		r.bulk         = &leases;
		r.ack_frame    = ack_frame;
		r.ack_capacity = sizeof(ack_frame);
	}
	uint32_t
	issue(uint64_t &lease)
	{
		uint32_t slot = 0, capacity = 0;
		uint8_t *payload = nullptr;
		assert(reserve(r, 123, slot, payload, capacity) == error::ok);
		buffer_slice slice{0, 0, 16};
		assert(export_begin(leases, &slice, 1, 3, lease) == error::ok);
		assert(attach_export(r, slot, lease) == error::ok);
		assert(export_abort(leases, lease) == error::busy);
		codec encoded(payload, capacity, false);
		assert(encoded.prefix());
		assert(bulk_encode(encoded, &find_export(leases, lease)->descriptor) == error::ok);
		assert(commit(r, slot, uint32_t(encoded.position)) == error::ok);
		return slot;
	}
	void
	receive_frame(crt_native_header h, uint32_t receive_index, uint64_t footer = 0)
	{
		auto *p = rx + receive_index * 128;
		assert(envelope(p, 128, h, false));
		codec encoded(p + 32 + h.payload_size, 8, false);
		if (h.release_count)
			encoded.integer(footer, 8);
		t.cq.push_back({true, receive_index,
				uint32_t(32 + h.payload_size + 8 * h.release_count), error::ok});
	}
	void
	reply(uint32_t slot, bool piggyback = false, uint64_t lease = 0)
	{
		crt_native_header h{};
		h.type          = CRT_NATIVE_REPLY;
		h.request_id    = calls[slot].id;
		h.opcode        = 123;
		h.release_count = piggyback ? 1 : 0;
		receive_frame(h, 0, lease);
	}
	void
	ack(uint64_t lease)
	{
		crt_native_header h{};
		h.type       = CRT_NATIVE_RELEASE;
		h.request_id = lease;
		receive_frame(h, 1);
	}
};
int
main()
{
	{
		fixture  f;
		uint64_t lease = 0;
		auto     slot  = f.issue(lease);
		f.t.block      = true;
		assert(progress(f.r, f.t) == error::again);
		assert(find_export(f.leases, lease)->phase == export_phase::draft);
		assert(abandon(f.r, slot) == error::ok && !find_export(f.leases, lease));
	}
	for (bool piggyback : {false, true}) {
		fixture  f;
		uint64_t lease = 0;
		auto     slot  = f.issue(lease);
		assert(progress(f.r, f.t) == error::ok);
		assert(find_export(f.leases, lease)->phase == export_phase::published);
		assert(abandon(f.r, slot) == error::busy);
		assert(export_retire(f.leases, lease) == error::busy);
		f.reply(slot, piggyback, lease);
		assert(progress(f.r, f.t) == error::ok);
		const uint8_t *data = nullptr;
		uint32_t       size = 0, status = 0;
		assert(result(f.r, slot, f.calls[slot].id, data, size, status) == error::again);
		f.t.cq.push_back({false, slot, f.calls[slot].bytes, error::ok});
		assert(progress(f.r, f.t) == error::ok);
		if (!piggyback) {
			assert(result(f.r, slot, f.calls[slot].id, data, size, status) ==
			       error::again);
			assert(release(f.r, slot, f.calls[slot].id) == error::busy);
			f.ack(lease);
			assert(progress(f.r, f.t) == error::ok);
		}
		assert(result(f.r, slot, f.calls[slot].id, data, size, status) == error::ok);
		assert(release(f.r, slot, f.calls[slot].id) == error::ok);
		assert(!find_export(f.leases, lease));
		f.ack(lease);
		assert(progress(f.r, f.t) == error::ok); // duplicate ACK
	}
	{
		fixture  f;
		uint64_t lease = 0;
		auto     slot  = f.issue(lease);
		assert(progress(f.r, f.t) == error::ok);
		f.ack(lease + (1ULL << 32));
		assert(progress(f.r, f.t) == error::recovery);
		assert(find_export(f.leases, lease)->phase == export_phase::published);
		assert(release(f.r, slot, f.calls[slot].id) == error::busy);
	}
	{
		fixture  f;
		uint64_t lease1 = 0, lease2 = 0;
		(void)f.issue(lease1);
		(void)f.issue(lease2);
		assert(progress(f.r, f.t) == error::ok); // every RPC slot occupied
		bulk_descriptor d{};
		d.lease_id    = (1ULL << 32) | 1;
		d.access      = 3;
		d.count       = 1;
		d.length      = 16;
		d.segments[0] = {128, 16, 5};
		assert(import_descriptor(f.leases, d) == error::ok);
		assert(import_put(f.leases, d.lease_id) == error::ok);
		f.t.block = true;
		assert(progress(f.r, f.t) == error::again);
		assert(!f.r.ack_sending && f.imports[0].phase == import_phase::ack_pending);
		f.t.block = false;
		assert(progress(f.r, f.t) == error::ok && f.r.ack_sending);
		assert(f.imports[0].phase == import_phase::free);
		uint8_t saved[128];
		memcpy(saved, f.ack_frame, sizeof(saved));
		d.lease_id += 1ULL << 32; // peer can reuse slot before ACK SEND CQE arrives
		assert(import_descriptor(f.leases, d) == error::ok);
		assert(import_put(f.leases, d.lease_id) == error::ok);
		assert(progress(f.r, f.t) == error::ok);
		assert(!memcmp(saved, f.ack_frame, sizeof(saved)));
		assert(f.imports[0].phase == import_phase::ack_pending);
		f.t.cq.push_back({false, UINT32_MAX, 32, error::ok});
		assert(progress(f.r, f.t) == error::ok && f.r.ack_sending);
		crt_native_header decoded{};
		assert(envelope(f.ack_frame, 32, decoded, true) &&
		       decoded.request_id == d.lease_id);
	}
	puts("GPU RPC bulk: publication rollback, early replies, standalone/piggyback ACKs and "
	     "independent ACK SEND ownership passed");
}
