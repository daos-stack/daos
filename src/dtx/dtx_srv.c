/**
 * (C) Copyright 2019-2024 Intel Corporation.
 * (C) Copyright 2025-2026 Hewlett Packard Enterprise Development LP
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
/**
 * dtx: DTX rpc service
 */
#define D_LOGFAC	DD_FAC(dtx)

#include <daos/rpc.h>
#include <daos/metrics.h>
#include <daos/btree_class.h>
#include <daos_srv/daos_engine.h>
#include <daos_srv/container.h>
#include <daos_srv/pool.h>
#include <daos_srv/vos.h>
#include <daos_srv/dtx_srv.h>
#include <gurt/telemetry_consumer.h>
#include "dtx_internal.h"

static void *
dtx_tls_init(int tags, int xs_id, int tgt_id)
{
	struct dtx_tls  *tls;
	int              rc;

	D_ALLOC_PTR(tls);
	if (tls == NULL)
		return NULL;

	/** Skip sensor setup on system xstreams */
	if (tgt_id < 0)
		return tls;

	tls->dt_agg_gen = 1;
	rc = d_tm_add_metric(&tls->dt_committable, D_TM_STATS_GAUGE,
			     "total number of committable DTX entries", "entry",
			     "io/dtx/committable/tgt_%u", tgt_id);
	if (rc != DER_SUCCESS)
		D_WARN("Failed to create DTX committable metric: " DF_RC"\n",
		       DP_RC(rc));

	rc = d_tm_add_metric(&tls->dt_dtx_leader_total, D_TM_GAUGE,
			     "total number of leader dtx in cache", "entry",
			     "mem/dtx/dtx_leader_handle_%u/tgt_%u",
			     sizeof(struct dtx_leader_handle), tgt_id);
	if (rc != DER_SUCCESS)
		D_WARN("Failed to create DTX leader metric: " DF_RC"\n",
		       DP_RC(rc));

	rc = d_tm_add_metric(&tls->dt_async_cmt_lat, D_TM_STATS_GAUGE,
			     "DTX async commit latency", "ms",
			     "io/dtx/async_cmt_lat/tgt_%u", tgt_id);
	if (rc != DER_SUCCESS)
		D_WARN("Failed to create DTX async commit latency metric: " DF_RC"\n",
		       DP_RC(rc));

	rc = d_tm_add_metric(&tls->dt_chore_retry, D_TM_COUNTER, "DTX chore retry", NULL,
			     "io/dtx/chore_retry/tgt_%u", tgt_id);
	if (rc != DER_SUCCESS)
		D_WARN("Failed to create DTX chore retry metric: " DF_RC "\n", DP_RC(rc));

	return tls;
}

static void
dtx_tls_fini(int tags, void *data)
{
	D_FREE(data);
}

struct dss_module_key dtx_module_key = {
	.dmk_tags       = DAOS_SERVER_TAG,
	.dmk_index      = -1,
	.dmk_init       = dtx_tls_init,
	.dmk_fini       = dtx_tls_fini,
};

static inline char *
dtx_opc_to_str(crt_opcode_t opc)
{
	switch (opc) {
#define X(a, b, c, d, e, f) case a: return f;
		DTX_PROTO_SRV_RPC_LIST
#undef X
	}
	return "dtx_unknown";
}

