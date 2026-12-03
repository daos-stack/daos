/*
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef CRT_NATIVE_GPU_BULK_CUH
#define CRT_NATIVE_GPU_BULK_CUH
#include "codec.cuh"
#include "status.cuh"
extern "C" {
#include "../bulk.h"
}
namespace crt_gpu
{
/* All methods are serialized by the GPU connection owner. Host setup pins the
 * registrations through endpoint revocation; these leases additionally prevent
 * application payload reuse before the peer relinquishes its keys. No timeout
 * or local CQE permits releasing a published export. */
struct region {
	uint64_t address, length;
	uint32_t lkey, rkey, access;
};
struct buffer_slice {
	uint32_t region_index;
	uint64_t offset, length;
};
using bulk_descriptor = crt_native_bulk_remote;
enum class export_phase : uint32_t { free, draft, published, acknowledged };
enum class import_phase : uint32_t { free, imported, ack_pending };
struct bulk_export {
	bulk_descriptor descriptor;
	uint64_t        owner_rpc;
	uint32_t        generation;
	export_phase    phase;
};
struct bulk_import {
	bulk_descriptor descriptor;
	uint32_t        references;
	import_phase    phase;
};
struct bulk_session {
	region      *regions;
	uint32_t     region_count, capacity;
	bulk_export *exports;
	bulk_import *imports;
	bool         closing;
	uint32_t     ack_cursor = 0;
};
CRT_GPU_HD inline bool
bulk_valid(const bulk_descriptor &d)
{
	if (!d.lease_id || !d.count || d.count > CRT_NATIVE_BULK_MAX_SEGMENTS || !d.access ||
	    (d.access & ~3u))
		return false;
	uint64_t total = 0;
	for (uint32_t i = 0; i < d.count; i++) {
		const auto &m = d.segments[i];
		if (!m.length || m.length > UINT64_MAX - m.address || m.length > UINT64_MAX - total)
			return false;
		total += m.length;
	}
	return total == d.length;
}
CRT_GPU_HD inline bool
bulk_same(const bulk_descriptor &a, const bulk_descriptor &b)
{
	if (a.lease_id != b.lease_id || a.count != b.count || a.access != b.access ||
	    a.length != b.length)
		return false;
	for (uint32_t i = 0; i < a.count; i++)
		if (a.segments[i].address != b.segments[i].address ||
		    a.segments[i].length != b.segments[i].length ||
		    a.segments[i].key != b.segments[i].key)
			return false;
	return true;
}
/* The u32 length prefix is the existing crt_native_proc_bulk field; CRTK is
 * the existing descriptor, not a GPU-specific protocol. NULL uses size zero. */
