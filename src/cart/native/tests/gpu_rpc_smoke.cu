/*
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
/* Transport-only proof: CPU server, one GPU kernel issuing/matching 1024 RPCs.
 * This intentionally does not claim to implement DAOS object or DFS schemas.
 */
#include "../gpu/session.h"
#include "../gpu/verbs.cuh"
extern "C" {
#include "../provider.h"
#include "../net.h"
}
#include <cuda_runtime.h>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <time.h>
#include <unistd.h>
struct server_state {
	unsigned calls;
	int      failure;
};
static void
request(void *arg, crt_native_peer *peer, crt_native_rpc *engine, crt_native_token token,
	uint32_t opcode, const void *payload, size_t size)
{
	auto *s = static_cast<server_state *>(arg);
	if (size != 8 || opcode != 123) {
		s->failure = EPROTO;
		crt_native_peer_fail(peer, EPROTO);
		return;
	}
	uint8_t reply[8];
	for (unsigned i = 0; i < 8; i++)
		reply[i] = static_cast<const uint8_t *>(payload)[i] ^ 0xff;
	int rc = crt_native_rpc_reply(engine, token, 0, reply, sizeof(reply));
	if (rc) {
		s->failure = rc;
		crt_native_peer_fail(peer, rc);
	} else
		s->calls++;
}
static double
seconds()
{
	timespec t{};
	clock_gettime(CLOCK_MONOTONIC, &t);
	return double(t.tv_sec) + double(t.tv_nsec) / 1e9;
}
static int
server(const crt_native_provider *p, const crt_native_config &c, const char *ip)
{
	server_state             s{};
	crt_native_net          *net = nullptr;
	crt_native_net_callbacks callbacks{};
	callbacks.request = request;
	crt_native_limits limits{4096, 32};
	int rc = crt_native_net_create(crt_native_provider_ops(p, &c), &c, &limits, ip, 31417, 4,
				       30000, &callbacks, &s, &net);
	if (rc)
		return rc;
	printf("GPU smoke CPU server: %s\n", crt_native_net_uri(net));
	fflush(stdout);
	double deadline = seconds() + 180, drain = 0;
	while (!s.failure && seconds() < deadline) {
		unsigned work;
		rc = crt_native_net_progress(net, &work);
		if (rc && rc != EAGAIN)
			break;
		if (s.calls == 1024) {
			if (!drain)
				drain = seconds() + 1;
			if (seconds() > drain)
				break;
		}
	}
	if (s.failure)
		rc = s.failure;
	if (!rc && s.calls != 1024)
		rc = ETIMEDOUT;
	int stopped = crt_native_net_shutdown(net);
	if (!rc && stopped && stopped != EBUSY)
		rc = stopped;
	double until = seconds() + 30;
	int    cleanup;
	while ((cleanup = crt_native_net_destroy(net)) == EBUSY && seconds() < until) {
		unsigned work;
		(void)crt_native_net_progress(net, &work);
	}
	if (!rc)
		rc = cleanup;
	return rc;
}
__global__ static void
run(crt_gpu::session_device device, uint64_t ticks, int *out)
{
	if (threadIdx.x || blockIdx.x)
		return;
	using namespace crt_gpu;
	auto    &r      = *device.requests;
	unsigned issued = 0, completed = 0;
	uint64_t started = clock64();
	while (completed < 1024 && clock64() - started < ticks) {
		if (progress(r, *device.control) == error::recovery) {
			*out = 1;
			return;
		}
		while (issued < 1024) {
			uint32_t slot = 0, capacity = 0;
			uint8_t *payload = nullptr;
			auto     rc      = reserve(r, 123, slot, payload, capacity);
			if (rc == error::again)
				break;
			if (rc != error::ok) {
				*out = 2;
				return;
			}
			codec encoded(payload, capacity, false);
			encoded.integer(r.calls[slot].id, 8);
			if (!encoded.finish() || commit(r, slot, 8) != error::ok) {
				*out = 3;
				return;
			}
			issued++;
		}
		for (uint32_t i = 0; i < r.depth; i++) {
			if (r.calls[i].state != call_state::done)
				continue;
			const uint8_t *payload = nullptr;
			uint32_t       bytes = 0, remote = 0;
			uint64_t       id = r.calls[i].id;
			if (result(r, i, id, payload, bytes, remote) != error::ok || bytes != 8 ||
			    remote) {
				*out = 4;
				return;
			}
			codec decoded(const_cast<uint8_t *>(payload), bytes, true);
			if (decoded.integer(0, 8) != ~id || !decoded.finish()) {
				*out = 5;
				return;
			}
			if (release(r, i, id) != error::ok) {
				*out = 6;
				return;
			}
			completed++;
		}
	}
	*out = completed == 1024 ? 0 : 7;
}
static int
client(const crt_native_config &c, const char *ip, const char *uri)
{
	if (cudaSetDevice(c.gpu_device) != cudaSuccess)
		return EIO;
	cudaStream_t stream = nullptr;
	if (cudaStreamCreateWithFlags(&stream, cudaStreamNonBlocking) != cudaSuccess)
		return EIO;
	crt_gpu::session       *s = nullptr;
	crt_gpu::session_device d{};
	int  rc = crt_gpu::session_create(&c, ip, uri, 8, 4096, 30000, stream, nullptr, 0, &s, &d);
	int *result = nullptr;
	if (!rc && cudaMallocManaged(&result, sizeof(*result)) != cudaSuccess)
		rc = ENOMEM;
	if (!rc) {
		int clock_khz = 0;
		if (cudaDeviceGetAttribute(&clock_khz, cudaDevAttrClockRate, c.gpu_device) !=
		    cudaSuccess)
			rc = EIO;
		else {
			*result = -1;
			run<<<1, 1, 0, stream>>>(d, uint64_t(clock_khz) * 1000 * 60, result);
			/* CPU waits; it does not call CaRT, post WQEs or poll CQs. */
			if (cudaGetLastError() != cudaSuccess ||
			    cudaStreamSynchronize(stream) != cudaSuccess)
				rc = EIO;
			else if (*result) {
				fprintf(stderr, "GPU RPC kernel failure %d\n", *result);
				rc = EIO;
			}
		}
	}
	int cleanup = crt_gpu::session_destroy(s);
	if (!rc)
		rc = cleanup;
	if (!cleanup) {
		if (result)
			cudaFree(result);
		cudaStreamDestroy(stream);
	}
	if (!rc)
		puts("1024 GPU-native RPCs passed; CPU client performed setup and teardown only");
	return rc;
}
int
main(int argc, char **argv)
{
	if (argc < 4 || (strcmp(argv[1], "server") && strcmp(argv[1], "client")) ||
	    (!strcmp(argv[1], "client") && argc != 5)) {
		fprintf(stderr,
			"Usage: %s server INTERFACE LOCAL_IPV4\n       %s client INTERFACE "
			"LOCAL_IPV4 SERVER_URI\n",
			argv[0], argv[0]);
		return 2;
	}
	const auto *p = crt_native_provider_find("doca+rc");
	if (!p)
		return 2;
	crt_native_config config{};
	char             *device = nullptr;
	int               rc     = p->configure(argv[2], argv[3], nullptr, &config, &device);
	if (!rc) {
		config.execution =
		    !strcmp(argv[1], "server") ? CRT_NATIVE_EXEC_CPU : CRT_NATIVE_EXEC_GPU;
		rc = config.execution == CRT_NATIVE_EXEC_CPU ? server(p, config, argv[3])
							     : client(config, argv[3], argv[4]);
	}
	free(device);
	if (rc)
		fprintf(stderr, "GPU native RPC smoke failed: %d\n", rc);
	return rc ? 1 : 0;
}
