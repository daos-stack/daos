/*
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef CRT_NATIVE_GPU_VERBS_CUH
#define CRT_NATIVE_GPU_VERBS_CUH
#include "rpc.cuh"
#include "transfer.cuh"
#include <doca_gpunetio_dev_verbs_twosided.cuh>
#include <doca_gpunetio_dev_verbs_onesided.cuh>
namespace crt_gpu
{
struct pending {
	uint64_t ticket;
	uint32_t index, length;
	bool     used, receive, read;
};
/* Private provider implementation, never a public application QP handle. The
 * host leases a fresh endpoint plus all of its MRs to one application stream.
 * Every method is called by one elected GPU owner, not independently by every
 * application thread. The owner multiplexes lanes and services this CQ.
 */
struct verbs_transport {
	static constexpr uint32_t max_transfer_size = DOCA_GPUNETIO_VERBS_MAX_TRANSFER_SIZE;
	doca_gpu_dev_verbs_qp    *qp;
	region                   *regions;
	pending                  *operations;
	uint32_t                  region_count, depth, outstanding, reads, read_limit;
	uint64_t                  sq_cons, rq_cons;
	uint32_t                  next_queue;
	error                     fault;
	crt_native_stats          stats;
#if defined(__CUDACC__) || defined(__CUDA__)
	__device__ error
	post(uint32_t index, void *p, uint32_t bytes, bool receive,
	     const doca_gpu_dev_verbs_addr *remote = nullptr, bool read = false)
	{
		if (fault != error::ok)
			return error::recovery;
		if (!bytes || bytes > DOCA_GPUNETIO_VERBS_MAX_TRANSFER_SIZE || (receive && remote))
			return error::invalid;
		if (outstanding >= depth || (read && reads >= read_limit))
			return error::again;
		uint64_t      address = reinterpret_cast<uint64_t>(p);
		const region *mr      = nullptr;
		for (uint32_t i = 0; i < region_count; i++)
			if (address >= regions[i].address &&
			    address - regions[i].address <= regions[i].length &&
			    bytes <= regions[i].length - (address - regions[i].address)) {
				mr = &regions[i];
				break;
			}
		if (!mr)
			return error::invalid;
		for (uint32_t i = 0; i < depth; i++) {
			auto &o = operations[i];
			if (o.used)
				continue;
			o         = pending{};
			o.index   = index;
			o.length  = bytes;
			o.receive = receive;
			o.read    = read;
			doca_gpu_dev_verbs_addr local{address, mr->lkey};
			if (receive)
				doca_gpu_dev_verbs_recv<
				    DOCA_GPUNETIO_VERBS_RESOURCE_SHARING_MODE_GPU,
				    DOCA_GPUNETIO_VERBS_NIC_HANDLER_GPU_SM_DB>(qp, local, bytes,
									       &o.ticket);
			else if (!remote)
				doca_gpu_dev_verbs_send<
				    DOCA_GPUNETIO_VERBS_RESOURCE_SHARING_MODE_GPU,
				    DOCA_GPUNETIO_VERBS_NIC_HANDLER_GPU_SM_DB>(qp, local, bytes,
									       &o.ticket);
			else if (read)
				doca_gpu_dev_verbs_get<
				    DOCA_GPUNETIO_VERBS_RESOURCE_SHARING_MODE_GPU,
				    DOCA_GPUNETIO_VERBS_NIC_HANDLER_GPU_SM_DB>(
				    qp, *remote, local, bytes, doca_gpu_dev_verbs_addr{0, 0},
				    &o.ticket);
			else
				doca_gpu_dev_verbs_put<
				    DOCA_GPUNETIO_VERBS_RESOURCE_SHARING_MODE_GPU,
				    DOCA_GPUNETIO_VERBS_NIC_HANDLER_GPU_SM_DB>(qp, *remote, local,
									       bytes, &o.ticket);
			stats.single_posts++;
			if (receive)
				stats.recv_posts++;
			else if (remote) {
				if (read)
					stats.read_posts++;
				else
					stats.write_posts++;
			} else {
				stats.send_posts++;
				stats.send_bytes += bytes;
			}

			o.used = true;
			outstanding++;
			if (read)
				reads++;
			return error::ok;
		}
		return error::again;
	}
	__device__ error
	post_send(uint32_t index, void *p, uint32_t n)
	{
		return post(index, p, n, false);
	}
	__device__ error
	post_receive(uint32_t index, void *p, uint32_t n)
	{
		return post(index, p, n, true);
	}
	__device__ error
	post_rdma(uint32_t index, void *local, uint32_t bytes, uint64_t remote_address,
		  uint32_t key, bool read)
	{
		if (!key || !bytes || bytes > UINT64_MAX - remote_address)
			return error::invalid;
		doca_gpu_dev_verbs_addr remote{remote_address, key};
		return post(index, local, bytes, false, &remote, read);
	}

	__device__ error
	poll(completion &out)
	{
		if (fault != error::ok)
			return error::recovery;
		/* Alternate SQ/RQ priority; a busy receive stream must not starve TX
		 * completions and thereby prevent request buffers from retiring. */
		for (unsigned n = 0; n < 2; n++) {
			bool      receive  = ((next_queue + n) & 1) != 0;
			uint64_t &consumer = receive ? rq_cons : sq_cons;
			pending  *o        = nullptr;
			for (uint32_t i = 0; i < depth; i++)
				if (operations[i].used && operations[i].receive == receive &&
				    operations[i].ticket == consumer) {
					o = &operations[i];
					break;
				}
			if (!o)
				continue;
			doca_gpu_dev_verbs_cqe64 *cqe = nullptr;
			stats.cq_polls++;
			int rc = receive
				     ? doca_gpu_dev_verbs_poll_one_cq_device_at<
					   DOCA_GPUNETIO_VERBS_RESOURCE_SHARING_MODE_GPU,
					   DOCA_GPUNETIO_VERBS_QP_RQ>(&qp->cq_rq, consumer, &cqe)
				     : doca_gpu_dev_verbs_poll_one_cq_device_at<
					   DOCA_GPUNETIO_VERBS_RESOURCE_SHARING_MODE_GPU,
					   DOCA_GPUNETIO_VERBS_QP_SQ>(&qp->cq_sq, consumer, &cqe);
			if (rc == EBUSY)
				continue;
			if (rc || !cqe) {
				fault = error::transport;
				return error::recovery;
			}
			uint32_t bytes =
			    receive ? doca_gpu_dev_verbs_bswap32(cqe->byte_cnt) : o->length;
			if (bytes > o->length) {
				fault = error::protocol;
				return error::recovery;
			}
			out = completion{receive, o->index, bytes, error::ok};
			stats.cqes++;
			stats.logical_completions++;
			if (o->read)
				reads--;
			o->used = false;
			outstanding--;
			consumer++;
			next_queue = receive ? 0 : 1;
			return error::ok;
		}
		return error::again;
	}
#endif
};
} // namespace crt_gpu
#endif
