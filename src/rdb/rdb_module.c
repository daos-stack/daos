/**
 * (C) Copyright 2017-2022 Intel Corporation.
 * (C) Copyright 2025 Hewlett Packard Enterprise Development LP
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
/**
 * rdb: Server Module Interface
 */

#define D_LOGFAC	DD_FAC(rdb)

#include <daos_srv/rdb.h>

#include <daos_srv/daos_engine.h>
#include "rdb_internal.h"

static int
rdb_module_init(void)
{
	rdb_raft_module_init();
	return rdb_hash_init();
}

static int
rdb_module_fini(void)
{
	rdb_hash_fini();
	rdb_raft_module_fini();
	return 0;
}

/* Define for cont_rpcs[] array population below.
 * See RDB_PROTO_*_RPC_LIST macro definition
 */
#define X(a, b, c, d, e)                                                                           \
	{                                                                                          \
	    .dr_opc       = a,                                                                     \
	    .dr_hdlr      = d,                                                                     \
	    .dr_corpc_ops = e,                                                                     \
	},

static struct daos_rpc_handler rdb_handlers[] = {RDB_PROTO_SRV_RPC_LIST};

#undef X

static int
rdb_get_req_attr(crt_rpc_t *rpc, struct sched_req_attr *attr)
{
	attr->sra_type = SCHED_REQ_ANONYM;

	/*
	 * AE request with 0 entries is a heartbeat request, and the EC aggregation
	 * epoch is periodically replicated by AE requests with entries. We'd inform
	 * the scheduler that AE requests are periodic, so that scheduler will be
	 * able to ignore them when trying to enter relaxing mode.
	 */
	if (opc_get(rpc->cr_opc) == RDB_APPENDENTRIES)
		attr->sra_flags |= SCHED_REQ_FL_PERIODIC;

	return 0;
}

static struct dss_module_ops rdb_mod_ops = {
	.dms_get_req_attr = rdb_get_req_attr,
};

struct dss_module rdb_module = {.sm_name        = "rdb",
				.sm_mod_id      = DAOS_RDB_MODULE,
				.sm_ver         = DAOS_RDB_VERSION,
				.sm_proto_count = 1,
				.sm_init        = rdb_module_init,
				.sm_fini        = rdb_module_fini,
				.sm_proto_fmt   = {&rdb_proto_fmt},
				.sm_cli_count   = {0},
				.sm_handlers    = {rdb_handlers},
				.sm_key         = NULL,
				.sm_mod_ops     = &rdb_mod_ops};

DEFINE_RPC_PROTOCOL(rdb, DAOS_RDB_MODULE);
