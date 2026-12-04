/*
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "namespace_fixture.h"
#include "../namespace.cuh"
#include <array>
#include <memory>
#include <vector>
using namespace daos_gpu;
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
