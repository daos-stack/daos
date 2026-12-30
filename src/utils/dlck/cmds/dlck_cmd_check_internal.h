/**
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */

#ifndef __DLCK_CMD_CHECK_INTERNAL__
#define __DLCK_CMD_CHECK_INTERNAL__

#include <daos_srv/vos.h>

struct checker;
struct xstream_arg;
struct vos_obj_df;

struct bundle {
	struct xstream_arg *xa;
	struct checker     *ck;
	daos_handle_t       poh;
	/** indices for tracking the current position in the iteration */
	uint64_t            cont_idx;
	uint64_t            obj_idx;
	uint64_t            dkey_idx;
};

typedef void (*iterate_cb_t)(d_iov_t *key, d_iov_t *value, struct bundle *bndl);

int
iterate(daos_handle_t th, d_iov_t *key, d_iov_t *value, iterate_cb_t callback, struct bundle *bndl);

void
dkeys_process(struct vos_obj_df *obj, struct bundle *bndl);

void
objs_process(daos_handle_t coh, struct bundle *bndl);

void
conts_process(struct xstream_arg *xa, daos_handle_t poh, struct checker *ck);

#endif /** __DLCK_CMD_CHECK_INTERNAL__ */
