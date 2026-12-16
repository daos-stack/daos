/**
 * (C) Copyright 2025-2026 Hewlett Packard Enterprise Development LP
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */

#include <daos/mem.h>
#include <daos_srv/mgmt_tgt_common.h>
#include <daos_srv/vos.h>

#include <stdlib.h>

#include "../dlck_args.h"
#include "../dlck_bitmap.h"
#include "../dlck_checker.h"
#include "../dlck_engine.h"
#include "../dlck_pool.h"
#include "../dlck_report.h"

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

#define POOL_REPORT_RESULT(CK, TGT_ID, UUID, RC, WARN_NUM)                                         \
	REPORT_RESULT(CK, DLCK_CHECK_RESULT_PREFIX_FMT("pool     "), TGT_ID, UUID, RC, WARN_NUM)

#define CONT_REPORT_RESULT(CK, TGT_ID, UUID, RC, WARN_NUM)                                         \
	REPORT_RESULT(CK, DLCK_CHECK_RESULT_PREFIX_FMT("container"), TGT_ID, UUID, RC, WARN_NUM)

struct bundle {
	struct xstream_arg *xa;
	struct checker     *ck;
	/** indices for tracking the current position in the iteration */
	uint64_t            dkey_idx;
};

#define DLCK_DKEY_FMT "Check dkey" CK_IDX_FMT

static int
dkey_process(daos_handle_t ih, vos_iter_entry_t *entry, vos_iter_type_t type,
	     vos_iter_param_t *param, void *cb_arg, unsigned int *acts)
{
	struct bundle  *bndl = cb_arg;
	struct checker *ck   = bndl->ck;
	bool            fi_reenable;
	const uint64_t  exp_fail_locs[] = {
            DLCK_FAULT_AKEY_TREE_INV_CLASS, DLCK_FAULT_AKEY_TREE_UNREG_CLASS,
            DLCK_FAULT_AKEY_TREE_FEATURES, DLCK_FAULT_AKEY_ILOG_MAGIC, 0};
	int rc;

	if (bndl->xa->ctrl->scope.dkeys) {
		checker_fi_entry(exp_fail_locs, &fi_reenable);
		CK_PRINTF(ck, DLCK_DKEY_FMT "...\n", bndl->dkey_idx);
		CK_INDENT(ck, rc = vos_iter_check(ih, ck));
		CK_PRINTFL_RC(ck, rc, DLCK_DKEY_FMT, bndl->dkey_idx);
		dlck_status_set(&bndl->xa->status, &ck->ck_status);
		checker_fi_exit(fi_reenable);
	}

	++bndl->dkey_idx;

	/** continue checking other DKEYs even if this one failed */
	return 0;
}

static void
dkeys_process(daos_handle_t coh, daos_unit_oid_t oid, struct bundle *bndl)
{
	vos_iter_param_t        param   = {0};
	struct vos_iter_anchors anchors = {0};
	int                     rc;

	if (!bndl->xa->ctrl->scope.dkeys) {
		CK_PRINTF(bndl->ck, "Check dkey(s): skipped.\n");
		/** Continue with calling the iterator to go down the VOS tree. */
	}

	param.ip_hdl        = coh;
	param.ip_oid        = oid;
	param.ip_epr.epr_hi = DAOS_EPOCH_MAX;
	param.ip_flags      = VOS_IT_FOR_CHECK;

	/** reset DKEY index for the next object */
	bndl->dkey_idx = 0;

	rc = vos_iterate(&param, VOS_ITER_DKEY, false, &anchors, dkey_process, NULL, bndl, NULL);

	/** Just in case there is a problem with the iterator. Most of the issues are accounted for
	 * in the callback. */
	dlck_status_set_rc(&bndl->xa->status, rc);
}

#define CK_OID_FMT "Check oid: " DF_UOID

/**
 * Target thread (worker). Check a single object.
 *
 * \param[in]	ih	Iterator handle.
 * \param[in]	entry	Iterator entry.
 * \param[in]	type	Iteration type.
 * \param[in]	param	Unused.
 * \param[in]	cb_arg	Bundle of arguments.
 * \param[in]	acts	Unused.
 *
 * \retval DER_SUCCESS	Success.
 * \retval -DER_*	Errors returned by vos_iter_check().
 */
