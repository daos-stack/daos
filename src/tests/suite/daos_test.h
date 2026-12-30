/**
 * (C) Copyright 2016-2023 Intel Corporation.
 * (C) Copyright 2025-2026 Hewlett Packard Enterprise Development LP
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
/**
 * This file is part of DAOS
 * src/tests/suite/daos_test.h
 */
#ifndef __DAOS_TEST_H
#define __DAOS_TEST_H

#include <unistd.h>
#include <stdlib.h>
#include <stdio.h>
#include <stdarg.h>
#include <stddef.h>
#include <setjmp.h>
#include <time.h>
#include <linux/limits.h>
#include <sys/stat.h>
#include <dirent.h>

#include <cmocka.h>

#if FAULT_INJECTION
#define FAULT_INJECTION_REQUIRED() do { } while (0)
#else
#define FAULT_INJECTION_REQUIRED() \
	do { \
		print_message("Fault injection required for test, skipping...\n"); \
		skip();\
	} while (0)
#endif /* FAULT_INJECTION */

#include <daos/dpar.h>
#include <daos/debug.h>
#include <daos/common.h>
#include <daos/mgmt.h>
#include <daos/sys_debug.h>
#include <daos/tests_lib.h>
#include <daos.h>
#include <daos_mgmt.h>
#include <daos_fs.h>

#if D_HAS_WARNING(4, "-Wframe-larger-than=")
	#pragma GCC diagnostic ignored "-Wframe-larger-than="
#endif

#define T_BEGIN()                                                                                  \
	do {                                                                                       \
		printf("BEGIN %s()\n", __FUNCTION__);                                              \
	} while (0)

#define T_END()                                                                                    \
	do {                                                                                       \
		printf("END %s() success\n", __FUNCTION__);                                        \
	} while (0)

/** Server crt group ID */
extern const char *server_group;

/** pool incremental reintegration rebuild */
extern int dt_incr_reint;
extern bool dt_no_punch;

/** Pool service replicas */
extern unsigned int svc_nreplicas;
extern const char *dmg_config_file;

/** Checksum Type & info*/
extern unsigned int dt_csum_type;
extern unsigned int dt_csum_chunksize;
extern bool dt_csum_server_verify;
extern int  dt_obj_class;
extern unsigned int dt_cell_size;
extern int dt_redun_lvl;
extern int dt_redun_fac;

/* the temporary IO dir*/
extern char *test_io_dir;
/* the IO conf file*/
extern const char *test_io_conf;

extern int daos_event_priv_reset(void);
#define TEST_RANKS_MAX_NUM	(13)
#define DAOS_SERVER_CONF	"/etc/daos/daos_server.yml"
#define DAOS_SERVER_CONF_LENGTH		512

struct test_cont {
	uuid_t        uuid;
	daos_handle_t coh;
	char          label[DAOS_PROP_LABEL_MAX_LEN];
};

/* the pool used for daos test suite */
struct test_pool {
	d_rank_t		ranks[TEST_RANKS_MAX_NUM];
	char			pool_str[64];
	uuid_t			pool_uuid;
	daos_handle_t		poh;
	daos_pool_info_t	pool_info;
	daos_size_t		pool_size;
	uint64_t		pool_connect_flags;
	/* Updated if some ranks are killed during degraged or rebuild
	 * test, so we know whether some tests is allowed to be run.
	 */
	d_rank_list_t		*alive_svc;
	/* Used for all pool related operation, since client will
	 * use this rank list to find out the real leader, so it
	 * can not be changed.
	 */
	d_rank_list_t		*svc;
	char			*label;
	/* flag of slave that share the pool of other test_arg_t */
	bool			slave;
	bool			destroyed;
};

struct epoch_io_args {
	d_list_t		 op_list;
	int			 op_lvl; /* enum test_level */
	daos_size_t		 op_iod_size;
	/* now using only one oid, can change later when needed */
	daos_obj_id_t		 op_oid;
	/* cached dkey/akey used last time, so need not specify it every time */
	char			*op_dkey;
	char			*op_akey;
	uint32_t                 op_no_verify : 1, op_ec : 1; /* true for EC, false for replica */
};

