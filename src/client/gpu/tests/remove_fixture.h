/*
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef DAOS_GPU_TEST_REMOVE_FIXTURE_H
#define DAOS_GPU_TEST_REMOVE_FIXTURE_H

#include "namespace_fixture.h"
#include <string>
struct remove_wire : fixture {
	std::vector<uint8_t> large_tx, large_rx, large_replies;
	remove_wire()
	    : large_tx(DG_TRANSACTION_FRAME), large_rx(2 * DG_TRANSACTION_FRAME),
	      large_replies(DG_TRANSACTION_FRAME)
	{
		rpc.depth         = 1;
		rpc.receive_count = 2;
		rpc.frame_size    = DG_TRANSACTION_FRAME;
		rpc.tx            = large_tx.data();
		rpc.rx            = large_rx.data();
		rpc.replies       = large_replies.data();
	}
	void
	deliver(const uint8_t *body, uint32_t bytes, bool bulk_ack, bool local_send)
	{
		crt_native_header h{};
		h.type          = CRT_NATIVE_REPLY;
		h.request_id    = calls[0].id;
		h.opcode        = calls[0].opcode;
		h.payload_size  = bytes;
		h.release_count = bulk_ack ? 1 : 0;
		assert(crt_gpu::envelope(rpc.rx, rpc.frame_size, h, false));
		memcpy(rpc.rx + 32, body, bytes);
		if (bulk_ack) {
			crt_gpu::codec a(rpc.rx + 32 + bytes, 8, false);
			a.integer(exports[0].descriptor.lease_id, 8);
		}
		t.cq.push_back(
		    {true, 0, uint32_t(32 + bytes + (bulk_ack ? 8 : 0)), crt_gpu::error::ok});
		if (local_send)
			t.cq.push_back({false, 0, 0, crt_gpu::error::ok});
		assert(crt_gpu::progress(rpc, t) == crt_gpu::error::ok);
	}
};
struct remove_fixture : namespace_fixture {
	namespace_removal   removal{};
	dg_transaction_plan prototype{DG_TRANSACTION_ABI, 7, 0x040a0012, {1}, {2}, {3}};
	dg_directory_plan   enumeration{};
	std::vector<std::unique_ptr<remove_wire>> wires;
	std::vector<namespace_route>              routes;
	namespace_files                           file_cache{};
	namespace_inode                           victim{};
	int                                       nonempty_shard = -1;
	unsigned metadata_requests = 0, enum_requests = 0, commits = 0;
	bool     absent = false;
	remove_fixture(unsigned count = 1, bool directory = false) : routes(count)
	{
		map.target_count            = count;
		map.domains[0].target_count = count;
		handles[0].inode.oid.hi     = (1ULL << 48) | (65535ULL << 32);
		victim.oid                  = {99,
					       (1ULL << 48) | (65535ULL << 32) | (directory ? 0 : (13ULL << 56))};
		victim.mode                 = directory ? 0040755 : 0100644;
		victim.chunk_size           = 1048576;
		for (unsigned i = 0; i < count; i++) {
			map.targets[i].id   = 23 + 7 * i;
			map.targets[i].rank = 7 + i / 4;
			map.targets[i].tag  = i % 4;
			wires.emplace_back(std::make_unique<remove_wire>());
			auto &w              = *wires.back();
			w.regions[0].address = reinterpret_cast<uintptr_t>(inode);
			w.regions[0].length  = sizeof(inode);
			routes[i].requests   = &w.rpc;
		}
		for (unsigned i = 1; i < 3; i++) {
			handles[i].occupied = true;
			handles[i].inode    = victim;
		}
		file_cache.bound_oid      = victim.oid;
		file_cache.bound_valid    = true;
		ns.files                  = &file_cache;
		ns.removal                = &removal;
		ns.transaction_plan       = &prototype;
		ns.directory_plan         = &enumeration;
		ns.sessions               = routes.data();
		enumeration.abi           = DG_OBJECT_ABI;
		enumeration.version       = 7;
		enumeration.opcode        = 0x040a0002;
		enumeration.size          = 160;
		enumeration.oid_offset    = 8;
		enumeration.epoch_offset  = 32;
		enumeration.anchor_offset = 40;
		memcpy(enumeration.bytes, "CRTP\1\0\0\0", 8);
	}
	ticket
	start(opcode op = opcode::unlink)
	{
		ticket id{};
		assert(namespace_request(outer, 0, op, 1u << 16, "remove", 6, 0, id) == status::ok);
		auto rc = namespace_drive(ns, 1);
		assert(rc == status::ok || rc == status::again || rc == status::recovery);
		return id;
	}
	remove_wire &
	wire(crt_gpu::rpc *p)
	{
		for (auto &w : wires)
			if (&w->rpc == p)
				return *w;
		assert(false);
		return *wires[0];
	}
	void
	header(crt_gpu::codec &c, remove_wire &w)
	{
		c.prefix();
		c.integer(1, 1);
		c.integer(0, 1);
		c.integer(24, 2);
		c.integer(clock.last + 1, 8);
		c.integer(w.calls[0].id, 8);
		c.integer(0, 4);
	}
	void
	metadata(bool local_send = true)
	{
		auto &w = wire(engine.rpc);
		assert(crt_gpu::progress(w.rpc, w.t) == crt_gpu::error::ok);
		inode_encode(victim, inode);
		uint8_t        body[512]{};
		crt_gpu::codec c(body, sizeof(body), false);
		header(c, w);
		c.integer(absent ? uint32_t(-1005) : 0, 4);
		c.integer(7, 4);
		c.integer(clock.last, 8);
		c.integer(1, 8);
		c.integer(1, 8);
		c.integer(1, 8);
		c.integer(88, 8);
		c.integer(0, 8);
		c.integer(1, 8);
		c.integer(1, 4);
		for (unsigned i = 0; i < 8; i++)
			c.integer(0, 8);
		w.deliver(body, uint32_t(c.position), true, local_send);
		metadata_requests++;
	}
	void
	enum_reply(bool local_send = true, bool wrong_epoch = false)
	{
		auto &d = removal.enumeration;
		auto &w = wire(d.rpc);
		assert(crt_gpu::progress(w.rpc, w.t) == crt_gpu::error::ok);
		bool        occupied = int(d.cursor.shard) == nonempty_shard;
		std::string name     = "entry";
		while (occupied &&
		       placement_group(object_hash(reinterpret_cast<const uint8_t *>(name.data()),
						   uint32_t(name.size())),
				       d.shards) != d.cursor.shard)
			name += 'x';
		uint8_t        body[1024]{};
		crt_gpu::codec c(body, sizeof(body), false);
		header(c, w);
		c.integer(0, 4);
		c.integer(7, 4);
		c.integer(d.epoch + (wrong_epoch ? 1 : 0), 8);
		c.integer(occupied ? 1 : 0, 4);
		c.integer(0, 4);
		c.integer(occupied ? name.size() : 0, 8);
		for (unsigned a = 0; a < 3; a++) {
			auto *p = c.span(DG_DIRECTORY_ANCHOR_SIZE);
			assert(p);
			if (a == 1)
				p[0] = 3;
		}
		c.integer(occupied ? 1 : 0, 8);
		if (occupied) {
			c.integer(name.size(), 8);
			c.integer(0, 4);
		}
		c.integer(1, 4);
		c.integer(occupied ? 1 : 0, 4);
		c.integer(occupied ? name.size() : 0, 8);
		if (occupied) {
			auto *p = c.span(name.size());
			assert(p);
			memcpy(p, name.data(), name.size());
		}
		for (unsigned i = 0; i < 8; i++)
			c.integer(0, 8);
		w.deliver(body, uint32_t(c.position), false, local_send);
		enum_requests++;
	}
	void
	committed(int32_t backend = 0, bool local_send = true, bool wrong_epoch = false)
	{
		auto &s = removal.commit;
		auto &w = wire(s.rpc);
		assert(crt_gpu::progress(w.rpc, w.t) == crt_gpu::error::ok);
		uint8_t        body[128]{};
		crt_gpu::codec c(body, sizeof(body), false);
		header(c, w);
		c.integer(0, 4);
		c.integer(7, 4);
		c.integer(1, 8);
		c.integer(removal.transaction.epoch + (wrong_epoch ? 1 : 0), 8);
		c.integer(1, 8);
		c.integer(uint32_t(backend), 4);
		w.deliver(body, uint32_t(c.position), false, local_send);
		commits++;
	}
	status
	step()
	{
		auto rc = namespace_drive(ns, 2);
		if (removal.phase == remove_phase::fetch && tasks[0].request_slot &&
		    wire(engine.rpc).calls[0].state == crt_gpu::call_state::queued)
			metadata();
		if (removal.phase == remove_phase::enumerate && removal.enumeration.waiting &&
		    wire(removal.enumeration.rpc).calls[0].state == crt_gpu::call_state::queued)
			enum_reply();
		return rc;
	}
	void
	reach_commit()
	{
		for (unsigned i = 0;
		     i < 4 * map.target_count + 20 && removal.phase != remove_phase::wait; i++) {
			auto rc = step();
			assert(rc == status::ok || rc == status::again);
		}
		assert(removal.phase == remove_phase::wait && removal.commit.active);
		assert(commits == 0);
	}
	result
	finish(ticket id)
	{
		result r{};
		for (unsigned i = 0;
		     i < 4 * map.target_count + 20 && poll(outer, id, r) == status::again; i++) {
			auto rc = step();
			assert(rc == status::ok || rc == status::again);
		}
		assert(poll(outer, id, r) == status::ok);
		assert(release(outer, id) == status::ok);
		return r;
	}
};

#endif
