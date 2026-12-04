/*
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef DAOS_GPU_REMOVE_TYPES_CUH
#define DAOS_GPU_REMOVE_TYPES_CUH
#include "transaction.cuh"
#include "directory.cuh"
namespace daos_gpu
{
/* Worst-case remove body: two shard records/dispatch indices plus target
 * recovery metadata per target, and two parent records with a 255-byte name.
 * Serializer parity tests keep the conservative bound above actual wire size.
 */
DG_HD inline uint32_t
remove_frame_bound(uint32_t targets)
{
	return 2048 + 192 * targets;
}
enum class remove_phase : uint32_t { idle, fetch, enumerate, assemble, commit, wait };
/* Preallocated owner workspace; never put the transaction on a kernel stack.
 * Internal enum output is inline control data and needs no bulk registration.
 */
struct namespace_removal {
	remove_phase       phase = remove_phase::idle;
	ticket             child{};
	dg_oid             parent{}, victim{};
	uint32_t           parent_shard = 0, parent_target = 0, shards = 0;
	uint32_t           layout[DG_LAYOUT_TARGETS]{};
	uint32_t           endpoints[DG_TRANSACTION_TARGETS]{};
	bool               directory = false;
	dg_transaction     transaction;
	transaction_state  commit{};
	directory_state    enumeration{};
	dg_directory_entry entry{};
};
} // namespace daos_gpu
#endif