typedef int (*test_rebuild_cb_t)(void *test_arg);
typedef struct {
	bool			multi_rank;
	int			myrank;
	int			rank_size;
	const char		*group;
	const char		*dmg_config;
	struct test_pool	pool;
	char			*pool_label;
	uuid_t			co_uuid;
	char			co_str[64];
	char			*cont_label;
	unsigned int		uid;
	unsigned int		gid;
	daos_handle_t		eq;
	daos_handle_t		coh;
	uint64_t		cont_open_flags;
	daos_cont_info_t	co_info;
	int			setup_state;
	bool			async;
	bool			hdl_share;
	uint64_t		fail_loc;
	uint64_t		fail_num;
	uint64_t		fail_value;
	uint32_t                 overlap : 1, not_check_result : 1, idx_no_jump : 1, no_rebuild : 1,
	    delay_rebuild : 1, interactive_rebuild : 1;
	int			expect_result;
	daos_size_t		size;
	int			nr;
	int			pool_node_size;
	int			srv_nnodes;
	int			srv_ntgts;
	int			srv_disabled_ntgts;
	int			index;
	daos_epoch_t		hce;
	int			obj_class;

	/* The callback is called before pool rebuild. like disconnect
	 * pool etc.
	 */
	test_rebuild_cb_t	rebuild_pre_cb;
	void			*rebuild_pre_cb_arg;

	/* The callback is called during pool rebuild, used for concurrent IO,
	 * container destroy etc
	 */
	test_rebuild_cb_t	rebuild_cb;
	void			*rebuild_cb_arg;
	uint32_t		rebuild_pre_pool_ver;
	/* The callback is called after pool rebuild, used for validating IO
	 * after rebuild
	 */
	test_rebuild_cb_t	rebuild_post_cb;
	void			*rebuild_post_cb_arg;
	/* epoch IO OP queue */
	struct epoch_io_args	eio_args;

	/* List pools resources (mgmt tests) */
	void			*mgmt_lp_args;

	/* List containers (pool tests) */
	void			*pool_lc_args;
} test_arg_t;

#define IOREQ_IOD_NR	5
#define IOREQ_SG_NR	5
#define IOREQ_SG_IOD_NR	5

#define DTS_MAX_EXT_NUM		5
#define DTS_MAX_DISTANCE	10
#define DTS_MAX_EXTENT_SIZE	50
#define DTS_MAX_OFFSET		1048576
#define DTS_MAX_EPOCH_TIMES	20

struct ioreq {
	daos_handle_t		oh;
	test_arg_t		*arg;
	daos_event_t		ev;
	daos_key_t		dkey;
	daos_key_t		akey;
	d_iov_t			val_iov[IOREQ_SG_IOD_NR][IOREQ_SG_NR];
	d_sg_list_t		sgl[IOREQ_SG_IOD_NR];
	daos_recx_t		rex[IOREQ_SG_IOD_NR][IOREQ_IOD_NR];
	daos_epoch_range_t	erange[IOREQ_SG_IOD_NR][IOREQ_IOD_NR];
	daos_iod_t		iod[IOREQ_SG_IOD_NR];
	daos_iod_type_t		iod_type;
	uint64_t		fail_loc;
	int			result;
};


enum {
	SETUP_EQ,
	SETUP_POOL_CREATE,
	SETUP_POOL_CONNECT,
	SETUP_CONT_CREATE,
	SETUP_CONT_CONNECT,
};

#define SMALL_POOL_SIZE		(1ULL << 30)	/* 1GB */
#define DEFAULT_POOL_SIZE	(4ULL << 30)	/* 4GB */
#define REBUILD_POOL_SIZE	(4ULL << 30)

#define REBUILD_SUBTEST_POOL_SIZE (1ULL << 30)
#define REBUILD_SMALL_POOL_SIZE (1ULL << 28)

