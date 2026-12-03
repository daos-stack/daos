/*
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
/* Proprietary DOCA 3.5 Verbs/GPUNetIO backend. Wire messages remain owned by
 * the common channel/RPC engines. CUDA kernels own WQE posting and CQ polling;
 * the initial CaRT adapter still encodes/dispatches RPCs on the host.
 */
#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <climits>
#include <new>
extern "C" {
#include "../transport.h"
}
#include <cuda_runtime.h>
#include "../gpu_state.h"
#include "host.h"
#include "verbs.cuh"
#include <doca_dev.h>
#include <doca_umem.h>
#include <doca_uar.h>
#include <doca_verbs.h>
#include <doca_verbs_bridge.h>
#include <doca_gpunetio.h>
#include <doca_gpunetio_dev_verbs_twosided.cuh>
#include <doca_gpunetio_dev_verbs_onesided.cuh>
#include <infiniband/verbs.h>

namespace
{
enum { FREE = CRT_GPU_FREE, QUEUED = CRT_GPU_QUEUED, POSTED = CRT_GPU_POSTED, DONE = CRT_GPU_DONE };
struct gpu_work {
	uint64_t       polls, cqes;
	uint64_t       sq_cons, rq_cons;
	int            fault;
	gpu_operation *operations;
};
struct gpu_buffer {
	void      *pointer;
	doca_umem *umem;
};
struct operation {
	crt_native_mr *mr;
	void          *cookie;
};
struct device_guard {
	int         saved = -1;
	cudaError_t error;
	explicit device_guard(int device)
	{
		error = cudaGetDevice(&saved);
		if (error == cudaSuccess)
			error = cudaSetDevice(device);
	}
	~device_guard()
	{
		if (saved >= 0)
			(void)cudaSetDevice(saved);
	}
};
/* One owner per QP. Bounded kernels never wait for the remote peer or reserve
 * more WQEs than host credits permit. No persistent blocks can starve other QPs.
 * Host work records are immutable until this stream completes.
 */
__global__ void
initialize_cq(doca_gpu_dev_verbs_cqe64 *entries, unsigned count)
{
	unsigned i = blockIdx.x * blockDim.x + threadIdx.x;
	if (i < count)
		entries[i].op_own = 0xf1;
}
__global__ void
drive(doca_gpu_dev_verbs_qp *qp, gpu_work *work, unsigned depth)
{
	if (threadIdx.x || blockIdx.x || work->fault)
		return;
	for (unsigned i = 0; i < depth; i++) {
		gpu_operation &o = work->operations[i];
		if (o.state != QUEUED)
			continue;
		doca_gpu_dev_verbs_addr local  = {o.address, o.lkey};
		doca_gpu_dev_verbs_addr remote = {o.remote, o.rkey};
		switch (o.opcode) {
		case CRT_NATIVE_SEND:
			doca_gpu_dev_verbs_send<DOCA_GPUNETIO_VERBS_RESOURCE_SHARING_MODE_GPU,
						DOCA_GPUNETIO_VERBS_NIC_HANDLER_GPU_SM_DB>(
			    qp, local, o.length, &o.ticket);
			break;
		case CRT_NATIVE_RECV:
			doca_gpu_dev_verbs_recv<DOCA_GPUNETIO_VERBS_RESOURCE_SHARING_MODE_GPU,
						DOCA_GPUNETIO_VERBS_NIC_HANDLER_GPU_SM_DB>(
			    qp, local, o.length, &o.ticket);
			break;
		case CRT_NATIVE_READ:
			doca_gpu_dev_verbs_get<DOCA_GPUNETIO_VERBS_RESOURCE_SHARING_MODE_GPU,
					       DOCA_GPUNETIO_VERBS_NIC_HANDLER_GPU_SM_DB>(
			    qp, remote, local, o.length, doca_gpu_dev_verbs_addr{0, 0}, &o.ticket);
			break;
		case CRT_NATIVE_WRITE:
			doca_gpu_dev_verbs_put<DOCA_GPUNETIO_VERBS_RESOURCE_SHARING_MODE_GPU,
					       DOCA_GPUNETIO_VERBS_NIC_HANDLER_GPU_SM_DB>(
			    qp, remote, local, o.length, &o.ticket);
			break;
		}
		o.state = POSTED;
	}
	/* Consume strictly in CQ order. Consuming a later CQE first could skip an
	 * earlier operation and recycle its WQE/buffer before its owner sees it.
	 */
	for (unsigned queue = 0; queue < 2; queue++) {
		uint64_t &consumer = queue ? work->rq_cons : work->sq_cons;
		for (unsigned budget = 0; budget < CRT_NATIVE_BATCH; budget++) {
			gpu_operation *o = nullptr;
			for (unsigned i = 0; i < depth; i++) {
				auto &candidate = work->operations[i];
				if (candidate.state == POSTED && candidate.ticket == consumer &&
				    (candidate.opcode == CRT_NATIVE_RECV) == (queue != 0)) {
					o = &candidate;
					break;
				}
			}
			if (!o)
				break;
			doca_gpu_dev_verbs_cqe64 *cqe = nullptr;
			work->polls++;
			int rc = queue ? doca_gpu_dev_verbs_poll_one_cq_device_at<
					     DOCA_GPUNETIO_VERBS_RESOURCE_SHARING_MODE_GPU,
					     DOCA_GPUNETIO_VERBS_QP_RQ>(&qp->cq_rq, consumer, &cqe)
				       : doca_gpu_dev_verbs_poll_one_cq_device_at<
					     DOCA_GPUNETIO_VERBS_RESOURCE_SHARING_MODE_GPU,
					     DOCA_GPUNETIO_VERBS_QP_SQ>(&qp->cq_sq, consumer, &cqe);
			if (rc == EBUSY)
				break;
			if (rc || !cqe) {
				work->fault = EIO;
				return;
			}
			uint32_t bytes =
			    queue ? doca_gpu_dev_verbs_bswap32(cqe->byte_cnt) : o->length;
			if (crt_gpu_finish(o, bytes)) {
				work->fault = EIO;
				return;
			}
			consumer++;
			work->cqes++;
		}
	}
}
} // namespace

