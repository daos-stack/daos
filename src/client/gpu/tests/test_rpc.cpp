/*
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "../../../cart/native/gpu/rpc.cuh"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <deque>
using namespace crt_gpu;
struct fake_transport {
	std::deque<completion> cq;
	bool                   block = false;
	unsigned               sends = 0, receives = 0;
	error
	post_send(uint32_t, void *, uint32_t)
	{
		if (block)
			return error::again;
		sends++;
		return error::ok;
	}
	error
	post_receive(uint32_t, void *, uint32_t)
	{
		if (block)
			return error::again;
		receives++;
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
	uint8_t        tx[256]{}, rx[512]{}, replies[256]{};
	rpc            r{calls, receives, tx, rx, replies, 2, 4, 128, 1, error::ok};
	fake_transport t;
	uint32_t
	issue(uint8_t value)
	{
		uint32_t i = 9, n = 0;
		uint8_t *p = nullptr;
		assert(reserve(r, 123, i, p, n) == error::ok && n == 96);
		*p = value;
		assert(commit(r, i, 1) == error::ok);
		return i;
	}
	void
	reply(uint32_t call_index, uint32_t recv, uint8_t value)
	{
		crt_native_header h{};
		h.type         = CRT_NATIVE_REPLY;
		h.request_id   = calls[call_index].id;
		h.opcode       = 123;
		h.payload_size = 1;
		auto *p        = rx + recv * 128;
		assert(envelope(p, 128, h, false));
		p[32] = value;
		t.cq.push_back({true, recv, 33, error::ok});
	}
};
int
main()
{
	fixture  f;
	auto     a = f.issue(10), b = f.issue(20);
	uint8_t *p = nullptr;
	uint32_t i = 0, n = 0, remote = 0;
	assert(reserve(f.r, 123, i, p, n) == error::again);
	f.t.block = true;
	assert(progress(f.r, f.t) == error::again && f.t.sends == 0);
	f.t.block = false;
	assert(progress(f.r, f.t) == error::ok && f.t.sends == 2 && f.t.receives == 4);
	uint64_t id = f.calls[a].id;
	f.reply(a, 0, 77);
	assert(progress(f.r, f.t) == error::ok);
	const uint8_t *reply = nullptr;
	assert(result(f.r, a, id, reply, n, remote) == error::again);
	assert(release(f.r, a, id) == error::busy);
	/* Reusing the RX slab before SEND completion must not corrupt the held reply. */
	memset(f.rx, 0xff, 128);
	f.t.cq.push_back({false, a, 33, error::ok});
	f.t.cq.push_back({false, b, 33, error::ok});
	assert(progress(f.r, f.t) == error::ok);
	assert(result(f.r, a, id, reply, n, remote) == error::ok && n == 1 && *reply == 77);
	assert(release(f.r, a, id) == error::ok);
	assert(release(f.r, a, id) == error::stale);
	f.reply(b, 1, 88);
	assert(progress(f.r, f.t) == error::ok);
	assert(result(f.r, b, f.calls[b].id, reply, n, remote) == error::ok && *reply == 88);
	assert(release(f.r, b, f.calls[b].id) == error::ok);
	for (unsigned j = 0; j < 1000; j++) {
		a = f.issue(uint8_t(j));
		assert(progress(f.r, f.t) == error::ok);
		f.t.cq.push_back({false, a, 33, error::ok});
		f.reply(a, j % 4, uint8_t(j));
		assert(progress(f.r, f.t) == error::ok);
		assert(result(f.r, a, f.calls[a].id, reply, n, remote) == error::ok &&
		       *reply == uint8_t(j));
		assert(release(f.r, a, f.calls[a].id) == error::ok);
	}
	fixture broken;
	a = broken.issue(1);
	assert(progress(broken.r, broken.t) == error::ok);
	broken.reply(a, 0, 2);
	broken.rx[0] = 0;
	assert(progress(broken.r, broken.t) == error::recovery);
	assert(release(broken.r, a, broken.calls[a].id) == error::busy);
	assert(broken.calls[a].state == call_state::sending);
	fixture duplicate;
	a = duplicate.issue(1);
	assert(progress(duplicate.r, duplicate.t) == error::ok);
	duplicate.reply(a, 0, 2);
	assert(progress(duplicate.r, duplicate.t) == error::ok);
	duplicate.reply(a, 1, 2);
	assert(progress(duplicate.r, duplicate.t) == error::recovery);
	puts("GPU RPC: early replies, send ownership, RQ replenishment, backpressure and "
	     "corruption passed");
}