#define WAIT_ON_ASYNC_ERR(arg, ev, err)			\
	do {						\
		int _rc;				\
		daos_event_t *evp;			\
							\
		if (!arg->async)			\
			break;				\
							\
		_rc = daos_eq_poll(arg->eq, 1,		\
				  DAOS_EQ_WAIT,		\
				  1, &evp);		\
		assert_rc_equal(_rc, 1);		\
		assert_ptr_equal(evp, &ev);		\
		assert_int_equal(ev.ev_error, err);	\
	} while (0)

#define WAIT_ON_ASYNC(arg, ev) WAIT_ON_ASYNC_ERR(arg, ev, 0)

int
test_teardown(void **state);
int
test_teardown_cont_hdl(test_arg_t *arg);
int
test_teardown_cont(test_arg_t *arg);
int
test_setup(void **state, unsigned int step, bool multi_rank,
	   daos_size_t pool_size, int node_size, struct test_pool *pool);
int
test_setup_next_step(void **state, struct test_pool *pool, daos_prop_t *po_prop,
		     daos_prop_t *co_prop);
int
test_setup_pool_create(void **state, struct test_pool *ipool,
		       struct test_pool *opool, daos_prop_t *prop);
int
test_setup_pool_connect(void **state, struct test_pool *pool);
int
pool_destroy_safe(test_arg_t *arg, struct test_pool *extpool);

static inline daos_obj_id_t
daos_test_oid_gen(daos_handle_t coh, daos_oclass_id_t oclass,
		  enum daos_otype_t type, daos_oclass_hints_t hints,
		  unsigned int seed)
{
	daos_obj_id_t	oid;

	if (oclass == 0)
		oclass = DTS_OCLASS_DEF;

	oid = dts_oid_gen(seed);
	if (daos_handle_is_valid(coh))
		daos_obj_generate_oid(coh, &oid, type, oclass, hints, 0);
	else
		daos_obj_set_oid(&oid, type, oclass >> 24,
				 oclass - (oclass >> 24), 0);

	return oid;
}


static inline int
async_enable(void **state)
{
	test_arg_t	*arg = *state;

	arg->overlap = 0;
	arg->async   = true;
	/* reset fail injection to avoid the case of previously failed test case affect next one */
	daos_fail_value_set(0);
	daos_fail_loc_set(0);
	return 0;
}

static inline int
async_disable(void **state)
{
	test_arg_t	*arg = *state;

	arg->overlap = 0;
	arg->async   = false;
	/* reset fail injection to avoid the case of previously failed test case affect next one */
	daos_fail_value_set(0);
	daos_fail_loc_set(0);
	return 0;
}

#if 0
static inline int
async_overlap(void **state)
{
	test_arg_t	*arg = *state;

	arg->overlap = 1;
	arg->async   = true;
	return 0;
}
#endif

static inline int
test_case_teardown(void **state)
{
	assert_rc_equal(daos_event_priv_reset(), 0);
	return 0;
}

static inline int
hdl_share_enable(void **state)
{
	test_arg_t	*arg = *state;

	arg->hdl_share = true;
	return 0;
}

enum {
	HANDLE_POOL,
	HANDLE_CO
};

/* clang-format off */
int run_daos_mgmt_test(int rank, int size, int *sub_tests, int sub_tests_size);
int run_daos_pool_test(int rank, int size, int *sub_tests, int sub_tests_size);
int run_daos_cont_test(int rank, int size, int *sub_tests, int sub_tests_size);
int run_daos_capa_test(int rank, int size);
int run_daos_io_test(int rank, int size, int *tests, int test_size);
int run_daos_ec_io_test(int rank, int size, int *sub_tests, int sub_tests_size);
int run_daos_epoch_io_test(int rank, int size, int *tests, int test_size);
int run_daos_obj_array_test(int rank, int size);
int run_daos_array_test(int rank, int size, int *sub_tests, int sub_tests_size);
int run_daos_cr_test(int rank, int size, int *sub_tests, int sub_tests_size);
int run_daos_kv_test(int rank, int size);
int run_daos_epoch_test(int rank, int size);
int run_daos_epoch_recovery_test(int rank, int size);
int run_daos_md_replication_test(int rank, int size);
int run_daos_oid_alloc_test(int rank, int size);
int run_daos_degraded_test(int rank, int size);
int run_daos_rebuild_test(int rank, int size, int *tests, int test_size);
int run_daos_base_tx_test(int rank, int size, int *tests, int test_size);
int run_daos_dist_tx_test(int rank, int size, int *tests, int test_size);
int run_daos_vc_test(int rank, int size, int *tests, int test_size);
int run_daos_checksum_test(int rank, int size, int *sub_tests,
			   int sub_tests_size);
