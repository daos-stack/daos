/*
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "../../../cart/native/gpu/bulk.cuh"
#include "../../../cart/native/gpu/transfer.cuh"
extern "C" {
#include "../../../cart/native/proc.h"
}
#include <cassert>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <deque>
#include <vector>
using namespace crt_gpu;
struct crt_native_ep {
};
struct crt_native_mr {
};
static int
reg(crt_native_ep *, void *p, size_t n, unsigned, crt_native_mr **out, crt_native_remote_memory *r)
{
	*out = new crt_native_mr;
	*r   = {reinterpret_cast<uintptr_t>(p), n, 987};
	return 0;
}
static int
dereg(crt_native_mr *m)
{
	delete m;
	return 0;
}
static void
wire_parity()
{
	uint8_t        a[12]{}, b[20]{};
	crt_native_ep  ep;
	crt_native_iov iovs[]{{a, sizeof(a)}, {b, sizeof(b)}};
	crt_native_ops ops{};
	ops.register_memory   = reg;
	ops.deregister_memory = dereg;
	crt_native_bulk *cpu  = nullptr;
	assert(!crt_native_bulk_create(&ops, &ep, iovs, 2, 3, &cpu));
	region       regions[]{{reinterpret_cast<uintptr_t>(a), sizeof(a), 10, 987, 3},
			       {reinterpret_cast<uintptr_t>(b), sizeof(b), 11, 987, 3}};
	bulk_export  exports[2]{};
	bulk_import  imports[2]{};
	bulk_session s{regions, 2, 2, exports, imports, false};
	buffer_slice slices[]{{0, 0, sizeof(a)}, {1, 0, sizeof(b)}};
	uint64_t     id;
	assert(export_begin(s, slices, 2, 3, id) == error::ok);
	crt_native_bulk_lease lease{};
	assert(!crt_native_bulk_acquire(cpu, id, &lease));
	uint8_t         host[2048]{}, device[2048]{};
	crt_native_proc p{};
	size_t          used = 0;
	assert(!crt_native_proc_init(&p, CRT_NATIVE_ENCODE, host, sizeof(host)));
	assert(!crt_native_proc_bulk(&p, &lease, nullptr));
	assert(!crt_native_proc_finish(&p, &used));
	codec encoded(device, sizeof(device), false);
	assert(encoded.prefix());
	assert(bulk_encode(encoded, &exports[0].descriptor) == error::ok);
	assert(encoded.finish() && encoded.position == used && !memcmp(host, device, used));
	bulk_descriptor d{};
	codec           decoded(host, used, true);
	assert(decoded.prefix() && bulk_decode(decoded, d) == error::ok && decoded.finish());
	assert(bulk_same(d, exports[0].descriptor));
	for (size_t byte = 0; byte < used; byte++) {
		host[byte] ^= 0x80;
		bulk_descriptor cpu_out{}, gpu_out{};
		bool            cpu_ok = !crt_native_proc_init(&p, CRT_NATIVE_DECODE, host, used) &&
			      !crt_native_proc_bulk(&p, nullptr, &cpu_out) &&
			      !crt_native_proc_finish(&p, &used);
		codec gpu(host, used, true);
		bool  gpu_ok =
		    gpu.prefix() && bulk_decode(gpu, gpu_out) == error::ok && gpu.finish();
		assert(cpu_ok == gpu_ok);
		if (cpu_ok)
			assert(bulk_same(cpu_out, gpu_out));
		host[byte] ^= 0x80;
	}
	assert(!crt_native_bulk_release(&lease));
	assert(!crt_native_bulk_destroy(cpu));
	assert(export_abort(s, id) == error::ok);
}
struct storage {
	uint8_t      memory[64]{};
	region       regions[1]{{reinterpret_cast<uintptr_t>(memory), sizeof(memory), 1, 2, 3}};
	bulk_export  exports[4]{};
	bulk_import  imports[4]{};
	bulk_session s{regions, 1, 4, exports, imports, false};
};
static void
lifecycle()
{
	storage      f;
	buffer_slice v{0, 0, 16};
	uint64_t     id = 0;
	assert(export_begin(f.s, &v, 1, 3, id) == error::ok);
	assert(export_ack(f.s, id) == error::protocol); // unpublished key
	f.exports[0].phase = export_phase::published;
	assert(export_abort(f.s, id) == error::busy);
	assert(export_retire(f.s, id) == error::busy); // timeout is not quiescence
	assert(export_ack(f.s, id) == error::ok);
	assert(export_ack(f.s, id) == error::ok);
	assert(export_retire(f.s, id) == error::ok);
	uint64_t next = 0;
	assert(export_begin(f.s, &v, 1, 3, next) == error::ok && next > id);
	assert(export_ack(f.s, id) == error::ok); // stale ACK cannot release new draft
	assert(f.exports[0].phase == export_phase::draft);
	assert(export_ack(f.s, next + (1ULL << 32)) == error::protocol);
	assert(export_abort(f.s, next) == error::ok);
	v.offset = 63;
	v.length = 2;
	assert(export_begin(f.s, &v, 1, 3, next) == error::invalid);
	v.offset = 0;
	v.length = 16;
	bulk_descriptor d{};
	d.lease_id    = (1ULL << 32) | 1;
	d.access      = 3;
	d.count       = 1;
	d.length      = 16;
	d.segments[0] = {123, 16, 5};
	assert(import_descriptor(f.s, d) == error::ok);
	const bulk_descriptor *held = nullptr;
	assert(import_get(f.s, d.lease_id, held) == error::ok);
	assert(import_put(f.s, d.lease_id) == error::ok);
	assert(f.imports[0].phase == import_phase::imported); // transfer still owns ref
	uint8_t  frame[280]{};
	uint64_t ids[32]{};
	uint32_t count = 0, bytes = 0;
	assert(prepare_acks(f.s, frame, sizeof(frame), ids, count, bytes) == error::again);
	assert(import_put(f.s, d.lease_id) == error::ok);
	assert(prepare_acks(f.s, frame, sizeof(frame), ids, count, bytes) == error::ok &&
	       count == 1);
	crt_native_header h{};
	assert(!crt_native_decode(frame, bytes, &h) && h.type == CRT_NATIVE_RELEASE &&
	       h.request_id == d.lease_id);
	assert(f.imports[0].phase == import_phase::ack_pending); // rejected SEND retains ACK
	assert(commit_acks(f.s, ids, count) == error::ok);
	assert(import_descriptor(f.s, d) == error::protocol); // no replay after ACK
	d.lease_id += 1ULL << 32;
	assert(import_descriptor(f.s, d) == error::ok); // early new generation, old ACK CQE pending
	assert(import_put(f.s, d.lease_id) == error::ok);
	assert(commit_acks(f.s, ids, count) ==
	       error::protocol); // old carrier cannot free new import
}
static void
ack_batches()
{
	std::vector<bulk_export> exports(40);
	std::vector<bulk_import> imports(40);
	bulk_session             s{nullptr, 0, 40, exports.data(), imports.data(), false};
	for (uint32_t i = 0; i < 40; i++) {
		bulk_descriptor d{};
		d.lease_id    = (1ULL << 32) | (i + 1);
		d.access      = 3;
		d.count       = 1;
		d.length      = 8;
		d.segments[0] = {128, 8, 1};
		assert(import_descriptor(s, d) == error::ok);
		assert(import_put(s, d.lease_id) == error::ok);
	}
	uint8_t  frame[280]{};
	uint64_t ids[32]{};
	uint32_t count = 0, bytes = 0;
	assert(prepare_acks(s, frame, 64, ids, count, bytes) == error::ok);
	assert(count == 5 && bytes == 64 && uint32_t(ids[0]) == 1);
	crt_native_header h{};
	assert(!crt_native_decode(frame, bytes, &h) && h.release_count == 4);
	assert(commit_acks(s, ids, count) == error::ok);
	for (uint32_t i = 0; i < 5; i++) {
		auto d = imports[i].descriptor;
		d.lease_id += 1ULL << 32;
		assert(import_descriptor(s, d) == error::ok);
		assert(import_put(s, d.lease_id) == error::ok);
	}
	assert(prepare_acks(s, frame, sizeof(frame), ids, count, bytes) == error::ok);
	assert(count == 32 && bytes == sizeof(frame) && uint32_t(ids[0]) == 6);
	assert(!crt_native_decode(frame, bytes, &h) && h.release_count == 31);
	assert(commit_acks(s, ids, count) == error::ok);
}
struct memory_transport {
	std::deque<completion> cq;
	unsigned               accepted = 0, limit = UINT32_MAX;
	unsigned               reject_at = UINT32_MAX;
	bool                   fail_poll = false;
	error
	post_rdma(uint32_t tag, void *local, uint32_t bytes, uint64_t remote, uint32_t key,
		  bool read)
	{
		assert(key);
		if (accepted == reject_at)
			return error::invalid;
		if (accepted >= limit)
			return error::again;
		if (read)
			memcpy(local, reinterpret_cast<void *>(remote), bytes);
		else
			memcpy(reinterpret_cast<void *>(remote), local, bytes);
		cq.push_back({false, tag, bytes, error::ok});
		accepted++;
		return error::ok;
	}
	error
	poll(completion &out)
	{
		if (fail_poll)
			return error::recovery;
		if (cq.empty())
			return error::again;
		out = cq.back();
		cq.pop_back(); // out-of-order CQ delivery across QPs/chunks
		return error::ok;
	}
};
static void
transfers()
{
	storage f;
	uint8_t remote[64];
	for (unsigned i = 0; i < sizeof(remote); i++)
		remote[i] = uint8_t(i + 1);
	bulk_descriptor d{};
	d.lease_id    = (1ULL << 32) | 1;
	d.access      = 3;
	d.count       = 2;
	d.length      = 64;
	d.segments[0] = {reinterpret_cast<uintptr_t>(remote), 13, 123};
	d.segments[1] = {reinterpret_cast<uintptr_t>(remote + 13), 51, 124};
	assert(import_descriptor(f.s, d) == error::ok);
	bulk_transfer entries[2]{};
	transfer_pool pool{&f.s, entries, 2, 7, 0, error::ok};
	buffer_slice  local[]{{0, 0, 10}, {0, 10, 54}};
	uint64_t      id = 0, bytes = 0;
	error         result = error::again;
	assert(transfer_begin(pool, d.lease_id, local, 2, 3, 5, 50, true, id) == error::ok);
	assert(import_put(f.s, d.lease_id) == error::ok);
	memory_transport t;
	t.limit = 2;
	assert(transfer_progress(pool, t) == error::ok);
	assert(transfer_fini(pool, id) == error::busy);
	assert(f.imports[0].phase == import_phase::imported);
	t.limit = UINT32_MAX;
	for (unsigned i = 0; i < 32 && transfer_status(pool, id, bytes, result) == error::again;
	     i++)
		assert(transfer_progress(pool, t) == error::ok);
	assert(transfer_status(pool, id, bytes, result) == error::ok && result == error::ok &&
	       bytes == 50);
	assert(!memcmp(f.memory + 3, remote + 5, 50));
	assert(transfer_fini(pool, id) == error::ok);
	assert(f.imports[0].phase == import_phase::ack_pending);
	uint64_t ids[]{d.lease_id};
	assert(commit_acks(f.s, ids, 1) == error::ok);
	d.lease_id += 1ULL << 32;
	assert(import_descriptor(f.s, d) == error::ok);
	assert(transfer_begin(pool, d.lease_id, local, 2, 0, 0, 64, false, id) == error::ok);
	assert(import_put(f.s, d.lease_id) == error::ok);
	memory_transport canceled;
	canceled.limit = 1;
	assert(transfer_progress(pool, canceled) == error::ok);
	assert(transfer_cancel(pool, id) == error::ok);
	assert(transfer_fini(pool, id) == error::busy);
	assert(transfer_progress(pool, canceled) == error::ok);
	assert(transfer_status(pool, id, bytes, result) == error::ok && result == error::canceled &&
	       bytes == 7);
	assert(transfer_fini(pool, id) == error::ok);
	ids[0] = d.lease_id;
	assert(commit_acks(f.s, ids, 1) == error::ok);
	d.lease_id += 1ULL << 32;
	assert(import_descriptor(f.s, d) == error::ok);
	assert(transfer_begin(pool, d.lease_id, local, 2, 0, 0, 64, false, id) == error::ok);
	assert(import_put(f.s, d.lease_id) == error::ok);
	memory_transport failed;
	failed.reject_at = 1;
	assert(transfer_progress(pool, failed) == error::ok);
	assert(transfer_fini(pool, id) == error::busy);
	assert(transfer_progress(pool, failed) == error::ok);
	assert(transfer_status(pool, id, bytes, result) == error::ok && result == error::invalid &&
	       bytes == 7);
	assert(transfer_fini(pool, id) == error::ok);
	ids[0] = d.lease_id;
	assert(commit_acks(f.s, ids, 1) == error::ok);
	d.lease_id += 1ULL << 32;
	assert(import_descriptor(f.s, d) == error::ok);
	assert(transfer_begin(pool, d.lease_id, local, 2, 0, 0, 64, true, id) == error::ok);
	assert(import_put(f.s, d.lease_id) == error::ok);
	memory_transport fatal;
	fatal.limit = 1;
	assert(transfer_progress(pool, fatal) == error::ok);
	fatal.fail_poll = true;
	assert(transfer_progress(pool, fatal) == error::recovery);
	assert(transfer_fini(pool, id) == error::busy);
	assert(f.imports[0].phase == import_phase::imported && entries[0].pending == 1);
}
int
main()
{
	wire_parity();
	lifecycle();
	ack_batches();
	transfers();
	puts("GPU bulk: CPU wire parity, generations, ACK ownership, SGL transfers, partial "
	     "failure and cancellation passed");
}
