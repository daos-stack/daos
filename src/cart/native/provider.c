/*
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "provider.h"
#include <errno.h>
#include <string.h>
#ifdef CRT_HAVE_NATIVE_RC
extern const struct crt_native_provider crt_native_doca_provider;
#endif
static const struct crt_native_provider *const providers[] = {
#ifdef CRT_HAVE_NATIVE_RC
    &crt_native_doca_provider,
#endif
    NULL,
};
const struct crt_native_provider *
crt_native_provider_at(unsigned index)
{
	return index < sizeof(providers) / sizeof(providers[0]) - 1 ? providers[index] : NULL;
}
const struct crt_native_provider *
crt_native_provider_find(const char *name)
{
	if (!name)
		return NULL;
	for (unsigned i = 0; providers[i]; i++)
		if (strcmp(name, providers[i]->name) == 0)
			return providers[i];
	return NULL;
}
int
crt_native_provider_validate(const struct crt_native_provider *p)
{
	if (!p || p->abi != CRT_NATIVE_PROVIDER_ABI || !p->name || !p->name[0] ||
	    strlen(p->name) > 15 || strpbrk(p->name, ":/ ") || !p->class_name ||
	    !p->protocol_name || !p->configure || !p->devices || !p->ops)
		return EINVAL;
	const struct crt_native_ops *o = p->ops;
	if (!o->capacity || !o->open || !o->address || !o->connect || !o->register_memory ||
	    !o->deregister_memory || !o->post || !o->progress || !o->close_begin || !o->quiesce ||
	    !o->close)
		return EINVAL;
	if ((o->group_create || o->group_progress || o->group_destroy) &&
	    !(o->group_create && o->group_progress && o->group_destroy))
		return EINVAL;
	return 0;
}

const struct crt_native_ops *
crt_native_provider_ops(const struct crt_native_provider *p, const struct crt_native_config *config)
{
	if (!p || !config || crt_native_provider_validate(p))
		return NULL;
	const struct crt_native_ops *ops      = p->select_ops ? p->select_ops(config)
						: config->execution == CRT_NATIVE_EXEC_CPU ? p->ops
											   : NULL;
	struct crt_native_provider   selected = *p;
	selected.ops                          = ops;
	return crt_native_provider_validate(&selected) == 0 ? ops : NULL;
}
