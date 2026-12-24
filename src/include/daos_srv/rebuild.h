/**
 * (C) Copyright 2017-2023 Intel Corporation.
 * (C) Copyright 2025-2026 Hewlett Packard Enterprise Development LP
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
/**
 * rebuild Server API
 */

#ifndef __DAOS_SRV_REBUILD_H__
#define __DAOS_SRV_REBUILD_H__

#include <daos_types.h>
#include <daos_srv/pool.h>

#define REBUILD_ENV            "DAOS_REBUILD"
#define REBUILD_ENV_DISABLED   "no"
#define REBUILD_WAIT_EC_PAUSE_ENV "DAOS_REBUILD_WAIT_EC_PAUSE"

/**
 * Enum values to indicate the rebuild operation that should be applied to the
 * associated targets
 */
typedef enum {
	RB_OP_REBUILD,
	RB_OP_RECLAIM,
	RB_OP_FAIL_RECLAIM,
	RB_OP_UPGRADE,
	RB_OP_NONE	= 0xffff,
} daos_rebuild_opc_t;

#define RB_OP_STR(rb_op) ((rb_op) == RB_OP_REBUILD ? "Rebuild" : \
			  (rb_op) == RB_OP_RECLAIM ? "Reclaim" : \
			  (rb_op) == RB_OP_FAIL_RECLAIM ? "Reclaim fail" : \
			  (rb_op) == RB_OP_UPGRADE ? "Upgrade" : \
			  (rb_op) == RB_OP_NONE ? "None" : \
			  "Unknown")

/* Common rebuild identifying information for INFO/DEBUG logging:
 * rb=<pool_uuid>/<rebuild_ver>/<rebuild_gen>/<opstring>
 */
#define DF_RB  "rb=" DF_UUID "/%u/%u/%s"

/* Full rebuild identifying information includes <leader_rank>/<term>
 * Instead of this, use DF_RB most of the time (use this for leader change scenarios, etc.)
 */
#define DF_RBF DF_RB " ld=%u/" DF_U64

/* arguments for log rebuild identifier given a struct rebuild_global_pool_tracker * */
#define DP_RB_RGT(rgt)                                                                             \
	DP_UUID((rgt)->rgt_pool_uuid), (rgt)->rgt_rebuild_ver, (rgt)->rgt_rebuild_gen,             \
	    RB_OP_STR((rgt)->rgt_opc)

/* arguments for log rebuild identifier given a struct rebuild_tgt_pool_tracker *rpt */
#define DP_RB_RPT(rpt)                                                                             \
	DP_UUID((rpt)->rt_pool_uuid), (rpt)->rt_rebuild_ver, (rpt)->rt_rebuild_gen,                \
	    RB_OP_STR((rpt)->rt_rebuild_op)
#define DP_RBF_RPT(rpt) DP_RB_RPT(rpt), (rpt)->rt_leader_rank, (rpt)->rt_leader_term

/* arguments for log rebuild identifier given a struct rebuild_scan_in *rsin */
#define DP_RB_RSI(rsi)                                                                             \
	DP_UUID((rsi)->rsi_pool_uuid), (rsi)->rsi_rebuild_ver, (rsi)->rsi_rebuild_gen,             \
	    RB_OP_STR((rsi)->rsi_rebuild_op)
#define DP_RBF_RSI(rsi) DP_RB_RSI(rsi), (rsi)->rsi_master_rank, (rsi)->rsi_leader_term

/* arguments for log rebuild identifier given a struct migrate_query_arg * */
#define DP_RB_MQA(mqa)                                                                             \
	DP_UUID((mqa)->pool_uuid), (mqa)->version, (mqa)->generation, RB_OP_STR((mqa)->rebuild_op)
#define DP_RBF_MQA(mqa) DP_RB_MQA(mqa), (mqa)->leader_rank, (mqa)->leader_term

/* arguments for log rebuild identifier given a struct obj_migrate_in *omi */
#define DP_RB_OMI(omi)                                                                             \
	DP_UUID((omi)->om_pool_uuid), (omi)->om_version, (omi)->om_generation,                     \
	    RB_OP_STR((omi)->om_opc)

/* arguments for log rebuild identifier given a struct migrate_pool_tls *mpt */
#define DP_RB_MPT(mpt)                                                                             \
	DP_UUID((mpt)->mpt_pool_uuid), (mpt)->mpt_version, (mpt)->mpt_generation,                  \
	    RB_OP_STR((mpt)->mpt_opc)