static int
obj_process(daos_handle_t ih, vos_iter_entry_t *entry, vos_iter_type_t type,
	    vos_iter_param_t *param, void *cb_arg, unsigned int *acts)
{
	struct bundle  *bndl = cb_arg;
	struct checker *ck   = bndl->ck;
	bool            fi_reenable;
	const uint64_t  exp_fail_locs[] = {
            DLCK_FAULT_DKEY_TREE_INV_CLASS, DLCK_FAULT_DKEY_TREE_UNREG_CLASS,
            DLCK_FAULT_DKEY_TREE_FEATURES, DLCK_FAULT_DKEY_ILOG_MAGIC, 0};
	int rc = DER_SUCCESS;

	if (bndl->xa->ctrl->scope.objects) {
		checker_fi_entry(exp_fail_locs, &fi_reenable);
		CK_PRINTF(ck, CK_OID_FMT "...\n", DP_UOID(entry->ie_oid));
		CK_INDENT(ck, rc = vos_iter_check(ih, ck));
		CK_PRINTFL_RC(ck, rc, CK_OID_FMT, DP_UOID(entry->ie_oid));
		/** vos_iter_check() callback for objects is fully instrumented, so rc is already
		 * accounted for in the checker's status. */
		dlck_status_set(&bndl->xa->status, &ck->ck_status);
		checker_fi_exit(fi_reenable);
	}
	if (rc == DER_SUCCESS) {
		dkeys_process(param->ip_hdl, entry->ie_oid, bndl);
	}

	/** continue checking other objects even if this one failed */
	return 0;
}

/**
 * Target thread (worker). Check objects of a single container.
 *
 * \param[in]	coh	Container open handle.
 * \param[in]	bndl	Bundle of arguments.
 */
static void
objs_process(daos_handle_t coh, struct bundle *bndl)
{
	vos_iter_param_t        param   = {0};
	struct vos_iter_anchors anchors = {0};
	int                     rc;

	if (!bndl->xa->ctrl->scope.objects) {
		CK_PRINTF(bndl->ck, "Check oid(s): skipped.\n");
		/** Continue with calling the iterator to go down the VOS tree. */
	}

	param.ip_hdl        = coh;
	param.ip_epr.epr_hi = DAOS_EPOCH_MAX;
	param.ip_flags      = VOS_IT_FOR_CHECK;

	rc = vos_iterate(&param, VOS_ITER_OBJ, false, &anchors, obj_process, NULL, bndl, NULL);

	/** Just in case there is a problem with the iterator. Most of the issues are accounted for
	 * in the callback. */
	dlck_status_set_rc(&bndl->xa->status, rc);
}

/**
 * Target thread (worker). VOS iterator callback. Check a single container.
 *
 * \param[in]	ih	Iterator handle.
 * \param[in]	entry	Iterator entry.
 * \param[in]	type	Iteration type.
 * \param[in]	param	Iterator parameters.
 * \param[in]	cb_arg	Callback argument.
 * \param[in]	acts	Actions.
 *
 * \retval DER_SUCCESS	Success.
 * \retval -DER_*	Errors returned by vos_cont_open_ex().
 */
static int
cont_process(daos_handle_t ih, vos_iter_entry_t *entry, vos_iter_type_t type,
	     vos_iter_param_t *param, void *cb_arg, unsigned int *acts)
{
	struct bundle      *bndl    = cb_arg;
	struct xstream_arg *xa      = bndl->xa;
	struct checker     *main_ck = &xa->ctrl->checker;
	struct checker     *ck      = bndl->ck;
	struct checker     *eff_ck  = xa->ctrl->scope.containers ? ck : NULL;
	bool                fi_reenable;
	const uint64_t exp_fail_locs[] = {DLCK_FAULT_CONT_DOES_NOT_EXIST, DLCK_FAULT_OBJ_ILOG_MAGIC,
					  0};
	daos_handle_t       coh;
	int                 rc;

	checker_fi_entry(exp_fail_locs, &fi_reenable);
	rc = vos_cont_open_ex(param->ip_hdl, entry->ie_couuid, eff_ck, &coh);
	CONT_REPORT_RESULT(main_ck, xa->xs->tgt_id, entry->ie_couuid, rc,
			   ck->ck_status.warnings_num);
	checker_fi_exit(fi_reenable);
	/** vos_cont_open_ex() is fully instrumented, so rc is already accounted for in the
	 * checker's status if provided. */
	if (eff_ck == NULL) {
		dlck_status_set_rc(&xa->status, rc);
	} else {
		dlck_status_set(&xa->status, &eff_ck->ck_status);
	}
	if (rc == DER_SUCCESS) {
		objs_process(coh, bndl);
		(void)vos_cont_close(coh);
	}

	/** continue checking other containers even if this one failed */
	return 0;
}

/**
 * Target thread (worker). Check all containers of a single pool.
 *
 * \param[in]	poh	Pool handle.
 * \param[in]	ck	Checker.
 */
