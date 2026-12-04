/*
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "namespace_fixture.h"
#include <set>
#include <string>
struct directory_fixture : namespace_fixture {
	directory_state   state{};
	dg_directory_plan prototype{};
	alignas(8) uint8_t output[8 * sizeof(dg_directory_entry)]{};
	crt_gpu::region                       registration[2]{};
	namespace_route                       routes[4]{};
	fixture                              *wires[4]{};
	std::vector<std::unique_ptr<fixture>> peers;
	std::vector<std::string>              names[4];
	unsigned                              requests = 0;
	directory_fixture(unsigned count = 1)
	{
		prototype.abi           = DG_OBJECT_ABI;
		prototype.version       = 7;
		prototype.opcode        = 0x040a0002;
		prototype.size          = 160;
		prototype.oid_offset    = 8;
		prototype.epoch_offset  = 32;
		prototype.anchor_offset = 40;
		memcpy(prototype.bytes, "CRTP\1\0\0\0", 8);
		assert(directory_plan_valid(prototype));
		registration[0] = {reinterpret_cast<uintptr_t>(output), sizeof(output), 1, 2, 3};
		registration[1] = {reinterpret_cast<uintptr_t>(inode), sizeof(inode), 3, 4, 3};
		leases.regions  = registration;
		leases.region_count         = 2;
		ns.buffer                   = 1;
		ns.directory                = &state;
		ns.directory_plan           = &prototype;
		map.target_count            = count;
		map.domains[0].target_count = count;
		handles[0].inode.oid.hi     = (1ULL << 48) | (65535ULL << 32);
		for (unsigned i = 0; i < count; i++) {
			map.targets[i].tag = i;
			if (i) {
				peers.emplace_back(std::make_unique<fixture>());
				wires[i] = peers.back().get();
			} else
				wires[i] = this;
			wires[i]->leases.regions      = registration;
			wires[i]->leases.region_count = 2;
			routes[i].requests            = &wires[i]->rpc;
		}
		ns.sessions = routes;
		memset(output, 0xa5, sizeof(output));
	}
	void
	add(const std::string &name)
	{
		names[placement_group(object_hash(reinterpret_cast<const uint8_t *>(name.data()),
						  uint32_t(name.size())),
				      map.target_count)]
		    .push_back(name);
	}
	fixture &
	wire()
	{
		for (unsigned i = 0; i < map.target_count; i++)
			if (&wires[i]->rpc == state.rpc)
				return *wires[i];
		assert(false);
		return *this;
	}
	void
	respond(bool finish_send = true, int32_t error = 0, bool stalled = false,
		uint32_t version = 7)
	{
		auto &w = wire();
		if (!state.waiting || w.calls[state.index].state != crt_gpu::call_state::queued)
			return;
		assert(state.index == 0 && !w.calls[0].lease_count);
		uint32_t layout[DG_LAYOUT_TARGETS]{}, count = 0;
		assert(layout_place(map, state.oid, 7, layout, DG_LAYOUT_TARGETS, count) ==
		       status::ok);
		assert(routes[layout[state.cursor.shard]].requests == &w.rpc);
		assert(crt_gpu::progress(w.rpc, w.t) == crt_gpu::error::ok);
		requests++;
		unsigned offset =
		    state.cursor.anchor[0] ? unsigned(inode_load(state.cursor.anchor + 16, 8)) : 0;
		const auto        &list = names[state.cursor.shard];
		const std::string *name =
		    !error && !stalled && offset < list.size() ? &list[offset] : nullptr;
		uint8_t anchor[DG_DIRECTORY_ANCHOR_SIZE];
		memcpy(anchor, state.cursor.anchor, sizeof(anchor));
		if (!stalled && !error) {
			memset(anchor, 0, sizeof(anchor));
			anchor[0] = offset + (name ? 1 : 0) >= list.size() ? 3 : 1;
			inode_store(anchor + 16, offset + (name ? 1 : 0), 8);
		}
		uint8_t        body[1024]{};
		crt_gpu::codec c(body, sizeof(body), false);
		c.prefix();
		c.integer(1, 1);
		c.integer(0, 1);
		c.integer(24, 2);
		c.integer(clock.last + 1, 8);
		c.integer(state.id, 8);
		c.integer(0, 4);
		c.integer(uint32_t(error), 4);
		c.integer(version, 4);
		c.integer(clock.last, 8);
		c.integer(name ? 1 : 0, 4);
		c.integer(0, 4);
		c.integer(name ? name->size() : 0, 8);
		for (unsigned a = 0; a < 3; a++) {
			auto *p = c.span(DG_DIRECTORY_ANCHOR_SIZE);
			assert(p);
			if (a == 1)
				memcpy(p, anchor, sizeof(anchor));
		}
		c.integer(name ? 1 : 0, 8);
		if (name) {
			c.integer(name->size(), 8);
			c.integer(0, 4);
		}
		c.integer(1, 4);
		c.integer(name ? 1 : 0, 4);
		c.integer(name ? name->size() : 0, 8);
		if (name) {
			auto *p = c.span(uint32_t(name->size()));
			assert(p);
			memcpy(p, name->data(), name->size());
		}
		for (unsigned i = 0; i < 8; i++)
			c.integer(0, 8); // csum, recxs/eprs and comm_out
		crt_native_header h{};
		h.type         = CRT_NATIVE_REPLY;
		h.request_id   = state.id;
		h.opcode       = prototype.opcode;
		h.payload_size = uint32_t(c.position);
		assert(crt_gpu::envelope(w.rx, 1024, h, false));
		memcpy(w.rx + 32, body, c.position);
		w.t.cq.push_back({true, 0, uint32_t(32 + c.position), crt_gpu::error::ok});
		assert(crt_gpu::progress(w.rpc, w.t) == crt_gpu::error::ok);
		if (finish_send)
			w.sent();
	}
	result
	page(uint32_t capacity, uint32_t handle = 1u << 16)
	{
		ticket id{};
		assert(namespace_readdir(outer, 0, handle, 0, 0, capacity, id) == status::ok);
		for (unsigned i = 0; i < 100; i++) {
			auto rc = namespace_drive(ns, 1);
			assert(rc == status::ok || rc == status::again);
			result r{};
			if (poll(outer, id, r) == status::ok) {
				assert(release(outer, id) == status::ok);
				return r;
			}
			if (state.waiting)
				respond();
		}
		assert(false);
		return {};
	}
	void
	rewind(uint32_t handle = 1u << 16)
	{
		ticket id{};
		result r{};
		assert(namespace_rewinddir(outer, 0, handle, id) == status::ok);
		assert(namespace_drive(ns, 1) == status::ok);
		assert(poll(outer, id, r) == status::ok && r.code == status::ok);
		assert(release(outer, id) == status::ok);
	}
	ticket
	start(unsigned capacity, uint32_t handle = 1u << 16)
	{
		ticket id{};
		assert(namespace_readdir(outer, 0, handle, 0, 0, capacity, id) == status::ok);
		for (unsigned i = 0; i < 4 && !state.waiting; i++) {
			auto rc = namespace_drive(ns, 1);
			assert(rc == status::ok || rc == status::again);
		}
		assert(state.waiting);
		return id;
	}
};
int
main()
{
	auto                  f        = std::make_unique<directory_fixture>(4);
	std::set<std::string> expected = {"a",     "bb",     "ccc",     "dddd",
					  "eeeee", "ffffff", "ggggggg", std::string(255, 'z')};
	for (const auto &name : expected)
		f->add(name);
	std::set<std::string> seen;
	bool                  eof = false;
	for (unsigned page = 0; page < 10 && !eof; page++) {
		auto r = f->page(2);
		assert(r.code == status::ok && r.value <= 2 &&
		       r.bytes == r.value * sizeof(dg_directory_entry));
		auto *entries = reinterpret_cast<dg_directory_entry *>(f->output);
		for (unsigned i = 0; i < r.value; i++) {
			assert(entries[i].length && entries[i].length <= 255 &&
			       !entries[i].name[entries[i].length]);
			assert(seen.insert(std::string(entries[i].name, entries[i].length)).second);
		}
		eof = r.flags & directory_eof;
	}
	assert(eof && seen == expected);
	unsigned sent = f->requests;
	auto     r    = f->page(2);
	assert(r.code == status::ok && !r.bytes && (r.flags & directory_eof) &&
	       f->requests == sent);
	f->rewind();
	r = f->page(2);
	assert(r.code == status::ok && r.value == 2);
	// Another open of the same directory has an independent cursor.
	f->handles[1].inode    = f->handles[0].inode;
	f->handles[1].occupied = true;
	r                      = f->page(1, (1u << 16) | 1);
	assert(r.code == status::ok && r.value == 1);
	auto empty = std::make_unique<directory_fixture>(4);
	r          = empty->page(8);
	assert(r.code == status::ok && !r.value && (r.flags & directory_eof) &&
	       empty->requests == 4);
	for (auto byte : empty->output)
		assert(byte == 0xa5);
	auto early = std::make_unique<directory_fixture>();
	early->add("first");
	auto id = early->start(2);
	early->respond(false);
	assert(namespace_drive(early->ns, 1) == status::again);
	assert(poll(early->outer, id, r) == status::again &&
	       release(early->outer, id) == status::busy);
	for (auto byte : early->output)
		assert(byte == 0xa5);
	// Cancellation after an accepted reply but before SEND completion consumes no name.
	assert(cancel(early->outer, id) == status::ok);
	early->wire().sent();
	assert(namespace_drive(early->ns, 1) == status::ok);
	assert(poll(early->outer, id, r) == status::ok && r.code == status::canceled && !r.value);
	assert(early->handles[0].directory.anchor[0] == 0);
	assert(release(early->outer, id) == status::ok);
	r = early->page(2);
	assert(r.code == status::ok && r.value == 1 && (r.flags & directory_eof));
	auto partial = std::make_unique<directory_fixture>();
	partial->add("one");
	partial->add("two");
	id = partial->start(2);
	partial->respond();
	assert(namespace_drive(partial->ns, 1) == status::again && partial->state.written == 1);
	assert(cancel(partial->outer, id) == status::ok);
	assert(namespace_drive(partial->ns, 1) == status::ok);
	assert(poll(partial->outer, id, r) == status::ok && r.code == status::canceled &&
	       r.value == 1 && (r.flags & partial_io));
	assert(release(partial->outer, id) == status::ok);
	r = partial->page(2);
	assert(r.code == status::ok && r.value == 1);
	assert(!strcmp(reinterpret_cast<dg_directory_entry *>(partial->output)->name, "two"));
	auto timeout = std::make_unique<directory_fixture>();
	id           = timeout->start(1);
	assert(crt_gpu::progress(*timeout->state.rpc, timeout->wire().t) == crt_gpu::error::ok);
	assert(namespace_drive(timeout->ns, 30000000002ULL) == status::recovery);
	assert(poll(timeout->outer, id, r) == status::again &&
	       release(timeout->outer, id) == status::busy);
	assert(timeout->state.waiting && !load(timeout->outer.accepting));
	auto stalled = std::make_unique<directory_fixture>();
	id           = stalled->start(1);
	stalled->respond(true, 0, true);
	assert(namespace_drive(stalled->ns, 1) == status::recovery);
	assert(poll(stalled->outer, id, r) == status::ok && r.code == status::protocol &&
	       (r.flags & needs_recovery));
	assert(!stalled->handles[0].directory.anchor[0]);
	auto bounds = std::make_unique<directory_fixture>();
	r           = bounds->page(9);
	assert(r.code == status::invalid && !bounds->requests);
	ticket invalid{};
	assert(namespace_readdir(bounds->outer, 0, 1u << 16, 1, 0, 1, invalid) == status::ok);
	assert(namespace_drive(bounds->ns, 1) == status::ok);
	assert(poll(bounds->outer, invalid, r) == status::ok && r.code == status::invalid);
	assert(release(bounds->outer, invalid) == status::ok);
	assert(namespace_readdir(bounds->outer, 0, 1u << 16, 0, 1, 1, invalid) == status::ok);
	assert(namespace_drive(bounds->ns, 1) == status::ok);
	assert(poll(bounds->outer, invalid, r) == status::ok && r.code == status::invalid);
	assert(release(bounds->outer, invalid) == status::ok);
	bounds->handles[1].occupied   = true;
	bounds->handles[1].inode.mode = 0100600;
	r                             = bounds->page(1, (1u << 16) | 1);
	assert(r.code == status::invalid);
	r = bounds->page(1, 2u << 16);
	assert(r.code == status::stale);
	assert(!bounds->requests);
	bounds->ns.writable = false;
	bounds->add("readable");
	r = bounds->page(1);
	assert(r.code == status::ok && r.value == 1);
	auto failed = std::make_unique<directory_fixture>();
	failed->add("one");
	failed->add("two");
	id = failed->start(2);
	failed->respond();
	assert(namespace_drive(failed->ns, 1) == status::again && failed->state.written == 1);
	failed->respond(true, -1006);
	assert(namespace_drive(failed->ns, 1) == status::recovery);
	assert(poll(failed->outer, id, r) == status::ok && r.code == status::backend &&
	       r.backend_rc == -1006 && r.value == 1);
	assert((r.flags & (needs_recovery | partial_io)) == (needs_recovery | partial_io));
	auto malformed = std::make_unique<directory_fixture>();
	malformed->add("bad/name");
	id = malformed->start(1);
	malformed->respond();
	assert(namespace_drive(malformed->ns, 1) == status::recovery);
	assert(poll(malformed->outer, id, r) == status::ok && r.code == status::protocol &&
	       !r.bytes);
	for (auto byte : malformed->output)
		assert(byte == 0xa5);
	auto ordered = std::make_unique<directory_fixture>();
	ordered->add("one");
	ordered->handles[1].occupied = true;
	ordered->handles[1].inode    = ordered->handles[0].inode;
	uint32_t handle              = (1u << 16) | 1;
	id                           = ordered->start(2, handle);
	ticket close{};
	assert(namespace_close(ordered->outer, 0, handle, close) == status::ok);
	ordered->respond();
	assert(namespace_drive(ordered->ns, 1) == status::ok);
	assert(poll(ordered->outer, id, r) == status::ok && r.value == 1);
	assert(poll(ordered->outer, close, r) == status::again &&
	       namespace_find(ordered->ns, handle));
	assert(release(ordered->outer, id) == status::ok);
	assert(namespace_drive(ordered->ns, 1) == status::ok);
	assert(poll(ordered->outer, close, r) == status::ok &&
	       !namespace_find(ordered->ns, handle));
	auto stale                          = std::make_unique<directory_fixture>();
	stale->handles[0].directory.version = 8;
	assert(namespace_readdir(stale->outer, 0, 1u << 16, 0, 0, 1, id) == status::ok);
	assert(namespace_drive(stale->ns, 1) == status::recovery);
	assert(poll(stale->outer, id, r) == status::ok && (r.flags & needs_recovery) &&
	       !stale->requests);
	puts("GPU readdir: paging, four-target routing, EOF, rewind, independent cursors and "
	     "cancellation/timeout ownership passed");
}