int run_daos_aggregation_ec_test(int rank, int size, int *sub_tests,
				 int sub_tests_size);
int run_daos_dedup_test(int rank, int size, int *sub_tests,
			   int sub_tests_size);
unsigned int daos_checksum_test_arg2type(char *optarg);
int run_daos_nvme_recov_test(int rank, int size, int *sub_tests,
			     int sub_tests_size);
int run_daos_rebuild_simple_test(int rank, int size, int *tests, int test_size);
int run_daos_drain_simple_test(int rank, int size, int *tests, int test_size);
int run_daos_extend_simple_test(int rank, int size, int *tests, int test_size);
int run_daos_int_rebuild_test(int rank, int size, int *tests, int test_size);
int run_daos_inc_reint_test(int rank, int size, int *tests, int test_size);
int run_daos_rebuild_simple_ec_test(int rank, int size, int *tests,
				    int test_size);
int run_daos_rebuild_weekly_test(int rank, int size, int *tests, int test_size);
int rebuild_ec_setup_cell(void **state, int number, uint32_t rf, uint32_t cell_sz);
int run_daos_degrade_simple_ec_test(int rank, int size, int *sub_tests,
				    int sub_tests_size);
int run_daos_upgrade_test(int rank, int size, int *sub_tests,
			  int sub_tests_size);
int run_daos_pipeline_test(int rank, int size);
/* clang-format on */

void daos_kill_server(test_arg_t *arg, const uuid_t pool_uuid, const char *grp,
		      d_rank_list_t *svc, d_rank_t rank);
void daos_start_server(test_arg_t *arg, const uuid_t pool_uuid,
		       const char *grp, d_rank_list_t *svc, d_rank_t rank);
struct daos_acl *get_daos_acl_with_owner_perms(uint64_t perms);
struct daos_acl *get_daos_acl_with_user_perms(uint64_t perms);
daos_prop_t *get_daos_prop_with_owner_acl_perms(uint64_t perms,
						uint32_t prop_type);
daos_prop_t *get_daos_prop_with_user_acl_perms(uint64_t perms);
daos_prop_t *get_daos_prop_with_owner_and_acl(char *owner, uint32_t owner_type,
					      struct daos_acl *acl,
					      uint32_t acl_type);
typedef int (*test_setup_cb_t)(void **state);
typedef int (*test_teardown_cb_t)(void **state);

/*
 * Collective across PAR_COMM_WORLD. Use the boolean check for optional subcases;
 * the macro skips the whole cmocka test at its call site when prerequisites are not met.
 */
bool
test_runnable(test_arg_t *arg, unsigned int required_nodes);
#define test_runnable_or_skip(arg, required_nodes)                                                 \
	do {                                                                                       \
		if (!test_runnable((arg), (required_nodes)))                                       \
			skip();                                                                    \
	} while (0)

int test_pool_get_info(test_arg_t *arg, daos_pool_info_t *pinfo, d_rank_list_t **engine_ranks);
int test_get_leader(test_arg_t *arg, d_rank_t *rank);
bool test_rebuild_query(test_arg_t **args, int args_cnt);
void test_rebuild_wait(test_arg_t **args, int args_cnt);
void
test_rebuild_wait_to_start(test_arg_t **args, int args_cnt);
void
test_rebuild_wait_to_start_next(test_arg_t **args, int args_cnt);
void
test_rebuild_wait_to_scanning_next(test_arg_t **args, int args_cnt);
void
test_rebuild_wait_to_start_lower(test_arg_t **args, int args_cnt);
void
    test_rebuild_wait_to_error(test_arg_t **args, int args_cnt);
