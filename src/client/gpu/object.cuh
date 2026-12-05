/*
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef DAOS_GPU_OBJECT_CUH
#define DAOS_GPU_OBJECT_CUH
#include "object_types.h"
#include "include/daos_gpu/requests.cuh"
#include "../../cart/native/gpu/rpc.cuh"
namespace daos_gpu
{
/* Host/device code uses no object ABI offsets: each small control template is
 * generated and differentially relocated by DAOS's own CPU serializers. Bulk
 * data stays in registered GPU allocations. All engine methods have one owner.
 */
DG_HD inline uint64_t
object_hash(const uint8_t *key, uint32_t length)
{
	const uint64_t prime = 0xc6a4a7935bd1e995ULL;
	uint64_t       h     = 5731 ^ (uint64_t(length) * prime);
	uint32_t       i     = 0;
	for (; i + 8 <= length; i += 8) {
		uint64_t v = 0;
		for (uint32_t b = 0; b < 8; b++)
			v |= uint64_t(key[i + b]) << (8 * b);
		v *= prime;
		v ^= v >> 47;
		v *= prime;
		h ^= v;
		h *= prime;
	}
	if (i < length) {
		for (uint32_t b = 0; i + b < length; b++)
			h ^= uint64_t(key[i + b]) << (8 * b);
		h *= prime;
	}
	h ^= h >> 47;
	h *= prime;
	h ^= h >> 47;
	return h;
}
DG_HD inline bool
plan_valid(const dg_object_plan &p)
{
	if (p.abi != DG_OBJECT_ABI || p.protocol != 10 ||
	    (p.mode != DG_FETCH && p.mode != DG_UPDATE) ||
	    p.opcode != ((4u << 24) | (10u << 16) | (p.mode == DG_FETCH ? 1u : 0u)) ||
	    !p.map_version || p.rank > 0xffffff || p.tag > 255 || !p.dkey_length ||
	    p.dkey_length > 255 || !p.akey_length || p.akey_length > 257 || p.size < 8 ||
	    p.size > DG_OBJECT_TEMPLATE_SIZE || p.array > 2 || p.control > 1 ||
	    (p.control && (!p.array || p.mode != DG_UPDATE)) ||
	    (p.array == 1 && (p.dkey_length != 8 || p.akey_length != 1)) ||
	    p.patch_count !=
		(p.mode == DG_UPDATE ? (p.array ? 10u - p.control : 9u) : (p.array ? 8u : 6u)))
		return false;
	const uint8_t prefix[8] = {'C', 'R', 'T', 'P', 1, 0, 0, 0};
	for (unsigned i = 0; i < 8; i++)
		if (p.bytes[i] != prefix[i])
			return false;
	uint32_t mask = 0;
	for (uint32_t i = 0; i < p.patch_count; i++) {
		const auto &v = p.patches[i];
		if (!v.kind || v.kind > DG_RECX_LENGTH || (mask & (1u << v.kind)))
			return false;
		uint32_t expected = v.kind == DG_DKEY       ? p.dkey_length
				    : v.kind == DG_AKEY     ? p.akey_length
				    : v.kind == DG_DTI_UUID ? 16
				    : v.kind == DG_BULK     ? 44
							    : 8;
		if (v.width != expected || v.offset < 8 || v.offset > p.size ||
		    v.width > p.size - v.offset)
			return false;
		for (uint32_t j = 0; j < i; j++)
			if (v.offset < p.patches[j].offset + p.patches[j].width &&
			    p.patches[j].offset < v.offset + v.width)
				return false;
		mask |= 1u << v.kind;
	}
	uint32_t required = (1u << DG_EPOCH) | (1u << DG_EPOCH_FIRST) | (1u << DG_DKEY_HASH) |
			    (1u << DG_DKEY) | (1u << DG_AKEY) | (p.control ? 0u : (1u << DG_BULK));
	if (p.mode == DG_UPDATE)
		required |= (p.array ? 0u : (1u << DG_VALUE_SIZE)) | (1u << DG_DTI_UUID) |
			    (1u << DG_DTI_HLC);
	if (p.array)
		required |= (1u << DG_RECX_OFFSET) | (1u << DG_RECX_LENGTH);
	return mask == required;
}
DG_HD inline bool
binding_valid(const dg_object_binding &b)
{
	if (b.punch.abi && (!plan_valid(b.punch) || !b.punch.control ||
			    b.punch.map_version != b.fetch.map_version ||
			    b.punch.rank != b.fetch.rank || b.punch.tag != b.fetch.tag))
		return false;
	return b.writable <= 1 && plan_valid(b.fetch) && plan_valid(b.update) &&
	       b.fetch.mode == DG_FETCH && b.update.mode == DG_UPDATE &&
	       b.fetch.array == b.update.array && b.fetch.rank == b.update.rank &&
	       b.fetch.tag == b.update.tag && b.fetch.map_version == b.update.map_version &&
	       b.fetch.dkey_length == b.update.dkey_length &&
	       b.fetch.akey_length == b.update.akey_length;
}
DG_HD inline bool
clock_physical(const dg_clock &c, uint64_t timer, uint64_t &physical)
{
	if (!c.hlc || !c.max_age_ns || !c.max_skew_hlc || timer < c.timer_ns ||
	    timer - c.timer_ns > c.max_age_ns)
		return false;
	uint64_t elapsed = timer - c.timer_ns;
	if (elapsed > (UINT64_MAX - c.hlc) / 16)
		return false;
	physical = (c.hlc + elapsed * 16) & ~uint64_t(0x3ffff);
	return true;
}
DG_HD inline bool
clock_stamp(dg_clock &c, uint64_t timer, uint64_t &value)
{
	uint64_t physical;
	if (!clock_physical(c, timer, physical) || c.last == UINT64_MAX)
		return false;
	value = physical > c.last ? physical : c.last + 1;
	if (value > physical && value - physical > c.max_skew_hlc)
		return false;
	c.last = value;
	return true;
}
DG_HD inline bool
clock_observe(dg_clock &c, uint64_t timer, uint64_t remote)
{
	uint64_t physical;
	if (!remote || !clock_physical(c, timer, physical) || remote == UINT64_MAX ||
	    (remote > physical && remote - physical > c.max_skew_hlc))
		return false;
	if (remote > c.last)
		c.last = remote;
	return true;
}
/* Encode the complete CRTP/CaRT payload (the outer CRTN envelope is handled by
 * the native RPC engine). Key lengths are fixed by setup; key bytes are dynamic.
 */
