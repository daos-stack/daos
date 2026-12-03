/*
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "../../../cart/native/gpu/rpc.cuh"
extern "C" {
#include "../../../cart/native/rpc.h"
}
#include <cassert>
#include <cstdio>
#include <cstring>
#include <deque>
using namespace crt_gpu;
struct cpu_peer {
	crt_native_rpc        *server = nullptr;
	rpc                   &gpu;
	bool                   receives[4]{};
	std::deque<completion> cq;
	static void
	request(void *, crt_native_rpc *r, crt_native_token t, uint32_t opcode, const void *payload,
		size_t bytes)
	{
		assert(opcode == 123 && bytes == 8);
		uint8_t reply[8];
		for (unsigned i = 0; i < 8; i++)
			reply[i] = static_cast<const uint8_t *>(payload)[i] ^ 0xff;
		assert(crt_native_rpc_reply(r, t, 0, reply, sizeof(reply)) == 0);
	}
	explicit cpu_peer(rpc &r) : gpu(r)
	{
		assert(crt_native_rpc_create(2, 128, request, nullptr, &server) == 0);
	}
	~cpu_peer() { assert(crt_native_rpc_destroy(server) == 0); }
	error
	post_receive(uint32_t i, void *, uint32_t)
	{
		assert(i < 4 && !receives[i]);
		receives[i] = true;
		return error::ok;
	}
	error
	post_send(uint32_t i, void *p, uint32_t n)
	{
		assert(crt_native_rpc_receive(server, p, n) == 0);
		crt_native_tx reply{};
		assert(crt_native_rpc_next_tx(server, &reply) == 0);
		unsigned receive_index = 0;
		while (receive_index < 4 && !receives[receive_index])
			receive_index++;
		assert(receive_index < 4);
		memcpy(gpu.rx + receive_index * 128, reply.data, reply.length);
		receives[receive_index] = false;
		/* Deliberately deliver each real CPU-engine reply before TX CQE. */
		cq.push_back({true, receive_index, uint32_t(reply.length), error::ok});
		cq.push_back({false, i, n, error::ok});
		assert(crt_native_rpc_tx_complete(server, reply.token, 0) == 0);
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
int
main()
{
	call     calls[2]{};
	receive  receives[4]{};
	uint8_t  tx[256]{}, rx[512]{}, replies[256]{};
	rpc      r{calls, receives, tx, rx, replies, 2, 4, 128, 1, error::ok};
	cpu_peer peer(r);
	for (unsigned cycle = 0; cycle < 1000; cycle++) {
		for (unsigned i = 0; i < 2; i++) {
			uint32_t slot = 0, capacity = 0;
			uint8_t *p = nullptr;
			assert(reserve(r, 123, slot, p, capacity) == error::ok);
			codec encoded(p, capacity, false);
			encoded.integer(calls[slot].id, 8);
			assert(commit(r, slot, 8) == error::ok);
		}
		assert(progress(r, peer) == error::ok);
		assert(progress(r, peer) == error::ok);
		for (unsigned i = 0; i < 2; i++) {
			const uint8_t *reply = nullptr;
			uint32_t       bytes = 0, remote = 0;
			assert(result(r, i, calls[i].id, reply, bytes, remote) == error::ok);
			assert(bytes == 8 && remote == 0);
			codec decoded(const_cast<uint8_t *>(reply), bytes, true);
			assert(decoded.integer(0, 8) == ~calls[i].id && decoded.finish());
			assert(release(r, i, calls[i].id) == error::ok);
		}
	}
	puts("GPU RPC/real CPU RPC engine: 2000 pipelined early-reply round trips passed");
}
