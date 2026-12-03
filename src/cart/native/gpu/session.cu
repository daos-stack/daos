/*
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "session.h"
#include "verbs.cuh"
extern "C" {
#include "../provider.h"
#include "../bootstrap.h"
}
#include <cuda_runtime.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <poll.h>
#include <fcntl.h>
#include <unistd.h>
#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstring>
#include <new>
#include <initializer_list>
#include <time.h>
namespace crt_gpu
{
struct session {
	void                 *bulk_state = nullptr;
	const crt_native_ops *ops        = nullptr;
	crt_native_ep        *endpoints[2]{};
	crt_native_mr        *control_mrs[2]{}, *bulk_mrs[64]{};
	unsigned              bulk_count = 0;
	bool                  leased[2]{};
	void                 *state = nullptr, *tx = nullptr, *rx = nullptr, *replies = nullptr;
	int                   fd = -1, gpu = -1;
	cudaStream_t          stream = nullptr;
	session_device        device{};
};
static int64_t
milliseconds()
{
	timespec t{};
	if (clock_gettime(CLOCK_MONOTONIC, &t))
		return -1;
	return int64_t(t.tv_sec) * 1000 + t.tv_nsec / 1000000;
}
static int
exchange(int fd, const uint8_t *tx, uint8_t *rx, size_t length, int64_t deadline)
{
	size_t sent = 0, received = 0;
	while (sent < length || received < length) {
		int64_t now = milliseconds();
		if (now < 0)
			return EIO;
		int64_t left = deadline - now;
		if (left <= 0)
			return ETIMEDOUT;
		pollfd p{
		    fd, short((sent < length ? POLLOUT : 0) | (received < length ? POLLIN : 0)), 0};
		int ready = poll(&p, 1, left > INT_MAX ? INT_MAX : int(left));
		if (ready < 0 && errno == EINTR)
			continue;
		if (ready < 0)
			return errno;
		if (!ready)
			return ETIMEDOUT;
		if (sent < length && (p.revents & POLLOUT)) {
#ifdef MSG_NOSIGNAL
			ssize_t n = send(fd, tx + sent, length - sent, MSG_NOSIGNAL);
#else
			ssize_t n = send(fd, tx + sent, length - sent, 0);
#endif
			if (n > 0)
				sent += size_t(n);
			else if (n < 0 && errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK)
				return errno;
		}
		if (received < length && (p.revents & (POLLIN | POLLHUP))) {
			ssize_t n = recv(fd, rx + received, length - received, 0);
			if (!n)
				return ECONNRESET;
			if (n > 0)
				received += size_t(n);
			else if (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK)
				return errno;
		}
		if ((p.revents & (POLLERR | POLLNVAL)) ||
		    ((p.revents & POLLHUP) && received == length && sent < length))
			return ECONNRESET;
	}
	return 0;
}
static int
connect_socket(session &s, const char *local, const char *uri, int64_t deadline,
	       unsigned &remote_port, unsigned &local_port)
{
	char ip[16], extra;
	if (sscanf(uri, "doca+rc://%15[0-9.]:%u%c", ip, &remote_port, &extra) != 2 ||
	    !remote_port || remote_port > 65535)
		return EINVAL;
	sockaddr_in a{}, b{};
	a.sin_family = b.sin_family = AF_INET;
	b.sin_port                  = htons(remote_port);
	if (inet_pton(AF_INET, local, &a.sin_addr) != 1 || inet_pton(AF_INET, ip, &b.sin_addr) != 1)
		return EINVAL;
	s.fd = socket(AF_INET, SOCK_STREAM, 0);
	if (s.fd < 0)
		return errno;
#ifdef SO_NOSIGPIPE
	int one = 1;
	if (setsockopt(s.fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one)))
		return errno;
#endif
	if (fcntl(s.fd, F_SETFD, FD_CLOEXEC) || fcntl(s.fd, F_SETFL, O_NONBLOCK) ||
	    bind(s.fd, reinterpret_cast<sockaddr *>(&a), sizeof(a)))
		return errno;
	if (connect(s.fd, reinterpret_cast<sockaddr *>(&b), sizeof(b))) {
		if (errno != EINPROGRESS)
			return errno;
		int64_t now = milliseconds();
		if (now < 0)
			return EIO;
		int64_t left = deadline - now;
		if (left <= 0)
			return ETIMEDOUT;
		pollfd p{s.fd, POLLOUT, 0};
		int    rc;
		do {
			int64_t current = milliseconds();
			if (current < 0)
				return EIO;
			left = deadline - current;
			if (left <= 0)
				return ETIMEDOUT;
			rc = poll(&p, 1, left > INT_MAX ? INT_MAX : int(left));
		} while (rc < 0 && errno == EINTR);
		if (rc <= 0)
			return rc ? errno : ETIMEDOUT;
		int       error = 0;
		socklen_t size  = sizeof(error);
		if (getsockopt(s.fd, SOL_SOCKET, SO_ERROR, &error, &size))
			return errno;
		if (error)
			return error;
	}
	socklen_t size = sizeof(a);
	if (getsockname(s.fd, reinterpret_cast<sockaddr *>(&a), &size))
		return errno;
	/* Outbound-only client: server retains this URI for this connection; it
	 * cannot establish a reverse connection to this ephemeral local port. */
	local_port = ntohs(a.sin_port);
	return 0;
}
__global__ static void
prepost(session_device d, int *error_out)
{
	if (!threadIdx.x && !blockIdx.x)
		*error_out = int(progress(*d.requests, *d.control));
}
static int
setup(session &s, const crt_native_config &config, const char *local, const char *uri,
      unsigned depth, unsigned frame_size, unsigned timeout, const bulk_buffer *buffers,
      unsigned count)
{
	s.gpu                = config.gpu_device;
	const auto *provider = crt_native_provider_find("doca+rc");
	if (!provider || config.execution != CRT_NATIVE_EXEC_GPU ||
	    !(s.ops = crt_native_provider_ops(provider, &config)))
		return ENOTSUP;
	s.gpu = config.gpu_device;
	if (cudaSetDevice(s.gpu) != cudaSuccess || cudaStreamQuery(s.stream) != cudaSuccess)
		return EINVAL;
	int64_t now = milliseconds();
	if (now < 0)
		return EIO;
	int64_t  deadline    = now + timeout;
	unsigned remote_port = 0, local_port = 0;
	int      rc = connect_socket(s, local, uri, deadline, remote_port, local_port);
	if (rc)
		return rc;
	uint8_t tx[8 + 2 * CRT_NATIVE_HELLO_SIZE]{}, rx[sizeof(tx)]{};
	memcpy(tx, "NRC2", 4);
	tx[4] = 1;
	tx[5] = CRT_NATIVE_WIRE_VERSION;
	tx[6] = local_port >> 8;
	tx[7] = local_port;
	crt_native_limits limits{frame_size, depth * 2};
	for (unsigned i = 0; i < 2; i++) {
		rc = s.ops->open(&config, &s.endpoints[i]);
		crt_native_address address{};
		if (!rc)
			rc = s.ops->address(s.endpoints[i], &address);
		if (!rc)
			rc = crt_native_hello_encode(&address, &limits,
						     tx + 8 + i * CRT_NATIVE_HELLO_SIZE);
		if (rc)
			return rc;
	}
	rc = exchange(s.fd, tx, rx, sizeof(tx), deadline);
	if (rc)
		return rc;
	if (memcmp(rx, "NRC2", 4) || rx[4] != 1 || rx[5] != CRT_NATIVE_WIRE_VERSION ||
	    (unsigned(rx[6]) << 8 | rx[7]) != remote_port)
		return EPROTO;
	crt_native_limits peers[2]{};
	for (unsigned i = 0; i < 2; i++) {
		crt_native_address remote{};
		rc =
		    crt_native_hello_decode(rx + 8 + i * CRT_NATIVE_HELLO_SIZE, &remote, &peers[i]);
		if (!rc)
			rc = s.ops->connect(s.endpoints[i], &remote);
		if (rc)
			return rc;
	}
	if (peers[0].frame_size != peers[1].frame_size || peers[0].receives != peers[1].receives)
		return EPROTO;
	if (frame_size > peers[0].frame_size)
		frame_size = peers[0].frame_size;
	if (limits.receives > peers[0].receives)
		limits.receives = peers[0].receives;
	depth = limits.receives / 2;
	if (!depth)
		return EPROTO;
	unsigned receives    = limits.receives;
	size_t   state_bytes = sizeof(rpc) + depth * sizeof(call) + receives * sizeof(receive) +
			     sizeof(int) + alignof(int);
	if (cudaMallocManaged(&s.state, state_bytes) != cudaSuccess)
		return ENOMEM;
	memset(s.state, 0, state_bytes);
	auto *r             = static_cast<rpc *>(s.state);
	r->calls            = reinterpret_cast<call *>(r + 1);
	r->receives         = reinterpret_cast<receive *>(r->calls + depth);
	auto *prepost_error = reinterpret_cast<int *>(
	    (reinterpret_cast<uintptr_t>(r->receives + receives) + alignof(int) - 1) &
	    ~(uintptr_t(alignof(int)) - 1));
	r->depth         = depth;
	r->receive_count = receives;
	r->frame_size    = frame_size;
	r->next_id       = 1;
	if (cudaMalloc(&s.tx, size_t(depth + 1) * frame_size) != cudaSuccess ||
	    cudaMalloc(&s.rx, size_t(receives) * frame_size) != cudaSuccess ||
	    cudaMalloc(&s.replies, size_t(depth) * frame_size) != cudaSuccess)
		return ENOMEM;
	r->tx      = static_cast<uint8_t *>(s.tx);
	r->rx      = static_cast<uint8_t *>(s.rx);
	r->replies = static_cast<uint8_t *>(s.replies);
	crt_native_remote_memory ignored{};
	rc = s.ops->register_memory(s.endpoints[0], s.tx, size_t(depth + 1) * frame_size, 0,
				    &s.control_mrs[0], &ignored);
	if (!rc)
		rc = s.ops->register_memory(s.endpoints[0], s.rx, size_t(receives) * frame_size, 0,
					    &s.control_mrs[1], &ignored);
	if (rc)
		return rc;
	for (unsigned i = 0; i < (count ? count : 1); i++) {
		void    *p      = count ? buffers[i].address : s.tx;
		size_t   n      = count ? buffers[i].length : 1;
		unsigned access = count ? buffers[i].access : 0;
		rc = s.ops->register_memory(s.endpoints[1], p, n, access, &s.bulk_mrs[i], &ignored);
		if (rc)
			return rc;
		s.bulk_count++;
	}
	rc = crt_native_gpu_lease_begin(s.endpoints[0], s.control_mrs, 2, s.stream,
					&s.device.control);
	if (rc)
		return rc;
	s.leased[0] = true;
	rc          = crt_native_gpu_lease_begin(s.endpoints[1], s.bulk_mrs, s.bulk_count, s.stream,
						 &s.device.bulk);
	if (rc)
		return rc;
	s.leased[1]       = true;
	s.device.requests = r;
	// Connection-local tables are GPU-owned after setup. No host poller or
	// callback participates in descriptor imports, key ACKs or RDMA progress.
	size_t bulk_bytes = sizeof(bulk_session) + receives * sizeof(bulk_export) +
			    receives * sizeof(bulk_import) + sizeof(transfer_pool) +
			    depth * sizeof(bulk_transfer);
	if (cudaMallocManaged(&s.bulk_state, bulk_bytes) != cudaSuccess)
		return ENOMEM;
	memset(s.bulk_state, 0, bulk_bytes);
	auto *leases         = static_cast<bulk_session *>(s.bulk_state);
	leases->capacity     = receives;
	leases->regions      = s.device.bulk->regions;
	leases->region_count = count;
	leases->exports      = reinterpret_cast<bulk_export *>(leases + 1);
	leases->imports      = reinterpret_cast<bulk_import *>(leases->exports + receives);
	auto *transfers      = reinterpret_cast<transfer_pool *>(leases->imports + receives);
	transfers->session   = leases;
	transfers->capacity  = depth;
	transfers->max_chunk = verbs_transport::max_transfer_size;
	transfers->transfers = reinterpret_cast<bulk_transfer *>(transfers + 1);
	r->bulk              = leases;
	r->ack_frame         = r->tx + size_t(depth) * frame_size;
	r->ack_capacity      = frame_size;
	s.device.leases      = leases;
	s.device.transfers   = transfers;

	prepost<<<1, 1, 0, s.stream>>>(s.device, prepost_error);
	if (cudaGetLastError() != cudaSuccess || cudaStreamSynchronize(s.stream) != cudaSuccess)
		return EIO;
	if (*prepost_error != int(error::ok))
		return EIO;
	uint8_t ready = 1, remote_ready = 0;
	rc = exchange(s.fd, &ready, &remote_ready, 1, deadline);
	return rc ? rc : remote_ready == 1 ? 0 : EPROTO;
}
int
session_create(const crt_native_config *config, const char *local, const char *uri, unsigned depth,
	       unsigned frame_size, unsigned timeout, cudaStream_t stream,
	       const bulk_buffer *buffers, unsigned count, session **out, session_device *device)
{
	if (!out || !device)
		return EINVAL;
	*out    = nullptr;
	*device = {};
	if (!config || !local || !uri || !stream || !depth || depth > 8192 ||
	    config->depth < depth * 4 || frame_size < 64 || frame_size > 1048576 || !timeout ||
	    timeout > 3600000 || count > 64 || (count && !buffers))
		return EINVAL;
	int previous;
	if (cudaGetDevice(&previous) != cudaSuccess)
		return EIO;
	auto *s = new (std::nothrow) session;
	if (!s)
		return ENOMEM;
	s->stream = stream;
	int rc    = setup(*s, *config, local, uri, depth, frame_size, timeout, buffers, count);
	if (rc) {
		if (session_destroy(s))
			*out = s;
	} else {
		*out    = s;
		*device = s->device;
	}
	(void)cudaSetDevice(previous);
	return rc;
}
int
session_destroy(session *s)
{
	if (!s)
		return 0;
	if (!s->state && !s->tx && !s->rx && !s->replies && !s->bulk_state && !s->endpoints[0] &&
	    !s->endpoints[1]) {
		if (s->fd >= 0)
			close(s->fd);
		delete s;
		return 0;
	}
	int previous;
	if (cudaGetDevice(&previous) != cudaSuccess || cudaSetDevice(s->gpu) != cudaSuccess)
		return EIO;
	int rc = 0;
	for (unsigned i = 0; i < 2; i++) {
		if (s->leased[i]) {
			rc = crt_native_gpu_lease_end(s->endpoints[i]);
			if (rc)
				break;
			s->leased[i] = false;
		}
		if (s->endpoints[i] && (rc = s->ops->close_begin(s->endpoints[i])))
			break;
	}
	/* Revoke both peers' DMA before dropping any payload registration. */
	if (!rc) {
		for (auto &mr : s->control_mrs)
			if (mr) {
				rc = s->ops->deregister_memory(mr);
				if (rc)
					break;
				mr = nullptr;
			}
	}
	if (!rc) {
		for (auto &mr : s->bulk_mrs)
			if (mr) {
				rc = s->ops->deregister_memory(mr);
				if (rc)
					break;
				mr = nullptr;
			}
	}
	if (!rc) {
		for (auto &ep : s->endpoints)
			if (ep) {
				rc = s->ops->close(ep);
				if (rc)
					break;
				ep = nullptr;
			}
	}
	if (!rc) {
		for (auto **p : {&s->tx, &s->rx, &s->replies, &s->state, &s->bulk_state})
			if (*p) {
				if (cudaFree(*p) != cudaSuccess) {
					rc = EIO;
					break;
				}
				*p = nullptr;
			}
	}
	(void)cudaSetDevice(previous);
	if (rc)
		return rc;
	if (s->fd >= 0)
		close(s->fd);
	delete s;
	return 0;
}
} // namespace crt_gpu