static void *
dtx_metrics_alloc(const char *path, int tgt_id)
{
	struct dtx_pool_metrics *metrics;
	uint32_t		opc;
	int			rc;

	D_ASSERT(tgt_id >= 0);

	D_ALLOC_PTR(metrics);
	if (metrics == NULL)
		return NULL;

	rc = d_tm_add_metric(&metrics->dpm_batched_degree, D_TM_GAUGE,
			     "degree of DTX entries per batched commit RPC",
			     "entries", "%s/entries/dtx_batched_degree/tgt_%u",
			     path, tgt_id);
	if (rc != DER_SUCCESS)
		D_WARN("Failed to create DTX batched degree metric: "DF_RC"\n",
		       DP_RC(rc));

	rc = d_tm_add_metric(&metrics->dpm_batched_total, D_TM_COUNTER,
			     "total DTX entries via batched commit RPC",
			     "entries", "%s/entries/dtx_batched_total/tgt_%u",
			     path, tgt_id);
	if (rc != DER_SUCCESS)
		D_WARN("Failed to create DTX batched total metric: "DF_RC"\n",
		       DP_RC(rc));

	/** Register different per-opcode counters */
	for (opc = 0; opc < DTX_PROTO_SRV_RPC_COUNT; opc++) {
		rc = d_tm_add_metric(&metrics->dpm_total[opc], D_TM_COUNTER,
				     "total number of processed DTX RPCs",
				     "ops", "%s/ops/%s/tgt_%u", path,
				     dtx_opc_to_str(opc), tgt_id);
		if (rc != DER_SUCCESS)
			D_WARN("Failed to create DTX RPC cnt metric for %s: "
			       DF_RC"\n", dtx_opc_to_str(opc), DP_RC(rc));
	}

	rc = d_tm_add_metric(&metrics->dpm_total[DTX_PROTO_SRV_RPC_COUNT], D_TM_COUNTER,
			     "total number of processed sync DTX_COMMIT", "ops",
			     "%s/ops/dtx_sync_commit/tgt_%u", path, tgt_id);
	if (rc != DER_SUCCESS)
		D_WARN("Failed to create sync DTX_COMMIT RPC cnt metric: "DF_RC"\n", DP_RC(rc));

	return metrics;
}

static void
dtx_metrics_free(void *data)
{
	D_FREE(data);
}

static int
dtx_metrics_count(void)
{
	return (sizeof(struct dtx_pool_metrics) / sizeof(struct d_tm_node_t *));
}

struct daos_module_metrics dtx_metrics = {
    .dmm_tags       = DAOS_TGT_TAG,
    .dmm_init       = dtx_metrics_alloc,
    .dmm_fini       = dtx_metrics_free,
    .dmm_nr_metrics = dtx_metrics_count,
};

static int
dtx_abort_check(struct ds_pool *pool, struct dtx_id *xid, uint32_t version, uint32_t rank,
		uint32_t tag, uint32_t opc)
{
	struct pool_domain    *dom;
	struct pool_component *comp;
	uint32_t               status = PO_COMP_ST_UNKNOWN;
	int                    rc     = 0;

	/* The engine just restarted without pool map yet. */
	if (unlikely(pool->sp_map == NULL)) {
		rc = ds_pool_map_refresh_sync(pool);
		if (rc != 0) {
			D_ERROR("No pool map for opc %u with " DF_DTI ", version %u\n", opc,
				DP_DTI(xid), version);
			return rc;
		}
	}

	ABT_rwlock_rdlock(pool->sp_lock);
	if (unlikely(pool->sp_map_version > version)) {
		dom = pool_map_find_dom_by_rank(pool->sp_map, rank);
		if (dom != NULL)
			status = dom->do_comp.co_status;

		/* Only UPIN or DRAIN target can be as the DTX leader. */
		if (status != PO_COMP_ST_UPIN && status != PO_COMP_ST_DRAIN) {
			D_ERROR("Refuse opc %u for " DF_DTI " from %u:%u, status %u, version %u\n",
				opc, DP_DTI(xid), rank, tag, status, version);
			D_GOTO(out, rc = -DER_NO_PERM);
		}

		if (unlikely(tag >= dss_tgt_nr)) {
			D_ERROR("Invalid leader %u:%u for opc %u with " DF_DTI ", version %u\n",
				rank, tag, opc, DP_DTI(xid), version);
			D_GOTO(out, rc = -DER_NO_PERM);
		}

		comp = &dom->do_targets[tag].ta_comp;
		if (comp->co_status != PO_COMP_ST_UPIN && comp->co_status != PO_COMP_ST_DRAIN) {
			D_ERROR("Refuse opc %u for " DF_DTI " from %u:%u, status %u, version %u\n",
				opc, DP_DTI(xid), rank, tag, status, version);
			D_GOTO(out, rc = -DER_NO_PERM);
		}
	}

out:
	ABT_rwlock_unlock(pool->sp_lock);
	return rc;
}

