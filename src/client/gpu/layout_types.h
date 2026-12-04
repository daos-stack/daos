/*
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef DAOS_GPU_LAYOUT_TYPES_H
#define DAOS_GPU_LAYOUT_TYPES_H
#include "oid_types.h"
#define DG_LAYOUT_ABI     2u
#define DG_LAYOUT_DOMAINS 256u
#define DG_LAYOUT_TARGETS 128u
struct dg_layout_domain {
	uint32_t id, children, child_count, targets, target_count;
};
struct dg_layout_target {
	uint32_t rank, tag, id; /* id is pool_component.co_id, not a map index. */
	char     uri[256];
};
/* Immutable healthy jump-v2 topology, no PDA or redundancy. Child/target
 * ordering is the CPU placement map's ordering, never sorted by rank/ID. */
struct dg_layout_map {
	uint32_t                abi, version, domain_count, target_count;
	struct dg_layout_domain domains[DG_LAYOUT_DOMAINS];
	struct dg_layout_target targets[DG_LAYOUT_TARGETS];
};
#endif
