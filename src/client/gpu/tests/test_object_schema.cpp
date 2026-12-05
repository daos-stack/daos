/*
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "../dfs.cuh"
#include "../namespace.cuh"
#include "../transaction.cuh"
#include "schema_fixture.h"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <memory>
#include <string>
using namespace daos_gpu;
static void
test_transactions()
{
	auto                t   = std::make_unique<dg_transaction>();
	auto                cpu = std::make_unique<uint8_t[]>(256 * 1024);
	auto                gpu = std::make_unique<uint8_t[]>(DG_TRANSACTION_FRAME + 40);
	dg_transaction_plan p{};
	assert(!dg_schema_transaction_plan(&p));
	for (unsigned targets : {1u, 2u, 7u, 32u, 128u})
		for (unsigned length : {1u, 7u, 88u, 255u})
			for (unsigned shape = 0; shape < 3; shape++) {
				*t       = {};
				t->stamp = 0x123456789ab0000ULL;
				t->epoch = t->stamp - 100;
				for (unsigned i = 0; i < 16; i++)
					t->uuid[i] = uint8_t(i + 11);
				t->target_count = targets;
				for (unsigned i = 0; i < targets; i++)
					t->targets[i] = {23 + i * 7, 9 + i / 4, i % 4};
				// Reads first, then mutations. Include both inode and object-wide
				// validation, read-only participants, replacement object punches,
				// dkey punches and inline inode updates in the same transaction.
				for (unsigned i = 0; i < targets; i++) {
					auto &o = t->ops[t->op_count++];
					o.kind  = DG_TX_READ;
					o.oid = {1234567 + i, (1ULL << 48) | (65535ULL << 32) | i};
					o.target      = i;
					o.shard       = i;
					o.name_length = i % 2 ? 0 : length;
					memset(o.name, 'r' + i % 7, o.name_length);
				}
				unsigned writes = shape == 2 ? 1 : targets;
				for (unsigned i = 0; i < writes; i++) {
					auto &o = t->ops[t->op_count++];
					o.kind =
					    shape == 0 ? DG_TX_PUNCH_OBJECT : DG_TX_INODE_UPDATE;
					o.oid = {999999 + i, (1ULL << 48) | (65535ULL << 32) | i};
					o.target      = i;
					o.shard       = i;
					o.name_length = shape == 0 ? 0 : length;
					memset(o.name, 'w' - i % 7, o.name_length);
					for (unsigned b = 0; b < sizeof(o.inode); b++)
						o.inode[b] = uint8_t(b + i);
				}
				auto &o       = t->ops[t->op_count++];
				o.kind        = DG_TX_PUNCH_DKEY;
				o.oid         = {888888, (1ULL << 48) | (65535ULL << 32)};
				o.target      = 0;
				o.name_length = length;
				memset(o.name, 's', length);
				size_t   n = 0;
				uint32_t m = 0;
				assert(tx_valid(p, *t));
				int rc =
				    dg_schema_transaction(&p, t.get(), cpu.get(), 256 * 1024, &n);
				if (rc)
					fprintf(
					    stderr,
					    "CPD reference rc=%d targets=%u length=%u shape=%u\n",
					    rc, targets, length, shape);
				assert(!rc);
				if (n + 40 > DG_TRANSACTION_FRAME - CRT_NATIVE_HEADER_SIZE) {
					assert(!tx_encode(p, *t, 123, 2000000000, gpu.get(),
							  DG_TRANSACTION_FRAME + 40, m));
					assert(!m);
					continue;
				}
				assert(tx_encode(p, *t, 123, 2000000000, gpu.get(),
						 DG_TRANSACTION_FRAME + 40, m));
				assert(m == n + 40 && !memcmp(cpu.get(), gpu.get(), 8));
				if (memcmp(cpu.get() + 8, gpu.get() + 48, n - 8)) {
					for (unsigned j = 8; j < n; j++)
						if (cpu[j] != gpu[j + 40]) {
							fprintf(stderr,
								"CPD mismatch targets=%u name=%u "
								"shape=%u byte=%u CPU=%u GPU=%u\n",
								targets, length, shape, j,
								unsigned(cpu[j]),
								unsigned(gpu[j + 40]));
							break;
						}
					assert(false);
				}
				// Every truncation must fail without an accepted transaction
				// length.
				if (targets == 1 && length == 1 && shape == 1)
					for (uint32_t cap = 0; cap < m; cap++) {
						uint32_t ignored = 55;
						assert(!tx_encode(p, *t, 123, 2000000000, gpu.get(),
								  cap, ignored));
						assert(!ignored);
					}
			}
	for (int32_t top : {0, -1009})
		for (int32_t sub : {0, -2021}) {
			size_t bytes = 0;
			assert(!dg_schema_transaction_reply(top, 19, 1234567, sub, top ? 0 : 1,
							    cpu.get(), DG_TRANSACTION_FRAME,
							    &bytes));
			memcpy(gpu.get(), cpu.get(), 8);
			crt_gpu::codec h(gpu.get() + 8, 24, false);
			h.integer(1, 1);
			h.integer(0, 1);
			h.integer(24, 2);
			h.integer(t->stamp + 1, 8);
			h.integer(123, 8);
			h.integer(0, 4);
			memcpy(gpu.get() + 32, cpu.get() + 8, bytes - 8);
			transaction_reply r{};
			assert(tx_decode(gpu.get(), uint32_t(bytes + 24), 123, r));
			assert(r.rc == (top ? top : sub) && r.version == 19);
			if (!top)
				assert(r.epoch == 1234567);
			for (uint32_t cap = 0; cap < bytes + 24; cap++)
				assert(!tx_decode(gpu.get(), cap, 123, r));
			assert(!tx_decode(gpu.get(), uint32_t(bytes + 24), 124, r));
		}
	puts("GPU CPD: CPD transactions match real CPU serializers (oversized batches rejected)");
}
static void
test_remove_schema()
{
	auto                e     = std::make_unique<namespace_engine>();
	auto                state = std::make_unique<namespace_removal>();
	auto                map   = std::make_unique<dg_layout_map>();
	auto                q     = std::make_unique<slot>();
	auto                cpu   = std::make_unique<uint8_t[]>(DG_TRANSACTION_FRAME);
	auto                gpu   = std::make_unique<uint8_t[]>(DG_TRANSACTION_FRAME);
	dg_transaction_plan plan{};
	assert(!dg_schema_transaction_plan(&plan));
	e->map             = map.get();
	e->removal         = state.get();
	e->active          = q.get();
	q->req.dkey_length = 255;
	memset(q->req.dkey, 'x', 255);
	map->abi          = DG_LAYOUT_ABI;
	map->version      = 19;
	map->domain_count = 1;
	for (unsigned count : {1u, 4u, 128u})
		for (bool directory : {false, true}) {
			map->target_count = count;
			map->domains[0]   = {42, 0, 0, 0, count};
			for (unsigned i = 0; i < count; i++) {
				map->targets[i].id   = 23 + i * 7;
				map->targets[i].rank = 7 + i / 4;
				map->targets[i].tag  = i % 4;
			}
			state->parent = {12, (1ULL << 48) | (65535ULL << 32)};
			state->victim = {99, (1ULL << 48) | (65535ULL << 32) |
						 (directory ? 0 : (13ULL << 56))};
			assert(layout_place(*map, state->parent, 19, state->layout,
					    DG_LAYOUT_TARGETS, state->shards) == status::ok);
			state->parent_shard = placement_group(object_hash(q->req.dkey, 255), count);
			state->parent_target = state->layout[state->parent_shard];
			assert(layout_place(*map, state->victim, 19, state->layout,
					    DG_LAYOUT_TARGETS, state->shards) == status::ok);
			state->directory = directory;
			assert(remove_assemble(*e));
			auto &t = state->transaction;
			t.stamp = 0x123456789ab0000ULL;
			t.epoch = t.stamp - 100;
			memset(t.uuid, 1, 16);
			size_t   c = 0;
			uint32_t g = 0;
			assert(
			    !dg_schema_transaction(&plan, &t, cpu.get(), DG_TRANSACTION_FRAME, &c));
			assert(tx_encode(plan, t, 123, 2000000000, gpu.get(), DG_TRANSACTION_FRAME,
					 g));
			assert(g == c + 40 && !memcmp(cpu.get() + 8, gpu.get() + 48, c - 8));
			assert(g + CRT_NATIVE_HEADER_SIZE <= remove_frame_bound(count));
		}
	puts("GPU remove: assembled 1/4/128-shard transactions match real CPU CPD serializers");
}
static void
test_akey_schema()
{
	auto plan = std::make_unique<dg_akey_plan>();
	auto cpu = std::make_unique<uint8_t[]>(2048), gpu = std::make_unique<uint8_t[]>(2048);
	for (unsigned length : {1u, 7u, 128u, 255u}) {
		void *fixture = nullptr;
		assert(!dg_schema_akey(length, plan.get(), &fixture));
		assert(akey_plan_valid(*plan));
		for (unsigned i = 0; i < 16; i++) {
			dg_oid  oid{1234 + i, (1ULL << 48) | (65535ULL << 32) | i};
			uint8_t key[255], anchor[DG_DIRECTORY_ANCHOR_SIZE]{};
			memset(key, 'a' + i, length);
			anchor[0]  = 1;
			anchor[16] = uint8_t(i);
			dg_layout_target target{7, 3, 23, {0}};
			size_t           c = 0;
			uint32_t         g = 0;
			assert(!dg_schema_akey_reference(fixture, oid, i, key, anchor, 1234567,
							 cpu.get(), 2048, &c));
			assert(akey_encode(*plan, oid, i, target, key, anchor, 1234567, 1234568,
					   123, 2000000000, gpu.get(), 2048, g));
			assert(g == c + 40 && !memcmp(cpu.get() + 8, gpu.get() + 48, c - 8));
			if (!i && length == 255)
				for (uint32_t cap = 0; cap < g; cap++) {
					uint32_t ignored = 0;
					assert(!akey_encode(*plan, oid, i, target, key, anchor,
							    1234567, 1234568, 123, 2000000000,
							    gpu.get(), cap, ignored));
				}
		}
		dg_schema_fixture_free(fixture);
	}
	for (const char *key : {"DFS_INODE", "x:user/test"}) {
		uint8_t anchor[DG_DIRECTORY_ANCHOR_SIZE]{};
		anchor[0]    = 3;
		anchor[16]   = 123;
		size_t bytes = 0;
		assert(!dg_schema_akey_reply(key, uint32_t(strlen(key)), anchor, cpu.get(), 2048,
					     &bytes));
		memcpy(gpu.get(), cpu.get(), 8);
		crt_gpu::codec h(gpu.get() + 8, 24, false);
		h.integer(1, 1);
		h.integer(0, 1);
		h.integer(24, 2);
		h.integer(1234568, 8);
		h.integer(123, 8);
		h.integer(0, 4);
		memcpy(gpu.get() + 32, cpu.get() + 8, bytes - 8);
		directory_reply reply{};
		assert(directory_decode(gpu.get(), uint32_t(bytes + 24), 123, reply, true));
		assert(reply.entry.length == strlen(key) &&
		       !memcmp(reply.entry.name, key, strlen(key)) &&
		       !memcmp(reply.anchor, anchor, sizeof(anchor)));
		for (unsigned cap = 0; cap < bytes + 24; cap++)
			assert(!directory_decode(gpu.get(), cap, 123, reply, true));
	}
	std::string longest = "x:" + std::string(255, 'n');
	uint8_t     anchor[DG_DIRECTORY_ANCHOR_SIZE]{};
	anchor[0]    = 3;
	size_t bytes = 0;
	assert(!dg_schema_akey_reply(longest.data(), uint32_t(longest.size()), anchor, cpu.get(),
				     2048, &bytes));
	memcpy(gpu.get(), cpu.get(), 8);
	crt_gpu::codec h(gpu.get() + 8, 24, false);
	h.integer(1, 1);
	h.integer(0, 1);
	h.integer(24, 2);
	h.integer(1234568, 8);
	h.integer(123, 8);
	h.integer(0, 4);
	memcpy(gpu.get() + 32, cpu.get() + 8, bytes - 8);
	directory_reply reply{};
	assert(directory_decode(gpu.get(), uint32_t(bytes + 24), 123, reply, true));
	assert(reply.entry.length == 257 && !memcmp(reply.entry.name, longest.data(), 257));
	puts("GPU rename: akey requests and raw-key replies match real CPU serializers");
}
static void
test_rename_schema()
{
	auto          e   = std::make_unique<namespace_engine>();
	auto          s   = std::make_unique<namespace_renaming>();
	auto          r   = std::make_unique<namespace_removal>();
	auto          map = std::make_unique<dg_layout_map>();
	auto          q   = std::make_unique<slot>();
	auto          cpu = std::make_unique<uint8_t[]>(DG_TRANSACTION_FRAME);
	auto          gpu = std::make_unique<uint8_t[]>(DG_TRANSACTION_FRAME);
	object_engine base{};
	dg_clock      clock{0, 0x1000000000000000ULL, 0, 100000000000ULL, 1000000000ULL, {1}};
	auto          arena = std::make_unique<uint8_t[]>(DG_XATTR_BUFFER_SIZE);
	for (unsigned i = 0; i < DG_XATTR_BUFFER_SIZE; i++)
		arena[i] = uint8_t(i * 19);
	crt_gpu::region region{reinterpret_cast<uintptr_t>(arena.get()), DG_XATTR_BUFFER_SIZE, 1, 2,
			       3};
	crt_gpu::bulk_session bulk{};
	bulk.regions      = &region;
	bulk.region_count = 1;
	crt_gpu::rpc rpc{};
	rpc.bulk           = &bulk;
	base.rpc           = &rpc;
	base.clock         = &clock;
	e->object          = &base;
	e->renaming        = s.get();
	e->removal         = r.get();
	e->map             = map.get();
	e->active          = q.get();
	q->req.dkey_length = q->req.akey_length = 255;
	memset(q->req.dkey, 'a', 255);
	memset(q->req.destination, 'b', 255);
	map->abi          = DG_LAYOUT_ABI;
	map->version      = 19;
	map->domain_count = 1;
	dg_transaction_plan plan{};
	assert(!dg_schema_transaction_plan(&plan));
	for (unsigned count : {1u, 4u, 128u})
		for (bool directory : {false, true})
			for (bool replace : {false, true}) {
				map->target_count = count;
				map->domains[0]   = {42, 0, 0, 0, count};
				for (unsigned i = 0; i < count; i++)
					map->targets[i] = {7 + i / 4, i % 4, 23 + i * 7, {0}};
				s->source_parent      = {12, (1ULL << 48) | (65535ULL << 32)};
				s->destination_parent = {directory ? 12u : 22u,
							 (1ULL << 48) | (65535ULL << 32)};
				s->source_oid         = {101, (1ULL << 48) | (65535ULL << 32) |
								  (directory ? 0 : (13ULL << 56))};
				s->destination_oid    = {99, s->source_oid.hi};
				s->destination_exists = replace;
				s->source_directory = s->destination_directory = directory;
				namespace_inode inode{};
				inode.oid        = s->source_oid;
				inode.mode       = directory ? 0040755 : 0100644;
				inode.chunk_size = 1048576;
				inode_encode(inode, s->source_inode);
				assert(layout_place(*map, s->source_parent, 19, r->layout,
						    DG_LAYOUT_TARGETS, r->shards) == status::ok);
				s->source_shard =
				    placement_group(object_hash(q->req.dkey, 255), count);
				s->source_target = r->layout[s->source_shard];
				assert(layout_place(*map, s->destination_parent, 19, r->layout,
						    DG_LAYOUT_TARGETS, r->shards) == status::ok);
				s->destination_shard =
				    placement_group(object_hash(q->req.destination, 255), count);
				s->destination_target = r->layout[s->destination_shard];
				if (replace)
					assert(layout_place(*map, s->destination_oid, 19, r->layout,
							    DG_LAYOUT_TARGETS,
							    r->shards) == status::ok);
				s->xattrs.count     = 3;
				s->xattrs.bytes     = DG_XATTR_VALUE;
				s->value_budget     = DG_XATTR_VALUE;
				uint32_t lengths[3] = {0, 257, DG_XATTR_VALUE - 257};
				for (unsigned x = 0; x < 3; x++) {
					auto &v      = s->xattrs.entries[x];
					v.key_length = x == 2 ? DG_XATTR_KEY : 3;
					v.key[0]     = 'x';
					v.key[1]     = ':';
					for (unsigned j = 2; j < v.key_length; j++)
						v.key[j] = uint8_t('a' + x);
					v.value_length = lengths[x];
				}
				r->transaction.epoch = clock.hlc - 100;
				assert(rename_assemble(*e, 1));
				auto &t = r->transaction;
				t.stamp = clock.last + 1;
				memset(t.uuid, 1, 16);
				size_t   c = 0;
				uint32_t g = 0;
				assert(!dg_schema_transaction(&plan, &t, cpu.get(),
							      DG_TRANSACTION_FRAME, &c));
				assert(tx_encode(plan, t, 123, 2000000000, gpu.get(),
						 DG_TRANSACTION_FRAME, g));
				assert(g == c + 40 &&
				       !memcmp(cpu.get() + 8, gpu.get() + 48, c - 8));
				assert(g + CRT_NATIVE_HEADER_SIZE <=
				       rename_frame_bound(count, DG_XATTR_VALUE));
			}
	puts("GPU rename: 1/4/128-shard assemblies match real CPU CPD serializers");
}
static void
test_xattr_fetch_schema()
{
	auto  prototype = std::make_unique<dg_namespace_plan>();
	auto  binding   = std::make_unique<dg_object_binding>();
	auto  cpu = std::make_unique<uint8_t[]>(2048), gpu = std::make_unique<uint8_t[]>(2048);
	void *fixture = nullptr;
	assert(!dg_schema_xattr(prototype.get(), &fixture));
	for (unsigned dl : {1u, 7u, 255u})
		for (unsigned al : {2u, 64u, 255u, 257u}) {
			dg_oid            oid{1234, (1ULL << 48) | (65535ULL << 32)};
			dg_layout_target  target{7, 3, 23, {0}};
			dg_rebind_offsets f{}, u{};
			assert(xattr_resize(prototype->binding.fetch, prototype->fetch, dl, al,
					    binding->fetch, f));
			assert(xattr_resize(prototype->binding.update, prototype->update, dl, al,
					    binding->update, u));
			assert(namespace_rebind_plan(binding->fetch, f, oid, 3, target));
			assert(namespace_rebind_plan(binding->update, u, oid, 3, target));
			binding->writable = 0;
			assert(binding_valid(*binding));
			request q{};
			q.operation   = opcode::fetch;
			q.length      = DG_XATTR_VALUE;
			q.epoch       = 1234567;
			q.dkey_length = dl;
			q.akey_length = al;
			memset(q.dkey, 'a', dl);
			memset(q.akey, 'b', al);
			q.akey[0] = 'x';
			q.akey[1] = ':';
			crt_gpu::bulk_descriptor descriptor{};
			descriptor.lease_id    = (1ULL << 32) | 1;
			descriptor.count       = 1;
			descriptor.length      = DG_XATTR_VALUE;
			descriptor.access      = CRT_NATIVE_REMOTE_WRITE;
			descriptor.segments[0] = {0x123456780000ULL, DG_XATTR_VALUE, 123};
			uint8_t        field[44];
			crt_gpu::codec packed(field, 44, false);
			assert(crt_gpu::bulk_encode(packed, &descriptor) == crt_gpu::error::ok);
			uint8_t  uuid[16] = {1};
			size_t   c        = 0;
			uint32_t g        = 0;
			assert(!dg_schema_xattr_reference(fixture, oid, 3, q.dkey, dl, q.akey, al,
							  q.epoch, field, cpu.get(), 2048, &c));
			assert(object_encode(binding->fetch, q, 1234568, uuid, 123, 2000000000,
					     descriptor, gpu.get(), 2048, g));
			assert(g == c + 40 && !memcmp(cpu.get() + 8, gpu.get() + 48, c - 8));
		}
	dg_schema_fixture_free(fixture);
	puts("GPU xattr: variable SINGLE fetches match CPU serializers for 255/257-byte keys");
}
int
main()
{
	test_xattr_fetch_schema();
	test_akey_schema();
	test_rename_schema();
	test_remove_schema();
	test_transactions();
	struct scratch {
		dg_object_binding binding;
		uint8_t           cpu[1024], gpu[2048];
	};
	auto     storage = std::make_unique<scratch>();
	uint64_t hash    = 0x123456789abcdef0ULL;
	for (uint32_t count = 1; count <= DG_MAX_SHARDS; count++)
		for (unsigned i = 0; i < 1000; i++) {
			hash = hash * 2862933555777941757ULL + 1;
			assert(placement_group(hash, count) == dg_schema_group(hash, count));
		}
	auto ns = std::make_unique<dg_namespace_plan>();
	for (uint32_t length : {1u, 7u, 8u, 31u, 64u, 127u, 254u, 255u}) {
		void *fixture = nullptr;
		assert(!dg_schema_namespace(length, ns.get(), &fixture));
		assert(binding_valid(ns->binding));
		for (auto mode : {DG_FETCH, DG_UPDATE}) {
			for (unsigned iteration = 0; iteration < 16; iteration++) {
				auto &binding = storage->binding;
				binding       = ns->binding;
				dg_oid           oid{0x1234567890abcdefULL + iteration,
                                           (1ULL << 48) | (65535ULL << 32) | iteration};
				dg_layout_target target{7, 3, 23, {0}};
				uint32_t         shard = iteration * 3;
				assert(namespace_rebind_plan(binding.fetch, ns->fetch, oid, shard,
							     target));
				assert(namespace_rebind_plan(binding.update, ns->update, oid, shard,
							     target));
				request q{};
				q.dkey_length = length;
				q.akey_length = 9;
				q.length      = 88;
				for (uint32_t b = 0; b < length; b++)
					q.dkey[b] = uint8_t(b + iteration);
				memcpy(q.akey, "DFS_INODE", 9);
				uint8_t                  uuid[16] = {1};
				crt_gpu::bulk_descriptor d{};
				d.lease_id    = (1ULL << 32) | 1;
				d.count       = 1;
				d.length      = 88;
				d.access      = mode == DG_UPDATE ? CRT_NATIVE_REMOTE_READ
								  : CRT_NATIVE_REMOTE_WRITE;
				d.segments[0] = {0x123456780000ULL, 88, 123};
				uint8_t        field[44];
				crt_gpu::codec packed(field, 44, false);
				assert(crt_gpu::bulk_encode(packed, &d) == crt_gpu::error::ok);
				uint64_t stamp = 0x123456789ab0000ULL + iteration;
				size_t   cpu   = 0;
				uint32_t gpu   = 0;
				assert(!dg_schema_namespace_reference(
				    fixture, mode, oid, shard, q.dkey, stamp, uuid, field,
				    storage->cpu, sizeof(storage->cpu), &cpu));
				const auto &p = mode == DG_UPDATE ? binding.update : binding.fetch;
				assert(object_encode(p, q, stamp, uuid, (1ULL << 32) | 1,
						     2000000000, d, storage->gpu,
						     sizeof(storage->gpu), gpu));
				assert(gpu == cpu + 40 && !memcmp(storage->cpu, storage->gpu, 8));
				assert(!memcmp(storage->cpu + 8, storage->gpu + 48, cpu - 8));
			}
		}
		dg_schema_fixture_free(fixture);
	}
	auto  file         = std::make_unique<dg_file_plan>();
	void *file_fixture = nullptr;
	assert(!dg_schema_file(file.get(), &file_fixture));
	auto query           = std::make_unique<dg_query_plan>();
	auto reference_query = std::make_unique<dg_query_plan>();
	for (unsigned iteration = 0; iteration < 128; iteration++) {
		dg_oid           oid{0x8877665544332200ULL + iteration,
                           (13ULL << 56) | (1ULL << 48) | (65535ULL << 32) | iteration};
		uint32_t         shard = iteration;
		dg_layout_target target{7, 3, 23, {0}};
		auto            &binding = storage->binding;
		binding                  = file->binding;
		assert(namespace_rebind_plan(binding.fetch, file->fetch, oid, shard, target));
		assert(namespace_rebind_plan(binding.update, file->update, oid, shard, target));
		assert(namespace_rebind_plan(binding.punch, file->punch, oid, shard, target));
		*query = file->query;
		assert(rebind_query(*query, oid, shard, target, binding));
		assert(!dg_schema_file_query(file_fixture, oid, shard, reference_query.get()));
		assert(query->size == reference_query->size &&
		       !memcmp(query->bytes, reference_query->bytes, query->size));
		query->oid_offset = query->epoch_offset;
		assert(!rebind_query(*query, oid, shard, target, binding));
		for (auto mode : {DG_FETCH, DG_UPDATE, DG_PUNCH}) {
			request q{};
			q.dkey_length   = 8;
			q.akey_length   = 1;
			q.akey[0]       = '0';
			q.length        = 1 + iteration;
			q.record_offset = iteration * 17;
			uint64_t key    = 1234567 + iteration,
				 stamp  = 0x123456789ab0000ULL + iteration;
			for (unsigned b = 0; b < 8; b++)
				q.dkey[b] = uint8_t(key >> (b * 8));
			q.epoch                           = 0x123456789a00000ULL;
			uint8_t                  uuid[16] = {1};
			crt_gpu::bulk_descriptor d{};
			d.lease_id = (1ULL << 32) | 1;
			d.count    = 1;
			d.length   = q.length;
			d.access =
			    mode == DG_FETCH ? CRT_NATIVE_REMOTE_WRITE : CRT_NATIVE_REMOTE_READ;
			d.segments[0] = {0x123456780000ULL, q.length, 123};
			uint8_t        field[44];
			crt_gpu::codec packed(field, 44, false);
			assert(crt_gpu::bulk_encode(packed, &d) == crt_gpu::error::ok);
			size_t   cpu = 0;
			uint32_t gpu = 0;
			assert(!dg_schema_file_reference(
			    file_fixture, mode, oid, shard, key, q.record_offset, q.length, q.epoch,
			    stamp, uuid, field, storage->cpu, sizeof(storage->cpu), &cpu));
			const auto &p = mode == DG_FETCH    ? binding.fetch
					: mode == DG_UPDATE ? binding.update
							    : binding.punch;
			assert(object_encode_impl(p, q, stamp, uuid, (1ULL << 32) | 1, 2000000000,
						  mode == DG_PUNCH ? nullptr : &d, storage->gpu,
						  sizeof(storage->gpu), gpu));
			assert(gpu == cpu + 40 && !memcmp(storage->cpu, storage->gpu, 8));
			assert(!memcmp(storage->cpu + 8, storage->gpu + 48, cpu - 8));
		}
	}
	dg_schema_fixture_free(file_fixture);
	auto  directory         = std::make_unique<dg_directory_plan>();
	void *directory_fixture = nullptr;
	assert(!dg_schema_directory(directory.get(), &directory_fixture));
	assert(directory_plan_valid(*directory));
	for (unsigned iteration = 0; iteration < 128; iteration++) {
		dg_oid  oid{0xaabbccddee000000ULL + iteration,
                           (1ULL << 48) | (65535ULL << 32) | iteration};
		uint8_t anchor[DG_DIRECTORY_ANCHOR_SIZE]{};
		anchor[0] = 1;
		for (unsigned i = 16; i < sizeof(anchor); i++)
			anchor[i] = uint8_t(i * 3 + iteration);
		size_t   cpu = 0;
		uint32_t gpu = 0;
		assert(!dg_schema_directory_reference(directory_fixture, oid, iteration, anchor,
						      storage->cpu, sizeof(storage->cpu), &cpu));
		dg_layout_target target{7, 3, 23, {0}};
		assert(directory_encode(*directory, oid, iteration, target, anchor,
					0x123456789ab0000ULL, 123, 2000000000, storage->gpu,
					sizeof(storage->gpu), gpu));
		assert(gpu == cpu + 40 && !memcmp(storage->cpu, storage->gpu, 8));
		assert(!memcmp(storage->cpu + 8, storage->gpu + 48, cpu - 8));
		uint64_t read_epoch = 0x123456789ab0000ULL + iteration;
		assert(!dg_schema_directory_epoch_reference(directory_fixture, oid, iteration,
							    anchor, read_epoch, storage->cpu,
							    sizeof(storage->cpu), &cpu));
		assert(directory_encode(*directory, oid, iteration, target, anchor, read_epoch + 1,
					123, 2000000000, storage->gpu, sizeof(storage->gpu), gpu,
					read_epoch));
		assert(gpu == cpu + 40 && !memcmp(storage->cpu + 8, storage->gpu + 48, cpu - 8));
		if (!iteration)
			for (size_t cap = 0; cap < cpu; cap++) {
				size_t ignored = 0;
				assert(dg_schema_directory_reference(
					   directory_fixture, oid, iteration, anchor, storage->gpu,
					   cap, &ignored) != 0);
			}
	}
	for (unsigned length : {0u, 1u, 7u, 255u}) {
		char name[255];
		memset(name, 'x', sizeof(name));
		uint8_t anchor[DG_DIRECTORY_ANCHOR_SIZE]{};
		anchor[0]  = 3;
		size_t cpu = 0;
		assert(!dg_schema_directory_reply(0, 19, 1234, anchor, length ? name : nullptr,
						  length, storage->cpu, sizeof(storage->cpu),
						  &cpu));
		memcpy(storage->gpu, storage->cpu, 8);
		crt_gpu::codec h(storage->gpu + 8, 24, false);
		h.integer(1, 1);
		h.integer(0, 1);
		h.integer(24, 2);
		h.integer(1235, 8);
		h.integer(123, 8);
		h.integer(0, 4);
		memcpy(storage->gpu + 32, storage->cpu + 8, cpu - 8);
		directory_reply decoded{};
		assert(directory_decode(storage->gpu, uint32_t(cpu + 24), 123, decoded));
		assert(decoded.count == (length ? 1 : 0) && decoded.entry.length == length &&
		       decoded.anchor[0] == 3);
		if (length)
			assert(!memcmp(decoded.entry.name, name, length) &&
			       !decoded.entry.name[length]);
		for (unsigned cap = 0; cap < cpu + 24; cap++)
			assert(!directory_decode(storage->gpu, cap, 123, decoded));
	}
	dg_schema_fixture_free(directory_fixture);
	unsigned shapes[] = {1, 7, 8, 16, 31, 64};
	for (unsigned length : shapes) {
		auto &binding = storage->binding;
		void *fixture = nullptr;
		assert(!dg_schema_fixture(length, 65 - length, &binding, &fixture));
		assert(binding_valid(binding));
		for (uint32_t mode : {uint32_t(DG_FETCH), uint32_t(DG_UPDATE)}) {
			const auto &plan = mode == DG_FETCH ? binding.fetch : binding.update;
			for (unsigned iteration = 0; iteration < 128; iteration++) {
				request q{};
				q.operation   = mode == DG_FETCH ? opcode::fetch : opcode::update;
				q.dkey_length = length;
				q.akey_length = 65 - length;
				q.length      = 1 + iteration * 123;
				uint8_t uuid[16];
				for (unsigned i = 0; i < 64; i++) {
					q.dkey[i] = uint8_t(i * 19 + iteration);
					q.akey[i] = uint8_t(i * 13 + iteration);
				}
				for (unsigned i = 0; i < 16; i++)
					uuid[i] = uint8_t(i + iteration + 1);
				crt_gpu::bulk_descriptor descriptor{};
				descriptor.lease_id    = (uint64_t(iteration + 1) << 32) | 1;
				descriptor.count       = 1;
				descriptor.length      = q.length;
				descriptor.access      = mode == DG_UPDATE ? CRT_NATIVE_REMOTE_READ
									   : CRT_NATIVE_REMOTE_WRITE;
				descriptor.segments[0] = {0x123456780000ULL, q.length, 0x987654};
				uint8_t        field[44];
				crt_gpu::codec packed(field, sizeof(field), false);
				assert(crt_gpu::bulk_encode(packed, &descriptor) ==
				       crt_gpu::error::ok);
				auto    &cpu      = storage->cpu;
				auto    &gpu      = storage->gpu;
				size_t   cpu_size = 0;
				uint32_t gpu_size = 0;
				uint64_t stamp    = 0x123456789ab0000ULL + iteration;
				uint64_t id       = (uint64_t(iteration + 1) << 32) | 1;
				assert(!dg_schema_reference(fixture, mode, q.dkey, q.akey, q.length,
							    stamp, uuid, field, cpu, sizeof(cpu),
							    &cpu_size));
				// Generated callbacks unwind partial encodings. Exercise every
				// truncation boundary to catch invalid frees of borrowed fields.
				if (!iteration)
					for (size_t cap = 0; cap < cpu_size; cap++) {
						size_t ignored = 0;
						assert(dg_schema_reference(fixture, mode, q.dkey,
									   q.akey, q.length, stamp,
									   uuid, field, gpu, cap,
									   &ignored) != 0);
					}
				assert(object_encode(plan, q, stamp, uuid, id, 2000000000,
						     descriptor, gpu, sizeof(gpu), gpu_size));
				assert(gpu_size == cpu_size + 40 && !memcmp(cpu, gpu, 8));
				assert(!memcmp(cpu + 8, gpu + 48, cpu_size - 8));
				// Validate encoded CaRT routing/header fields independently of the
				// body template.
				crt_gpu::codec header(gpu + 8, 40, true);
				assert(header.integer(0, 1) == 1 && header.integer(0, 1) == 0 &&
				       header.integer(0, 2) == 40);
				assert(header.integer(0, 8) == stamp && header.integer(0, 8) == id);
				assert(header.integer(0, 4) == plan.opcode &&
				       header.integer(0, 4) == 0);
				assert(header.integer(0, 4) == UINT32_MAX &&
				       header.integer(0, 4) == ((7 << 8) | 3));
				assert(header.integer(0, 4) == 2000000000 && header.finish());
			}
		}
		dg_schema_fixture_free(fixture);
	}
	for (uint32_t mode : {uint32_t(DG_FETCH), uint32_t(DG_UPDATE)}) {
		for (uint64_t bytes : {uint64_t(0), uint64_t(1), uint64_t(4096)}) {
			auto  &body = storage->cpu;
			auto  &wire = storage->gpu;
			size_t n    = 0;
			assert(!dg_schema_reply(mode, 0, 19, 4567, bytes, body, sizeof(body), &n));
			memcpy(wire, body, 8);
			crt_gpu::codec h(wire + 8, 24, false);
			h.integer(1, 1);
			h.integer(0, 1);
			h.integer(24, 2);
			h.integer(5000, 8);
			h.integer(123, 8);
			h.integer(0, 4);
			memcpy(wire + 32, body + 8, n - 8);
			object_reply out{};
			assert(object_decode(wire, uint32_t(n + 24), 123, mode, bytes, out));
			assert(out.backend_rc == 0 && out.map_version == 19 && out.bytes == bytes);
			assert(!object_decode(wire, uint32_t(n + 24), 124, mode, bytes, out));
		}
	}
	{
		auto &binding = storage->binding;
		auto  query   = std::make_unique<dg_query_plan>();
		void *fixture = nullptr;
		assert(!dg_schema_array_fixture(&binding, query.get(), &fixture));
		assert(binding_valid(binding) && query_valid(*query, binding));
		for (uint32_t mode : {uint32_t(DG_FETCH), uint32_t(DG_UPDATE), uint32_t(DG_PUNCH)})
			for (unsigned i = 0; i < 128; i++) {
				request q{};
				q.operation     = mode == DG_FETCH ? opcode::fetch : opcode::update;
				q.dkey_length   = 8;
				q.akey_length   = 1;
				q.akey[0]       = '0';
				q.length        = 1 + i * 31;
				q.record_offset = 123 + i * 997;
				q.epoch         = 0x1000000012345678ULL;
				uint64_t key    = (uint64_t(i + 1) << 40) | 0x76543210;
				uint64_t stamp = q.epoch + 1, id = (uint64_t(i + 1) << 32) | 1;
				for (unsigned b = 0; b < 8; b++)
					q.dkey[b] = uint8_t(key >> (8 * b));
				uint8_t                  uuid[16] = {1};
				crt_gpu::bulk_descriptor d{};
				d.lease_id    = id;
				d.count       = 1;
				d.length      = q.length;
				d.access      = mode == DG_FETCH ? CRT_NATIVE_REMOTE_WRITE
								 : CRT_NATIVE_REMOTE_READ;
				d.segments[0] = {0x123456780000ULL, q.length, 0x987654};
				uint8_t        bulk[44];
				crt_gpu::codec packed(bulk, sizeof(bulk), false);
				assert(crt_gpu::bulk_encode(packed, &d) == crt_gpu::error::ok);
				size_t   n    = 0;
				uint32_t used = 0;
				auto    &cpu  = storage->cpu;
				auto    &gpu  = storage->gpu;
				assert(!dg_schema_array_reference(
				    fixture, mode, key, q.record_offset, q.length, q.epoch, stamp,
				    uuid, bulk, cpu, sizeof(cpu), &n));
				if (!i)
					for (size_t cap = 0; cap < n; cap++) {
						size_t ignored = 0;
						assert(dg_schema_array_reference(
						    fixture, mode, key, q.record_offset, q.length,
						    q.epoch, stamp, uuid, bulk, gpu, cap,
						    &ignored));
					}
				assert(object_encode(mode == DG_FETCH   ? binding.fetch
						     : mode == DG_PUNCH ? binding.punch
									: binding.update,
						     q, stamp, uuid, id, 2000000000, d, gpu,
						     sizeof(gpu), used));
				assert(used == n + 40 && !memcmp(cpu, gpu, 8) &&
				       !memcmp(cpu + 8, gpu + 48, n - 8));
			}
		for (bool empty : {false, true}) {
			auto  &body = storage->cpu;
			auto  &wire = storage->gpu;
			size_t n    = 0;
			assert(!dg_schema_query_reply(empty ? -1005 : 0, 19, 0x10000000,
						      empty ? 0 : 7, empty ? 0 : 31, empty ? 0 : 97,
						      body, sizeof(body), &n));
			memcpy(wire, body, 8);
			crt_gpu::codec h(wire + 8, 24, false);
			h.integer(1, 1);
			h.integer(0, 1);
			h.integer(24, 2);
			h.integer(0x10000001, 8);
			h.integer(123, 8);
			h.integer(0, 4);
			memcpy(wire + 32, body + 8, n - 8);
			dfs_size_reply r{};
			assert(query_decode(wire, uint32_t(n + 24), 123, 1024, r));
			assert(r.rc == (empty ? -1005 : 0) &&
			       r.size == (empty ? 0 : 6 * 1024 + 128));
			assert(r.max_epoch == 0xfffffff);
			for (uint32_t cap = 0; cap < n + 24; cap++)
				assert(!query_decode(wire, cap, 123, 1024, r));
		}
		dg_schema_fixture_free(fixture);
	}
	puts("GPU objects/DFS: 2688 requests match real CPU v10 serializers; CPU replies decode "
	     "correctly");
}
