/*
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef DAOS_GPU_NAMESPACE_FIXTURE_H
#define DAOS_GPU_NAMESPACE_FIXTURE_H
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
#endif
