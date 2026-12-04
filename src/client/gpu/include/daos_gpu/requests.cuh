/*
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef DAOS_GPU_REQUESTS_CUH
#define DAOS_GPU_REQUESTS_CUH
#include "queue.cuh"
namespace daos_gpu
{
/* Descriptor construction. client.cuh dispatches supported single-value object
 * operations on the GPU. DFS clients dispatch positional byte-array I/O via
 * dfs.cuh. No CPU service is provided or selected as an implicit fallback.
 */
/* Copy keys into the request, never copy payload bytes. Buffer and handle IDs
 * are published by host setup; their lifetime extends through queue drain.
 */
DG_HD inline status
object_io(context &c, uint32_t lane_id, opcode op, uint32_t object, const void *dkey, uint32_t dlen,
	  const void *akey, uint32_t alen, uint32_t buffer, uint64_t offset, uint64_t length,
	  ticket &t)
{
	if ((op != opcode::fetch && op != opcode::update) || !dkey || !akey || !dlen || !alen ||
	    dlen > 64 || alen > 64)
		return status::invalid;
	request r{};
	r.operation     = op;
	r.handle        = object;
	r.buffer        = buffer;
	r.buffer_offset = offset;
	r.length        = length;
	r.dkey_length   = dlen;
	r.akey_length   = alen;
	for (uint32_t i = 0; i < dlen; i++)
		r.dkey[i] = static_cast<const uint8_t *>(dkey)[i];
	for (uint32_t i = 0; i < alen; i++)
		r.akey[i] = static_cast<const uint8_t *>(akey)[i];
	return submit(c, lane_id, r, t);
}
/* Positional DFS I/O. A pre-opened DFS client uses handle zero; a namespace
 * client uses the generation-tagged handle returned by GPU lookup/create.
 * Buffer IDs come from host registration. No CPU request service is used.
 */
DG_HD inline status
file_io(context &c, uint32_t lane_id, opcode op, uint32_t file, uint64_t file_offset,
	uint32_t buffer, uint64_t buffer_offset, uint64_t length, ticket &t)
{
	if (op != opcode::read && op != opcode::write)
		return status::invalid;
	request r{};
	r.operation     = op;
	r.handle        = file;
	r.buffer        = buffer;
	r.buffer_offset = buffer_offset;
	r.length        = length;
	r.file_offset   = file_offset;
	return submit(c, lane_id, r, t);
}
/* File stat returns size/max modification epoch in result.value/result.epoch.
 * Sync is the libdfs-compatible completion barrier for this client: preceding
 * independent updates already requested synchronous DTX commit. */
DG_HD inline status
file_control(context &c, uint32_t lane_id, opcode op, uint32_t file, ticket &t)
{
	if (op != opcode::stat && op != opcode::sync)
		return status::invalid;
	request r{};
	r.operation = op;
	r.handle    = file;
	return submit(c, lane_id, r, t);
}
/* CPU dfs_punch semantics: a range reaching EOF truncates to its start.
 * UINT64_MAX length is the explicit truncate form. */
DG_HD inline status
file_resize(context &c, uint32_t lane_id, uint32_t file, uint64_t size, ticket &t)
{
	request r{};
	r.operation   = opcode::truncate;
	r.handle      = file;
	r.file_offset = size;
	return submit(c, lane_id, r, t);
}
DG_HD inline status
file_punch(context &c, uint32_t lane_id, uint32_t file, uint64_t offset, uint64_t length, ticket &t)
{
	if (length == UINT64_MAX)
		return file_resize(c, lane_id, file, offset, t);
	request r{};
	r.operation   = opcode::punch;
	r.handle      = file;
	r.file_offset = offset;
	r.length      = length > UINT64_MAX - offset ? UINT64_MAX - offset : length;
	return submit(c, lane_id, r, t);
}
} // namespace daos_gpu
#endif
