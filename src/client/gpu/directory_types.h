/*
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef DAOS_GPU_DIRECTORY_TYPES_H
#define DAOS_GPU_DIRECTORY_TYPES_H
#include "object_types.h"
#define DG_DIRECTORY_ANCHOR_SIZE 120u
struct dg_directory_entry {
	uint32_t length;
	char     name[258];
};
/* Private bounded one-name native enum request. Offsets come from the actual
 * CPU serializer. No raw application pointer or bulk handle is on the wire. */
struct dg_directory_plan {
	uint32_t abi, version, opcode, size, oid_offset, epoch_offset, anchor_offset;
	uint8_t  bytes[DG_OBJECT_TEMPLATE_SIZE];
};
/* Akey enumeration is confined to one named parent dkey/shard. */
struct dg_akey_plan {
	struct dg_directory_plan request;
	uint32_t                 key_offset, key_length;
};
#endif