static void
conts_process(struct xstream_arg *xa, daos_handle_t poh, struct checker *ck)
{
	vos_iter_param_t        param   = {0};
	struct vos_iter_anchors anchors = {0};
	struct bundle           cb_arg  = {.xa = xa, .ck = ck};
	int                     rc;

	if (!xa->ctrl->scope.containers) {
		CK_PRINTF(ck, "Check container(s): skipped.\n");
		/** Continue with calling the iterator to go down the VOS tree. */
	}

	param.ip_hdl        = poh;
	param.ip_epr.epr_hi = DAOS_EPOCH_MAX;
	param.ip_flags      = VOS_IT_FOR_CHECK;

	rc = vos_iterate(&param, VOS_ITER_COUUID, false, &anchors, cont_process, NULL, &cb_arg,
			 NULL);

	/** Just in case there is a problem with the iterator. Most of the issues are accounted for
	 * in the callback. */
	dlck_status_set_rc(&xa->status, rc);
}

/**
 * Target thread (worker). Check a single pool.
 *
 * \param[in]	xa	Target's arguments.
 * \param[in]	file	File to process.
 * \param[in]	ck	Checker.
 */
static void
pool_process(struct xstream_arg *xa, struct dlck_file *file, struct checker *ck)
{
	struct checker *main_ck = &xa->ctrl->checker;
	struct checker *eff_ck  = xa->ctrl->scope.pools ? ck : NULL;
	char           *path    = NULL;
	bool            fi_reenable;
	const uint64_t  exp_fail_locs[] = {DLCK_FAULT_POOL_NVME_HEALTH,
					   DLCK_FAULT_POOL_OPEN_BIO,
					   DLCK_FAULT_POOL_OPEN_UMEM,
					   DLCK_FAULT_POOL_OPEN_MAGIC,
					   DLCK_FAULT_POOL_OPEN_VERSION,
					   DLCK_FAULT_POOL_OPEN_UUID,
					   0};
	daos_handle_t   poh;
	int             rc;

	if (DAOS_FAIL_CHECK(DLCK_FAULT_POOL_PREALLOCATE)) { /** fault injection */
		rc = daos_errno2der(daos_fail_value_get());
	} else {
		rc = dlck_pool_file_preallocate(xa->ctrl->engine.storage_path, file->po_uuid,
						xa->xs->tgt_id);
	}
	CK_PRINTFL_RC(ck, rc, "VOS file allocation");
	if (rc != DER_SUCCESS) {
		dlck_status_set_rc(&xa->status, rc);
		goto report;
	}

	/** generate a VOS file path */
	if (DAOS_FAIL_CHECK(DLCK_FAULT_POOL_PATH_ALLOC)) { /** fault injection */
		rc = daos_errno2der(daos_fail_value_get());
	} else {
		rc = ds_mgmt_file(xa->ctrl->engine.storage_path, file->po_uuid, VOS_FILE,
				  &xa->xs->tgt_id, &path);
	}
	if (rc != DER_SUCCESS) {
		CK_PRINTFL_RC(ck, rc, "VOS file path allocation failed");
		dlck_status_set_rc(&xa->status, rc);
		goto report;
	}

	if (!xa->ctrl->scope.pools) {
		CK_PRINTF(ck, "Check pool(s): skipped.\n");
		/** Continue with going down the VOS tree. */
	}

	checker_fi_entry(exp_fail_locs, &fi_reenable);
	rc = vos_pool_open_metrics(path, file->po_uuid, DLCK_POOL_OPEN_FLAGS, NULL, eff_ck, &poh);
	checker_fi_exit(fi_reenable);
	POOL_REPORT_RESULT(main_ck, xa->xs->tgt_id, file->po_uuid, rc, ck->ck_status.warnings_num);
	/** vos_pool_open_metrics() is fully instrumented, so rc is already accounted for in the
	 * checker's status if provided. */
	if (eff_ck == NULL) {
		dlck_status_set_rc(&xa->status, rc);
	} else {
		dlck_status_set(&xa->status, &eff_ck->ck_status);
	}
	if (rc == DER_SUCCESS) {
		conts_process(xa, poh, ck);
		(void)vos_pool_close(poh);
	}
	if (path != NULL) {
		D_FREE(path);
	}
	return;

report:
	POOL_REPORT_RESULT(main_ck, xa->xs->tgt_id, file->po_uuid, rc, ck->ck_status.warnings_num);
}

/**
 * Target thread (worker).
 */
