/*
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "client.cuh"
#include "client_host.h"
extern "C" {
#include "../../cart/native/transport.h"
}
#include <cuda_runtime.h>
#include <cerrno>
#include <cstring>
#include <new>
#include <initializer_list>
namespace daos_gpu
{
struct client {
	crt_gpu::session *network = nullptr;
	dg_object_export *object  = nullptr;
	void             *state = nullptr, *slots = nullptr, *lanes = nullptr, *calls = nullptr;
	cudaStream_t      stream = nullptr;
	int               gpu    = 0;
	device_client     device{};
};
struct setup_state {
	context           queue;
	dg_object_binding binding;
	dg_clock          clock;
	object_engine     engine;
	uint64_t          gpu_timer;
};
__global__ static void
capture_timer(uint64_t *out)
{
	if (!threadIdx.x && !blockIdx.x)
		*out = timer_ns();
}
static int
create_impl(client &c, daos_handle_t oh, const crt_native_config &config, const char *local,
	    const options &o, const crt_gpu::bulk_buffer *buffers, unsigned count)
{
	if (cudaSetDevice(c.gpu) != cudaSuccess || cudaStreamQuery(c.stream) != cudaSuccess)
		return EINVAL;
	int supported = 0;
	if (cudaDeviceGetAttribute(&supported, cudaDevAttrConcurrentManagedAccess, c.gpu) !=
		cudaSuccess ||
	    !supported)
		return ENOTSUP;
	if (cudaMallocManaged(&c.state, sizeof(setup_state)) != cudaSuccess)
		return ENOMEM;
	auto *s = new (c.state) setup_state{};
	int rc  = daos_gpu_object_prepare(oh, o.dkey_length, o.akey_length, &c.object, &s->binding);
	if (rc)
		return rc;
	crt_gpu::session_device transport{};
	rc = crt_gpu::session_create(&config, local, s->binding.uri, o.depth, 4096,
				     o.timeout_seconds * 1000, c.stream, buffers, count, &c.network,
				     &transport);
	if (rc)
		return rc;
	if (cudaMallocManaged(&c.slots, size_t(o.lanes) * o.queue_depth * sizeof(slot)) !=
		cudaSuccess ||
	    cudaMallocManaged(&c.lanes, o.lanes * sizeof(lane)) != cudaSuccess ||
	    cudaMallocManaged(&c.calls, transport.requests->depth * sizeof(object_call)) !=
		cudaSuccess)
		return ENOMEM;
	memset(c.slots, 0, size_t(o.lanes) * o.queue_depth * sizeof(slot));
	memset(c.lanes, 0, o.lanes * sizeof(lane));
	memset(c.calls, 0, transport.requests->depth * sizeof(object_call));
	s->queue = {static_cast<slot *>(c.slots),
		    static_cast<lane *>(c.lanes),
		    o.lanes,
		    o.queue_depth,
		    {1}};
	// Use DAOS's own per-client UUID policy; GPU HLC values distinguish updates.
	daos_gpu_clock_seed(&s->clock);
	uint64_t before = 0, after = 0;
	bool     calibrated = false;
	for (unsigned attempt = 0; attempt < 3; attempt++) {
		before = daos_gpu_clock_read();
		capture_timer<<<1, 1, 0, c.stream>>>(&s->gpu_timer);
		if (cudaGetLastError() != cudaSuccess ||
		    cudaStreamSynchronize(c.stream) != cudaSuccess)
			return EIO;
		after = daos_gpu_clock_read();
		if (after >= before && after - before <= 50ULL * 1000000 * 16) {
			calibrated = true;
			break;
		}
	}
	if (!calibrated)
		return EAGAIN;
	s->clock.timer_ns   = s->gpu_timer;
	s->clock.hlc        = before; // conservative lag bounded by the 50-ms setup bracket
	s->clock.max_age_ns = o.clock_lifetime_ns;

	if (!s->clock.max_skew_hlc)
		return EINVAL;
	s->engine = {
	    &s->queue,         &s->binding,        1,         0,
	    o.timeout_seconds, transport.requests, &s->clock, static_cast<object_call *>(c.calls),
	    nullptr,           status::ok};
	if (!object_engine_valid(s->engine))
		return EINVAL;
	c.device = {&s->queue, &s->engine, transport};
	return 0;
}
int
client_create(daos_handle_t oh, const crt_native_config *config, const char *local,
	      const options &o, cudaStream_t stream, const crt_gpu::bulk_buffer *buffers,
	      unsigned count, client **out, device_client *device)
{
	if (!out || !device)
		return EINVAL;
	*out    = nullptr;
	*device = {};
	if (!config || config->execution != CRT_NATIVE_EXEC_GPU || !local || !stream || !buffers ||
	    !count || count > 64 || !o.lanes || o.lanes > 1024 || !o.queue_depth ||
	    o.queue_depth > 1024 || !o.depth || o.depth > 8192 || !o.timeout_seconds ||
	    o.timeout_seconds > 3600 || !o.clock_lifetime_ns ||
	    o.clock_lifetime_ns > 3600ULL * 1000000000)
		return EINVAL;
	int previous;
	if (cudaGetDevice(&previous) != cudaSuccess)
		return EIO;
	auto *c = new (std::nothrow) client;
	if (!c)
		return ENOMEM;
	c->stream = stream;
	c->gpu    = config->gpu_device;
	int rc    = create_impl(*c, oh, *config, local, o, buffers, count);
	if (rc) {
		if (client_destroy(c))
			*out = c;
	} else {
		*out    = c;
		*device = c->device;
	}
	(void)cudaSetDevice(previous);
	return rc;
}
int
client_destroy(client *c)
{
	if (!c)
		return 0;
	if (!c->state && !c->network && !c->object && !c->slots && !c->lanes && !c->calls) {
		delete c;
		return 0;
	}
	int previous;
	if (cudaGetDevice(&previous) != cudaSuccess || cudaSetDevice(c->gpu) != cudaSuccess)
		return EIO;
	if (cudaStreamQuery(c->stream) == cudaErrorNotReady) {
		(void)cudaSetDevice(previous);
		return EBUSY;
	}
	if (cudaStreamSynchronize(c->stream) != cudaSuccess) {
		(void)cudaSetDevice(previous);
		return EIO;
	}
	int rc = crt_gpu::session_destroy(c->network);
	if (!rc) {
		c->network = nullptr;
		for (auto **p : {&c->slots, &c->lanes, &c->calls, &c->state}) {
			if (*p && cudaFree(*p) != cudaSuccess) {
				rc = EIO;
				break;
			}
			*p = nullptr;
		}
	}
	(void)cudaSetDevice(previous);
	if (rc)
		return rc;
	daos_gpu_object_release(c->object);
	delete c;
	return 0;
}
} // namespace daos_gpu
