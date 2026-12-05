/*
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef DAOS_GPU_XATTR_TYPES_H
#define DAOS_GPU_XATTR_TYPES_H
#include <stdint.h>
#define DG_XATTR_COUNT          8u
#define DG_XATTR_KEY            257u
#define DG_XATTR_VALUE          65536u
#define DG_XATTR_DEFAULT_BUDGET 16384u
#define DG_XATTR_BUFFER_OFFSET  128u
#define DG_XATTR_BUFFER_SIZE    (DG_XATTR_BUFFER_OFFSET + DG_XATTR_COUNT * DG_XATTR_VALUE)
struct dg_xattr {
	uint32_t key_length, value_length;
	uint8_t  key[DG_XATTR_KEY];
};
struct dg_xattrs {
	uint32_t        count, bytes;
	struct dg_xattr entries[DG_XATTR_COUNT];
};
#endif
