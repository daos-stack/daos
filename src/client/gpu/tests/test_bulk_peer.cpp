/*
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "../../../cart/native/gpu/rpc.cuh"
#include "../../../cart/native/gpu/transfer.cuh"
extern "C" {
#include "../../../cart/native/rpc.h"
#include "../../../cart/native/bulk_session.h"
#include "../../../cart/native/proc.h"
}
#include <cassert>
#include <cstdio>
#include <cstring>
#include <deque>
using namespace crt_gpu;
struct crt_native_ep {
	std::deque<crt_native_completion> cq;
};
struct crt_native_mr {
	uint8_t *base;
};
static int
reg(crt_native_ep *, void *p, size_t n, unsigned, crt_native_mr **out, crt_native_remote_memory *r)
{
	*out = new crt_native_mr{static_cast<uint8_t *>(p)};
	*r   = {reinterpret_cast<uintptr_t>(p), n, 987};
	return 0;
}
static int
dereg(crt_native_mr *m)
{
	delete m;
	return 0;
}
static int
stop(crt_native_ep *)
{
	return 0;
}
static int
post(crt_native_ep *ep, crt_native_opcode op, crt_native_mr *m, size_t offset, size_t n,
     const crt_native_remote_memory *r, size_t remote_offset, void *cookie)
{
	void *remote = reinterpret_cast<void *>(r->address + remote_offset);
	if (op == CRT_NATIVE_READ)
		memcpy(m->base + offset, remote, n);
	else {
		assert(op == CRT_NATIVE_WRITE);
		memcpy(remote, m->base + offset, n);
	}
	ep->cq.push_back({cookie, op, 0, n});
	return 0;
}
struct peer {
	crt_native_ep            ep;
	crt_native_ops           ops{};
	crt_native_rpc          *server  = nullptr;
	crt_native_bulk_session *session = nullptr;
	crt_native_bulk         *local   = nullptr;
	uint8_t                  a[9]{}, b[23]{};
	uint64_t                 last_export = 0;
	rpc                     &gpu;
	bool                     receives[4]{};
	std::deque<completion>   cq;
	static int
	ack(void *arg, uint64_t id)
	{
		return crt_native_rpc_queue_release(static_cast<peer *>(arg)->server, id);
	}
	static void
	request(void *arg, crt_native_rpc *r, crt_native_token token, uint32_t opcode,
		const void *payload, size_t bytes)
	{
		auto &p = *static_cast<peer *>(arg);
		assert(opcode == 125);
		crt_native_proc        decoder{};
		crt_native_bulk_remote imported{};
		size_t                 used = 0;
		assert(!crt_native_proc_init(&decoder, CRT_NATIVE_DECODE,
					     const_cast<void *>(payload), bytes));
		assert(!crt_native_proc_bulk(&decoder, nullptr, &imported));
		assert(!crt_native_proc_finish(&decoder, &used));
		assert(!crt_native_bulk_import(p.session, &imported));
		for (crt_native_opcode op : {CRT_NATIVE_READ, CRT_NATIVE_WRITE}) {
			crt_native_bulk_transfer transfer{};
			if (op == CRT_NATIVE_WRITE) {
				for (unsigned i = 0; i < sizeof(p.a); i++)
					p.a[i] = uint8_t(i + 100);
				for (unsigned i = 0; i < sizeof(p.b); i++)
					p.b[i] = uint8_t(i + 109);
			}
			assert(!crt_native_bulk_transfer_init(&transfer, &p.ops, &p.ep, p.local,
							      &imported, op, 0, 0, 16));
			assert(!crt_native_bulk_transfer_post(&transfer));
			while (!p.ep.cq.empty()) {
				auto done = p.ep.cq.front();
				p.ep.cq.pop_front();
				assert(!crt_native_bulk_transfer_complete(&transfer, &done));
			}
			assert(!crt_native_bulk_transfer_status(&transfer));
			assert(!crt_native_bulk_transfer_fini(&transfer));
			if (op == CRT_NATIVE_READ) {
				for (unsigned i = 0; i < sizeof(p.a); i++)
					assert(p.a[i] == i + 1);
				for (unsigned i = 0; i < 7; i++)
					assert(p.b[i] == i + 10);
			}
		}
		assert(!crt_native_bulk_import_put(p.session, imported.lease_id));
		assert(!crt_native_bulk_session_progress(p.session));
		assert(!crt_native_bulk_export_begin(p.session, p.local, nullptr, &p.last_export));
		uint8_t descriptor[160];
		size_t  packed = 0;
		assert(!crt_native_bulk_export_pack(p.session, p.last_export, descriptor,
						    sizeof(descriptor), &packed));
		uint8_t         reply[256];
		crt_native_proc encoded{};
		assert(!crt_native_proc_init(&encoded, CRT_NATIVE_ENCODE, reply, sizeof(reply)));
		uint32_t n = uint32_t(packed);
		assert(!crt_native_proc_u32(&encoded, &n));
		assert(!crt_native_proc_raw(&encoded, descriptor, packed));
		assert(!crt_native_proc_finish(&encoded, &used));
		assert(!crt_native_bulk_export_publish(p.session, p.last_export));
		assert(!crt_native_rpc_reply(r, token, 0, reply, used));
	}
	explicit peer(rpc &r) : gpu(r)
	{
		ops.register_memory   = reg;
		ops.deregister_memory = dereg;
		ops.post              = post;
		ops.close_begin       = stop;
		ops.quiesce           = stop;
		assert(!crt_native_rpc_create(2, 512, request, this, &server));
		assert(!crt_native_bulk_session_create(&ops, &ep, 4, ack, this, &session));
		assert(!crt_native_rpc_set_release_handler(server, crt_native_bulk_session_ack,
							   session));
		crt_native_iov iovs[]{{a, sizeof(a)}, {b, sizeof(b)}};
		assert(!crt_native_bulk_create(&ops, &ep, iovs, 2, 3, &local));
	}
	~peer()
	{
		// Prove the GPU ACK actually released CPU exports; no forced quiesce.
		assert(!crt_native_bulk_session_destroy(session));
		assert(!crt_native_bulk_destroy(local));
		assert(!crt_native_rpc_destroy(server));
	}
	error
	post_receive(uint32_t i, void *, uint32_t)
	{
		assert(!receives[i]);
		receives[i] = true;
		return error::ok;
	}
	error
	post_send(uint32_t i, void *p, uint32_t n)
	{
		assert(!crt_native_rpc_receive(server, p, n));
		if (i != UINT32_MAX) {
			crt_native_tx reply{};
			assert(!crt_native_rpc_next_tx(server, &reply));
			unsigned ri = 0;
			while (ri < 4 && !receives[ri])
				ri++;
			assert(ri < 4);
			memcpy(gpu.rx + ri * 512, reply.data, reply.length);
			receives[ri] = false;
			// CPU engine piggybacks its RELEASE on this early reply.
			cq.push_back({true, ri, uint32_t(reply.length), error::ok});
			assert(!crt_native_rpc_tx_complete(server, reply.token, 0));
		}
		cq.push_back({false, i, n, error::ok});
		return error::ok;
	}
	error
	poll(completion &out)
	{
		if (cq.empty())
			return error::again;
		out = cq.front();
		cq.pop_front();
		return error::ok;
	}
};
struct gpu_memory_transport {
	std::deque<completion> cq;
	error
	post_rdma(uint32_t tag, void *local, uint32_t n, uint64_t remote, uint32_t key, bool read)
	{
		assert(key == 987 && read);
		memcpy(local, reinterpret_cast<void *>(remote), n);
		cq.push_back({false, tag, n, error::ok});
		return error::ok;
	}
	error
	poll(completion &out)
	{
		if (cq.empty())
			return error::again;
		out = cq.front();
		cq.pop_front();
		return error::ok;
	}
};
int
main()
{
	call         calls[2]{};
	receive      receives[4]{};
	uint8_t      tx[1024]{}, rx[2048]{}, replies[1024]{}, ack_frame[512]{}, memory[64]{};
	region       regions[]{{reinterpret_cast<uintptr_t>(memory), sizeof(memory), 1, 2, 3}};
	bulk_export  exports[4]{};
	bulk_import  imports[4]{};
	bulk_session leases{regions, 1, 4, exports, imports, false};
	rpc          r{calls, receives, tx, rx, replies, 2, 4, 512, 1, error::ok};
	r.bulk         = &leases;
	r.ack_frame    = ack_frame;
	r.ack_capacity = sizeof(ack_frame);
	peer cpu(r);
	for (unsigned iteration = 0; iteration < 128; iteration++) {
		for (unsigned i = 0; i < sizeof(memory); i++)
			memory[i] = uint8_t(i + 1);
		uint32_t slot = 0, capacity = 0;
		uint8_t *payload = nullptr;
		assert(reserve(r, 125, slot, payload, capacity) == error::ok);
		buffer_slice source[]{{0, 0, 7}, {0, 7, 9}};
		uint64_t     export_id = 0;
		assert(export_begin(leases, source, 2, 3, export_id) == error::ok);
		assert(attach_export(r, slot, export_id) == error::ok);
		codec encoded(payload, capacity, false);
		assert(encoded.prefix());
		assert(bulk_encode(encoded, &find_export(leases, export_id)->descriptor) ==
		       error::ok);
		assert(commit(r, slot, uint32_t(encoded.position)) == error::ok);
		assert(progress(r, cpu) == error::ok);
		assert(progress(r, cpu) == error::ok);
		const uint8_t *response = nullptr;
		uint32_t       size = 0, remote_status = 0;
		assert(result(r, slot, calls[slot].id, response, size, remote_status) ==
			   error::ok &&
		       !remote_status);
		for (unsigned i = 0; i < 16; i++)
			assert(memory[i] == i + 100);
		codec decoded(const_cast<uint8_t *>(response), size, true);
		assert(decoded.prefix());
		bulk_descriptor remote{};
		assert(bulk_decode(decoded, remote) == error::ok && decoded.finish());
		assert(import_descriptor(leases, remote) == error::ok);
		assert(release(r, slot, calls[slot].id) == error::ok);
		bulk_transfer entries[1]{};
		transfer_pool transfers{&leases, entries, 1, 6, 0, error::ok};
		buffer_slice  destination{0, 32, 24};
		uint64_t      transfer_id = 0;
		assert(transfer_begin(transfers, remote.lease_id, &destination, 1, 0, 5, 20, true,
				      transfer_id) == error::ok);
		assert(import_put(leases, remote.lease_id) == error::ok);
		gpu_memory_transport data;
		assert(transfer_progress(transfers, data) == error::ok);
		assert(transfer_progress(transfers, data) == error::ok);
		uint64_t bytes          = 0;
		error    transfer_error = error::again;
		assert(transfer_status(transfers, transfer_id, bytes, transfer_error) == error::ok);
		assert(bytes == 20 && transfer_error == error::ok);
		for (unsigned i = 0; i < 20; i++)
			assert(memory[32 + i] == i + 105);
		assert(transfer_fini(transfers, transfer_id) == error::ok);
		assert(progress(r, cpu) == error::ok); // standalone ACK to CPU export
		assert(progress(r, cpu) == error::ok); // ACK SEND CQE
		assert(!r.ack_sending && bulk_idle(leases));
	}
	puts("GPU/CPU bulk protocol: 128 bidirectional export/import, GET/PUT, piggyback and "
	     "standalone ACK cycles passed");
}
