/*
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef CRT_NATIVE_PROVIDER_H
#define CRT_NATIVE_PROVIDER_H
#include "transport.h"

/* Private, build-time provider interface. Descriptors and operation tables have
 * static lifetime. No provider may silently fall back to Mercury or another
 * provider. New providers register here, not in CaRT's RPC/bulk dispatch paths.
 * All callbacks return positive errno values; the CaRT bridge converts to DER.
 */
#define CRT_NATIVE_PROVIDER_ABI 2
struct crt_native_provider {
	unsigned                     abi;
	const char                  *name, *class_name, *protocol_name;
	const struct crt_native_ops *ops;
	/* Called once per context, before open. The returned device is heap owned
	 * by the bridge through final endpoint teardown, including failed opens.
	 * No process-wide environment mutation is allowed.
	 */
	int (*configure)(const char *interface, const char *ipv4, const char *domain,
			 struct crt_native_config *, char **device);
	/* Optional context-local selection after configure. A NULL return rejects
	 * the requested mode. Without this callback, only CPU execution is valid.
	 */
	const struct crt_native_ops *(*select_ops)(const struct crt_native_config *);
	/* Enumerate borrowed local device names; propagate emit's first error.
	 * Absence of hardware is success. Retain no callback state.
	 */
	int (*devices)(int (*emit)(void *, const char *), void *);
};
const struct crt_native_provider *
crt_native_provider_find(const char *name);
const struct crt_native_provider *
crt_native_provider_at(unsigned index);
/* Select and validate context-local operations without a CPU fallback. */
const struct crt_native_ops *
crt_native_provider_ops(const struct crt_native_provider *, const struct crt_native_config *);
/* Validate before touching hardware; shared polling callbacks are all-or-none. */
int
crt_native_provider_validate(const struct crt_native_provider *);
#endif