int daos_pool_set_prop(const uuid_t pool_uuid, const char *name,
		       const char *value);
int
    daos_pool_get_prop(const uuid_t pool_uuid, const char *name, char **value_out);

int daos_pool_upgrade(const uuid_t pool_uuid);
int ec_data_nr_get(daos_obj_id_t oid);
int ec_parity_nr_get(daos_obj_id_t oid);
int ec_tgt_nr_get(daos_obj_id_t oid);

void
get_killing_rank_by_oid(test_arg_t *arg, daos_obj_id_t oid, int data,
			int parity, d_rank_t *ranks, int *ranks_num);

d_rank_t
get_rank_by_oid_shard(test_arg_t *arg, daos_obj_id_t oid, uint32_t shard);
uint32_t
get_tgt_idx_by_oid_shard(test_arg_t *arg, daos_obj_id_t oid, uint32_t shard);

void
ec_verify_parity_data(struct ioreq *req, char *dkey, char *akey,
		      daos_off_t offset, daos_size_t size,
		      char *verify_data, daos_handle_t th, bool degraded);
void
    ec_verify_parity_data_fail2shards(struct ioreq *req, char *dkey, char *akey, daos_off_t offset,
				      daos_size_t size, char *verify_data, daos_handle_t th,
				      uint16_t shard1, uint16_t shard2);

int run_daos_sub_tests(char *test_name, const struct CMUnitTest *tests,
		       int tests_size, int *sub_tests, int sub_tests_size,
		       test_setup_cb_t setup_cb, test_setup_cb_t teardown_cb);
int
run_daos_sub_tests_only(char *test_name, const struct CMUnitTest *tests,
			int tests_size, int *sub_tests, int sub_tests_size);

void rebuild_io(test_arg_t *arg, daos_obj_id_t *oids, int oids_nr);
void rebuild_io_validate(test_arg_t *arg, daos_obj_id_t *oids, int oids_nr);
void rebuild_io_verify(test_arg_t *arg, daos_obj_id_t *oids, int oids_nr);
void dfs_ec_rebuild_io(void **state, int *shards, int shards_nr);

void rebuild_single_pool_target(test_arg_t *arg, d_rank_t failed_rank,
				int failed_tgt, bool kill);
void rebuild_single_pool_rank(test_arg_t *arg, d_rank_t failed_rank, bool kill);
void reintegrate_single_pool_rank(test_arg_t *arg, d_rank_t failed_rank, bool restart);
void rebuild_pools_ranks(test_arg_t **args, int args_cnt,
		d_rank_t *failed_ranks, int ranks_nr, bool kill);

void reintegrate_single_pool_target(test_arg_t *arg, d_rank_t failed_rank,
				    int failed_tgt);
void reintegrate_pools_ranks(test_arg_t **args, int args_cnt, d_rank_t *failed_ranks,
			     int ranks_nr, bool restart);
void drain_single_pool_target(test_arg_t *arg, d_rank_t failed_rank,
				int failed_tgt, bool kill);
void drain_single_pool_rank(test_arg_t *arg, d_rank_t failed_rank, bool kill);
void drain_pools_ranks(test_arg_t **args, int args_cnt,
		d_rank_t *failed_ranks, int ranks_nr, bool kill);
void extend_single_pool_rank(test_arg_t *arg, d_rank_t failed_rank);

int rebuild_pool_create(test_arg_t **new_arg, test_arg_t *old_arg, int flag,
		struct test_pool *pool);
void rebuild_add_back_tgts(test_arg_t *arg, d_rank_t failed_rank,
			   int *failed_tgts, int nr);
int rebuild_pool_disconnect_internal(void *data);
int rebuild_pool_connect_internal(void *data);

