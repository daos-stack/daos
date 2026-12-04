/*
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef DAOS_GPU_RENAME_TYPES_CUH
#define DAOS_GPU_RENAME_TYPES_CUH
#include "akey.cuh"
namespace daos_gpu
{
DG_HD inline uint32_t
rename_frame_bound(uint32_t targets)
{
	return 4096 + 192 * targets;
}
enum class rename_phase : uint32_t {
	idle,
	source,
	destination,
	attributes,
	empty,
	assemble,
	commit,
	wait
};
struct namespace_renaming {
	rename_phase phase = rename_phase::idle;
	ticket       child{};
	dg_oid       source_parent{}, destination_parent{}, source_oid{}, destination_oid{};
	uint32_t source_shard = 0, source_target = 0, destination_shard = 0, destination_target = 0;
	uint8_t  source_inode[88]{};
	bool source_directory = false, destination_exists = false, destination_directory = false;
	akey_guard attributes{};
};
} // namespace daos_gpu
#endif
