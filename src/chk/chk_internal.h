/**
 * (C) Copyright 2022-2024 Intel Corporation.
 * (C) Copyright 2025-2027 Hewlett Packard Enterprise Development LP
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */

/**
 * DAOS global consistency checker RPC Protocol Definitions
 */

#ifndef __CHK_INTERNAL_H__
#define __CHK_INTERNAL_H__

#include <abt.h>
#include <uuid/uuid.h>
#include <daos/rpc.h>
#include <daos/btree.h>
#include <daos/object.h>
#include <daos/sys_db.h>
#include <daos/control_types.h>
#include <daos_srv/iv.h>
#include <daos_srv/rsvc.h>
#include <daos_srv/pool.h>
#include <daos_srv/daos_chk.h>
#include <daos_srv/daos_engine.h>

#include <cart/rpc_gen_macros.h>

#include "chk.pb-c.h"

/*
 * RPC operation codes
 *
 * These are for daos_rpc::dr_opc and DAOS_RPC_OPCODE(opc, ...) rather than
 * crt_req_create(..., opc, ...). See daos/rpc.h.
 * Please increment DAOS_CHK_VERSION whenever the protocol is changed.
 */

/* clang-format off */
#define CHK_PROTO_SRV_RPC_LIST									\
	X(CHK_START,										\
		0,	&CQF_chk_start,		ds_chk_start_hdlr,	&chk_start_co_ops),	\
	X(CHK_STOP,										\
		0,	&CQF_chk_stop,		ds_chk_stop_hdlr,	&chk_stop_co_ops),	\
	X(CHK_QUERY,										\
		0,	&CQF_chk_query,		ds_chk_query_hdlr,	&chk_query_co_ops),	\
	X(CHK_MARK,										\
		0,	&CQF_chk_mark,		ds_chk_mark_hdlr,	&chk_mark_co_ops),	\
	X(CHK_ACT,										\
		0,	&CQF_chk_act,		ds_chk_act_hdlr,	NULL),	                \
	X(CHK_CONT_LIST,									\
		0,	&CQF_chk_cont_list,	ds_chk_cont_list_hdlr,	&chk_cont_list_co_ops),	\
	X(CHK_POOL_START,									\
		0,	&CQF_chk_pool_start,	ds_chk_pool_start_hdlr,	&chk_pool_start_co_ops),\
	X(CHK_POOL_MBS,										\
		0,	&CQF_chk_pool_mbs,	ds_chk_pool_mbs_hdlr,	NULL),			\
	X(CHK_REPORT,										\
		0,	&CQF_chk_report,	ds_chk_report_hdlr,	NULL),			\
	X(CHK_REJOIN,										\
		0,	&CQF_chk_rejoin,	ds_chk_rejoin_hdlr,	NULL),			\
	X(CHK_SET_POLICY,									\
		0,	&CQF_chk_set_policy,	ds_chk_set_policy_hdlr,	&chk_set_policy_co_ops),\
	X(CHK_POOL_MAP,										\
		0,	&CQF_chk_pool_map,	ds_chk_pool_map_hdlr,	NULL)
/* clang-format on */

/* Define for RPC enum population below */
#define X(a, b, c, d, e) a

enum chk_rpc_opc {
	CHK_PROTO_SRV_RPC_LIST,
	CHK_PROTO_SRV_RPC_COUNT,
};

#undef X

struct chk_pool_mbs {
	d_rank_t	 cpm_rank;
	uint32_t	 cpm_tgt_nr;
	uint32_t	*cpm_tgt_status;
};

/* clang-format off */
/*
 * CHK_START:
 * From check leader to check engine to start the check instance on specified pool(s) or all pools.
 */
#define DAOS_ISEQ_CHK_START							\
	((uint64_t)		(csi_gen)		CRT_VAR)		\
	((uint32_t)		(csi_flags)		CRT_VAR)		\
	((int32_t)		(csi_ns_ver)		CRT_VAR)		\
	((d_rank_t)		(csi_leader_rank)	CRT_VAR)		\
	((uint32_t)		(csi_api_flags)		CRT_VAR)		\
	((uuid_t)		(csi_iv_uuid)		CRT_VAR)		\
	((d_rank_t)		(csi_ranks)		CRT_ARRAY)		\
	((struct chk_policy)	(csi_policies)		CRT_ARRAY)		\
	((uuid_t)		(csi_uuids)		CRT_ARRAY)

#define DAOS_OSEQ_CHK_START							\
	((int32_t)		(cso_status)		CRT_VAR)		\
	((uint32_t)		(cso_rank_cap)		CRT_VAR)		\
	((uint32_t)		(cso_clue_cap)		CRT_VAR)		\
	((int32_t)		(cso_padding)		CRT_VAR)		\
	((d_rank_t)		(cso_cmp_ranks)		CRT_ARRAY)		\
	((struct ds_pool_clue)	(cso_clues)		CRT_ARRAY)

CRT_RPC_DECLARE(chk_start, DAOS_ISEQ_CHK_START, DAOS_OSEQ_CHK_START);

/*
 * CHK_STOP:
 * From check leader to check engine to stop the check instance on specified pools(s) or all pools.
 */
#define DAOS_ISEQ_CHK_STOP							\
	((uint64_t)		(csi_gen)		CRT_VAR)		\
	((uuid_t)		(csi_uuids)		CRT_ARRAY)

#define DAOS_OSEQ_CHK_STOP							\
	((int32_t)		(cso_status)		CRT_VAR)		\
	((uint32_t)		(cso_flags)		CRT_VAR)		\
	((uint32_t)		(cso_cap)		CRT_VAR)		\
	((int32_t)		(cso_padding)		CRT_VAR)		\
	((d_rank_t)		(cso_ranks)		CRT_ARRAY)

CRT_RPC_DECLARE(chk_stop, DAOS_ISEQ_CHK_STOP, DAOS_OSEQ_CHK_STOP);

/*
 * CHK_QUERY:
 * From check leader to check engine to query the check process for specified pools(s) or all pools.
 */
#define DAOS_ISEQ_CHK_QUERY							\
	((uint64_t)		(cqi_gen)		CRT_VAR)		\
	((uuid_t)		(cqi_uuids)		CRT_ARRAY)

#define DAOS_OSEQ_CHK_QUERY							\
	((int32_t)			(cqo_status)		CRT_VAR)	\
	((uint32_t)			(cqo_cap)		CRT_VAR)	\
	((uint32_t)			(cqo_ins_status)	CRT_VAR)	\
	((uint32_t)			(cqo_ins_phase)		CRT_VAR)	\
	((uint64_t)			(cqo_gen)		CRT_VAR)	\
	((struct chk_query_pool_shard)	(cqo_shards)		CRT_ARRAY)

CRT_RPC_DECLARE(chk_query, DAOS_ISEQ_CHK_QUERY, DAOS_OSEQ_CHK_QUERY);

/*
 * CHK_MARK:
 * From check leader to check engine to notify the event (enum chk_rank_event) for some rank.
 *
 * Only discard removes persistent membership. Temporary loss excludes the rank from
 * live collectives until it rejoins.
 */
#define DAOS_ISEQ_CHK_MARK							\
	((uint64_t)		(cmi_gen)		CRT_VAR)		\
	((d_rank_t)		(cmi_rank)		CRT_VAR)		\
	((uint32_t)		(cmi_version)		CRT_VAR)		\
	((uint32_t)		(cmi_event)		CRT_VAR)		\
	((uint32_t)		(cmi_padding)		CRT_VAR)

