/*
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef DAOS_GPU_PLACEMENT_CUH
#define DAOS_GPU_PLACEMENT_CUH
#include "object.cuh"
namespace daos_gpu
{
/* Match obj_pl_grp_idx()/d_hash_jump with binary64 division and truncation.
 * Do not enable fast-math approximations for placement code. */
DG_HD inline uint32_t
placement_group(uint64_t hash, uint32_t count)
{
	if (!count)
		return UINT32_MAX;
	int64_t previous = -1, next = 0;
	while (next < count) {
		previous     = next;
		hash         = hash * 2862933555777941757ULL + 1;
		double ratio = double(1ULL << 31) / double((hash >> 33) + 1);
		next         = int64_t(double(previous + 1) * ratio);
	}
	return uint32_t(previous);
}
struct object_router {
	context        *queue;
	object_engine **shards;
	uint32_t        count, cursor;
	slot           *active;
	ticket          child;
	uint32_t        selected;
};
DG_HD inline status
route_drive(object_router &e, uint64_t timer, uint32_t budget = 32)
{
	if (e.active) {
		auto  &base = *e.shards[e.selected];
		result r{};
		if (load(e.active->cancel))
			(void)cancel(*base.queue, e.child);
		auto rc = poll(*base.queue, e.child, r);
		if (rc == status::ok) {
			(void)release(*base.queue, e.child);
			(void)complete(*e.active, r);
			e.active = nullptr;
			if (base.fault != status::ok) {
				store(e.queue->accepting, 0);
				return status::recovery;
			}
		} else if (rc != status::again)
			return status::recovery;
		if (e.active) {
			rc = object_drive(base, timer, budget);
			if (rc != status::ok && rc != status::again) {
				if (poll(*base.queue, e.child, r) == status::ok) {
					(void)release(*base.queue, e.child);
					(void)complete(*e.active, r);
					e.active = nullptr;
				}
				store(e.queue->accepting, 0);
			}
			return rc;
		}
	}
	for (uint32_t n = 0; n < e.queue->lane_count && !e.active; n++) {
		uint32_t lane = e.cursor;
		e.cursor      = (lane + 1) % e.queue->lane_count;
		e.active      = claim(*e.queue, lane);
	}
	if (!e.active)
		return status::ok;
	const auto &q = e.active->req;
	if (q.handle || (q.operation != opcode::fetch && q.operation != opcode::update)) {
		(void)complete(*e.active, {status::unsupported, 0, 0});
		e.active = nullptr;
		return status::ok;
	}
	if (load(e.active->cancel)) {
		(void)complete(*e.active, {status::canceled, 0, 0});
		e.active = nullptr;
		return status::ok;
	}
	e.selected = placement_group(object_hash(q.dkey, q.dkey_length), e.count);
	auto &base = *e.shards[e.selected];
	auto  rc   = submit(*base.queue, 0, q, e.child);
	if (rc != status::ok) {
		store(e.queue->accepting, 0);
		return object_fail(base, status::protocol);
	}
	return object_drive(base, timer, budget);
}
} // namespace daos_gpu
#endif
