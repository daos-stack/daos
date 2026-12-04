/*
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "object_fixture.h"
#include "../namespace.cuh"
#include <array>
#include <memory>
#include <vector>
using namespace daos_gpu;
struct namespace_fixture : fixture {
	slot                           outer_slots[2]{};
	lane                           outer_lane{};
	context                        outer{outer_slots, &outer_lane, 1, 2, {1}};
	dg_layout_map                  map{};
	namespace_handle               handles[4]{};
	namespace_route                session{};
	std::vector<dg_namespace_plan> templates;
	uint8_t                        inode[namespace_inode_size]{};
	namespace_engine               ns{};
	namespace_fixture() : templates(255)
	{
		regions[0].address = reinterpret_cast<uintptr_t>(inode);
		regions[0].length  = sizeof(inode);
		map.abi            = DG_LAYOUT_ABI;
		map.version        = 7;
		map.domain_count = map.target_count = 1;
		map.domains[0]                      = {42, 0, 0, 0, 1};
		for (unsigned len = 1; len <= 255; len++) {
			auto &t = templates[len - 1];
			for (auto mode : {DG_FETCH, DG_UPDATE}) {
				auto &p = mode == DG_FETCH ? t.binding.fetch : t.binding.update;
				auto &o = mode == DG_FETCH ? t.fetch : t.update;
				p       = plan(mode);
				p.array = 2;
				p.patch_count = 0;
				p.size        = 8;
				p.dkey_length = len;
				p.akey_length = 9;
				for (uint32_t k = DG_EPOCH; k <= DG_RECX_LENGTH; k++) {
					if (k == DG_VALUE_SIZE ||
					    (mode == DG_FETCH &&
					     (k == DG_DTI_UUID || k == DG_DTI_HLC)))
						continue;
					uint32_t width             = k == DG_DKEY       ? len
								     : k == DG_AKEY     ? 9
								     : k == DG_DTI_UUID ? 16
								     : k == DG_BULK     ? 44
											: 8;
					p.patches[p.patch_count++] = {k, p.size, width};
					p.size += width;
				}
				o.oid         = p.size;
				o.start_shard = p.size + 24;
				p.size += 28;
				assert(plan_valid(p));
			}
			t.binding.writable = 1;
		}
		handles[0].occupied   = true;
		handles[0].inode.oid  = {12, (1ULL << 48) | (1ULL << 32)};
		handles[0].inode.mode = 0040755;
		session.requests      = &rpc;
		ns.queue              = &outer;
		ns.object             = &engine;
		ns.map                = &map;
		ns.templates          = templates.data();
		ns.sessions           = &session;
		ns.handles            = handles;
		ns.handle_count       = 4;
		ns.writable           = true;
		ns.chunk_size         = 1048576;
		ns.uid                = 42;
		ns.gid                = 43;
		ns.allocator.lease    = {DG_OID_LEASE_ABI, 100, 99,
					 (13ULL << 56) | (1ULL << 48) | (1ULL << 32),
					 (1ULL << 48) | (1ULL << 32)};
	}
	result
	finish(ticket id, int32_t rc = 0)
	{
		assert(crt_gpu::progress(rpc, t) == crt_gpu::error::ok);
		reply(rc);
		sent();
		result r{};
		for (unsigned i = 0; i < 10 && poll(outer, id, r) == status::again; i++)
			assert(namespace_drive(ns, 1) == status::ok);
		assert(poll(outer, id, r) == status::ok);
		assert(release(outer, id) == status::ok);
		return r;
	}
	ticket
	issue(opcode op, uint32_t parent = 1u << 16, unsigned length = 4)
	{
		char name[255];
		memset(name, 'x', sizeof(name));
		ticket id{};
		assert(namespace_request(outer, 0, op, parent, name, length, 0644, id) ==
		       status::ok);
		assert(namespace_drive(ns, 1) == status::ok);
		return id;
	}
};
int
main()
{
	auto            f  = std::make_unique<namespace_fixture>();
	auto            id = f->issue(opcode::create);
	namespace_inode decoded{};
	assert(inode_decode(f->inode, decoded));
	assert(decoded.mode == 0100644 && decoded.uid == 42 && decoded.gid == 43);
	assert(decoded.chunk_size == 1048576 && decoded.oid.lo == 99);
	std::array<uint8_t, namespace_inode_size> saved;
	memcpy(saved.data(), f->inode, saved.size());
	auto r = f->finish(id);
	assert(r.code == status::ok && r.value == ((1u << 16) | 1));
	uint32_t file = uint32_t(r.value);
	id            = f->issue(opcode::create);
	r             = f->finish(id, -1004);
	assert(r.code == status::backend && r.backend_rc == -1004 && !r.flags);
	assert(f->engine.fault == status::ok);
	id = f->issue(opcode::lookup, 1u << 16, 255);
	memcpy(f->inode, saved.data(),
	       saved.size()); // RDMA response into the registered GPU byte array
	r = f->finish(id);
	assert(r.code == status::ok && f->handles[2].inode.oid.lo == decoded.oid.lo);
	ticket close{};
	assert(namespace_close(f->outer, 0, file, close) == status::ok);
	assert(namespace_drive(f->ns, 1) == status::ok);
	assert(poll(f->outer, close, r) == status::ok && r.code == status::ok);
	assert(release(f->outer, close) == status::ok);
	assert(!namespace_find(f->ns, file));
	id = f->issue(opcode::mkdir, file);
	assert(poll(f->outer, id, r) == status::ok && r.code == status::stale);
	assert(release(f->outer, id) == status::ok);
	id = f->issue(opcode::lookup);
	r  = f->finish(id, -1005);
	assert(r.code == status::backend && r.backend_rc == -1005 && !r.flags);
	assert(f->engine.fault == status::ok);
	id = f->issue(opcode::mkdir);
	r  = f->finish(id);
	assert(r.code == status::ok && (f->handles[1].inode.mode & 0170000) == 0040000);
	assert(namespace_find(f->ns, uint32_t(r.value)) && !namespace_find(f->ns, file));
	assert(f->handles[1].generation == 2);
	assert(namespace_request(f->outer, 0, opcode::create, 1u << 16, "..", 2, 0, id) ==
	       status::invalid);
	f->ns.writable = false;
	id             = f->issue(opcode::create);
	assert(poll(f->outer, id, r) == status::ok && r.code == status::backend &&
	       r.backend_rc == -1001);
	assert(release(f->outer, id) == status::ok);
	auto   canceled = std::make_unique<namespace_fixture>();
	ticket canceled_id{};
	assert(namespace_create(canceled->outer, 0, 1u << 16, "cancel", 6, 0600, canceled_id) ==
	       status::ok);
	assert(cancel(canceled->outer, canceled_id) == status::ok);
	assert(namespace_drive(canceled->ns, 1) == status::ok);
	assert(poll(canceled->outer, canceled_id, r) == status::ok && r.code == status::canceled);
	assert(load(canceled->ns.allocator.next) == 0);
	assert(release(canceled->outer, canceled_id) == status::ok);
	auto failed = std::make_unique<namespace_fixture>();
	id          = failed->issue(opcode::create);
	assert(crt_gpu::progress(failed->rpc, failed->t) == crt_gpu::error::ok);
	failed->reply(0, 8);
	failed->sent(); // map changed after server accepted the insert
	assert(namespace_drive(failed->ns, 1) == status::recovery);
	assert(poll(failed->outer, id, r) == status::ok && (r.flags & needs_recovery));
	assert(!failed->handles[1].occupied && !load(failed->outer.accepting));
	puts("GPU namespace: create/lookup/mkdir, expected errors, 255-byte names, inode bytes and "
	     "stale handles passed");
}
