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
#include <daos_obj.h>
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
	daos_handle_t     own_object = DAOS_HDL_INVAL;
	void             *file_slots = nullptr, *file_lanes = nullptr;
	void    *route_devices = nullptr, *route_engines = nullptr, *route_queries = nullptr;
	client  *children[DG_MAX_SHARDS]{};
	uint32_t child_count    = 0;
	void    *control_buffer = nullptr;
};
struct setup_state {
	context           queue;
	dg_object_binding binding;
	dg_clock          clock;
	object_engine     engine;
	uint64_t          gpu_timer;
	dg_query_plan     query;
	context           file_queue;
	dfs_engine        files;
	object_router     router;
};
__global__ static void
capture_timer(uint64_t *out)
{
	if (!threadIdx.x && !blockIdx.x)
		*out = timer_ns();
}
static int
create_impl(client &c, daos_handle_t oh, const crt_native_config &config, const char *local,
	    const options &o, const crt_gpu::bulk_buffer *buffers, unsigned count, uint64_t chunk,
	    uint32_t readable, uint32_t writable, uint32_t route_index, uint32_t route_count)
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
	auto *s  = new (c.state) setup_state{};
	int   rc = daos_gpu_route_prepare(oh, o.dkey_length, o.akey_length, chunk != 0, route_index,
					  route_count, &c.object, &s->binding, &s->query);
	if (rc)
		return rc;
	crt_gpu::session_device transport{};
	rc = crt_gpu::session_create(&config, local, s->binding.uri, o.depth, 4096,
				     o.timeout_seconds * 1000, c.stream, buffers, count, &c.network,
				     &transport);
	if (rc)
		return rc;
	if (cudaMallocManaged(&c.slots, size_t((chunk || route_count > 1) ? 1 : o.lanes) *
					    o.queue_depth * sizeof(slot)) != cudaSuccess ||
	    cudaMallocManaged(&c.lanes, ((chunk || route_count > 1) ? 1 : o.lanes) *
					    sizeof(lane)) != cudaSuccess ||
	    cudaMallocManaged(&c.calls, transport.requests->depth * sizeof(object_call)) !=
		cudaSuccess)
		return ENOMEM;
	memset(c.slots, 0,
	       size_t((chunk || route_count > 1) ? 1 : o.lanes) * o.queue_depth * sizeof(slot));
	memset(c.lanes, 0, ((chunk || route_count > 1) ? 1 : o.lanes) * sizeof(lane));
	memset(c.calls, 0, transport.requests->depth * sizeof(object_call));
	s->queue = {static_cast<slot *>(c.slots),
		    static_cast<lane *>(c.lanes),
		    (chunk || route_count > 1) ? 1u : o.lanes,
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
	if (chunk) {
		if (cudaMallocManaged(&c.file_slots, size_t(o.lanes) * o.queue_depth *
							 sizeof(slot)) != cudaSuccess ||
		    cudaMallocManaged(&c.file_lanes, o.lanes * sizeof(lane)) != cudaSuccess)
			return ENOMEM;
		memset(c.file_slots, 0, size_t(o.lanes) * o.queue_depth * sizeof(slot));
		memset(c.file_lanes, 0, o.lanes * sizeof(lane));
		s->file_queue           = {static_cast<slot *>(c.file_slots),
					   static_cast<lane *>(c.file_lanes),
					   o.lanes,
					   o.queue_depth,
					   {1}};
		s->files.queue          = &s->file_queue;
		s->files.objects        = &s->engine;
		s->files.query          = &s->query;
		s->files.chunk_size     = chunk;
		s->files.readable       = readable;
		s->files.writable       = writable;
		s->files.scratch_buffer = count - 1;
		if (!dfs_valid(s->files))
			return EINVAL;
		c.device.requests = &s->file_queue;
		c.device.files    = &s->files;
	}
	return 0;
}
static int
create_client(daos_handle_t oh, const crt_native_config *config, const char *local,
	      const options &o, cudaStream_t stream, const crt_gpu::bulk_buffer *buffers,
	      unsigned count, client **out, device_client *device, dfs_t *dfs, dfs_obj_t *file)
{
	if (!out || !device)
		return EINVAL;
	*out    = nullptr;
	*device = {};
	if (!config || config->execution != CRT_NATIVE_EXEC_GPU || !local || !stream ||
	    (count && !buffers) || (!dfs && !count) || count > 64 || !o.lanes || o.lanes > 1024 ||
	    !o.queue_depth || o.queue_depth > 1024 || !o.depth || o.depth > 8192 ||
	    !o.timeout_seconds || o.timeout_seconds > 3600 || !o.clock_lifetime_ns ||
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
	if (cudaSetDevice(c->gpu) != cudaSuccess || cudaStreamQuery(stream) != cudaSuccess) {
		delete c;
		(void)cudaSetDevice(previous);
		return EINVAL;
	}
	uint64_t chunk    = 0;
	uint32_t readable = 0, writable = 0;
	int      rc = 0;
	if (dfs) {
		rc = daos_gpu_dfs_open(dfs, file, &c->own_object, &chunk, &readable, &writable);
		oh = c->own_object;
	}
	crt_gpu::bulk_buffer        registered[64];
	const crt_gpu::bulk_buffer *wire_buffers = buffers;
	unsigned                    wire_count   = count;
	if (!rc && dfs) {
		if (count >= 64)
			rc = EINVAL;
		else if (cudaSetDevice(c->gpu) != cudaSuccess ||
			 cudaMalloc(&c->control_buffer, 1) != cudaSuccess)
			rc = ENOMEM;
		else {
			for (unsigned i = 0; i < count; i++)
				registered[i] = buffers[i];
			registered[count] = {c->control_buffer, 1, 3};
			wire_buffers      = registered;
			wire_count        = count + 1;
		}
	}
	uint32_t routes = 0;
	if (!rc)
		rc = daos_gpu_layout_count(oh, chunk != 0, &routes);
	for (uint32_t i = 0; !rc && i < routes; i++) {
		client *part = c;
		if (i) {
			part = new (std::nothrow) client;
			if (!part) {
				rc = ENOMEM;
				break;
			}
			part->gpu                     = c->gpu;
			part->stream                  = stream;
			c->children[c->child_count++] = part;
		}
		rc = create_impl(*part, oh, *config, local, o, wire_buffers, wire_count, chunk,
				 readable, writable, i, routes);
		if (!rc && i &&
		    static_cast<setup_state *>(part->state)->binding.fetch.map_version !=
			static_cast<setup_state *>(c->state)->binding.fetch.map_version)
			rc = EAGAIN;
	}
	if (!rc && routes > 1) {
		if (cudaMallocManaged(&c->route_devices,
				      routes * sizeof(crt_gpu::session_device)) != cudaSuccess ||
		    cudaMallocManaged(&c->route_engines, routes * sizeof(object_engine *)) !=
			cudaSuccess ||
		    cudaMallocManaged(&c->route_queries, routes * sizeof(dg_query_plan)) !=
			cudaSuccess)
			rc = ENOMEM;
		else {
			auto  *devices = static_cast<crt_gpu::session_device *>(c->route_devices);
			auto **engines = static_cast<object_engine **>(c->route_engines);
			auto  *queries = static_cast<dg_query_plan *>(c->route_queries);
			for (uint32_t i = 0; i < routes; i++) {
				auto *part = i ? c->children[i - 1] : c;
				devices[i] = part->device.transport;
				engines[i] = part->device.objects;
				queries[i] = static_cast<setup_state *>(part->state)->query;
			}
			auto *s               = static_cast<setup_state *>(c->state);
			c->device.routes      = devices;
			c->device.route_count = routes;
			if (chunk) {
				s->files.shards      = engines;
				s->files.queries     = queries;
				s->files.shard_count = routes;
				if (!dfs_valid(s->files))
					rc = EINVAL;
			} else {
				if (cudaMallocManaged(&c->file_slots,
						      size_t(o.lanes) * o.queue_depth *
							  sizeof(slot)) != cudaSuccess ||
				    cudaMallocManaged(&c->file_lanes, o.lanes * sizeof(lane)) !=
					cudaSuccess)
					rc = ENOMEM;
				else {
					memset(c->file_slots, 0,
					       size_t(o.lanes) * o.queue_depth * sizeof(slot));
					memset(c->file_lanes, 0, o.lanes * sizeof(lane));
					s->file_queue      = {static_cast<slot *>(c->file_slots),
							      static_cast<lane *>(c->file_lanes),
							      o.lanes,
							      o.queue_depth,
							      {1}};
					s->router          = {&s->file_queue, engines, routes, 0,
							      nullptr,        {},      0};
					c->device.requests = &s->file_queue;
					c->device.router   = &s->router;
				}
			}
		}
	}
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
	if (!c->state && !c->network && !c->object && !c->slots && !c->lanes && !c->calls &&
	    !daos_handle_is_valid(c->own_object) && !c->control_buffer) {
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
	for (uint32_t i = 0; i < c->child_count; i++) {
		auto *&part = c->children[i];
		int    rc   = client_destroy(part);
		if (rc) {
			(void)cudaSetDevice(previous);
			return rc;
		}
		part = nullptr;
	}
	int rc = crt_gpu::session_destroy(c->network);
	if (!rc) {
		c->network = nullptr;
		for (auto **p :
		     {&c->control_buffer, &c->route_devices, &c->route_engines, &c->route_queries,
		      &c->file_slots, &c->file_lanes, &c->slots, &c->lanes, &c->calls, &c->state}) {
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
	c->object = nullptr;
	if (daos_handle_is_valid(c->own_object)) {
		rc = daos_obj_close(c->own_object, nullptr);
		if (rc)
			return rc;
		c->own_object = DAOS_HDL_INVAL;
	}
	delete c;
	return 0;
}

int
client_create(daos_handle_t oh, const crt_native_config *config, const char *local,
	      const options &o, cudaStream_t stream, const crt_gpu::bulk_buffer *buffers,
	      unsigned count, client **out, device_client *device)
{
	return create_client(oh, config, local, o, stream, buffers, count, out, device, nullptr,
			     nullptr);
}
int
dfs_client_create(dfs_t *dfs, dfs_obj_t *file, const crt_native_config *config, const char *local,
		  const options &o, cudaStream_t stream, const crt_gpu::bulk_buffer *buffers,
		  unsigned count, client **out, device_client *device)
{
	if (!out || !device)
		return EINVAL;
	*out    = nullptr;
	*device = {};
	if (!dfs || !file)
		return EINVAL;
	return create_client(DAOS_HDL_INVAL, config, local, o, stream, buffers, count, out, device,
			     dfs, file);
}
} // namespace daos_gpu
