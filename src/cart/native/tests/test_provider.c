/*
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "../provider.h"
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>

static int
configure(const char *a, const char *b, const char *c, struct crt_native_config *d, char **e)
{
	(void)a;
	(void)b;
	(void)c;
	(void)d;
	*e = NULL;
	return 0;
}
static int
devices(int (*emit)(void *, const char *), void *arg)
{
	return emit(arg, "mock0");
}
static unsigned
capacity(struct crt_native_ep *e)
{
	(void)e;
	return 8;
}
static int
open_ep(const struct crt_native_config *c, struct crt_native_ep **e)
{
	(void)c;
	*e = NULL;
	return ENODEV;
}
static int
address(struct crt_native_ep *e, struct crt_native_address *a)
{
	(void)e;
	(void)a;
	return 0;
}
static int
connect_ep(struct crt_native_ep *e, const struct crt_native_address *a)
{
	(void)e;
	(void)a;
	return 0;
}
static int
reg(struct crt_native_ep *e, void *p, size_t s, unsigned a, struct crt_native_mr **m,
    struct crt_native_remote_memory *r)
{
	(void)e;
	(void)p;
	(void)s;
	(void)a;
	(void)m;
	(void)r;
	return 0;
}
static int
dereg(struct crt_native_mr *m)
{
	(void)m;
	return 0;
}
static int
post(struct crt_native_ep *e, enum crt_native_opcode o, struct crt_native_mr *m, size_t a, size_t b,
     const struct crt_native_remote_memory *r, size_t c, void *cookie)
{
	(void)e;
	(void)o;
	(void)m;
	(void)a;
	(void)b;
	(void)r;
	(void)c;
	(void)cookie;
	return 0;
}
static int
progress(struct crt_native_ep *e, struct crt_native_completion *c, unsigned limit, unsigned *count)
{
	(void)e;
	(void)c;
	(void)limit;
	*count = 0;
	return 0;
}
static int
close_ep(struct crt_native_ep *e)
{
	(void)e;
	return 0;
}
static int
group_create(const struct crt_native_config *c, unsigned n, struct crt_native_group **g)
{
	(void)c;
	(void)n;
	(void)g;
	return 0;
}
static struct crt_native_ops ops = {
    .name              = "mock",
    .capacity          = capacity,
    .open              = open_ep,
    .address           = address,
    .connect           = connect_ep,
    .register_memory   = reg,
    .deregister_memory = dereg,
    .post              = post,
    .progress          = progress,
    .close_begin       = close_ep,
    .quiesce           = close_ep,
    .close             = close_ep,
};
/* The enabled registry variant substitutes a fake provider, never libibverbs. */
const struct crt_native_provider crt_native_doca_provider = {
    .abi           = CRT_NATIVE_PROVIDER_ABI,
    .name          = "mock+rc",
    .class_name    = "mock",
    .protocol_name = "rc",
    .ops           = &ops,
    .configure     = configure,
    .devices       = devices,
};
static const struct crt_native_ops *
select_mock(const struct crt_native_config *c)
{
	return c->gpu_device < 0 ? NULL : &ops;
}
int
main(void)
{
	struct crt_native_provider p = crt_native_doca_provider;
	assert(crt_native_provider_validate(&p) == 0);
	struct crt_native_config config = {0};
	assert(crt_native_provider_ops(&p, &config) == &ops);
	config.execution = CRT_NATIVE_EXEC_GPU;
	assert(crt_native_provider_ops(&p, &config) == NULL);
	p.select_ops = select_mock;
	assert(crt_native_provider_ops(&p, &config) == &ops);
	config.gpu_device = -1;
	assert(crt_native_provider_ops(&p, &config) == NULL);
	config.gpu_device = 0;
	ops.progress      = NULL;
	assert(crt_native_provider_ops(&p, &config) == NULL);
	ops.progress = progress;
	p.select_ops = NULL;

	assert(crt_native_provider_validate(NULL) == EINVAL);
	p.abi++;
	assert(crt_native_provider_validate(&p) == EINVAL);
	p.abi--;
	p.name = "bad://scheme";
	assert(crt_native_provider_validate(&p) == EINVAL);
	p            = crt_native_doca_provider;
	ops.progress = NULL;
	assert(crt_native_provider_validate(&p) == EINVAL);
	ops.progress     = progress;
	ops.group_create = group_create;
	assert(crt_native_provider_validate(&p) == EINVAL);
	ops.group_create = NULL;
	assert(crt_native_provider_find(NULL) == NULL);
	assert(crt_native_provider_find("unknown") == NULL);
	assert(crt_native_provider_at(9999) == NULL);
#ifdef CRT_HAVE_NATIVE_RC
	assert(crt_native_provider_at(0) == &crt_native_doca_provider);
	assert(crt_native_provider_find("mock+rc") == &crt_native_doca_provider);
	assert(crt_native_provider_at(1) == NULL);
#else
	assert(crt_native_provider_at(0) == NULL);
	assert(crt_native_provider_find("mock+rc") == NULL);
#endif
	puts("Native provider API: ABI, callbacks, optional groups and registry passed");
	return 0;
}