int
rebuild_sub_setup(void **state);
int
rebuild_sub_rf1_setup(void **state);
int
rebuild_sub_rf0_setup(void **state);
int
rebuild_sub_teardown(void **state);
int
rebuild_small_sub_setup(void **state);
int
rebuild_small_sub_rf1_setup(void **state);
int
rebuild_small_sub_rf0_setup(void **state);
int
rebuild_sub_3nodes_rf0_setup(void **state);
int
rebuild_sub_3nodes_rf0_setup_rebuild_pool_size(void **state);
int
rebuild_sub_6nodes_rf1_setup(void **state);
int
rebuild_sub_setup_common(void **state, daos_size_t pool_size, int node_nr, uint32_t rf);
int
rebuild_stop_with_dmg(void *data);
int
rebuild_force_stop_with_dmg(void *data);
int
rebuild_start_with_dmg(void *data);
int
     rebuild_resume_wait(void *data);
int
     rebuild_resume_wait_to_start(void *data);

int get_server_config(char *host, char *server_config_file);
int get_log_file(char *host, char *server_config_file,
		 char *key_name, char *log_file);
int verify_server_log_mask(char *host, char *server_config_file,
			   char *log_mask);
int verify_state_in_log(char *host, char *log_file, char *state);

int wait_and_verify_blobstore_state(uuid_t bs_uuid, char *expected_state,
				    const char *group);
int wait_and_verify_pool_tgt_state(daos_handle_t poh, int tgtidx, int rank,
				   char *expected_state);
void save_group_state(void **state);
void
     restore_group_state(void **state);

void trigger_and_wait_ec_aggreation(test_arg_t *arg, daos_obj_id_t *oids,
				    int oids_nr, char *dkey, char *akey,
				    daos_off_t start, daos_size_t size,
				    uint64_t fail_loc);

enum op_type {
	PARTIAL_UPDATE	=	1,
	FULL_UPDATE,
	FULL_PARTIAL_UPDATE,
	PARTIAL_FULL_UPDATE
};

void write_ec_partial(struct ioreq *req, int test_idx, daos_off_t off);
void verify_ec_partial(struct ioreq *req, int test_idx, daos_off_t off);
void write_ec_full(struct ioreq *req, int test_idx, daos_off_t off);
void verify_ec_full(struct ioreq *req, int test_idx, daos_off_t off);
void write_ec_full_partial(struct ioreq *req, int test_idx, daos_off_t off);
void write_ec_partial_full(struct ioreq *req, int test_idx, daos_off_t off);
void verify_ec_full_partial(struct ioreq *req, int test_idx, daos_off_t off);
void make_buffer(char *buffer, char start, int total);

bool oid_is_ec(daos_obj_id_t oid, struct daos_oclass_attr **attr);
uint32_t test_ec_get_parity_off(daos_key_t *dkey, struct daos_oclass_attr *oca);

int reintegrate_inflight_io(void *data);
int
reintegrate_inflight_io_verify(void *data);

static inline void
daos_test_print(int rank, char *message)
{
	if (!rank)
		print_message("%s\n", message);
}