static void
dtx_handler(crt_rpc_t *rpc)
{
	struct dtx_pool_metrics	*dpm = NULL;
	struct dtx_in		*din = crt_req_get(rpc);
	struct dtx_out		*dout = crt_reply_get(rpc);
	struct ds_cont_child	*cont = NULL;
	struct dtx_id		*dtis;
	struct dtx_cos_key       dcks[DTX_REFRESH_MAX] = {0};
	uint32_t		 opc = opc_get(rpc->cr_opc);
	uint32_t		 committed = 0;
	uint32_t		*flags = NULL;
	int			*ptr;
	int			 count = DTX_YIELD_CYCLE;
	int			 i = 0;
	int			 rc1 = 0;
	int			 rc;

	rc = ds_cont_child_lookup(din->di_po_uuid, din->di_co_uuid, &cont);
	if (rc != 0) {
		D_ERROR("Failed to locate pool="DF_UUID" cont="DF_UUID
			" for DTX rpc %u: rc = "DF_RC"\n",
			DP_UUID(din->di_po_uuid), DP_UUID(din->di_co_uuid),
			opc, DP_RC(rc));
		goto out;
	}

	dpm = cont->sc_pool->spc_metrics[DAOS_DTX_MODULE];

	switch (opc) {
	case DTX_COMMIT: {
		uint64_t	opc_cnt = 0;
		uint64_t	ent_cnt = 0;

		if (DAOS_FAIL_CHECK(DAOS_DTX_MISS_COMMIT))
			break;

		if (unlikely(din->di_epoch == 1))
			D_GOTO(out, rc = -DER_IO);

		/*
		 * The count of DTX entries will not exceed DTX_THRESHOLD_COUNT, that
		 * is guaranteed by the caller. Even if some wrong number was offered
		 * (via network), dtx_commit_large will handle related cases properly.
		 */
		rc1 = dtx_commit_large(cont->sc_hdl, (struct dtx_id *)din->di_dtx_array.ca_arrays,
				       (int)din->di_dtx_array.ca_count, false, NULL);
		if (rc1 < 0)
			D_GOTO(out, rc = rc1);

		committed += rc1;

		if (din->di_flags.ca_count > 0)
			flags = din->di_flags.ca_arrays;

		if (flags != NULL && (*flags & DRF_SYNC_COMMIT)) {
			D_ASSERT(din->di_dtx_array.ca_count == 1);
			d_tm_inc_counter(dpm->dpm_total[DTX_PROTO_SRV_RPC_COUNT], 1);
		} else {
			d_tm_inc_counter(dpm->dpm_batched_total,
					 din->di_dtx_array.ca_count);
			rc1 = d_tm_get_counter(NULL, &ent_cnt, dpm->dpm_batched_total);
			D_ASSERT(rc1 == DER_SUCCESS);

			rc1 = d_tm_get_counter(NULL, &opc_cnt, dpm->dpm_total[opc]);
			D_ASSERT(rc1 == DER_SUCCESS);

			d_tm_set_gauge(dpm->dpm_batched_degree, ent_cnt / (opc_cnt + 1));
		}

		break;
	}
	case DTX_ABORT:
		rc = dtx_abort_check(cont->sc_pool->spc_pool,
				     (struct dtx_id *)din->di_dtx_array.ca_arrays, din->di_version,
				     din->di_led_rank, din->di_led_tag, DTX_ABORT);
		if (rc != 0)
			goto out;

		if (DAOS_FAIL_CHECK(DAOS_DTX_MISS_ABORT))
			break;

		if (din->di_epoch != 0) {
			/* Currently, only support to abort single DTX. */
			if (din->di_dtx_array.ca_count != 1)
				D_GOTO(out, rc = -DER_PROTO);

			rc = vos_dtx_abort(cont->sc_hdl,
					   (struct dtx_id *)din->di_dtx_array.ca_arrays,
					   din->di_epoch, din->di_version);
		} else {
			rc = vos_dtx_set_flags(cont->sc_hdl,
					       (struct dtx_id *)din->di_dtx_array.ca_arrays,
					       din->di_dtx_array.ca_count, DTE_CORRUPTED);
		}
		break;
	case DTX_CHECK:
		/* Currently, only support to check single DTX state. */
		if (din->di_dtx_array.ca_count != 1)
			D_GOTO(out, rc = -DER_PROTO);

		rc = vos_dtx_check(cont->sc_hdl, din->di_dtx_array.ca_arrays, NULL,
				   &din->di_version, NULL, DCI_RESYNC_FOLLOWER);
		if (rc == -DER_INPROGRESS && !dtx_cont_opened(cont)) {
			/* Trigger DTX re-index for subsequent (retry) DTX_CHECK. */
			rc1 = start_dtx_reindex_ult(cont);
			if (rc1 != 0)
				D_ERROR(DF_UUID": Failed to trigger DTX reindex: "DF_RC"\n",
					DP_UUID(cont->sc_uuid), DP_RC(rc1));
		}

		break;
	case DTX_REFRESH:
		count = din->di_dtx_array.ca_count;
		if (count == 0)
			D_GOTO(out, rc = 0);

		if (count > DTX_REFRESH_MAX)
			D_GOTO(out, rc = -DER_PROTO);

		D_ALLOC(dout->do_sub_rets.ca_arrays, sizeof(int32_t) * count);
		if (dout->do_sub_rets.ca_arrays == NULL)
			D_GOTO(out, rc = -DER_NOMEM);

		dout->do_sub_rets.ca_count = count;

		if (DAOS_FAIL_CHECK(DAOS_DTX_UNCERTAIN)) {
			for (i = 0; i < count; i++) {
				ptr = (int *)dout->do_sub_rets.ca_arrays + i;
				*ptr = -DER_TX_UNCERTAIN;
			}

			D_GOTO(out, rc = 0);
		}

		/* REFRESH sponsor needs to offer valid version instead of zero. */
		if (unlikely(din->di_version == 0))
			D_GOTO(out, rc = -DER_INVAL);

		flags = din->di_flags.ca_arrays;

		for (i = 0, rc1 = 0; i < count; i++) {
			ptr = (int *)dout->do_sub_rets.ca_arrays + i;
			dtis = (struct dtx_id *)din->di_dtx_array.ca_arrays + i;
			*ptr = vos_dtx_check(cont->sc_hdl, dtis, NULL, &din->di_version, &dcks[i],
					     DCI_REFRESH);
			if (*ptr == -DER_NONEXIST && !(flags[i] & DRF_INITIAL_LEADER)) {
				struct dtx_stat		stat = { 0 };

				/* dtx_id::dti_hlc is client side time stamp. If it is
				 * older than the time of the most new DTX entry that
				 * has been aggregated, then it may has been removed by
				 * DTX aggregation. Under such case, return -DER_TX_UNCERTAIN.
				 */
				vos_dtx_stat(cont->sc_hdl, &stat, DSF_SKIP_BAD);
				if (dtis->dti_hlc <= stat.dtx_newest_aggregated) {
					D_WARN("Not sure about whether the old DTX "
					       DF_DTI" is committed or not: %lu/%lu\n",
					       DP_DTI(dtis), dtis->dti_hlc,
					       stat.dtx_newest_aggregated);
					*ptr = -DER_TX_UNCERTAIN;
				}
			} else if (*ptr == DTX_ST_INITED) {
				/* Leader is in progress, it is not important whether ready or not.
				 * Return DTX_ST_PREPARED to the remote non-leader to handle it as
				 * non-committable case. If we directly return DTX_ST_INITED, then
				 * it will cause interoperability trouble if remote server is old.
				 */
				*ptr = DTX_ST_PREPARED;
			} else if (*ptr == DTX_ST_COMMITTABLE) {
				/* Higher priority for the DTX, then it can be committed ASAP. */
				dtx_cos_prio(cont, dtis, &dcks[i].oid, dcks[i].dkey_hash);
			}
		}
		break;
	default:
		rc = -DER_INVAL;
		break;
	}

out:
	D_DEBUG(DB_TRACE, "Handle DTX ("DF_DTI") rpc %u, count %d, epoch "
		DF_X64" : rc = "DF_RC"\n",
		DP_DTI(din->di_dtx_array.ca_arrays), opc,
		(int)din->di_dtx_array.ca_count, din->di_epoch, DP_RC(rc));

	dout->do_status = rc;
	/* For DTX_COMMIT, it is the count of real committed DTX entries. */
	dout->do_misc = committed;
	rc            = crt_reply_send_input_free(rpc);
	if (rc != 0)
		D_ERROR("send reply failed for DTX rpc %u: rc = "DF_RC"\n", opc,
			DP_RC(rc));

	if (likely(dpm != NULL))
		d_tm_inc_counter(dpm->dpm_total[opc], 1);

	D_FREE(dout->do_sub_rets.ca_arrays);
	dout->do_sub_rets.ca_count = 0;

	if (cont != NULL)
		ds_cont_child_put(cont);
}