#define DAOS_OSEQ_CHK_MARK							\
	((int32_t)		(cmo_status)		CRT_VAR)		\
	((uint32_t)		(cmo_padding)		CRT_VAR)

CRT_RPC_DECLARE(chk_mark, DAOS_ISEQ_CHK_MARK, DAOS_OSEQ_CHK_MARK);

/*
 * CHK_ACT: obsolete - DAOS-18674.
 * From check leader to check engine to execute the admin specified repair action for former
 * reported inconsistency under interaction mode.
 */
#define DAOS_ISEQ_CHK_ACT							\
	((uint64_t)		(cai_gen)		CRT_VAR)		\
	((uint64_t)		(cai_seq)		CRT_VAR)		\
	((uint32_t)		(cai_cla)		CRT_VAR)		\
	((uint32_t)		(cai_act)		CRT_VAR)		\
	((uint32_t)		(cai_flags)		CRT_VAR)		\
	((uint32_t)		(cai_padding)		CRT_VAR)

#define DAOS_OSEQ_CHK_ACT							\
	((int32_t)		(cao_status)		CRT_VAR)		\
	((uint32_t)		(cao_padding)		CRT_VAR)

CRT_RPC_DECLARE(chk_act, DAOS_ISEQ_CHK_ACT, DAOS_OSEQ_CHK_ACT);

/*
 * CHK_CONT_LIST:
 * From PS leader to check engine to get containers list.
 */
#define DAOS_ISEQ_CHK_CONT_LIST							\
	((uint64_t)		(ccli_gen)		CRT_VAR)		\
	((d_rank_t)		(ccli_rank)		CRT_VAR)		\
	((uint32_t)		(ccli_padding)		CRT_VAR)		\
	((uuid_t)		(ccli_pool)		CRT_VAR)

#define DAOS_OSEQ_CHK_CONT_LIST							\
	((int32_t)		(cclo_status)		CRT_VAR)		\
	((uint32_t)		(cclo_cap)		CRT_VAR)		\
	((uuid_t)		(cclo_conts)		CRT_ARRAY)

CRT_RPC_DECLARE(chk_cont_list, DAOS_ISEQ_CHK_CONT_LIST, DAOS_OSEQ_CHK_CONT_LIST);

/*
 * CHK_POOL_START:
 * From check leader to check engine to start the pool shard.
 */
#define DAOS_ISEQ_CHK_POOL_START						\
	((uint64_t)		(cpsi_gen)		CRT_VAR)		\
	((uuid_t)		(cpsi_pool)		CRT_VAR)		\
	((uint32_t)		(cpsi_phase)		CRT_VAR)		\
	((uint32_t)		(cpsi_flags)		CRT_VAR)

#define DAOS_OSEQ_CHK_POOL_START						\
	((int32_t)		(cpso_status)		CRT_VAR)		\
	((uint32_t)		(cpso_rank)		CRT_VAR)

CRT_RPC_DECLARE(chk_pool_start, DAOS_ISEQ_CHK_POOL_START, DAOS_OSEQ_CHK_POOL_START);

/*
 * CHK_POOL_MBS:
 * From check leader to check engine to notify the pool members.
 */
#define DAOS_ISEQ_CHK_POOL_MBS							\
	((uint64_t)		(cpmi_gen)		CRT_VAR)		\
	((uuid_t)		(cpmi_pool)		CRT_VAR)		\
	((uint32_t)		(cpmi_flags)		CRT_VAR)		\
	((uint32_t)		(cpmi_phase)		CRT_VAR)		\
	((d_string_t)		(cpmi_label)		CRT_VAR)		\
	((uint64_t)		(cpmi_label_seq)	CRT_VAR)		\
	((struct chk_pool_mbs)	(cpmi_targets)		CRT_ARRAY)		\

#define DAOS_OSEQ_CHK_POOL_MBS							\
	((int32_t)		(cpmo_status)		CRT_VAR)		\
	((uint32_t)		(cpmo_padding)		CRT_VAR)		\
	((struct rsvc_hint)	(cpmo_hint)		CRT_VAR)

CRT_RPC_DECLARE(chk_pool_mbs, DAOS_ISEQ_CHK_POOL_MBS, DAOS_OSEQ_CHK_POOL_MBS);

/*
 * CHK_REPORT: obsolete - DAOS-18674.
 * From check engine to check leader to report the inconsistency and related repair action
 * and result. It can require to interact with the admin to make decision for how to handle
 * the inconsistency.
 */
#define DAOS_ISEQ_CHK_REPORT							\
	((uint64_t)		(cri_gen)		CRT_VAR)		\
	((uint32_t)		(cri_ics_class)		CRT_VAR)		\
	((uint32_t)		(cri_ics_action)	CRT_VAR)		\
	((int32_t)		(cri_ics_result)	CRT_VAR)		\
	((d_rank_t)		(cri_rank)		CRT_VAR)		\
	((uint32_t)		(cri_target)		CRT_VAR)		\
	((uint32_t)		(cri_padding)		CRT_VAR)		\
	((uint64_t)		(cri_seq)		CRT_VAR)		\
	((uuid_t)		(cri_pool)		CRT_VAR)		\
	((d_string_t)		(cri_pool_label)	CRT_VAR)		\
	((uuid_t)		(cri_cont)		CRT_VAR)		\
	((d_string_t)		(cri_cont_label)	CRT_VAR)		\
	((daos_unit_oid_t)	(cri_obj)		CRT_RAW)		\
	((daos_key_t)		(cri_dkey)		CRT_VAR)		\
	((daos_key_t)		(cri_akey)		CRT_VAR)		\
	((d_string_t)		(cri_msg)		CRT_VAR)		\
	((uint32_t)		(cri_options)		CRT_ARRAY)		\
	((d_sg_list_t)		(cri_details)		CRT_ARRAY)

#define DAOS_OSEQ_CHK_REPORT							\
	((int32_t)		(cro_status)		CRT_VAR)		\
	((uint32_t)		(cro_padding)		CRT_VAR)		\

CRT_RPC_DECLARE(chk_report, DAOS_ISEQ_CHK_REPORT, DAOS_OSEQ_CHK_REPORT);

/*
 * CHK_REJOIN:
 * From check engine to check leader to require rejoin former check instance after the engine
 * restart under check mode.
 */
#define DAOS_ISEQ_CHK_REJOIN							\
	((uint64_t)		(cri_gen)		CRT_VAR)		\
	((d_rank_t)		(cri_rank)		CRT_VAR)		\
	((uint32_t)		(cri_ready)		CRT_VAR)		\
	((uuid_t)		(cri_iv_uuid)		CRT_VAR)

#define DAOS_OSEQ_CHK_REJOIN							\
	((int32_t)		(cro_status)		CRT_VAR)		\
	((uint32_t)		(cro_flags)		CRT_VAR)		\
	((uint32_t)		(cro_ns_ver)		CRT_VAR)		\
	((uint32_t)		(cro_padding)		CRT_VAR)		\
	((d_rank_t)		(cro_ranks)		CRT_ARRAY)		\
	((uuid_t)		(cro_pools)		CRT_ARRAY)

CRT_RPC_DECLARE(chk_rejoin, DAOS_ISEQ_CHK_REJOIN, DAOS_OSEQ_CHK_REJOIN);

/*
 * CHK_SET_POLICY:
 * From check leader to check engine to set policy during check instance running.
 */