/* arguments for log rebuild identifier given a struct migrate_one *mro */
#define DP_RB_MRO(mro)                                                                             \
	DP_UUID((mro)->mo_pool_uuid), (mro)->mo_pool_tls_version, (mro)->mo_generation,            \
	    RB_OP_STR((mro)->mo_opc)

int
     ds_rebuild_schedule(struct ds_pool *pool, uint32_t map_ver, daos_epoch_t stable_eph,
			 uint32_t layout_version, struct pool_target_id_list *tgts,
			 daos_rebuild_opc_t rebuild_op, daos_rebuild_opc_t retry_rebuild_op,
			 uint32_t retry_map_ver, bool stop_admin, void *cur_taskp, uint64_t delay_sec);
void
    ds_rebuild_restart_if_rank_wip(uuid_t pool_uuid, d_rank_t rank, bool up, uint64_t incarnation);
int ds_rebuild_query(uuid_t pool_uuid,
		     struct daos_rebuild_status *status);
bool
ds_rebuild_pool_busy(uuid_t pool_uuid);
bool
ds_rebuild_pool_dispatched(uuid_t pool_uuid);
bool
ds_rebuild_pool_paused(uuid_t pool_uuid);
bool
ds_rebuild_pool_working(uuid_t pool_uuid);
bool
     ds_rebuild_chain_alive(uuid_t pool_uuid, uint64_t term, uint64_t seq);

void ds_rebuild_running_query(uuid_t pool_uuid, uint32_t opc, uint32_t *rebuild_ver,
			      daos_epoch_t *current_eph, uint32_t *rebuild_gen);
int
ds_rebuild_exec_hold(struct ds_pool *pool, uint32_t ver, uint32_t gen, uint64_t term, void **execp);
void
ds_rebuild_exec_put(void *exec);

/**
 * Why an execution of a rebuild task on a rank is not known to be complete although it does
 * not fail: somewhere an error was turned into success, or something was skipped, and what
 * should have been rebuilt may not be there. Bits of a mask which is only ever set, see
 * ds_rebuild_incomplete(). An error which fails the task is not one of these, and none of
 * these fails the task.
 */
enum ds_rebuild_incomplete {
	/** a fetch failed with a checksum error, the dkey is not migrated */
	DS_RB_INC_CSUM = (1U << 0),
	/** an extent which was there already was not written again, without proof that it is right
	 */
	DS_RB_INC_PARTIAL = (1U << 1),
	/** a dkey was not migrated: no source was found for it */
	DS_RB_INC_DATA_LOSS = (1U << 2),
	/** an enumeration ended: no source was found for the object */
	DS_RB_INC_ENUM_LOSS = (1U << 3),
	/** a container is not there, and it is not known that it was destroyed */
	DS_RB_INC_CONT = (1U << 4),
	/** an object of a class which is not known was skipped */
	DS_RB_INC_OCLASS = (1U << 5),
	/** the pool was being stopped and nothing was done */
	DS_RB_INC_STOPPING = (1U << 6),
	/** an enumeration ended with a reply which had less than it must have */
	DS_RB_INC_SHORT = (1U << 7),
	/** two reports of an object did not ask for the same work, the first one was used */
	DS_RB_INC_CONFLICT = (1U << 8),
	/** a target of the rank which reported for this execution does not anymore */
	DS_RB_INC_TGT_GONE = (1U << 9),
	DS_RB_INC_ALL      = (1U << 10) - 1,
};

void
ds_rebuild_incomplete(uuid_t pool_uuid, uint32_t ver, uint32_t gen, uint32_t why);
int
     ds_rebuild_regenerate_task(struct ds_pool *pool, daos_prop_t *prop, uint64_t sys_self_heal,
				bool auto_recovery, uint64_t delay_sec);
void ds_rebuild_leader_stop_all(void);
void
ds_rebuild_leader_begin(struct ds_pool *pool, d_list_t *dropped);
int
     ds_rebuild_leader_requeue(struct ds_pool *pool, d_list_t *dropped, bool requeue);
void ds_rebuild_abort(uuid_t pool_uuid, unsigned int version, uint32_t rebuild_gen,
		      uint64_t term);
int
ds_rebuild_admin_stop(struct ds_pool *pool, uint32_t force);
int
ds_rebuild_admin_start(struct ds_pool *pool, bool resume);
#endif
