/**
 * Copyright 2017-2022 Intel Corporation.
 * Copyright 2025-2026 Hewlett Packard Enterprise Development LP
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
/**
 * rebuild: rebuild  RPC protocol Definitions
 *
 * This is naturally shared by both dc_pool and ds_pool. The in and out data
 * structures must be absent of any compiler-generated paddings.
 */

#ifndef __REBUILD_RPC_H__
#define __REBUILD_RPC_H__

#include <stdint.h>
#include <uuid/uuid.h>
#include <daos/rpc.h>

#include <cart/rpc_gen_macros.h>

/*
 * RPC operation codes
 *
 * These are for daos_rpc::dr_opc and DAOS_RPC_OPCODE(opc, ...) rather than
 * crt_req_create(..., opc, ...). See src/include/daos/rpc.h.
 * Please increment DAOS_REBUILD_VERSION whenever the protocol is changed.
 */
/* LIST of internal RPCS in form of:
 * OPCODE, flags, FMT, handler, corpc_hdlr,
 */
/*
 * REBUILD_OBJECTS_STOP is only a notice to stop, with the input of a scan: an engine which
 * still works for a leader term before rsi_leader_term on rsi_rebuild_ver of the pool stops
 * that, and nothing is started. The opcode is appended to the list of the protocol version
 * as it is, without a new version: an engine which does not know it answers that it is not
 * registered, which the sender takes for "not stopped"; as a flag of the scan such an engine
 * would have started a scan. To be folded into the next version of the protocol.
 */
#define REBUILD_PROTO_SRV_RPC_LIST                                                                 \
	X(REBUILD_OBJECTS_SCAN, 0, &CQF_rebuild_scan, rebuild_tgt_scan_handler,                    \
	  &rebuild_tgt_scan_co_ops),                                                               \
	    X(REBUILD_OBJECTS_STOP, 0, &CQF_rebuild_scan, rebuild_tgt_scan_handler,                \
	      &rebuild_tgt_scan_co_ops)

/* Define for RPC enum population below */
#define X(a, b, c, d, e) a

enum rebuild_operation {
	REBUILD_PROTO_SRV_RPC_LIST,
};

#undef X

extern struct crt_proto_format rebuild_proto_fmt;

/* clang-format off */
#define DAOS_ISEQ_REBUILD_SCAN	/* input fields */		 \
	((uuid_t)		(rsi_pool_uuid)		CRT_VAR) \
	((uint64_t)		(rsi_leader_term)	CRT_VAR) \
	((uint64_t)		(rsi_reclaim_epoch)	CRT_VAR) \
	((int32_t)		(rsi_rebuild_op)	CRT_VAR) \
	((uint32_t)		(rsi_tgts_num)		CRT_VAR) \
	((uint32_t)		(rsi_ns_id)		CRT_VAR) \
	((uint32_t)		(rsi_rebuild_ver)	CRT_VAR) \
	((uint32_t)		(rsi_master_rank)	CRT_VAR) \
	((uint32_t)		(rsi_rebuild_gen)	CRT_VAR) \
	((uint32_t)		(rsi_layout_ver)	CRT_VAR) \
	((uint32_t)		(rsi_phase)		CRT_VAR) \
	/* REBUILD_SCAN_*; it was a padding: an engine which does not know them scans */ \
	((uint64_t)		(rsi_flags)		CRT_VAR)

/*
 * The execution is one of its own: only requests which carry its version, generation and
 * leader term are let in, and no later leader takes its tracker over. Decided by the leader
 * which sends the scan, for the whole execution; an engine does not decide it from what it
 * knows of the pool, which may not have reached it yet.
 */
#define REBUILD_SCAN_STRICT    (1ULL << 1)


#define DAOS_OSEQ_REBUILD_SCAN	/* output fields */		 \
	((uint64_t)		(rso_stable_epoch)	CRT_VAR) \
	((uint64_t)		(rso_padding)		CRT_VAR) \
	((int32_t)		(rso_status)		CRT_VAR)

CRT_RPC_DECLARE(rebuild_scan, DAOS_ISEQ_REBUILD_SCAN, DAOS_OSEQ_REBUILD_SCAN)

#define DAOS_ISEQ_REBUILD	/* input fields */		 \
	((uint32_t)		(roi_rebuild_ver)	CRT_VAR) \
	((uint32_t)		(roi_tgt_idx)		CRT_VAR) \
	((uuid_t)		(roi_pool_uuid)		CRT_VAR) \
	((daos_unit_oid_t)	(roi_oids)		CRT_ARRAY) \
	((uint64_t)		(roi_ephs)		CRT_ARRAY) \
	((uuid_t)		(roi_uuids)		CRT_ARRAY) \
	((uint64_t)		(roi_padding)		CRT_VAR) \
	((uint32_t)		(roi_shards)		CRT_ARRAY)

#define DAOS_OSEQ_REBUILD	/* output fields */		 \
	((uint64_t)		(roo_padding)		CRT_VAR) \
	((int32_t)		(roo_status)		CRT_VAR)

CRT_RPC_DECLARE(rebuild, DAOS_ISEQ_REBUILD, DAOS_OSEQ_REBUILD)

static inline int
rebuild_req_create(crt_context_t crt_ctx, crt_endpoint_t *tgt_ep,
		   crt_opcode_t opc, crt_rpc_t **req)
{
	crt_opcode_t opcode;

	opcode = DAOS_RPC_OPCODE(opc, DAOS_REBUILD_MODULE,
				 DAOS_REBUILD_VERSION);
	/* call daos_rpc_tag to get the target tag/context idx */
	tgt_ep->ep_tag = daos_rpc_tag(DAOS_REQ_REBUILD, tgt_ep->ep_tag);

	return crt_req_create(crt_ctx, tgt_ep, opcode, req);
}

#endif /* __REBUILD_RPC_H__ */
