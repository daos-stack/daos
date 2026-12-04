/*
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef DAOS_GPU_OID_CUH
#define DAOS_GPU_OID_CUH
#include "oid_types.h"
#include "include/daos_gpu/queue.cuh"
namespace daos_gpu
{
struct oid_allocator {
	dg_oid_lease lease;
	atomic32     next;
};
DG_HD inline bool
oid_lease_valid(const dg_oid_lease &l)
{
	return l.abi == DG_OID_LEASE_ABI && l.count && l.lo && !(l.file_hi & UINT32_MAX) &&
	       !(l.directory_hi & UINT32_MAX) && (l.file_hi >> 56) == 13 && !(l.directory_hi >> 56);
}
/* Concurrent device callers share this allocator. A successful allocation
 * consumes its ID permanently, even if subsequent create/placement fails.
 * Exhaustion never wraps and never asks a host request service for a refill.
 */
DG_HD inline status
oid_allocate(oid_allocator &a, bool file, dg_oid &out)
{
	if (!oid_lease_valid(a.lease))
		return status::invalid;
	uint32_t index = load(a.next);
	for (;;) {
		if (index >= a.lease.count)
			return status::exhausted;
		uint32_t old;
#ifdef __CUDA_ARCH__
		old = atomicCAS_system(&a.next.value, index, index + 1);
#else
		old = index;
		(void)__atomic_compare_exchange_n(&a.next.value, &old, index + 1, false,
						  __ATOMIC_RELAXED, __ATOMIC_RELAXED);
#endif
		if (old == index)
			break;
		index = old;
	}
	out = {a.lease.lo, (file ? a.lease.file_hi : a.lease.directory_hi) | uint64_t(index + 1)};
	return status::ok;
}
} // namespace daos_gpu
#endif
