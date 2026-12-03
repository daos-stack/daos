/*
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "verbs.h"
#define _POSIX_C_SOURCE 200809L
#include "provider.h"
#include "device.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <infiniband/verbs.h>

static int
option(const char *name, long fallback, long minimum, long maximum, long *out)
{
	const char *value = getenv(name);
	if (!value) {
		*out = fallback;
		return 0;
	}
	char *end;
	errno  = 0;
	long v = strtol(value, &end, 10);
	if (errno || !*value || *end || v < minimum || v > maximum)
		return EINVAL;
	*out = v;
	return 0;
}
#ifdef CRT_HAVE_GPUNETIO
extern const struct crt_native_ops crt_native_gpunetio_ops;
#endif
static const struct crt_native_ops *
select_ops(const struct crt_native_config *c)
{
	if (c->execution == CRT_NATIVE_EXEC_CPU)
		return &crt_native_verbs_ops;
#ifdef CRT_HAVE_GPUNETIO
	if (c->execution == CRT_NATIVE_EXEC_GPU)
		return &crt_native_gpunetio_ops;
#endif
	return NULL;
}
static int
configure(const char *iface_name, const char *ip, const char *domain,
	  struct crt_native_config *config, char **device)
{
	long port = 0, gid = -2, read_depth = 16, inline_size = 256;
	long cq_batches = 4, signal_interval = 8;
	int  rc               = 0;
	*device               = NULL;
	const char *execution = getenv("CRT_NATIVE_EXECUTION");
	if (!execution || strcmp(execution, "cpu") == 0)
		config->execution = CRT_NATIVE_EXEC_CPU;
	else if (strcmp(execution, "gpu") == 0)
		config->execution = CRT_NATIVE_EXEC_GPU;
	else
		return EINVAL;
	if (!select_ops(config))
		return ENOTSUP;
	long gpu_device = 0;
	if (config->execution == CRT_NATIVE_EXEC_GPU) {
		rc = option("CRT_NATIVE_GPU_DEVICE", 0, 0, 65535, &gpu_device);
		if (rc)
			return rc;
	}
	config->gpu_device = gpu_device;
	if (!rc)
		rc = option("CRT_NATIVE_PORT", 0, 0, 255, &port);
	if (!rc)
		rc = option("CRT_NATIVE_GID_INDEX", -2, -2, 255, &gid);
	if (!rc) {
		struct crt_native_device_options   options = {.interface = iface_name,
							      .ipv4      = ip,
							      .domain    = domain,
							      .device = getenv("CRT_NATIVE_DEVICE"),
							      .port   = port,
							      .gid_index = gid};
		struct crt_native_device_selection selected;
		int selected_rc = crt_native_select_device(&options, &selected);
		if (selected_rc) {
			fprintf(stderr,
				"doca+rc: RDMA selection failed: iface=%s IPv4=%s domain=%s "
				"port=%ld gid_index=%ld: %s\n",
				iface_name, ip, domain ? domain : "(auto)", port, gid,
				strerror(selected_rc));
			rc = selected_rc;
		} else {
			*device = strdup(selected.device);
			rc      = *device ? 0 : ENOMEM;
			port    = selected.port;
			gid     = selected.gid_index;
		}
	}
	if (!rc)
		rc = option("CRT_NATIVE_RDMA_READ_DEPTH", 16, 1, 255, &read_depth);
	if (!rc)
		rc = option("CRT_NATIVE_INLINE_SIZE", 256, 0, 4096, &inline_size);
	if (!rc)
		rc = option("CRT_NATIVE_CQ_BATCHES", 4, 1, 16, &cq_batches);
	if (!rc)
		rc = option("CRT_NATIVE_SIGNAL_INTERVAL", 8, 1, 32, &signal_interval);
	if (!rc) {
		config->device          = *device;
		config->port            = port;
		config->gid_index       = gid;
		config->rdma_read_depth = read_depth;
		config->inline_size     = inline_size;
		config->cq_poll_batches = cq_batches;
		config->signal_interval = signal_interval;
	}
	return rc;
}
static int
devices(int (*emit)(void *, const char *), void *arg)
{
	int                 count = 0, rc = 0;
	struct ibv_device **list = ibv_get_device_list(&count);
	if (!list)
		return errno == ENOMEM ? ENOMEM : 0;
	for (int i = 0; i < count && !rc; i++)
		rc = emit(arg, ibv_get_device_name(list[i]));
	ibv_free_device_list(list);
	return rc;
}
const struct crt_native_provider crt_native_doca_provider = {
    .abi           = CRT_NATIVE_PROVIDER_ABI,
    .name          = "doca+rc",
    .class_name    = "doca",
    .protocol_name = "rc",
    .ops           = &crt_native_verbs_ops,
    .configure     = configure,
    .devices       = devices,
    .select_ops    = select_ops,
};
