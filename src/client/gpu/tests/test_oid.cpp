/*
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "../oid.cuh"
#include <cassert>
#include <cstdio>
#include <thread>
#include <vector>
using namespace daos_gpu;
int
main()
{
	constexpr uint32_t       count = 100000;
	oid_allocator            a{{DG_OID_LEASE_ABI, count, 42, 13ULL << 56, 1ULL << 32}, {0}};
	std::vector<uint32_t>    seen(count);
	std::vector<std::thread> threads;
	for (uint32_t t = 0; t < 16; t++)
		threads.emplace_back([&, t] {
			for (;;) {
				dg_oid o{};
				auto   rc = oid_allocate(a, t & 1, o);
				if (rc == status::exhausted)
					break;
				assert(rc == status::ok && o.lo == 42);
				assert((o.hi & ~uint64_t(UINT32_MAX)) ==
				       ((t & 1) ? a.lease.file_hi : a.lease.directory_hi));
				uint32_t i = uint32_t(o.hi);
				assert(i && i <= count);
				assert(__atomic_fetch_add(&seen[i - 1], 1, __ATOMIC_RELAXED) == 0);
			}
		});
	for (auto &t : threads)
		t.join();
	for (auto n : seen)
		assert(n == 1);
	dg_oid sentinel{7, 9};
	assert(oid_allocate(a, true, sentinel) == status::exhausted);
	assert(sentinel.lo == 7 && sentinel.hi == 9 && load(a.next) == count);
	a.lease.count = UINT32_MAX;
	store(a.next, UINT32_MAX - 1);
	assert(oid_allocate(a, true, sentinel) == status::ok);
	assert(uint32_t(sentinel.hi) == UINT32_MAX);
	assert(oid_allocate(a, false, sentinel) == status::exhausted);
	assert(load(a.next) == UINT32_MAX);
	a.lease.lo = 0;
	assert(oid_allocate(a, false, sentinel) == status::invalid);
	puts("GPU OIDs: concurrent uniqueness, type bits, exhaustion and no wrap passed");
}
