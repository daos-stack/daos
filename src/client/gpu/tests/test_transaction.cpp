/*
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "object_fixture.h"
#include "../transaction.cuh"
#include <memory>
struct transaction_fixture : fixture {
	dg_transaction_plan p{DG_TRANSACTION_ABI, 7, 0x040a0012, {1}, {2}, {3}};
	dg_transaction      tx{};
	transaction_state   state{};
	transaction_fixture()
	{
		tx.epoch        = clock.hlc - 100;
		tx.target_count = 1;
		tx.targets[0]   = {23, 7, 3};
		tx.op_count     = 2;
		for (unsigned i = 0; i < 2; i++) {
			tx.ops[i].oid         = {123, (1ULL << 48) | (1ULL << 32)};
			tx.ops[i].kind        = i ? DG_TX_PUNCH_DKEY : DG_TX_READ;
			tx.ops[i].name_length = 1;
			tx.ops[i].name[0]     = 'x';
		}
	}
	void
	start()
	{
		assert(tx_start(state, p, tx, rpc, clock, 1, 30) == status::ok);
		assert(state.active && calls[0].state == crt_gpu::call_state::queued);
	}
	void
	respond(int32_t backend = 0, bool local_send = true, bool malformed = false,
		uint32_t version = 7)
	{
		assert(crt_gpu::progress(rpc, t) == crt_gpu::error::ok);
		uint8_t        body[128]{};
		crt_gpu::codec c(body, sizeof(body), false);
		c.prefix();
		c.integer(1, 1);
		c.integer(0, 1);
		c.integer(24, 2);
		c.integer(clock.last + 1, 8);
		c.integer(state.id, 8);
		c.integer(0, 4);
		c.integer(0, 4);
		c.integer(version, 4);
		c.integer(1, 8);
		c.integer(tx.epoch, 8);
		c.integer(malformed ? 2 : 1, 8);
		c.integer(uint32_t(backend), 4);
		crt_native_header h{};
		h.type         = CRT_NATIVE_REPLY;
		h.opcode       = p.opcode;
		h.request_id   = state.id;
		h.payload_size = uint32_t(c.position);
		assert(crt_gpu::envelope(rx, 1024, h, false));
		memcpy(rx + 32, body, c.position);
		t.cq.push_back({true, 0, uint32_t(32 + c.position), crt_gpu::error::ok});
		if (local_send)
			t.cq.push_back({false, 0, 0, crt_gpu::error::ok});
		assert(crt_gpu::progress(rpc, t) == crt_gpu::error::ok);
	}
};
int
main()
{
	{
		auto f = std::make_unique<transaction_fixture>();
		f->start();
		assert(tx_start(f->state, f->p, f->tx, f->rpc, f->clock, 1, 30) == status::busy);
		f->respond(0, false);
		result r{};
		bool   finished = true;
		assert(tx_drive(f->state, 2, false, r, finished) == status::again && !finished);
		assert(f->state.active);
		f->t.cq.push_back({false, 0, 0, crt_gpu::error::ok});
		assert(crt_gpu::progress(f->rpc, f->t) == crt_gpu::error::ok);
		// Cancellation after SEND reports the committed outcome.
		assert(tx_drive(f->state, 3, true, r, finished) == status::ok && finished);
		assert(r.code == status::ok && !r.flags && r.epoch == f->tx.epoch);
		assert(!f->state.active && f->calls[0].state == crt_gpu::call_state::free);
	}
	{
		auto f = std::make_unique<transaction_fixture>();
		f->start();
		result r{};
		bool   finished = false;
		assert(tx_drive(f->state, 2, true, r, finished) == status::ok && finished);
		assert(r.code == status::canceled && !r.flags && !f->state.active);
	}
	for (unsigned mode = 0; mode < 3; mode++) {
		auto f = std::make_unique<transaction_fixture>();
		f->start();
		f->respond(mode == 0 ? -2021 : 0, true, mode == 1, mode == 2 ? 8 : 7);
		result r{};
		bool   finished = false;
		assert(tx_drive(f->state, 2, false, r, finished) == status::recovery && finished);
		assert(r.flags == (needs_recovery | may_have_committed));
		assert(!f->state.active && f->rpc.fault == crt_gpu::error::recovery);
	}
	{
		auto f = std::make_unique<transaction_fixture>();
		f->start();
		assert(crt_gpu::progress(f->rpc, f->t) == crt_gpu::error::ok);
		result r{};
		bool   finished = true;
		assert(tx_drive(f->state, 30000000002ULL, false, r, finished) == status::recovery);
		assert(!finished && f->state.active &&
		       f->calls[0].state != crt_gpu::call_state::free);
	}
	{
		auto f              = std::make_unique<transaction_fixture>();
		f->tx.ops[0].oid.hi = (2ULL << 48) | (1ULL << 32); // replication unsupported
		assert(tx_start(f->state, f->p, f->tx, f->rpc, f->clock, 1, 30) == status::invalid);
		assert(!f->state.active && f->calls[0].state == crt_gpu::call_state::free);
		f->tx.ops[0].oid.hi = (1ULL << 48) | (1ULL << 32);
		std::swap(f->tx.ops[0], f->tx.ops[1]);
		assert(tx_start(f->state, f->p, f->tx, f->rpc, f->clock, 1, 30) == status::invalid);
	}
	{
		fixture f;
		auto    id = f.issue(opcode::fetch);
		f.send();
		f.reply();
		f.sent();
		assert(object_drive(f.engine, 2) == status::ok);
		result r{};
		assert(poll(f.q, id, r) == status::ok && r.epoch);
	}
	{
		auto f              = std::make_unique<transaction_fixture>();
		f->tx.target_count  = 2;
		f->tx.targets[1]    = f->tx.targets[0];
		f->tx.ops[0].target = 1;
		assert(tx_start(f->state, f->p, f->tx, f->rpc, f->clock, 1, 30) == status::invalid);
		f->tx.target_count  = 1;
		f->tx.ops[0].target = 0;
		f->tx.epoch         = UINT64_MAX;
		assert(tx_start(f->state, f->p, f->tx, f->rpc, f->clock, 1, 30) == status::invalid);
	}
	puts("GPU CPD: ordered validation, cancellation, SEND ownership, ambiguity and timeout "
	     "passed");
}