/* Load the MBS for the collective DTX on the given local VOS target, and generate the bitmap. */
static int
dtx_coll_prep_on_tgt(crt_rpc_t *rpc, uint32_t tgt_id, struct dtx_coll_prep_args *dcpa)
{
	int rc;

	dcpa->dcpa_rpc = rpc;
	rc             = ABT_future_create(1, NULL, &dcpa->dcpa_future);
	if (rc != ABT_SUCCESS) {
		D_ERROR("ABT_future_create failed: rc = %d\n", rc);
		return dss_abterr2der(rc);
	}

	rc = dss_ult_create(dtx_coll_prep_ult, dcpa, DSS_XS_VOS, tgt_id, 0, NULL);
	if (rc != 0) {
		ABT_future_free(&dcpa->dcpa_future);
		DL_ERROR(rc, "Failed to create ult on XS %u", tgt_id);
		return rc;
	}

	rc = ABT_future_wait(dcpa->dcpa_future);
	D_ASSERT(rc == ABT_SUCCESS);

	ABT_future_free(&dcpa->dcpa_future);

	return 0;
}

/*
 * The hint VOS target has no DTX entry, then the MBS is unknown, and all local VOS targets
 * have been checked, including the ones that are not the participants of the DTX. So the
 * -DER_NONEXIST from some target cannot be trusted directly.
 *
 * Return false if the MBS is found on another local VOS target, then the caller needs to
 * merge the results based on the bitmap in dcpa::dcpa_dce. Otherwise, return true with the
 * final status. Do not return -DER_INPROGRESS unless the status can be changed some time
 * later, otherwise, the DTX resync leader will retry for ever.
 */
