/*
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "namespace.cuh"
#include "namespace_host.h"
#include <cerrno>
#include <cstring>
#include <new>
#include <initializer_list>
namespace daos_gpu
{
struct namespace_state {
	namespace_engine    engine{};
	directory_state     directory{};
	dg_directory_plan   directory_plan{};
	namespace_removal   removal{};
	dg_namespace_plan   xattr_plan{};
	namespace_renaming  renaming{};
	dg_transaction_plan transaction_plan{};
	namespace_route     routes[DG_LAYOUT_TARGETS]{};
	object_engine       object{};
	dg_clock            clock{};
	dg_layout_map       map{};
	slot                child_slot{};
	lane                child_lane{};
	context             child_queue{};
	context             queue{};
};
struct namespace_client {
	int                      gpu    = 0;
	cudaStream_t             stream = nullptr;
	daos_handle_t            root   = DAOS_HDL_INVAL;
	namespace_state         *state  = nullptr;
	crt_gpu::session        *sessions[DG_LAYOUT_TARGETS]{};
	crt_gpu::session_device *devices        = nullptr;
	dg_namespace_plan       *templates      = nullptr;
	dg_akey_plan            *akey_templates = nullptr;
	namespace_handle        *handles        = nullptr;
	namespace_files         *files          = nullptr;
	dg_file_plan            *file_plan      = nullptr;
	slot                    *slots          = nullptr;
	lane                    *lanes          = nullptr;
	object_call             *calls          = nullptr;
	void                    *buffer         = nullptr;
};
int
namespace_client_destroy(namespace_client *c)
{
	if (!c)
		return 0;
	int previous;
	if (cudaGetDevice(&previous) != cudaSuccess || cudaSetDevice(c->gpu) != cudaSuccess)
		return EIO;
	int  rc   = 0;
	auto live = cudaStreamQuery(c->stream);
	if (live != cudaSuccess)
		rc = live == cudaErrorNotReady ? EBUSY : EIO;
	for (unsigned i = 0; !rc && i < DG_LAYOUT_TARGETS; i++)
		if (c->sessions[i]) {
			rc = crt_gpu::session_destroy(c->sessions[i]);
			if (!rc)
				c->sessions[i] = nullptr;
		}
	// Every QP is revoked before the shared inode buffer or any metadata dies.
	if (!rc) {
		void **allocations[] = {reinterpret_cast<void **>(&c->devices),
					reinterpret_cast<void **>(&c->templates),
					reinterpret_cast<void **>(&c->akey_templates),
					reinterpret_cast<void **>(&c->files),
					reinterpret_cast<void **>(&c->file_plan),
					reinterpret_cast<void **>(&c->handles),
					reinterpret_cast<void **>(&c->slots),
					reinterpret_cast<void **>(&c->lanes),
					reinterpret_cast<void **>(&c->calls),
					&c->buffer,
					reinterpret_cast<void **>(&c->state)};
		for (auto p : allocations)
			if (*p) {
				if (cudaFree(*p) != cudaSuccess) {
					rc = EIO;
					break;
				}
				*p = nullptr;
			}
	}
	if (!rc && daos_handle_is_valid(c->root)) {
		rc = daos_obj_close(c->root, nullptr);
		if (!rc)
			c->root = DAOS_HDL_INVAL;
	}
	(void)cudaSetDevice(previous);
	if (!rc)
		delete c;
	return rc;
}
static int
namespace_setup(namespace_client &c, dfs_t *dfs, const crt_native_config &config, const char *local,
		const options &o, uint32_t handles, uint32_t oid_count,
		const crt_gpu::bulk_buffer *buffers, unsigned count)
{
	auto managed = [](void **p, size_t bytes) {
		return cudaMallocManaged(p, bytes) == cudaSuccess;
	};
	if (!managed(reinterpret_cast<void **>(&c.state), sizeof(namespace_state)))
		return ENOMEM;
	new (c.state) namespace_state{};
	auto              &s = *c.state;
	dg_namespace_mount mount{};
	int                rc = daos_gpu_dfs_namespace_open(dfs, &c.root, &mount);
	if (!rc)
		rc = daos_gpu_layout_export(c.root, &s.map);
	if (rc)
		return rc;
	rc = daos_gpu_directory_plan(c.root, &s.directory_plan);
	if (rc)
		return rc;
	if (!directory_plan_valid(s.directory_plan) || s.directory_plan.version != s.map.version)
		return ENOTSUP;
	rc = daos_gpu_transaction_plan(c.root, &s.transaction_plan);
	if (rc)
		return rc;
	if (s.transaction_plan.version != s.map.version)
		return EAGAIN;
	rc = daos_gpu_xattr_plan(c.root, &s.xattr_plan);
	if (rc)
		return rc;
	if (s.xattr_plan.binding.fetch.map_version != s.map.version)
		return EAGAIN;
	if (mount.writable) {
		// Explicit defaults are resolved to the existing DFS class hints.
		rc = daos_gpu_dfs_oid_reserve(dfs, oid_count, mount.root_object_class,
					      mount.root_object_class, &s.engine.allocator.lease);
		if (rc)
			return rc;
		uint32_t layout[DG_LAYOUT_TARGETS]{}, count = 0;
		for (auto hi :
		     {s.engine.allocator.lease.file_hi, s.engine.allocator.lease.directory_hi})
			if (layout_place(s.map, {s.engine.allocator.lease.lo, hi | 1},
					 s.map.version, layout, DG_LAYOUT_TARGETS,
					 count) != status::ok)
				return ENOTSUP;
	}
	if (!managed(reinterpret_cast<void **>(&c.files), sizeof(namespace_files)) ||
	    !managed(reinterpret_cast<void **>(&c.file_plan), sizeof(dg_file_plan)))
		return ENOMEM;
	new (c.files) namespace_files{};
	c.files->queue = {&c.files->request_slot, &c.files->request_lane, 1, 1, {1}};
	rc             = daos_gpu_file_plan(c.root, c.file_plan);
	if (rc)
		return rc;
	if (c.file_plan->binding.fetch.map_version != s.map.version)
		return EAGAIN;
	size_t private_size = mount.writable ? DG_XATTR_BUFFER_SIZE : namespace_inode_size;
	if (!managed(reinterpret_cast<void **>(&c.akey_templates),
		     255 * sizeof(*c.akey_templates)) ||
	    !managed(reinterpret_cast<void **>(&c.templates), 255 * sizeof(*c.templates)) ||
	    !managed(reinterpret_cast<void **>(&c.devices),
		     s.map.target_count * sizeof(*c.devices)) ||
	    !managed(reinterpret_cast<void **>(&c.handles), handles * sizeof(*c.handles)) ||
	    !managed(reinterpret_cast<void **>(&c.slots),
		     size_t(o.lanes) * o.queue_depth * sizeof(slot)) ||
	    !managed(reinterpret_cast<void **>(&c.lanes), o.lanes * sizeof(lane)) ||
	    !managed(reinterpret_cast<void **>(&c.calls), o.depth * sizeof(object_call)) ||
	    cudaMalloc(&c.buffer, private_size) != cudaSuccess)
		return ENOMEM;
	memset(c.devices, 0, s.map.target_count * sizeof(*c.devices));
	memset(c.slots, 0, size_t(o.lanes) * o.queue_depth * sizeof(slot));
	memset(c.lanes, 0, o.lanes * sizeof(lane));
	memset(c.calls, 0, o.depth * sizeof(object_call));
	for (uint32_t i = 0; i < handles; i++)
		new (&c.handles[i]) namespace_handle{};
	for (unsigned i = 0; i < 255; i++) {
		rc = daos_gpu_namespace_plan(c.root, i + 1, &c.templates[i]);
		if (rc)
			return rc;
		if (c.templates[i].binding.fetch.map_version != s.map.version)
			return EAGAIN;
		rc = daos_gpu_akey_plan(c.root, i + 1, &c.akey_templates[i]);
		if (rc)
			return rc;
		if (!akey_plan_valid(c.akey_templates[i]) ||
		    c.akey_templates[i].request.version != s.map.version)
			return EAGAIN;
	}
	crt_gpu::bulk_buffer registered[64];
	for (unsigned i = 0; i < count; i++)
		registered[i] = buffers[i];
	registered[count]   = {c.buffer, private_size, 3};
	uint32_t frame_size = 4096;
	if (mount.writable)
		while (frame_size < rename_frame_bound(s.map.target_count, o.rename_xattr_budget))
			frame_size *= 2;
	for (unsigned i = 0; i < s.map.target_count; i++) {
		rc = crt_gpu::session_create(&config, local, s.map.targets[i].uri, o.depth,
					     frame_size, o.timeout_seconds * 1000, c.stream,
					     registered, count + 1, &c.sessions[i], &c.devices[i]);
		if (rc)
			return rc;
		if (mount.writable &&
		    c.devices[i].requests->frame_size <
			rename_frame_bound(s.map.target_count, o.rename_xattr_budget))
			return EMSGSIZE;
	}
	daos_gpu_clock_seed(&s.clock);
	s.clock.max_age_ns = o.clock_lifetime_ns;
	s.clock.hlc        = daos_gpu_clock_read();
	// Setup-only timer seed is written by a kernel ordered before user kernels.
	s.child_queue = {&s.child_slot, &s.child_lane, 1, 1, {1}};
	s.queue       = {c.slots, c.lanes, o.lanes, o.queue_depth, {1}};
	s.object      = {&s.child_queue,        nullptr,  1,       0,       o.timeout_seconds,
			 c.devices[0].requests, &s.clock, c.calls, nullptr, status::ok};
	auto &e       = s.engine;
	e.removal     = &s.removal;
	e.renaming    = &s.renaming;
	e.xattr_plan  = &s.xattr_plan;
	s.renaming.value_budget = o.rename_xattr_budget;
	e.akey_templates        = c.akey_templates;
	e.transaction_plan      = &s.transaction_plan;
	e.directory             = &s.directory;
	e.directory_plan        = &s.directory_plan;
	e.queue                 = &s.queue;
	e.object                = &s.object;
	e.map                   = &s.map;
	e.templates             = c.templates;
	for (unsigned i = 0; i < s.map.target_count; i++)
		s.routes[i].requests = c.devices[i].requests;
	e.sessions              = s.routes;
	e.handles               = c.handles;
	e.handle_count          = handles;
	e.uid                   = mount.uid;
	e.gid                   = mount.gid;
	e.chunk_size            = mount.chunk_size;
	e.buffer                = count;
	e.files                 = c.files;
	e.file_plan             = c.file_plan;
	e.writable              = mount.writable;
	auto &root              = c.handles[0];
	root.occupied           = true;
	root.inode.oid          = mount.root;
	root.inode.mode         = mount.root_mode;
	root.inode.object_class = mount.root_object_class;
	root.inode.uid          = mount.root_uid;
	root.inode.gid          = mount.root_gid;
	root.inode.chunk_size   = mount.chunk_size;
	return 0;
}
__global__ static void
namespace_clock(namespace_state *s)
{
	if (!threadIdx.x && !blockIdx.x)
		s->clock.timer_ns = timer_ns();
}
int
namespace_client_create(dfs_t *dfs, const crt_native_config *config, const char *local,
			const options &o, cudaStream_t stream, uint32_t handles, uint32_t oid_count,
			namespace_client **out, namespace_device *device,
			const crt_gpu::bulk_buffer *buffers, unsigned count)
{
	if (!out || !device)
		return EINVAL;
	*out    = nullptr;
	*device = {};
	if (!dfs || !config || config->execution != CRT_NATIVE_EXEC_GPU || !local || !stream ||
	    count > 63 || (count && !buffers) || handles < 2 || handles > 65535 || !oid_count ||
	    !o.depth || o.depth > 8192 || !o.lanes || o.lanes > 1024 || !o.queue_depth ||
	    o.queue_depth > 1024 || !o.timeout_seconds || o.timeout_seconds > 3600 ||
	    o.rename_xattr_budget > DG_XATTR_VALUE || !o.clock_lifetime_ns ||
	    o.clock_lifetime_ns > 3600ULL * 1000000000)
		return EINVAL;
	int previous;
	if (cudaGetDevice(&previous) != cudaSuccess)
		return EIO;
	if (cudaSetDevice(config->gpu_device) != cudaSuccess ||
	    cudaStreamQuery(stream) != cudaSuccess) {
		(void)cudaSetDevice(previous);
		return EINVAL;
	}
	auto *c = new (std::nothrow) namespace_client;
	if (!c) {
		(void)cudaSetDevice(previous);
		return ENOMEM;
	}
	c->gpu    = config->gpu_device;
	c->stream = stream;
	int rc    = namespace_setup(*c, dfs, *config, local, o, handles, oid_count, buffers, count);
	if (!rc) {
		namespace_clock<<<1, 1, 0, stream>>>(c->state);
		if (cudaGetLastError() != cudaSuccess ||
		    cudaStreamSynchronize(stream) != cudaSuccess)
			rc = EIO;
	}
	if (rc) {
		if (namespace_client_destroy(c))
			*out = c;
	} else {
		*out    = c;
		*device = {&c->state->engine, c->devices, c->state->map.target_count};
	}
	(void)cudaSetDevice(previous);
	return rc;
}
} // namespace daos_gpu