static void
exec_one(void *arg)
{
	struct xstream_arg *xa = arg;
	struct dlck_file   *file;
	struct checker     *main_ck = &xa->ctrl->checker;
	struct checker      ck;
	int                 rc;

	d_list_for_each_entry(file, &xa->ctrl->files.list, link) {
		/** do not process the given file if the target is not requested */
		if (dlck_bitmap_isclr32(file->targets_bitmap, xa->xs->tgt_id)) {
			continue;
		}

		/** initialize the logfile and its print utility */
		rc = dlck_checker_worker_init(&xa->ctrl->common.options, xa->ctrl->log_dir,
					      file->po_uuid, xa->xs->tgt_id, main_ck, &ck);
		if (rc != DER_SUCCESS) {
			/** There is no point continuing without a logfile. */
			dlck_status_set_rc(&xa->status, rc);
			break;
		}

		/** check the pool */
		pool_process(xa, file, &ck);
		/** Continue to the next pool regardless of the result. */

		/** close the logfile */
		dlck_checker_worker_fini(&ck);
	}
}

/**
 * The main thread spawns and waits for other threads to complete their tasks.
 */
int
dlck_cmd_check(struct dlck_control *ctrl)
{
	D_ASSERT(ctrl != NULL);

	struct checker        *ck               = &ctrl->checker;
	char                  *log_dir_template = NULL;
	struct dlck_engine    *engine           = NULL;
	struct checker_status *sts;
	int                    rc;

	/** generate the log directory path template */
	D_ASPRINTF(log_dir_template, "%s/dlck_check_XXXXXX", ctrl->common.log_dir);
	if (log_dir_template == NULL) {
		rc = -DER_NOMEM;
		CK_PRINTFL_RC(ck, rc, "Cannot allocate log directory path");
		return rc;
	}
	/** create a log directory */
	if (DAOS_FAIL_CHECK(DLCK_FAULT_CREATE_LOG_DIR)) { /** fault injection */
		ctrl->log_dir = NULL;
		errno         = daos_fail_value_get();
	} else {
		ctrl->log_dir = mkdtemp(log_dir_template);
	}
	if (ctrl->log_dir == NULL) {
		rc = daos_errno2der(errno);
		CK_PRINTFL_RC(ck, rc, "Cannot create log directory");
		goto err_free_template;
	}
	CK_PRINTF(ck, "Log directory: %s\n", ctrl->log_dir);

	CK_PRINTF(ck, "Start the engine... ");
	rc = dlck_engine_init(&ctrl->engine, &engine);
	if (rc != DER_SUCCESS) {
		CK_APPENDL_RC(ck, rc);
		goto err_free_template;
	}
	rc = dlck_engine_start(engine);
	CK_APPENDL_RC(ck, rc);
	if (rc != DER_SUCCESS) {
		goto err_engine_fini;
	}

	if (d_list_empty(&ctrl->files.list)) {
		/** no files specified means all files are requested */
		CK_PRINTF(ck, "Read the list of pools... ");
		rc = dlck_pool_list(&ctrl->files.list);
		CK_APPENDL_RC(ck, rc);
		if (rc != DER_SUCCESS) {
			goto err_engine_stop;
		}
		/** no files exist */
		if (d_list_empty(&ctrl->files.list)) {
			CK_PRINTF(ck, "No pools exist. Exiting...\n");
			goto err_engine_stop;
		}
	}

	CK_PRINTF(ck, "Create pools directories... ");
	rc = dlck_pool_mkdir_all(ctrl->engine.storage_path, &ctrl->files.list, ck);
	CK_APPENDL_RC(ck, rc);
	if (rc != DER_SUCCESS) {
		goto err_engine_stop;
	}

	/** allocate an array of return statuses for targets */
	D_ALLOC_ARRAY(sts, ctrl->engine.targets);
	if (sts == NULL) {
		rc = -DER_NOMEM;
		CK_PRINTFL_RC(ck, rc, "");
		goto err_engine_stop;
	}

	rc = dlck_engine_exec_all(engine, dlck_xstream_arg_alloc, ctrl, dlck_xstream_arg_free, sts,
				  exec_one, ck);
	if (rc != DER_SUCCESS) {
		goto err_free_sts;
	}

	CK_PRINTF(ck, "Stop the engine... ");
	rc = dlck_engine_stop(engine);
	if (rc == DER_SUCCESS) {
		rc = dlck_engine_fini(engine);
	}
	CK_APPENDL_RC(ck, rc);

	/** Ignore an error for now to print the collected results. */
	dlck_report_results(sts, ctrl->engine.targets, ck);
	D_FREE(sts);
	D_FREE(log_dir_template);

	/** Return the first encountered error. */
	return rc;

err_free_sts:
	D_FREE(sts);
err_engine_stop:
	if (dlck_engine_stop(engine) == DER_SUCCESS) {
		(void)dlck_engine_fini(engine);
	}
	goto err_free_template;
err_engine_fini:
	(void)dlck_engine_fini(engine);
err_free_template:
	D_FREE(log_dir_template);

	return rc;
}
