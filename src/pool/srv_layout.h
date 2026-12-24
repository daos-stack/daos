/*
 * (C) Copyright 2016-2023 Intel Corporation.
 * (C) Copyright 2025-2026 Hewlett Packard Enterprise Development LP
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
/**
 * \file
 *
 * ds_pool: Pool Server Storage Layout
 *
 * This header assembles (hopefully) everything related to the persistent
 * storage layout of pool metadata used by ds_pool.
 *
 * In the rdb, we have this layout:
 *
 *     Root KVS (GENERIC):
 *       Pool handle KVS (GENERIC)
 *       Pool user attribute KVS (GENERIC)
 *       Service ops KVS (GENERIC) - NB used by both pool and container modules
 *
 * The version of the whole layout is stored in ds_pool_prop_global_version.
 */

#ifndef __POOL_SRV_LAYOUT_H__
#define __POOL_SRV_LAYOUT_H__

#include <daos_types.h>

/*
 * Root KVS (RDB_KVS_GENERIC): pool properties
 *
 * The ds_pool_prop_global_version property stores the version of the whole
 * layout, including that of the container metadata..
 *
 * The ds_pool_prop_map_buffer property stores the pool map in pool_buf format,
 * because version is absent from pool_buf, it has to be stored separately in
 * ds_pool_prop_map_version.
 *
 * The ds_pool_prop_incr_reint_win property stores the incremental reintegration windows and
 * the batch of targets being reintegrated, see srv_incr_win.h. It only exists while there is
 * a window or a batch, in a pool whose global version has it and whose reintegration mode is
 * incremental. It is updated by every transaction which changes the pool map.
 *
 * The ds_pool_prop_reint_recov property stores what is remembered of reintegrations which did
 * not complete: the targets which owe a full preparation and the rounds which must not be
 * reused, see srv_recov.h. It only exists while there is such a target or round, in a pool
 * whose global version has the incremental reintegration windows, whatever its
 * reintegration mode is.
 *
 * The ds_pool_prop_reint_recov_quar property exists, with a value which is not 0, once a
 * transaction which changed the pool service found that ds_pool_prop_reint_recov cannot be
 * read: from then on that value is not read any more, whatever it would decode to later,
 * and every target of the pool owes a full preparation. Nothing removes it yet.
 *
 * The ds_pool_prop_rebuild_started property stores the marker of the chain of rebuild tasks
 * which was dispatched and is not over, see struct pool_started in srv_recov.h. In a pool
 * which is enabled for the incremental reintegration, see ds_pool_prop_incr_enabled, it
 * always exists, from the creation of the pool on: with the marker of no chain while there
 * is none. If it does not exist there, it was lost, and that is not the same as no chain.
 * It says nothing about whether the pool is enabled.
 *
 * The ds_pool_prop_incr_enabled property says that the pool is enabled for the incremental
 * reintegration: the pool service keeps the windows, the record of the reintegrations which
 * did not complete and the marker of the rebuild chain from the first transaction of the
 * pool on. It is written by the transaction which creates the pool, with a value of a fixed
 * format, and by nothing else: not by an upgrade, whose pool has no such history. A pool
 * without it, or with a value which is not that format, is not enabled, whatever its global
 * version is and whatever else it stores. Once written it is never removed.
 *
 * IMPORTANT! Please add new keys to this KVS like this:
 *
 *   extern d_iov_t ds_pool_prop_new_key;	comment_on_value_type
 *
 *   Note 1. The "new_key" name in ds_pool_prop_new_key must not appear in the root KVS in
 *   src/container/srv_layout.h, that is, there must not be a ds_cont_prop_new_key, because the two
 *   root KVSs are the same RDB KVS.
 *
 *   Note 2. The comment_on_value_type shall focus on the value type only;
 *   usage shall be described above in this comment following existing
 *   examples. If the value is another KVS, its type shall be the KVS name.
 */
