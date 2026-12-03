/*
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef DAOS_GPU_REQUESTS_CUH
#define DAOS_GPU_REQUESTS_CUH
#include "queue.cuh"
namespace daos_gpu
{
/* Request construction only. These helpers do not implement object or DFS
 * dispatch. The device DAOS wire-schema/placement/transaction engine must be
 * implemented before these descriptors can be consumed as storage operations.
 * No CPU service thread is provided or selected as an implicit fallback.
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
/* Positional DFS I/O. Open/lookup/create and file-handle ownership are host
 * setup operations. No synthetic GPU chunk layout is substituted for DFS.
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
} // namespace daos_gpu
#endif