struct crt_native_ep {
	bool                      device_used = false;
	crt_native_config         config      = {};
	crt_native_address        local       = {};
	ibv_context              *ib          = nullptr;
	doca_verbs_context       *context     = nullptr;
	doca_verbs_pd            *pd          = nullptr;
	doca_dev                 *dev         = nullptr;
	doca_gpu                 *gpu         = nullptr;
	doca_uar                 *uar         = nullptr;
	doca_verbs_cq_attr       *cq_attr     = nullptr;
	doca_verbs_qp_init_attr  *qp_init     = nullptr;
	doca_verbs_qp_attr       *qp_attr     = nullptr;
	doca_verbs_qp            *qp          = nullptr;
	doca_verbs_cq            *cq[2]       = {};
	gpu_buffer                buffers[4]  = {}; /* SQ CQ, RQ CQ, QP WQ, QP DBR */
	doca_gpu_verbs_qp        *exported    = nullptr;
	doca_gpu_dev_verbs_qp    *device_qp   = nullptr;
	cudaStream_t              stream      = nullptr;
	gpu_work                 *work = nullptr, *device_work = nullptr;
	operation                *operations  = nullptr;
	gpu_operation            *records     = nullptr;
	unsigned                  outstanding = 0, registrations = 0, reads = 0, read_limit = 1;
	unsigned                  cursor    = 0;
	bool                      in_flight = false, closing = false, connected = false;
	int                       failure      = 0;
	crt_native_stats          stats        = {};
	bool                      device_owned = false;
	cudaStream_t              owner_stream = nullptr;
	crt_gpu::verbs_transport *device_view  = nullptr;
	crt_native_mr           **leased_mrs   = nullptr;
	unsigned                  leased_count = 0;
};
struct crt_native_mr {
	crt_native_ep *owner;
	ibv_mr        *mr;
	unsigned       references, access;
};
namespace
{
static int
sdk_error(doca_error_t status, const char *stage)
{
	if (status == DOCA_SUCCESS)
		return 0;
	fprintf(stderr, "doca+rc GPU: %s: %s\n", stage, doca_error_get_descr(status));
	return status == DOCA_ERROR_NO_MEMORY ? ENOMEM : EIO;
}
#define SDK(call)                                                                                  \
	do {                                                                                       \
		int rc_ = sdk_error((call), #call);                                                \
		if (rc_)                                                                           \
			return rc_;                                                                \
	} while (0)
static size_t
aligned(size_t n)
{
	return (n + 65535) & ~size_t(65535);
}
static int
buffer_create(crt_native_ep *ep, unsigned slot, size_t size)
{
	auto &b = ep->buffers[slot];
	size    = aligned(size);
	SDK(doca_gpu_mem_alloc(ep->gpu, size, 65536, DOCA_GPU_MEM_TYPE_GPU, &b.pointer, nullptr));
	if (cudaMemsetAsync(b.pointer, 0, size, ep->stream) != cudaSuccess)
		return EIO;
	SDK(doca_umem_gpu_create(ep->gpu, ep->dev, b.pointer, size,
				 DOCA_ACCESS_FLAG_LOCAL_READ_WRITE, &b.umem));
	return 0;
}
static int
resources(crt_native_ep *ep)
{
	const auto &c = ep->config;
	SDK(doca_verbs_pd_create(ep->context, &ep->pd));
	SDK(doca_verbs_pd_as_doca_dev(ep->pd, &ep->dev));
	char bus[32];
	if (cudaDeviceGetPCIBusId(bus, sizeof(bus), c.gpu_device) != cudaSuccess)
		return EINVAL;
	SDK(doca_gpu_create(bus, &ep->gpu));
	SDK(doca_uar_create(ep->dev, DOCA_UAR_ALLOCATION_TYPE_NONCACHE_DEDICATED, &ep->uar));
	for (unsigned queue = 0; queue < 2; queue++) {
		int rc = buffer_create(ep, queue, size_t(c.depth) * 64 + 64);
		if (rc)
			return rc;
		/* New CQ entries must start invalid/owned by the NIC. */
		initialize_cq<<<(c.depth + 255) / 256, 256, 0, ep->stream>>>(
		    static_cast<doca_gpu_dev_verbs_cqe64 *>(ep->buffers[queue].pointer), c.depth);
		if (cudaGetLastError() != cudaSuccess ||
		    cudaStreamSynchronize(ep->stream) != cudaSuccess)
			return EIO;
		SDK(doca_verbs_cq_attr_create(&ep->cq_attr));
		SDK(doca_verbs_cq_attr_set_external_datapath_en(ep->cq_attr, 1));
		SDK(doca_verbs_cq_attr_set_external_umem(ep->cq_attr, ep->buffers[queue].umem, 0));
		SDK(doca_verbs_cq_attr_set_cq_size(ep->cq_attr, c.depth));
		SDK(doca_verbs_cq_attr_set_cq_collapsed(ep->cq_attr, 0));
		SDK(doca_verbs_cq_create(ep->context, ep->cq_attr, &ep->cq[queue]));
		SDK(doca_verbs_cq_attr_destroy(ep->cq_attr));
		ep->cq_attr = nullptr;
	}
	int rc = buffer_create(ep, 2, size_t(c.depth) * (sizeof(doca_gpu_dev_verbs_wqe) + 16));
	if (rc)
		return rc;
	rc = buffer_create(ep, 3, 64);
	if (rc)
		return rc;
	SDK(doca_verbs_qp_init_attr_create(&ep->qp_init));
	SDK(doca_verbs_qp_init_attr_set_external_datapath_en(ep->qp_init, 1));
	SDK(doca_verbs_qp_init_attr_set_external_uar(ep->qp_init, ep->uar));
	SDK(doca_verbs_qp_init_attr_set_external_umem(ep->qp_init, ep->buffers[2].umem, 0));
	SDK(doca_verbs_qp_init_attr_set_external_dbr_umem(ep->qp_init, ep->buffers[3].umem, 0));
	SDK(doca_verbs_qp_init_attr_set_pd(ep->qp_init, ep->pd));
	SDK(doca_verbs_qp_init_attr_set_sq_wr(ep->qp_init, c.depth));
	SDK(doca_verbs_qp_init_attr_set_rq_wr(ep->qp_init, c.depth));
	SDK(doca_verbs_qp_init_attr_set_send_cq(ep->qp_init, ep->cq[0]));
	SDK(doca_verbs_qp_init_attr_set_receive_cq(ep->qp_init, ep->cq[1]));
	SDK(doca_verbs_qp_init_attr_set_send_max_sges(ep->qp_init, 1));
	SDK(doca_verbs_qp_init_attr_set_receive_max_sges(ep->qp_init, 1));
	SDK(doca_verbs_qp_init_attr_set_qp_type(ep->qp_init, DOCA_VERBS_QP_TYPE_RC));
	if (cudaStreamSynchronize(ep->stream) != cudaSuccess)
		return EIO;
	SDK(doca_verbs_qp_create(ep->context, ep->qp_init, &ep->qp));
	SDK(doca_verbs_qp_init_attr_destroy(ep->qp_init));
	ep->qp_init = nullptr;
	SDK(doca_gpu_verbs_export_qp(ep->gpu, ep->dev, ep->qp,
				     DOCA_GPUNETIO_VERBS_NIC_HANDLER_GPU_SM_DB,
				     ep->buffers[2].pointer, ep->cq[0], ep->cq[1], &ep->exported));
	uint8_t proxy = 0;
	SDK(doca_gpu_verbs_cpu_proxy_enabled(ep->exported, &proxy));
	if (proxy)
		return ENOTSUP; /* Explicit GPU execution never silently proxies. */
	SDK(doca_gpu_verbs_get_qp_dev(ep->exported, &ep->device_qp));
	ep->local.qpn = doca_verbs_qp_get_qpn(ep->qp);
	return 0;
}
static int
stop(crt_native_ep *ep)
{
	if (ep->device_owned)
		return EBUSY;
	ep->closing = true;
	if (ep->stream) {
		if (cudaStreamQuery(ep->stream) == cudaErrorNotReady)
			return EBUSY;
		if (cudaStreamSynchronize(ep->stream) != cudaSuccess)
			return EBUSY;
		ep->in_flight = false;
		if (ep->work && !ep->device_used) {
			ep->stats.cq_polls = ep->work->polls;
			ep->stats.cqes     = ep->work->cqes;
		}
	}
	/* Never deregister memory on the basis of an application timeout. First
	 * stop device execution, unexport its handles and revoke the remote QP.
	 */
	if (ep->exported) {
		SDK(doca_gpu_verbs_unexport_qp(ep->gpu, ep->exported));
		ep->exported = nullptr;
	}
	if (ep->qp) {
		SDK(doca_verbs_qp_destroy(ep->qp));
		ep->qp = nullptr;
	}
	if (ep->work && ep->operations)
		for (unsigned i = 0; i < ep->config.depth; i++)
			if (ep->operations[i].mr)
				(void)crt_gpu_cancel(&ep->records[i],
						     !ep->qp && !ep->exported && !ep->in_flight);
	return 0;
}
static int
close_ep(crt_native_ep *ep)
{
	if (!ep)
		return 0;
	device_guard guard(ep->config.gpu_device);
	if (guard.error != cudaSuccess)
		return EBUSY;
	int rc = stop(ep);
	if (rc)
		return rc;
	if (ep->outstanding || ep->registrations)
		return EBUSY;
	if (ep->qp_attr) {
		SDK(doca_verbs_qp_attr_destroy(ep->qp_attr));
		ep->qp_attr = nullptr;
	}
	if (ep->qp_init) {
		SDK(doca_verbs_qp_init_attr_destroy(ep->qp_init));
		ep->qp_init = nullptr;
	}
	if (ep->cq_attr) {
		SDK(doca_verbs_cq_attr_destroy(ep->cq_attr));
		ep->cq_attr = nullptr;
	}
	for (auto &cq : ep->cq)
		if (cq) {
			SDK(doca_verbs_cq_destroy(cq));
			cq = nullptr;
		}
	for (auto &b : ep->buffers) {
		if (b.umem) {
			SDK(doca_umem_destroy(b.umem));
			b.umem = nullptr;
		}
		if (b.pointer) {
			SDK(doca_gpu_mem_free(ep->gpu, b.pointer));
			b.pointer = nullptr;
		}
	}
	if (ep->uar) {
		SDK(doca_uar_destroy(ep->uar));
		ep->uar = nullptr;
	}
	if (ep->gpu) {
		SDK(doca_gpu_destroy(ep->gpu));
		ep->gpu = nullptr;
	}
	if (ep->dev) {
		SDK(doca_dev_close(ep->dev));
		ep->dev = nullptr;
	}
	if (ep->pd) {
		SDK(doca_verbs_pd_destroy(ep->pd));
		ep->pd = nullptr;
	}
	if (ep->context) {
		SDK(doca_verbs_context_destroy(ep->context));
		ep->context = nullptr;
		ep->ib      = nullptr;
	}

	if (ep->stream) {
		if (cudaStreamDestroy(ep->stream) != cudaSuccess)
			return EBUSY;
		ep->stream = nullptr;
	}
	if (ep->work) {
		if (cudaFreeHost(ep->work) != cudaSuccess)
			return EBUSY;
		ep->work = nullptr;
	}
	if (ep->config.stats)
		fprintf(stderr,
			"doca+rc GPU stats: send=%llu recv=%llu read=%llu write=%llu "
			"completions=%llu cq_polls=%llu cqes=%llu\n",
			(unsigned long long)ep->stats.send_posts,
			(unsigned long long)ep->stats.recv_posts,
			(unsigned long long)ep->stats.read_posts,
			(unsigned long long)ep->stats.write_posts,
			(unsigned long long)ep->stats.logical_completions,
			(unsigned long long)ep->stats.cq_polls, (unsigned long long)ep->stats.cqes);
	delete[] ep->operations;
	delete ep;
	return 0;
}
static int
modify(crt_native_ep *ep, ibv_qp_attr *attr, int mask)
{
	if (!ep->qp_attr)
		SDK(doca_verbs_qp_attr_create(&ep->qp_attr));
	SDK(doca_verbs_bridge_qp_attr_set(ep->qp_attr, attr, mask));
	SDK(doca_verbs_qp_modify(ep->qp, ep->qp_attr, doca_verbs_bridge_get_qp_attr_mask(mask)));
	return 0;
}
static int
open_ep(const crt_native_config *c, crt_native_ep **out)
{
	if (!out)
		return EINVAL;
	*out = nullptr;
	if (!c || !c->device || !c->depth || c->depth > 32768 || (c->depth & (c->depth - 1)) ||
	    !c->port || c->gid_index < -1 || c->gid_index > 255)
		return EINVAL;
	device_guard guard(c->gpu_device);
	if (guard.error != cudaSuccess)
		return ENODEV;
	cudaDeviceProp prop;
	if (cudaGetDeviceProperties(&prop, c->gpu_device) != cudaSuccess || prop.major < 9)
		return ENOTSUP; /* Hopper+ ordering; pre-Hopper needs MCST/dump support. */
	auto *ep = new (std::nothrow) crt_native_ep;
	if (!ep)
		return ENOMEM;
	ep->config                 = *c;
	ep->stats.inline_requested = c->inline_size;
	int          rc = 0, count = 0;
	ibv_device **devices = ibv_get_device_list(&count);
	if (devices) {
		for (int i = 0; i < count; i++)
			if (!strcmp(ibv_get_device_name(devices[i]), c->device)) {
				rc = sdk_error(doca_verbs_bridge_verbs_context_create(devices[i], 0,
										      &ep->context),
					       "create DOCA context");
				if (!rc)
					ep->ib = doca_verbs_bridge_get_ibv_ctx(ep->context);
				break;
			}
		ibv_free_device_list(devices);
	}
	ibv_port_attr   port = {};
	ibv_device_attr caps = {};
	if (!ep->ib && !rc)
		rc = ENODEV;
	if (!rc && (ibv_query_port(ep->ib, c->port, &port) || ibv_query_device(ep->ib, &caps)))
		rc = EIO;
	if (!rc && port.state != IBV_PORT_ACTIVE)
		rc = ENETDOWN;
	if (!rc && port.link_layer == IBV_LINK_LAYER_ETHERNET && c->gid_index < 0)
		rc = EINVAL;
	if (!rc) {
		ep->local.lid    = port.lid;
		ep->local.mtu    = port.active_mtu;
		ep->local.global = c->gid_index >= 0;
		unsigned wanted  = c->rdma_read_depth ? c->rdma_read_depth : 16;
		ep->local.read_out =
		    std::min(wanted, unsigned(std::max(0, caps.max_qp_init_rd_atom)));
		ep->local.read_in = std::min(wanted, unsigned(std::max(0, caps.max_qp_rd_atom)));
		if (!ep->local.read_out || !ep->local.read_in)
			rc = ENOTSUP;
		if (ep->local.global) {
			union ibv_gid gid;
			if (ibv_query_gid(ep->ib, c->port, c->gid_index, &gid))
				rc = EIO;
			else
				memcpy(ep->local.gid, gid.raw, 16);
		}
	}
	if (!rc && cudaStreamCreateWithFlags(&ep->stream, cudaStreamNonBlocking) != cudaSuccess)
		rc = EIO;
	if (!rc)
		rc = resources(ep);
	size_t bytes = sizeof(gpu_work) + c->depth * sizeof(gpu_operation);
	if (!rc && cudaHostAlloc(reinterpret_cast<void **>(&ep->work), bytes,
				 cudaHostAllocMapped) != cudaSuccess)
		rc = ENOMEM;
	if (!rc)
		memset(ep->work, 0, bytes);
	if (!rc && cudaHostGetDevicePointer(reinterpret_cast<void **>(&ep->device_work), ep->work,
					    0) != cudaSuccess)
		rc = EIO;
	if (!rc) {
		ep->records          = reinterpret_cast<gpu_operation *>(ep->work + 1);
		ep->work->operations = reinterpret_cast<gpu_operation *>(ep->device_work + 1);
		ep->operations       = new (std::nothrow) operation[c->depth]();
		if (!ep->operations)
			rc = ENOMEM;
	}
	if (!rc) {
		ibv_qp_attr init     = {};
		init.qp_state        = IBV_QPS_INIT;
		init.port_num        = c->port;
		init.qp_access_flags = IBV_ACCESS_REMOTE_READ | IBV_ACCESS_REMOTE_WRITE;
		rc                   = modify(ep, &init,
					      IBV_QP_STATE | IBV_QP_PKEY_INDEX | IBV_QP_PORT | IBV_QP_ACCESS_FLAGS);
	}
	if (rc) {
		fprintf(stderr, "doca+rc GPU: open failed device=%s cuda=%d depth=%u: %s\n",
			c->device, c->gpu_device, c->depth, strerror(rc));
		if (close_ep(ep))
			*out = ep;
		return rc;
	}
	*out = ep;
	return 0;
}
static int
address(crt_native_ep *ep, crt_native_address *out)
{
	if (!ep || !out || ep->closing)
		return EINVAL;
	*out = ep->local;
	return 0;
}
static int
connect_ep(crt_native_ep *ep, const crt_native_address *remote)
{
	if (!ep || !remote || ep->closing || ep->connected || !remote->qpn ||
	    remote->qpn > 0xffffff || remote->psn > 0xffffff || remote->mtu < IBV_MTU_256 ||
	    remote->mtu > IBV_MTU_4096 || remote->global != ep->local.global)
		return EINVAL;
	device_guard guard(ep->config.gpu_device);
	if (guard.error != cudaSuccess)
		return EIO;
	ibv_qp_attr a        = {};
	a.qp_state           = IBV_QPS_RTR;
	a.path_mtu           = static_cast<ibv_mtu>(std::min(ep->local.mtu, remote->mtu));
	a.dest_qp_num        = remote->qpn;
	a.rq_psn             = remote->psn;
	a.max_dest_rd_atomic = ep->local.read_in;
	a.min_rnr_timer      = 12;
	a.ah_attr.port_num   = ep->config.port;
	a.ah_attr.dlid       = remote->lid;
	a.ah_attr.is_global  = remote->global;
	if (remote->global) {
		memcpy(a.ah_attr.grh.dgid.raw, remote->gid, 16);
		a.ah_attr.grh.sgid_index = ep->config.gid_index;
		a.ah_attr.grh.hop_limit  = 64;
	}
	int rc = modify(ep, &a,
			IBV_QP_STATE | IBV_QP_AV | IBV_QP_PATH_MTU | IBV_QP_DEST_QPN |
			    IBV_QP_RQ_PSN | IBV_QP_MAX_DEST_RD_ATOMIC | IBV_QP_MIN_RNR_TIMER);
	if (rc)
		return rc;
	a           = {};
	a.qp_state  = IBV_QPS_RTS;
	a.sq_psn    = ep->local.psn;
	a.timeout   = 14;
	a.retry_cnt = 7;
	a.rnr_retry = 7;
	ep->read_limit =
	    std::min(unsigned(ep->local.read_out), unsigned(remote->read_in ? remote->read_in : 1));
	a.max_rd_atomic = ep->read_limit;
	rc              = modify(ep, &a,
				 IBV_QP_STATE | IBV_QP_SQ_PSN | IBV_QP_TIMEOUT | IBV_QP_RETRY_CNT |
				     IBV_QP_RNR_RETRY | IBV_QP_MAX_QP_RD_ATOMIC);
	if (!rc)
		ep->connected = true;
	return rc;
}
static int
reg(crt_native_ep *ep, void *p, size_t size, unsigned access, crt_native_mr **out,
    crt_native_remote_memory *remote)
{
	if (!ep || !p || !size || !out || !remote || ep->closing || access & ~3u ||
	    ep->device_owned || size > UINTPTR_MAX - reinterpret_cast<uintptr_t>(p))
		return EINVAL;
	*out    = nullptr;
	auto *m = new (std::nothrow) crt_native_mr{ep, nullptr, 0, access};
	if (!m)
		return ENOMEM;
	int flags = IBV_ACCESS_LOCAL_WRITE;
	if (access & CRT_NATIVE_REMOTE_READ)
		flags |= IBV_ACCESS_REMOTE_READ;
	if (access & CRT_NATIVE_REMOTE_WRITE)
		flags |= IBV_ACCESS_REMOTE_WRITE;
	m->mr = ibv_reg_mr(doca_verbs_bridge_verbs_pd_get_ibv_pd(ep->pd), p, size, flags);
	if (!m->mr) {
		int rc = errno ? errno : ENOMEM;
		delete m;
		return rc;
	}
	*remote = {reinterpret_cast<uintptr_t>(p), size, access ? m->mr->rkey : 0};
	ep->registrations++;
	*out = m;
	return 0;
}
static int
dereg(crt_native_mr *m)
{
	if (!m)
		return EINVAL;
	if (m->references)
		return EBUSY;
	if (ibv_dereg_mr(m->mr))
		return errno ? errno : EIO;
	m->owner->registrations--;
	delete m;
	return 0;
}
static int
post(crt_native_ep *ep, crt_native_opcode opcode, crt_native_mr *m, size_t offset, size_t length,
     const crt_native_remote_memory *r, size_t roffset, void *cookie)
{
	if (!ep || !m || m->owner != ep || ep->closing || opcode < CRT_NATIVE_SEND ||
	    opcode > CRT_NATIVE_WRITE || offset > m->mr->length ||
	    length > m->mr->length - offset || !length)
		return EINVAL;
	if (ep->device_owned)
		return EBUSY;
	if (ep->failure)
		return ep->failure;
	if (length > DOCA_GPUNETIO_VERBS_MAX_TRANSFER_SIZE)
		return EMSGSIZE;
	if (crt_gpu_admit(ep->in_flight, ep->outstanding, ep->config.depth,
			  opcode == CRT_NATIVE_READ, ep->reads, ep->read_limit))
		return EAGAIN;
	if (opcode != CRT_NATIVE_RECV && !ep->connected)
		return ENOTCONN;
	if (opcode == CRT_NATIVE_READ || opcode == CRT_NATIVE_WRITE) {
		if (!r || !r->key || roffset > r->length || length > r->length - roffset ||
		    roffset > UINT64_MAX - r->address ||
		    length > UINT64_MAX - (r->address + roffset))
			return EINVAL;
		if (opcode == CRT_NATIVE_READ && ep->reads == ep->read_limit)
			return EAGAIN;
	}
	for (unsigned i = 0; i < ep->config.depth; i++) {
		auto &o = ep->records[i];
		if (o.state != FREE)
			continue;
		o         = {};
		o.address = reinterpret_cast<uintptr_t>(m->mr->addr) + offset;
		o.lkey    = m->mr->lkey;
		o.length  = length;
		o.opcode  = opcode;
		if (r) {
			o.remote = r->address + roffset;
			o.rkey   = r->key;
		}
		ep->operations[i] = {m, cookie};
		m->references++;
		ep->outstanding++;
		if (opcode == CRT_NATIVE_READ)
			ep->reads++;
		switch (opcode) {
		case CRT_NATIVE_SEND:
			ep->stats.send_posts++;
			ep->stats.send_bytes += length;
			break;
		case CRT_NATIVE_RECV:
			ep->stats.recv_posts++;
			break;
		case CRT_NATIVE_READ:
			ep->stats.read_posts++;
			break;
		case CRT_NATIVE_WRITE:
			ep->stats.write_posts++;
			break;
		}
		ep->stats.single_posts++;
		o.state = QUEUED;
		return 0;
	}
	return EAGAIN;
}
static int
progress(crt_native_ep *ep, crt_native_completion *out, unsigned capacity, unsigned *count)
{
	if (!ep || !count || (capacity && !out))
		return EINVAL;
	*count = 0;
	if (ep->device_owned)
		return EBUSY;
	device_guard guard(ep->config.gpu_device);
	if (guard.error != cudaSuccess)
		return EIO;
	if (ep->closing) {
		int rc = stop(ep);
		if (rc)
			return rc == EBUSY ? 0 : rc;
	}
	if (ep->in_flight) {
		cudaError_t status = cudaStreamQuery(ep->stream);
		if (status == cudaErrorNotReady)
			return 0;
		if (status != cudaSuccess)
			return EIO;
		ep->in_flight      = false;
		ep->stats.cq_polls = ep->work->polls;
		ep->stats.cqes     = ep->work->cqes;
		if (ep->work->fault) {
			ep->failure = ep->work->fault;
			return ep->failure;
		}
	} else if (!ep->closing && ep->outstanding) {
		drive<<<1, 32, 0, ep->stream>>>(ep->device_qp, ep->device_work, ep->config.depth);
		if (cudaGetLastError() != cudaSuccess)
			return EIO;
		ep->in_flight = true;
		return 0;
	}
	for (unsigned visited = 0; visited < ep->config.depth && *count < capacity; visited++) {
		unsigned i = ep->cursor;
		ep->cursor = (i + 1) % ep->config.depth;
		auto &o    = ep->records[i];
		if (o.state != DONE)
			continue;
		auto &host      = ep->operations[i];
		int   error     = ep->closing ? (ep->failure ? ep->failure : ECANCELED) : 0;
		out[(*count)++] = {host.cookie, static_cast<crt_native_opcode>(o.opcode), error,
				   error ? 0 : size_t(o.bytes)};
		host.mr->references--;
		host = {};
		ep->outstanding--;
		ep->stats.logical_completions++;
		if (o.opcode == CRT_NATIVE_READ)
			ep->reads--;
		(void)crt_gpu_retire(&o);
	}
	return 0;
}
static int
begin(crt_native_ep *ep)
{
	if (!ep)
		return EINVAL;
	device_guard guard(ep->config.gpu_device);
	if (guard.error != cudaSuccess)
		return EBUSY;
	return stop(ep);
}
static int
quiesce(crt_native_ep *ep)
{
	if (!ep || !ep->closing)
		return EINVAL;
	int rc = begin(ep);
	return rc ? rc : ep->outstanding ? EBUSY : 0;
}
static void
get_stats(crt_native_ep *ep, crt_native_stats *out)
{
	if (out)
		*out = ep->stats;
}
static unsigned
capacity(crt_native_ep *ep)
{
	return ep->config.depth;
}
} // namespace
extern "C" const struct crt_native_ops crt_native_gpunetio_ops = {
    "doca-gpunetio", nullptr, nullptr, nullptr, nullptr, get_stats, capacity, open_ep, address,
    connect_ep,      reg,     dereg,   post,    nullptr, progress,  begin,    quiesce, close_ep,
};

/* Setup/recovery only. Never called by the steady-state GPU owner. */
int
crt_native_gpu_lease_begin(crt_native_ep *ep, crt_native_mr *const *mrs, unsigned count,
			   cudaStream_t stream, crt_gpu::verbs_transport **out)
{
	if (!out)
		return EINVAL;
	*out = nullptr;
	if (!ep || !mrs || !count || count > 4096 || !stream || ep->device_owned || ep->closing ||
	    ep->failure || !ep->connected || ep->outstanding || ep->in_flight ||
	    ep->work->sq_cons || ep->work->rq_cons)
		return EINVAL;
	device_guard guard(ep->config.gpu_device);
	if (guard.error != cudaSuccess)
		return EIO;
	/* A fresh stream, or an already quiescent caller stream, is required. */
	if (cudaStreamQuery(stream) != cudaSuccess)
		return EBUSY;
	for (unsigned i = 0; i < count; i++) {
		if (!mrs[i] || mrs[i]->owner != ep || mrs[i]->references)
			return EINVAL;
		for (unsigned j = 0; j < i; j++)
			if (mrs[i] == mrs[j])
				return EINVAL;
	}
	auto **retained = new (std::nothrow) crt_native_mr *[count];
	if (!retained)
		return ENOMEM;
	size_t bytes = sizeof(crt_gpu::verbs_transport) + count * sizeof(crt_gpu::region) +
		       ep->config.depth * sizeof(crt_gpu::pending);
	crt_gpu::verbs_transport *view = nullptr;
	if (cudaMallocManaged(reinterpret_cast<void **>(&view), bytes) != cudaSuccess) {
		delete[] retained;
		return ENOMEM;
	}
	memset(view, 0, bytes);
	view->qp           = ep->device_qp;
	view->regions      = reinterpret_cast<crt_gpu::region *>(view + 1);
	view->operations   = reinterpret_cast<crt_gpu::pending *>(view->regions + count);
	view->region_count = count;
	view->depth        = ep->config.depth;
	view->read_limit   = ep->read_limit;
	for (unsigned i = 0; i < count; i++) {
		retained[i] = mrs[i];
		mrs[i]->references++;
		view->regions[i] = {reinterpret_cast<uint64_t>(mrs[i]->mr->addr),
				    mrs[i]->mr->length, mrs[i]->mr->lkey, mrs[i]->mr->rkey,
				    mrs[i]->access};
	}
	ep->device_owned = true;
	ep->device_used  = true;
	ep->owner_stream = stream;
	ep->device_view  = view;
	ep->leased_mrs   = retained;
	ep->leased_count = count;
	*out             = view;
	return 0;
}
int
crt_native_gpu_lease_end(crt_native_ep *ep)
{
	if (!ep || !ep->device_owned)
		return EINVAL;
	device_guard guard(ep->config.gpu_device);
	if (guard.error != cudaSuccess)
		return EIO;
	auto rc = cudaStreamQuery(ep->owner_stream);
	if (rc == cudaErrorNotReady)
		return EBUSY;
	if (rc != cudaSuccess || cudaStreamSynchronize(ep->owner_stream) != cudaSuccess)
		return EIO;
	crt_native_stats device_stats = ep->device_view ? ep->device_view->stats : ep->stats;

	/* Keep the lease and MR references on every cleanup failure. stop() may
	 * partially revoke hardware, so no additional GPU work may be submitted
	 * after the first lease_end call, even when it returns an error. */
	ep->device_owned = false;
	int error        = stop(ep);
	ep->device_owned = true;
	if (error)
		return error;
	ep->stats = device_stats;
	if (ep->device_view && cudaFree(ep->device_view) != cudaSuccess)
		return EIO;
	ep->device_view = nullptr;
	for (unsigned i = 0; i < ep->leased_count; i++)
		ep->leased_mrs[i]->references--;
	delete[] ep->leased_mrs;
	ep->leased_mrs   = nullptr;
	ep->leased_count = 0;
	ep->device_owned = false;
	ep->owner_stream = nullptr;
	return 0;
}
