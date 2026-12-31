/**
 * (C) Copyright 2025-2026 Hewlett Packard Enterprise Development LP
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

/**
 * Iterate over all entries in a dbtree and call the provided callback for each entry.
 *
 * \note Key and value iovs have to be populated as the fetch for the provided btree requires.
 *
 * \param[in] th       Tree handle.
 * \param[in] key      Pointer to the key iov.
 * \param[in] value    Pointer to the value iov.
 * \param[in] callback Callback function to call for each entry.
 * \param[in] bndl     Bundle of arguments.
 *
 * \retval DER_SUCCESS On success.
 * \retval -DER_*      On error. Except for -DER_NONEXIST.
 */
int
iterate(daos_handle_t th, d_iov_t *key, d_iov_t *value, iterate_cb_t callback, struct bundle *bndl);

/**
 * Target thread (worker). Check DKEYs of a single object.
 *
 * \param[in] obj  Object to check.
 * \param[in] bndl Bundle of arguments.
 */
void
dkeys_process(struct vos_obj_df *obj, struct bundle *bndl);

/**
 * Target thread (worker). Check objects of a single container.
 *
 * \param[in] coh  Container open handle.
 * \param[in] bndl Bundle of arguments.
 */
void
objs_process(daos_handle_t coh, struct bundle *bndl);

/**
 * Target thread (worker). Check all containers of a single pool.
 *
 * \param[in] xa  Target's arguments.
 * \param[in] poh Pool handle.
 * \param[in] ck  Checker.
 */
void
conts_process(struct xstream_arg *xa, daos_handle_t poh, struct checker *ck);

#endif /** __DLCK_CMD_CHECK_INTERNAL__ */