static bool
dtx_coll_force_check(crt_rpc_t *rpc, struct dtx_coll_prep_args *dcpa, int *results, int len,
		     int *status)
{
	int  tgt  = -1;
	int  err  = 0;
	bool busy = false;
	bool aged = false;
	int  rc;
	int  i;

	for (i = 0; i < len; i++) {
		switch (results[i]) {
		case DTX_ST_COMMITTED:
		case DTX_ST_COMMITTABLE:
			/* As long as one target has committed, then the DTX is committable. */
			D_GOTO(out, rc = results[i]);
		case DTX_ST_PREPARED:
		case DTX_ST_CORRUPTED:
			if (tgt < 0)
				tgt = i;
			break;
		case -DER_NONEXIST:
			break;
		case -DER_EP_OLD:
			/* May have been committed and then aggregated, see dtx_coll_local_one(). */
			aged = true;
			break;
		case -DER_INPROGRESS:
			/* DTX re-index, commit or abort is in processing. */
			busy = true;
			break;
		default:
			if (err == 0)
				err = results[i] < 0 ? results[i] : -DER_IO;
			break;
		}
	}

	if (tgt >= 0) {
		/* The hint may be stale, load the MBS from the target that has the DTX entry. */
		rc = dtx_coll_prep_on_tgt(rpc, tgt, dcpa);
		if (rc != 0)
			goto out;

		switch (dcpa->dcpa_result) {
		case 0:
			D_ASSERT(dcpa->dcpa_dce != NULL);

			/* All local shards are either migrated or not suitable for check. */
			if (unlikely(dcpa->dcpa_dce->dce_bitmap == NULL))
				D_GOTO(out, rc = DTX_ST_PREPARED);

			return false;
		case 1:
			D_GOTO(out, rc = DTX_ST_COMMITTED);
		case -DER_NONEXIST:
			/* Committed or aborted by race, the next check will get it. */
			D_GOTO(out, rc = -DER_INPROGRESS);
		default:
			D_GOTO(out, rc = dcpa->dcpa_result < 0 ? dcpa->dcpa_result : -DER_IO);
		}
	}

	if (busy)
		rc = -DER_INPROGRESS;
	else if (err != 0)
		/* Not sure about the DTX status on some target, the leader will skip the DTX. */
		rc = err;
	else if (aged)
		/*
		 * No local target has the DTX entry, but it is old enough to have been committed
		 * and then aggregated on some target. That will not be changed in the future, so
		 * do not ask the leader to retry.
		 */
		rc = -DER_TX_UNCERTAIN;
	else
		/*
		 * None of the local targets has the DTX (neither active nor committed, and all
		 * the committed DTX tables have been indexed), and the DTX is newer than the
		 * newest aggregated one on each of them, then the DTX was never prepared on this
		 * rank, for example the engine was restarted before the collective RPC arrived.
		 */
		rc = -DER_NONEXIST;

out:
	*status = rc;
	return true;
}

