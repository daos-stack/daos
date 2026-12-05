/*
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef DAOS_GPU_TRANSACTION_TYPES_H
#define DAOS_GPU_TRANSACTION_TYPES_H
#include "oid_types.h"
#include "xattr_types.h"
/* Private subset of object CPD: healthy, non-replicated objects, no checksums,
 * inline DFS inode/xattr updates. Read validation must precede mutation in ops[].
 * The owning device state allocates this workspace, never a kernel stack.
 */
#define DG_TRANSACTION_ABI     3u
#define DG_TRANSACTION_OPS     272u
#define DG_TRANSACTION_TARGETS 128u
#define DG_TRANSACTION_FRAME   131072u
enum dg_transaction_kind {
	DG_TX_INODE_UPDATE = 0,
	DG_TX_READ         = 1,
	DG_TX_PUNCH_OBJECT = 2,
	DG_TX_PUNCH_DKEY   = 3,
	DG_TX_READ_DKEY    = 4, /* Internal opcode; wire DCSO_READ with zero IODs. */
	DG_TX_XATTR_UPDATE = 5  /* Wire DCSO_UPDATE with one inline SINGLE IOD. */
};
struct dg_transaction_plan {
	uint32_t abi, version, opcode;
	uint8_t  pool[16], coh[16], container[16];
};
struct dg_transaction_target {
	uint32_t id, rank, tag;
};
struct dg_transaction_op {
	struct dg_oid oid;
	uint32_t      kind, target, shard, name_length;
	uint8_t       name[255], inode[88];
	uint32_t      akey_length, value_length;
	uint64_t      value_offset;
	uint8_t       akey[DG_XATTR_KEY];
};
struct dg_transaction {
	const uint8_t *values; /* Private device arena, never serialized as a pointer. */
	uint64_t       value_capacity;
	uint8_t        uuid[16];
	uint64_t       stamp, epoch;
	uint32_t       target_count, op_count;
	/* Target zero owns the first mutation and is the transaction leader.
	 * IDs are global pool component IDs, never indices into a placement map.
	 */
	struct dg_transaction_target targets[DG_TRANSACTION_TARGETS];
	struct dg_transaction_op     ops[DG_TRANSACTION_OPS];
};
#endif