extern d_iov_t ds_pool_prop_map_version;	/* uint32_t */
extern d_iov_t ds_pool_prop_map_buffer;		/* pool_buf */
extern d_iov_t ds_pool_prop_label;		/* string */
extern d_iov_t ds_pool_prop_acl;		/* daos_acl */
extern d_iov_t ds_pool_prop_space_rb;		/* uint64_t */
extern d_iov_t ds_pool_prop_self_heal;		/* uint64_t */
extern d_iov_t ds_pool_prop_reclaim;		/* uint64_t */
extern d_iov_t ds_pool_prop_owner;		/* string */
extern d_iov_t ds_pool_prop_owner_group;	/* string */
extern d_iov_t ds_pool_prop_connectable;	/* uint32_t */
extern d_iov_t ds_pool_prop_nhandles;		/* uint32_t */
extern d_iov_t ds_pool_prop_handles;		/* pool handle KVS */
extern d_iov_t ds_pool_prop_ec_cell_sz;		/* uint64_t */
extern d_iov_t ds_pool_prop_redun_fac;		/* uint64_t */
extern d_iov_t ds_pool_prop_ec_pda;		/* uint32_t */
extern d_iov_t ds_pool_prop_rp_pda;		/* uint32_t */
extern d_iov_t ds_pool_attr_user;		/* pool user attribute KVS */
extern d_iov_t ds_pool_prop_data_thresh;	/* uint64_t */
extern d_iov_t ds_pool_prop_global_version;	/* uint32_t */
extern d_iov_t ds_pool_prop_upgrade_status;	/* uint32_t */
extern d_iov_t ds_pool_prop_upgrade_global_version;/* uint32_t */
extern d_iov_t ds_pool_prop_perf_domain;	/* uint32_t */
extern d_iov_t ds_pool_prop_scrub_mode;		/* uint64_t */
extern d_iov_t ds_pool_prop_scrub_freq;		/* uint64_t */
extern d_iov_t ds_pool_prop_scrub_thresh;	/* uint64_t */
extern d_iov_t ds_pool_prop_svc_redun_fac;	/* uint64_t */
extern d_iov_t ds_pool_prop_obj_version;	/* uint32_t */
extern d_iov_t ds_pool_prop_checkpoint_mode;    /* uint32_t */
extern d_iov_t ds_pool_prop_checkpoint_freq;    /* uint32_t */
extern d_iov_t ds_pool_prop_checkpoint_thresh;  /* uint32_t */
extern d_iov_t ds_pool_prop_reint_mode;		/* uint32_t */
extern d_iov_t ds_pool_prop_svc_ops;            /* service ops KVS */
extern d_iov_t ds_pool_prop_svc_ops_enabled;    /* uint32_t */
extern d_iov_t ds_pool_prop_svc_ops_max;        /* uint32_t */
extern d_iov_t ds_pool_prop_svc_ops_num;        /* uint32_t */
extern d_iov_t ds_pool_prop_svc_ops_age;        /* uint32_t */
extern d_iov_t ds_pool_prop_srv_handle;         /* uuid_t */
extern d_iov_t ds_pool_prop_srv_cont_handle;    /* uuid_t */
extern d_iov_t ds_pool_prop_recov_cont;         /* uint32_t */
extern d_iov_t ds_pool_prop_ca_cert;            /* opaque blob */
extern d_iov_t ds_pool_prop_incr_reint_win;     /* struct pool_incr_win_stack */
extern d_iov_t ds_pool_prop_reint_recov;        /* struct pool_recov_hdr */
extern d_iov_t ds_pool_prop_reint_recov_quar;   /* uint32_t */
extern d_iov_t ds_pool_prop_rebuild_started;    /* struct pool_started */
extern d_iov_t ds_pool_prop_incr_enabled;       /* struct pool_incr_enabled */
extern d_iov_t ds_pool_prop_cont_dir_ver;       /* uint64_t */
extern d_iov_t ds_pool_prop_cert_watermarks;    /* opaque blob */
/* Please read the IMPORTANT notes above before adding new keys. */

/*
 * Pool handle KVS (RDB_KVS_GENERIC)
 *
 * Each key is a pool handle UUID in uuid_t. Each value is a pool_hdl object
 * defined below.
 */
/* The value of ds_pool_prop_incr_enabled. */
struct pool_incr_enabled {
	uint32_t pie_magic;
	uint32_t pie_format;
};

#define POOL_INCR_ENABLED_MAGIC  0x696e6372 /* "incr" */
#define POOL_INCR_ENABLED_FORMAT 1

struct pool_hdl {
	uint64_t	ph_flags;
	uint64_t	ph_sec_capas;
	char		ph_machine[MAXHOSTNAMELEN+1];
	size_t		ph_cred_len;
	char		ph_cred[];
};

/* old format (<= version 2.0) */
struct pool_hdl_v0 {
	uint64_t	ph_flags;
	uint64_t	ph_sec_capas;
};

/*
 * Pool user attribute KVS (RDB_KVS_GENERIC)
 *
 * Each key is a (null-terminated) string. Each value is a user-defined byte
 * array. Sizes of keys (or values) may vary.
 */

/*
 * Service ops KVS (RDB_KVS_GENERIC)
 *
 * Each key is a client UUID and HLC timestamp, defined in struct ds_pool_svc_op_key.
 * Each value represents the result of handling that RPC, defined in struct ds_pool_svc_op_val.
 */

extern daos_prop_t pool_prop_default;

/**
 * Initializes the default pool properties.
 *
 * \return	0		Success
 *		-DER_NOMEM	Could not allocate
 */
int ds_pool_prop_default_init(void);

/**
 * Finalizes the default pool properties.
 * Frees any properties that were dynamically allocated.
 */
void ds_pool_prop_default_fini(void);

#endif /* __POOL_SRV_LAYOUT_H__ */