static inline void
handle_share(daos_handle_t *hdl, int type, int rank, daos_handle_t poh,
	     int verbose)
{
	d_iov_t	ghdl = { NULL, 0, 0 };
	int		rc;

	if (rank == 0) {
		/** fetch size of global handle */
		if (type == HANDLE_POOL)
			rc = daos_pool_local2global(*hdl, &ghdl);
		else
			rc = daos_cont_local2global(*hdl, &ghdl);
		assert_rc_equal(rc, 0);
	}

	/** broadcast size of global handle to all peers */
	rc = par_bcast(PAR_COMM_WORLD, &ghdl.iov_buf_len, 1, PAR_UINT64, 0);
	assert_int_equal(rc, 0);

	/** allocate buffer for global pool handle */
	D_ALLOC(ghdl.iov_buf, ghdl.iov_buf_len);
	ghdl.iov_len = ghdl.iov_buf_len;

	if (rank == 0) {
		/** generate actual global handle to share with peer tasks */
		if (verbose)
			print_message("rank 0 call local2global on %s handle",
				      (type == HANDLE_POOL) ?
				      "pool" : "container");
		if (type == HANDLE_POOL)
			rc = daos_pool_local2global(*hdl, &ghdl);
		else
			rc = daos_cont_local2global(*hdl, &ghdl);
		assert_rc_equal(rc, 0);
		if (verbose)
			print_message("success\n");
	}

	/** broadcast global handle to all peers */
	if (rank == 0 && verbose == 1)
		print_message("rank 0 broadcast global %s handle ...",
			      (type == HANDLE_POOL) ? "pool" : "container");
	rc = par_bcast(PAR_COMM_WORLD, ghdl.iov_buf, ghdl.iov_len, PAR_BYTE, 0);
	assert_int_equal(rc, 0);
	if (rank == 0 && verbose == 1)
		print_message("success\n");

	if (rank != 0) {
		/** unpack global handle */
		if (verbose)
			print_message("rank %d call global2local on %s handle",
				      rank, type == HANDLE_POOL ?
				      "pool" : "container");
		if (type == HANDLE_POOL) {
			/* NB: Only pool_global2local are different */
			rc = daos_pool_global2local(ghdl, hdl);
		} else {
			rc = daos_cont_global2local(poh, ghdl, hdl);
		}

		assert_rc_equal(rc, 0);
		if (verbose)
			print_message("rank %d global2local success\n", rank);
	}

	D_FREE(ghdl.iov_buf);

	par_barrier(PAR_COMM_WORLD);
}

#define MAX_KILLS	3
extern d_rank_t ranks_to_kill[MAX_KILLS];
d_rank_t test_get_last_svr_rank(test_arg_t *arg);

/* make dir including its parent dir */
static inline int
test_mkdir(char *dir, mode_t mode)
{
	char	*p;
	mode_t	 stored_mode;
	char	 parent_dir[PATH_MAX] = { 0 };

	if (dir == NULL || *dir == '\0')
		return daos_errno2der(errno);

	stored_mode = umask(0);
	p = strrchr(dir, '/');
	if (p != NULL) {
		strncpy(parent_dir, dir, p - dir);
		if (access(parent_dir, F_OK) != 0)
			test_mkdir(parent_dir, mode);

		if (access(dir, F_OK) != 0) {
			if (mkdir(dir, mode) != 0) {
				print_message("mkdir %s failed %d.\n",
					      dir, errno);
				return daos_errno2der(errno);
			}
		}
	}
	umask(stored_mode);

	return 0;
}

/* force == 1 to remove non-empty directory */
static inline int
test_rmdir(const char *path, bool force)
{
	DIR    *dir;
	struct dirent *ent;
	char   *fullpath = NULL;
	int    rc = 0, len;

	D_ASSERT(path != NULL);
	len = strlen(path);
	if (len == 0 || len > PATH_MAX)
		D_GOTO(out, rc = -DER_INVAL);

	if (!force) {
		rc = rmdir(path);
		if (rc != 0)
			rc = errno;
		D_GOTO(out, rc = daos_errno2der(rc));
	}

	dir = opendir(path);
	if (dir == NULL) {
		if (errno == ENOENT)
			D_GOTO(out, rc);
		D_ERROR("can't open directory %s, %d (%s)\n", path, errno, strerror(errno));
		D_GOTO(out, rc = daos_errno2der(errno));
	}

	while ((ent = readdir(dir)) != NULL) {
		if (!strcmp(ent->d_name, ".") || !strcmp(ent->d_name, ".."))
			continue;   /* skips the dots */

		D_ASPRINTF(fullpath, "%s/%s", path, ent->d_name);
		if (fullpath == NULL) {
			closedir(dir);
			D_GOTO(out, rc = -DER_NOMEM);
		}

		switch (ent->d_type) {
		case DT_DIR:
			rc = test_rmdir(fullpath, force);
			if (rc != 0)
				D_ERROR("test_rmdir %s failed, rc %d\n", fullpath, rc);
			break;
		case DT_REG:
			rc = unlink(fullpath);
			if (rc != 0)
				D_ERROR("unlink %s failed, rc %d\n", fullpath, rc);
			break;
		default:
			D_WARN("find unexpected type %d\n", ent->d_type);
		}

		D_FREE(fullpath);
	}

	rc = closedir(dir);
	if (rc == 0) {
		rc = rmdir(path);
		if (rc != 0)
			rc = errno;
	}

out:
	D_FREE(fullpath);
	return rc;
}

