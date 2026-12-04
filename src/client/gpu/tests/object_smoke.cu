/*
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
/* Real object protocol smoke: CPU setup/verification; device-only data I/O. */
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
using namespace daos_gpu;
static constexpr unsigned value_size = 1u << 20, iterations = 32;
__host__ __device__ static uint8_t
pattern(unsigned i, unsigned iteration)
{
	return uint8_t(i * 19 + iteration * 37 + 1);
}
__device__ static bool
transfer(device_client &c, opcode op, const uint8_t *dk, const uint8_t *ak)
{
	ticket t{};
	if (object_io(*c.requests, 0, op, 0, dk, 16, ak, 16, 0, 0, value_size, t) != status::ok)
		return false;
	result done{};
	for (;;) {
		auto rc = poll(*c.requests, t, done);
		if (rc == status::ok)
			break;
		if (rc != status::again)
			return false;
		rc = progress(c);
		if (rc != status::ok && rc != status::again)
			return false;
	}
	return done.code == status::ok && !done.backend_rc && !done.flags &&
	       done.bytes == value_size && release(*c.requests, t) == status::ok;
}
__global__ static void
exercise(device_client c, uint8_t *buffer, int *out)
{
	__shared__ unsigned failure;
	uint8_t             dk[16] = {}, ak[16] = {};
	if (!threadIdx.x)
		failure = 0;
	__syncthreads();
	for (unsigned n = 0; n < iterations; n++) {
		dk[0] = uint8_t(n + 1);
		ak[0] = 17;
		for (unsigned i = threadIdx.x; i < value_size; i += blockDim.x)
			buffer[i] = pattern(i, n);
		__syncthreads();
		if (!threadIdx.x && !transfer(c, opcode::update, dk, ak))
			failure = 1;
		__syncthreads();
		if (failure)
			break;
		for (unsigned i = threadIdx.x; i < value_size; i += blockDim.x)
			buffer[i] = 0;
		__syncthreads();
		if (!threadIdx.x && !transfer(c, opcode::fetch, dk, ak))
			failure = 2;
		__syncthreads();
		if (failure)
			break;
		for (unsigned i = threadIdx.x; i < value_size; i += blockDim.x)
			if (buffer[i] != pattern(i, n))
				atomicExch(&failure, 3u);
		__syncthreads();
		if (failure)
			break;
	}
	if (!threadIdx.x) {
		while (!failure && !idle(c)) {
			auto rc = progress(c);
			if (rc != status::ok && rc != status::again)
				failure = 4;
		}
		*out = int(failure);
	}
}
int
main(int argc, char **argv)
{
	if ((argc != 5 && argc != 6) ||
	    (argc == 6 && strcmp(argv[5], "S1") && strcmp(argv[5], "SX"))) {
		fprintf(stderr, "Usage: %s POOL CONTAINER INTERFACE LOCAL_IPV4 [S1|SX]\n", argv[0]);
		return 2;
	}
	daos_handle_t     poh = DAOS_HDL_INVAL, coh = DAOS_HDL_INVAL, oh = DAOS_HDL_INVAL;
	crt_native_config config{};
	char             *device = nullptr;
	client           *owner  = nullptr;
	device_client     gpu{};
	cudaStream_t      stream      = nullptr;
	uint8_t          *buffer      = nullptr;
	int              *result      = nullptr;
	bool              initialized = false, opened = false;
	int               rc = daos_init();
	if (!rc)
		initialized = true;
	if (!rc)
		rc = daos_pool_connect(argv[1], nullptr, DAOS_PC_RW, &poh, nullptr, nullptr);
	if (!rc)
		rc = daos_cont_open(poh, argv[2], DAOS_COO_RW, &coh, nullptr, nullptr);
	daos_obj_id_t oid{};
	if (!rc)
		rc = daos_cont_alloc_oids(coh, 1, &oid.lo, nullptr);
	if (!rc)
		rc = daos_obj_generate_oid(coh, &oid, DAOS_OT_MULTI_HASHED,
					   argc == 6 && !strcmp(argv[5], "S1") ? OC_S1 : OC_SX, 0,
					   0);
	if (!rc)
		rc = daos_obj_open(coh, oid, DAOS_OO_RW, &oh, nullptr);
	if (!rc)
		opened = true;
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
	     cudaMalloc(reinterpret_cast<void **>(&buffer), value_size) != cudaSuccess ||
	     cudaMallocManaged(reinterpret_cast<void **>(&result), sizeof(*result)) != cudaSuccess))
		rc = EIO;
	if (!rc) {
		crt_gpu::bulk_buffer registered{buffer, value_size, 3};
		rc = client_create(oh, &config, argv[4], options{}, stream, &registered, 1, &owner,
				   &gpu);
	}
	if (!rc) {
		*result = -1;
		exercise<<<1, 256, 0, stream>>>(gpu, buffer, result);
		if (cudaGetLastError() != cudaSuccess ||
		    cudaStreamSynchronize(stream) != cudaSuccess || *result)
			rc = EIO;
		if (rc)
			fprintf(stderr, "GPU object kernel failed: %d\n", *result);
	}
	int cleanup = client_destroy(owner);
	if (cleanup) {
		fprintf(
		    stderr,
		    "Client revocation failed (%d); retaining handles and allocations until exit\n",
		    cleanup);
		return 1;
	}
	// Independent CPU verification after the GPU stream and its QPs are quiescent.
	if (!rc) {
		std::vector<uint8_t> bytes(value_size);
		uint8_t              dk[16] = {}, ak[16] = {};
		dk[0] = iterations;
		ak[0] = 17;
		daos_key_t  key;
		daos_iod_t  iod{};
		d_iov_t     iov;
		d_sg_list_t sgl{};
		d_iov_set(&key, dk, 16);
		d_iov_set(&iod.iod_name, ak, 16);
		iod.iod_type = DAOS_IOD_SINGLE;
		iod.iod_nr   = 1;
		iod.iod_size = value_size;
		d_iov_set(&iov, bytes.data(), bytes.size());
		sgl.sg_nr   = 1;
		sgl.sg_iovs = &iov;
		rc = daos_obj_fetch(oh, DAOS_TX_NONE, 0, &key, 1, &iod, &sgl, nullptr, nullptr);
		if (!rc && (iod.iod_size != value_size || iov.iov_len != value_size))
			rc = EIO;
		for (unsigned i = 0; !rc && i < value_size; i++)
			if (bytes[i] != pattern(i, iterations - 1))
				rc = EIO;
	}
	if (opened) {
		cleanup = daos_obj_punch(oh, DAOS_TX_NONE, 0, nullptr);
		if (!rc)
			rc = cleanup;
		cleanup = daos_obj_close(oh, nullptr);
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
		fprintf(stderr, "GPU object smoke failed: %d\n", rc);
	else
		puts("32 GPU-native object update/fetch cycles passed; independent CPU fetch "
		     "verified data");
	return rc ? 1 : 0;
}