static void
dtx_coll_handler(crt_rpc_t *rpc)
{
	struct dtx_coll_in		*dci = crt_req_get(rpc);
	struct dtx_coll_out		*dco = crt_reply_get(rpc);
	struct dtx_coll_prep_args	 dcpa = { 0 };
	d_rank_t			 myrank = dss_self_rank();
	uint32_t			 bitmap_sz = 0;
	uint32_t			 opc = opc_get(rpc->cr_opc);
	uint8_t				*hints = dci->dci_hints.ca_arrays;
	uint8_t				*bitmap = NULL;
	int				*results = NULL;
	bool				 force_check = false;
	int				 len;
	int				 rc;
	int				 i;
	struct ds_pool                  *pool = NULL;

	D_ASSERT(hints != NULL);

	if (unlikely(dci->dci_hints.ca_count != dci->dci_max_rank - dci->dci_min_rank + 1)) {
		D_ERROR("On-wire data corruption: hints_cnt %u, max_rank %u, min_rank %u\n",
			(uint32_t)dci->dci_hints.ca_count, dci->dci_max_rank, dci->dci_min_rank);
		D_GOTO(out, rc = -DER_INVAL);
	}

	if (unlikely(myrank < dci->dci_min_rank || myrank > dci->dci_max_rank)) {
		D_ERROR("On-wire data corruption: myrank %u, max_rank %u, min_rank %u\n", myrank,
			dci->dci_max_rank, dci->dci_min_rank);
		D_GOTO(out, rc = -DER_INVAL);
	}

	if (opc == DTX_COLL_ABORT) {
		rc = ds_pool_lookup(dci->dci_po_uuid, &pool);
		if (rc != 0)
			goto out;

		rc = dtx_abort_check(pool, &dci->dci_xid, dci->dci_version, dci->dci_led_rank,
				     dci->dci_led_tag, DTX_COLL_ABORT);
		if (rc != 0)
			goto out;
	}

	D_DEBUG(DB_TRACE, "Handling collective DTX PRC %u on rank %d for " DF_DTI " with hint %d\n",
		opc, myrank, DP_DTI(&dci->dci_xid), (int)hints[myrank - dci->dci_min_rank]);

	rc = dtx_coll_prep_on_tgt(rpc, hints[myrank - dci->dci_min_rank], &dcpa);
	if (rc != 0)
		goto out;

	switch (dcpa.dcpa_result) {
	case 0:
		D_ASSERT(dcpa.dcpa_dce != NULL);

		if (unlikely(dcpa.dcpa_dce->dce_bitmap == NULL))
			/*
			 * For DTX check, if all local shards are either migrated or
			 * not suitable for check, then assume that they are prepared.
			 * For other cases, DTX commit or abort, the bitmap should not
			 * be empty, so there must be some data corruption if empty.
			 */
			D_GOTO(out, rc = (opc == DTX_COLL_CHECK) ? DTX_ST_PREPARED : -DER_IO);

		bitmap = dcpa.dcpa_dce->dce_bitmap;
		bitmap_sz = dcpa.dcpa_dce->dce_bitmap_sz;
		break;
	case 1:
		/* The DTX has been committed, then depends on the RPC type. */
		if (opc == DTX_COLL_ABORT) {
			D_ERROR("NOT allow to abort committed DTX "DF_DTI"\n",
				DP_DTI(&dci->dci_xid));
			D_GOTO(out, rc = -DER_NO_PERM);
		}

		if (opc == DTX_COLL_CHECK)
			D_GOTO(out, rc = DTX_ST_COMMITTED);

		D_ASSERT(opc == DTX_COLL_COMMIT);
		/*
		 * We do not know whether the DTX on the other VOS targets has been committed
		 * or not, let's continue the commit on the other local VOS targets by force.
		 */
		break;
	case -DER_INPROGRESS:
		/* Fall through. */
	case -DER_NONEXIST:
		/* The shard on the hint VOS target may not exist, then depends on the RPC type. */
		if (opc == DTX_COLL_CHECK)
			force_check = true;
		/*
		 * It is unknown whether the DTX on the other VOS targets has been committed/aborted
		 * or not, let's continue related operation on the other local VOS targets by force.
		 */
		break;
	default:
		D_ASSERTF(dcpa.dcpa_result < 0, "Unexpected result when load MBS for DTX "
			  DF_DTI": "DF_RC"\n", DP_DTI(&dci->dci_xid), DP_RC(dcpa.dcpa_result));
		D_GOTO(out, rc = dcpa.dcpa_result);
	}

	len = dtx_coll_local_exec(dci->dci_po_uuid, dci->dci_co_uuid, &dci->dci_xid, dci->dci_epoch,
				  dci->dci_version, opc, bitmap_sz, bitmap, &results);
	if (len < 0)
		D_GOTO(out, rc = len);

	if (opc == DTX_COLL_CHECK) {
		if (force_check) {
			if (dtx_coll_force_check(rpc, &dcpa, results, len, &rc))
				goto out;

			/* Found the MBS on another local target, only trust the participants. */
			bitmap = dcpa.dcpa_dce->dce_bitmap;
			rc     = 0;
		}

		for (i = 0; i < len; i++) {
			if (bitmap != NULL && isclr(bitmap, i))
				continue;

			/* See dtx_coll_local_one() for -DER_EP_OLD. */
			if (results[i] == -DER_EP_OLD)
				results[i] = -DER_NONEXIST;
			dtx_merge_check_result(&rc, results[i]);
		}
	} else {
		for (i = 0; i < len; i++) {
			if (bitmap == NULL || isset(bitmap, i)) {
				if (results[i] >= 0)
					dco->dco_misc += results[i];
				else if (results[i] != -DER_NONEXIST && rc == 0)
					rc = results[i];
			}
		}
	}

out:
	if (pool != NULL)
		ds_pool_put(pool);

	D_CDEBUG(rc < 0, DLOG_ERR, DB_TRACE,
		 "Handled collective DTX PRC %u on rank %u for "DF_DTI" in "
		 DF_UUID"/"DF_UUID": "DF_RC"\n", opc, myrank, DP_DTI(&dci->dci_xid),
		 DP_UUID(dci->dci_po_uuid), DP_UUID(dci->dci_co_uuid), DP_RC(rc));

	dco->dco_status = rc;
	rc = crt_reply_send(rpc);
	if (rc < 0)
		D_ERROR("Failed to send collective RPC %p reply: "DF_RC"\n", rpc, DP_RC(rc));

	dtx_coll_entry_put(dcpa.dcpa_dce);
	D_FREE(results);
}

