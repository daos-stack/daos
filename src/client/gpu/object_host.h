/*
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef DAOS_GPU_OBJECT_HOST_H
#define DAOS_GPU_OBJECT_HOST_H
#include "object_types.h"
#include "layout_types.h"
#include "namespace_types.h"
#include "directory_types.h"
#include "transaction_types.h"
#include <daos_types.h>
struct dg_object_export;
#ifdef __cplusplus
extern "C" {
#endif
/* Host setup only; returns negative DER. Performs one metadata-only CPU fetch
 * to resolve the target URI. Keeps the object referenced until release. Keep
 * pool/container handles open and stop all GPU work/revoke the session before
 * releasing this export. The returned binding is copied to device memory;
 * neither it nor its template may be changed while device work is running.
 */
int
daos_gpu_object_prepare(daos_handle_t, uint32_t dkey_length, uint32_t akey_length,
			struct dg_object_export **, struct dg_object_binding *);
int
daos_gpu_array_prepare(daos_handle_t, struct dg_object_export **, struct dg_object_binding *,
		       struct dg_query_plan *);
int
daos_gpu_layout_count(daos_handle_t, uint32_t array, uint32_t *count);
int
daos_gpu_route_prepare(daos_handle_t, uint32_t, uint32_t, uint32_t array, uint32_t index,
		       uint32_t count, struct dg_object_export **, struct dg_object_binding *,
		       struct dg_query_plan *);
/* Setup-only immutable topology and endpoint discovery for dynamic GPU layout. */
/* Detached CPD identity for a future device namespace transaction. The caller
 * must supply validated placements and read epochs; this does not implement
 * DFS rename/unlink semantics or transaction replay. */
int
daos_gpu_transaction_plan(daos_handle_t, struct dg_transaction_plan *);
int
daos_gpu_xattr_plan(daos_handle_t, struct dg_namespace_plan *);
int
daos_gpu_akey_plan(daos_handle_t, uint32_t, struct dg_akey_plan *);
int
daos_gpu_directory_plan(daos_handle_t, struct dg_directory_plan *);
int
daos_gpu_file_plan(daos_handle_t, struct dg_file_plan *);
int
daos_gpu_namespace_plan(daos_handle_t, uint32_t name_length, struct dg_namespace_plan *);
int
daos_gpu_layout_export(daos_handle_t, struct dg_layout_map *);
void
daos_gpu_object_release(struct dg_object_export *);
void
daos_gpu_clock_seed(struct dg_clock *);
uint64_t
daos_gpu_clock_read(void);
/* Real-serializer reference path for schema validation on the Linux node.
 * Produces CRTP prefix + object body, without the CaRT request header.
 * Setup/tests only, never called to service a GPU request.
 */
int
daos_gpu_object_reference(struct dg_object_export *, uint32_t mode, const void *dkey,
			  const void *akey, uint64_t bytes, uint64_t hlc, const uint8_t uuid[16],
			  const void *bulk_field, uint32_t field_size, void *output,
			  size_t capacity, size_t *used);
#ifdef __cplusplus
}
#endif
#endif