#define DAOS_ISEQ_CHK_SET_POLICY						\
	((uint64_t)		(cspi_gen)		CRT_VAR)		\
	((struct chk_policy)	(cspi_policies)		CRT_ARRAY)

#define DAOS_OSEQ_CHK_SET_POLICY						\
	((int32_t)		(cspo_status)		CRT_VAR)		\
	((uint32_t)		(cspo_padding)		CRT_VAR)

CRT_RPC_DECLARE(chk_set_policy, DAOS_ISEQ_CHK_SET_POLICY, DAOS_OSEQ_CHK_SET_POLICY);

/* From the PS leader to a rejoining pool shard over the primary group. */
#define DAOS_ISEQ_CHK_POOL_MAP							\
	((uint64_t)		(cpmi_gen)		CRT_VAR)		\
	((uuid_t)		(cpmi_pool)		CRT_VAR)		\
	((uint64_t)		(cpmi_term)		CRT_VAR)		\
	((d_rank_t)		(cpmi_leader)		CRT_VAR)		\
	((uint32_t)		(cpmi_version)		CRT_VAR)		\
	((d_iov_t)		(cpmi_map)		CRT_VAR)

#define DAOS_OSEQ_CHK_POOL_MAP							\
	((int32_t)		(cpmo_status)		CRT_VAR)		\
	((uint32_t)		(cpmo_padding)		CRT_VAR)

CRT_RPC_DECLARE(chk_pool_map, DAOS_ISEQ_CHK_POOL_MAP, DAOS_OSEQ_CHK_POOL_MAP);
/* clang-format on */

/* dkey for check DB under sys_db */
#define CHK_DB_TABLE		"chk"

/* akey for leader bookmark under CHK_DB_TABLE */
#define CHK_BK_LEADER		"leader"

/* akey for engine bookmark under CHK_DB_TABLE */
#define CHK_BK_ENGINE		"engine"

/* akey for check property under CHK_DB_TABLE */
#define CHK_PROPERTY		"property"

/* akey for the list of ranks under CHK_DB_TABLE */
#define CHK_RANKS		"ranks"

#define CHK_BK_MAGIC_LEADER	0xe6f703da
#define CHK_BK_MAGIC_ENGINE	0xe6f703db
#define CHK_BK_MAGIC_POOL	0xe6f703dc

#define CHK_INVAL_PHASE		(uint32_t)(-1)
#define CHK_LEADER_RANK		(uint32_t)(-1)

/*
 * The highest bit in CHK report sequence is reserved, the next 23 bits are for DAOS engine rank.
 * The others for detailed sequence number.
 */
#define CHK_REPORT_SEQ_BIT      40
#define CHK_REPORT_SEQ_MASK     ((1ULL << CHK_REPORT_SEQ_BIT) - 1)

#define CHK_BTREE_ORDER		16

#define CHK_MSG_BUFLEN		320

#define CHK_INTERACT_OPTION_MAX DAOS_CHECK_INTERACT_OPTION_MAX

/*
 * NOTE: Please be careful when change CHK__CHECK_INCONSIST_CLASS__CIC_UNKNOWN
 *	 to avoid hole is the struct chk_property.
 */
#define CHK_POLICY_MAX		(CHK__CHECK_INCONSIST_CLASS__CIC_UNKNOWN + 1)

struct chk_co_rpc_cb_args {
	void		*cb_priv;
	uint64_t	 cb_gen;
	int		 cb_result;
	uint32_t	 cb_flags;
	uint32_t	 cb_ins_status;
	uint32_t	 cb_ins_phase;
	uint32_t	 cb_rank;
	uint32_t	 cb_nr;
	void		*cb_data;
};

typedef int (*chk_co_rpc_cb_t)(struct chk_co_rpc_cb_args *cb_args);

typedef void (*chk_pool_free_data_t)(void *data);

typedef void (*chk_pool_renew_data_t)(void *data, uint32_t status);

enum chk_start_flags {
	/* Reset all check bookmarks, for leader, engines and all pools. */
	CSF_RESET_ALL		= 1,
	/* Reset the pool which check is not completed. */
	CSF_RESET_NONCOMP	= 2,
	/* Handle orphan pools. */
	CSF_ORPHAN_POOL		= 4,
};

enum chk_stop_flags {
	/* The check on some pools have been stopped. */
	CSF_POOL_STOPPED	= 1,
};

enum chk_mbs_flags {
	CMF_REPAIR_LABEL	= 1,
};

enum chk_pool_start_flags {
	/* The pool is not in check list, but it is reported by engine for potential orphan pool. */
	CPSF_FOR_ORPHAN		= 1,
	/* Do not export pool service after check done. */
	CPSF_NOT_EXPORT_PS	= 2,
};

enum chk_rejoin_flags {
	CRF_ORPHAN_DONE		= 1,
};

enum chk_rank_event {
	/* The rank is dead, remove it from the check ranks persistently. */
	CRE_DEAD = 1,
	/* The rank is unavailable but can rejoin. */
	CRE_LOST = 2,
	/* The returning rank has reopened its pool shards. */
	CRE_BACK = 3,
	/* The rank is back but has no pools left to check. */
	CRE_BACK_IDLE = 4,
};

/*
 * Each check instance has a unique leader engine that uses key "chk/leader" under its local
 * sys_db to trace the check instance.
 *
 * For each engine, include the leader engine, there is a system level key "chk/engine" under
 * the engine's local sys_db to trace the check instance on the engine. When server (re)start
 * the check module uses it to determain whether needs to rejoin the check instance.
 *
 * For each pool, there is a key "chk/$pool_uuid" under the engine's local sys_db to trace
 * check process for the pool on related engine.
 */
struct chk_bookmark {
	uint32_t			cb_magic;
	uint32_t			cb_version;
	uint64_t			cb_gen;
	uuid_t				cb_iv_uuid;
	Chk__CheckScanPhase		cb_phase;
	union {
		Chk__CheckInstStatus	cb_ins_status;
		Chk__CheckPoolStatus	cb_pool_status;
	};
	/*
	 * For leader bookmark, it is the inconsistency statistics during the phases range
	 * [CSP_PREPARE, CSP_POOL_LIST] for the whole system. The inconsistency and related
	 * reparation during these phases may be on MS leader, not related with any engine.
	 *
	 * For pool bookmark, it is the inconsistency statistics during the phases range
	 * [CSP_POOL_MBS, CSP_CONT_CLEANUP] for the pool. The inconsistency and related
	 * reparation during these phases is applied to the PS leader.
	 */
	struct chk_statistics		cb_statistics;
	struct chk_time			cb_time;
};