CRT_GPU_HD inline error
bulk_encode(codec &c, const bulk_descriptor *d)
{
	if (c.decode || (d && !bulk_valid(*d))) {
		c.failed = true;
		return error::invalid;
	}
	uint32_t bytes = d ? CRT_NATIVE_BULK_HEADER + d->count * CRT_NATIVE_BULK_SEGMENT : 0;
	c.integer(bytes, 4);
	if (!d)
		return c.failed ? error::invalid : error::ok;
	c.integer(0x4352544b, 4); /* CRTK */
	c.integer(1, 1);
	c.integer(d->access, 1);
	c.integer(d->count, 2);
	c.integer(d->lease_id, 8);
	for (uint32_t i = 0; i < d->count; i++) {
		c.integer(d->segments[i].address, 8);
		c.integer(d->segments[i].length, 8);
		c.integer(d->segments[i].key, 4);
		c.integer(0, 4);
	}
	return c.failed ? error::invalid : error::ok;
}
CRT_GPU_HD inline error
bulk_decode(codec &c, bulk_descriptor &out)
{
	if (!c.decode) {
		c.failed = true;
		return error::invalid;
	}
	uint32_t n = static_cast<uint32_t>(c.integer(0, 4));
	if (c.failed)
		return error::protocol;
	if (!n) {
		out = bulk_descriptor{};
		return error::ok;
	}
	auto *p = c.span(n);
	if (!p || n < CRT_NATIVE_BULK_HEADER ||
	    n > CRT_NATIVE_BULK_HEADER + CRT_NATIVE_BULK_MAX_SEGMENTS * CRT_NATIVE_BULK_SEGMENT) {
		c.failed = true;
		return error::protocol;
	}
	codec           fields(p, n, true);
	bulk_descriptor d{};
	if (fields.integer(0, 4) != 0x4352544b || fields.integer(0, 1) != 1) {
		c.failed = true;
		return error::protocol;
	}
	d.access   = static_cast<unsigned>(fields.integer(0, 1));
	d.count    = static_cast<unsigned>(fields.integer(0, 2));
	d.lease_id = fields.integer(0, 8);
	if (!d.count || d.count > CRT_NATIVE_BULK_MAX_SEGMENTS ||
	    n != CRT_NATIVE_BULK_HEADER + d.count * CRT_NATIVE_BULK_SEGMENT) {
		c.failed = true;
		return error::protocol;
	}
	for (uint32_t i = 0; i < d.count; i++) {
		auto &m   = d.segments[i];
		m.address = fields.integer(0, 8);
		m.length  = fields.integer(0, 8);
		m.key     = static_cast<uint32_t>(fields.integer(0, 4));
		if (fields.integer(0, 4) || m.length > UINT64_MAX - d.length)
			fields.failed = true;
		d.length += m.length;
	}
	if (!fields.finish() || !bulk_valid(d)) {
		c.failed = true;
		return error::protocol;
	}
	out = d;
	return error::ok;
}
CRT_GPU_HD inline bool
bulk_configuration(const bulk_session &s)
{
	return s.capacity && s.capacity <= 32768 && s.exports && s.imports &&
	       (!s.region_count || s.regions);
}
CRT_GPU_HD inline error
bulk_slot(const bulk_session &s, uint64_t id, uint32_t &index)
{
	uint32_t low = static_cast<uint32_t>(id);
	if (!bulk_configuration(s) || !(id >> 32) || !low || low > s.capacity)
		return error::protocol;
	index = low - 1;
	return error::ok;
}
CRT_GPU_HD inline error
export_begin(bulk_session &s, const buffer_slice *slices, uint32_t count, uint32_t access,
	     uint64_t &id)
{
	if (!bulk_configuration(s) || !slices || !count || count > CRT_NATIVE_BULK_MAX_SEGMENTS ||
	    !access || (access & ~3u))
		return error::invalid;
	if (s.closing)
		return error::recovery;
	bulk_descriptor d{};
	d.access = access;
	d.count  = count;
	for (uint32_t i = 0; i < count; i++) {
		const auto &v = slices[i];
		if (v.region_index >= s.region_count)
			return error::invalid;
		const auto &m = s.regions[v.region_index];
		if (!v.length || !m.rkey || (access & m.access) != access || v.offset > m.length ||
		    v.length > m.length - v.offset || v.offset > UINT64_MAX - m.address ||
		    v.length > UINT64_MAX - (m.address + v.offset) ||
		    v.length > UINT64_MAX - d.length)
			return error::invalid;
		d.segments[i] = {m.address + v.offset, v.length, m.rkey};
		d.length += v.length;
	}
	for (uint32_t i = 0; i < s.capacity; i++) {
		auto &e = s.exports[i];
		if (e.phase != export_phase::free)
			continue;
		if (e.generation == UINT32_MAX)
			return error::recovery;
		d.lease_id   = (uint64_t(++e.generation) << 32) | (uint64_t(i) + 1);
		e.descriptor = d;
		e.owner_rpc  = 0;
		e.phase      = export_phase::draft;
		id           = d.lease_id;
		return error::ok;
	}
	return error::again;
}
CRT_GPU_HD inline bulk_export *
find_export(bulk_session &s, uint64_t id)
{
	uint32_t i;
	if (bulk_slot(s, id, i) != error::ok)
		return nullptr;
	auto &e = s.exports[i];
	return e.phase != export_phase::free && e.descriptor.lease_id == id ? &e : nullptr;
}
CRT_GPU_HD inline error
export_abort(bulk_session &s, uint64_t id, uint64_t owner = 0)
{
	auto *e = find_export(s, id);
	if (!e)
		return error::stale;
	if (e->phase != export_phase::draft || e->owner_rpc != owner)
		return error::busy;
	e->phase     = export_phase::free;
	e->owner_rpc = 0;
	return error::ok;
}
CRT_GPU_HD inline error
export_ack(bulk_session &s, uint64_t id)
{
	uint32_t i;
	if (bulk_slot(s, id, i) != error::ok)
		return error::protocol;
	auto    &e   = s.exports[i];
	uint32_t gen = static_cast<uint32_t>(id >> 32);
	if (gen > e.generation)
		return error::protocol;
	if (gen < e.generation || e.phase == export_phase::free ||
	    e.phase == export_phase::acknowledged)
		return error::ok;
	if (e.phase != export_phase::published)
		return error::protocol;
	e.phase = export_phase::acknowledged;
	return error::ok;
}
CRT_GPU_HD inline error
export_retire(bulk_session &s, uint64_t id, uint64_t owner = 0)
{
	auto *e = find_export(s, id);
	if (!e)
		return error::stale;
	if (e->phase != export_phase::acknowledged || e->owner_rpc != owner)
		return error::busy;
	e->phase     = export_phase::free;
	e->owner_rpc = 0;
	return error::ok;
}
CRT_GPU_HD inline error
import_descriptor(bulk_session &s, const bulk_descriptor &d)
{
	uint32_t i;
	if (!bulk_valid(d) || bulk_slot(s, d.lease_id, i) != error::ok)
		return error::protocol;
	if (s.closing)
		return error::recovery;
	auto &m = s.imports[i];
	if (m.phase != import_phase::free) {
		if (m.phase != import_phase::imported || !bulk_same(m.descriptor, d))
			return error::protocol;
		if (m.references == UINT32_MAX)
			return error::recovery;
		m.references++;
		return error::ok;
	}
	if (d.lease_id <= m.descriptor.lease_id)
		return error::protocol;
	m.descriptor = d;
	m.references = 1;
	m.phase      = import_phase::imported;
	return error::ok;
}
CRT_GPU_HD inline error
import_get(bulk_session &s, uint64_t id, const bulk_descriptor *&out)
{
	out = nullptr;
	uint32_t i;
	if (bulk_slot(s, id, i) != error::ok)
		return error::invalid;
	if (s.closing)
		return error::recovery;
	auto &m = s.imports[i];
	if (m.phase != import_phase::imported || m.descriptor.lease_id != id)
		return error::stale;
	if (m.references == UINT32_MAX)
		return error::recovery;
	m.references++;
	out = &m.descriptor;
	return error::ok;
}
CRT_GPU_HD inline error
import_put(bulk_session &s, uint64_t id)
{
	uint32_t i;
	if (bulk_slot(s, id, i) != error::ok)
		return error::invalid;
	auto &m = s.imports[i];
	if (m.phase != import_phase::imported || m.descriptor.lease_id != id || !m.references)
		return error::stale;
	if (!--m.references)
		m.phase = import_phase::ack_pending;
	return error::ok;
}
/* Snapshot an ACK carrier into its own registered slab. No import slot is
 * consumed until the transport accepts SEND. That slab remains pinned through
 * its CQE, independently of import slots being reused by early peer traffic. */
