/*
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "../layout.cuh"
#include <cassert>
#include <cstdio>
#include <memory>
#ifdef DG_LAYOUT_REFERENCE
extern "C" int
dg_layout_reference(const dg_layout_map *, dg_oid, uint32_t *, uint32_t);
#endif
using namespace daos_gpu;
int
main()
{
	auto     storage     = std::make_unique<dg_layout_map>();
	auto    &m           = *storage;
	unsigned comparisons = 0;
	for (unsigned racks = 1; racks <= 3; racks++)
		for (unsigned ranks = 1; ranks <= 4; ranks++)
			for (unsigned targets = 1; targets <= 5; targets++) {
				m              = {};
				m.abi          = DG_LAYOUT_ABI;
				m.version      = 7;
				m.domain_count = 1 + racks + racks * ranks;
				m.target_count = racks * ranks * targets;
				m.domains[0]   = {99, 1, racks, 0, m.target_count};
				for (unsigned r = 0; r < racks; r++) {
					m.domains[1 + r] = {r + 40, 1 + racks + r * ranks, ranks,
							    r * ranks * targets, ranks * targets};
					for (unsigned n = 0; n < ranks; n++)
						m.domains[1 + racks + r * ranks + n] = {
						    100 + r * ranks + n, 0, 0,
						    (r * ranks + n) * targets, targets};
				}
				assert(layout_valid(m));
				uint64_t random = 42;
				for (unsigned sample = 0; sample < 128; sample++) {
					random = random * 2862933555777941757ULL + 1;
					dg_oid   oid{random, (random & UINT32_MAX) | (1ULL << 48) |
                                                               (65535ULL << 32) |
                                                               ((sample & 1) ? (13ULL << 56) : 0)};
					uint32_t out[DG_LAYOUT_TARGETS]{}, count = 0;
					auto     rc =
					    layout_place(m, oid, 7, out, DG_LAYOUT_TARGETS, count);
					if (rc != status::ok)
						fprintf(stderr,
							"failed topology %u %u %u sample%u rc%d\n",
							racks, ranks, targets, sample, int(rc));
					assert(rc == status::ok);
					assert(count == m.target_count);
					bool seen[DG_LAYOUT_TARGETS]{};
					for (uint32_t i = 0; i < count; i++) {
						assert(out[i] < count && !seen[out[i]]);
						seen[out[i]] = true;
					}
#ifdef DG_LAYOUT_REFERENCE
					uint32_t cpu[DG_LAYOUT_TARGETS]{};
					assert(!dg_layout_reference(&m, oid, cpu, count));
					for (uint32_t i = 0; i < count; i++) {
						if (out[i] != cpu[i])
							fprintf(
							    stderr,
							    "mismatch racks=%u ranks=%u tgts=%u "
							    "sample=%u shard=%u GPU=%u CPU=%u\n",
							    racks, ranks, targets, sample, i,
							    out[i], cpu[i]);
						assert(out[i] == cpu[i]);
					}
#endif
					comparisons++;
				}
			}
	uint32_t out[DG_LAYOUT_TARGETS]{}, count = 0;
	dg_oid   oid{42, (1ULL << 48) | (1ULL << 32)};
	assert(layout_place(m, oid, 6, out, DG_LAYOUT_TARGETS, count) == status::recovery);
	assert(layout_place(m, oid, 7, out, DG_LAYOUT_TARGETS, count) == status::ok && count == 1);
	oid.hi |= 8ULL << 48;
	assert(layout_place(m, oid, 7, out, DG_LAYOUT_TARGETS, count) == status::unsupported);
	m.domains[1].children = 0;
	assert(!layout_valid(m));
	printf("GPU layout: %u dynamic OIDs across healthy multi-domain topologies passed",
	       comparisons);
#ifdef DG_LAYOUT_REFERENCE
	printf(" against real CPU jump-v2 placement");
#endif
	puts("");
}