/*
 * On each engine (including the leader), there is a key "chk/property" under its local sys_db.
 * That is shared by all the pools for current check instance.
 *
 * DAOS check property is persistent. Unless you specify new property to overwrite the old one
 * when check start, otherwise, it will reuse former property for current check instance.
 *
 *
 * About the leader:
 *
 * The leader bookmark and global pools' traces are only stored on current check leader. So if
 * we switch to new check leader for current check instance, we will lose those former traces.
 * Then we will have to rescan the whole system from scratch when switch to new check leader.
 *
 *
 * About some flags:
 *
 * - CHK__CHECK_FLAG__CF_RESET
 *
 *   If 'reset' flag is specified together with pool list when check start, then it only makes
 *   the check against the specified pools to rescan from the beginning.
 *
 *   If 'reset' flag is specified without pool list when check start, then all pools in system
 *   will be affected with rescanning from scratch.
 *
 *   The 'reset' flag is not stored in the check property persistently. It is per instance, and
 *   only affects current check start. When you restart DAOS check next time without explicitly
 *   specify 'reset' flag, you will reuse former check property and resume the scan from former
 *   pause/stop phase.
 *
 *   The 'reset' flag does not affect check property. If want to change check property, need to
 *   overwrite related property explicitly when check start.
 *
 *   NOTE: If a pool has been 'checked' (as CHK__CHECK_SCAN_PHASE__CSP_DONE) in former instance,
 *	   then current check instance will skip it directly unless explicitly set 'reset' flag
 *	   or reset is triggered for other reason, such as check ranks changes.
 *
 * - CHK__CHECK_FLAG__CF_DRYRUN
 *
 *   To simplify the logic, dryrun mode is per system, not per pool. Means that if dryrun flag is
 *   specified when check start, then all non-completed pools' check will be dryrun mode in spite
 *   of whether a pool is in current instance check list or not.
 *
 *   Under dryrun mode, we do not really repair the found inconsistency, then we will lose former
 *   stable base if we want to resume DAOS check from former pause/stop point. So if former check
 *   instance ran under dryrun mode, then current check start will be handled as 'reset' for all
 *   pools in spite of current instance is dryrun mode or not.
 *
 *   NOTE: Consider above behavior, although the 'dryrun' flag is stored persistently, it is per
 *	   instance, and only affects current check instance.
 *
 * - CHK__CHECK_FLAG__CF_ORPHAN_POOL
 *
 *   Handle orphan pool requires all check engines to report their known pools (shards), then
 *   compare the list with the MS known ones. But for most of time, the check instance may only
 *   drive the check against some specified pool(s). So we offer two ways to trigger the handle
 *   of orphan pools:
 *
 *   1. Anytime when the check is (re)start from the scratch for all pools, in spite of whether
 *      it is for 'reset' flag without pool list or other reason, such as check ranks changes.
 *
 *   2. Explicitly specify 'orphan' flag when check start, in spite of it is for all pools or
 *      just against the specified pool list.
 *
 *   NOTE: Similar as 'reset' flag, the 'orphan' flag is also not stored persistently, instead,
 *	   it only affects current check instance.
 *
 *
 * About the policies:
 *
 * The repair policies are shared among all pools.
 *
 * When check start, if do not specify policies, the former policies will be reused. Currently,
 * we do not support to set policy just for special inconsistency class, means that either all
 * are specified (to overwrite) or none. That can be improved in the future.
 *
 *
 * About the ranks:
 *
 * The changes for the ranks that take part in the check means the potential pools' membership
 * changes. It will affect former non-completed pools' check. Currently, to simplify the logic,
 * if current check ranks do not match former ones, then current check start will be handled as
 * 'reset' for all pools.
 */
struct chk_property {
	d_rank_t                  cp_leader;
	Chk__CheckFlag            cp_flags;
	Chk__CheckInconsistAction cp_policies[CHK_POLICY_MAX];
	uint32_t                  cp_padding;
	/* How many ranks (ever or should) take part in the check instance. */
	uint32_t                  cp_rank_nr;
};

/*
 * For each check instance, there are one leader instance and 1 ~ N engine instances.
 * For each rank, there can be at most one leader instance and one engine instance.
 *
 * Currently, we do not support to run multiple check instances in the system (even
 * if they are on different ranks sets) at the same time. If multiple pools need to
 * be checked, then please either specify their uuids together (or not specify pool
 * option, then check all pools by default) via single "dmg check" command, or wait
 * one check instance done and then start next.
 */
struct chk_instance {
	struct chk_bookmark	 ci_bk;
	struct chk_property	 ci_prop;

	struct btr_root		 ci_rank_btr;
	daos_handle_t		 ci_rank_hdl;
	d_list_t		 ci_rank_list;

	struct btr_root		 ci_pool_btr;
	daos_handle_t		 ci_pool_hdl;
	d_list_t		 ci_pool_list;

	struct btr_root		 ci_pending_btr;
	daos_handle_t		 ci_pending_hdl;
	d_list_t                 ci_pending_list;

	d_list_t                 ci_interaction_filter_list;
	d_list_t                 ci_pool_shutdown_list;

	/* The slowest phase for the failed pool or rank. */
	uint32_t		 ci_slowest_fail_phase;

	uint32_t		 ci_iv_id;
	struct ds_iv_ns		*ci_iv_ns;
	crt_group_t		*ci_iv_group;

	/*
	 * The ranks that take part in the check and are available. The lost ranks (ci_lost_ranks)
	 * are not in such list, but they are still in the persistent stored ranks (CHK_RANKS).
	 */
	d_rank_list_t		*ci_ranks;

	/* The list of chk_lost_rank, only in DRAM. */
	d_list_t                 ci_lost_ranks;

	/* The dead ranks to be processed by the leader. Protected by ci_abt_mutex. */
	d_list_t		 ci_dead_ranks;

	ABT_thread		 ci_sched;
	ABT_thread               ci_dead_rank_ult;
	ABT_rwlock		 ci_abt_lock;
	ABT_mutex		 ci_abt_mutex;
	ABT_cond		 ci_abt_cond;

	/* Generator for report event, pending repair actions, and so on. */
	uint64_t		 ci_seq;

	uint32_t ci_is_leader : 1, ci_sched_running : 1, ci_sched_exiting : 1, ci_for_orphan : 1,
	    ci_orphan_done : 1, ci_pool_stopped : 1, /* check on some pools have been stopped. */
	    ci_starting : 1, ci_stopping : 1, ci_started : 1, ci_inited : 1, ci_pause : 1,
	    ci_skip_oog : 1, ci_rejoining : 1, ci_implicated : 1;
	uint32_t ci_start_flags;
	uint32_t ci_ns_ver;
};

struct chk_iv {
	uint64_t		 ci_gen;
	uint64_t		 ci_seq;
	uuid_t			 ci_uuid;
	d_rank_t		 ci_rank;
	uint32_t		 ci_phase;
	uint32_t		 ci_ins_status;
	uint32_t		 ci_pool_status;
	uint32_t		 ci_to_leader:1, /* To check leader. */
				 ci_from_psl:1; /* From pool service leader. */
};

/* Check engine uses it to trace pools. Query logic uses it to organize the result. */
struct chk_pool_shard {
	/* Link into chk_pool_rec::cpr_shard_list. */
	d_list_t		 cps_link;
	d_rank_t		 cps_rank;
	uint32_t                 cps_status;
	void			*cps_data;
	chk_pool_free_data_t	 cps_free_cb;
};

struct chk_engine_ult {
	/* Link into chk_pool_rec::cpr_ult_list. */
	d_list_t   ceu_link;
	ABT_thread ceu_ult;
	int        ceu_result;
	char       ceu_data[0];
};

/* Check engine uses it to trace pools. Query logic uses it to organize the result. */
struct chk_pool_rec {
	/* Link into chk_instance::ci_pool_list. */
	d_list_t		 cpr_link;
	/* Link into chk_instance::ci_pool_shutdown_list. */
	d_list_t		 cpr_shutdown_link;
	/* The list of chk_pool_shard. */
	d_list_t		 cpr_shard_list;
	/* The list of chk_pending_rec. */
	d_list_t		 cpr_pending_list;
	/* The list of active ULTs that are handling some inconsistency and maybe blocked. */
	d_list_t                 cpr_ult_list;
	uint32_t		 cpr_shard_nr;

