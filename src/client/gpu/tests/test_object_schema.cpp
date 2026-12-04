/*
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "../object.cuh"
#include "schema_fixture.h"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <memory>
using namespace daos_gpu;
int
main()
{
	struct scratch {
		dg_object_binding binding;
		uint8_t           cpu[1024], gpu[2048];
	};
	auto     storage  = std::make_unique<scratch>();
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
	puts("GPU objects: 1536 requests match real CPU v10 serializers; CPU replies decode "
	     "correctly");
}
