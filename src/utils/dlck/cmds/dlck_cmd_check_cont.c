/**
 * (C) Copyright 2025-2026 Hewlett Packard Enterprise Development LP
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */

#define DAOS_PMEM_BUILD  /** required by mem.h to get the definitions required by vos_internal.h */
#include <daos/mem.h>
#include <daos_srv/vos.h>

#include "../../../vos/vos_internal.h"

#include "../dlck_args.h"
#include "../dlck_checker.h"
#include "../dlck_engine.h"

#include "dlck_cmd_check_internal.h"

#define DLCK_CHECK_RESULT_PREFIX_FMT(TYPE_STR) "[%d] " TYPE_STR " " DF_UUIDF " check result"
#define DLCK_WARNINGS_NUM_FMT                  " (%u warning(s))"

#define REPORT_RESULT(CK, PREFIX_FMT, TGT_ID, UUID, RC, WARN_NUM)                                  \
	do {                                                                                       \
		if (RC == DER_SUCCESS && WARN_NUM > 0) {                                           \
			CK_PRINTF(CK,                                                              \
				  PREFIX_FMT ": " CHECKER_OK_INFIX DLCK_WARNINGS_NUM_FMT ".\n",    \
				  TGT_ID, DP_UUID(UUID), WARN_NUM);                                \
		} else {                                                                           \
			CK_PRINTFL_RC(CK, RC, PREFIX_FMT, TGT_ID, DP_UUID(UUID));                  \
		}                                                                                  \
	} while (0)

#define CONT_REPORT_RESULT(CK, TGT_ID, UUID, RC, WARN_NUM)                                         \
	REPORT_RESULT(CK, DLCK_CHECK_RESULT_PREFIX_FMT("container"), TGT_ID, UUID, RC, WARN_NUM)

#define DLCK_CONT_FMT "Check container" CK_IDX_FMT

/**
 * Target thread (worker). Check a single container.
 *
 * \param[in]\tkey\tEmpty.
 * \param[in]\tvalue\tValue of the container.
 * \param[in]\tbndl\tBundle of arguments.
 */
static void
cont_process(d_iov_t *key, d_iov_t *value, struct bundle *bndl)
{
	struct cont_df_args *args;
	unsigned char       *co_uuid;
	struct xstream_arg  *xa      = bndl->xa;
	struct checker      *main_ck = &xa->ctrl->checker;
	struct checker      *ck      = bndl->ck;
	bool                 fi_reenable;
	const uint64_t       exp_fail_locs[] = {DLCK_FAULT_CONT_DOES_NOT_EXIST, 0};
	daos_handle_t        coh;
	int                  rc;

	D_ASSERT(value->iov_buf != NULL);
	D_ASSERT(value->iov_len == sizeof(struct cont_df_args));

	args = value->iov_buf;

	/**
	 * Fetch of the VOS_BTR_CONT_TABLE tree does not set the key part, so the container's UUID
	 * has to be read from the value part. It makes the UUID check in the vos_cont_open_ex
	 * function looks a little silly.
	 */
	co_uuid = args->ca_cont_df->cd_id;

	checker_fi_entry(exp_fail_locs, &fi_reenable);
	CK_PRINTF(ck, DLCK_CONT_FMT "...\n\tuuid: " DF_UUIDF "\n", bndl->cont_idx,
		  DP_UUID(co_uuid));
	CK_INDENT(ck, rc = vos_cont_open_ex(bndl->poh, co_uuid, ck, &coh));
	CK_PRINTFL_RC(ck, rc, DLCK_CONT_FMT, bndl->cont_idx);
	CONT_REPORT_RESULT(main_ck, xa->xs->tgt_id, co_uuid, rc, ck->ck_status.warnings_num);
	checker_fi_exit(fi_reenable);
	/** vos_cont_open_ex() is fully instrumented, so rc is already accounted for in the
	 * checker's status if provided. */
	dlck_status_set(&xa->status, &ck->ck_status);
	if (rc == DER_SUCCESS) {
		objs_process(coh, bndl);
		(void)vos_cont_close(coh);
	}
	++bndl->cont_idx;
}

/**
 * Target thread (worker). Check all containers of a single pool.
 *
 * \param[in]\tpoh\tPool handle.
 * \param[in]\tck\tChecker.
 */
void
conts_process(struct xstream_arg *xa, daos_handle_t poh, struct checker *ck)
{
	struct vos_pool    *pool = vos_hdl2pool(poh);
	struct bundle       bndl = {.xa = xa, .ck = ck, .poh = poh};
	struct d_uuid       ukey = {0};
	struct cont_df_args args;
	d_iov_t             key;
	d_iov_t             value;
	int                 rc;

	d_iov_set(&key, &ukey, sizeof(struct d_uuid));
	d_iov_set(&value, &args, sizeof(struct cont_df_args));

	rc = iterate(pool->vp_cont_th, &key, &value, cont_process, &bndl);

	/** Just in case there is a problem with the iterator. Most of the issues are accounted for
	 * in the callback. */
	dlck_status_set_rc(&xa->status, rc);
}
