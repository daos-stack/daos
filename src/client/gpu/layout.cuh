/*
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef DAOS_GPU_LAYOUT_CUH
#define DAOS_GPU_LAYOUT_CUH
#include "layout_types.h"
#include "placement.cuh"
namespace daos_gpu
{
/* jm_crc: ISA-L reflected ECMA CRC64, seed 0xbabecafe, three LE words.
 * Portable bitwise form; placement is handle-open work, not per-I/O work. */
DG_HD inline uint64_t
layout_crc(uint64_t a, uint64_t b, uint64_t c)
{
	uint64_t crc = ~uint64_t(0xbabecafe), words[3] = {a, b, c};
	for (auto word : words)
		for (unsigned byte = 0; byte < 8; byte++) {
			crc ^= uint8_t(word >> (byte * 8));
			for (unsigned bit = 0; bit < 8; bit++)
				crc = (crc >> 1) ^ ((0 - (crc & 1)) & 0xc96c5795d7870f42ULL);
		}
	return ~crc;
}
DG_HD inline bool
layout_valid(const dg_layout_map &m)
{
	if (m.abi != DG_LAYOUT_ABI || !m.version || !m.domain_count ||
	    m.domain_count > DG_LAYOUT_DOMAINS || !m.target_count ||
	    m.target_count > DG_LAYOUT_TARGETS)
		return false;
	uint8_t parents[DG_LAYOUT_DOMAINS]{}, owners[DG_LAYOUT_TARGETS]{};
	for (uint32_t i = 0; i < m.domain_count; i++) {
		const auto &d = m.domains[i];
		if (!d.target_count || d.targets >= m.target_count ||
		    d.target_count > m.target_count - d.targets)
			return false;
		if (d.child_count) {
			if (d.children <= i || d.children >= m.domain_count ||
			    d.child_count > m.domain_count - d.children)
				return false;
			uint32_t next = d.targets;
			for (uint32_t j = d.children; j < d.children + d.child_count; j++) {
				const auto &child = m.domains[j];
				if (++parents[j] != 1 || child.targets != next)
					return false;
				next += child.target_count;
			}
			if (next != d.targets + d.target_count)
				return false;
		} else
			for (uint32_t j = d.targets; j < d.targets + d.target_count; j++)
				if (++owners[j] != 1)
					return false;
	}
	if (m.domains[0].targets || m.domains[0].target_count != m.target_count)
		return false;
	for (uint32_t i = 1; i < m.domain_count; i++)
		if (parents[i] != 1)
			return false;
	for (uint32_t i = 0; i < m.target_count; i++)
		if (owners[i] != 1 || m.targets[i].rank > 0xffffff || m.targets[i].tag > 255)
			return false;
	return true;
}
/* Healthy, non-replicated subset of __get_target_v2. Layout is generated for
 * newly encountered OIDs on the GPU, not looked up in a pre-opened OID list.
 * The result contains endpoint indices, in logical shard order. One owner
 * supplies the output array; the immutable map may be shared by all owners.
 */
DG_HD inline status
layout_place(const dg_layout_map &m, dg_oid oid, uint32_t version, uint32_t *output,
	     uint32_t capacity, uint32_t &count)
{
	count = 0;
	if (!output || !layout_valid(m))
		return status::invalid;
	if (version != m.version)
		return status::recovery;
	uint32_t type = uint32_t(oid.hi >> 56), redundancy = uint32_t(oid.hi >> 48) & 255;
	if ((type != 0 && type != 13) || redundancy != 1)
		return status::unsupported;
	uint32_t groups = uint32_t(oid.hi >> 32) & 65535;
	if (groups == 65535)
		groups = m.target_count;
	if (!groups || groups > m.target_count || groups > capacity)
		return status::invalid;
	uint8_t used[DG_LAYOUT_DOMAINS]{}, full[DG_LAYOUT_DOMAINS]{};
	uint8_t targets[DG_LAYOUT_TARGETS]{};
	for (uint32_t shard = 0; shard < groups; shard++) {
		uint8_t  current[DG_LAYOUT_DOMAINS]{};
		uint32_t stack[8]{}, depth = 0, node = 0;
		uint64_t key   = layout_crc(oid.hi, oid.lo, 0xbabeface);
		bool     found = false;
		for (uint32_t steps = 0; steps < 65536 && !found; steps++) {
			const auto &d        = m.domains[node];
			bool        all_full = true;
			for (uint32_t t = d.targets; t < d.targets + d.target_count; t++)
				if (!targets[t])
					all_full = false;
			if (all_full) {
				full[node] = current[node] = 1;
				if (!depth)
					return status::protocol;
				node = stack[--depth];
				continue;
			}
			if (!d.child_count) {
				uint32_t t =
				    placement_group(layout_crc(key, shard, 0), d.target_count);
				while (targets[d.targets + t])
					t = (t + 1) % d.target_count;
				output[shard]          = d.targets + t;
				targets[d.targets + t] = 1;
				/* CPU get_target marks all ancestors which became full. */
				for (;;) {
					const auto &a    = m.domains[node];
					bool        done = true;
					for (uint32_t j = a.targets; j < a.targets + a.target_count;
					     j++)
						if (!targets[j])
							done = false;
					if (done)
						full[node] = 1;
					if (!depth)
						break;
					node = stack[--depth];
				}
				found = true;
				continue;
			}
			bool blocked = true, occupied = true;
			for (uint32_t j = d.children; j < d.children + d.child_count; j++) {
				if (!full[j] && !current[j])
					blocked = false;
				if (!used[j] && !current[j])
					occupied = false;
			}
			if (blocked) {
				if (!depth) {
					// get_target_new resets attempted group paths, keeping
					// targets occupied, then retries from the original key.
					for (uint32_t j = 0; j < m.domain_count; j++) {
						if (m.domains[j].child_count)
							current[j] = full[j] = 0;
						else if (!full[j])
							current[j] = 0;
					}
					key = layout_crc(oid.hi, oid.lo, 0xbabeface);
					continue;
				}
				current[node] = 1;
				node          = stack[--depth];
				continue;
			}
			if (occupied) {
				for (uint32_t j = d.children; j < d.children + d.child_count; j++)
					if (!full[j])
						used[j] = 0;
				if (depth)
					node = stack[--depth];
				continue;
			}
			uint32_t selected = 0, attempt = 0;
			do {
				if (attempt == 65536)
					return status::protocol;
				selected =
				    d.children + placement_group(layout_crc(key, shard, attempt++),
								 d.child_count);
			} while (used[selected] || current[selected]);
			if (full[selected] || depth == 8)
				return status::protocol;
			used[selected] = current[selected] = 1;
			stack[depth++]                     = node;
			node                               = selected;
			key = layout_crc(key, m.domains[node].id, 0xbabecafe);
		}
		if (!found)
			return status::protocol;
	}
	count = groups;
	return status::ok;
}
} // namespace daos_gpu
#endif