CRT_GPU_HD inline error
prepare_acks(bulk_session &s, void *frame, uint32_t capacity, uint64_t ids[32], uint32_t &count,
	     uint32_t &bytes)
{
	count = bytes = 0;
	if (!bulk_configuration(s) || !frame || capacity < CRT_NATIVE_HEADER_SIZE)
		return error::invalid;
	if (s.closing)
		return error::recovery;
	uint32_t max_ids = 1 + (capacity - CRT_NATIVE_HEADER_SIZE) / 8;
	if (max_ids > 32)
		max_ids = 32;
	for (uint32_t visited = 0; visited < s.capacity && count < max_ids; visited++) {
		uint32_t i = (s.ack_cursor + visited) % s.capacity;
		if (s.imports[i].phase == import_phase::ack_pending)
			ids[count++] = s.imports[i].descriptor.lease_id;
	}
	if (!count)
		return error::again;
	crt_native_header h{};
	h.type          = CRT_NATIVE_RELEASE;
	h.request_id    = ids[0];
	h.release_count = count - 1;
	bytes           = CRT_NATIVE_HEADER_SIZE + (count - 1) * 8;
	if (!envelope(frame, capacity, h, false))
		return error::invalid;
	codec footer(static_cast<uint8_t *>(frame) + CRT_NATIVE_HEADER_SIZE,
		     bytes - CRT_NATIVE_HEADER_SIZE, false);
	for (uint32_t i = 1; i < count; i++)
		footer.integer(ids[i], 8);
	return footer.failed ? error::invalid : error::ok;
}
CRT_GPU_HD inline error
commit_acks(bulk_session &s, const uint64_t *ids, uint32_t count)
{
	if (!ids || !count || count > 32)
		return error::invalid;
	for (uint32_t j = 0; j < count; j++) {
		uint32_t i;
		if (bulk_slot(s, ids[j], i) != error::ok ||
		    s.imports[i].phase != import_phase::ack_pending ||
		    s.imports[i].descriptor.lease_id != ids[j])
			return error::protocol;
		for (uint32_t k = 0; k < j; k++)
			if (ids[j] == ids[k])
				return error::protocol;
	}
	for (uint32_t j = 0; j < count; j++)
		s.imports[static_cast<uint32_t>(ids[j]) - 1].phase = import_phase::free;
	s.ack_cursor = static_cast<uint32_t>(ids[count - 1]) % s.capacity;
	return error::ok;
}
/* Logical ownership only, never proof that remote DMA is impossible. */
CRT_GPU_HD inline bool
bulk_idle(const bulk_session &s)
{
	if (!bulk_configuration(s) || s.closing)
		return false;
	for (uint32_t i = 0; i < s.capacity; i++)
		if (s.exports[i].phase != export_phase::free ||
		    s.imports[i].phase != import_phase::free)
			return false;
	return true;
}
} // namespace crt_gpu
#endif