	uint32_t cpr_started : 1, cpr_start_post : 1, cpr_stop : 1, cpr_done : 1, cpr_skip : 1,
	    cpr_immutable : 1, cpr_dangling : 1, cpr_for_orphan : 1, cpr_notified_exit : 1,
	    cpr_destroyed : 1, cpr_healthy : 1, cpr_delay_label : 1, cpr_exist_on_ms : 1,
	    cpr_not_export_ps : 1, cpr_map_refreshed : 1;

	int			 cpr_advice;
	int			 cpr_refs;
	uuid_t			 cpr_uuid;
	ABT_thread		 cpr_thread;
	struct ds_pool_clues	 cpr_clues;
	struct ds_pool_clue	*cpr_clue;
	struct chk_bookmark	 cpr_bk;
	struct chk_instance	*cpr_ins;
	struct chk_pool_mbs	*cpr_mbs;
	char			*cpr_label;
	uint64_t		 cpr_label_seq;
	ABT_mutex		 cpr_mutex;
	ABT_cond		 cpr_cond;
	uint32_t                 cpr_query_status;
	d_rank_t                 cpr_ps_leader;
	uint32_t                 cpr_act_rank_cnt;
	uint32_t                 cpr_dtx_resync_cnt;
	uint32_t                 cpr_dtx_cleanup_cnt;
	uint32_t                 cpr_data_verify_cnt;
	struct btr_root          cpr_rank_btr;
	daos_handle_t            cpr_rank_hdl;
	d_list_t                 cpr_rank_list;
};

struct chk_pending_rec {
	/* Link into chk_pool_rec::cpr_pending_list. */
	d_list_t  cpr_pool_link;
	/* Link into chk_instance::ci_pending_list or chk_instance::ci_interaction_filter_list. */
	d_list_t  cpr_ins_link;
	uuid_t    cpr_uuid;
	uint64_t  cpr_seq;
	d_rank_t  cpr_rank;
	uint32_t  cpr_class;
	uint32_t  cpr_action;
	uint32_t  cpr_busy : 1, cpr_exiting : 1, cpr_require_decision : 1;
	uint32_t  cpr_option_nr;
	/* Currently, support at most three options, can be extended if necessary in future. */
	uint32_t  cpr_options[CHK_INTERACT_OPTION_MAX];
	ABT_mutex cpr_mutex;
	ABT_cond  cpr_cond;
};

struct chk_rank_rec {
	/* Link into chk_instance::ci_rank_list or chk_pool_rec::cpr_rank_list. */
	d_list_t crr_link;
	d_rank_t crr_rank;
	uint32_t crr_phase;
	int      crr_dtx_resync_result;
	int      crr_dtx_cleanup_result;
	int      crr_data_verify_result;
	bool     crr_dtx_resync_done;
	bool     crr_dtx_cleanup_done;
	bool     crr_data_verify_done;
};

enum chk_rank_bundle_flags {
	CRBF_NONE        = 0,
	CRBF_DTX_RESYNC  = 1,
	CRBF_DTX_CLEANUP = 2,
	CRBF_DATA_VERIFY = 3,
};

struct chk_rank_bundle {
	d_rank_t  crb_rank;
	uint32_t  crb_phase;
	int       crb_result;
	uint32_t  crb_flag;
	uint32_t *crb_cnt;
	d_list_t *crb_list;
};

struct chk_report_unit {
	uint64_t		 cru_gen;
	uint32_t		 cru_cla;
	uint32_t		 cru_act;
	uint32_t		 cru_target;
	d_rank_t		 cru_rank;
	uint32_t		 cru_option_nr;
	uint32_t		 cru_detail_nr;
	uuid_t			*cru_pool;
	char			*cru_pool_label;
	uuid_t			*cru_cont;
	char			*cru_cont_label;
	daos_unit_oid_t		*cru_obj;
	daos_key_t		*cru_dkey;
	daos_key_t		*cru_akey;
	char			*cru_msg;
	uint32_t		*cru_options;
	d_sg_list_t		*cru_details;
	uint32_t		 cru_sugg;
	uint32_t		 cru_result;
	bool                     cru_require_decision;
};

struct chk_traverse_pools_args {
	uint64_t		 ctpa_gen;
	struct chk_instance	*ctpa_ins;
	uint32_t		 ctpa_status;
	uint32_t		 ctpa_phase;
};

struct chk_dead_rank {
	/* Link into chk_instance::ci_dead_ranks. */
	d_list_t		cdr_link;
	d_rank_t		cdr_rank;
};

struct chk_lost_report {
	uuid_t                    clp_pool;
	uint64_t                  clp_seq;
	Chk__CheckInconsistAction clp_action;
};

struct chk_lost_rank {
	/* Link into chk_instance::ci_lost_ranks. */
	d_list_t                clr_link;
	d_rank_t                clr_rank;
	/* The check leader is reporting the lost event, do not release it. */
	uint32_t                clr_busy : 1;
	/* The reports for the pools that depend on the lost rank, check leader only. */
	uint32_t                clr_report_nr;
	struct chk_lost_report *clr_reports;
};

extern struct crt_proto_format	chk_proto_fmt;

extern struct crt_corpc_ops     chk_start_co_ops;
extern struct crt_corpc_ops     chk_stop_co_ops;
extern struct crt_corpc_ops     chk_query_co_ops;
extern struct crt_corpc_ops     chk_mark_co_ops;
extern struct crt_corpc_ops     chk_cont_list_co_ops;
extern struct crt_corpc_ops     chk_pool_start_co_ops;
extern struct crt_corpc_ops     chk_set_policy_co_ops;

extern btr_ops_t		chk_pool_ops;
extern btr_ops_t		chk_pending_ops;
extern btr_ops_t		chk_rank_ops;
extern btr_ops_t		chk_cont_ops;

/* clang-format off */
/* chk_common.c */

void chk_ranks_dump(uint32_t rank_nr, d_rank_t *ranks);

void chk_pools_dump(d_list_t *head, int pool_nr, uuid_t pools[]);

void chk_pool_put(struct chk_pool_rec *cpr);

void  chk_pool_remove_nowait(struct chk_pool_rec *cpr);

int chk_pool_restart_svc(struct chk_pool_rec *cpr);

void chk_pool_stop_one(struct chk_instance *ins, uuid_t uuid, uint32_t status, uint32_t phase,
		       int *ret);

void chk_pool_stop_all(struct chk_instance *ins, uint32_t status, int *ret);

int chk_pools_pause_cb(struct sys_db *db, char *table, d_iov_t *key, void *args, unsigned *acts);

int chk_pools_cleanup_cb(struct sys_db *db, char *table, d_iov_t *key, void *args, unsigned *acts);

int chk_pool_start_one(struct chk_instance *ins, uuid_t uuid, uint64_t gen);

int chk_pools_load_list(struct chk_instance *ins, uint64_t gen, uint32_t flags,
			int pool_nr, uuid_t pools[], uint32_t *phase);

int chk_pools_load_from_db(struct sys_db *db, char *table, d_iov_t *key, void *args,
			   unsigned *acts);

int chk_pools_update_bk(struct chk_instance *ins, uint32_t phase);

int chk_pool_handle_notify(struct chk_instance *ins, struct chk_iv *iv);

int chk_pool_add_shard(daos_handle_t hdl, d_list_t *head, uuid_t uuid, d_rank_t rank,
		       uint32_t status, struct chk_bookmark *bk, struct chk_instance *ins,
		       uint32_t *shard_nr, void *data, chk_pool_free_data_t free_cb,
		       chk_pool_renew_data_t renew_cb, struct chk_pool_rec **cpr);

