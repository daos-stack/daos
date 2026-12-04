/*
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
/* Interpreter/state-machine tests. test_object_schema.cpp separately compares
 * the production plans with real DAOS CPU serializers. */
#ifndef DAOS_GPU_TEST_OBJECT_FIXTURE_H
#define DAOS_GPU_TEST_OBJECT_FIXTURE_H
#include "../object.cuh"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <deque>
using namespace daos_gpu;
struct transport {
	std::deque<crt_gpu::completion> cq;
	crt_gpu::error
	post_receive(uint32_t, void *, uint32_t)
	{
		return crt_gpu::error::ok;
	}
	crt_gpu::error
	post_send(uint32_t, void *, uint32_t)
	{
		return crt_gpu::error::ok;
	}
	crt_gpu::error
	poll(crt_gpu::completion &c)
	{
		if (cq.empty())
			return crt_gpu::error::again;
		c = cq.front();
		cq.pop_front();
		return crt_gpu::error::ok;
	}
};
static dg_object_plan
plan(uint32_t mode)
{
	dg_object_plan p{};
	p.abi         = DG_OBJECT_ABI;
	p.protocol    = 10;
	p.mode        = mode;
	p.opcode      = (4u << 24) | (10u << 16) | (mode == DG_FETCH ? 1 : 0);
	p.map_version = 7;
	p.dkey_length = p.akey_length = 16;
	memcpy(p.bytes, "CRTP\1\0\0\0", 8);
	p.size = 8;
	for (uint32_t kind = DG_EPOCH; kind <= DG_BULK; kind++) {
		if (mode == DG_FETCH &&
		    (kind == DG_VALUE_SIZE || kind == DG_DTI_UUID || kind == DG_DTI_HLC))
			continue;
		uint32_t n                 = kind == DG_BULK ? 44
					     : kind == DG_DKEY || kind == DG_AKEY || kind == DG_DTI_UUID ? 16
													 : 8;
		p.patches[p.patch_count++] = {kind, p.size, n};
		p.size += n;
	}
	assert(plan_valid(p));
	return p;
}
struct fixture {
	slot              slots[2]{};
	lane              lanes[1]{};
	context           q{slots, lanes, 1, 2, {1}};
	dg_object_binding binding{};
	dg_clock          clock{0, 0x1000000000000000ULL, 0, 100000000000ULL, 1000000000ULL, {1}};
	crt_gpu::call     calls[2]{};
	crt_gpu::receive  receives[4]{};
	uint8_t           tx[2048]{}, rx[4096]{}, replies[2048]{}, ack[1024]{}, memory[64]{};
	crt_gpu::region   regions[1]{{reinterpret_cast<uintptr_t>(memory), 64, 1, 2, 3}};
	crt_gpu::bulk_export  exports[4]{};
	crt_gpu::bulk_import  imports[4]{};
	crt_gpu::bulk_session leases{regions, 1, 4, exports, imports, false};
	crt_gpu::rpc  rpc{calls, receives, tx, rx, replies, 2, 4, 1024, 1, crt_gpu::error::ok};
	object_call   tasks[2]{};
	object_engine engine{&q, &binding, 1, 0, 30, &rpc, &clock, tasks, nullptr, status::ok};
	transport     t;
	fixture()
	{
		binding.writable = 1;
		binding.fetch    = plan(DG_FETCH);
		binding.update   = plan(DG_UPDATE);
		rpc.bulk         = &leases;
		rpc.ack_frame    = ack;
		rpc.ack_capacity = sizeof(ack);
		assert(object_engine_valid(engine));
	}
	ticket
	issue(opcode op = opcode::update)
	{
		uint8_t dk[16] = {1}, ak[16] = {2};
		ticket  id{};
		assert(object_io(q, 0, op, 0, dk, 16, ak, 16, 0, 0, 32, id) == status::ok);
		return id;
	}
	void
	send()
	{
		assert(object_drive(engine, 1) == status::ok);
		assert(crt_gpu::progress(rpc, t) == crt_gpu::error::ok);
	}
	void
	reply(int32_t rc = 0, uint32_t version = 7, bool acknowledge = true)
	{
		uint8_t        body[512]{};
		crt_gpu::codec c(body, sizeof(body), false);
		c.prefix();
		c.integer(1, 1);
		c.integer(0, 1);
		c.integer(24, 2);
		c.integer(clock.last + 1, 8);
		c.integer(calls[0].id, 8);
		c.integer(0, 4);
		c.integer(uint32_t(rc), 4);
		c.integer(version, 4);
		c.integer(clock.last, 8);
		bool fetch = tasks[0].plan->mode == DG_FETCH;
		c.integer(fetch ? 1 : 0, 8);
		if (fetch)
			c.integer(tasks[0].plan->array ? 1 : 32, 8);
		c.integer(fetch ? 1 : 0, 8);
		if (fetch)
			c.integer(tasks[0].request_slot->req.length, 8);
		c.integer(0, 8); // inline SGLs
		c.integer(fetch ? 1 : 0, 8);
		if (fetch)
			c.integer(1, 4);
		for (unsigned n = 0; n < 3; n++)
			c.integer(0, 8);
		for (unsigned n = 0; n < 5; n++)
			c.integer(0, 8); // comm_out
		crt_native_header h{};
		h.type          = CRT_NATIVE_REPLY;
		h.request_id    = calls[0].id;
		h.opcode        = calls[0].opcode;
		h.payload_size  = uint32_t(c.position);
		h.release_count = acknowledge ? 1 : 0;
		assert(crt_gpu::envelope(rx, 1024, h, false));
		memcpy(rx + 32, body, c.position);
		if (acknowledge) {
			crt_gpu::codec footer(rx + 32 + c.position, 8, false);
			footer.integer(exports[0].descriptor.lease_id, 8);
		}
		t.cq.push_back(
		    {true, 0, uint32_t(32 + c.position + 8 * h.release_count), crt_gpu::error::ok});
		assert(crt_gpu::progress(rpc, t) == crt_gpu::error::ok);
	}
	void
	sent()
	{
		t.cq.push_back({false, 0, calls[0].bytes, crt_gpu::error::ok});
		assert(crt_gpu::progress(rpc, t) == crt_gpu::error::ok);
	}
};

#endif
