/*
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "object_fixture.h"
#include "../dfs.cuh"
static dg_object_plan
array_plan(uint32_t mode)
{
	dg_object_plan p = plan(mode);
	p.array          = 1;
	p.dkey_length    = 8;
	p.akey_length    = 1;
	p.patch_count    = 0;
	p.size           = 8;
	for (uint32_t k = DG_EPOCH; k <= DG_RECX_LENGTH; k++) {
		if (k == DG_VALUE_SIZE ||
		    (mode == DG_FETCH && (k == DG_DTI_UUID || k == DG_DTI_HLC)))
			continue;
		uint32_t n                 = k == DG_DKEY       ? 8
					     : k == DG_AKEY     ? 1
					     : k == DG_DTI_UUID ? 16
					     : k == DG_BULK     ? 44
								: 8;
		p.patches[p.patch_count++] = {k, p.size, n};
		p.size += n;
	}
	assert(plan_valid(p));
	return p;
}
struct dfs_fixture : fixture {
	slot          file_slots[2]{};
	lane          file_lanes[1]{};
	context       file_queue{file_slots, file_lanes, 1, 2, {1}};
	dg_query_plan query{};
	dfs_engine    file{};
	dfs_fixture()
	{
		binding.fetch     = array_plan(DG_FETCH);
		binding.update    = array_plan(DG_UPDATE);
		query.abi         = DG_OBJECT_ABI;
		query.opcode      = 0x040a0009;
		query.map_version = 7;
		query.size        = 8;
		memcpy(query.bytes, "CRTP\1\0\0\0", 8);
		file.queue      = &file_queue;
		file.objects    = &engine;
		file.query      = &query;
		file.chunk_size = 16;
		file.readable = file.writable = 1;
		assert(dfs_valid(file));
	}
	ticket
	issue_file(opcode op, uint64_t offset, uint64_t size)
	{
		ticket id{};
		assert(file_io(file_queue, 0, op, 0, offset, 0, 0, size, id) == status::ok);
		return id;
	}
	void
	query_reply(uint64_t size)
	{
		uint8_t        body[512]{};
		crt_gpu::codec c(body, sizeof(body), false);
		c.prefix();
		c.integer(1, 1);
		c.integer(0, 1);
		c.integer(24, 2);
		c.integer(clock.last + 1, 8);
		c.integer(file.query_id, 8);
		c.integer(0, 4);
		c.integer(size ? 0 : uint32_t(-1005), 4);
		c.integer(7, 4);
		c.integer(clock.last, 8);
		c.integer(0, 8);
		c.integer(size ? 8 : 0, 8);
		if (size) {
			uint64_t key = (size - 1) / 16 + 1;
			auto    *p   = c.span(8);
			for (unsigned i = 0; i < 8; i++)
				p[i] = uint8_t(key >> (8 * i));
		}
		c.integer(0, 8);
		c.integer(0, 8);
		c.integer(size ? (size - 1) % 16 + 1 : 0, 8);
		for (unsigned i = 0; i < 10; i++)
			c.integer(0, 8); // EC recxs, max epoch, comm_out
		crt_native_header h{};
		h.type         = CRT_NATIVE_REPLY;
		h.request_id   = file.query_id;
		h.opcode       = query.opcode;
		h.payload_size = uint32_t(c.position);
		assert(crt_gpu::envelope(rx, 1024, h, false));
		memcpy(rx + 32, body, c.position);
		t.cq.push_back({true, 0, uint32_t(32 + c.position), crt_gpu::error::ok});
		assert(crt_gpu::progress(rpc, t) == crt_gpu::error::ok);
		sent();
	}
	void
	drive()
	{
		auto rc = dfs_drive(file, 1);
		assert(rc == status::ok || rc == status::again);
	}
	void
	send_current()
	{
		assert(crt_gpu::progress(rpc, t) == crt_gpu::error::ok);
	}
	void
	finish_chunk(int rc = 0)
	{
		reply(rc);
		sent();
		drive();
	}
};
int
main()
{
	uint64_t key, record, length;
	assert(dfs_extent(16, 15, 34, key, record, length) && key == 1 && record == 15 &&
	       length == 1);
	assert(dfs_extent(16, 16, 34, key, record, length) && key == 2 && record == 0 &&
	       length == 16);
	assert(!dfs_extent(0, 0, 1, key, record, length));
	assert(!dfs_extent(1, UINT64_MAX, 1, key, record, length));
	{
		dfs_fixture f;
		auto        id     = f.issue_file(opcode::write, 7, 40);
		unsigned    chunks = 0;
		for (unsigned step = 0; step < 30; step++) {
			f.drive();
			result r{};
			if (poll(f.file_queue, id, r) == status::ok) {
				assert(r.code == status::ok && r.bytes == 40 && !r.flags);
				break;
			}
			if (f.file.phase == dfs_phase::child &&
			    f.calls[0].state == crt_gpu::call_state::queued) {
				auto &q = f.tasks[0].request_slot->req;
				assert(q.buffer_offset == f.file.finished && q.length <= 16 &&
				       q.record_offset < 16);
				f.send_current();
				f.finish_chunk();
				chunks++;
			}
		}
		assert(chunks == 3);
		result r{};
		assert(poll(f.file_queue, id, r) == status::ok && r.bytes == 40);
	}
	for (uint64_t size : {uint64_t(0), uint64_t(5), uint64_t(45)}) {
		dfs_fixture f;
		memset(f.memory, 0xa5, 64);
		auto id = f.issue_file(opcode::read, 5, 56);
		f.drive();
		assert(f.file.phase == dfs_phase::query);
		f.send_current();
		f.query_reply(size);
		for (unsigned step = 0; step < 50; step++) {
			f.drive();
			result r{};
			if (poll(f.file_queue, id, r) == status::ok)
				break;
			if (f.file.phase == dfs_phase::child &&
			    f.calls[0].state == crt_gpu::call_state::queued) {
				auto &q = f.tasks[0].request_slot->req;
				assert(q.epoch == f.file.epoch && q.epoch != UINT64_MAX);
				// Simulate server RDMA skipping holes, writing only offsets
				// [10,25).
				for (unsigned b = 0; b < q.length; b++) {
					uint64_t file_offset = 5 + q.buffer_offset + b;
					if (file_offset >= 10 && file_offset < 25)
						f.memory[q.buffer_offset + b] = 0x72;
				}
				f.send_current();
				f.finish_chunk();
			}
		}
		result r{};
		assert(poll(f.file_queue, id, r) == status::ok && r.code == status::ok &&
		       r.bytes == (size > 5 ? size - 5 : 0));
		for (unsigned i = 0; i < 64; i++)
			assert(f.memory[i] == (i >= r.bytes                ? 0xa5
					       : i + 5 >= 10 && i + 5 < 25 ? 0x72
									   : 0));
	}
	{
		dfs_fixture f;
		auto        id = f.issue_file(opcode::write, 7, 40);
		f.drive();
		f.send_current();
		f.finish_chunk();
		f.drive();
		assert(f.file.finished == 9);
		f.send_current();
		f.reply(-1006);
		f.sent();
		assert(dfs_drive(f.file, 1) == status::recovery);
		result ready{};
		assert(poll(f.file_queue, id, ready) ==
		       status::ok); // no extra progress after recovery
		assert(dfs_drive(f.file, 1) == status::recovery);
		result r{};
		assert(poll(f.file_queue, id, r) == status::ok && r.code == status::backend &&
		       r.backend_rc == -1006 && r.bytes == 9);
		assert((r.flags & (needs_recovery | may_have_committed | partial_io)) ==
		       (needs_recovery | may_have_committed | partial_io));
		assert(!load(f.file_queue.accepting));
	}
	{
		dfs_fixture f;
		auto        id = f.issue_file(opcode::read, 0, 32);
		f.drive();
		f.send_current();
		assert(dfs_drive(f.file, 30000000002ULL) == status::recovery);
		result r{};
		assert(poll(f.file_queue, id, r) == status::again &&
		       release(f.file_queue, id) == status::busy);
		assert(!load(f.file_queue.accepting));
	}
	{
		dfs_fixture f;
		auto        id = f.issue_file(opcode::write, 7, 40);
		f.drive();
		f.send_current();
		assert(cancel(f.file_queue, id) == status::ok);
		f.finish_chunk();
		f.drive();
		result r{};
		assert(poll(f.file_queue, id, r) == status::ok && r.code == status::canceled &&
		       r.bytes == 9 && (r.flags & partial_io));
	}
	{
		dfs_fixture f;
		f.file.writable = 0;
		auto id         = f.issue_file(opcode::write, 0, 16);
		f.drive();
		result r{};
		assert(poll(f.file_queue, id, r) == status::ok && r.code == status::unsupported);
		assert(f.calls[0].state == crt_gpu::call_state::free);
	}
	{
		dfs_fixture f;
		auto        id = f.issue_file(opcode::read, 0, 65);
		f.drive();
		result r{};
		assert(poll(f.file_queue, id, r) == status::ok && r.code == status::invalid);
		assert(f.calls[0].state == crt_gpu::call_state::free);
	}
	for (auto op : {opcode::read, opcode::write}) {
		dfs_fixture f;
		auto        id = f.issue_file(op, 0, 0);
		f.drive();
		result r{};
		assert(poll(f.file_queue, id, r) == status::ok && r.code == status::ok &&
		       r.bytes == 0);
		assert(f.calls[0].state == crt_gpu::call_state::free);
	}
	puts("GPU DFS: chunk splitting, sparse holes, pinned epochs, EOF, cancellation, partial "
	     "errors and timeout ownership passed");
}
