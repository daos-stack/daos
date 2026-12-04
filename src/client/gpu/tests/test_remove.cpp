/*
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "remove_fixture.h"
int
main()
{
	for (unsigned count : {1u, 4u, 128u})
		for (bool directory : {false, true}) {
			auto f  = std::make_unique<remove_fixture>(count, directory);
			auto id = f->start(directory ? opcode::rmdir : opcode::unlink);
			f->reach_commit();
			auto &s = f->removal;
			assert(s.transaction.op_count == (directory ? 2 * count + 2 : count + 2));
			assert(s.transaction.target_count == count);
			assert(f->enum_requests == (directory ? count : 0));
			assert(s.transaction.ops[0].kind == DG_TX_READ);
			for (unsigned i = 0; i < s.transaction.target_count; i++)
				assert(s.transaction.targets[i].id ==
				       f->map.targets[s.endpoints[i]].id);
			unsigned first = directory ? count + 1 : 1;
			assert(s.transaction.ops[first].target == 0);
			for (unsigned i = 0; i < count; i++) {
				auto &o = s.transaction.ops[first + i];
				assert(o.kind == DG_TX_PUNCH_OBJECT && o.shard == i &&
				       remove_same_oid(o.oid, f->victim.oid));
			}
			assert(s.transaction.ops[s.transaction.op_count - 1].kind ==
			       DG_TX_PUNCH_DKEY);
			f->committed();
			auto r = f->finish(id);
			assert(r.code == status::ok && !r.flags && !r.bytes && r.epoch);
			assert(f->commits == 1 && !f->handles[1].occupied &&
			       !f->handles[2].occupied);
			assert(f->handles[1].generation == 2 && !f->file_cache.bound_valid);
			assert(f->handles[0].occupied && f->handles[0].generation == 1);
		}
	{
		auto f            = std::make_unique<remove_fixture>(4, true);
		f->nonempty_shard = 3;
		auto r            = f->finish(f->start(opcode::rmdir));
		assert(r.code == status::not_empty && !r.flags && !f->commits &&
		       f->enum_requests == 4);
		assert(f->handles[1].occupied && f->file_cache.bound_valid);
	}
	for (bool directory : {false, true}) {
		auto f = std::make_unique<remove_fixture>(1, directory);
		auto r = f->finish(f->start(directory ? opcode::unlink : opcode::rmdir));
		assert(r.code == (directory ? status::is_directory : status::not_directory));
		assert(!f->commits && !f->enum_requests && f->handles[1].occupied);
	}
	{
		auto f    = std::make_unique<remove_fixture>();
		f->absent = true;
		auto r    = f->finish(f->start());
		assert(r.code == status::backend && r.backend_rc == -1005 && !r.flags &&
		       !f->commits);
	}
	{
		auto f         = std::make_unique<remove_fixture>();
		f->ns.writable = false;
		auto r         = f->finish(f->start());
		assert(r.code == status::backend && r.backend_rc == -1001 && !f->metadata_requests);
	}
	{
		auto f  = std::make_unique<remove_fixture>();
		auto id = f->start();
		assert(cancel(f->outer, id) == status::ok);
		auto r = f->finish(id);
		assert(r.code == status::canceled && !f->commits && f->handles[1].occupied);
	}
	{
		auto f  = std::make_unique<remove_fixture>();
		auto id = f->start();
		f->reach_commit();
		assert(cancel(f->outer, id) == status::ok);
		auto r = f->finish(id);
		assert(r.code == status::canceled && !r.flags && !f->commits &&
		       f->handles[1].occupied);
	}
	{
		auto f  = std::make_unique<remove_fixture>();
		auto id = f->start();
		f->reach_commit();
		f->committed(0, false);
		assert(cancel(f->outer, id) == status::ok);
		result r{};
		assert(namespace_drive(f->ns, 2) == status::again &&
		       poll(f->outer, id, r) == status::again);
		assert(f->handles[1].occupied && release(f->outer, id) == status::busy);
		auto &w = f->wire(f->removal.commit.rpc);
		w.sent();
		r = f->finish(id);
		assert(r.code == status::ok && !r.flags && !f->handles[1].occupied);
	}
	{
		auto f  = std::make_unique<remove_fixture>();
		auto id = f->start();
		f->reach_commit();
		auto &w = f->wire(f->removal.commit.rpc);
		assert(crt_gpu::progress(w.rpc, w.t) == crt_gpu::error::ok);
		assert(namespace_drive(f->ns, 30000000002ULL) == status::recovery);
		result r{};
		assert(poll(f->outer, id, r) == status::again &&
		       release(f->outer, id) == status::busy);
		assert(f->removal.commit.active && f->handles[1].occupied &&
		       !load(f->outer.accepting));
	}
	{
		auto f  = std::make_unique<remove_fixture>();
		auto id = f->start();
		f->reach_commit();
		f->committed(-1006);
		assert(namespace_drive(f->ns, 2) == status::recovery);
		result r{};
		assert(poll(f->outer, id, r) == status::ok && r.backend_rc == -1006);
		assert(r.flags == (needs_recovery | may_have_committed) && f->handles[1].occupied);
	}
	{
		auto f  = std::make_unique<remove_fixture>(4, true);
		auto id = f->start(opcode::rmdir);
		for (unsigned i = 0; i < 8 && !f->removal.enumeration.waiting; i++) {
			assert(namespace_drive(f->ns, 2) != status::recovery);
			if (f->tasks[0].request_slot &&
			    f->wire(f->engine.rpc).calls[0].state == crt_gpu::call_state::queued)
				f->metadata();
		}
		assert(f->removal.enumeration.waiting);
		f->enum_reply(true, true);
		assert(namespace_drive(f->ns, 2) == status::recovery);
		result r{};
		assert(poll(f->outer, id, r) == status::ok && (r.flags & needs_recovery) &&
		       !f->commits);
	}
	for (unsigned mode : {0u, 1u}) {
		auto f = std::make_unique<remove_fixture>(2);
		if (mode == 0)
			f->map.targets[1].id = f->map.targets[0].id;
		else
			f->prototype.version++;
		auto   id = f->start();
		result r{};
		assert(poll(f->outer, id, r) == status::ok && !f->metadata_requests && !f->commits);
		assert(r.code == (mode ? status::recovery : status::invalid));
		assert(f->handles[1].occupied);
	}
	{
		auto f                   = std::make_unique<remove_fixture>();
		f->handles[1].generation = 65535;
		auto id                  = f->start();
		f->reach_commit();
		f->committed();
		auto r = f->finish(id);
		assert(r.code == status::ok && !f->handles[1].occupied &&
		       !f->handles[1].generation);
	}
	{
		auto f  = std::make_unique<remove_fixture>();
		auto id = f->start();
		f->reach_commit();
		ticket following{};
		assert(file_control(f->outer, 0, opcode::stat, (1u << 16) | 1, following) ==
		       status::ok);
		f->committed();
		auto r = f->finish(id);
		assert(r.code == status::ok);
		assert(namespace_drive(f->ns, 2) == status::ok);
		assert(poll(f->outer, following, r) == status::ok && r.code == status::stale);
	}
	{
		auto f  = std::make_unique<remove_fixture>();
		auto id = f->start();
		f->reach_commit();
		f->committed(0, true, true);
		assert(namespace_drive(f->ns, 2) == status::recovery);
		result r{};
		assert(poll(f->outer, id, r) == status::ok && (r.flags & may_have_committed));
		assert(f->handles[1].occupied && !load(f->outer.accepting));
	}
	{
		auto f  = std::make_unique<remove_fixture>(4, true);
		auto id = f->start(opcode::rmdir);
		for (unsigned i = 0; i < 10 && !f->removal.enumeration.waiting; i++) {
			assert(namespace_drive(f->ns, 2) != status::recovery);
			if (f->tasks[0].request_slot &&
			    f->wire(f->engine.rpc).calls[0].state == crt_gpu::call_state::queued)
				f->metadata();
		}
		assert(f->removal.enumeration.waiting);
		f->enum_reply(false);
		assert(cancel(f->outer, id) == status::ok);
		result r{};
		assert(namespace_drive(f->ns, 2) == status::again &&
		       poll(f->outer, id, r) == status::again);
		f->wire(f->removal.enumeration.rpc).sent();
		r = f->finish(id);
		assert(r.code == status::canceled && !r.flags && !f->commits);
		assert(f->handles[1].occupied);
	}
	puts("GPU remove: 1/4/128 shards, pinned emptiness, CPD dispatch, invalidation and "
	     "ownership passed");
}
