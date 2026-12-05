/*
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "remove_fixture.h"
struct rename_fixture : remove_fixture {
	namespace_renaming        renaming{};
	namespace_handle          opened[8]{};
	std::vector<dg_akey_plan> akeys;
	namespace_inode           source{};
	bool                      exists = false, source_missing = false, extra = false;
	bool                      wrong_epoch        = false;
	unsigned                  attribute_requests = 0;
	unsigned                  value_requests     = 0;
	bool                      unknown = false, wrong_value_epoch = false;
	int32_t                   value_error = 0;
	std::vector<uint8_t>      arena;
	dg_namespace_plan         value_plan{};
	std::vector<std::pair<std::string, std::vector<uint8_t>>> values;
	rename_fixture(unsigned count = 1, bool directory = false)
	    : remove_fixture(count, directory), akeys(255), arena(DG_XATTR_BUFFER_SIZE)
	{
		for (auto &wire : wires) {
			wire->regions[0].address = reinterpret_cast<uintptr_t>(arena.data());
			wire->regions[0].length  = arena.size();
		}
		for (auto mode : {DG_FETCH, DG_UPDATE}) {
			auto &p =
			    mode == DG_FETCH ? value_plan.binding.fetch : value_plan.binding.update;
			auto &offset  = mode == DG_FETCH ? value_plan.fetch : value_plan.update;
			p             = plan(mode);
			p.dkey_length = p.akey_length = 1;
			p.patch_count                 = 0;
			p.size                        = 8;
			for (uint32_t k = DG_EPOCH; k <= DG_BULK; k++) {
				if (mode == DG_FETCH &&
				    (k == DG_VALUE_SIZE || k == DG_DTI_UUID || k == DG_DTI_HLC))
					continue;
				uint32_t width = k == DG_DKEY || k == DG_AKEY ? 1
						 : k == DG_BULK               ? 44
						 : k == DG_DTI_UUID           ? 16
									      : 8;
				if (k == DG_DKEY || k == DG_AKEY) {
					crt_gpu::codec length(p.bytes + p.size, 8, false);
					length.integer(1, 8);
					p.size += 8;
				}
				p.patches[p.patch_count++] = {k, p.size, width};
				p.size += width;
			}
			offset = {p.size, p.size + 24};
			p.size += 28;
			assert(plan_valid(p));
		}
		ns.xattr_plan = &value_plan;
		source        = victim;
		source.oid.lo = 101;
		source.uid    = 42;
		source.gid    = 43;
		source.mtime = source.ctime = 123;
		source.hlc                  = 456;
		opened[0]                   = handles[0];
		for (unsigned i = 1; i <= 2; i++) {
			opened[i].occupied = true;
			opened[i].inode    = source;
		}
		for (unsigned i = 3; i <= 4; i++) {
			opened[i].occupied = true;
			opened[i].inode    = victim;
		}
		opened[5]              = handles[0];
		opened[5].inode.oid.lo = 678;
		ns.handles             = opened;
		ns.handle_count        = 8;
		ns.renaming            = &renaming;
		ns.akey_templates      = akeys.data();
		for (unsigned len = 1; len <= 255; len++) {
			auto &p          = akeys[len - 1];
			p.request        = enumeration;
			p.request.opcode = 0x040a0003;
			p.key_offset     = 160;
			p.key_length     = len;
			p.request.size   = 160 + len;
			assert(akey_plan_valid(p));
		}
	}
	ticket
	start(bool cross = false, bool noreplace = false, const char *src = "source",
	      const char *dst = "target")
	{
		ticket id{};
		assert(namespace_rename(outer, 0, 1u << 16, src, uint32_t(strlen(src)),
					(1u << 16) | (cross ? 5 : 0), dst, uint32_t(strlen(dst)),
					noreplace, id) == status::ok);
		auto rc = namespace_drive(ns, 1);
		assert(rc == status::ok || rc == status::again);
		return id;
	}
	void
	metadata(bool local_send = true)
	{
		if (renaming.phase == rename_phase::values) {
			value(local_send);
			return;
		}
		bool  first = renaming.phase == rename_phase::source;
		auto &w     = wire(engine.rpc);
		assert(crt_gpu::progress(w.rpc, w.t) == crt_gpu::error::ok);
		inode_encode(first ? source : victim, inode);
		memcpy(arena.data(), inode, sizeof(inode));
		bool           absent = first ? source_missing : !exists;
		uint8_t        body[512]{};
		crt_gpu::codec c(body, sizeof(body), false);
		header(c, w);
		c.integer(absent ? uint32_t(-1005) : 0, 4);
		c.integer(7, 4);
		c.integer(first ? clock.last : removal.transaction.epoch + (wrong_epoch ? 1 : 0),
			  8);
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
	attribute(bool local_send = true, bool stall = false)
	{
		auto &a = renaming.attributes;
		auto &w = wire(a.rpc);
		assert(crt_gpu::progress(w.rpc, w.t) == crt_gpu::error::ok);
		size_t         index = renaming.xattrs.count;
		size_t         count = values.empty() ? (extra ? 1 : 0) : values.size();
		std::string    key   = !a.seen          ? "DFS_INODE"
				       : unknown        ? "unsupported"
				       : values.empty() ? "x:user/test"
							: values[index].first;
		uint8_t        body[1024]{};
		crt_gpu::codec c(body, sizeof(body), false);
		header(c, w);
		c.integer(0, 4);
		c.integer(7, 4);
		c.integer(a.epoch, 8);
		c.integer(1, 4);
		c.integer(0, 4);
		c.integer(key.size(), 8);
		for (unsigned i = 0; i < 3; i++) {
			auto *p = c.span(DG_DIRECTORY_ANCHOR_SIZE);
			assert(p);
			if (i == 2 && !stall) {
				p[0]  = (!a.seen && count) || (a.seen && index + 1 < count) ? 1 : 3;
				p[16] = uint8_t(a.seen ? index + 2 : 1);
			}
		}
		c.integer(1, 8);
		c.integer(key.size(), 8);
		c.integer(0, 4);
		c.integer(1, 4);
		c.integer(1, 4);
		c.integer(key.size(), 8);
		auto *p = c.span(key.size());
		assert(p);
		memcpy(p, key.data(), key.size());
		for (unsigned i = 0; i < 8; i++)
			c.integer(0, 8);
		w.deliver(body, uint32_t(c.position), false, local_send);
		attribute_requests++;
	}
	void
	value(bool local_send = true)
	{
		auto &w = wire(engine.rpc);
		assert(crt_gpu::progress(w.rpc, w.t) == crt_gpu::error::ok);
		uint32_t             index = renaming.value_index;
		std::vector<uint8_t> legacy{7, 0, 9};
		const auto          &data = values.empty() ? legacy : values[index].second;
		assert(data.size() <= DG_XATTR_VALUE);
		if (!data.empty())
			memcpy(arena.data() + DG_XATTR_BUFFER_OFFSET +
				   uint64_t(index) * DG_XATTR_VALUE,
			       data.data(), data.size());
		uint8_t        body[512]{};
		crt_gpu::codec c(body, sizeof(body), false);
		header(c, w);
		c.integer(uint32_t(value_error), 4);
		c.integer(7, 4);
		c.integer(removal.transaction.epoch + (wrong_value_epoch ? 1 : 0), 8);
		c.integer(1, 8);
		c.integer(data.size(), 8);
		c.integer(1, 8);
		c.integer(data.size(), 8);
		c.integer(0, 8);
		c.integer(1, 8);
		c.integer(data.empty() ? 0 : 1, 4);
		for (unsigned i = 0; i < 8; i++)
			c.integer(0, 8);
		w.deliver(body, uint32_t(c.position), true, local_send);
		value_requests++;
	}
	status
	step()
	{
		auto rc = namespace_drive(ns, 2);
		if ((renaming.phase == rename_phase::source ||
		     renaming.phase == rename_phase::destination ||
		     renaming.phase == rename_phase::values) &&
		    tasks[0].request_slot &&
		    wire(engine.rpc).calls[0].state == crt_gpu::call_state::queued)
			metadata();
		if (renaming.phase == rename_phase::attributes && renaming.attributes.waiting &&
		    wire(renaming.attributes.rpc).calls[0].state == crt_gpu::call_state::queued)
			attribute();
		if (renaming.phase == rename_phase::empty && removal.enumeration.waiting &&
		    wire(removal.enumeration.rpc).calls[0].state == crt_gpu::call_state::queued)
			enum_reply();
		return rc;
	}
	void
	reach_commit()
	{
		for (unsigned i = 0;
		     i < 4 * map.target_count + 128 && renaming.phase != rename_phase::wait; i++) {
			auto rc = step();
			assert(rc == status::ok || rc == status::again);
		}
		assert(renaming.phase == rename_phase::wait && removal.commit.active && !commits);
	}
	result
	finish(ticket id)
	{
		result r{};
		for (unsigned i = 0;
		     i < 4 * map.target_count + 128 && poll(outer, id, r) == status::again; i++) {
			auto rc = step();
			assert(rc == status::ok || rc == status::again || rc == status::recovery);
		}
		assert(poll(outer, id, r) == status::ok);
		assert(release(outer, id) == status::ok);
		return r;
	}
};
int
main()
{
	for (unsigned count : {1u, 4u, 128u})
		for (bool directory : {false, true})
			for (bool replace : {false, true}) {
				auto f    = std::make_unique<rename_fixture>(count, directory);
				f->exists = replace;
				auto id   = f->start(!directory);
				f->reach_commit();
				auto &t = f->removal.transaction;
				assert(t.ops[0].kind == DG_TX_READ_DKEY &&
				       t.ops[1].kind == DG_TX_READ_DKEY);
				assert(f->attribute_requests == 1 &&
				       f->enum_requests == (directory && replace ? count : 0));
				unsigned updates = 0, punches = 0;
				for (unsigned i = 0; i < t.op_count; i++) {
					auto &o = t.ops[i];
					if (o.kind == DG_TX_PUNCH_OBJECT) {
						assert(remove_same_oid(o.oid, f->victim.oid));
						punches++;
					}
					if (o.kind == DG_TX_INODE_UPDATE) {
						namespace_inode v{};
						assert(inode_decode(o.inode, v));
						assert(remove_same_oid(v.oid, f->source.oid) &&
						       v.uid == 42 && v.gid == 43 && v.hlc == 456 &&
						       v.chunk_size == 1048576 && v.mtime != 123 &&
						       v.mtime == v.ctime);
						updates++;
					}
				}
				assert(updates == 1 && punches == (replace ? count : 0));
				f->committed();
				auto r = f->finish(id);
				assert(r.code == status::ok && !r.flags && r.epoch &&
				       f->commits == 1);
				assert(f->opened[1].occupied && f->opened[2].occupied &&
				       f->opened[1].generation == 1);
				assert(f->opened[1].inode.mtime != 123 &&
				       f->opened[1].inode.uid == 42);
				assert(f->opened[3].occupied == !replace &&
				       f->opened[4].occupied == !replace);
			}
	for (unsigned test = 0; test < 9; test++) {
		auto f = std::make_unique<rename_fixture>(4, test == 4 || test == 5 || test == 8);
		if (test == 0 || test == 1 || test == 5 || test == 6)
			f->exists = true;
		if (test == 2) {
			f->extra   = true;
			f->unknown = true;
		}
		if (test == 3)
			f->source_missing = true;
		if (test == 4)
			f->exists = true, f->nonempty_shard = 3;
		if (test == 5)
			f->victim.mode = 0100644, f->victim.oid.hi |= 13ULL << 56;
		if (test == 6)
			f->victim.mode = 0040755, f->victim.oid.hi &= ~(255ULL << 56);
		if (test == 7)
			f->wrong_epoch = true;
		auto   id         = f->start(test == 8, test == 0, test == 1 ? "same" : "source",
                                   test == 1 ? "same" : "target");
		auto   r          = f->finish(id);
		status expected[] = {status::backend,      status::ok,        status::unsupported,
				     status::backend,      status::not_empty, status::not_directory,
				     status::is_directory, status::protocol,  status::unsupported};
		assert(r.code == expected[test] && !f->commits);
		assert(f->opened[1].occupied && f->opened[1].inode.mtime == 123);
		assert(f->opened[3].occupied);
		if (test == 0)
			assert(r.backend_rc == -1004);
		if (test == 3)
			assert(r.backend_rc == -1005);
		if (test == 2)
			assert(f->attribute_requests == 2 && !r.flags && load(f->outer.accepting));
	}
	{
		auto f    = std::make_unique<rename_fixture>();
		f->exists = true;
		auto id   = f->start();
		f->reach_commit();
		f->committed(0, false);
		assert(cancel(f->outer, id) == status::ok);
		assert(namespace_drive(f->ns, 2) == status::again);
		assert(f->opened[1].inode.mtime == 123 && f->opened[3].occupied);
		f->wire(f->removal.commit.rpc).sent();
		auto r = f->finish(id);
		assert(r.code == status::ok && !f->opened[3].occupied &&
		       f->opened[1].inode.mtime != 123);
	}
	{
		auto f    = std::make_unique<rename_fixture>();
		f->exists = true;
		auto id   = f->start();
		f->reach_commit();
		assert(cancel(f->outer, id) == status::ok);
		auto r = f->finish(id);
		assert(r.code == status::canceled && !r.flags && f->opened[3].occupied &&
		       !f->commits);
	}
	{
		auto f    = std::make_unique<rename_fixture>();
		f->exists = true;
		auto id   = f->start();
		f->reach_commit();
		auto &w = f->wire(f->removal.commit.rpc);
		assert(crt_gpu::progress(w.rpc, w.t) == crt_gpu::error::ok);
		assert(namespace_drive(f->ns, 30000000002ULL) == status::recovery);
		result r{};
		assert(poll(f->outer, id, r) == status::again &&
		       release(f->outer, id) == status::busy);
		assert(f->opened[3].occupied && f->removal.commit.active &&
		       !load(f->outer.accepting));
	}
	{
		auto f    = std::make_unique<rename_fixture>();
		f->exists = true;
		auto id   = f->start();
		f->reach_commit();
		f->committed(-1006);
		auto r = f->finish(id);
		assert(r.code == status::backend && (r.flags & may_have_committed));
		assert(f->opened[1].inode.mtime == 123 && f->opened[3].occupied);
	}
	{
		auto        f = std::make_unique<rename_fixture>();
		std::string a(255, 'a'), b(255, 'b');
		auto        id = f->start(true, false, a.c_str(), b.c_str());
		f->reach_commit();
		f->committed();
		assert(f->finish(id).code == status::ok);
	}
	{
		auto f  = std::make_unique<rename_fixture>();
		auto id = f->start(false, true);
		f->reach_commit();
		f->committed();
		assert(f->finish(id).code == status::ok);
	}
	{
		auto f = std::make_unique<rename_fixture>();
		auto r = f->finish(f->start(false, true, "same", "same"));
		assert(r.code == status::backend && r.backend_rc == -1004 && !f->commits &&
		       !f->attribute_requests);
	}
	{
		auto f    = std::make_unique<rename_fixture>();
		f->exists = true;
		f->victim = f->source;
		auto r    = f->finish(f->start());
		assert(r.code == status::ok && !f->commits && !f->attribute_requests);
	}
	{
		auto f             = std::make_unique<rename_fixture>(4);
		f->exists          = true;
		f->victim.oid.hi   = (13ULL << 56) | (1ULL << 48) | (1ULL << 32);
		f->opened[3].inode = f->opened[4].inode = f->victim;
		auto id                                 = f->start(true);
		f->reach_commit();
		assert(f->removal.shards == 1);
		f->committed();
		assert(f->finish(id).code == status::ok && !f->opened[3].occupied);
	}
	{
		auto f  = std::make_unique<rename_fixture>();
		auto id = f->start();
		for (unsigned i = 0; i < 10 && !f->renaming.attributes.waiting; i++)
			f->step();
		assert(f->renaming.attributes.waiting);
		// step() may already have delivered a reply; it must still be drained.
		assert(cancel(f->outer, id) == status::ok);
		auto r = f->finish(id);
		assert(r.code == status::canceled && !r.flags && !f->commits);
	}
	{
		auto f    = std::make_unique<rename_fixture>();
		f->exists = true;
		auto id   = f->start();
		f->reach_commit();
		ticket queued{};
		assert(file_control(f->outer, 0, opcode::stat, (1u << 16) | 3, queued) ==
		       status::ok);
		f->committed();
		assert(f->finish(id).code == status::ok);
		assert(namespace_drive(f->ns, 2) == status::ok);
		result r{};
		assert(poll(f->outer, queued, r) == status::ok && r.code == status::stale);
	}
	{
		auto   f = std::make_unique<rename_fixture>();
		ticket id{};
		assert(namespace_rename(f->outer, 0, 1u << 16, "..", 2, 1u << 16, "new", 3, false,
					id) == status::invalid);
		assert(namespace_rename(f->outer, 0, 1u << 16, "old", 3, 1u << 16, "bad/name", 8,
					false, id) == status::invalid);
		f->ns.writable = false;
		auto r         = f->finish(f->start());
		assert(r.code == status::backend && r.backend_rc == -1001 && !f->metadata_requests);
	}
	for (unsigned count : {1u, 4u, 128u}) {
		auto f    = std::make_unique<rename_fixture>(count);
		f->exists = true;
		for (unsigned i = 0; i < DG_XATTR_COUNT; i++) {
			std::string name = "x:user." + std::to_string(i);
			if (i == 7)
				name.append(DG_XATTR_KEY - name.size(), 'a');
			std::vector<uint8_t> value(i * 53);
			for (unsigned b = 0; b < value.size(); b++)
				value[b] = uint8_t(i * 19 + b);
			f->values.emplace_back(name, value);
		}
		auto id = f->start(true);
		f->reach_commit();
		assert(f->value_requests == DG_XATTR_COUNT &&
		       f->renaming.xattrs.count == DG_XATTR_COUNT);
		unsigned found = 0;
		for (unsigned i = 0; i < f->removal.transaction.op_count; i++) {
			const auto &o = f->removal.transaction.ops[i];
			if (o.kind != DG_TX_XATTR_UPDATE)
				continue;
			const auto &value = f->values[found++];
			assert(o.akey_length == value.first.size() &&
			       !memcmp(o.akey, value.first.data(), o.akey_length));
			assert(o.value_length == value.second.size());
			if (o.value_length)
				assert(!memcmp(f->removal.transaction.values + o.value_offset,
					       value.second.data(), o.value_length));
		}
		assert(found == DG_XATTR_COUNT);
		f->committed();
		assert(f->finish(id).code == status::ok);
	}
	for (unsigned mode = 0; mode < 5; mode++) {
		auto f = std::make_unique<rename_fixture>();
		if (mode == 0)
			for (unsigned i = 0; i < 9; i++)
				f->values.emplace_back("x:" + std::to_string(i),
						       std::vector<uint8_t>{1});
		else
			f->values.emplace_back(
			    "x:binary",
			    std::vector<uint8_t>(mode == 1 ? DG_XATTR_DEFAULT_BUDGET + 1 : 32, 7));
		if (mode == 2)
			f->wrong_value_epoch = true;
		if (mode == 3)
			f->value_error = -1006;
		if (mode == 4)
			f->values.emplace_back("x:binary", std::vector<uint8_t>{2});
		auto r = f->finish(f->start());
		assert(!f->commits && f->opened[1].inode.mtime == 123 && f->opened[3].occupied);
		assert(r.code == (mode < 2    ? status::exhausted
				  : mode == 3 ? status::backend
					      : status::protocol));
	}
	{
		auto f                   = std::make_unique<rename_fixture>();
		f->renaming.value_budget = DG_XATTR_VALUE;
		f->values.emplace_back("x:max", std::vector<uint8_t>(DG_XATTR_VALUE, 0xab));
		auto id = f->start();
		f->reach_commit();
		assert(f->renaming.xattrs.bytes == DG_XATTR_VALUE);
		f->committed();
		assert(f->finish(id).code == status::ok);
	}
	{
		auto f = std::make_unique<rename_fixture>();
		f->values.emplace_back("x:empty", std::vector<uint8_t>{});
		f->renaming.value_budget = 0;
		auto id                  = f->start();
		f->reach_commit();
		assert(f->renaming.xattrs.bytes == 0 && f->value_requests == 1);
		f->committed();
		assert(f->finish(id).code == status::ok);
	}
	for (bool timeout : {false, true}) {
		auto f = std::make_unique<rename_fixture>();
		f->values.emplace_back("x:owned", std::vector<uint8_t>{1, 0, 2});
		auto id = f->start();
		for (unsigned i = 0; i < 32 && !f->renaming.value_active; i++) {
			auto rc = namespace_drive(f->ns, 2);
			assert(rc == status::ok || rc == status::again);
			auto phase = f->renaming.phase;
			if ((phase == rename_phase::source || phase == rename_phase::destination) &&
			    f->tasks[0].request_slot &&
			    f->wire(f->engine.rpc).calls[0].state == crt_gpu::call_state::queued)
				f->metadata();
			if (phase == rename_phase::attributes && f->renaming.attributes.waiting &&
			    f->wire(f->renaming.attributes.rpc).calls[0].state ==
				crt_gpu::call_state::queued)
				f->attribute();
		}
		assert(f->renaming.value_active);
		assert(namespace_drive(f->ns, 2) == status::ok);
		auto &w = f->wire(f->engine.rpc);
		assert(crt_gpu::progress(w.rpc, w.t) == crt_gpu::error::ok);
		result r{};
		if (timeout) {
			assert(namespace_drive(f->ns, 30000000002ULL) == status::recovery);
			assert(poll(f->outer, id, r) == status::again &&
			       release(f->outer, id) == status::busy);
			assert(f->renaming.value_active && !load(f->outer.accepting));
		} else {
			f->value(false);
			assert(cancel(f->outer, id) == status::ok);
			assert(namespace_drive(f->ns, 2) == status::ok);
			assert(poll(f->outer, id, r) == status::again &&
			       release(f->outer, id) == status::busy);
			w.sent();
			r = f->finish(id);
			assert(r.code == status::canceled && !r.flags);
		}
		assert(!f->commits && f->opened[1].inode.mtime == 123);
	}
	puts("GPU rename: cross-parent files, directory replacements, metadata guards and "
	     "ownership passed");
}
