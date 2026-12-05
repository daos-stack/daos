/*
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef DAOS_GPU_OBJECT_SCHEMA_H
#define DAOS_GPU_OBJECT_SCHEMA_H
#include <daos/object.h>
#include "../../client/gpu/object_types.h"
#include "../../client/gpu/namespace_types.h"
#include "../../client/gpu/directory_types.h"
#include "../../client/gpu/transaction_types.h"
/* CPU-only snapshot. No live object or container pointers enter device data. */
struct dg_object_snapshot {
	daos_unit_oid_t oid;
	uuid_t          pool, coh, container;
	uint64_t        api_flags;
	uint32_t        version, rank, tag, dlen, alen, array, control;
};
int
dg_transaction_build(const struct dg_object_snapshot *, struct dg_transaction_plan *);
int
dg_namespace_reference(const struct dg_object_snapshot *, uint32_t, struct dg_oid, uint32_t,
		       const void *, uint64_t, const uint8_t[16], const void *, void *, size_t,
		       size_t *);
int
dg_xattr_build(const struct dg_object_snapshot *, struct dg_namespace_plan *);
int
dg_xattr_reference(const struct dg_object_snapshot *, struct dg_oid, uint32_t, const uint8_t *,
		   uint32_t, const uint8_t *, uint32_t, uint64_t, const void *, void *, size_t,
		   size_t *);
int
dg_akey_build(const struct dg_object_snapshot *, struct dg_akey_plan *);
int
dg_akey_reference(const struct dg_object_snapshot *, struct dg_oid, uint32_t, const uint8_t *,
		  const uint8_t *, uint64_t, void *, size_t, size_t *);
int
dg_directory_build(const struct dg_object_snapshot *, struct dg_directory_plan *);
int
dg_directory_reference(const struct dg_object_snapshot *, struct dg_oid, uint32_t,
		       const uint8_t[DG_DIRECTORY_ANCHOR_SIZE], uint64_t, void *, size_t, size_t *);
int
dg_file_build(const struct dg_object_snapshot *, struct dg_file_plan *);
int
dg_namespace_build(const struct dg_object_snapshot *, struct dg_namespace_plan *);
int
dg_object_build(const struct dg_object_snapshot *, uint32_t, struct dg_object_plan *);
int
dg_object_reference(const struct dg_object_snapshot *, uint32_t mode, const void *dkey,
		    const void *akey, uint64_t bytes, uint64_t hlc, const uint8_t uuid[16],
		    const void *bulk_field, uint32_t field_size, void *output, size_t capacity,
		    size_t *used);
int
dg_query_build(const struct dg_object_snapshot *, struct dg_query_plan *);
int
dg_array_reference(const struct dg_object_snapshot *, uint32_t, uint64_t dkey, uint64_t offset,
		   uint64_t length, uint64_t epoch, uint64_t stamp, const uint8_t uuid[16],
		   const void *bulk, void *, size_t, size_t *);
#endif