void chk_pool_shard_cleanup(struct chk_instance *ins);

int chk_pending_del(struct chk_instance *ins, uint64_t seq, struct chk_pending_rec **cpr);

int chk_pending_wakeup(struct chk_instance *ins, struct chk_pending_rec *cpr);

int chk_act_internal(struct chk_instance *ins, uint64_t seq, uint32_t act);

int chk_report(struct chk_instance *ins, struct chk_report_unit *cru, uint64_t *seq, int *decision);

int chk_set_policy(struct chk_instance *ins, uint64_t gen, uint32_t policy_nr,
		   struct chk_policy *policies);

int chk_prop_prepare(d_rank_t leader, uint32_t flags, uint32_t policy_nr,
		     struct chk_policy *policies, d_rank_list_t *ranks, struct chk_property *prop);

int chk_prop_update_ranks(struct chk_instance *ins);

bool chk_wait_lost(struct chk_pool_rec *cpr, d_rank_list_t *ranks, struct ds_pool *pool, int rc);

void chk_ins_merge_info(uint32_t *status_dst, uint32_t status_src, uint32_t *phase_dst,
			uint32_t phase_src, uint64_t *gen_dst, uint64_t gen_src);

void chk_ins_cleanup(struct chk_instance *ins);

int chk_ins_init(struct chk_instance **p_ins);

void chk_ins_fini(struct chk_instance **p_ins);

/* chk_engine.c */

int chk_engine_start(uint64_t gen, uint32_t rank_nr, d_rank_t *ranks,
		     uint32_t policy_nr, struct chk_policy *policies, int pool_nr,
		     uuid_t pools[], uint32_t api_flags, uint32_t ns_ver, d_rank_t leader,
		     uint32_t flags, uuid_t iv_uuid, struct ds_pool_clues *clues);

int chk_engine_stop(uint64_t gen, int pool_nr, uuid_t pools[], uint32_t *flags);

int chk_engine_query(uint64_t gen, int pool_nr, uuid_t pools[], uint32_t *ins_status,
		     uint32_t *ins_phase, uint32_t *shard_nr, struct chk_query_pool_shard **shards,
		     uint64_t *l_gen);

int chk_engine_mark_rank(uint64_t gen, d_rank_t rank, uint32_t version, uint32_t event);

int chk_engine_pool_map(uint32_t leader, uint64_t gen, uint32_t version, uint64_t term,
			uuid_t po_uuid, d_iov_t *map);

int chk_engine_act(uint64_t seq, uint32_t act);

int chk_engine_cont_list(uint64_t gen, uuid_t pool_uuid, uuid_t **conts, uint32_t *count);

int chk_engine_pool_start(uint64_t gen, uuid_t uuid, uint32_t phase, uint32_t flags);

int chk_engine_pool_mbs(uint64_t gen, uuid_t uuid, uint32_t phase, const char *label, uint64_t seq,
			uint32_t flags, uint32_t mbs_nr, struct chk_pool_mbs *mbs_array,
			struct rsvc_hint *hint);

int chk_engine_set_policy(uint64_t gen, uint32_t policy_nr, struct chk_policy *policies);

int chk_engine_notify(struct chk_iv *iv);

void chk_engine_rejoin(void *args);

int chk_engine_setup(void);

void chk_engine_cleanup(void);

int chk_engine_init(void);

void chk_engine_fini(void);

/* chk_iv.c */

void chk_iv_ns_destroy(struct chk_instance *ins);

int chk_iv_ns_create(struct chk_instance *ins, uuid_t uuid, d_rank_t leader, uint32_t ns_ver);

int chk_iv_ns_update(struct chk_instance *ins, uint32_t ns_ver);

int chk_iv_update(struct chk_instance *ins, struct chk_iv *iv, uint32_t shortcut,
		  uint32_t sync_mode);

int chk_iv_init(void);

int chk_iv_fini(void);

/* chk_leader.c */

bool chk_is_on_leader(uint64_t gen, d_rank_t leader, bool known_leader);

struct ds_iv_ns *chk_leader_get_iv_ns(void);

d_rank_list_t *chk_leader_cpr2ranklist(struct chk_pool_rec *cpr, bool svc);

int chk_leader_act(uint64_t seq, uint32_t act);

int chk_leader_notify(struct chk_iv *iv);

int chk_leader_rejoin(uint64_t gen, d_rank_t rank, uuid_t iv_uuid, bool ready, uint32_t *flags,
		      uint32_t *ns_ver, int *pool_nr, uuid_t **pools, d_rank_list_t **ranks);

int chk_leader_setup(void);

void chk_leader_cleanup(void);

int chk_leader_init(void);

void chk_leader_fini(void);

/* chk_rpc.c */

int chk_start_remote(d_rank_list_t *rank_list, uint64_t gen, uint32_t rank_nr, d_rank_t *ranks,
		     uint32_t policy_nr, struct chk_policy *policies, int pool_nr,
		     uuid_t pools[], uint32_t api_flags, uint32_t ns_ver, d_rank_t leader,
		     uint32_t flags, uuid_t iv_uuid, chk_co_rpc_cb_t start_cb, void *args);

int chk_stop_remote(d_rank_list_t *rank_list, uint64_t gen, int pool_nr, uuid_t pools[],
		    chk_co_rpc_cb_t stop_cb, void *args);

int chk_query_remote(d_rank_list_t *rank_list, uint64_t gen, int pool_nr, uuid_t pools[],
		     chk_co_rpc_cb_t query_cb, void *args);

int chk_mark_remote(d_rank_list_t *rank_list, uint64_t gen, d_rank_t rank, uint32_t version,
		    uint32_t event);

int chk_cont_list_remote(struct chk_pool_rec *cpr, struct ds_pool *pool, uint64_t gen,
			 chk_co_rpc_cb_t list_cb, void *args);

int chk_pool_start_remote(struct chk_pool_rec *cpr, uint64_t gen, uint32_t phase, uint32_t flags);

int chk_pool_mbs_remote(d_rank_t rank, uint32_t phase, uint64_t gen, uuid_t uuid, char *label,
			uint64_t seq, uint32_t flags, uint32_t mbs_nr,
			struct chk_pool_mbs *mbs_array, int *svc_rc, struct rsvc_hint *svc_hint);

int chk_rejoin_remote(d_rank_t leader, uint64_t gen, d_rank_t rank, uuid_t iv_uuid, bool ready,
		      uint32_t *flags, uint32_t *ns_ver, uint32_t *pool_nr, uuid_t **pools,
		      d_rank_list_t **ranks);

int chk_set_policy_remote(d_rank_list_t *rank_list, uint64_t gen, uint32_t policy_nr,
			  struct chk_policy *policies);

int chk_pool_map_remote(d_rank_t rank, uint64_t gen, struct ds_pool *pool, uint32_t version,
			struct pool_buf *buf);

/* chk_updcall.c */

int chk_report_upcall(uint64_t gen, uint64_t seq, uint32_t cla, uint32_t act, int result,
		      d_rank_t rank, uint32_t target, uuid_t *pool, char *pool_label,
		      uuid_t *cont, char *cont_label, daos_unit_oid_t *obj, daos_key_t *dkey,
		      daos_key_t *akey, char *msg, uint32_t option_nr, uint32_t *options,
		      uint32_t detail_nr, d_sg_list_t *details);

/* chk_vos.c */

int chk_bk_fetch_leader(struct chk_bookmark *cbk);

int chk_bk_update_leader(struct chk_bookmark *cbk);

