/*
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef DAOS_GPU_OBJECT_SCHEMA_H
#define DAOS_GPU_OBJECT_SCHEMA_H
#include <daos/object.h>
#include "../../client/gpu/object_types.h"
/* CPU-only snapshot. No live object or container pointers enter device data. */
struct dg_object_snapshot {
	daos_unit_oid_t oid;
	uuid_t          pool, coh, container;
	uint32_t        version, rank, tag, dlen, alen;
};
int
dg_object_build(const struct dg_object_snapshot *, uint32_t, struct dg_object_plan *);
int
dg_object_reference(const struct dg_object_snapshot *, uint32_t mode, const void *dkey,
		    const void *akey, uint64_t bytes, uint64_t hlc, const uint8_t uuid[16],
		    const void *bulk_field, uint32_t field_size, void *output, size_t capacity,
		    size_t *used);
#endif
