/*
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "namespace_fixture.h"
static dg_object_plan
file_test_plan(uint32_t mode, dg_rebind_offsets &offsets)
{
	dg_object_plan p = plan(mode == DG_PUNCH ? DG_UPDATE : mode);
	p.array          = 1;
	p.control        = mode == DG_PUNCH;
	p.dkey_length    = 8;
	p.akey_length    = 1;
	p.patch_count    = 0;
	p.size           = 8;
	for (uint32_t k = DG_EPOCH; k <= DG_RECX_LENGTH; k++) {
		if (k == DG_VALUE_SIZE || (p.control && k == DG_BULK) ||
		    (mode == DG_FETCH && (k == DG_DTI_UUID || k == DG_DTI_HLC)))
			continue;
		uint32_t n = k == DG_AKEY ? 1 : k == DG_DTI_UUID ? 16 : k == DG_BULK ? 44 : 8;
		p.patches[p.patch_count++] = {k, p.size, n};
		p.size += n;
	}
	offsets = {p.size, p.size + 24};
	p.size += 28;
	assert(plan_valid(p));
	return p;
}
struct namespace_file_fixture : namespace_fixture {
	std::unique_ptr<namespace_files> files = std::make_unique<namespace_files>();
	dg_file_plan                     prototype{};
	uint8_t                          payload[128]{};
	crt_gpu::region                  registration[2]{};
	struct data {
		uint8_t bytes[256]{};
		bool    present[256]{};
	} data[2];
	dg_oid                                identities[2]{};
	uint32_t                              file_handles[2]{};
	unsigned                              queries = 0, chunks = 0;
	fixture                              *wires[4]{};
	namespace_route                       routes[4]{};
	std::vector<std::unique_ptr<fixture>> peers;
	uint32_t                              visited = 0;
	namespace_file_fixture(unsigned target_count = 1)
	{
		prototype.binding.fetch    = file_test_plan(DG_FETCH, prototype.fetch);
		prototype.binding.update   = file_test_plan(DG_UPDATE, prototype.update);
		prototype.binding.punch    = file_test_plan(DG_PUNCH, prototype.punch);
		prototype.binding.writable = 1;
		auto &q                    = prototype.query;
		q.abi                      = DG_OBJECT_ABI;
		q.opcode                   = 0x040a0009;
		q.map_version              = 7;
		q.size                     = 40;
		q.epoch_offset             = 8;
		q.oid_offset               = 16;
		memcpy(q.bytes, "CRTP\1\0\0\0", 8);
		registration[0] = {reinterpret_cast<uintptr_t>(payload), sizeof(payload), 1, 2, 3};
		registration[1] = {reinterpret_cast<uintptr_t>(inode), sizeof(inode), 3, 4, 3};
		leases.regions  = registration;
		leases.region_count = 2;
		ns.buffer           = 1;
		ns.chunk_size       = 16;
		ns.files            = files.get();
		ns.file_plan        = &prototype;
		files->queue        = {&files->request_slot, &files->request_lane, 1, 1, {1}};
		wires[0]            = this;
		map.target_count    = target_count;
		map.domains[0].target_count = target_count;
		for (unsigned i = 0; i < target_count; i++) {
			map.targets[i].tag = i;
			if (i) {
				peers.emplace_back(std::make_unique<fixture>());
				wires[i]                      = peers.back().get();
				wires[i]->leases.regions      = registration;
				wires[i]->leases.region_count = 2;
			}
			routes[i].requests = &wires[i]->rpc;
		}
		ns.sessions = routes;
		if (target_count > 1) {
			ns.allocator.lease.file_hi =
			    (13ULL << 56) | (1ULL << 48) | (65535ULL << 32);
			uint32_t layout[DG_LAYOUT_TARGETS]{}, count = 0;
			for (;;) {
				assert(layout_place(map, handles[0].inode.oid, 7, layout,
						    DG_LAYOUT_TARGETS, count) == status::ok);
				if (!layout[0])
					break;
				handles[0].inode.oid.lo++;
			}
		}
		for (unsigned i = 0; i < 2; i++) {
			auto id = issue(opcode::create);
			auto r  = finish(id);
			assert(r.code == status::ok);
			file_handles[i] = uint32_t(r.value);
			identities[i]   = namespace_find(ns, file_handles[i])->inode.oid;
		}
		assert(identities[0].hi != identities[1].hi);
	}
	unsigned
	selected_file()
	{
		auto       &d = files->dispatcher;
		const auto &p = d.objects->bindings[0].fetch;
		dg_oid      oid{inode_load(p.bytes + prototype.fetch.oid, 8),
                           inode_load(p.bytes + prototype.fetch.oid + 8, 8)};
		for (unsigned i = 0; i < 2; i++)
			if (identities[i].lo == oid.lo && identities[i].hi == oid.hi)
				return i;
		assert(false);
		return 0;
	}
	uint64_t
	size(unsigned i, uint32_t shard = UINT32_MAX)
	{
		for (unsigned b = 256; b; b--)
			if (data[i].present[b - 1] &&
			    (shard == UINT32_MAX ||
			     placement_group((b - 1) / 16 + 1, files->dispatcher.shard_count) ==
				 shard))
				return b;
		return 0;
	}
	void
	query_reply(fixture &wire, uint64_t size)
	{
		auto          &d = files->dispatcher;
		uint8_t        body[512]{};
		crt_gpu::codec c(body, sizeof(body), false);
		c.prefix();
		c.integer(1, 1);
		c.integer(0, 1);
		c.integer(24, 2);
		c.integer(clock.last + 1, 8);
		c.integer(d.query_id, 8);
		c.integer(0, 4);
		c.integer(size ? 0 : uint32_t(-1005), 4);
		c.integer(7, 4);
		c.integer(d.epoch ? d.epoch : clock.last, 8);
		c.integer(0, 8);
		c.integer(size ? 8 : 0, 8);
		if (size) {
			uint64_t key = (size - 1) / 16 + 1;
			auto    *p   = c.span(8);
			for (unsigned b = 0; b < 8; b++)
				p[b] = uint8_t(key >> (b * 8));
		}
		c.integer(0, 8);
		c.integer(0, 8);
		c.integer(size ? (size - 1) % 16 + 1 : 0, 8);
		for (unsigned i = 0; i < 10; i++)
			c.integer(0, 8);
		crt_native_header h{};
		h.type         = CRT_NATIVE_REPLY;
		h.request_id   = d.query_id;
		h.opcode       = d.query->opcode;
		h.payload_size = uint32_t(c.position);
		assert(crt_gpu::envelope(wire.rx, 1024, h, false));
		memcpy(wire.rx + 32, body, c.position);
		wire.t.cq.push_back({true, 0, uint32_t(32 + c.position), crt_gpu::error::ok});
		assert(crt_gpu::progress(wire.rpc, wire.t) == crt_gpu::error::ok);
		wire.sent();
	}
	void
	service(int32_t error = 0)
	{
		if (!ns.file_active)
			return;
		auto    &d        = files->dispatcher;
		unsigned endpoint = 0;
		while (endpoint < map.target_count && &wires[endpoint]->rpc != d.objects->rpc)
			endpoint++;
		assert(endpoint < map.target_count);
		auto &wire = *wires[endpoint];
		if (wire.calls[0].state != crt_gpu::call_state::queued)
			return;
		unsigned file = selected_file();
		assert(crt_gpu::progress(wire.rpc, wire.t) == crt_gpu::error::ok);
		if (d.phase == dfs_phase::query) {
			queries++;
			query_reply(wire, size(file, d.query_cursor));
			return;
		}
		assert(d.phase == dfs_phase::child && tasks[0].request_slot);
		auto    &q   = tasks[0].request_slot->req;
		uint64_t key = inode_load(q.dkey, 8), start = (key - 1) * 16 + q.record_offset;
		assert(start + q.length <= 256);
		bool punch = q.operation == opcode::punch;
		assert(!punch || !wire.calls[0].lease_count);
		uint32_t shard = placement_group(key, d.shard_count);
		assert(d.objects == &files->engines[shard]);
		uint32_t layout[DG_LAYOUT_TARGETS]{}, count = 0;
		assert(layout_place(map, identities[file], 7, layout, DG_LAYOUT_TARGETS, count) ==
		       status::ok);
		assert(layout[shard] == endpoint);
		visited |= 1u << endpoint;
		auto *buffer =
		    reinterpret_cast<uint8_t *>(uintptr_t(registration[q.buffer].address)) +
		    q.buffer_offset;
		if (!error)
			for (unsigned i = 0; i < q.length; i++) {
				if (punch)
					data[file].present[start + i] = false;
				else if (q.operation == opcode::update) {
					data[file].bytes[start + i]   = buffer[i];
					data[file].present[start + i] = true;
				} else if (data[file].present[start + i])
					buffer[i] = data[file].bytes[start + i];
			}
		chunks++;
		if (&wire != this) {
			wire.tasks[0] = tasks[0];
			wire.clock    = clock;
		}
		wire.reply(error, 7, !punch);
		wire.sent();
		if (&wire != this)
			wire.tasks[0] = {};
	}
	result
	execute(opcode op, unsigned file, uint64_t offset = 0, uint64_t length = 0,
		bool cancel_after_chunk = false, uint32_t buffer = 0)
	{
		ticket id{};
		auto   issued =
                    op == opcode::stat || op == opcode::sync
			  ? file_control(outer, 0, op, file_handles[file], id)
		      : op == opcode::truncate ? file_resize(outer, 0, file_handles[file], offset, id)
		      : op == opcode::punch
			  ? file_punch(outer, 0, file_handles[file], offset, length, id)
			  : file_io(outer, 0, op, file_handles[file], offset, buffer, 0, length, id);
		assert(issued == status::ok);
		for (unsigned step = 0; step < 1000; step++) {
			auto rc = namespace_drive(ns, 1);
			assert(rc == status::ok || rc == status::again);
			result r{};
			if (poll(outer, id, r) == status::ok) {
				assert(release(outer, id) == status::ok);
				return r;
			}
			unsigned before = chunks;
			service();
			if (cancel_after_chunk && chunks > before) {
				assert(cancel(outer, id) == status::ok);
				cancel_after_chunk = false;
			}
		}
		assert(false);
		return {};
	}
};
int
main()
{
	auto f = std::make_unique<namespace_file_fixture>();
	for (unsigned i = 0; i < sizeof(f->payload); i++)
		f->payload[i] = uint8_t(i + 11);
	auto r = f->execute(opcode::write, 0, 7, 40);
	assert(r.code == status::ok && r.bytes == 40 && !r.flags && f->chunks == 3);
	memset(f->payload, 0x72, sizeof(f->payload));
	r = f->execute(opcode::write, 1, 0, 24);
	assert(r.code == status::ok && r.bytes == 24);
	r = f->execute(opcode::stat, 0);
	assert(r.code == status::ok && r.value == 47);
	r = f->execute(opcode::stat, 1);
	assert(r.code == status::ok && r.value == 24);
	memset(f->payload, 0xa5, sizeof(f->payload));
	r = f->execute(opcode::read, 0, 0, 64);
	assert(r.code == status::ok && r.bytes == 47);
	for (unsigned i = 0; i < 64; i++)
		assert(f->payload[i] == (i >= 47 ? 0xa5 : i < 7 ? 0 : i - 7 + 11));
	r = f->execute(opcode::punch, 0, 10, 5);
	assert(r.code == status::ok && r.bytes == 5);
	r = f->execute(opcode::truncate, 0, 17);
	assert(r.code == status::ok && r.value == 17);
	r = f->execute(opcode::truncate, 0, 80);
	assert(r.code == status::ok && r.value == 80);
	memset(f->payload, 0xa5, sizeof(f->payload));
	r = f->execute(opcode::read, 0, 0, 100);
	assert(r.code == status::ok && r.bytes == 80);
	for (unsigned i = 0; i < 100; i++)
		assert(f->payload[i] == (i >= 80                                    ? 0xa5
					 : i >= 7 && i < 17 && !(i >= 10 && i < 15) ? i - 7 + 11
										    : 0));
	r = f->execute(opcode::truncate, 0, 0);
	assert(r.code == status::ok && !f->size(0));
	r = f->execute(opcode::sync, 0);
	assert(r.code == status::ok && !r.bytes);
	r = f->execute(opcode::read, 0, 0, 1, false, 1);
	assert(r.code == status::invalid); // private buffer
	r = f->execute(opcode::write, 0, 0, 64, true);
	assert(r.code == status::canceled && r.bytes == 16 && (r.flags & partial_io));
	f->ns.writable = false;
	r              = f->execute(opcode::write, 0, 0, 1);
	assert(r.code == status::backend && r.backend_rc == -1001);
	f->ns.writable = true;
	ticket close{}, io{};
	assert(namespace_close(f->outer, 0, f->file_handles[0], close) == status::ok);
	assert(namespace_drive(f->ns, 1) == status::ok);
	assert(poll(f->outer, close, r) == status::ok && r.code == status::ok);
	assert(release(f->outer, close) == status::ok);
	assert(file_io(f->outer, 0, opcode::read, f->file_handles[0], 0, 0, 0, 1, io) ==
	       status::ok);
	assert(namespace_drive(f->ns, 1) == status::ok);
	assert(poll(f->outer, io, r) == status::ok && r.code == status::stale);
	assert(release(f->outer, io) == status::ok);
	auto multi = std::make_unique<namespace_file_fixture>(4);
	for (unsigned i = 0; i < 128; i++)
		multi->payload[i] = uint8_t(i + 1);
	r = multi->execute(opcode::write, 0, 0, 120);
	assert(r.code == status::ok && r.bytes == 120 && (multi->visited & (multi->visited - 1)));
	memset(multi->payload, 0xa5, 128);
	unsigned queries = multi->queries;
	r                = multi->execute(opcode::read, 0, 0, 128);
	assert(r.code == status::ok && r.bytes == 120 && multi->queries == queries + 4);
	for (unsigned i = 0; i < 128; i++)
		assert(multi->payload[i] == (i < 120 ? i + 1 : 0xa5));
	r = multi->execute(opcode::truncate, 0, 17);
	assert(r.code == status::ok && r.value == 17);
	r = multi->execute(opcode::stat, 0);
	assert(r.code == status::ok && r.value == 17);
	// A close submitted behind active data I/O cannot retire its handle early.
	auto   ordered = std::make_unique<namespace_file_fixture>();
	ticket transfer{}, queued_close{};
	assert(file_io(ordered->outer, 0, opcode::write, ordered->file_handles[0], 7, 0, 0, 40,
		       transfer) == status::ok);
	assert(namespace_close(ordered->outer, 0, ordered->file_handles[0], queued_close) ==
	       status::ok);
	for (unsigned step = 0; step < 100; step++) {
		auto rc = namespace_drive(ordered->ns, 1);
		assert(rc == status::ok || rc == status::again);
		assert(poll(ordered->outer, queued_close, r) == status::again);
		assert(namespace_find(ordered->ns, ordered->file_handles[0]));
		if (poll(ordered->outer, transfer, r) == status::ok)
			break;
		ordered->service();
	}
	assert(poll(ordered->outer, transfer, r) == status::ok && r.bytes == 40);
	assert(release(ordered->outer, transfer) == status::ok);
	assert(namespace_drive(ordered->ns, 1) == status::ok);
	assert(poll(ordered->outer, queued_close, r) == status::ok &&
	       !namespace_find(ordered->ns, ordered->file_handles[0]));
	assert(release(ordered->outer, queued_close) == status::ok);
	// Propagate an accepted, partial write failure all the way to the outer ticket.
	auto failed = std::make_unique<namespace_file_fixture>();
	assert(file_io(failed->outer, 0, opcode::write, failed->file_handles[0], 7, 0, 0, 40,
		       transfer) == status::ok);
	bool stopped = false;
	for (unsigned step = 0; step < 100; step++) {
		auto rc = namespace_drive(failed->ns, 1);
		if (rc == status::recovery) {
			stopped = true;
			break;
		}
		assert(rc == status::ok || rc == status::again);
		failed->service(failed->chunks ? -1006 : 0);
	}
	assert(stopped && poll(failed->outer, transfer, r) == status::ok);
	assert(r.code == status::backend && r.backend_rc == -1006 && r.bytes == 9);
	assert((r.flags & (needs_recovery | may_have_committed | partial_io)) ==
	       (needs_recovery | may_have_committed | partial_io));
	assert(!load(failed->outer.accepting));
	assert(release(failed->outer, transfer) == status::ok);
	// Timeout stops new work but never releases an uncompleted NIC operation.
	auto timeout = std::make_unique<namespace_file_fixture>();
	assert(file_io(timeout->outer, 0, opcode::write, timeout->file_handles[0], 0, 0, 0, 16,
		       transfer) == status::ok);
	for (unsigned step = 0; step < 10 && timeout->calls[0].state != crt_gpu::call_state::queued;
	     step++) {
		auto rc = namespace_drive(timeout->ns, 1);
		assert(rc == status::ok || rc == status::again);
	}
	assert(timeout->calls[0].state == crt_gpu::call_state::queued);
	assert(crt_gpu::progress(timeout->rpc, timeout->t) == crt_gpu::error::ok);
	assert(namespace_drive(timeout->ns, 30000000002ULL) == status::recovery);
	assert(poll(timeout->outer, transfer, r) == status::again);
	assert(release(timeout->outer, transfer) == status::busy && timeout->ns.file_active);
	assert(timeout->tasks[0].request_slot && timeout->calls[0].lease_count == 1);
	assert(!load(timeout->outer.accepting));
	auto stale_map = std::make_unique<namespace_file_fixture>();
	stale_map->prototype.query.map_version++;
	assert(file_io(stale_map->outer, 0, opcode::read, stale_map->file_handles[0], 0, 0, 0, 1,
		       transfer) == status::ok);
	assert(namespace_drive(stale_map->ns, 1) == status::recovery);
	assert(poll(stale_map->outer, transfer, r) == status::ok && (r.flags & needs_recovery));
	auto controls                 = std::make_unique<namespace_file_fixture>();
	controls->registration[0]     = controls->registration[1];
	controls->leases.region_count = 1;
	controls->ns.buffer           = 0;
	r                             = controls->execute(opcode::stat, 0);
	assert(r.code == status::ok && r.value == 0);
	r = controls->execute(opcode::truncate, 0, 17);
	assert(r.code == status::ok && r.value == 17);
	r = controls->execute(opcode::read, 0, 0, 1);
	assert(r.code == status::invalid);
	puts("GPU-opened files: cross-chunk I/O, OID isolation, sparse EOF, resize/punch, cancel "
	     "and stale handles passed");
}
