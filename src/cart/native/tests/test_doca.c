/*
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _POSIX_C_SOURCE 200809L
#include "../provider.h"
#include "../device.h"
#include "../verbs.h"
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <infiniband/verbs.h>
#ifdef CRT_HAVE_GPUNETIO
const struct crt_native_ops crt_native_gpunetio_ops = {.name = "mock-gpunetio"};
#endif
extern const struct crt_native_provider crt_native_doca_provider;
const struct crt_native_ops             crt_native_verbs_ops = {.name = "test-verbs"};
int
crt_native_select_device(const struct crt_native_device_options *o,
			 struct crt_native_device_selection     *s)
{
	assert(strcmp(o->interface, "eth1") == 0);
	assert(strcmp(o->ipv4, "10.78.217.101") == 0);
	assert(strcmp(o->domain, "mlx5_2") == 0);
	assert(o->port == 0 || o->port == 1);
	assert(o->gid_index == -2 || o->gid_index == 3);
	strcpy(s->device, "mlx5_2");
	s->port      = 1;
	s->gid_index = 3;
	return 0;
}
static struct ibv_device  device;
static struct ibv_device *list[] = {&device, NULL};
struct ibv_device **
ibv_get_device_list(int *count)
{
	*count = 1;
	return list;
}
const char *
ibv_get_device_name(struct ibv_device *d)
{
	assert(d == &device);
	return "mlx5_2";
}
void
ibv_free_device_list(struct ibv_device **p)
{
	assert(p == list);
}
static int
emit(void *arg, const char *device_name)
{
	(*(unsigned *)arg)++;
	assert(strcmp(device_name, "mlx5_2") == 0);
	return EIO;
}
int
main(void)
{
	unsetenv("CRT_NATIVE_EXECUTION");
	unsetenv("CRT_NATIVE_GPU_DEVICE");
	const struct crt_native_provider *p = &crt_native_doca_provider;
	assert(strcmp(p->name, "doca+rc") == 0 && p->ops == &crt_native_verbs_ops);
	const char *vars[] = {"PORT",        "GID_INDEX",  "RDMA_READ_DEPTH",
			      "INLINE_SIZE", "CQ_BATCHES", "SIGNAL_INTERVAL",
			      "DEVICE",      "EXECUTION",  "GPU_DEVICE"};
	char        name[80];
	for (unsigned i = 0; i < sizeof(vars) / sizeof(vars[0]); i++) {
		snprintf(name, sizeof(name), "CRT_NATIVE_%s", vars[i]);
		unsetenv(name);
	}
	struct crt_native_config c     = {.depth = 256};
	char                    *owned = NULL;
	assert(p->configure("eth1", "10.78.217.101", "mlx5_2", &c, &owned) == 0);
	assert(c.device == owned && strcmp(owned, "mlx5_2") == 0);
	assert(c.port == 1 && c.gid_index == 3 && c.depth == 256);
	assert(c.rdma_read_depth == 16 && c.inline_size == 256);
	assert(c.cq_poll_batches == 4 && c.signal_interval == 8);
	free(owned);
	setenv("CRT_NATIVE_PORT", "1", 1);
	setenv("CRT_NATIVE_GID_INDEX", "3", 1);
	setenv("CRT_NATIVE_INLINE_SIZE", "0", 1);
	setenv("CRT_NATIVE_SIGNAL_INTERVAL", "1", 1);
	assert(p->configure("eth1", "10.78.217.101", "mlx5_2", &c, &owned) == 0);
	assert(c.inline_size == 0 && c.signal_interval == 1);
	free(owned);
	setenv("CRT_NATIVE_CQ_BATCHES", "17", 1);
	assert(p->configure("eth1", "10.78.217.101", "mlx5_2", &c, &owned) == EINVAL);
	free(owned); /* Even failed configuration returns reachable cleanup state. */
	unsigned emitted = 0;
	assert(p->devices(emit, &emitted) == EIO && emitted == 1);

	unsetenv("CRT_NATIVE_CQ_BATCHES");
	setenv("CRT_NATIVE_EXECUTION", "unknown", 1);
	assert(p->configure("eth1", "10.78.217.101", "mlx5_2", &c, &owned) == EINVAL);
	setenv("CRT_NATIVE_EXECUTION", "gpu", 1);
#ifdef CRT_HAVE_GPUNETIO
	setenv("CRT_NATIVE_GPU_DEVICE", "2", 1);
	assert(p->configure("eth1", "10.78.217.101", "mlx5_2", &c, &owned) == 0);
	assert(c.execution == CRT_NATIVE_EXEC_GPU && c.gpu_device == 2);
	assert(p->select_ops(&c) == &crt_native_gpunetio_ops);
	free(owned);
	setenv("CRT_NATIVE_GPU_DEVICE", "-1", 1);
	assert(p->configure("eth1", "10.78.217.101", "mlx5_2", &c, &owned) == EINVAL);
#else
	assert(p->configure("eth1", "10.78.217.101", "mlx5_2", &c, &owned) == ENOTSUP);
#endif
	unsetenv("CRT_NATIVE_EXECUTION");
	unsetenv("CRT_NATIVE_GPU_DEVICE");
	puts("DOCA provider: discovery hints, defaults, tuning, errors and enumeration passed");
	return 0;
}