/* Zero out uuids, free svc rank lists in pool info returned by DAOS API */
static inline void
clean_pool_info(daos_size_t npools, daos_mgmt_pool_info_t *pools)
{
	int	i;

	if (pools) {
		for (i = 0; i < npools; i++) {
			uuid_clear(pools[i].mgpi_uuid);
			if (pools[i].mgpi_svc) {
				d_rank_list_free(pools[i].mgpi_svc);
				pools[i].mgpi_svc = NULL;
			}
		}
	}
}

void test_set_engine_fail_loc(test_arg_t *arg, d_rank_t engine_rank, uint64_t fail_loc);
void
     test_set_engine_fail_loc_quiet(test_arg_t *arg, d_rank_t engine_rank, uint64_t fail_loc);
void test_set_engine_fail_value(test_arg_t *arg, d_rank_t engine_rank, uint64_t fail_value);
void test_set_engine_fail_num(test_arg_t *arg, d_rank_t engine_rank, uint64_t fail_num);

void
test_verify_cont(test_arg_t *arg, struct test_pool *pool, struct test_cont *conts, int cont_nr);

/* Common types and functions for drain rebuild tests */

#define EXTEND_DRAIN_OBJ_NR 5
#define WRITE_SIZE          (1048576 * 5)

struct extend_drain_cb_arg {
	daos_obj_id_t *oids;
	dfs_t         *dfs_mt;
	dfs_obj_t     *dir;
	d_rank_t       rank;
	uint32_t       objclass;
	int            opc;
};

enum extend_drain_opc {
	EXTEND_DRAIN_PUNCH,
	EXTEND_DRAIN_STAT,
	EXTEND_DRAIN_ENUMERATE,
	EXTEND_DRAIN_FETCH,
	EXTEND_DRAIN_UPDATE,
	EXTEND_DRAIN_OVERWRITE,
	EXTEND_DRAIN_WRITELOOP,
};

extern const char *extend_drain_opstrs[];

void
extend_drain_read_check(dfs_t *dfs_mt, dfs_obj_t *dir, uint32_t objclass, uint32_t objcnt,
			daos_size_t total_size, char start_char);
void
extend_drain_write(dfs_t *dfs_mt, dfs_obj_t *dir, uint32_t objclass, uint32_t objcnt,
		   daos_size_t total_size, char write_char, daos_obj_id_t *oids);
void
extend_drain_check(dfs_t *dfs_mt, dfs_obj_t *dir, int objclass, int opc);
void
dfs_extend_drain_common(void **state, int opc, uint32_t objclass,
			test_rebuild_cb_t extend_drain_cb_fn);

/* Common types and functions for extend rebuild tests */

#define EXTEND_OBJ_NR 1000

struct extend_cb_arg {
	daos_obj_id_t *oids;
	dfs_t         *dfs_mt;
	dfs_obj_t     *dir;
	d_rank_t       rank;
	int            opc;
	bool           kill;
};

enum extend_opc {
	EXTEND_PUNCH,
	EXTEND_STAT,
	EXTEND_ENUMERATE,
	EXTEND_FETCH,
	EXTEND_UPDATE,
};

extern const char *extend_opstrs[];

void
dfs_extend_internal(void **state, int opc, test_rebuild_cb_t extend_cb, bool kill);
void
extend_read_check(dfs_t *dfs_mt, dfs_obj_t *dir);
void
extend_write(dfs_t *dfs_mt, dfs_obj_t *dir);

#endif
