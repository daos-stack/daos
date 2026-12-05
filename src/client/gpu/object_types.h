/*
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef DAOS_GPU_OBJECT_TYPES_H
#define DAOS_GPU_OBJECT_TYPES_H
#include <stddef.h>
#include <stdint.h>
/* Private, versioned host/device setup ABI. Templates come from the real
 * DAOS object serializer; they are control messages, never payload storage.
 * A binding supports fixed key lengths and one SINGLE IOD, or a byte ARRAY
 * extent, one contiguous registered buffer, v10 and exactly one shard.
 */
/* Room for an inline akey-enum capacity plus a 255-byte source component. */
#define DG_OBJECT_ABI           10u
#define DG_OBJECT_TEMPLATE_SIZE 1280u
#define DG_OBJECT_PATCHES       14u
#define DG_MAX_SHARDS           128u
#define DG_OBJECT_MAX_VALUE     (1ULL << 30)
enum dg_object_mode { DG_FETCH = 1, DG_UPDATE = 2, DG_PUNCH = 3 };
enum dg_patch_kind {
	DG_EPOCH = 1,
	DG_EPOCH_FIRST,
	DG_DKEY_HASH,
	DG_VALUE_SIZE,
	DG_DKEY,
	DG_AKEY,
	DG_DTI_UUID,
	DG_DTI_HLC,
	DG_BULK,
	DG_RECX_OFFSET,
	DG_RECX_LENGTH
};
struct dg_patch {
	uint32_t kind, offset, width;
};
struct dg_object_plan {
	uint32_t        abi, protocol, mode, opcode, map_version, rank, tag;
	uint32_t        dkey_length, akey_length, size, patch_count, array, control;
	struct dg_patch patches[DG_OBJECT_PATCHES];
	uint8_t         bytes[DG_OBJECT_TEMPLATE_SIZE]; /* CRTP prefix + generated body */
};
struct dg_object_binding {
	uint32_t              writable;
	struct dg_object_plan fetch, update, punch;
	char                  uri[256];
};
struct dg_query_plan {
	uint32_t abi, opcode, map_version, rank, tag, size, epoch_offset, oid_offset;
	uint8_t  bytes[DG_OBJECT_TEMPLATE_SIZE];
};
struct dg_clock {
	uint64_t timer_ns, hlc, last, max_age_ns, max_skew_hlc;
	uint8_t  uuid[16];
};
/* Differential relocation builder. The encoder must not retain output or
 * mutate the source. It is called synchronously during host setup only.
 */
typedef int (*dg_object_encoder)(void *, void *, size_t, size_t *);
#ifdef __cplusplus
extern "C" {
#endif
int
dg_plan_init(struct dg_object_plan *, dg_object_encoder, void *);
int
dg_plan_record(struct dg_object_plan *, dg_object_encoder, void *, void *field, uint32_t width,
	       uint32_t kind);
int
dg_plan_locate(const struct dg_object_plan *, dg_object_encoder, void *, void *field,
	       uint32_t width, uint32_t *offset);
int
dg_plan_bulk(struct dg_object_plan *, uint32_t offset);
#ifdef __cplusplus
}
#endif
#endif
