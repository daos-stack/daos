/*
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef DAOS_GPU_OID_TYPES_H
#define DAOS_GPU_OID_TYPES_H
#include <stdint.h>
#define DG_OID_LEASE_ABI 1u
struct dg_oid {
	uint64_t lo, hi;
};
/* A setup-only grant from daos_cont_alloc_oids. The low 32 bits of hi are
 * device-owned; the upper bits are produced by daos_obj_generate_oid.
 * Transfer a lease to exactly one allocator. Never restore/copy a used lease.
 */
struct dg_oid_lease {
	uint32_t abi, count;
	uint64_t lo, file_hi, directory_hi;
};
#endif
