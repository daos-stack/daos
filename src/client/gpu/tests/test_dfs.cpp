/*
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "object_fixture.h"
#include "../dfs.cuh"
#include <memory>
#include <vector>
static dg_object_plan
array_plan(uint32_t mode)
{
	dg_object_plan p = plan(mode == DG_PUNCH ? DG_UPDATE : mode);
	p.control        = mode == DG_PUNCH;
	if (mode == DG_PUNCH)
		mode = DG_UPDATE;
	p.array       = 1;
	p.dkey_length = 8;
	p.akey_length = 1;
	p.patch_count = 0;
	p.size        = 8;
	for (uint32_t k = DG_EPOCH; k <= DG_RECX_LENGTH; k++) {
		if ((p.control && k == DG_BULK) || k == DG_VALUE_SIZE ||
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
		binding.fetch      = array_plan(DG_FETCH);
		binding.update     = array_plan(DG_UPDATE);
		binding.punch      = array_plan(DG_PUNCH);
		query.abi          = DG_OBJECT_ABI;
		query.opcode       = 0x040a0009;
		query.map_version  = 7;
		query.size         = 16;
		query.epoch_offset = 8;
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
	query_reply(uint64_t size, dfs_engine *logical = nullptr)
	{
		auto          &state = logical ? *logical : file;
		uint8_t        body[512]{};
		crt_gpu::codec c(body, sizeof(body), false);
		c.prefix();
		c.integer(1, 1);
		c.integer(0, 1);
		c.integer(24, 2);
		c.integer(clock.last + 1, 8);
		c.integer(state.query_id, 8);
		c.integer(0, 4);
		c.integer(size ? 0 : uint32_t(-1005), 4);
		c.integer(7, 4);
		c.integer(state.epoch ? state.epoch : clock.last, 8);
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
		h.request_id   = state.query_id;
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
struct resize_model : dfs_fixture {
	uint8_t              scratch = 0;
	crt_gpu::region      registration[2];
	std::vector<uint8_t> contents    = std::vector<uint8_t>(256, 0);
	std::vector<bool>    present     = std::vector<bool>(256, false);
	uint64_t             far_index   = UINT64_MAX;
	uint8_t              far_value   = 0;
	bool                 far_present = false;
	unsigned             requests    = 0;
	resize_model()
	{
		registration[0]     = regions[0];
		registration[1]     = {reinterpret_cast<uintptr_t>(&scratch), 1, 3, 4, 3};
		leases.regions      = registration;
		leases.region_count = 2;
		file.scratch_buffer = 1;
		for (unsigned i = 0; i < 96; i++) {
			contents[i] = uint8_t(i * 17 + 3);
			present[i]  = !(i < 20 || (i >= 32 && i < 48));
		}
	}
	uint64_t
	size() const
	{
		if (far_present)
			return far_index + 1;
		for (size_t i = present.size(); i; i--)
			if (present[i - 1])
				return i;
		return 0;
	}
	result
	execute(opcode op, uint64_t offset, uint64_t length = 0, bool cancel_first = false)
	{
		ticket id{};
		assert((op == opcode::truncate
			    ? file_resize(file_queue, 0, 0, offset, id)
			    : file_punch(file_queue, 0, 0, offset, length, id)) == status::ok);
		for (unsigned step = 0; step < 500; step++) {
			drive();
			result r{};
			if (poll(file_queue, id, r) == status::ok) {
				assert(release(file_queue, id) == status::ok);
				return r;
			}
			if (file.phase == dfs_phase::query &&
			    calls[0].state == crt_gpu::call_state::queued) {
				requests++;
				send_current();
				query_reply(size());
			} else if (file.phase == dfs_phase::child &&
				   calls[0].state == crt_gpu::call_state::queued) {
				auto    &q   = tasks[0].request_slot->req;
				uint64_t key = 0;
				for (unsigned i = 0; i < 8; i++)
					key |= uint64_t(q.dkey[i]) << (8 * i);
				uint64_t start = (key - 1) * file.chunk_size + q.record_offset;
				requests++;
				bool punch = q.operation == opcode::punch;
				assert(!punch || !calls[0].lease_count);
				if (start >= contents.size()) {
					if (punch) {
						if (far_present && far_index >= start &&
						    far_index - start < q.length)
							far_present = false;
					} else {
						assert(q.length == 1);
						auto *data = reinterpret_cast<uint8_t *>(uintptr_t(
								 registration[q.buffer].address)) +
							     q.buffer_offset;
						if (q.operation == opcode::update) {
							far_present = true;
							far_index   = start;
							far_value   = *data;
						} else if (far_present && far_index == start)
							*data = far_value;
					}
				} else if (punch)
					for (unsigned i = 0; i < q.length; i++)
						present[start + i] = false;
				else {
					auto *data = reinterpret_cast<uint8_t *>(uintptr_t(
							 registration[q.buffer].address)) +
						     q.buffer_offset;
					for (unsigned i = 0; i < q.length; i++) {
						if (q.operation == opcode::update) {
							contents[start + i] = data[i];
							present[start + i]  = true;
						} else if (present[start + i])
							data[i] = contents[start + i];
					}
				}
				send_current();
				reply(0, 7, !punch);
				sent();
				if (cancel_first && punch) {
					assert(cancel(file_queue, id) == status::ok);
					cancel_first = false;
				}
			}
		}
		assert(false);
		return {};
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
	{
		std::vector<std::unique_ptr<dfs_fixture>> peers;
		object_engine                            *engines[4];
		dg_query_plan                             queries[4];
		for (unsigned i = 0; i < 4; i++) {
			peers.emplace_back(std::make_unique<dfs_fixture>());
			auto &p             = *peers.back();
			p.binding.fetch.tag = p.binding.update.tag = p.binding.punch.tag = i;
			p.query.tag                                                      = i;
			engines[i] = &p.engine;
			queries[i] = p.query;
		}
		auto &root    = *peers[0];
		auto &e       = root.file;
		e.shards      = engines;
		e.queries     = queries;
		e.shard_count = 4;
		for (auto &p : peers)
			p->regions[0].address = reinterpret_cast<uintptr_t>(root.memory);
		auto     id         = root.issue_file(opcode::read, 0, 64);
		unsigned query_seen = 0, chunk_seen = 0;
		for (unsigned step = 0; step < 150; step++) {
			auto rc = dfs_drive(e, 1);
			assert(rc == status::ok || rc == status::again);
			result r{};
			if (poll(root.file_queue, id, r) == status::ok)
				break;
			unsigned selected = 0;
			while (selected < 4 && e.objects != engines[selected])
				selected++;
			assert(selected < 4);
			auto &p = *peers[selected];
			if (e.phase == dfs_phase::query &&
			    p.calls[0].state == crt_gpu::call_state::queued) {
				uint64_t high = 0;
				for (uint64_t key = 1; key <= 4; key++)
					if (placement_group(key, 4) == selected)
						high = key * 16;
				p.send_current();
				p.query_reply(high, &e);
				query_seen++;
			} else if (e.phase == dfs_phase::child &&
				   p.calls[0].state == crt_gpu::call_state::queued) {
				auto &q = p.tasks[0].request_slot->req;
				assert(placement_group(q.buffer_offset / 16 + 1, 4) == selected &&
				       q.epoch == e.epoch);
				p.send_current();
				p.reply();
				p.sent();
				chunk_seen++;
			}
		}
		result r{};
		assert(poll(root.file_queue, id, r) == status::ok && r.bytes == 64 &&
		       r.code == status::ok);
		assert(query_seen == 4 && chunk_seen == 4);
	}
	{
		std::vector<std::unique_ptr<fixture>> peers;
		object_engine                        *engines[4];
		for (unsigned i = 0; i < 4; i++) {
			peers.emplace_back(std::make_unique<fixture>());
			engines[i] = &peers.back()->engine;
		}
		slot          slots[2]{};
		lane          lanes[1]{};
		context       queue{slots, lanes, 1, 2, {1}};
		object_router router{&queue, engines, 4, 0, nullptr, {}, 0};
		unsigned      visited = 0;
		for (unsigned n = 0; n < 128; n++) {
			uint8_t key[16] = {uint8_t(n)}, akey[16] = {1};
			ticket  id{};
			assert(object_io(queue, 0, opcode::update, 0, key, 16, akey, 16, 0, 0, 32,
					 id) == status::ok);
			for (unsigned step = 0; step < 12; step++) {
				auto rc = route_drive(router, 1);
				assert(rc == status::ok || rc == status::again);
				result r{};
				if (poll(queue, id, r) == status::ok) {
					assert(r.code == status::ok && r.bytes == 32);
					break;
				}
				unsigned selected = placement_group(object_hash(key, 16), 4);
				assert(router.selected == selected);
				visited |= 1u << selected;
				auto &p = *peers[selected];
				if (p.calls[0].state == crt_gpu::call_state::queued) {
					p.send();
					p.reply();
					p.sent();
				}
			}
			result r{};
			assert(poll(queue, id, r) == status::ok);
			assert(release(queue, id) == status::ok);
		}
		assert(visited == 15);
	}
	{
		dfs_fixture f;
		ticket      id{};
		assert(file_control(f.file_queue, 0, opcode::stat, 0, id) == status::ok);
		f.drive();
		f.send_current();
		f.query_reply(45);
		f.drive();
		result r{};
		assert(poll(f.file_queue, id, r) == status::ok && r.code == status::ok &&
		       r.value == 45 && !r.bytes);
		assert(release(f.file_queue, id) == status::ok);
		assert(file_control(f.file_queue, 0, opcode::sync, 0, id) == status::ok);
		f.drive();
		assert(poll(f.file_queue, id, r) == status::ok && r.code == status::ok && !r.bytes);
		assert(f.calls[0].state == crt_gpu::call_state::free);
	}
	for (uint64_t size :
	     {0ULL, 1ULL, 16ULL, 17ULL, 31ULL, 32ULL, 63ULL, 64ULL, 96ULL, 127ULL, 129ULL}) {
		resize_model m;
		auto         old     = m.contents;
		auto         visible = m.present;
		auto         r       = m.execute(opcode::truncate, size);
		assert(r.code == status::ok && !r.flags && !r.bytes && r.value == size &&
		       m.size() == size);
		for (unsigned i = 0; i < size; i++)
			assert((m.present[i] ? m.contents[i] : 0) ==
			       (i < 96 && visible[i] ? old[i] : 0));
	}
	{
		resize_model m;
		auto         r = m.execute(opcode::punch, 23, 11);
		assert(r.code == status::ok && r.bytes == 11 && !r.flags && m.size() == 96);
		for (unsigned i = 23; i < 34; i++)
			assert(!m.present[i]);
		r = m.execute(opcode::punch, 53, 100);
		assert(r.code == status::ok && r.bytes == 43 && !r.flags && m.size() == 53);
	}
	{
		resize_model m;
		for (unsigned i = 8; i < m.present.size(); i++)
			m.present[i] = false;
		m.present[7] = true;
		auto r       = m.execute(opcode::punch, 0, 8);
		assert(r.code == status::ok && r.bytes == 8 && m.size() == 0);
		r = m.execute(opcode::truncate, 0);
		assert(r.code == status::ok && !r.bytes && m.size() == 0);
	}
	{
		resize_model m;
		auto         r = m.execute(opcode::truncate, 17, 0, true);
		assert(r.code == status::canceled && !r.bytes && (r.flags & partial_io) &&
		       (r.flags & may_have_committed));
	}
	{
		resize_model m;
		m.far_index   = (1ULL << 48) + 5;
		m.far_present = true;
		m.far_value   = 99;
		auto r        = m.execute(opcode::truncate, 0);
		assert(r.code == status::ok && !m.size() && m.requests < 40);
		r = m.execute(opcode::truncate, (1ULL << 48) + 17);
		assert(r.code == status::ok && m.size() == (1ULL << 48) + 17 && !m.far_value &&
		       m.requests < 50);
	}
	{
		std::vector<std::unique_ptr<resize_model>> peers;
		object_engine                             *engines[4];
		dg_query_plan                              queries[4];
		for (unsigned i = 0; i < 4; i++) {
			peers.emplace_back(std::make_unique<resize_model>());
			auto &p             = *peers.back();
			p.binding.fetch.tag = p.binding.update.tag = p.binding.punch.tag = i;
			p.query.tag                                                      = i;
			engines[i] = &p.engine;
			queries[i] = p.query;
		}
		auto &root    = *peers[0];
		auto &e       = root.file;
		e.shards      = engines;
		e.queries     = queries;
		e.shard_count = 4;
		for (auto &p : peers) {
			p->registration[0] = root.registration[0];
			p->registration[1] = root.registration[1];
		}
		assert(dfs_valid(e));
		for (uint64_t wanted : {17ULL, 0ULL}) {
			ticket id{};
			assert(file_resize(root.file_queue, 0, 0, wanted, id) == status::ok);
			for (unsigned step = 0; step < 2000; step++) {
				auto rc = dfs_drive(e, 1);
				assert(rc == status::ok || rc == status::again);
				result r{};
				if (poll(root.file_queue, id, r) == status::ok)
					break;
				unsigned selected = 0;
				while (selected < 4 && e.objects != engines[selected])
					selected++;
				assert(selected < 4);
				auto &p = *peers[selected];
				if (e.phase == dfs_phase::query &&
				    p.calls[0].state == crt_gpu::call_state::queued) {
					uint64_t size = 0;
					for (size_t n = 0; n < root.present.size(); n++)
						if (root.present[n] &&
						    placement_group(n / 16 + 1, 4) == selected)
							size = n + 1;
					p.send_current();
					p.query_reply(size, &e);
				} else if (e.phase == dfs_phase::child &&
					   p.calls[0].state == crt_gpu::call_state::queued) {
					auto    &q   = p.tasks[0].request_slot->req;
					uint64_t key = 0;
					for (unsigned n = 0; n < 8; n++)
						key |= uint64_t(q.dkey[n]) << (8 * n);
					assert(placement_group(key, 4) == selected);
					uint64_t off = (key - 1) * 16 + q.record_offset;
					assert(off + q.length <= root.contents.size());
					bool punch = q.operation == opcode::punch;
					if (punch)
						for (unsigned n = 0; n < q.length; n++)
							root.present[off + n] = false;
					else {
						auto *data =
						    reinterpret_cast<uint8_t *>(uintptr_t(
							p.registration[q.buffer].address)) +
						    q.buffer_offset;
						for (unsigned n = 0; n < q.length; n++) {
							if (q.operation == opcode::update) {
								root.contents[off + n] = data[n];
								root.present[off + n]  = true;
							} else if (root.present[off + n])
								data[n] = root.contents[off + n];
						}
					}
					p.send_current();
					p.reply(0, 7, !punch);
					p.sent();
				}
			}
			result r{};
			assert(poll(root.file_queue, id, r) == status::ok && r.code == status::ok &&
			       !r.flags && !r.bytes && r.value == wanted && root.size() == wanted);
			assert(release(root.file_queue, id) == status::ok);
		}
	}
	{
		resize_model m;
		m.registration[0]     = m.registration[1];
		m.leases.region_count = 1;
		m.file.scratch_buffer = 0;
		auto r                = m.execute(opcode::truncate, 17);
		assert(r.code == status::ok && !r.bytes && m.size() == 17);
		ticket t{};
		assert(file_io(m.file_queue, 0, opcode::read, 0, 0, 0, 0, 1, t) == status::ok);
		m.drive();
		assert(poll(m.file_queue, t, r) == status::ok && r.code == status::invalid);
	}
	puts("GPU DFS: chunk splitting, sparse holes, pinned epochs, EOF, cancellation, partial "
	     "errors and timeout ownership passed");
}