DG_HD inline bool
object_encode_impl(const dg_object_plan &p, const request &q, uint64_t stamp,
		   const uint8_t uuid[16], uint64_t rpc_id, uint32_t deadline,
		   const crt_gpu::bulk_descriptor *descriptor, void *output, uint32_t capacity,
		   uint32_t &used)
{
	if (!plan_valid(p) || !output || !uuid || !stamp || !rpc_id || !deadline ||
	    capacity < p.size + 40 || q.dkey_length != p.dkey_length ||
	    q.akey_length != p.akey_length || !q.length || q.length > DG_OBJECT_MAX_VALUE ||
	    (!p.control && (!descriptor || descriptor->count != 1 ||
			    descriptor->length != q.length || !crt_gpu::bulk_valid(*descriptor) ||
			    descriptor->access != (p.mode == DG_UPDATE ? CRT_NATIVE_REMOTE_READ
								       : CRT_NATIVE_REMOTE_WRITE))))
		return false;
	auto *out = static_cast<uint8_t *>(output);
	for (uint32_t i = 0; i < 8; i++)
		out[i] = p.bytes[i];
	crt_gpu::codec header(out + 8, 40, false);
	header.integer(1, 1);
	header.integer(0, 1);
	header.integer(40, 2);
	header.integer(stamp, 8);
	header.integer(rpc_id, 8);
	header.integer(p.opcode, 4);
	header.integer(0, 4);
	header.integer(UINT32_MAX, 4);
	header.integer((p.rank << 8) | p.tag, 4);
	header.integer(deadline, 4);
	for (uint32_t i = 8; i < p.size; i++)
		out[i + 40] = p.bytes[i];
	uint64_t hash = object_hash(q.dkey, q.dkey_length);
	if (p.array == 1) {
		hash = 0;
		for (unsigned i = 0; i < 8; i++)
			hash |= uint64_t(q.dkey[i]) << (8 * i);
	}
	for (uint32_t i = 0; i < p.patch_count; i++) {
		const auto &v    = p.patches[i];
		uint8_t    *dest = out + v.offset + 40;
		if (v.kind == DG_DKEY || v.kind == DG_AKEY || v.kind == DG_DTI_UUID) {
			const uint8_t *source = v.kind == DG_DKEY   ? q.dkey
						: v.kind == DG_AKEY ? q.akey
								    : uuid;
			for (uint32_t b = 0; b < v.width; b++)
				dest[b] = source[b];
		} else if (v.kind == DG_BULK) {
			crt_gpu::codec field(dest, v.width, false);
			if (crt_gpu::bulk_encode(field, descriptor) != crt_gpu::error::ok ||
			    field.position != v.width)
				return false;
		} else {
			uint64_t value = v.kind == DG_DKEY_HASH    ? hash
					 : v.kind == DG_VALUE_SIZE ? q.length
								   : stamp;
			if (v.kind == DG_RECX_OFFSET)
				value = q.record_offset;
			if (v.kind == DG_RECX_LENGTH)
				value = q.length;
			// An independent fetch lets the server choose its latest epoch;
			// a client-local timestamp could miss another client's future HLC.
			if (p.mode == DG_FETCH && v.kind == DG_EPOCH)
				value = q.epoch ? q.epoch : UINT64_MAX;
			if (p.mode == DG_FETCH && v.kind == DG_EPOCH_FIRST)
				value = 0;
			if (v.kind == DG_DTI_HLC || v.kind == DG_RECX_OFFSET ||
			    v.kind == DG_RECX_LENGTH)
				for (uint32_t b = 0; b < 8; b++)
					dest[b] = uint8_t(value >>
							  (b * 8)); // CRT_RAW, little endian only
			else {
				crt_gpu::codec field(dest, v.width, false);
				field.integer(value, 8);
				if (field.failed)
					return false;
			}
		}
	}
	used = p.size + 40;
	return header.finish();
}
DG_HD inline bool
object_encode(const dg_object_plan &p, const request &q, uint64_t stamp, const uint8_t uuid[16],
	      uint64_t id, uint32_t deadline, const crt_gpu::bulk_descriptor &d, void *out,
	      uint32_t capacity, uint32_t &used)
{
	return object_encode_impl(p, q, stamp, uuid, id, deadline, &d, out, capacity, used);
}
struct object_reply {
	int32_t  backend_rc;
	uint32_t map_version, flags;
	uint64_t hlc, epoch, record_size, bytes;
};
DG_HD inline bool
scalar_array(crt_gpu::codec &c, unsigned width, uint64_t &value, uint64_t &count)
{
	count = c.integer(0, 8);
	if (c.failed || count > 1)
		return false;
	value = count ? c.integer(0, width) : 0;
	return !c.failed;
}
DG_HD inline bool
object_decode(void *payload, uint32_t size, uint64_t rpc_id, uint32_t mode, uint64_t capacity,
	      object_reply &out, bool array = false)
{
	crt_gpu::codec c(payload, size, true);
	if (!c.prefix() || c.integer(0, 1) != 1 || c.integer(0, 1) != 0 || c.integer(0, 2) != 24)
		return false;
	object_reply r{};
	r.hlc = c.integer(0, 8);
	if (c.integer(0, 8) != rpc_id)
		return false;
	r.backend_rc = static_cast<int32_t>(c.integer(0, 4));
	if (r.backend_rc) {
		if (r.backend_rc > 0 || !c.finish())
			return false;
		out = r;
		return true;
	}
	r.backend_rc   = static_cast<int32_t>(c.integer(0, 4));
	r.map_version  = static_cast<uint32_t>(c.integer(0, 4));
	r.epoch        = c.integer(0, 8);
	uint64_t sizes = 0, data = 0, nrs = 0, nr = 0;
	if (!scalar_array(c, 8, r.record_size, sizes) || !scalar_array(c, 8, r.bytes, data) ||
	    c.integer(0, 8) != 0 || !scalar_array(c, 4, nr, nrs))
		return false; // no inline SGLs
	// No checksums, EC recx/epoch lists, or requested I/O maps in this subset.
	for (unsigned i = 0; i < 3; i++)
		if (c.integer(0, 8))
			return false;
	(void)c.integer(0, 8); // enqueue id
	(void)c.integer(0, 4); // server software version, not protocol version
	if (c.integer(0, 4))
		return false; // reserved
	r.flags = static_cast<uint32_t>(c.integer(0, 4));
	(void)c.integer(0, 4); // optional DTX leader hint
	if (r.flags & ~1u)
		return false;
	if (c.integer(0, 8) || c.integer(0, 8) || !c.finish() || r.backend_rc > 0)
		return false;
	if (!r.backend_rc && mode == DG_FETCH) {
		if (sizes != 1 || data != 1 || nrs != 1 || r.bytes > capacity)
			return false;
		if (array) {
			if (r.record_size > 1)
				return false;
			r.bytes = capacity; // caller pre-zeroes holes, server skips NULL IOVs
		} else if (r.bytes != r.record_size || (r.bytes && !nr))
			return false;
	}
	if (!r.backend_rc && mode == DG_UPDATE)
		r.bytes = capacity;
	out = r;
	return true;
}
struct object_call {
	slot                 *request_slot;
	const dg_object_plan *plan;
	uint64_t              rpc_id, deadline_ns;
};
struct object_engine {
	context                 *queue;
	const dg_object_binding *bindings;
	uint32_t                 binding_count, lane_cursor, timeout_seconds;
	crt_gpu::rpc            *rpc;
	dg_clock                *clock;
	object_call             *calls; // rpc->depth preallocated entries
	slot                    *pending;
	status                   fault;
};
DG_HD inline status
object_fail(object_engine &e, status reason)
{
	e.fault = reason;
	store(e.queue->accepting, 0);
	crt_gpu::fail(*e.rpc, crt_gpu::error::recovery);
	if (e.rpc->bulk)
		e.rpc->bulk->closing = true;
	return status::recovery;
}
DG_HD inline bool
object_engine_valid(const object_engine &e)
{
	if (!e.queue || !valid(*e.queue, 0) || !e.bindings || !e.binding_count ||
	    e.binding_count > 1024 || !e.calls || !e.clock || !e.rpc ||
	    !crt_gpu::configuration(*e.rpc) || !e.rpc->bulk || !e.timeout_seconds ||
	    e.timeout_seconds > 3600)
		return false;
	bool uuid_present = false;
	for (unsigned i = 0; i < 16; i++)
		uuid_present = uuid_present || e.clock->uuid[i];
	if (!uuid_present || !e.clock->hlc || !e.clock->max_age_ns || !e.clock->max_skew_hlc)
		return false;
	for (uint32_t i = 0; i < e.binding_count; i++) {
		const auto &b = e.bindings[i];
		if (!binding_valid(b) || b.fetch.size + 40 > e.rpc->frame_size - 32 ||
		    b.update.size + 40 > e.rpc->frame_size - 32 ||
		    b.fetch.rank != e.bindings[0].fetch.rank ||
		    b.fetch.tag != e.bindings[0].fetch.tag)
			return false;
	}
	return true;
}
/* Call only on a validated engine. CPU setup checks configuration once. */
DG_HD inline status
object_drive(object_engine &e, uint64_t timer, uint32_t budget = 32)
{
	if (!budget)
		return status::invalid;
	if (e.fault != status::ok || e.rpc->fault != crt_gpu::error::ok)
		return object_fail(e, status::recovery);
	uint64_t physical;
	if (!clock_physical(*e.clock, timer, physical))
		return object_fail(e, status::recovery);
	for (uint32_t i = 0; i < e.rpc->depth; i++) {
		auto &task = e.calls[i];
		if (!task.request_slot)
			continue;
		auto &native = e.rpc->calls[i];
		if (load(task.request_slot->cancel) &&
		    native.state == crt_gpu::call_state::queued) {
			if (crt_gpu::abandon(*e.rpc, i) != crt_gpu::error::ok)
				return object_fail(e, status::protocol);
			(void)complete(*task.request_slot, {status::canceled, 0, 0});
			task = object_call{};
			continue;
		}
		const uint8_t *payload = nullptr;
		uint32_t       bytes = 0, remote = 0;
		auto           rc = crt_gpu::result(*e.rpc, i, task.rpc_id, payload, bytes, remote);
		if (rc == crt_gpu::error::again) {
			if (timer >= task.deadline_ns)
				return object_fail(e, status::recovery);
			continue;
		}
		if (rc != crt_gpu::error::ok)
			return object_fail(e, status::protocol);
		object_reply reply{};
		result       done{status::ok, 0, 0};
		bool         parsed =
		    !remote && object_decode(const_cast<uint8_t *>(payload), bytes, task.rpc_id,
					     task.plan->mode, task.request_slot->req.length, reply,
					     task.plan->array);
		bool expected = task.plan->array == 2 &&
				(reply.backend_rc == -1001 || reply.backend_rc == -1004 ||
				 reply.backend_rc == -1005);
		bool recover = !parsed || !clock_observe(*e.clock, timer, reply.hlc) ||
			       (reply.backend_rc && !expected) ||
			       reply.map_version != task.plan->map_version;
		if (!parsed)
			done.code = status::protocol;
		else if (reply.backend_rc) {
			done.code       = status::backend;
			done.backend_rc = reply.backend_rc;
		} else
			done.bytes = reply.bytes;
		done.epoch = parsed ? reply.epoch : 0;
		if (recover) {
			done.flags |= needs_recovery;
			if (task.plan->mode == DG_UPDATE && (!parsed || reply.backend_rc))
				done.flags |= may_have_committed;
		}
		if (crt_gpu::release(*e.rpc, i, task.rpc_id) != crt_gpu::error::ok)
			return object_fail(e, status::protocol);
		slot *owner = task.request_slot;
		task        = object_call{};
		if (complete(*owner, done) != status::ok)
			return object_fail(e, status::protocol);
		if (recover)
			return object_fail(e, status::recovery);
	}
	for (uint32_t n = 0; n < budget; n++) {
		if (!e.pending) {
			for (uint32_t visited = 0; visited < e.queue->lane_count && !e.pending;
			     visited++) {
				uint32_t lane = e.lane_cursor;
				e.lane_cursor = (lane + 1) % e.queue->lane_count;
				e.pending     = claim(*e.queue, lane);
			}
			if (!e.pending)
				break;
		}
		slot       &owner    = *e.pending;
		const auto &q        = owner.req;
		status      rejected = status::ok;
		if (load(owner.cancel))
			rejected = status::canceled;
		else if (q.handle >= e.binding_count ||
			 (q.operation != opcode::fetch && q.operation != opcode::update &&
			  q.operation != opcode::punch))
			rejected = status::unsupported;
		else {
			const auto &b = e.bindings[q.handle];
			if ((q.operation != opcode::fetch && !b.writable) ||
			    q.length > DG_OBJECT_MAX_VALUE ||
			    (q.operation == opcode::punch && !plan_valid(b.punch)) ||
			    q.dkey_length != b.fetch.dkey_length ||
			    q.akey_length != b.fetch.akey_length)
				rejected = status::unsupported;
		}
		if (rejected != status::ok) {
			(void)complete(owner, {rejected, 0, 0});
			e.pending = nullptr;
			continue;
		}
		const auto &b     = e.bindings[q.handle];
		const auto &plan  = q.operation == opcode::punch    ? b.punch
				    : q.operation == opcode::update ? b.update
								    : b.fetch;
		uint32_t    index = 0, capacity = 0;
		uint8_t    *payload = nullptr;
		auto        rc = crt_gpu::reserve(*e.rpc, plan.opcode, index, payload, capacity);
		if (rc == crt_gpu::error::again)
			return status::again;
		if (rc != crt_gpu::error::ok)
			return object_fail(e, status::recovery);
		uint64_t stamp = 0;
		if (!clock_stamp(*e.clock, timer, stamp) ||
		    timer > UINT64_MAX - uint64_t(e.timeout_seconds) * 1000000000ULL) {
			(void)crt_gpu::abandon(*e.rpc, index);
			return object_fail(e, status::recovery);
		}
		uint64_t                        lease      = 0;
		const crt_gpu::bulk_descriptor *descriptor = nullptr;
		if (!plan.control) {
			crt_gpu::buffer_slice slice{q.buffer, q.buffer_offset, q.length};
			rc = crt_gpu::export_begin(*e.rpc->bulk, &slice, 1,
						   q.operation == opcode::update
						       ? CRT_NATIVE_REMOTE_READ
						       : CRT_NATIVE_REMOTE_WRITE,
						   lease);
			if (rc != crt_gpu::error::ok) {
				(void)crt_gpu::abandon(*e.rpc, index);
				if (rc == crt_gpu::error::again)
					return status::again;
				if (rc == crt_gpu::error::recovery)
					return object_fail(e, status::recovery);
				(void)complete(owner, {status::invalid, 0, 0});
				e.pending = nullptr;
				continue;
			}
			if (crt_gpu::attach_export(*e.rpc, index, lease) != crt_gpu::error::ok) {
				(void)crt_gpu::export_abort(*e.rpc->bulk, lease);
				(void)crt_gpu::abandon(*e.rpc, index);
				return object_fail(e, status::protocol);
			}
			descriptor = &crt_gpu::find_export(*e.rpc->bulk, lease)->descriptor;
		}
		uint64_t unix_seconds = stamp / 16 / 1000000000ULL + 1609459200ULL;
		uint32_t used         = 0;
		if (unix_seconds > UINT32_MAX - e.timeout_seconds ||
		    !object_encode_impl(plan, q, stamp, e.clock->uuid, e.rpc->calls[index].id,
					uint32_t(unix_seconds + e.timeout_seconds), descriptor,
					payload, capacity, used) ||
		    crt_gpu::commit(*e.rpc, index, used) != crt_gpu::error::ok) {
			(void)crt_gpu::abandon(*e.rpc, index);
			return object_fail(e, status::protocol);
		}
		e.calls[index] = {&owner, &plan, e.rpc->calls[index].id,
				  timer + uint64_t(e.timeout_seconds) * 1000000000ULL};
		e.pending      = nullptr;
	}
	return status::ok;
}
} // namespace daos_gpu
#endif
