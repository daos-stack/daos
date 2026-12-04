/*
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
/* Real DFS interoperability: GPU steady-state I/O, CPU setup and verification. */
#include "../client.cuh"
#include "../client_host.h"
extern "C" {
#include "../../../cart/native/provider.h"
#include <daos.h>
}
#include <cuda_runtime.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#include <fcntl.h>
#include <unistd.h>
using namespace daos_gpu;
static constexpr unsigned chunk = 4096, write_offset = chunk - 17, write_length = chunk + 113;
static constexpr unsigned file_size = write_offset + write_length, capacity = chunk * 4;
__host__ __device__ static uint8_t
expected(unsigned i)
{
	return i < 31 ? 0x41 : i < write_offset ? 0 : uint8_t((i - write_offset) * 13 + 7);
}
__device__ static bool
io(device_client &c, opcode op, uint64_t offset, uint64_t length, uint64_t expected_bytes)
{
	ticket t{};
	if (file_io(*c.requests, 0, op, 0, offset, 0, 0, length, t) != status::ok)
		return false;
	result r{};
	for (;;) {
		auto rc = poll(*c.requests, t, r);
		if (rc == status::ok)
			break;
		if (rc != status::again)
			return false;
		rc = progress(c);
		if (rc != status::ok && rc != status::again)
			return false;
	}
	return r.code == status::ok && !r.backend_rc && !r.flags && r.bytes == expected_bytes &&
	       release(*c.requests, t) == status::ok;
}
__device__ static bool
control(device_client &c, opcode op, uint64_t size)
{
	ticket t{};
	if (file_control(*c.requests, 0, op, 0, t) != status::ok)
		return false;
	result r{};
	for (;;) {
		auto rc = poll(*c.requests, t, r);
		if (rc == status::ok)
			break;
		if (rc != status::again)
			return false;
		rc = progress(c);
		if (rc != status::ok && rc != status::again)
			return false;
	}
	return r.code == status::ok && !r.backend_rc && !r.flags && !r.bytes &&
	       (op != opcode::stat || (r.value == size && r.epoch)) &&
	       release(*c.requests, t) == status::ok;
}
__global__ static void
exercise(device_client c, uint8_t *buffer, int *result, bool truncated)
{
	__shared__ unsigned failure;
	if (!threadIdx.x)
		failure = 0;
	__syncthreads();
	if (!truncated) {
		for (unsigned i = threadIdx.x; i < write_length; i += blockDim.x)
			buffer[i] = uint8_t(i * 13 + 7);
		__syncthreads();
		if (!threadIdx.x && !io(c, opcode::write, write_offset, write_length, write_length))
			failure = 1;
		__syncthreads();
	}
	if (!failure) {
		for (unsigned i = threadIdx.x; i < capacity; i += blockDim.x)
			buffer[i] = 0xa5;
		__syncthreads();
		unsigned bytes = truncated ? 1024 : file_size;
		if (!threadIdx.x &&
		    (!io(c, opcode::read, 0, capacity, bytes) || !control(c, opcode::stat, bytes) ||
		     !control(c, opcode::sync, 0)))
			failure = 2;
		__syncthreads();
		if (!failure)
			for (unsigned i = threadIdx.x; i < capacity; i += blockDim.x)
				if (buffer[i] != (i < bytes ? expected(i) : 0xa5))
					atomicExch(&failure, 3u);
		__syncthreads();
	}
	if (!threadIdx.x) {
		while (!failure && !idle(c)) {
			auto rc = progress(c);
			if (rc != status::ok && rc != status::again)
				failure = 4;
		}
		*result = int(failure);
	}
}
__device__ static bool
resize_control(device_client &c, bool punch, uint64_t size, uint64_t length = 0)
{
	ticket t{};
	auto   rc = punch ? file_punch(*c.requests, 0, 0, size, length, t)
			  : file_resize(*c.requests, 0, 0, size, t);
	if (rc != status::ok)
		return false;
	result r{};
	for (;;) {
		rc = poll(*c.requests, t, r);
		if (rc == status::ok)
			break;
		if (rc != status::again)
			return false;
		rc = progress(c);
		if (rc != status::ok && rc != status::again)
			return false;
	}
	return r.code == status::ok && !r.flags && !r.backend_rc &&
	       release(*c.requests, t) == status::ok;
}
__global__ static void
resize_exercise(device_client c, uint8_t *buffer, int *result, unsigned phase)
{
	if (threadIdx.x || blockIdx.x)
		return;
	bool     ok = phase == 0 ? resize_control(c, false, 5000) && resize_control(c, true, 0, 16)
				 : resize_control(c, false, phase == 1 ? 17 : 0);
	unsigned bytes = phase == 0 ? 5000 : phase == 1 ? 17 : 0;
	for (unsigned i = 0; i < capacity; i++)
		buffer[i] = 0xa5;
	ok = ok && io(c, opcode::read, 0, capacity, bytes) && control(c, opcode::stat, bytes);
	for (unsigned i = 0; ok && i < capacity; i++)
		if (buffer[i] != (i >= bytes ? 0xa5 : i >= 16 && i < 31 ? 0x41 : 0))
			ok = false;
	while (ok && !idle(c)) {
		auto rc = progress(c);
		if (rc != status::ok && rc != status::again)
			ok = false;
	}
	*result = ok ? 0 : 1;
}
int
main(int argc, char **argv)
{
	if ((argc != 5 && argc != 6) ||
	    (argc == 6 && strcmp(argv[5], "S1") && strcmp(argv[5], "SX"))) {
		fprintf(stderr, "Usage: %s POOL POSIX_CONTAINER INTERFACE LOCAL_IPV4 [S1|SX]\n",
			argv[0]);
		return 2;
	}
	daos_handle_t     poh = DAOS_HDL_INVAL, coh = DAOS_HDL_INVAL;
	dfs_t            *dfs   = nullptr;
	dfs_obj_t        *file  = nullptr;
	client           *owner = nullptr;
	device_client     gpu{};
	cudaStream_t      stream = nullptr;
	uint8_t          *buffer = nullptr;
	int              *result = nullptr;
	char             *device = nullptr;
	crt_native_config config{};
	char              name[80];
	snprintf(name, sizeof(name), "gpu-dfs-smoke-%ld", long(getpid()));
	bool initialized = false, created = false;
	int  rc = daos_init();
	if (!rc)
		initialized = true;
	if (!rc)
		rc = daos_pool_connect(argv[1], nullptr, DAOS_PC_RW, &poh, nullptr, nullptr);
	if (!rc)
		rc = daos_cont_open(poh, argv[2], DAOS_COO_RW, &coh, nullptr, nullptr);
	if (!rc)
		rc = dfs_mount(poh, coh, O_RDWR, &dfs);
	if (!rc)
		rc = dfs_open(dfs, nullptr, name, S_IFREG | 0600, O_CREAT | O_EXCL | O_RDWR,
			      argc == 6 && !strcmp(argv[5], "S1") ? OC_S1 : OC_SX, chunk, nullptr,
			      &file);
	if (!rc)
		created = true;
	uint8_t prefix[31];
	for (auto &b : prefix)
		b = 0x41;
	d_iov_t     iov;
	d_sg_list_t sgl{};
	d_iov_set(&iov, prefix, sizeof(prefix));
	sgl.sg_nr   = 1;
	sgl.sg_iovs = &iov;
	if (!rc)
		rc = dfs_write(dfs, file, &sgl, 0, nullptr);
	const auto *provider = crt_native_provider_find("doca+rc");
	if (!rc && !provider)
		rc = ENOTSUP;
	if (!rc)
		rc = provider->configure(argv[3], argv[4], nullptr, &config, &device);
	config.execution  = CRT_NATIVE_EXEC_GPU;
	config.gpu_device = 0;
	if (!rc &&
	    (cudaSetDevice(0) != cudaSuccess ||
	     cudaStreamCreateWithFlags(&stream, cudaStreamNonBlocking) != cudaSuccess ||
	     cudaMalloc(reinterpret_cast<void **>(&buffer), capacity) != cudaSuccess ||
	     cudaMallocManaged(reinterpret_cast<void **>(&result), sizeof(*result)) != cudaSuccess))
		rc = EIO;
	if (!rc) {
		crt_gpu::bulk_buffer registered{buffer, capacity, 3};
		rc = dfs_client_create(dfs, file, &config, argv[4], options{}, stream, &registered,
				       1, &owner, &gpu);
	}
	for (unsigned phase = 0; !rc && phase < 2; phase++) {
		*result = -1;
		exercise<<<1, 256, 0, stream>>>(gpu, buffer, result, phase != 0);
		if (cudaGetLastError() != cudaSuccess ||
		    cudaStreamSynchronize(stream) != cudaSuccess || *result)
			rc = EIO;
		if (rc) {
			fprintf(stderr, "GPU DFS phase %u failed: %d\n", phase, *result);
			break;
		}
		// These are test verification/control steps between kernels, never a request
		// service.
		std::vector<uint8_t> bytes(capacity, 0xa5);
		d_iov_set(&iov, bytes.data(), bytes.size());
		daos_size_t got        = 0;
		rc                     = dfs_read(dfs, file, &sgl, 0, &got, nullptr);
		unsigned expected_size = phase ? 1024 : file_size;
		if (!rc && got != expected_size)
			rc = EIO;
		for (unsigned i = 0; !rc && i < got; i++)
			if (bytes[i] != expected(i))
				rc = EIO;
		if (!rc && !phase)
			rc = dfs_punch(dfs, file, 1024, DFS_MAX_FSIZE);
	}
	for (unsigned phase = 0; !rc && phase < 3; phase++) {
		*result = -1;
		resize_exercise<<<1, 1, 0, stream>>>(gpu, buffer, result, phase);
		if (cudaGetLastError() != cudaSuccess ||
		    cudaStreamSynchronize(stream) != cudaSuccess || *result)
			rc = EIO;
		std::vector<uint8_t> bytes(capacity, 0xa5);
		d_iov_set(&iov, bytes.data(), bytes.size());
		daos_size_t got = 0;
		if (!rc)
			rc = dfs_read(dfs, file, &sgl, 0, &got, nullptr);
		unsigned expected_size = phase == 0 ? 5000 : phase == 1 ? 17 : 0;
		if (!rc && got != expected_size)
			rc = EIO;
		for (unsigned i = 0; !rc && i < got; i++)
			if (bytes[i] != (i >= 16 && i < 31 ? 0x41 : 0))
				rc = EIO;
		if (rc)
			fprintf(stderr, "GPU resize/punch phase %u failed\n", phase);
	}
	int cleanup = client_destroy(owner);
	if (cleanup) {
		fprintf(stderr,
			"GPU session revocation failed (%d); retaining handles/allocations until "
			"exit\n",
			cleanup);
		return 1;
	}
	if (file) {
		cleanup = dfs_release(file);
		if (!rc)
			rc = cleanup;
	}
	if (created) {
		cleanup = dfs_remove(dfs, nullptr, name, false, nullptr);
		if (!rc)
			rc = cleanup;
	}
	if (dfs) {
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
	if (buffer)
		cudaFree(buffer);
	if (result)
		cudaFree(result);
	if (stream)
		cudaStreamDestroy(stream);
	free(device);
	if (rc)
		fprintf(stderr, "GPU DFS smoke failed: %d\n", rc);
	else
		puts("GPU DFS cross-chunk write, sparse read, EOF and CPU-truncate "
		     "interoperability passed");
	return rc ? 1 : 0;
}