static int
dtx_init(void)
{
	int	rc;

	dtx_agg_thd_cnt_up = DTX_AGG_THD_CNT_DEF;
	d_getenv_uint32_t("DAOS_DTX_AGG_THD_CNT", &dtx_agg_thd_cnt_up);
	if (dtx_agg_thd_cnt_up < DTX_AGG_THD_CNT_MIN || dtx_agg_thd_cnt_up > DTX_AGG_THD_CNT_MAX) {
		D_WARN("Invalid DTX aggregation count threshold %u, the valid range is [%u, %u], "
		       "use the default value %u\n", dtx_agg_thd_cnt_up, DTX_AGG_THD_CNT_MIN,
		       DTX_AGG_THD_CNT_MAX, DTX_AGG_THD_CNT_DEF);
		dtx_agg_thd_cnt_up = DTX_AGG_THD_CNT_DEF;
	}

	dtx_agg_thd_cnt_lo = dtx_agg_thd_cnt_up * 19 / 20;
	D_INFO("Set DTX aggregation count threshold as %u (entries)\n", dtx_agg_thd_cnt_up);

	dtx_agg_thd_age_up = DTX_AGG_THD_AGE_DEF;
	d_getenv_uint32_t("DAOS_DTX_AGG_THD_AGE", &dtx_agg_thd_age_up);
	if (dtx_agg_thd_age_up < DTX_AGG_THD_AGE_MIN || dtx_agg_thd_age_up > DTX_AGG_THD_AGE_MAX) {
		D_WARN("Invalid DTX aggregation age threshold %u, the valid range is [%u, %u], "
		       "use the default value %u\n", dtx_agg_thd_age_up, DTX_AGG_THD_AGE_MIN,
		       DTX_AGG_THD_AGE_MAX, DTX_AGG_THD_AGE_DEF);
		dtx_agg_thd_age_up = DTX_AGG_THD_AGE_DEF;
	}

	dtx_agg_thd_age_lo = dtx_agg_thd_age_up * 19 / 20;
	D_INFO("Set DTX aggregation time threshold as %u (seconds)\n", dtx_agg_thd_age_up);

	dtx_batched_ult_max = DTX_BATCHED_ULT_DEF;
	d_getenv_uint32_t("DAOS_DTX_BATCHED_ULT_MAX", &dtx_batched_ult_max);
	D_INFO("Set the max count of DTX batched commit ULTs as %d\n", dtx_batched_ult_max);

	rc = dbtree_class_register(DBTREE_CLASS_DTX_CF,
				   BTR_FEAT_UINT_KEY | BTR_FEAT_DYNAMIC_ROOT,
				   &dbtree_dtx_cf_ops);
	if (rc == 0)
		rc = dbtree_class_register(DBTREE_CLASS_DTX_COS, 0,
					   &dtx_btr_cos_ops);

	return rc;
}