int chk_bk_delete_leader(void);

int chk_bk_fetch_engine(struct chk_bookmark *cbk);

int chk_bk_update_engine(struct chk_bookmark *cbk);

int chk_bk_delete_engine(void);

int chk_bk_fetch_pool(struct chk_bookmark *cbk, char *uuid_str);

int chk_bk_update_pool(struct chk_bookmark *cbk, char *uuid_str);

int chk_bk_delete_pool(char *uuid_str);

int chk_prop_fetch(struct chk_property *cpp, d_rank_list_t **rank_list);

int chk_prop_update(struct chk_property *cpp, d_rank_list_t *rank_list);

int chk_traverse_pools(sys_db_trav_cb_t cb, void *args);

void chk_vos_setup(void);

void chk_vos_cleanup(void);

#define CHK_IS_READY(ins)                                                       \
	do {                                                                    \
		if (unlikely((ins)->ci_inited == 0))                            \
			return -DER_UNINIT;                                     \
	} while (0)

/* clang-format on */

static inline bool
chk_pool_check_in_progress(uint32_t status)
{
	return status == CHK__CHECK_POOL_STATUS__CPS_CHECKING ||
	       status == CHK__CHECK_POOL_STATUS__CPS_PENDING;
}

static inline bool
chk_is_ins_reset(struct chk_instance *ins, uint32_t flags)
{
	return flags & CHK__CHECK_FLAG__CF_RESET || ins->ci_start_flags & CSF_RESET_ALL;
}

static inline void
chk_ins_set_fail(struct chk_instance *ins, uint32_t phase)
{
	if (ins->ci_slowest_fail_phase == CHK_INVAL_PHASE || ins->ci_slowest_fail_phase > phase)
		ins->ci_slowest_fail_phase = phase;
}

static inline bool
chk_rank_in_list(d_rank_list_t *rlist, d_rank_t rank)
{
	return d_rank_list_bsearch(rlist, rank, NULL);
}

static inline bool
chk_remove_rank_from_list(d_rank_list_t *rlist, d_rank_t rank)
{
	int  idx   = -1;
	bool found = false;

	if (d_rank_list_bsearch(rlist, rank, &idx)) {
		D_ASSERT(rlist->rl_nr > 0);
		D_ASSERT(idx >= 0);

		rlist->rl_nr--;
		if (idx < rlist->rl_nr)
			memmove(&rlist->rl_ranks[idx], &rlist->rl_ranks[idx + 1],
				sizeof(rlist->rl_ranks[idx]) * (rlist->rl_nr - idx));
		found = true;
	}

	return found;
}

static inline struct chk_lost_rank *
chk_lost_rank_find(struct chk_instance *ins, d_rank_t rank)
{
	struct chk_lost_rank *clr;

	d_list_for_each_entry(clr, &ins->ci_lost_ranks, clr_link) {
		if (clr->clr_rank == rank)
			return clr;
	}

	return NULL;
}

static inline int
chk_lost_rank_add(struct chk_instance *ins, d_rank_t rank, struct chk_lost_rank **p_clr)
{
	struct chk_lost_rank *clr;

	clr = chk_lost_rank_find(ins, rank);
	if (clr == NULL) {
		D_ALLOC_PTR(clr);
		if (clr == NULL)
			return -DER_NOMEM;

		clr->clr_rank = rank;
		d_list_add_tail(&clr->clr_link, &ins->ci_lost_ranks);
	}

	if (p_clr != NULL)
		*p_clr = clr;

	return 0;
}

static inline bool
chk_rank_is_lost(struct chk_instance *ins, d_rank_t rank)
{
	return chk_lost_rank_find(ins, rank) != NULL;
}

static inline void
chk_lost_ranks_fini(struct chk_instance *ins)
{
	struct chk_lost_rank *clr;

	while ((clr = d_list_pop_entry(&ins->ci_lost_ranks, struct chk_lost_rank, clr_link)) !=
	       NULL) {
		while (clr->clr_busy)
			dss_sleep(100);

		D_FREE(clr->clr_reports);
		D_FREE(clr);
	}
}

static inline int
chk_ranks_add(d_rank_list_t *rlist, d_rank_t rank)
{
	int rc;

	if (chk_rank_in_list(rlist, rank))
		return 0;

	rc = d_rank_list_append(rlist, rank);
	if (rc == 0)
		d_rank_list_sort(rlist);

	return rc;
}

static inline int
chk_rank_del(daos_handle_t toh, d_rank_t rank, struct chk_rank_rec **crrp)
{
	d_iov_t riov;
	d_iov_t kiov;
	int     rc;

	if (crrp != NULL) {
		*crrp = NULL;
		d_iov_set(&riov, NULL, 0);
	}

	d_iov_set(&kiov, &rank, sizeof(rank));
	rc = dbtree_delete(toh, BTR_PROBE_EQ, &kiov, crrp != NULL ? &riov : NULL);
	if (rc == -DER_NONEXIST || rc == -DER_NO_HDL)
		rc = 0;
	else if (rc == 0 && crrp != NULL)
		*crrp = riov.iov_buf;

	return rc;
}

static inline void
chk_destroy_tree(daos_handle_t *toh, struct btr_root *root)
{
	int	rc;

	if (daos_handle_is_valid(*toh)) {
		rc = dbtree_destroy(*toh, NULL);
		if (rc != 0)
			D_ERROR("Failed to destroy the tree: "DF_RC"\n", DP_RC(rc));

		/*
		 * Reset the tree even if failed to destroy, that may cause DRAM leak,
		 * but it will not prevent next check instance running.
		 */
		*toh = DAOS_HDL_INVAL;
		memset(root, 0, sizeof(*root));
	}
}

static inline void
chk_pending_destroy(struct chk_instance *ins, struct chk_pending_rec *cpr)
{
	if (d_list_empty(&cpr->cpr_pool_link)) {
		D_ASSERT(d_list_empty(&cpr->cpr_ins_link));

		if (cpr->cpr_cond != ABT_COND_NULL)
			ABT_cond_free(&cpr->cpr_cond);

		if (cpr->cpr_mutex != ABT_MUTEX_NULL)
			ABT_mutex_free(&cpr->cpr_mutex);

		D_FREE(cpr);
	} else {
		cpr->cpr_busy = 0;
		chk_pending_del(ins, cpr->cpr_seq, NULL);
	}
}

static inline void
chk_destroy_pending_tree(struct chk_instance *ins)
{
	ABT_rwlock_wrlock(ins->ci_abt_lock);
	chk_destroy_tree(&ins->ci_pending_hdl, &ins->ci_pending_btr);
	ABT_rwlock_unlock(ins->ci_abt_lock);
}

static inline void
chk_destroy_pool_tree(struct chk_instance *ins)
{
	chk_destroy_tree(&ins->ci_pool_hdl, &ins->ci_pool_btr);
}

static inline void
chk_query_free(struct chk_query_pool_shard *shards, uint32_t shard_nr)
{
	int	i;

	if (shards != NULL) {
		for (i = 0; i < shard_nr; i++)
			D_FREE(shards[i].cqps_targets);

		D_FREE(shards);
	}
}

static inline void
chk_pool_get(struct chk_pool_rec *cpr)
{
	cpr->cpr_refs++;

	D_DEBUG(DB_TRACE, "Get ref on pool rec %p for "DF_UUIDF", ref %d\n",
		cpr, DP_UUID(cpr->cpr_uuid), cpr->cpr_refs);
}

