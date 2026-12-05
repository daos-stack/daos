/*
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
/* GPU-only namespace requests against a normal CPU DAOS server. */
#include "../namespace.cuh"
#include "../namespace_host.h"
extern "C" {
#include "../../../cart/native/provider.h"
#include <daos.h>
}
#include <cuda_runtime.h>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <initializer_list>
#include <vector>
#include <string>
#include <unistd.h>
using namespace daos_gpu;
struct names {
	char     directory[64];
	unsigned length;
};
__device__ static bool
wait(namespace_device &d, ticket t, result &out)
{
	auto &q = *d.engine->queue;
	for (;;) {
		auto rc = poll(q, t, out);
		if (rc == status::ok)
			return release(q, t) == status::ok;
		if (rc != status::again)
			return false;
		rc = progress(d);
		if (rc != status::ok && rc != status::again)
			return false;
	}
}
__device__ static bool
command(namespace_device &d, opcode op, uint32_t parent, const char *name, unsigned length,
	unsigned mode, result &r)
{
	ticket t{};
	return namespace_request(*d.engine->queue, 0, op, parent, name, length, mode, t) ==
		   status::ok &&
	       wait(d, t, r);
}
__device__ static bool
move(namespace_device &d, uint32_t parent, const char *name, uint32_t length,
     uint32_t destination_parent, const char *destination, uint32_t destination_length,
     bool noreplace, result &r)
{
	ticket t{};
	return namespace_rename(*d.engine->queue, 0, parent, name, length, destination_parent,
				destination, destination_length, noreplace, t) == status::ok &&
	       wait(d, t, r);
}
__device__ static bool
close_handle(namespace_device &d, uint32_t handle)
{
	ticket t{};
	result r{};
	return namespace_close(*d.engine->queue, 0, handle, t) == status::ok && wait(d, t, r) &&
	       r.code == status::ok;
}
__device__ static bool
file_request(namespace_device &d, opcode op, uint32_t file, uint64_t offset, uint64_t length,
	     uint64_t expected)
{
	ticket t{};
	result r{};
	return file_io(*d.engine->queue, 0, op, file, offset, 0, 0, length, t) == status::ok &&
	       wait(d, t, r) && r.code == status::ok && !r.flags && r.bytes == expected;
}
__device__ static bool
file_change(namespace_device &d, uint32_t file, bool resize, uint64_t offset, uint64_t length)
{
	ticket t{};
	result r{};
	auto   rc = resize ? file_resize(*d.engine->queue, 0, file, offset, t)
			   : file_punch(*d.engine->queue, 0, file, offset, length, t);
	return rc == status::ok && wait(d, t, r) && r.code == status::ok && !r.flags;
}
__global__ static void
exercise(namespace_device d, names n, int *out, uint8_t *payload)
{
	if (threadIdx.x || blockIdx.x)
		return;
	result r{};
	if (!command(d, opcode::mkdir, 1u << 16, n.directory, n.length, 0750, r) ||
	    r.code != status::ok) {
		*out = 1;
		return;
	}
	uint32_t directory = uint32_t(r.value);
	if (!command(d, opcode::create, directory, "child", 5, 0600, r) || r.code != status::ok) {
		*out = 2;
		return;
	}
	uint32_t file = uint32_t(r.value);
	if (!close_handle(d, file)) {
		*out = 3;
		return;
	}
	if (!command(d, opcode::lookup, directory, "child", 5, 0, r) || r.code != status::ok) {
		*out = 4;
		return;
	}
	file = uint32_t(r.value);
	for (unsigned i = 0; i < 8192; i++)
		payload[i] = uint8_t(i * 13 + 7);
	if (!file_request(d, opcode::write, file, 13, 8192, 8192)) {
		*out = 8;
		return;
	}
	for (unsigned i = 0; i < 16384; i++)
		payload[i] = 0xa5;
	if (!file_request(d, opcode::read, file, 0, 16384, 8205)) {
		*out = 9;
		return;
	}
	for (unsigned i = 0; i < 16384; i++)
		if (payload[i] != (i < 13 ? 0 : i < 8205 ? uint8_t((i - 13) * 13 + 7) : 0xa5)) {
			*out = 10;
			return;
		}
	if (!file_change(d, file, true, 47, 0) || !file_change(d, file, false, 20, 5)) {
		*out = 11;
		return;
	}
	ticket stat{};
	if (file_control(*d.engine->queue, 0, opcode::stat, file, stat) != status::ok ||
	    !wait(d, stat, r) || r.code != status::ok || r.value != 47) {
		*out = 12;
		return;
	}
	ticket sync{};
	if (file_control(*d.engine->queue, 0, opcode::sync, file, sync) != status::ok ||
	    !wait(d, sync, r) || r.code != status::ok) {
		*out = 13;
		return;
	}
	if (!command(d, opcode::create, directory, "child", 5, 0600, r) ||
	    r.code != status::backend || r.backend_rc != -1004 || r.flags) {
		*out = 5;
		return;
	}
	if (!command(d, opcode::lookup, directory, "missing", 7, 0, r) ||
	    r.code != status::backend || r.backend_rc != -1005 || r.flags) {
		*out = 6;
		return;
	}
	if (!command(d, opcode::mkdir, directory, "empty", 5, 0750, r) || r.code != status::ok) {
		*out = 14;
		return;
	}
	uint32_t empty = uint32_t(r.value);
	ticket   listing{};
	if (namespace_readdir(*d.engine->queue, 0, empty, 0, 0, 2, listing) != status::ok ||
	    !wait(d, listing, r) || r.code != status::ok || r.value || !(r.flags & directory_eof)) {
		*out = 15;
		return;
	}
	unsigned seen = 0;
	bool     eof  = false;
	for (unsigned page = 0; page < 4 && !eof; page++) {
		if (namespace_readdir(*d.engine->queue, 0, directory, 0, 0, 1, listing) !=
			status::ok ||
		    !wait(d, listing, r) || r.code != status::ok || r.value > 1) {
			*out = 16;
			return;
		}
		if (r.value) {
			auto *entry = reinterpret_cast<dg_directory_entry *>(payload);
			if (entry->length != 5 || entry->name[5]) {
				*out = 17;
				return;
			}
			unsigned   which   = 0;
			const char child[] = "child", empty_name[] = "empty";
			bool       a = true, b = true;
			for (unsigned i = 0; i < 5; i++) {
				a &= entry->name[i] == child[i];
				b &= entry->name[i] == empty_name[i];
			}
			if (a)
				which = 1;
			else if (b)
				which = 2;
			if (!which || (seen & which)) {
				*out = 18;
				return;
			}
			seen |= which;
		}
		eof = (r.flags & directory_eof) != 0;
	}
	if (!eof || seen != 3) {
		*out = 19;
		return;
	}
	if (namespace_rewinddir(*d.engine->queue, 0, directory, listing) != status::ok ||
	    !wait(d, listing, r) || r.code != status::ok) {
		*out = 20;
		return;
	}
	if (namespace_readdir(*d.engine->queue, 0, directory, 0, 0, 2, listing) != status::ok ||
	    !wait(d, listing, r) || r.code != status::ok || r.value != 2) {
		*out = 21;
		return;
	}
	if (!command(d, opcode::rmdir, 1u << 16, n.directory, n.length, 0, r) ||
	    r.code != status::not_empty || r.flags) {
		*out = 22;
		return;
	}
	if (!command(d, opcode::unlink, directory, "empty", 5, 0, r) ||
	    r.code != status::is_directory || r.flags) {
		*out = 23;
		return;
	}
	if (!command(d, opcode::rmdir, directory, "child", 5, 0, r) ||
	    r.code != status::not_directory || r.flags) {
		*out = 24;
		return;
	}
	if (!command(d, opcode::create, directory, "remove", 6, 0600, r) || r.code != status::ok) {
		*out = 25;
		return;
	}
	uint32_t removed = uint32_t(r.value);
	for (unsigned i = 0; i < 8192; i++)
		payload[i] = uint8_t(i * 17 + 3);
	if (!file_request(d, opcode::write, removed, 1048576 + 13, 8192, 8192) ||
	    !command(d, opcode::lookup, directory, "remove", 6, 0, r) || r.code != status::ok) {
		*out = 26;
		return;
	}
	uint32_t alias = uint32_t(r.value);
	if (!command(d, opcode::unlink, directory, "remove", 6, 0, r) || r.code != status::ok ||
	    r.flags || !r.epoch) {
		*out = 27;
		return;
	}
	for (uint32_t stale : {removed, alias}) {
		ticket t{};
		if (file_control(*d.engine->queue, 0, opcode::stat, stale, t) != status::ok ||
		    !wait(d, t, r) || r.code != status::stale) {
			*out = 28;
			return;
		}
	}
	if (!command(d, opcode::unlink, directory, "remove", 6, 0, r) ||
	    r.code != status::backend || r.backend_rc != -1005 || r.flags) {
		*out = 29;
		return;
	}
	if (!command(d, opcode::rmdir, directory, "empty", 5, 0, r) || r.code != status::ok ||
	    r.flags) {
		*out = 30;
		return;
	}
	ticket stale_directory{};
	if (namespace_readdir(*d.engine->queue, 0, empty, 0, 0, 1, stale_directory) != status::ok ||
	    !wait(d, stale_directory, r) || r.code != status::stale) {
		*out = 31;
		return;
	}
	if (!command(d, opcode::lookup, directory, "empty", 5, 0, r) || r.code != status::backend ||
	    r.backend_rc != -1005 || r.flags) {
		*out = 32;
		return;
	}
	if (!move(d, directory, "child", 5, directory, "renamed", 7, false, r) ||
	    r.code != status::ok || r.flags || !file_request(d, opcode::read, file, 0, 47, 47)) {
		*out = 33;
		return;
	}
	if (!command(d, opcode::lookup, directory, "child", 5, 0, r) || r.code != status::backend ||
	    r.backend_rc != -1005) {
		*out = 34;
		return;
	}
	if (!move(d, directory, "renamed", 7, directory, "child", 5, false, r) ||
	    r.code != status::ok) {
		*out = 35;
		return;
	}
	if (!command(d, opcode::mkdir, directory, "move-dir", 8, 0750, r) || r.code != status::ok) {
		*out = 36;
		return;
	}
	uint32_t other = uint32_t(r.value);
	if (!move(d, directory, "move-dir", 8, directory, "moved-dir", 9, false, r) ||
	    r.code != status::ok || !move(d, directory, "child", 5, other, "moved", 5, true, r) ||
	    r.code != status::ok || !move(d, other, "moved", 5, directory, "child", 5, true, r) ||
	    r.code != status::ok || !command(d, opcode::rmdir, directory, "moved-dir", 9, 0, r) ||
	    r.code != status::ok) {
		*out = 37;
		return;
	}
	if (!command(d, opcode::create, directory, "clobber", 7, 0600, r) || r.code != status::ok) {
		*out = 38;
		return;
	}
	uint32_t old_destination = uint32_t(r.value);
	if (!move(d, directory, "child", 5, directory, "clobber", 7, true, r) ||
	    r.code != status::backend || r.backend_rc != -1004 || r.flags ||
	    !move(d, directory, "child", 5, directory, "clobber", 7, false, r) ||
	    r.code != status::ok) {
		*out = 39;
		return;
	}
	ticket stale_target{};
	if (file_control(*d.engine->queue, 0, opcode::stat, old_destination, stale_target) !=
		status::ok ||
	    !wait(d, stale_target, r) || r.code != status::stale ||
	    !move(d, directory, "clobber", 7, directory, "child", 5, false, r) ||
	    r.code != status::ok) {
		*out = 40;
		return;
	}
	if (!close_handle(d, file) || !close_handle(d, directory)) {
		*out = 7;
		return;
	}
	*out = 0;
}
__global__ static void
exercise_xattrs(namespace_device d, names n, int *out)
{
	if (threadIdx.x || blockIdx.x)
		return;
	result r{};
	if (!command(d, opcode::lookup, 1u << 16, n.directory, n.length, 0, r) ||
	    r.code != status::ok) {
		*out = 41;
		return;
	}
	uint32_t directory = uint32_t(r.value);
	if (!command(d, opcode::lookup, directory, "child", 5, 0, r) || r.code != status::ok) {
		*out = 42;
		return;
	}
	uint32_t source = uint32_t(r.value);
	if (!command(d, opcode::lookup, directory, "xattr-target", 12, 0, r) ||
	    r.code != status::ok) {
		*out = 43;
		return;
	}
	uint32_t old = uint32_t(r.value);
	if (!move(d, directory, "child", 5, directory, "xattr-target", 12, false, r) ||
	    r.code != status::ok || r.flags || !file_request(d, opcode::read, source, 0, 47, 47)) {
		*out = 44;
		return;
	}
	ticket stale{};
	if (file_control(*d.engine->queue, 0, opcode::stat, old, stale) != status::ok ||
	    !wait(d, stale, r) || r.code != status::stale || !close_handle(d, source) ||
	    !close_handle(d, directory)) {
		*out = 45;
		return;
	}
	*out = 0;
}
static int
seed_xattrs(dfs_t *dfs, const names &n)
{
	dfs_obj_t *dir = nullptr, *source = nullptr, *target = nullptr;
	int        rc = dfs_open(dfs, nullptr, n.directory, S_IFDIR, O_RDONLY, 0, 0, nullptr, &dir);
	if (!rc)
		rc = dfs_open(dfs, dir, "child", S_IFREG, O_RDWR, 0, 0, nullptr, &source);
	if (!rc)
		rc = dfs_open(dfs, dir, "xattr-target", S_IFREG | 0600, O_CREAT | O_EXCL | O_RDWR,
			      0, 0, nullptr, &target);
	std::vector<uint8_t> binary(4096);
	for (unsigned i = 0; i < binary.size(); i++)
		binary[i] = uint8_t(i * 17 + 3);
	std::string   long_name(255, 'n');
	const uint8_t short_value[3] = {0, 255, 1};
	if (!rc)
		rc = dfs_setxattr(dfs, source, "binary", binary.data(), binary.size(), 0);
	if (!rc)
		rc = dfs_setxattr(dfs, source, "empty", nullptr, 0, 0);
	if (!rc)
		rc = dfs_setxattr(dfs, source, long_name.c_str(), short_value, 3, 0);
	if (!rc)
		rc = dfs_setxattr(dfs, target, "obsolete", short_value, 3, 0);
	for (auto *obj : {target, source, dir})
		if (obj) {
			int end = dfs_release(obj);
			if (!rc)
				rc = end;
		}
	return rc;
}
static int
verify_xattrs(dfs_t *dfs, dfs_obj_t *file)
{
	std::vector<uint8_t> binary(4096);
	daos_size_t          size = binary.size();
	int                  rc   = dfs_getxattr(dfs, file, "binary", binary.data(), &size);
	if (!rc && size != binary.size())
		rc = EIO;
	for (unsigned i = 0; !rc && i < size; i++)
		if (binary[i] != uint8_t(i * 17 + 3))
			rc = EIO;
	size = 0;
	if (!rc)
		rc = dfs_getxattr(dfs, file, "empty", nullptr, &size);
	if (!rc && size)
		rc = EIO;
	std::string long_name(255, 'n');
	uint8_t     short_value[3]{};
	size = 3;
	if (!rc)
		rc = dfs_getxattr(dfs, file, long_name.c_str(), short_value, &size);
	if (!rc && (size != 3 || short_value[0] || short_value[1] != 255 || short_value[2] != 1))
		rc = EIO;
	size = 0;
	if (!rc && dfs_getxattr(dfs, file, "obsolete", nullptr, &size) != ENODATA)
		rc = EIO;
	return rc;
}
int
main(int argc, char **argv)
{
	if (argc != 5) {
		fprintf(stderr, "usage: %s POOL POSIX_CONTAINER IFACE LOCAL_IPV4\n", argv[0]);
		return 2;
	}
	daos_handle_t     poh = DAOS_HDL_INVAL, coh = DAOS_HDL_INVAL;
	dfs_t            *dfs = nullptr;
	dfs_obj_t        *dir = nullptr, *file = nullptr;
	namespace_client *owner = nullptr;
	namespace_device  gpu{};
	crt_native_config config{};
	char             *device      = nullptr;
	cudaStream_t      stream      = nullptr;
	int              *result      = nullptr;
	uint8_t          *payload     = nullptr;
	int               rc          = daos_init();
	bool              initialized = !rc;
	if (!rc)
		rc = daos_pool_connect(argv[1], nullptr, DAOS_PC_RW, &poh, nullptr, nullptr);
	if (!rc)
		rc = daos_cont_open(poh, argv[2], DAOS_COO_RW, &coh, nullptr, nullptr);
	if (!rc)
		rc = dfs_mount(poh, coh, O_RDWR, &dfs);
	auto *provider = crt_native_provider_find("doca+rc");
	if (!rc && !provider)
		rc = ENOTSUP;
	if (!rc)
		rc = provider->configure(argv[3], argv[4], nullptr, &config, &device);
	config.execution  = CRT_NATIVE_EXEC_GPU;
	config.gpu_device = 0;
	if (!rc &&
	    (cudaSetDevice(0) != cudaSuccess ||
	     cudaStreamCreateWithFlags(&stream, cudaStreamNonBlocking) != cudaSuccess ||
	     cudaMalloc(reinterpret_cast<void **>(&payload), 16384) != cudaSuccess ||
	     cudaMallocManaged(reinterpret_cast<void **>(&result), sizeof(*result)) != cudaSuccess))
		rc = EIO;
	if (!rc) {
		crt_gpu::bulk_buffer registered{payload, 16384, 3};
		rc = namespace_client_create(dfs, &config, argv[4], options{}, stream, 16, 1024,
					     &owner, &gpu, &registered, 1);
	}
	names n{};
	snprintf(n.directory, sizeof(n.directory), "gpu-namespace-%ld", long(getpid()));
	n.length = unsigned(strlen(n.directory));
	if (!rc) {
		*result = -1;
		exercise<<<1, 1, 0, stream>>>(gpu, n, result, payload);
		if (cudaGetLastError() != cudaSuccess ||
		    cudaStreamSynchronize(stream) != cudaSuccess || *result) {
			fprintf(stderr, "namespace GPU phase failed at stage %d\n", *result);
			rc = EIO;
		}
	}
	// CPU fixture preparation runs only while the GPU stream is idle.
	if (!rc)
		rc = seed_xattrs(dfs, n);
	if (!rc) {
		*result = -1;
		exercise_xattrs<<<1, 1, 0, stream>>>(gpu, n, result);
		if (cudaGetLastError() != cudaSuccess ||
		    cudaStreamSynchronize(stream) != cudaSuccess || *result) {
			fprintf(stderr, "GPU xattr rename failed at stage %d\n", *result);
			rc = EIO;
		}
	}
	int cleanup = namespace_client_destroy(owner);
	if (cleanup) {
		fprintf(stderr,
			"namespace QP revocation failed: %d; retaining resources until exit\n",
			cleanup);
		return 1;
	}
	// CPU verification begins only after the GPU stream and sessions stop.
	if (!rc)
		rc = dfs_open(dfs, nullptr, n.directory, S_IFDIR, O_RDONLY, 0, 0, nullptr, &dir);
	if (!rc)
		rc = dfs_open(dfs, dir, "xattr-target", S_IFREG, O_RDONLY, 0, 0, nullptr, &file);
	daos_size_t size = 0;
	if (!rc)
		rc = dfs_get_size(dfs, file, &size);
	if (!rc && size != 47)
		rc = EIO;
	uint8_t     bytes[64]{};
	d_iov_t     iov;
	d_sg_list_t sgl{};
	d_iov_set(&iov, bytes, sizeof(bytes));
	sgl.sg_nr       = 1;
	sgl.sg_iovs     = &iov;
	daos_size_t got = 0;
	if (!rc)
		rc = dfs_read(dfs, file, &sgl, 0, &got, nullptr);
	if (!rc && got != 47)
		rc = EIO;
	for (unsigned i = 0; !rc && i < got; i++) {
		uint8_t expected = i < 13 || (i >= 20 && i < 25) ? 0 : uint8_t((i - 13) * 13 + 7);
		if (bytes[i] != expected)
			rc = EIO;
	}
	if (!rc)
		rc = verify_xattrs(dfs, file);
	for (const char *name :
	     {"child", "empty", "remove", "renamed", "move-dir", "moved-dir", "clobber"})
		if (!rc) {
			dfs_obj_t *missing = nullptr;
			int check = dfs_open(dfs, dir, name, 0, O_RDONLY, 0, 0, nullptr, &missing);
			if (missing)
				dfs_release(missing);
			if (check != ENOENT)
				rc = EIO;
		}
	if (file)
		dfs_release(file);
	if (dir)
		dfs_release(dir);
	if (dfs) {
		if (!rc) {
			cleanup = dfs_remove(dfs, nullptr, n.directory, true, nullptr);
			if (!rc)
				rc = cleanup;
		} else {
			fprintf(stderr,
				"test namespace, if created, retained as %s for inspection\n",
				n.directory);
		}
		cleanup = dfs_umount(dfs);
		if (!rc)
			rc = cleanup;
	}
	if (daos_handle_is_valid(coh)) {
		cleanup = daos_cont_close(coh, nullptr);
		if (!rc)
			rc = cleanup;
	}
	if (daos_handle_is_valid(poh)) {
		cleanup = daos_pool_disconnect(poh, nullptr);
		if (!rc)
			rc = cleanup;
	}
	if (initialized) {
		cleanup = daos_fini();
		if (!rc)
			rc = cleanup;
	}
	if (payload)
		cudaFree(payload);
	if (result)
		cudaFree(result);
	if (stream)
		cudaStreamDestroy(stream);
	free(device);
	if (rc)
		fprintf(stderr, "GPU namespace smoke failed: %d\n", rc);
	else
		puts("GPU namespace, rename with xattrs and file I/O with CPU DFS "
		     "verification "
		     "passed");
	return rc ? 1 : 0;
}