static int
dtx_fini(void)
{
	return 0;
}

static int
dtx_setup(void)
{
	int	rc;

	rc = dss_ult_create_all(dtx_batched_commit, NULL, true);
	if (rc != 0) {
		D_ERROR("Failed to create DTX batched commit ULT: "DF_RC"\n", DP_RC(rc));
		return rc;
	}

	rc = dss_ult_create_all(dtx_aggregation_main, NULL, true);
	if (rc != 0)
		D_ERROR("Failed to create DTX aggregation ULT: "DF_RC"\n", DP_RC(rc));

	return rc;
}

#define X(a, b, c, d, e, f)	\
{				\
	.dr_opc       = a,	\
	.dr_hdlr      = d,	\
	.dr_corpc_ops = e,	\
},

static struct daos_rpc_handler dtx_handlers[] = {
	DTX_PROTO_SRV_RPC_LIST
};

#undef X

struct dss_module dtx_module = {
    .sm_name        = "dtx",
    .sm_mod_id      = DAOS_DTX_MODULE,
    .sm_ver         = DAOS_DTX_VERSION,
    .sm_proto_count = 1,
    .sm_init        = dtx_init,
    .sm_fini        = dtx_fini,
    .sm_setup       = dtx_setup,
    .sm_proto_fmt   = {&dtx_proto_fmt},
    .sm_cli_count   = {0},
    .sm_handlers    = {dtx_handlers},
    .sm_key         = &dtx_module_key,
    .sm_metrics     = &dtx_metrics,
};

DEFINE_RPC_PROTOCOL(dtx, DAOS_DTX_MODULE);