static inline void
chk_pool_shutdown(struct chk_pool_rec *cpr, bool locked)
{
	d_iov_t		psid;
	int		rc;

	D_ASSERT(cpr->cpr_refs > 0);

	if (!locked)
		ABT_mutex_lock(cpr->cpr_mutex);

	d_iov_set(&psid, cpr->cpr_uuid, sizeof(uuid_t));
	rc = ds_rsvc_stop(DS_RSVC_CLASS_POOL, &psid, RDB_NIL_TERM, false);
	D_DEBUG(DB_MD, "Shutdown PS for "DF_UUIDF": "DF_RC"\n",
		DP_UUID(cpr->cpr_uuid), DP_RC(rc));
	cpr->cpr_start_post = 0;

	ds_pool_stop(cpr->cpr_uuid);
	cpr->cpr_started = 0;

	D_DEBUG(DB_MD, "Stop pool for "DF_UUIDF" with locked %s\n",
		DP_UUID(cpr->cpr_uuid), locked ? "true" : "false");

	if (!locked)
		ABT_mutex_unlock(cpr->cpr_mutex);
}

static inline bool
chk_pool_in_zombie(struct chk_pool_rec *cpr)
{
	struct chk_pool_shard	*cps;
	struct ds_pool_clue	*clue;
	bool			 found = false;

	d_list_for_each_entry(cps, &cpr->cpr_shard_list, cps_link) {
		clue = cps->cps_data;
		if (clue->pc_dir == DS_POOL_DIR_ZOMBIE) {
			found = true;
			break;
		}
	}

	return found;
}

static inline int
chk_pools_add_from_dir(uuid_t uuid, void *args)
{
	struct chk_traverse_pools_args	*ctpa = args;

	return chk_pool_start_one(ctpa->ctpa_ins, uuid, ctpa->ctpa_gen);
}

static inline uint32_t
chk_pools_find_slowest(struct chk_instance *ins, int *done)
{
	struct chk_pool_rec	*cpr;
	uint32_t		 phase = CHK__CHECK_SCAN_PHASE__CSP_DONE;

	if (ins->ci_pool_stopped)
		*done = -1;
	else if (!ins->ci_is_leader && !ins->ci_orphan_done)
		/*
		 * For check engine, if the check leader has not processed orphan pools,
		 * then we do not know whether there will be more pools to be scanned or
		 * not. So we cannot set @done under such case.
		 *
		 * For check leader, it needs to notify the check engines after orphan
		 * pools being processed (CHK__CHECK_SCAN_PHASE__CSP_POOL_MBS). If the
		 * check leader failed to notify the check engines, related schedulers
		 * on those check engines will be blocked until the checker is stopped
		 * explicitly.
		 */
		*done = 0;
	else
		*done = 1;

	d_list_for_each_entry(cpr, &ins->ci_pool_list, cpr_link) {
		if (cpr->cpr_done || cpr->cpr_stop)
			continue;

		*done = 0;

		if (cpr->cpr_bk.cb_phase < phase)
			phase = cpr->cpr_bk.cb_phase;
	}

	/* All pools have been done, some check engines are still running, leader needs to wait. */
	if (ins->ci_orphan_done && *done > 0 && !d_list_empty(&ins->ci_rank_list)) {
		D_ASSERT(ins->ci_is_leader);

		phase = CHK_INVAL_PHASE;
		*done = 0;
	}

	return phase;
}

static inline int
chk_dup_string(char **tgt, const char *src, size_t len)
{
	int	rc = 0;

	if (src == NULL) {
		*tgt = NULL;
	} else {
		D_STRNDUP(*tgt, src, len);
		if (*tgt == NULL)
			rc = -DER_NOMEM;
	}

	return rc;
}

static inline void
chk_stop_sched(struct chk_instance *ins)
{
	uint64_t	gen = ins->ci_bk.cb_gen;

	ins->ci_pause = 1;
	ABT_mutex_lock(ins->ci_abt_mutex);
	if (ins->ci_sched_running && !ins->ci_sched_exiting) {
		D_ASSERT(ins->ci_sched != ABT_THREAD_NULL);

		D_INFO("Stopping %s instance on rank %u with gen "DF_U64"\n",
		       ins->ci_is_leader ? "leader" : "engine", dss_self_rank(), gen);

		ins->ci_sched_exiting = 1;
		ABT_cond_broadcast(ins->ci_abt_cond);
		ABT_mutex_unlock(ins->ci_abt_mutex);
		ABT_thread_free(&ins->ci_sched);
	} else {
		ABT_mutex_unlock(ins->ci_abt_mutex);
		/* Check ci_bk.cb_gen for the case of others restarted checker during my wait. */
		while ((ins->ci_sched_running || ins->ci_rejoining) && gen == ins->ci_bk.cb_gen)
			dss_sleep(300);
	}
}

static inline int
chk_ins_can_start(struct chk_instance *ins)
{
	CHK_IS_READY(ins);

	if (!ins->ci_is_leader && ins->ci_rejoining)
		return -DER_AGAIN;

	if (ins->ci_starting)
		return -DER_INPROGRESS;

	if (ins->ci_stopping || ins->ci_sched_exiting || ins->ci_rejoining)
		return -DER_BUSY;

	if (ins->ci_sched_running)
		return -DER_ALREADY;

	return 0;
}

static inline void
chk_report_seq_init(struct chk_instance *ins)
{
	uint64_t	myrank;

	if (ins->ci_is_leader)
		myrank = CHK_LEADER_RANK;
	else
		myrank = dss_self_rank();

	ins->ci_seq = (myrank << CHK_REPORT_SEQ_BIT) | (d_hlc_get() & CHK_REPORT_SEQ_MASK);

	/* Clear the highest bit. */
	ins->ci_seq &= ~(1ULL << 63);
}

static inline uint64_t
chk_report_seq_gen(struct chk_instance *ins)
{
	uint64_t	seq = ins->ci_seq & CHK_REPORT_SEQ_MASK;

	seq++;
	seq &= CHK_REPORT_SEQ_MASK;
	ins->ci_seq = (ins->ci_seq & ~CHK_REPORT_SEQ_MASK) | seq;

	return ins->ci_seq;
}

static inline bool
chk_report_seq_leader(uint64_t seq)
{
	return (seq & ~CHK_REPORT_SEQ_MASK) ==
	       (((uint64_t)CHK_LEADER_RANK << CHK_REPORT_SEQ_BIT) & ~(1ULL << 63));
}

static inline void
chk_uuid_unparse(struct chk_instance *ins, const uuid_t uuid, char *uuid_str)
{
	if (ins->ci_is_leader == 1)
		uuid_unparse_upper(uuid, uuid_str);
	else
		uuid_unparse_lower(uuid, uuid_str);
}

static inline bool
chk_is_valid_uuid_iov(struct chk_instance *ins, const d_iov_t *key)
{
	if (ins->ci_is_leader == 1 && daos_is_valid_uuid_iov(key, UUID_SST_UPPER))
		return true;

	if (ins->ci_is_leader == 0 && daos_is_valid_uuid_iov(key, UUID_SST_LOWER))
		return true;

	return false;
}

static inline bool
chk_is_valid_action(struct chk_pending_rec *pending, uint32_t act)
{
	int i;

	for (i = 0; i < pending->cpr_option_nr; i++) {
		if (act == pending->cpr_options[i])
			return true;
	}

	return false;
}

int
chk_rpc_protocol(uint8_t *obj_ver);

#endif /* __CHK_INTERNAL_H__ */
