/**
 * (C) Copyright 2016-2024 Intel Corporation.
 * (C) Copyright 2026 Google LLC
 * (C) Copyright 2025-2026 Hewlett Packard Enterprise Development LP
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define D_LOGFAC	DD_FAC(tests)

#include <daos/common.h>
#include <daos/placement.h>
#include <daos.h>
#include <daos/object.h>
#include "place_obj_common.h"
/* Gain some internal knowledge of pool server */
#include "../../pool/rpc.h"
#include "../../pool/srv_pool_map.h"

bool g_verbose;

static void
object_class_is_verified(void **state)
{
	struct pool_map		*po_map;
	struct pl_map		*pl_map;

	/*
	 * ---------------------------------------------------------
	 * with a single target
	 * ---------------------------------------------------------
	 */
	gen_maps(1, 1, 1, 1, &po_map, &pl_map);

	assert_invalid_param(pl_map, OC_UNKNOWN, 0);
	assert_placement_success(pl_map, OC_S1, 0);
	assert_placement_success(pl_map, OC_SX, 0);

	/* Replication should fail because there's only 1 target */
	assert_invalid_param(pl_map, OC_RP_2G1, 0);
	assert_invalid_param(pl_map, OC_RP_3G1, 0);
	assert_invalid_param(pl_map, OC_RP_4G1, 0);
	assert_invalid_param(pl_map, OC_RP_6G1, 0);

	/* Multiple groups should fail because there's only 1 target */
	assert_invalid_param(pl_map, OC_S2, 0);
	assert_invalid_param(pl_map, OC_S4, 0);
	assert_invalid_param(pl_map, OC_S32, 0);
	free_pool_and_placement_map(po_map, pl_map);


	/*
	 * ---------------------------------------------------------
	 * with 2 targets
	 * ---------------------------------------------------------
	 */
	gen_maps(1, 1, 1, 2, &po_map, &pl_map);

	assert_placement_success(pl_map, OC_S1, 0);
	assert_placement_success(pl_map, OC_S2, 0);
	assert_placement_success(pl_map, OC_SX, 0);

	/*
	 * Even though there are 2 targets, these will still fail because
	 * placement requires a domain for each redundancy.
	 */
	assert_invalid_param(pl_map, OC_RP_2G1, 0);
	assert_invalid_param(pl_map, OC_RP_2G2, 0);
	assert_invalid_param(pl_map, OC_RP_3G1, 0);
	assert_invalid_param(pl_map, OC_RP_4G1, 0);
	assert_invalid_param(pl_map, OC_RP_6G1, 0);
	/* The following require more targets than available. */
	assert_invalid_param(pl_map, OC_S4, 0);
	assert_invalid_param(pl_map, OC_S32, 0);
	free_pool_and_placement_map(po_map, pl_map);

	/*
	 * ---------------------------------------------------------
	 * With 2 domains, 1 target each
	 * ---------------------------------------------------------
	 */
	gen_maps(1, 2, 1, 1, &po_map, &pl_map);

	assert_placement_success(pl_map, OC_S1, 0);
	assert_placement_success(pl_map, OC_RP_2G1, 0);
	assert_placement_success(pl_map, OC_RP_2GX, 0);
	assert_invalid_param(pl_map, OC_RP_2G2, 0);
	assert_invalid_param(pl_map, OC_RP_2G4, 0);

	assert_invalid_param(pl_map, OC_RP_2G32, 0);
	assert_invalid_param(pl_map, OC_RP_3G1, 0);

	free_pool_and_placement_map(po_map, pl_map);

	/*
	 * ---------------------------------------------------------
	 * With 2 domains, 2 targets each = 4 targets
	 * ---------------------------------------------------------
	 */
	gen_maps(1, 2, 1, 2, &po_map, &pl_map);
	assert_placement_success(pl_map, OC_RP_2G2, 0);
	assert_invalid_param(pl_map, OC_RP_2G4, 0);

	free_pool_and_placement_map(po_map, pl_map);

	/*
	 * ---------------------------------------------------------
	 * With 2 domains, 4 targets each = 8 targets
	 * ---------------------------------------------------------
	 */
	gen_maps(1, 2, 1, 4, &po_map, &pl_map);
	assert_placement_success(pl_map, OC_RP_2G4, 0);
	/* even though it's 8 total, still need a domain for each replica */
	assert_invalid_param(pl_map, OC_RP_4G2, 0);

	free_pool_and_placement_map(po_map, pl_map);
	/*
	 * ---------------------------------------------------------
	 * With 2 domains, 1 nodes each, 4 targets each = 8 targets
	 * ---------------------------------------------------------
	 */
	gen_maps(1, 2, 1, 4, &po_map, &pl_map);
	/* even though it's 8 total, still need a domain for each replica */
	assert_invalid_param(pl_map, OC_RP_4G2, 0);

	free_pool_and_placement_map(po_map, pl_map);

	/* The End */
}

/*
 * Test context structures and functions to make testing placement and
 * asserting expectations easier and more readable.
 */

/* Results provided by the pl_obj_find_rebuild/addition/reint functions */
struct remap_result {
	uint32_t		*tgt_ranks;
	uint32_t		*ids; /* shard ids */
	uint32_t		 nr;
	uint32_t		 out_nr;
	/* Should skip this 'find' operation. This is
	 * a workaround for DAOS-6516
	 */
	bool			 skip;
};

static void
rr_init(struct remap_result *rr, uint32_t nr)
{
	D_ALLOC_ARRAY(rr->ids, nr);
	D_ALLOC_ARRAY(rr->tgt_ranks, nr);
	rr->nr = nr;
	rr->out_nr = 0;
}

static void
rr_fini(struct remap_result *rr)
{
	D_FREE(rr->ids);
	D_FREE(rr->tgt_ranks);
	memset(rr, 0, sizeof(*rr));
}

static void
rr_reset(struct remap_result *rr)
{
	memset(rr->ids, 0, rr->nr * sizeof(*rr->ids));
	memset(rr->tgt_ranks, 0, rr->nr * sizeof(*rr->tgt_ranks));
	rr->out_nr = 0;
}


static void
rr_print(struct remap_result *map)
{
	int i;

	if (map->skip) {
		print_message("\t Skipped\n");
		return;
	}
	for (i = 0; i < map->out_nr; i++)
		print_message("\tshard %d -> target %d\n",
			      map->ids[i], map->tgt_ranks[i]);
	if (i == 0)
		print_message("\t(Nothing)\n");
}

typedef int (*find_fn)(struct pl_map *map, uint32_t gl_layout_ver,
		       struct daos_obj_md *md, struct daos_obj_shard_md *shard_md,
		       uint32_t reint_ver, uint32_t *tgt_rank,
		       uint32_t *shard_id, unsigned int array_size);

static void
rr_find(struct pl_map *pl_map, struct daos_obj_md *md, uint32_t ver,
	struct remap_result *rr, find_fn fn)
{
	if (rr->skip)
		rr_reset(rr);
	else
		rr->out_nr = fn(pl_map, PLT_LAYOUT_VERSION, md, NULL, ver, rr->tgt_ranks,
				rr->ids, rr->nr);
}

/* Testing context */
struct jm_test_ctx {
	struct pool_map		*po_map;
	struct pl_map		*pl_map;
	struct pl_obj_layout	*layout;
	uuid_t			 pl_uuid;
	/* remember shard's original targets */
	uint32_t		*shard_targets;


	/* results from scanning (find_rebuild/reint/addition) */
	struct remap_result	rebuild;
	struct remap_result	reint;
	struct remap_result	new;


	uint32_t		 ver; /* Maintain version of pool map */

	daos_obj_id_t		 oid; /* current oid used for testing */

	/* configuration of the system. Number of domains(racks), nodes
	 * per domain, and targets per node
	 * target_nr is used for standard config, domain_target_nr used for
	 * non standard configs
	 */
	bool			 is_standard_config;
	uint32_t		 domain_nr;
	uint32_t		 node_nr;
	uint32_t		 target_nr;
	uint32_t		 *domain_target_nr;

	daos_oclass_id_t	 object_class;
	bool			 are_maps_generated;
	bool			 is_layout_set;
	bool			 enable_print_layout;
	bool			 enable_print_debug_msgs;
	bool			 enable_print_pool;
};

/* shard: struct pl_obj_shard * */
#define jtc_for_each_layout_shard(ctx, shard, i) \
	for (i = 0, shard = jtc_get_layout_shard(ctx, 0); \
		i < jtc_get_layout_nr(ctx); \
		i++, shard = jtc_get_layout_shard(ctx, i))

static void
__jtc_maps_free(struct jm_test_ctx *ctx)
{
	if (ctx->are_maps_generated) {
		free_pool_and_placement_map(ctx->po_map, ctx->pl_map);
		ctx->po_map = NULL;
		ctx->pl_map = NULL;
	}
}

static void
__jtc_layout_free(struct jm_test_ctx *ctx)
{
	if (ctx->is_layout_set) {
		pl_obj_layout_free(ctx->layout);
		ctx->layout = NULL;
	}
}

static void
jtc_print_pool(struct jm_test_ctx *ctx)
{
	if (ctx->enable_print_pool)
		pool_map_print(ctx->po_map);
}

static void
jtc_print_layout_force(struct jm_test_ctx *ctx)
{
	print_layout(ctx->layout);
}

static void
jtc_maps_gen(struct jm_test_ctx *ctx)
{
	/* Allocates the maps. must be freed with jtc_maps_free if already
	 * allocated
	 */
	__jtc_maps_free(ctx);

	gen_pool_and_placement_map(1, ctx->domain_nr, ctx->node_nr,
				   ctx->target_nr, PL_TYPE_JUMP_MAP,
				   PO_COMP_TP_RANK, &ctx->po_map, &ctx->pl_map);

	assert_non_null(ctx->po_map);
	assert_non_null(ctx->pl_map);
	ctx->are_maps_generated = true;
}


static int
jtc_pool_map_extend(struct jm_test_ctx *ctx, uint32_t domain_count,
		    uint32_t node_count, uint32_t target_count)
{
	struct pool_buf	*map_buf;
	uint32_t	map_version;
	int		ntargets;
	int		rc, i;
	d_rank_list_t	rank_list;
	/* clang-format off */
	uint32_t	domains[] = {2, 1, 5, /* root */
				     1, 101, 1, /* nodes */
				     1, 102, 1,
				     1, 103, 1,
				     1, 104, 1,
				     1, 105, 1};
	/* clang-format on */
	const size_t	tuple_size = 3;
	const size_t	max_domains = 5;
	const size_t     md_len      = 1;
	uint32_t	domain_tree_len;
	uint32_t	domains_only_len;
	uint32_t	ranks_per_domain;
	uint32_t	*domain_tree;
	uuid_t		target_uuids[] = {"12345678", "23456789",
					  "34567890", "4567890a" };

	/* Only support add same node/target domain for the moment */
	assert_int_equal(ctx->target_nr, target_count);
	assert_int_equal(ctx->node_nr, node_count);
	if (domain_count > max_domains)
		fail_msg("Only %lu domains can be added", max_domains);

	/* Build the fault domain tree */
	ranks_per_domain = node_count / domain_count;
	/* Update domains array to be consistent with input params */
	domains[tuple_size - 1] = domain_count; /* root */
	for (i = 0; i < domain_count; i++) {
		uint32_t start_idx = (i + 1) * tuple_size;

		domains[start_idx + tuple_size - 1] = ranks_per_domain;
	}

	domains_only_len = (domain_count + 1) * tuple_size;
	domain_tree_len  = md_len + domains_only_len + node_count;
	D_ALLOC_ARRAY(domain_tree, domain_tree_len);
	assert_non_null(domain_tree);

	memcpy(&domain_tree[md_len], domains, sizeof(uint32_t) * domains_only_len);

	rank_list.rl_nr = node_count;
	D_ALLOC_ARRAY(rank_list.rl_ranks, node_count);
	assert_non_null(rank_list.rl_ranks);
	for (i = 0; i < node_count; i++) {
		uint32_t idx = md_len + domains_only_len + i;

		assert_int_in_range(idx, md_len + domains_only_len, domain_tree_len - 1);
		domain_tree[idx] = ctx->domain_nr + i;
		rank_list.rl_ranks[i] = ctx->domain_nr + i;
	}

	ntargets = node_count * target_count;
	if (ntargets > ARRAY_SIZE(target_uuids))
		fail_msg("Only %lu targets can be added",
			 ARRAY_SIZE(target_uuids));

	map_version = pool_map_get_version(ctx->po_map) + 1;

	rc = gen_pool_buf(ctx->po_map, &map_buf, map_version, domain_tree_len, node_count, ntargets,
			  domain_tree, target_count, NULL /* downout_ranks */);
	D_FREE(domain_tree);
	assert_success(rc);

	/* Extend the current pool map */
	rc = pool_map_extend(ctx->po_map, map_version, map_buf);
	D_FREE(map_buf);
	assert_success(rc);

	ctx->domain_nr += domain_count;

	jtc_print_pool(ctx);

	D_FREE(rank_list.rl_ranks);

	return rc;
}

static void
jtc_scan(struct jm_test_ctx *ctx)
{
	struct daos_obj_md md = {.omd_id = ctx->oid, .omd_ver = ctx->ver};

	rr_find(ctx->pl_map, &md, ctx->ver, &ctx->reint, pl_obj_find_rebuild);
	rr_find(ctx->pl_map, &md, ctx->ver, &ctx->new, pl_obj_find_rebuild);
	rr_find(ctx->pl_map, &md, ctx->ver, &ctx->rebuild, pl_obj_find_rebuild);

	if (ctx->enable_print_layout) {
		print_message("-- Rebuild Scan --\n");
		rr_print(&ctx->rebuild);

		print_message("-- Reint Scan --\n");
		rr_print(&ctx->reint);

		print_message("-- New Scan --\n");
		rr_print(&ctx->new);
	}
}

static int
jtc_create_layout(struct jm_test_ctx *ctx)
{
	int rc;

	D_ASSERT(ctx != NULL);
	D_ASSERT(ctx->pl_map != NULL);

	/* place object will allocate the layout so need to free first
	 * if already allocated
	 */
	__jtc_layout_free(ctx);
	rc = plt_obj_place(ctx->oid, 0, &ctx->layout, ctx->pl_map,
			   ctx->enable_print_layout);

	if (rc == 0)
		ctx->is_layout_set = true;
	return rc;
}

static int
jtc_layout_shard_tgt(struct jm_test_ctx *ctx, uint32_t shard_idx)
{
	return  ctx->layout->ol_shards[shard_idx].po_target;
}

static void
jtc_set_status_on_target(struct jm_test_ctx *ctx, const int status,
			 const uint32_t id)
{
	struct pool_target_id_list tgts;
	struct pool_target_id tgt_id = {.pti_id = id};

	tgts.pti_ids = &tgt_id;
	tgts.pti_number = 1;

	int rc = ds_pool_map_tgts_update(NULL /* pool_uuid */, ctx->po_map, &tgts,
					 pool_opc_2map_opc(status), false, &ctx->ver,
					 ctx->enable_print_debug_msgs);

	/* Make sure pool map changed */
	assert_success(rc);
	ctx->ver = pool_map_get_version(ctx->po_map);
	assert_true(ctx->ver > 0);

	pool_map_update_failed_cnt(ctx->po_map);
	rc = pool_map_set_version(ctx->po_map, ctx->ver);
	assert_success(rc);

	pl_map_update(ctx->pl_uuid, ctx->po_map, false, PL_TYPE_JUMP_MAP);
	jtc_print_pool(ctx);
}

static void
jtc_set_status_on_shard_target(struct jm_test_ctx *ctx, const int status,
			       const uint32_t shard_idx)
{
	int id = jtc_layout_shard_tgt(ctx, shard_idx);

	D_ASSERT(id >= 0);
	jtc_set_status_on_target(ctx, status, id);
}

static void
jtc_set_status_on_all_shards(struct jm_test_ctx *ctx, const int status)
{
	int i;

	for (i = 0; i < ctx->layout->ol_nr; i++)
		jtc_set_status_on_shard_target(ctx, status, i);
	jtc_print_pool(ctx);
}

static void
jtc_set_status_on_first_shard(struct jm_test_ctx *ctx, const int status)
{
	jtc_set_status_on_target(ctx, status, jtc_layout_shard_tgt(ctx, 0));
}

static void
jtc_set_object_meta(struct jm_test_ctx *ctx,
		    daos_oclass_id_t object_class, uint64_t lo, uint64_t hi)
{
	ctx->object_class = object_class;
	gen_oid(&ctx->oid, lo, hi, object_class);
}

static struct pl_obj_shard *
jtc_get_layout_shard(struct jm_test_ctx *ctx, const int shard_idx)
{
	if (shard_idx < ctx->layout->ol_nr)
		return &ctx->layout->ol_shards[shard_idx];

	return NULL;
}

static uint32_t
jtc_get_layout_nr(struct jm_test_ctx *ctx)
{
	return ctx->layout->ol_nr;
}

/* return the number of targets with -1 as target/shard */
static int
jtc_get_layout_bad_count(struct jm_test_ctx *ctx)
{
	struct pl_obj_shard	*shard;
	int			 i;
	int			 result = 0;

	jtc_for_each_layout_shard(ctx, shard, i)
		if (shard->po_shard == -1 || shard->po_target == -1)
			result++;

	return result;

}

static int
jtc_get_layout_rebuild_count(struct jm_test_ctx *ctx)
{
	uint32_t result = 0;
	uint32_t i;
	struct pl_obj_shard *shard;

	jtc_for_each_layout_shard(ctx, shard, i) {
		if (shard->po_rebuilding)
			result++;
	}

	return result;
}

static bool
jtc_layout_has_duplicate(struct jm_test_ctx *ctx)
{
	int i;
	int target_num;
	bool *target_set;
	bool result = false;

	D_ASSERT(ctx != NULL);
	D_ASSERT(ctx->po_map != NULL);
	const uint32_t total_targets = pool_map_target_nr(ctx->po_map);

	D_ALLOC_ARRAY(target_set, total_targets);
	D_ASSERT(target_set != NULL);

	for (i = 0; i < ctx->layout->ol_nr; i++) {
		target_num = ctx->layout->ol_shards[i].po_target;

		if (target_num != -1) {
			if (target_set[target_num]) { /* already saw */
				print_message("Found duplicate target: %d\n",
					      target_num);
				result = true;
			}
			target_set[target_num] = true;
		}
	}
	D_FREE(target_set);

	return result;
}

/*
 * Like jtc_layout_has_duplicate(), but only readable entries count: an extended layout can
 * name the same target as the readable primary of one shard and the write-only peer of
 * another one of the same group, which is fine as long as no target is read for two shards.
 */
static bool
jtc_layout_has_readable_duplicate(struct jm_test_ctx *ctx)
{
	const uint32_t total_targets = pool_map_target_nr(ctx->po_map);
	bool          *target_set;
	bool           result = false;
	int            i;

	D_ALLOC_ARRAY(target_set, total_targets);
	D_ASSERT(target_set != NULL);

	for (i = 0; i < ctx->layout->ol_nr; i++) {
		struct pl_obj_shard *shard = &ctx->layout->ol_shards[i];

		if (shard->po_target == (uint32_t)-1 || shard->po_rebuilding)
			continue;
		if (target_set[shard->po_target]) {
			print_message("Found readable duplicate target: %d\n", shard->po_target);
			result = true;
		}
		target_set[shard->po_target] = true;
	}
	D_FREE(target_set);

	return result;
}

static void
jtc_enable_debug(struct jm_test_ctx *ctx)
{
	ctx->enable_print_layout = true;
	ctx->enable_print_debug_msgs = true;
}

static void
jtc_set_standard_config(struct jm_test_ctx *ctx, uint32_t domain_nr,
			uint32_t node_nr, uint32_t target_nr)
{
	ctx->is_standard_config = true;
	ctx->domain_nr = domain_nr;
	ctx->node_nr = node_nr;
	ctx->target_nr = target_nr;
	jtc_maps_gen(ctx);
}

static void
__jtc_init(struct jm_test_ctx *ctx, daos_oclass_id_t object_class,
	   bool enable_debug)
{
	memset(ctx, 0, sizeof(*ctx));

	if (enable_debug)
		jtc_enable_debug(ctx);

	ctx->ver = 1; /* Should start with pool map version 1 */
	uuid_generate(ctx->pl_uuid);

	jtc_set_object_meta(ctx, object_class, 1, UINT64_MAX);

	/* hopefully 10x domain is enough */
	rr_init(&ctx->rebuild, 32);
	rr_init(&ctx->reint, 32);
	rr_init(&ctx->new, 32);
}

static void
jtc_init(struct jm_test_ctx *ctx, uint32_t domain_nr, uint32_t node_nr,
	 uint32_t target_nr, daos_oclass_id_t object_class, bool enable_debug)
{
	__jtc_init(ctx, object_class, enable_debug);

	jtc_set_standard_config(ctx, domain_nr, node_nr, target_nr);
}

static void
jtc_init_non_standard(struct jm_test_ctx *ctx, uint32_t domain_nr,
		      uint32_t target_nr[], daos_oclass_id_t object_class,
		      bool enable_debug)
{
	__jtc_init(ctx, object_class, enable_debug);

	ctx->is_standard_config = false;
	ctx->domain_nr = domain_nr;
	ctx->node_nr = 1;
	ctx->domain_target_nr = target_nr;

	gen_pool_and_placement_map_non_standard(domain_nr, (int *)target_nr,
						PL_TYPE_JUMP_MAP,
						&ctx->po_map,
						&ctx->pl_map);
	ctx->are_maps_generated = true;
}

static void
jtc_init_with_layout(struct jm_test_ctx *ctx, uint32_t domain_nr,
		     uint32_t node_nr, uint32_t target_nr,
		     daos_oclass_id_t object_class, bool enable_debug)
{
	jtc_init(ctx, domain_nr, node_nr, target_nr, object_class,
		 enable_debug);
	assert_success(jtc_create_layout(ctx));
}

static void
jtc_fini(struct jm_test_ctx *ctx)
{
	__jtc_layout_free(ctx);
	__jtc_maps_free(ctx);

	rr_fini(&ctx->rebuild);
	rr_fini(&ctx->reint);
	rr_fini(&ctx->new);

	if (ctx->shard_targets)
		D_FREE(ctx->shard_targets);

	memset(ctx, 0, sizeof(*ctx));
}

#define JTC_CREATE_AND_ASSERT_HEALTHY_LAYOUT(ctx) \
	__jtc_create_and_assert_healthy_layout(__FILE__, __LINE__, ctx)

#define assert_int_equal_s(a, b, file, line) \
	do {\
	uint64_t __a = a; \
	uint64_t __b = b; \
	if (__a != __b) \
		fail_msg("%s:%d"DF_U64" != "DF_U64"\n", file, line, __a, __b); \
	} while (0)

static void
__jtc_create_and_assert_healthy_layout(char *file, int line,
				       struct jm_test_ctx *ctx)
{
	int rc = jtc_create_layout(ctx);

	if (rc != 0)
		fail_msg("%s:%d Layout create failed: "DF_RC"\n",
			 file, line, DP_RC(rc));
	jtc_scan(ctx);

	assert_int_equal_s(0, jtc_get_layout_rebuild_count(ctx),
			   file, line);
	assert_int_equal_s(0, jtc_get_layout_bad_count(ctx),
			   file, line);
	assert_int_equal_s(false, jtc_layout_has_duplicate(ctx), file, line);
	assert_int_equal_s(0, ctx->rebuild.out_nr, file, line);
	assert_int_equal_s(0, ctx->reint.out_nr, file, line);
	assert_int_equal_s(0, ctx->new.out_nr, file, line);
}

static int
jtc_get_layout_target_count(struct jm_test_ctx *ctx)
{
	if (ctx->layout != NULL)
		return ctx->layout->ol_nr;
	return 0;
}

static bool
jtc_has_shard_with_target_rebuilding(struct jm_test_ctx *ctx, int shard_id,
				     uint32_t *target)
{
	struct pl_obj_shard	*shard;
	int			 i;

	jtc_for_each_layout_shard(ctx, shard, i) {
		if (shard->po_shard == shard_id && shard->po_rebuilding) {
			if (target != NULL)
				*target = shard->po_target;
			return true;
		}
	}

	return false;
}

static bool
jtc_has_shard_with_rebuilding_not_set(struct jm_test_ctx *ctx, int shard_id)
{
	struct pl_obj_shard	*shard;
	int			 i;

	jtc_for_each_layout_shard(ctx, shard, i) {
		if (shard->po_shard == shard_id && !shard->po_rebuilding)
			return true;
	}

	return false;
}

static bool
jtc_has_shard_target_rebuilding(struct jm_test_ctx *ctx, uint32_t shard_id,
			       uint32_t target)
{
	struct pl_obj_shard	*shard;
	int			 i;

	jtc_for_each_layout_shard(ctx, shard, i) {
		if (shard->po_shard == shard_id &&
		    shard->po_target == target &&
		    shard->po_rebuilding)
			return true;
	}
	return false;
}

static bool
jtc_has_shard_target_not_rebuilding(struct jm_test_ctx *ctx, uint32_t shard_id,
				    uint32_t target)
{
	struct pl_obj_shard	*shard;
	int			 i;

	jtc_for_each_layout_shard(ctx, shard, i) {
		if (shard->po_shard == shard_id &&
		    shard->po_target == target &&
		    !shard->po_rebuilding)
			return true;
	}
	return false;
}

static bool
jtc_has_shard_moving_to_target(struct jm_test_ctx *ctx, uint32_t shard_id,
			       uint32_t target)
{
	return jtc_has_shard_target_rebuilding(ctx, shard_id, target);
}

static bool
jtc_layout_has_target(struct jm_test_ctx *ctx, uint32_t id)
{
	struct pl_obj_shard	*shard;
	int			 i;

	jtc_for_each_layout_shard(ctx, shard, i) {
		if (shard->po_target == id)
			return true;
	}
	return false;
}

static bool
jtc_set_oid_with_shard_in_targets(struct jm_test_ctx *ctx, int *target_id,
				  int target_nr, int oc)
{
	int i, j;

	for (i = 0; i < 50; i++) {
		jtc_set_object_meta(ctx, oc, i + 1, UINT_MAX);
		assert_success(jtc_create_layout(ctx));
		for (j = 0; j < target_nr; j++)
			if (jtc_layout_has_target(ctx, target_id[j]))
				return true;
	}
	return false;
}

static void
jtc_snapshot_layout_targets(struct jm_test_ctx *ctx)
{
	struct pl_obj_shard *shard;
	int i;

	if (ctx->shard_targets)
		D_FREE(ctx->shard_targets);
	D_ALLOC_ARRAY(ctx->shard_targets, jtc_get_layout_nr(ctx));

	jtc_for_each_layout_shard(ctx, shard, i) {
		ctx->shard_targets[i] = shard->po_target;
	}
}

#define jtc_assert_scan_and_layout(ctx) do {\
	jtc_scan(ctx); \
	assert_success(jtc_create_layout(ctx)); \
} while (0)

/*
 * test that the layout has correct number of targets in rebuilding,
 * correct number of items from scan for find_reubild, find_reint, find_addition
 */
#define jtc_assert_rebuild_reint_new(ctx, l_rebuilding, s_rebuild, s_reint, \
				     s_new) \
	do {\
	if (l_rebuilding != jtc_get_layout_rebuild_count(&ctx)) \
		fail_msg("Expected %d rebuilding but found %d", l_rebuilding, \
		jtc_get_layout_rebuild_count(&ctx)); \
	if (s_rebuild != ctx.rebuild.out_nr) \
		fail_msg("Expected rebuild scan to return %d but found %d", \
		s_rebuild, ctx.rebuild.out_nr); \
	if (s_reint != ctx.reint.out_nr) \
		fail_msg("Expected reint scan to return %d but found %d", \
		s_reint, ctx.reint.out_nr); \
	if (s_new != ctx.new.out_nr) \
		fail_msg("Expected new scan to return %d but found %d", \
		s_new, ctx.new.out_nr); \
	} while (0)

#define UP	POOL_REINT
#define UPIN	POOL_ADD_IN
#define DOWN	POOL_EXCLUDE
#define DOWNOUT	POOL_EXCLUDE_OUT
#define DRAIN	POOL_DRAIN
#define EXTEND	POOL_EXTEND

/*
 * ------------------------------------------------
 * Begin Test cases using the jump map test context
 * ------------------------------------------------
 */

/* test with a variety of different system configuration for each object
 * class, there is nothing being "rebuilt", and there are no duplicates.
 */
static void
all_healthy(void **state)
{
	struct jm_test_ctx	 ctx;
	daos_oclass_id_t	*object_classes = NULL;
	int			 num_test_oc;
	int			 i;

	/* pick some specific object classes to verify the number of
	 * targets in the layout is expected
	 */
	jtc_init_with_layout(&ctx, 1, 1, 1, OC_S1, g_verbose);
	JTC_CREATE_AND_ASSERT_HEALTHY_LAYOUT(&ctx);
	assert_int_equal(1, jtc_get_layout_target_count(&ctx));
	jtc_fini(&ctx);

	jtc_init_with_layout(&ctx, 1, 1, 2, OC_S2, g_verbose);
	JTC_CREATE_AND_ASSERT_HEALTHY_LAYOUT(&ctx);
	assert_int_equal(2, jtc_get_layout_target_count(&ctx));
	jtc_fini(&ctx);

	jtc_init_with_layout(&ctx, 32, 1, 8, OC_SX, g_verbose);
	JTC_CREATE_AND_ASSERT_HEALTHY_LAYOUT(&ctx);
	assert_int_equal(32 * 8, jtc_get_layout_target_count(&ctx));
	jtc_fini(&ctx);

	jtc_init_with_layout(&ctx, 2, 1, 1, OC_RP_2G1, g_verbose);
	JTC_CREATE_AND_ASSERT_HEALTHY_LAYOUT(&ctx);
	assert_int_equal(2, jtc_get_layout_target_count(&ctx));
	jtc_fini(&ctx);

	jtc_init_with_layout(&ctx, 2, 1, 2, OC_RP_2G2, g_verbose);
	JTC_CREATE_AND_ASSERT_HEALTHY_LAYOUT(&ctx);
	assert_int_equal(4, jtc_get_layout_target_count(&ctx));
	jtc_fini(&ctx);

	jtc_init_with_layout(&ctx, 32, 1, 8, OC_RP_2GX, g_verbose);
	JTC_CREATE_AND_ASSERT_HEALTHY_LAYOUT(&ctx);
	assert_int_equal(32 * 8, jtc_get_layout_target_count(&ctx));
	jtc_fini(&ctx);

	jtc_init_with_layout(&ctx, 18, 1, 1, OC_EC_16P2G1, g_verbose);
	JTC_CREATE_AND_ASSERT_HEALTHY_LAYOUT(&ctx);
	assert_int_equal(18, jtc_get_layout_target_count(&ctx));
	jtc_fini(&ctx);

	/* Test all object classes */
	num_test_oc = get_object_classes(&object_classes);
	jtc_init(&ctx, (1 << 10), 1, 16, 0, g_verbose);
	for (i = 0; i < num_test_oc; ++i) {
		struct daos_oclass_attr *oa;
		daos_obj_id_t oid;
		int grp_sz;
		uint32_t grp_nr;

		gen_oid(&oid, 0, 0, object_classes[i]);
		oa = daos_oclass_attr_find(oid, &grp_nr);
		grp_sz = daos_oclass_grp_size(oa);

		/* skip those gigantic layouts for saving time */
		if (grp_sz != DAOS_OBJ_REPL_MAX &&
		    grp_nr != DAOS_OBJ_GRP_MAX &&
		    grp_sz * grp_nr > (16 << 10))
			continue;

		jtc_set_object_meta(&ctx, object_classes[i], 0, 1);
		JTC_CREATE_AND_ASSERT_HEALTHY_LAYOUT(&ctx);
	}
	D_FREE(object_classes);
	jtc_fini(&ctx);
}

/*
 * ------------------------------------------------
 * Transition to DOWN state
 * ------------------------------------------------
 */
static void
down_to_target(void **state)
{
	struct jm_test_ctx	 ctx;

	jtc_init_with_layout(&ctx, 4, 1, 8, OC_RP_4G1, g_verbose);
	jtc_set_status_on_shard_target(&ctx, DOWN, 0);
	assert_success(jtc_create_layout(&ctx));
	jtc_scan(&ctx);

	assert_int_equal(ctx.rebuild.out_nr, 1);
	assert_int_equal(0, jtc_get_layout_bad_count(&ctx));
	jtc_fini(&ctx);
}

static void
check_grp_rebuilding_shard(struct jm_test_ctx *ctx, uint32_t grp_size,
			   uint32_t grp_nr, uint32_t rebuilding_expect)
{
	int i, j;

	for (i = 0; i < grp_nr; i++) {
		uint32_t rebuilding = 0;

		for (j = 0; j < grp_size; j++) {
			struct pl_obj_shard *shard;

			shard = jtc_get_layout_shard(ctx, i * grp_size + j);
			if (shard->po_rebuilding)
				rebuilding++;
		}
		assert_true(rebuilding <= rebuilding_expect);
	}
}

static void
down_continuously(void **state)
{
	struct jm_test_ctx	 ctx;
	struct pl_obj_shard	 prev_first_shard;
	int			 i;

	/* start with 16 targets (4x4) and pick an object class that uses 4
	 * targets
	 */
	jtc_init_with_layout(&ctx, 4, 1, 4, OC_RP_2G2, g_verbose);
	jtc_print_pool(&ctx);

	prev_first_shard = *jtc_get_layout_shard(&ctx, 0);

	/* loop through rest of targets, marking each as down. By the end the
	 * pool map includes only 4 targets that are still UPIN
	 */
	for (i = 0; i < 16 - 8; i++) {
		jtc_set_status_on_first_shard(&ctx, DOWN);
		jtc_assert_scan_and_layout(&ctx);
		/* single rebuild target in layout */
		check_grp_rebuilding_shard(&ctx, 2, 2, 1);
		/* for shard 0 (first shard) layout has 1 that is in rebuild
		 * state, but none in good state
		 */
		is_true(jtc_has_shard_with_target_rebuilding(&ctx, 0, NULL));
		is_false(jtc_has_shard_with_rebuilding_not_set(&ctx, 0));
		/* scan returns 1 target to rebuild, shard id should be 0,
		 * target should not be the "DOWN"ed target, and rebuild target
		 * should be same as target in layout
		 */
		assert_int_equal(0, ctx.rebuild.ids[0]);
		assert_int_not_equal(prev_first_shard.po_target,
				     ctx.rebuild.tgt_ranks[0]);
		assert_int_equal(jtc_get_layout_shard(&ctx, 0)->po_target,
				 ctx.rebuild.tgt_ranks[0]);

		prev_first_shard = *jtc_get_layout_shard(&ctx, 0);
	}

	jtc_set_status_on_first_shard(&ctx, DOWN);
	jtc_assert_scan_and_layout(&ctx);

	jtc_fini(&ctx);
}

/*
 * ------------------------------------------------
 * Transition from DOWN to DOWNOUT
 * ------------------------------------------------
 */
/*
 * This test simulates the first shard's target repeatedly being rebuilt, then
 * failing again.
 */
static void
chained_rebuild_completes_first_shard(void **state)
{
	struct jm_test_ctx	ctx;
	int			i;

	jtc_init_with_layout(&ctx, 9, 1, 1, OC_EC_2P1G1, g_verbose);

	/* fail/rebuild 6 targets, should still be one good one */
	for (i = 0; i < 6; i++) {
		/* First take it down, then downout indicating
		 * rebuild is done
		 */
		jtc_set_status_on_first_shard(&ctx, DOWN);
		jtc_set_status_on_first_shard(&ctx, DOWNOUT);
		jtc_assert_scan_and_layout(&ctx);

		assert_int_equal(0, jtc_get_layout_bad_count(&ctx));
		assert_int_equal(0, ctx.rebuild.out_nr);
		assert_int_equal(0, ctx.reint.out_nr);
		assert_int_equal(0, ctx.new.out_nr);
		assert_int_equal(0, jtc_get_layout_rebuild_count(&ctx));
	}

	jtc_fini(&ctx);
}

/*
 * This test simulates all the shards' targets have failed and the new
 * targets are rebuilt successfully (failed goes to DOWNOUT state). Keep
 * "failing" until only enough targets are left for a single layout.
 * Should still be able to get that layout.
 */
static void
chained_rebuild_completes_all_at_once(void **state)
{
	struct jm_test_ctx	 ctx;

	jtc_init_with_layout(&ctx, 9, 1, 1, OC_EC_2P1G1, g_verbose);
	int i;

	/* fail two sets of layouts, should still be one good one layout */
	for (i = 0; i < 2; i++) {
		jtc_set_status_on_all_shards(&ctx, DOWN);
		jtc_set_status_on_all_shards(&ctx, DOWNOUT);
		jtc_assert_scan_and_layout(&ctx);

		assert_int_equal(0, jtc_get_layout_bad_count(&ctx));
		assert_int_equal(0, ctx.rebuild.out_nr);
		assert_int_equal(0, ctx.reint.out_nr);
		assert_int_equal(0, ctx.new.out_nr);
	}

	jtc_fini(&ctx);
}

/*
 * ------------------------------------------------
 * Transition from DOWN to DOWNOUT to UP
 * ------------------------------------------------
 */
static void
one_is_being_reintegrated(void **state)
{
	struct jm_test_ctx	ctx;
	uint32_t		orig_target;
	uint32_t		rebuilt_target;
	int			shard_idx;
	const daos_oclass_id_t	oc = OC_RP_3G2;
	const uint32_t		oc_expected_target = 6;

	for (shard_idx = 0; shard_idx < oc_expected_target; shard_idx++) {
		verbose_msg("\nshard index: %d\n", shard_idx);
		/* create a layout with 4 targets (2 replica, 2 shards) */
		jtc_init_with_layout(&ctx, oc_expected_target + 1, 1, 2, oc,
				     g_verbose);

		/* simulate that the original target went down, but is now being
		 * reintegrated
		 */
		orig_target = jtc_layout_shard_tgt(&ctx, shard_idx);

		jtc_set_status_on_target(&ctx, DOWN, orig_target);
		jtc_set_status_on_target(&ctx, DOWNOUT, orig_target);
		jtc_assert_scan_and_layout(&ctx);
		rebuilt_target = jtc_layout_shard_tgt(&ctx, shard_idx);

		jtc_set_status_on_target(&ctx, UP, orig_target);
		ctx.rebuild.skip = true; /* DAOS-6516 */
		jtc_assert_scan_and_layout(&ctx);

		/* Should have 1 target rebuilding and 1 returned
		 * from find_reint
		 */
		/* NB: since extending target will go through NEW->UP->UPIN,
		 * so find_reint() and find_addition() might both find
		 * some candidates if there are UP targets in the pool map,
		 * no matter these UP targets are from NEW or DOWNOUT.
		 * But reintegration and extending will never happen at the
		 * same time, so it is ok for now. To satisfy the test,
		 * let's set both reint and new number as 1 for now.
		 */
		jtc_assert_rebuild_reint_new(ctx, 1, 0, 1, 1);

		/*
		 * make sure the original target is rebuilding and target
		 * that was rebuilt to when the target original target
		 * went down is not rebuilding
		 */
		is_true(jtc_has_shard_target_rebuilding(&ctx, shard_idx,
							orig_target));
		is_true(jtc_has_shard_target_not_rebuilding(&ctx, shard_idx,
							    rebuilt_target));

		/* Make sure the number of shard/targets in the layout is
		 * correct. There should be 1 extra shard/target item in the
		 * layout which has rebuilding set.
		 * Will actually have more items because the groups need to
		 * have the same size, but one of the groups will have an
		 * invalid shard/target.
		 */
		assert_int_equal(oc_expected_target + 1,
				 jtc_get_layout_nr(&ctx) -
				 jtc_get_layout_bad_count(&ctx));

		jtc_fini(&ctx);
	}
}

static void
down_back_to_up_in_same_order(void **state)
{
	struct jm_test_ctx	 ctx;
	uint32_t orig_shard_targets[2];

	jtc_init(&ctx, 6, 1, 4, OC_RP_4G1, g_verbose);
	ctx.enable_print_pool = false;
	jtc_assert_scan_and_layout(&ctx);

	/* remember the initial shards' targets */
	orig_shard_targets[0] = jtc_get_layout_shard(&ctx, 0)->po_target;
	orig_shard_targets[1] = jtc_get_layout_shard(&ctx, 1)->po_target;

	/* take a target down ... this one will impact first shard  */
	jtc_set_status_on_target(&ctx, DOWN, orig_shard_targets[0]);
	jtc_assert_scan_and_layout(&ctx);
	jtc_assert_rebuild_reint_new(ctx, 1, 1, 1, 1);

	/* take a target down ... this one will impact second shard  */
	jtc_set_status_on_target(&ctx, DOWN, orig_shard_targets[1]);
	jtc_assert_scan_and_layout(&ctx);
	jtc_assert_rebuild_reint_new(ctx, 2, 2, 2, 2);

	/* Bot are rebuilt now so status is DOWNOUT */
	jtc_set_status_on_target(&ctx, DOWNOUT, orig_shard_targets[0]);
	jtc_set_status_on_target(&ctx, DOWNOUT, orig_shard_targets[1]);

	jtc_assert_scan_and_layout(&ctx);
	jtc_assert_rebuild_reint_new(ctx, 0, 0, 0, 0);

	ctx.rebuild.skip = true; /* DAOS-6516 */

	jtc_set_status_on_target(&ctx, UP, orig_shard_targets[0]);
	jtc_assert_scan_and_layout(&ctx);

	/* NOTE: This is a really important test case. Even though this test
	 * seems like it should only move one shard (because only one target is
	 * being reintegrated), this particular combination happens to trigger
	 * extra data movement, resulting in two shards moving - one moving back
	 * to the reintegrated target, and one moving between two otherwise
	 * healthy targets because of the retry/collision mechanism of the jump
	 * map algorithm.
	 * Due to layout colocation, if the oid has been changed, then it could
	 * be 2 or even 3 as well, with current oid setting, this is 2.
	 */
	assert_int_equal(2, ctx.reint.out_nr);
	jtc_assert_rebuild_reint_new(ctx, 2, 0, 2, 2);

	/* Take second downed target up */
	jtc_set_status_on_target(&ctx, UP, orig_shard_targets[1]);
	jtc_assert_scan_and_layout(&ctx);
	jtc_assert_rebuild_reint_new(ctx, 2, 0, 2, 2);


	jtc_fini(&ctx);
}

static void
down_back_to_up_in_reverse_order(void **state)
{
	struct jm_test_ctx	 ctx;
	uint32_t orig_shard_targets[2];

	jtc_init(&ctx, 6, 1, 4, OC_RP_4G1, g_verbose);
	ctx.enable_print_pool = false;
	jtc_assert_scan_and_layout(&ctx);

	/* remember the initial shards' targets */
	orig_shard_targets[0] = jtc_get_layout_shard(&ctx, 0)->po_target;
	orig_shard_targets[1] = jtc_get_layout_shard(&ctx, 1)->po_target;

	/* take a target down ... this one will impact first shard  */
	jtc_set_status_on_target(&ctx, DOWN, orig_shard_targets[0]);
	jtc_assert_scan_and_layout(&ctx);
	jtc_assert_rebuild_reint_new(ctx, 1, 1, 1, 1);

	/* take a target down ... this one will impact second shard  */
	jtc_set_status_on_target(&ctx, DOWN, orig_shard_targets[1]);
	jtc_assert_scan_and_layout(&ctx);
	jtc_assert_rebuild_reint_new(ctx, 2, 2, 2, 2);

	/* Bot are rebuilt now so status is DOWNOUT */
	jtc_set_status_on_target(&ctx, DOWNOUT, orig_shard_targets[0]);
	jtc_set_status_on_target(&ctx, DOWNOUT, orig_shard_targets[1]);

	jtc_assert_scan_and_layout(&ctx);
	jtc_assert_rebuild_reint_new(ctx, 0, 0, 0, 0);

	ctx.rebuild.skip = true; /* DAOS-6516 */

	jtc_set_status_on_target(&ctx, UP, orig_shard_targets[1]);
	jtc_assert_scan_and_layout(&ctx);
	assert_int_equal(1, ctx.reint.out_nr);
	jtc_assert_rebuild_reint_new(ctx, 1, 0, 1, 1);

	jtc_set_status_on_target(&ctx, UP, orig_shard_targets[0]);
	jtc_assert_scan_and_layout(&ctx);
	jtc_assert_rebuild_reint_new(ctx, 2, 0, 2, 2);

	jtc_fini(&ctx);
}

static void
all_are_being_reintegrated(void **state)
{
	struct jm_test_ctx	ctx;
	int			i;

	/* create a layout with 6 targets (3 replica, 2 shards) */
	jtc_init_with_layout(&ctx, 12, 1, 2, OC_RP_3G2, g_verbose);
	ctx.enable_print_pool = false;

	/* simulate that the original targets went down, but are now being
	 * reintegrated
	 */
	jtc_snapshot_layout_targets(&ctx); /* snapshot original targets */
	for (i = 0; i < jtc_get_layout_nr(&ctx); i++) {
		jtc_set_status_on_target(&ctx, DOWN, ctx.shard_targets[i]);
		jtc_set_status_on_target(&ctx, DOWNOUT, ctx.shard_targets[i]);
	}
	for (i = 0; i < jtc_get_layout_nr(&ctx); i++)
		jtc_set_status_on_target(&ctx, UP, ctx.shard_targets[i]);

	ctx.rebuild.skip = true; /* DAOS-6516 */
	jtc_assert_scan_and_layout(&ctx);

	/* Should be all 6 targets */
	assert_int_equal(6, ctx.reint.out_nr);
	assert_int_equal(6, jtc_get_layout_rebuild_count(&ctx));

	/* should have nothing in rebuild or addition */
	assert_int_equal(0, ctx.rebuild.out_nr);
	assert_int_equal(6, ctx.new.out_nr);

	/* each shard idx should have a rebuild target and a non
	 * rebuild target. The rebuild target should be the original shard
	 * before all went down.
	 */
	for (i = 0; i < 6; i++) {
		is_true(jtc_has_shard_with_rebuilding_not_set(&ctx, i));
		is_true(jtc_has_shard_target_rebuilding(&ctx, i,
							ctx.shard_targets[i]));
	}

	jtc_fini(&ctx);
}

static void
down_up_sequences(void **state)
{
	struct jm_test_ctx	ctx;
	uint32_t		shard_target_1;
	uint32_t		shard_target_2;

	jtc_init(&ctx, 6, 1, 2, OC_RP_2G2, g_verbose);
	jtc_print_pool(&ctx);
	ctx.enable_print_pool = false;
	ctx.rebuild.skip = true; /* DAOS-6516 */

	jtc_assert_scan_and_layout(&ctx);
	shard_target_1 = jtc_get_layout_shard(&ctx, 0)->po_target;
	jtc_set_status_on_target(&ctx, DOWN, shard_target_1);
	jtc_set_status_on_target(&ctx, DOWNOUT, shard_target_1);

	jtc_assert_scan_and_layout(&ctx);
	shard_target_2 = jtc_get_layout_shard(&ctx, 0)->po_target;
	jtc_set_status_on_target(&ctx, DOWN, shard_target_2);
	jtc_set_status_on_target(&ctx, DOWNOUT, shard_target_2);

	jtc_set_status_on_target(&ctx, UP, shard_target_1);
	jtc_assert_scan_and_layout(&ctx);
	is_true(jtc_has_shard_moving_to_target(&ctx, 0, shard_target_1));

	jtc_set_status_on_target(&ctx, UP, shard_target_2);
	jtc_assert_scan_and_layout(&ctx);
	is_true(jtc_has_shard_moving_to_target(&ctx, 0, shard_target_1));

	is_false(jtc_has_shard_moving_to_target(&ctx, 0, shard_target_2));

	jtc_fini(&ctx);
}

static void
down_up_sequences1(void **state)
{
	struct jm_test_ctx	ctx;
	uint32_t		shard_target_1;
	uint32_t		shard_target_2;

	jtc_init(&ctx, 6, 1, 2, OC_RP_2G2, g_verbose);
	jtc_print_pool(&ctx);
	ctx.rebuild.skip = true; /* DAOS-6516 */

	jtc_assert_scan_and_layout(&ctx);
	shard_target_1 = jtc_get_layout_shard(&ctx, 0)->po_target;
	jtc_set_status_on_target(&ctx, DOWN, shard_target_1);
	jtc_set_status_on_target(&ctx, DOWNOUT, shard_target_1);

	jtc_assert_scan_and_layout(&ctx);
	shard_target_2 = jtc_get_layout_shard(&ctx, 0)->po_target;
	jtc_set_status_on_target(&ctx, DOWN, shard_target_2);
	jtc_set_status_on_target(&ctx, DOWNOUT, shard_target_2);

	jtc_set_status_on_target(&ctx, UP, shard_target_2);
	jtc_assert_scan_and_layout(&ctx);
	is_true(jtc_has_shard_moving_to_target(&ctx, 0, shard_target_2));

	jtc_set_status_on_target(&ctx, UP, shard_target_1);
	jtc_assert_scan_and_layout(&ctx);
	is_true(jtc_has_shard_moving_to_target(&ctx, 0, shard_target_1));

	is_false(jtc_has_shard_moving_to_target(&ctx, 0, shard_target_2));

	jtc_fini(&ctx);
}

/*
 * ------------------------
 * Transition to DRAIN
 * ------------------------
 */

static void
drain_all_with_extra_domains(void **state)
{
	/*
	 * Drain all shards. There are plenty of extra domains to drain to.
	 * Number of targets should double, 1 DRAIN target
	 * (not "rebuilding") and the target being drained to (is "rebuilding")
	 */
	struct jm_test_ctx	 ctx;
	int			 i;
	const int		 shards_nr = 4; /* 2 x 2 */

	jtc_init_with_layout(&ctx, 4, 1, 2, OC_RP_2G2, false);

	/* drain all targets */
	jtc_set_status_on_all_shards(&ctx, DRAIN);
	jtc_assert_scan_and_layout(&ctx);

	/* there should be 2 targets for each shard, one
	 * rebuilding and one not
	 */
	assert_int_equal(8, jtc_get_layout_target_count(&ctx));

	assert_int_equal(4, jtc_get_layout_rebuild_count(&ctx));
	for (i = 0; i < shards_nr; i++) {
		is_true(jtc_has_shard_with_target_rebuilding(&ctx, i, NULL));
		is_true(jtc_has_shard_with_rebuilding_not_set(&ctx, i));
	}

	jtc_fini(&ctx);
}

static void
drain_all_with_enough_targets(void **state)
{
	/*
	 * Drain all shards. There are extra targets, but not domains, to
	 * drain to.
	 */
	struct jm_test_ctx	 ctx;
	int			 i;
	const int		 shards_nr = 2; /* 2 x 1 */

	jtc_init_with_layout(&ctx, 2, 1, 4, OC_RP_2G1, g_verbose);

	/* drain all targets */
	jtc_set_status_on_all_shards(&ctx, DRAIN);
	jtc_assert_scan_and_layout(&ctx);

	/* there should be 2 targets for each shard, one
	 * rebuilding and one not
	 */
	for (i = 0; i < shards_nr; i++) {
		assert_int_equal(0, jtc_get_layout_bad_count(&ctx));
		is_true(jtc_has_shard_with_target_rebuilding(&ctx, i, NULL));
		is_true(jtc_has_shard_with_rebuilding_not_set(&ctx, i));
	}

	jtc_fini(&ctx);
}

static void
drain_target_same_shard_repeatedly_for_all_shards(void **state)
{
	struct jm_test_ctx	ctx;
	int			i;
	uint32_t		shard_id = 0;
	uint32_t		target;
	uint32_t                new_target = 0;

	for (shard_id = 0; shard_id < 18; shard_id++) {
		jtc_init_with_layout(&ctx, 18 * 2, 1, 4, OC_EC_16P2G1,
				     g_verbose);
		ctx.enable_print_pool = false;
		verbose_msg("\nTesting with shard id: %d\n", shard_id);
		for (i = 0; i < 18 * 2 * 4 - 18; i++) {
			target = jtc_layout_shard_tgt(&ctx, shard_id);

			jtc_set_status_on_target(&ctx, DRAIN, target);
			jtc_assert_scan_and_layout(&ctx);
			is_true(jtc_has_shard_with_target_rebuilding(&ctx,
				shard_id, &new_target));

			is_true(jtc_has_shard_target_not_rebuilding(&ctx,
				shard_id, target));

			/* Drain finished, take target all the way down */
			jtc_set_status_on_target(&ctx, DOWNOUT, target);
			jtc_assert_scan_and_layout(&ctx);
			is_true(jtc_has_shard_target_not_rebuilding(&ctx,
				shard_id, new_target));
			verbose_msg("%d finished successfully\n\n", i);
		}

		target = jtc_layout_shard_tgt(&ctx, 0);

		jtc_set_status_on_target(&ctx, DRAIN, target);
		jtc_assert_scan_and_layout(&ctx);

		jtc_fini(&ctx);
	}
}

/*
 * ------------------------------------------------
 * Addition
 * ------------------------------------------------
 */
static void
one_server_is_added(void **state)
{
	struct jm_test_ctx	ctx;
	int			new_target_ids[] = {12, 13, 14, 15};

	jtc_init(&ctx, 4, 1, 3, OC_UNKNOWN, g_verbose);
	/* set oid so that it would place a shard in one of the last targets */
	assert_success(jtc_pool_map_extend(&ctx, 1, 1, 3));

	jtc_set_status_on_target(&ctx, EXTEND, 12);
	jtc_set_status_on_target(&ctx, EXTEND, 13);
	jtc_set_status_on_target(&ctx, EXTEND, 14);
	pool_map_init_in_fseq(ctx.po_map);

	/* Make sure that the oid will place on the added target ids */
	is_true(jtc_set_oid_with_shard_in_targets(&ctx, new_target_ids,
						  ARRAY_SIZE(new_target_ids),
						  OC_RP_3G1));
	jtc_assert_scan_and_layout(&ctx);

	/* might have more than one because of other potential data movement,
	 * but should have at least 1
	 */
	is_true(ctx.new.out_nr > 0);
	assert_int_equal(1, ctx.rebuild.out_nr);
	assert_int_equal(1, ctx.reint.out_nr);

	assert_int_equal(ctx.new.out_nr, jtc_get_layout_rebuild_count(&ctx));

	jtc_fini(&ctx);
}

/*
 * ------------------------------------------------
 * Leave in multiple states at same time (no addition)
 * ------------------------------------------------
 */
static void
placement_handles_multiple_states(void **state)
{
	struct jm_test_ctx ctx;
	int ver_after_reint;
	int ver_after_fail;
	int ver_after_drain;
	int ver_after_reint_complete;
	uint32_t reint_tgt_id;
	uint32_t fail_tgt_id;
	uint32_t rebuilding;

	jtc_init_with_layout(&ctx, 4, 1, 8, OC_RP_3G1, g_verbose);

	/* first shard goes down, rebuilt, then reintegrated */
	jtc_set_status_on_shard_target(&ctx, DOWN, 0);
	jtc_set_status_on_shard_target(&ctx, DOWNOUT, 0);
	jtc_set_status_on_shard_target(&ctx, UP, 0);
	reint_tgt_id = jtc_layout_shard_tgt(&ctx, 0);
	assert_success(jtc_create_layout(&ctx));

	rebuilding = jtc_get_layout_rebuild_count(&ctx);
	/* One thing reintegrating */
	assert_int_equal(1, rebuilding);

	/*
	 * Reintegration is now in progress. Grab the version from here
	 * for find reint count
	 */
	ver_after_reint = ctx.ver;

	/* second shard goes down */
	jtc_set_status_on_shard_target(&ctx, DOWN, 1);
	fail_tgt_id = jtc_layout_shard_tgt(&ctx, 1);
	assert_success(jtc_create_layout(&ctx));

	ver_after_fail = ctx.ver;

	rebuilding = jtc_get_layout_rebuild_count(&ctx);
	/* One reintegrating plus one failure recovery, but due to co-location,
	 * some other shards might change their location either after remap.
	 **/
	assert_true(rebuilding >= 2);

	/* third shard is queued for drain */
	jtc_set_status_on_shard_target(&ctx, DRAIN, 2);
	assert_success(jtc_create_layout(&ctx));

	/*
	 * Reintegration is still running, but these other operations have
	 * happened too and are now queued.
	 */
	ver_after_drain = ctx.ver;

	/* During drain or extending, some targets might be in both original
	 * and extending area.
	 */
	/* is_false(jtc_layout_has_duplicate(&ctx)); */

	/*
	 * Compute placement in this state. All three shards should
	 * be moving around
	 */
	jtc_scan(&ctx);
	rebuilding = jtc_get_layout_rebuild_count(&ctx);
	assert_true(rebuilding >= 3);

	/*
	 * Compute find_reint() using the correct version of rebuild which
	 * would have launched when reintegration started
	 *
	 * find_reint() should find only single shard to be reintegrate, since
	 * it use the version after reint.
	 */
	ctx.ver = ver_after_reint;
	jtc_scan(&ctx);
	assert_int_equal(ctx.reint.out_nr, 1);

	ctx.ver = ver_after_fail;
	jtc_scan(&ctx);
	assert_int_equal(ctx.reint.out_nr, 2);

	ctx.ver = ver_after_drain;
	jtc_scan(&ctx);
	assert_int_equal(ctx.reint.out_nr, 3);

	/* Complete the reintegration */
	ctx.ver = ver_after_drain; /* Restore the version first */
	jtc_set_status_on_target(&ctx, UPIN, reint_tgt_id);
	ver_after_reint_complete = ctx.ver;

	/* This would start processing the failure - so check that it'd just
	 * move one thing
	 */
	ctx.ver = ver_after_fail;
	jtc_scan(&ctx);
	assert_int_equal(ctx.rebuild.out_nr, 1);

	/* Complete the rebuild */
	ctx.ver = ver_after_reint_complete; /* Restore the version first */
	jtc_set_status_on_target(&ctx, DOWNOUT, fail_tgt_id);

	/* This would start processing the drain - so check that it'd just
	 * move one thing
	 */
	ctx.ver = ver_after_drain;
	jtc_scan(&ctx);
	assert_int_equal(ctx.rebuild.out_nr, 1);

	/* Remainder is simple / out of scope for this test */

	jtc_fini(&ctx);
}


/*
 * ------------------------------------------------
 * Leave in multiple states at same time (including addition)
 * ------------------------------------------------
 */
static void
placement_handles_multiple_states_with_addition(void **state)
{
	struct jm_test_ctx	ctx;
	uint32_t		rebuilding;

	jtc_init_with_layout(&ctx, 3, 1, 4, OC_RP_3G1, g_verbose);
	/* first shard goes down, rebuilt, then back up */
	jtc_set_status_on_shard_target(&ctx, DOWN, 0);
	jtc_set_status_on_shard_target(&ctx, DOWNOUT, 0);
	jtc_set_status_on_shard_target(&ctx, UP, 0);

	/* a new domain is added */
	jtc_pool_map_extend(&ctx, 1, 1, 4);
	jtc_set_status_on_target(&ctx, EXTEND, 12);
	jtc_set_status_on_target(&ctx, EXTEND, 13);
	jtc_set_status_on_target(&ctx, EXTEND, 14);
	jtc_set_status_on_target(&ctx, EXTEND, 15);
	pool_map_init_in_fseq(ctx.po_map);

	assert_int_equal(pool_map_target_nr(ctx.po_map), 16);

	/* second shard goes down */
	jtc_set_status_on_shard_target(&ctx, DOWN, 1);

	assert_success(jtc_create_layout(&ctx));

	/*
	 * The new failure relocates the reintegrating shard off the spare it sits on: the
	 * spare walk is shared, so failing another target shifts shards that have nothing
	 * to do with it. That spare stays the readable primary of the shard and, being free
	 * in the POST_REBUILD layout, becomes the write-only peer the failed shard is
	 * rebuilt to as well, see layout_keep_relocated_source(). So the same target can
	 * show up twice, but never readable twice.
	 */
	is_false(jtc_layout_has_readable_duplicate(&ctx));

	jtc_scan(&ctx);
	rebuilding = jtc_get_layout_rebuild_count(&ctx);

	/* 1 each for down, up, new ... maybe?  Plus the peers of the relocated shards. */
	assert_true(rebuilding >= 2 && rebuilding <= 5);

	/* Both DOWN and UP target will be remapped during remap */
	assert_int_equal(ctx.rebuild.out_nr, 3);
	/* Adding new targets might make original shard to be remapped
	 * to new location.
	 */
	assert_true(ctx.reint.out_nr == 1 || ctx.reint.out_nr == 2 || ctx.reint.out_nr == 3);

	/* JCH might cause multiple shards remap to the new target */
	assert_true(ctx.new.out_nr >= 1);

	jtc_fini(&ctx);
}

/* The following will test non standard layouts and that:
 * - a layout is able to be created with several different randomly generated
 *   object IDs
 * - that no duplicate targets are used
 * - layout contains expected number of targets
 */

#define TEST_NON_STANDARD_SYSTEMS(domain_count, domain_targets, oc, \
				   expected_target_nr) \
	test_non_standard_systems(__FILE__, __LINE__, domain_count, \
		domain_targets, oc, \
		expected_target_nr)

static void
test_non_standard_systems(const char *file, uint32_t line,
			  uint32_t domain_count, uint32_t *domain_targets,
			  int oc, int expected_target_nr)
{
	struct jm_test_ctx	ctx;
	int			i;

	jtc_init_non_standard(&ctx, domain_count, domain_targets, oc,
			      g_verbose);

	/* test several different object IDs */
	srand(time(NULL));
	for (i = 0; i < 1024; i++) {
		jtc_set_object_meta(&ctx, oc, rand(), rand());
		assert_success(jtc_create_layout(&ctx));
		if (expected_target_nr != ctx.layout->ol_nr) {
			jtc_print_layout_force(&ctx);
			fail_msg("%s:%d expected_target_nr(%d) "
				 "!= ctx.layout->ol_nr(%d)",
				file, line, expected_target_nr,
				ctx.layout->ol_nr);
		}
#if 0
		if (jtc_layout_has_duplicate(&ctx)) {
			jtc_print_layout_force(&ctx);
			print_message("%s:%d Found duplicate for i=%d\n",
				      file, line, i);
		}
#endif
	}

	jtc_fini(&ctx);
}

static void
unbalanced_config(void **state)
{
	uint32_t domain_targets_nr = 10;
	uint32_t domain_targets[domain_targets_nr];
	uint32_t total_targets = 0;

	uint32_t i;

	/* First domain is huge, second is small, 2 targets used */
	domain_targets[0] = 50;
	domain_targets[1] = 2;
	TEST_NON_STANDARD_SYSTEMS(2, domain_targets, OC_RP_2G1, 2);

	/* Reverse: First domain is small, second is huge */
	domain_targets[0] = 2;
	domain_targets[1] = 50;
	TEST_NON_STANDARD_SYSTEMS(2, domain_targets,
				  OC_RP_2G1, 2);

	/* each domain has a different number of targets */
	for (i = 0; i < domain_targets_nr; i++) {
		domain_targets[i] = (i + 1) * 2;
		total_targets += domain_targets[i];
	}

	TEST_NON_STANDARD_SYSTEMS(domain_targets_nr, domain_targets,
				  OC_RP_3G2, 6);

	TEST_NON_STANDARD_SYSTEMS(domain_targets_nr, domain_targets,
				  OC_RP_3GX, (total_targets / 3) * 3);

	/* 2 domains with plenty of targets, 1 domain only has 1. Should still
	 * have plenty of places to put shards
	 */
	domain_targets[0] = 1;
	domain_targets[1] = 5;
	domain_targets[2] = 5;
	TEST_NON_STANDARD_SYSTEMS(3, domain_targets, OC_RP_2G2, 4);
}

static void
check_grp_not_in_same_domain(struct jm_test_ctx *ctx, uint32_t grp_size,
			     uint32_t grp_nr, uint32_t tgt_nr, bool no_duplicate)
{
	int i, j, k;
	uint32_t tgt;
	uint32_t other_tgt;
	int	 miss_cnt = 0;

	for (i = 0; i < grp_nr; i++) {
		for (j = 0; j < grp_size; j++) {
			tgt = jtc_layout_shard_tgt(ctx, grp_size * i + j);
			for (k = j + 1; k < grp_size; k++) {
				other_tgt = jtc_layout_shard_tgt(ctx, grp_size * i + k);
				if (tgt/tgt_nr == other_tgt/tgt_nr) {
					print_message("tgt %u other tgt %u\n", tgt, other_tgt);
					print_message("grp_size %u grp_nr %u tgt_nr %u\n",
						      grp_size, grp_nr, tgt_nr);
					print_message("i %d, j %d k %d\n", i, j, k);
					miss_cnt++;
				}
			}
		}
	}

	assert_true(miss_cnt <= 0);

	if (no_duplicate)
		assert_true(!jtc_layout_has_duplicate(ctx));
}

static void
same_group_shards_not_in_same_domain(void **state)
{
	struct jm_test_ctx	ctx;

	if (!fail_domain_node) {
		print_message("check EC_4P2GX 4 x 2\n");
		jtc_init_with_layout(&ctx, 4, 2, 8, OC_EC_4P2GX, g_verbose);
		check_grp_not_in_same_domain(&ctx, 6, 10, 8, true);
		jtc_fini(&ctx);

		print_message("check EC_8P2GX 6 x 2\n");
		jtc_init_with_layout(&ctx, 6, 2, 8, OC_EC_8P2GX, g_verbose);
		check_grp_not_in_same_domain(&ctx, 10, 9, 8, true);
		jtc_fini(&ctx);
	}

	print_message("check EC_4P2GX 8 x 1\n");
	jtc_init_with_layout(&ctx, 8, 1, 8, OC_EC_4P2GX, g_verbose);
	check_grp_not_in_same_domain(&ctx, 6, 10, 8, true);
	jtc_fini(&ctx);

	print_message("check EC_8P2GX 12 x 1\n");
	jtc_init_with_layout(&ctx, 12, 1, 8, OC_EC_8P2GX, g_verbose);
	check_grp_not_in_same_domain(&ctx, 10, 9, 8, true);
	jtc_fini(&ctx);

	print_message("check EC_2P1G32 16 x 2\n");
	jtc_init_with_layout(&ctx, 16, 2, 4, OC_EC_2P1G32, g_verbose);
	check_grp_not_in_same_domain(&ctx, 3, 32, 4, true);
	jtc_fini(&ctx);

	print_message("check EC_16P2G32 18 x 1\n");
	jtc_init_with_layout(&ctx, 18, 1, 32, OC_EC_16P2G32, g_verbose);
	check_grp_not_in_same_domain(&ctx, 18, 32, 32, true);
	jtc_fini(&ctx);

	print_message("check EC_16P2G32 32 x 1\n");
	jtc_init_with_layout(&ctx, 32, 1, 18, OC_EC_16P2G32, g_verbose);
	check_grp_not_in_same_domain(&ctx, 18, 32, 18, false);
	jtc_fini(&ctx);
}

static void
same_group_shards_not_in_same_domain_multiple_objs(void **state)
{
	struct jm_test_ctx	ctx;
	int			h;

	jtc_init(&ctx, 4, 1, 8, OC_EC_2P1GX, g_verbose);
	for (h = 0; h < 1000; ++h) {
		jtc_set_object_meta(&ctx, OC_EC_2P1GX, h + 1, UINT_MAX);
		assert_success(jtc_create_layout(&ctx));
		check_grp_not_in_same_domain(&ctx, 3, 10, 8, true);
	}
	jtc_fini(&ctx);

	jtc_init(&ctx, 6, 1, 8, OC_EC_4P1GX, g_verbose);
	for (h = 0; h < 1000; ++h) {
		jtc_set_object_meta(&ctx, OC_EC_4P1GX, h + 1, UINT_MAX);
		assert_success(jtc_create_layout(&ctx));
		check_grp_not_in_same_domain(&ctx, 5, 9, 8, true);
	}
	jtc_fini(&ctx);
}

static void
large_shards_over_limited_targets(void **state)
{
	struct jm_test_ctx	ctx;
	int i;

	jtc_init_with_layout(&ctx, 4, 1, 8, OC_RP_2G8, g_verbose);
	for (i = 0; i < 8; i++) {
		jtc_set_status_on_target(&ctx, DOWN, i);
		jtc_scan(&ctx);
		jtc_set_status_on_target(&ctx, DOWNOUT, i);
	}

	assert_success(jtc_create_layout(&ctx));

	for (i = 24; i < 32; i++) {
		jtc_set_status_on_target(&ctx, DOWN, i);
		jtc_scan(&ctx);
		jtc_set_status_on_target(&ctx, DOWNOUT, i);
	}

	assert_success(jtc_create_layout(&ctx));

	jtc_fini(&ctx);
}

static void
_multiple_shards_in_the_same_target(void **state, uint32_t obj_class,
				    uint32_t grp_size, uint32_t grp_cnt)
{
	struct jm_test_ctx	ctx;
	int			tgt;
	int			miss;
	int			i;
	int			j;
	int			k;

	jtc_init_with_layout(&ctx, grp_size, 1, grp_cnt, obj_class, g_verbose);
	for (i = 0; i < grp_size * grp_cnt - 1; i++) {
		jtc_set_status_on_target(&ctx, DOWN, i);
		jtc_scan(&ctx);
		jtc_set_status_on_target(&ctx, DOWNOUT, i);
	}

	miss = 0;
	assert_success(jtc_create_layout(&ctx));
	tgt = jtc_layout_shard_tgt(&ctx, 0);
	for (i = 0; i < grp_cnt; i++) {
		for (j = 0; j < grp_size; j++) {
			int other_tgt = jtc_layout_shard_tgt(&ctx, grp_size * i + j);

			if (other_tgt == -1 || other_tgt != tgt)
				miss++;
		}
	}

	assert_rc_equal(miss, 0);

	for (i = 0; i < grp_size * grp_cnt - 1; i++) {
		jtc_set_status_on_target(&ctx, UP, i);
		jtc_scan(&ctx);
		jtc_set_status_on_target(&ctx, UPIN, i);
	}

	miss = 0;
	assert_success(jtc_create_layout(&ctx));
	for (i = 0; i < grp_cnt; i++) {
		for (j = 0; j < grp_size; j++) {
			tgt = jtc_layout_shard_tgt(&ctx, grp_size * i + j);
			for (k = j + 1; k < grp_size; k++) {
				int other_tgt = jtc_layout_shard_tgt(&ctx, grp_size * i + k);

				if (other_tgt == tgt || other_tgt / grp_cnt == tgt / grp_cnt)
					miss++;
			}
		}
	}

	assert_rc_equal(miss, 0);
	jtc_fini(&ctx);
}

static void
multiple_shards_in_the_same_target(void **state)
{
	print_message("Check OC_RP_2G4\n");
	_multiple_shards_in_the_same_target(state, OC_RP_2G4, 2, 4);
	print_message("Check OC_RP_6G1\n");
	_multiple_shards_in_the_same_target(state, OC_RP_6G1, 6, 1);
	print_message("Check OC_EC_4P2G8\n");
	_multiple_shards_in_the_same_target(state, OC_EC_4P2G8, 6, 8);
	print_message("Check OC_EC_8P2G8\n");
	_multiple_shards_in_the_same_target(state, OC_EC_8P2G8, 10, 8);
	print_message("Check OC_EC_16P2G8\n");
	_multiple_shards_in_the_same_target(state, OC_EC_16P2G8, 18, 8);
}

static void
shards_over_xpf(void **state)
{
	struct jm_test_ctx	ctx;
	int			tgt = -1;
	int			i;
	int			rebuilding_shards = 0;

	jtc_init_with_layout(&ctx, 8, 1, 8, OC_RP_XSF, g_verbose);
	for (i = 56; i < 64; i++)
		jtc_set_status_on_target(&ctx, DOWN, i);

	assert_success(jtc_create_layout(&ctx));
	for (i = 0; i < ctx.layout->ol_nr; i++) {
		if (ctx.layout->ol_shards[i].po_rebuilding) {
			tgt = ctx.layout->ol_shards[i].po_target;
			break;
		}
	}

	assert_true(tgt != -1);
	for (i = (tgt / 8) * 8; i < (tgt/ 8 + 1) * 8; i++)
		jtc_set_status_on_target(&ctx, DOWN, i);

	assert_success(jtc_create_layout(&ctx));
	for (i = 56; i < 64; i++)
		jtc_set_status_on_target(&ctx, DOWNOUT, i);

	assert_success(jtc_create_layout(&ctx));

	for (i = 0; i < ctx.layout->ol_nr; i++) {
		if (ctx.layout->ol_shards[i].po_rebuilding)
			rebuilding_shards++;
	}

	assert_true(rebuilding_shards == 2);

	jtc_fini(&ctx);
}

static void
_same_group_shards_not_in_same_domain_fail(void **state, uint32_t oclass, uint32_t grp_size,
					   uint32_t grp_nr, uint32_t domain_nr, uint32_t rank_nr,
					   uint32_t tgt_nr)
{
	struct jm_test_ctx	ctx;
	int	i;

	jtc_init_with_layout(&ctx, domain_nr, rank_nr, tgt_nr, oclass, g_verbose);
	check_grp_not_in_same_domain(&ctx, grp_size, grp_nr, tgt_nr, true);

	for (i = 0; i < tgt_nr; i++)
		jtc_set_status_on_target(&ctx, DOWN, i);

	assert_success(jtc_create_layout(&ctx));
	check_grp_not_in_same_domain(&ctx, grp_size, grp_nr, tgt_nr, true);

	for (i = tgt_nr; i < 2 * tgt_nr; i++)
		jtc_set_status_on_target(&ctx, DOWN, i);

	assert_success(jtc_create_layout(&ctx));
	check_grp_not_in_same_domain(&ctx, grp_size, grp_nr, tgt_nr, true);

	jtc_fini(&ctx);
}

static void
same_group_shards_not_in_same_domain_with_fail(void **state)
{
	if (!fail_domain_node) {
		print_message("check OC_EC_4P2G8 with 4 x 2.\n");
		_same_group_shards_not_in_same_domain_fail(state, OC_EC_4P2G8, 6, 8, 4, 2, 8);
		print_message("check OC_EC_16P2G8 with 10 x 2.\n");
		_same_group_shards_not_in_same_domain_fail(state, OC_EC_16P2G8, 18, 8, 10, 2, 8);
		print_message("check OC_EC_8P2G8 with 6 x 2.\n");
		_same_group_shards_not_in_same_domain_fail(state, OC_EC_8P2G8, 10, 8, 6, 2, 8);
	}

	print_message("check OC_EC_4P2G8 with 8 x 1.\n");
	_same_group_shards_not_in_same_domain_fail(state, OC_EC_4P2G8, 6, 8, 8, 1, 8);
	print_message("check OC_EC_8P2G8 with 12 x 1.\n");
	_same_group_shards_not_in_same_domain_fail(state, OC_EC_8P2G8, 10, 8, 12, 1, 8);
	print_message("check OC_EC_16P2G8 with 20 x 1.\n");
	_same_group_shards_not_in_same_domain_fail(state, OC_EC_16P2G8, 18, 8, 20, 1, 8);
}

static void
_fail_shard_during_reintegration(void **state, uint32_t domain_nr, uint32_t node_nr,
				 uint32_t tgt_nr, uint32_t objclass, uint32_t reint_tgt_start,
				 uint32_t reint_tgt_nr, uint32_t fail_tgt_start,
				 uint32_t fail_tgt_nr, uint32_t accept_remain)
{
	struct jm_test_ctx	ctx;
	struct pl_obj_layout	*reint_layout;
	int			i, j;
	uint32_t		grp_size;

	jtc_init_with_layout(&ctx, domain_nr, node_nr, tgt_nr, objclass, g_verbose);
	for (i = reint_tgt_start; i < reint_tgt_start + reint_tgt_nr; i++)
		jtc_set_status_on_target(&ctx, DOWN, i);

	for (i = reint_tgt_start; i < reint_tgt_start + reint_tgt_nr; i++)
		jtc_set_status_on_target(&ctx, DOWNOUT, i);

	for (i = reint_tgt_start; i < reint_tgt_start + reint_tgt_nr; i++)
		jtc_set_status_on_target(&ctx, UP, i);

	assert_success(jtc_create_layout(&ctx));
	reint_layout = ctx.layout;
	ctx.is_layout_set = false;
	ctx.layout = NULL;
	/* Fail nodes during reintegration */
	for (i = fail_tgt_start; i < fail_tgt_start + fail_tgt_nr; i++)
		jtc_set_status_on_target(&ctx, DOWN, i);

	assert_success(jtc_create_layout(&ctx));
	grp_size = min(reint_layout->ol_grp_size, ctx.layout->ol_grp_size);
	for (i = 0; i < reint_layout->ol_grp_nr; i++) {
		int remain = 0;

		for (j = 0; j < grp_size; j++) {
			struct pl_obj_shard	*shard;
			struct pl_obj_shard	*new_shard;

			shard = &reint_layout->ol_shards[i * reint_layout->ol_grp_size + j];
			new_shard = &ctx.layout->ol_shards[i * ctx.layout->ol_grp_size + j];
			if (shard->po_target == new_shard->po_target &&
			    !new_shard->po_rebuilding && !new_shard->po_reintegrating)
				remain++;
		}
		assert_true(remain >= accept_remain);
	}

	pl_obj_layout_free(reint_layout);
	jtc_fini(&ctx);
}

static void
fail_shard_during_reintegration(void **state)
{
	print_message("check 4 2 8 OC_RP_3GX\n");
	_fail_shard_during_reintegration(state, 4, 2, 8, OC_RP_3GX, 0, 8, 8, 8, 2);
	print_message("check 8 1 8 OC_RP_3GX\n");
	_fail_shard_during_reintegration(state, 8, 1, 8, OC_RP_3GX, 0, 8, 8, 8, 2);
	print_message("check 32 1 16 OC_EC_8P2GX\n");
	_fail_shard_during_reintegration(state, 32, 1, 16, OC_EC_8P2GX, 0, 16, 16, 32, 8);
	print_message("check 200 1 16 OC_EC_16P2GX case 1\n");
	_fail_shard_during_reintegration(state, 200, 1, 16, OC_EC_16P2GX, 0, 16, 16, 32, 16);
	print_message("check 200 1 16 OC_EC_16P2GX case 2\n");
	_fail_shard_during_reintegration(state, 200, 1, 16, OC_EC_16P2GX, 0, 16, 16, 32, 16);
	print_message("check 200 1 16 OC_EC_16P2GX case 3\n");
	_fail_shard_during_reintegration(state, 200, 1, 16, OC_EC_16P2GX, 0, 16, 48, 32, 16);
}

static void
compare_layout(struct pl_obj_layout *layout1, struct pl_obj_layout *layout2,
	       uint32_t min_diff)
{
	int i, j;

	for (i = 0; i < layout1->ol_grp_nr; i++) {
		int diff = 0;

		for (j = 0; j < layout1->ol_grp_size; j++) {
			struct pl_obj_shard	*shard1;
			struct pl_obj_shard	*shard2;

			shard1 = &layout1->ol_shards[i * layout1->ol_grp_size + j];
			shard2 = &layout2->ol_shards[i * layout2->ol_grp_size + j];
			if (shard1->po_target != shard2->po_target || shard1->po_target == -1 ||
			    shard2->po_target == -1 || shard1->po_rebuilding ||
			    shard1->po_reintegrating || shard2->po_rebuilding ||
			    shard2->po_reintegrating)
				diff++;
		}
		assert_true(diff <= min_diff);
	}
}

static void
_fail_reintegrate_multiple_ranks(void **state, uint32_t domain_nr, uint32_t node_nr,
				 uint32_t tgt_nr, uint32_t objclass, uint32_t *fail_tgt_offsets,
				 uint32_t *fail_tgt_nrs, uint32_t fail_tgt_num,
				 uint32_t accept_remain)
{
	struct jm_test_ctx	ctx;
	struct pl_obj_layout	*origin_layout;
	struct pl_obj_layout	*fail_layout;
	struct pl_obj_layout	*reint_layout;
	int			i, j;

	jtc_init_with_layout(&ctx, domain_nr, node_nr, tgt_nr, objclass, g_verbose);
	assert_success(jtc_create_layout(&ctx));
	origin_layout = ctx.layout;
	ctx.is_layout_set = false;
	ctx.layout = NULL;

	for (i = 0; i < 2; i++) {
		for (j = 0; j < fail_tgt_nrs[i]; j++) {
			uint32_t tgt = j + fail_tgt_offsets[i];

			jtc_set_status_on_target(&ctx, DOWN, tgt);
			jtc_set_status_on_target(&ctx, DOWNOUT, tgt);
		}
	}

	assert_success(jtc_create_layout(&ctx));
	fail_layout = ctx.layout;
	ctx.is_layout_set = false;
	ctx.layout = NULL;
	compare_layout(origin_layout, fail_layout, 2);

	pl_obj_layout_free(origin_layout);
	origin_layout = fail_layout;
	for (i = 2; i < 4; i++) {
		for (j = 0; j < fail_tgt_nrs[i]; j++) {
			uint32_t tgt = j + fail_tgt_offsets[i];

			jtc_set_status_on_target(&ctx, DOWN, tgt);
			jtc_set_status_on_target(&ctx, DOWNOUT, tgt);
		}
	}
	assert_success(jtc_create_layout(&ctx));
	fail_layout = ctx.layout;
	ctx.is_layout_set = false;
	ctx.layout = NULL;
	compare_layout(origin_layout, fail_layout, 2);

	pl_obj_layout_free(origin_layout);
	origin_layout = fail_layout;
	for (i = 3; i >= 2; i--) {
		for (j = 0; j < fail_tgt_nrs[i]; j++) {
			uint32_t tgt = j + fail_tgt_offsets[i];

			jtc_set_status_on_target(&ctx, UP, tgt);
			jtc_set_status_on_target(&ctx, UPIN, tgt);
		}
	}
	assert_success(jtc_create_layout(&ctx));
	reint_layout = ctx.layout;
	ctx.is_layout_set = false;
	ctx.layout = NULL;
	compare_layout(origin_layout, reint_layout, 2);

	pl_obj_layout_free(origin_layout);
	origin_layout = reint_layout;
	for (i = 0; i <= 2; i++) {
		for (j = 0; j < fail_tgt_nrs[i]; j++) {
			uint32_t tgt = j + fail_tgt_offsets[i];

			jtc_set_status_on_target(&ctx, UP, tgt);
			jtc_set_status_on_target(&ctx, UPIN, tgt);
		}
	}
	assert_success(jtc_create_layout(&ctx));
	reint_layout = ctx.layout;
	ctx.is_layout_set = false;
	ctx.layout = NULL;
	compare_layout(origin_layout, reint_layout, 2);

	pl_obj_layout_free(origin_layout);
	pl_obj_layout_free(reint_layout);
	jtc_fini(&ctx);
}

static void
fail_reintegrate_multiple_ranks(void **state)
{
	uint32_t fail_tgt_offsets[4];
	uint32_t fail_tgt_nrs[4];

	fail_tgt_offsets[0]=0;
	fail_tgt_offsets[1]=16;
	fail_tgt_offsets[2]=32;
	fail_tgt_offsets[3]=64;
	fail_tgt_nrs[0] = 8;
	fail_tgt_nrs[1] = 8;
	fail_tgt_nrs[2] = 8;
	fail_tgt_nrs[3] = 8;
	print_message("check 20 2 8 OC_RP_3GX\n");
	_fail_reintegrate_multiple_ranks(state, 20, 2, 8, OC_RP_3GX, fail_tgt_offsets,
					 fail_tgt_nrs, 3, 2);
	print_message("check 20 2 8 EC_8P2_GX\n");
	_fail_reintegrate_multiple_ranks(state, 20, 2, 8, OC_EC_8P2GX, fail_tgt_offsets,
					 fail_tgt_nrs, 3, 2);
	print_message("check 20 2 8 EC_16P2_GX\n");
	_fail_reintegrate_multiple_ranks(state, 20, 2, 8, OC_EC_16P2GX, fail_tgt_offsets,
					 fail_tgt_nrs, 3, 2);

	print_message("check 40 1 8 OC_RP_3GX\n");
	_fail_reintegrate_multiple_ranks(state, 20, 2, 8, OC_RP_3GX, fail_tgt_offsets,
					 fail_tgt_nrs, 3, 2);
	print_message("check 40 1 8 EC_8P2_GX\n");
	_fail_reintegrate_multiple_ranks(state, 20, 2, 8, OC_EC_8P2GX, fail_tgt_offsets,
					 fail_tgt_nrs, 3, 2);
	print_message("check 40 1 8 EC_16P2_GX\n");
	_fail_reintegrate_multiple_ranks(state, 20, 2, 8, OC_EC_16P2GX, fail_tgt_offsets,
					 fail_tgt_nrs, 3, 2);


}

static void
fail_multiple_ranks(void **state)
{
	struct jm_test_ctx	ctx;
	int i;

	jtc_init(&ctx, 3, 2, 2, OC_RP_2G4, g_verbose);

	jtc_set_status_on_target(&ctx, DOWN, 0);
	jtc_set_status_on_target(&ctx, DOWN, 1);
	jtc_set_status_on_target(&ctx, DOWN, 4);
	jtc_set_status_on_target(&ctx, DOWN, 5);

	for (i = 0; i < 100; ++i) {
		daos_obj_set_oid(&ctx.oid, DAOS_OT_ARRAY_BYTE, OR_RP_2, 4, 0);
		ctx.oid.lo = i;
		assert_success(jtc_create_layout(&ctx));
		if (fail_domain_node)
			check_grp_not_in_same_domain(&ctx, 2, 4, 4, false);
		else
			check_grp_not_in_same_domain(&ctx, 2, 4, 2, false);

	}

	jtc_fini(&ctx);
}

/**
 * Generate the layout of @oid with a specific daos_obj_open() mode. DAOS_OO_RO selects the
 * PRE_REBUILD layout, which is what the rebuild migration fetch and every read only client
 * use (see jump_map_obj_place()).
 */
static int
jtc_place_mode(struct jm_test_ctx *ctx, daos_obj_id_t oid, unsigned int mode,
	       struct pl_obj_layout **layout)
{
	struct daos_obj_md md = {0};

	md.omd_id  = oid;
	md.omd_ver = pool_map_get_version(ctx->po_map);
	*layout    = NULL;

	return pl_obj_place(ctx->pl_map, PLT_LAYOUT_VERSION, &md, mode, NULL, layout);
}

/* place the way the rebuild scanner and the EC aggregation do: read only, up to one group */
static int
jtc_place_grp(struct jm_test_ctx *ctx, daos_obj_id_t oid, uint32_t grp,
	      struct pl_obj_layout **layout)
{
	struct daos_obj_md md = {0};

	md.omd_id       = oid;
	md.omd_ver      = pool_map_get_version(ctx->po_map);
	md.omd_flags    = PL_FL_GRP_SPEC;
	md.omd_grp_spec = grp;
	*layout         = NULL;

	return pl_obj_place(ctx->pl_map, PLT_LAYOUT_VERSION, &md, DAOS_OO_RO, NULL, layout);
}

/*
 * The layout of a single group, as the rebuild scanner and the EC aggregation ask for it, is
 * compared against a reference layout truncated the same way. That group has to come out the
 * same as in the full layout, targets and rebuilding flags alike.
 */
static void
jtc_assert_grp_layout(struct jm_test_ctx *ctx, daos_obj_id_t oid, struct pl_obj_layout *full)
{
	uint32_t g;

	for (g = 0; g < full->ol_grp_nr; g++) {
		struct pl_obj_layout *part;
		uint32_t              i;

		assert_success(jtc_place_grp(ctx, oid, g, &part));
		assert_int_equal(part->ol_grp_size, full->ol_grp_size);
		assert_int_equal(part->ol_grp_nr, g + 1);
		for (i = g * full->ol_grp_size; i < (g + 1) * full->ol_grp_size; i++) {
			assert_int_equal(part->ol_shards[i].po_target,
					 full->ol_shards[i].po_target);
			assert_int_equal(part->ol_shards[i].po_rebuilding,
					 full->ol_shards[i].po_rebuilding);
		}
		pl_obj_layout_free(part);
	}
}

/*
 * A shard which was already remapped by an earlier rebuild can be relocated to a different
 * spare when a new and otherwise unrelated target fails: the spares are handed out
 * sequentially over a shared used-target bitmap, and a shard whose spare candidate is
 * unavailable is requeued with the fseq of that candidate, see determine_valid_spares().
 *
 * Left alone, the CURRENT layout points at the new target, which has never been written to,
 * while the data is on the old one, which the write path does not use any more from the new
 * pool map version on: the migration fetch and every read only client, which both use the
 * PRE_REBUILD layout, read stale data from the old target, and a read-write client is offered
 * the empty new target, unless the remap happened to flag it along the way.
 *
 * layout_keep_relocated_source() handles such a shard the way a drain is handled: the old
 * target stays the readable primary and the new one is appended as a write-only peer, so
 * that both are written to and the migration copies the old one to the new one.
 *
 * The checks below state what a client can rely on for any layout pair, and are shared by
 * the scenarios:
 *
 * 1. Every readable entry of the PRE_REBUILD layout which sits on a serving target is still
 *    written to, i.e. is in the write set of the same shard in the CURRENT layout.
 *
 * 2. Every readable entry of the CURRENT layout holds the data: its target was already in the
 *    write set of the shard before the new failure, if the shard had a readable copy then.
 *
 * 3. No target carries two readable entries of one group. The same target can be readable for
 *    one shard and write-only for another, which a drain or a reintegration produce today.
 *
 * 4. Every migration destination the rebuild scanner comes up with is in the write set.
 *
 * 5. The layout of a single group, as the scanner asks for it, matches the full layout.
 */
struct jtc_wb_stats {
	uint32_t kept;      /* PRE_REBUILD read sources kept in the write set */
	uint32_t relocated; /* shards given a write-only peer on a fresh, healthy spare */
	uint32_t peered;    /* CURRENT entries beyond the base group size */
};

static bool
jtc_tgt_is_serving(struct jm_test_ctx *ctx, uint32_t tgt_id)
{
	struct pool_target *tgt;

	assert_int_equal(1, pool_map_find_target(ctx->po_map, tgt_id, &tgt));

	return pool_target_avail(tgt, PO_COMP_ST_UPIN | PO_COMP_ST_DRAIN);
}

/* is @tgt in the write set of @shard, i.e. anywhere in the (extended) layout for that shard */
static bool
jtc_in_write_set(struct pl_obj_layout *layout, uint32_t shard, uint32_t tgt)
{
	int i;

	for (i = 0; i < layout->ol_nr; i++)
		if (layout->ol_shards[i].po_shard == shard && layout->ol_shards[i].po_target == tgt)
			return true;

	return false;
}

static void
jtc_assert_write_both(struct jm_test_ctx *ctx, daos_obj_id_t oid, struct pl_obj_layout *before,
		      struct jtc_wb_stats *st)
{
	struct pl_obj_layout *cur;
	struct pl_obj_layout *ro;
	struct daos_obj_md    md = {0};
	uint32_t              tgts[64];
	uint32_t              shards[64];
	uint32_t              g, i, j;
	int                   nr;

	assert_success(jtc_place_mode(ctx, oid, 0, &cur));
	assert_success(jtc_place_mode(ctx, oid, DAOS_OO_RO, &ro));
	assert_int_equal(cur->ol_grp_nr, ro->ol_grp_nr);
	assert_true(cur->ol_grp_size >= ro->ol_grp_size);

	/* 1. read sources of the PRE_REBUILD layout are still written to */
	for (i = 0; i < ro->ol_nr; i++) {
		struct pl_obj_shard *s = &ro->ol_shards[i];

		if (s->po_target == (uint32_t)-1 || s->po_rebuilding ||
		    !jtc_tgt_is_serving(ctx, s->po_target))
			continue;
		if (!jtc_in_write_set(cur, s->po_shard, s->po_target))
			fail_msg("shard %u: PRE_REBUILD reads tgt %u, CURRENT does not write it",
				 s->po_shard, s->po_target);
		st->kept++;
	}

	/* 2. readable entries of the CURRENT layout hold the data */
	for (i = 0; i < cur->ol_nr; i++) {
		struct pl_obj_shard *s            = &cur->ol_shards[i];
		bool                 had_readable = false;

		if (s->po_target == (uint32_t)-1)
			continue;
		if (i % cur->ol_grp_size >= ro->ol_grp_size)
			st->peered++;
		if (s->po_rebuilding || before == NULL)
			continue;
		for (j = 0; j < before->ol_nr; j++) {
			struct pl_obj_shard *b = &before->ol_shards[j];

			if (b->po_shard == s->po_shard && b->po_target != (uint32_t)-1 &&
			    !b->po_rebuilding)
				had_readable = true;
		}
		if (had_readable && !jtc_in_write_set(before, s->po_shard, s->po_target))
			fail_msg("shard %u: CURRENT reads tgt %u, which was never written to",
				 s->po_shard, s->po_target);
	}

	/* 3. one readable entry per target and group */
	for (g = 0; g < cur->ol_grp_nr; g++) {
		for (i = g * cur->ol_grp_size; i < (g + 1) * cur->ol_grp_size; i++) {
			struct pl_obj_shard *a = &cur->ol_shards[i];

			if (a->po_target == (uint32_t)-1 || a->po_rebuilding)
				continue;
			for (j = i + 1; j < (g + 1) * cur->ol_grp_size; j++) {
				struct pl_obj_shard *b = &cur->ol_shards[j];

				if (b->po_target == a->po_target && !b->po_rebuilding)
					fail_msg(
					    "tgt %u readable twice in group %u: shard %u and %u",
					    a->po_target, g, a->po_shard, b->po_shard);
			}
		}
	}

	/* 4. migration destinations are in the write set */
	md.omd_id  = oid;
	md.omd_ver = pool_map_get_version(ctx->po_map);
	nr = pl_obj_find_rebuild(ctx->pl_map, PLT_LAYOUT_VERSION, &md, NULL, md.omd_ver, tgts,
				 shards, ARRAY_SIZE(tgts));
	assert_true(nr >= 0);
	for (i = 0; i < (uint32_t)nr; i++)
		if (!jtc_in_write_set(cur, shards[i], tgts[i]))
			fail_msg("shard %u: migrated to tgt %u, which CURRENT does not write",
				 shards[i], tgts[i]);

	/* 5. the single group layout matches */
	jtc_assert_grp_layout(ctx, oid, ro);

	/*
	 * A relocated shard is one whose readable primary sits on a spare of an earlier
	 * rebuild (po_fseq > 1) and which got a write-only peer on a target which has never
	 * failed and is not being reintegrated or extended.
	 */
	for (i = 0; i < cur->ol_nr; i++) {
		struct pl_obj_shard *s = &cur->ol_shards[i];
		struct pool_target  *tgt;

		if (s->po_target == (uint32_t)-1 || !s->po_rebuilding || s->po_reintegrating ||
		    i % cur->ol_grp_size < ro->ol_grp_size)
			continue;
		assert_int_equal(1, pool_map_find_target(ctx->po_map, s->po_target, &tgt));
		if (tgt->ta_comp.co_status != PO_COMP_ST_UPIN || tgt->ta_comp.co_fseq > 1)
			continue;
		for (j = 0; j < cur->ol_nr; j++) {
			struct pl_obj_shard *p = &cur->ol_shards[j];

			if (p->po_shard != s->po_shard || p->po_rebuilding || p->po_fseq <= 1 ||
			    p->po_target == (uint32_t)-1)
				continue;
			assert_int_equal(1, pool_map_find_target(ctx->po_map, p->po_target, &tgt));
			if (tgt->ta_comp.co_status == PO_COMP_ST_UPIN)
				st->relocated++;
		}
	}

	pl_obj_layout_free(cur);
	pl_obj_layout_free(ro);
}

static void
jtc_wb_gen_oid(daos_obj_id_t *oid, uint32_t o, daos_oclass_id_t oc)
{
	gen_oid(oid, o + 1, UINT64_MAX, oc);
}

/*
 * A completed rebuild has left shards on spares, then a new failure hits. Nothing else is in
 * flight, so any peer entry in the CURRENT layout is one the relocation handling appended.
 */
static void
_no_stale_read_source(uint32_t domain_nr, uint32_t target_nr, daos_oclass_id_t oc,
		      uint32_t out_domains, uint32_t down_domains, uint32_t obj_nr)
{
	struct jm_test_ctx     ctx;
	struct pl_obj_layout **before;
	struct jtc_wb_stats    st      = {0};
	uint32_t               down_lo = out_domains * target_nr;
	uint32_t               down_hi = down_lo + down_domains * target_nr;
	uint32_t               i, o;

	jtc_init(&ctx, domain_nr, 1, target_nr, oc, g_verbose);

	/* the first failures, whose rebuild has completed */
	for (i = 0; i < down_lo; i++)
		jtc_set_status_on_target(&ctx, DOWN, i);
	for (i = 0; i < down_lo; i++)
		jtc_set_status_on_target(&ctx, DOWNOUT, i);

	/* remember where the data is written before the next, unrelated failure */
	D_ALLOC_ARRAY(before, obj_nr);
	assert_non_null(before);
	for (o = 0; o < obj_nr; o++) {
		daos_obj_id_t oid;

		jtc_wb_gen_oid(&oid, o, oc);
		assert_success(jtc_place_mode(&ctx, oid, 0, &before[o]));
		assert_int_equal(before[o]->ol_shard_peers, 0);
	}

	/* the new failure, its rebuild is the one which is ongoing */
	for (i = down_lo; i < down_hi; i++)
		jtc_set_status_on_target(&ctx, DOWN, i);

	for (o = 0; o < obj_nr; o++) {
		daos_obj_id_t oid;

		jtc_wb_gen_oid(&oid, o, oc);
		jtc_assert_write_both(&ctx, oid, before[o], &st);
	}

	/* the scenario has to actually relocate something, otherwise the checks above are
	 * not testing anything
	 */
	print_message("%u read sources kept, %u shards relocated, %u peer entries\n", st.kept,
		      st.relocated, st.peered);
	assert_true(st.relocated > 0);
	assert_int_equal(st.peered, st.relocated);

	for (o = 0; o < obj_nr; o++)
		pl_obj_layout_free(before[o]);
	D_FREE(before);
	jtc_fini(&ctx);
}

static void
no_stale_read_source(void **state)
{
	/* 4 ranks x 4 targets, replicated: the pool shape this was first seen on */
	_no_stale_read_source(4, 4, OC_RP_4G2, 1, 1, 500);
	/* EC over a pool with less spare room, where the current layout loses the flag too */
	_no_stale_read_source(6, 4, OC_EC_4P2G2, 2, 1, 500);
}

/*
 * NEW domains count towards the object class limit but are not initial placement candidates.
 * A five-shard group over four old ranks can therefore reuse a domain during the initial
 * pass. After a failure, CURRENT and PRE_REBUILD can choose different initial targets even
 * though no target is DOWNOUT or undergoing ordinary reintegration.
 */
static void
extension_preserves_read_sources(void **state)
{
	const struct {
		daos_oclass_id_t oc;
		uint32_t         targets;
	} cases[] = {{OC_RP_5G1, 2}, {OC_RP_5G2, 4}, {OC_EC_4P1G1, 2}, {OC_EC_4P1G2, 4}};
	uint32_t c, lv, adding, o, i;

	for (c = 0; c < ARRAY_SIZE(cases); c++) {
		for (lv = 1; lv <= 2; lv++) {
			for (adding = 0; adding <= 1; adding++) {
				struct jm_test_ctx      ctx;
				struct pl_obj_layout   *before[32];
				daos_obj_id_t           oids[ARRAY_SIZE(before)];
				struct pl_map_init_attr attr = {
				    .ia_type            = PL_TYPE_JUMP_MAP,
				    .ia_jump_map.domain = PO_COMP_TP_RANK,
				};

				jtc_init(&ctx, 4, 1, cases[c].targets, cases[c].oc, g_verbose);
				assert_success(jtc_pool_map_extend(&ctx, 1, 1, cases[c].targets));
				if (adding)
					for (i = 4 * cases[c].targets; i < 5 * cases[c].targets;
					     i++)
						jtc_set_status_on_target(&ctx, POOL_EXTEND, i);
				pl_map_decref(ctx.pl_map);
				assert_success(pl_map_create(ctx.po_map, &attr, &ctx.pl_map));

				for (o = 0; o < ARRAY_SIZE(before); o++) {
					uint64_t           lo = 0x9e3779b97f4a7c15ULL * (o + 1);
					struct daos_obj_md md = {0};

					gen_oid(&oids[o], lo, lo >> 32, cases[c].oc);
					oids[o].hi =
					    (oids[o].hi & ~OID_FMT_TYPE_MASK) |
					    ((uint64_t)DAOS_OT_AKEY_LEXICAL << OID_FMT_TYPE_SHIFT);
					md.omd_id  = oids[o];
					md.omd_ver = pool_map_get_version(ctx.po_map);
					assert_success(pl_obj_place(ctx.pl_map, lv, &md, DAOS_OO_RW,
								    NULL, &before[o]));
				}

				jtc_set_status_on_target(&ctx, DOWN, 4 * cases[c].targets - 1);
				for (o = 0; o < ARRAY_SIZE(before); o++) {
					struct daos_obj_md    md = {.omd_id = oids[o]};
					struct pl_obj_layout *cur;
					struct pl_obj_layout *pre;

					md.omd_ver = pool_map_get_version(ctx.po_map);
					assert_success(pl_obj_place(ctx.pl_map, lv, &md, DAOS_OO_RW,
								    NULL, &cur));
					assert_success(pl_obj_place(ctx.pl_map, lv, &md, DAOS_OO_RO,
								    NULL, &pre));
					for (i = 0; i < pre->ol_nr; i++) {
						struct pl_obj_shard *s = &pre->ol_shards[i];

						if (s->po_target == (uint32_t)-1 ||
						    s->po_rebuilding ||
						    !jtc_tgt_is_serving(&ctx, s->po_target))
							continue;
						assert_true(jtc_in_write_set(before[o], s->po_shard,
									     s->po_target));
						if (!jtc_in_write_set(cur, s->po_shard,
								      s->po_target))
							fail_msg(
							    "class %u layout v%u adding %u "
							    "oid " DF_OID
							    ": shard %u PRE_REBUILD reads "
							    "tgt %u, CURRENT does not write it",
							    cases[c].oc, lv, adding,
							    DP_OID(oids[o]), s->po_shard,
							    s->po_target);
					}
					for (i = 0; i < cur->ol_nr; i++) {
						struct pl_obj_shard *s = &cur->ol_shards[i];

						if (s->po_target != (uint32_t)-1 &&
						    !s->po_rebuilding)
							assert_true(jtc_in_write_set(
							    before[o], s->po_shard, s->po_target));
					}
					pl_obj_layout_free(before[o]);
					pl_obj_layout_free(cur);
					pl_obj_layout_free(pre);
				}
				jtc_fini(&ctx);
			}
		}
	}
}

static void
relocation_peer_alloc_failure(void **state)
{
	struct jm_test_ctx    ctx;
	struct pl_obj_layout *layout = NULL;
	struct d_fault_attr_t attr   = {
	      .fa_interval      = UINT32_MAX,
	      .fa_probability_x = 1,
	      .fa_probability_y = 1,
	      .fa_max_faults    = 1,
        };
	struct d_fault_attr_t *saved_mem;
	unsigned int           saved_inject;
	daos_obj_id_t          oid;
	uint32_t               i;
	int                    rc;

	rc = d_fault_inject_init();
	if (rc == -DER_NOSYS)
		skip();
	assert_success(rc);
	jtc_init(&ctx, 4, 1, 4, OC_RP_4G2, g_verbose);
	for (i = 0; i < 4; i++)
		jtc_set_status_on_target(&ctx, DOWN, i);
	for (i = 0; i < 4; i++)
		jtc_set_status_on_target(&ctx, DOWNOUT, i);
	for (i = 4; i < 8; i++)
		jtc_set_status_on_target(&ctx, DOWN, i);

	/* With no drain/reintegration, extra entries can only be relocation peers. */
	for (i = 0; i < 500; i++) {
		bool extended;

		jtc_wb_gen_oid(&oid, i, OC_RP_4G2);
		assert_success(jtc_place_mode(&ctx, oid, 0, &layout));
		extended = layout->ol_grp_size > 4;
		pl_obj_layout_free(layout);
		layout = NULL;
		if (extended)
			break;
	}
	assert_true(i < 500);

	assert_success(D_SPIN_INIT(&attr.fa_lock, PTHREAD_PROCESS_PRIVATE));
	saved_mem        = d_fault_attr_mem;
	saved_inject     = d_fault_inject;
	d_fault_attr_mem = &attr;
	d_fault_inject   = 1;
	rc               = jtc_place_mode(&ctx, oid, 0, &layout);
	d_fault_inject   = saved_inject;
	d_fault_attr_mem = saved_mem;
	assert_success(rc);
	pl_obj_layout_free(layout);
	layout = NULL;
	assert_true(attr.fa_num_hits > 0);
	assert_int_equal(attr.fa_num_faults, 0);

	/*
	 * The final allocation is pl_map_extend()'s peer array. Count it rather than
	 * depending on the number of allocations needed to generate the two layouts.
	 */
	attr.fa_interval = attr.fa_num_hits;
	attr.fa_num_hits = 0;
	d_fault_attr_mem = &attr;
	d_fault_inject   = 1;
	rc               = jtc_place_mode(&ctx, oid, 0, &layout);
	d_fault_inject   = saved_inject;
	d_fault_attr_mem = saved_mem;
	D_SPIN_DESTROY(&attr.fa_lock);
	jtc_fini(&ctx);
	assert_success(d_fault_inject_fini());

	/* Never return a layout with restored primaries but missing write-only peers. */
	assert_int_equal(attr.fa_num_faults, 1);
	assert_int_equal(rc, -DER_NOMEM);
	assert_null(layout);
}

/*
 * The same, with a drain, a reintegration or an extension in flight as well, so that the
 * layouts carry peers of their own already and the relocation peer has to come out of the
 * diff against the POST_REBUILD layout, see jump_map_obj_extend_layout(). That diff names the
 * target the migration really goes to, which, with a reintegration in flight, is not the spare
 * the CURRENT remap came up with.
 */
static void
_no_hidden_peer_source(uint32_t domain_nr, uint32_t target_nr, daos_oclass_id_t oc,
		       uint32_t out_domains, bool drain, uint32_t obj_nr, struct jtc_wb_stats *st)
{
	struct jm_test_ctx     ctx;
	struct pl_obj_layout **before;
	uint32_t               out_hi  = out_domains * target_nr;
	uint32_t               mid_lo  = out_hi;
	uint32_t               mid_hi  = mid_lo + target_nr;
	uint32_t               down_lo = (domain_nr - 1) * target_nr;
	uint32_t               i, o;

	jtc_init(&ctx, domain_nr, 1, target_nr, oc, g_verbose);

	/* a first failure whose rebuild has completed, so shards end up sitting on spares */
	for (i = 0; i < out_hi; i++)
		jtc_set_status_on_target(&ctx, DOWN, i);
	for (i = 0; i < out_hi; i++)
		jtc_set_status_on_target(&ctx, DOWNOUT, i);

	/* a drain or a reintegration on another domain, both of which add peer targets */
	if (drain) {
		for (i = mid_lo; i < mid_hi; i++)
			jtc_set_status_on_target(&ctx, DRAIN, i);
	} else {
		for (i = mid_lo; i < mid_hi; i++)
			jtc_set_status_on_target(&ctx, DOWN, i);
		for (i = mid_lo; i < mid_hi; i++)
			jtc_set_status_on_target(&ctx, DOWNOUT, i);
		for (i = mid_lo; i < mid_hi; i++)
			jtc_set_status_on_target(&ctx, UP, i);
	}

	D_ALLOC_ARRAY(before, obj_nr);
	assert_non_null(before);
	for (o = 0; o < obj_nr; o++) {
		daos_obj_id_t oid;

		jtc_wb_gen_oid(&oid, o, oc);
		assert_success(jtc_place_mode(&ctx, oid, 0, &before[o]));
	}

	/* and a failure on top of it, so that the two generation modes really do differ */
	for (i = down_lo; i < domain_nr * target_nr; i++)
		jtc_set_status_on_target(&ctx, DOWN, i);

	for (o = 0; o < obj_nr; o++) {
		daos_obj_id_t oid;

		jtc_wb_gen_oid(&oid, o, oc);
		jtc_assert_write_both(&ctx, oid, before[o], st);
	}

	print_message("%u read sources kept, %u shards relocated, %u peer entries\n", st->kept,
		      st->relocated, st->peered);

	for (o = 0; o < obj_nr; o++)
		pl_obj_layout_free(before[o]);
	D_FREE(before);
	jtc_fini(&ctx);
}

static void
no_hidden_peer_source(void **state)
{
	struct jtc_wb_stats st = {0};

	/* drain in flight on top of a completed rebuild, plus a new failure */
	_no_hidden_peer_source(4, 4, OC_EC_2P2G2, 1, true, 500, &st);
	/* the same with a reintegration, which adds peers through regular UP targets */
	_no_hidden_peer_source(4, 4, OC_EC_2P2G2, 1, false, 500, &st);
	_no_hidden_peer_source(5, 4, OC_EC_2P2G2, 1, false, 500, &st);

	/*
	 * The scenarios have to actually produce peers of their own and relocation peers,
	 * otherwise nothing was tested. With a reintegration in flight the relocation peer
	 * is the reintegrating target itself, which is not counted as relocated.
	 */
	assert_true(st.relocated > 0);
	assert_true(st.peered > st.relocated);
}

static struct pool_target *
jtc_find_target(struct jm_test_ctx *ctx, uint32_t id)
{
	struct pool_target *tgt = NULL;

	assert_int_equal(1, pool_map_find_target(ctx->po_map, id, &tgt));
	return tgt;
}

/* apply @opc to targets [@start, @start + @nr) in a single update, as a rank exclusion does */
static void
jtc_update_targets(struct jm_test_ctx *ctx, int opc, uint32_t start, uint32_t nr, bool exclude_rank)
{
	struct pool_target_id_list tgts;
	uint32_t                   i;

	D_ALLOC_ARRAY(tgts.pti_ids, nr);
	assert_non_null(tgts.pti_ids);
	tgts.pti_number = nr;
	for (i = 0; i < nr; i++)
		tgts.pti_ids[i].pti_id = start + i;

	assert_success(ds_pool_map_tgts_update(NULL, ctx->po_map, &tgts, opc, exclude_rank, NULL,
					       ctx->enable_print_debug_msgs));
	D_FREE(tgts.pti_ids);

	ctx->ver = pool_map_get_version(ctx->po_map);
	pool_map_update_failed_cnt(ctx->po_map);
	assert_success(pool_map_set_version(ctx->po_map, ctx->ver));
	pl_map_update(ctx->pl_uuid, ctx->po_map, false, PL_TYPE_JUMP_MAP);
}

/* whether a rebuild of @ver, of target @id only, is stale */
static uint32_t
jtc_stale_ver(struct jm_test_ctx *ctx, uint32_t id, uint32_t ver)
{
	struct pool_target_id      tgt_id = {.pti_id = id};
	struct pool_target_id_list tgts   = {.pti_number = 1, .pti_ids = &tgt_id};

	return pool_map_tgts_changed_after(ctx->po_map, &tgts, ver);
}

/*
 * Exclude a target being reintegrated from DOWNOUT: its data is still on the spares, so it
 * goes back to DOWNOUT with its co_fseq, and the rebuilds older than that are stale.
 * A target reintegrated from DOWN gets a new co_fseq instead, and has its own rebuild.
 */
static void
exclude_reintegrating_target(void **state)
{
	struct jm_test_ctx  ctx;
	struct pool_target *tgt;
	uint32_t            fseq, reint_ver;

	jtc_init(&ctx, 4, 1, 4, OC_RP_2G1, g_verbose);

	/* DOWNOUT -> UP -> excluded: back to DOWNOUT with the same fseq */
	tgt = jtc_find_target(&ctx, 0);
	jtc_update_targets(&ctx, MAP_EXCLUDE, 0, 1, false);
	jtc_update_targets(&ctx, MAP_FINISH_REBUILD, 0, 1, false);
	fseq = tgt->ta_comp.co_fseq;
	jtc_update_targets(&ctx, MAP_REINT, 0, 1, false);
	reint_ver = ctx.ver;
	assert_int_equal(jtc_stale_ver(&ctx, 0, reint_ver), 0);
	assert_int_equal(pool_map_tgts_dropped_after(ctx.po_map, reint_ver), 0);

	jtc_update_targets(&ctx, MAP_EXCLUDE, 0, 1, false);
	assert_int_equal(tgt->ta_comp.co_status, PO_COMP_ST_DOWNOUT);
	assert_int_equal(tgt->ta_comp.co_fseq, fseq);
	assert_int_equal(tgt->ta_comp.co_flags, PO_COMPF_DOWN2OUT);
	assert_int_equal(tgt->ta_comp.co_out_ver, ctx.ver);
	/* the rebuilds of the older versions are stale, but not one of the new version */
	assert_int_equal(jtc_stale_ver(&ctx, 0, reint_ver), ctx.ver);
	assert_int_equal(pool_map_tgts_dropped_after(ctx.po_map, reint_ver), ctx.ver);
	assert_int_equal(jtc_stale_ver(&ctx, 0, ctx.ver), 0);
	assert_int_equal(pool_map_tgts_dropped_after(ctx.po_map, ctx.ver), 0);

	/* DOWN -> UP (DOWN2UP) -> excluded: DOWN with a new fseq */
	tgt = jtc_find_target(&ctx, 1);
	jtc_update_targets(&ctx, MAP_EXCLUDE, 1, 1, false);
	jtc_update_targets(&ctx, MAP_REINT, 1, 1, false);
	reint_ver = ctx.ver;
	jtc_update_targets(&ctx, MAP_EXCLUDE, 1, 1, false);
	assert_int_equal(tgt->ta_comp.co_status, PO_COMP_ST_DOWN);
	assert_int_equal(tgt->ta_comp.co_fseq, ctx.ver);
	/* its reintegration is stale, the other rebuilds are not */
	assert_int_equal(jtc_stale_ver(&ctx, 1, reint_ver), ctx.ver);
	assert_int_equal(pool_map_tgts_dropped_after(ctx.po_map, reint_ver), 0);

	/*
	 * A target drained or reintegrated after the rebuild version may drop the spare the
	 * rebuild is migrating data to from the write layouts: the rebuild is stale too.
	 */
	reint_ver = ctx.ver;
	jtc_update_targets(&ctx, MAP_DRAIN, 2, 1, false);
	assert_int_equal(pool_map_tgts_dropped_after(ctx.po_map, reint_ver), ctx.ver);
	assert_int_equal(pool_map_tgts_dropped_after(ctx.po_map, ctx.ver), 0);

	jtc_fini(&ctx);
}

/*
 * Exclude a draining target: DOWN with a new co_fseq, like an UPIN one. The drain is stale,
 * and the target only counts as a failure for the RF check once it is excluded.
 */
static void
exclude_draining_target(void **state)
{
	struct jm_test_ctx  ctx;
	struct pool_target *tgt;
	uint32_t            drain_ver;

	jtc_init(&ctx, 4, 1, 4, OC_RP_2G1, g_verbose);
	jtc_update_targets(&ctx, MAP_DRAIN, 1, 1, false);
	drain_ver = ctx.ver;
	assert_success(pool_map_rf_verify(ctx.po_map, drain_ver, DAOS_PROP_CO_REDUN_RANK, 0));

	jtc_update_targets(&ctx, MAP_EXCLUDE, 1, 1, false);
	tgt = jtc_find_target(&ctx, 1);
	assert_int_equal(tgt->ta_comp.co_status, PO_COMP_ST_DOWN);
	assert_int_equal(tgt->ta_comp.co_fseq, ctx.ver);
	assert_int_equal(jtc_stale_ver(&ctx, 1, drain_ver), ctx.ver);
	assert_int_equal(jtc_stale_ver(&ctx, 1, ctx.ver), 0);
	/* a new failure for a container which has only seen the drain */
	assert_int_equal(pool_map_rf_verify(ctx.po_map, drain_ver, DAOS_PROP_CO_REDUN_RANK, 0),
			 -DER_RF);
	assert_success(pool_map_rf_verify(ctx.po_map, ctx.ver, DAOS_PROP_CO_REDUN_RANK, 0));

	/* a failed drain can not revert the DOWN target to UPIN */
	jtc_update_targets(&ctx, MAP_REVERT_REBUILD, 1, 1, false);
	assert_int_equal(tgt->ta_comp.co_status, PO_COMP_ST_DOWN);
	jtc_fini(&ctx);
}

/* extend the pool by one rank of @target_nr targets, return the id of its first target */
static uint32_t
jtc_extend_rank(struct jm_test_ctx *ctx, uint32_t target_nr)
{
	uint32_t first = ctx->domain_nr * target_nr;
	uint32_t i;

	assert_success(jtc_pool_map_extend(ctx, 1, 1, target_nr));
	for (i = first; i < first + target_nr; i++)
		jtc_set_status_on_target(ctx, EXTEND, i);
	return first;
}

#define JTC_EXCL_OBJ_NR 300

/*
 * Count the shards of the objects on targets [@first, @first + @nr), in the write (@on[0]) and
 * the read only (@on[1]) layouts. Return the number of shards to rebuild.
 */
static uint32_t
jtc_objs_on(struct jm_test_ctx *ctx, uint32_t layout_ver, daos_oclass_id_t oc, uint32_t first,
	    uint32_t nr, uint32_t *on)
{
	uint32_t tgt_ids[32], shard_ids[32];
	uint32_t rebuild = 0;
	uint32_t o;
	int      mode, i, rc;

	on[0] = on[1] = 0;
	for (o = 0; o < JTC_EXCL_OBJ_NR; o++) {
		struct daos_obj_md md = {0};

		jtc_wb_gen_oid(&md.omd_id, o, oc);
		md.omd_ver = ctx->ver;
		for (mode = 0; mode < 2; mode++) {
			struct pl_obj_layout *layout = NULL;

			assert_success(pl_obj_place(ctx->pl_map, layout_ver, &md,
						    mode ? DAOS_OO_RO : 0, NULL, &layout));
			for (i = 0; i < layout->ol_nr; i++)
				if (layout->ol_shards[i].po_target - first < nr)
					on[mode]++;
			pl_obj_layout_free(layout);
		}

		rc = pl_obj_find_rebuild(ctx->pl_map, layout_ver, &md, NULL, ctx->ver, tgt_ids,
					 shard_ids, ARRAY_SIZE(tgt_ids));
		assert_true(rc >= 0);
		rebuild += rc;
	}
	return rebuild;
}

/*
 * Exclude an extending rank: it was never in any layout, so it goes DOWN with its co_fseq and
 * stays skipped. No layout changes, nothing is rebuilt, the RF check does not count it, and
 * the other rebuilds are stale. Reintegrating it is a new extension.
 */
static void
exclude_extending_rank(void **state)
{
	const daos_oclass_id_t oc = OC_RP_3G2;
	struct jm_test_ctx     ctx;
	struct pool_domain    *dom;
	struct pool_target    *tgt;
	uint32_t               on[2];
	uint32_t               first, ext_ver;

	jtc_init(&ctx, 8, 1, 4, oc, g_verbose);
	first   = jtc_extend_rank(&ctx, 4);
	ext_ver = ctx.ver;
	tgt     = jtc_find_target(&ctx, first);
	dom     = pool_map_find_dom_by_rank(ctx.po_map, 8);
	assert_non_null(dom);
	assert_true(pool_comp_is_unplaced(&tgt->ta_comp));

	/* the extending rank is excluded by SWIM */
	jtc_update_targets(&ctx, MAP_EXCLUDE, first, 4, true);
	assert_int_equal(dom->do_comp.co_status, PO_COMP_ST_DOWN);
	assert_int_equal(tgt->ta_comp.co_status, PO_COMP_ST_DOWN);
	assert_true(pool_comp_is_unplaced(&tgt->ta_comp));
	assert_true(pool_map_tgts_dropped_after(ctx.po_map, ext_ver) > ext_ver);
	assert_int_equal(pool_map_tgts_dropped_after(ctx.po_map, ctx.ver), 0);
	assert_int_equal(pool_map_get_failed_cnt(ctx.po_map, PO_COMP_TP_RANK), 0);
	assert_success(pool_map_rf_verify(ctx.po_map, 1, DAOS_PROP_CO_REDUN_RANK, 0));
	assert_int_equal(jtc_objs_on(&ctx, PLT_LAYOUT_VERSION, oc, first, 4, on), 0);
	assert_int_equal(on[0] + on[1], 0);

	/* the rebuild of the exclusion finishes */
	jtc_update_targets(&ctx, MAP_FINISH_REBUILD, first, 4, true);
	assert_int_equal(dom->do_comp.co_status, PO_COMP_ST_DOWNOUT);
	assert_int_equal(tgt->ta_comp.co_status, PO_COMP_ST_DOWNOUT);
	assert_true(pool_comp_is_unplaced(&tgt->ta_comp));

	/* reintegrated: a new extension, written to but not read from until it is UPIN */
	jtc_update_targets(&ctx, MAP_REINT, first, 4, true);
	assert_int_equal(tgt->ta_comp.co_status, PO_COMP_ST_UP);
	assert_true(pool_comp_is_unplaced(&tgt->ta_comp));
	assert_true(jtc_objs_on(&ctx, PLT_LAYOUT_VERSION, oc, first, 4, on) > 0);
	assert_true(on[0] > 0);
	assert_int_equal(on[1], 0);
	jtc_fini(&ctx);
}

/*
 * Exclude one target of an extending rank while the others join. It sits in the middle of the
 * rank, so it is not trimmed with the tail: the placement has to step over it, see
 * tgt_is_stepped_over(). Otherwise it is remapped behind targets rebuilt since, and asserts.
 */
static void
_exclude_extending_single_target(uint32_t layout_ver)
{
	const daos_oclass_id_t oc = OC_RP_3G2;
	struct jm_test_ctx     ctx;
	uint32_t               on[2];
	uint32_t               first;

	jtc_init(&ctx, 8, 1, 4, oc, g_verbose);
	/* a target failed and rebuilt before the extension: DOWNOUT, with a co_fseq above 1 */
	jtc_update_targets(&ctx, MAP_EXCLUDE, 5, 1, false);
	jtc_update_targets(&ctx, MAP_FINISH_REBUILD, 5, 1, false);

	first = jtc_extend_rank(&ctx, 4);
	jtc_objs_on(&ctx, layout_ver, oc, first + 1, 1, on);
	assert_true(on[0] > 0);

	/* T is excluded, the rank is not changed by a target exclusion */
	jtc_update_targets(&ctx, MAP_EXCLUDE, first + 1, 1, false);
	assert_int_equal(pool_map_find_dom_by_rank(ctx.po_map, 8)->do_comp.co_status,
			 PO_COMP_ST_UP);
	jtc_objs_on(&ctx, layout_ver, oc, first + 1, 1, on);
	assert_int_equal(on[0] + on[1], 0);

	/* the extension of the others completes: they joined, T is not a member */
	jtc_update_targets(&ctx, MAP_FINISH_REBUILD, first, 1, false);
	jtc_update_targets(&ctx, MAP_FINISH_REBUILD, first + 2, 2, false);
	assert_int_equal(jtc_objs_on(&ctx, layout_ver, oc, first + 1, 1, on), 0);
	assert_int_equal(on[0] + on[1], 0);
	jtc_objs_on(&ctx, layout_ver, oc, first, 4, on);
	assert_true(on[1] > 0);
	jtc_fini(&ctx);
}

static void
exclude_extending_single_target(void **state)
{
	_exclude_extending_single_target(PLT_LAYOUT_VERSION);
	_exclude_extending_single_target(1);
}

/*
 * The checker marks a lost target as MAP_EXCLUDE does: a DOWNOUT->UP one goes back to DOWNOUT
 * and an extending one goes DOWN, both with co_fseq kept; the others go DOWN with a new
 * co_fseq. A NEW one stays NEW.
 */
static void
chk_mark_lost_same_as_exclude(void **state)
{
	struct jm_test_ctx    ex, chk;
	struct pool_component new_comp = {.co_status = PO_COMP_ST_NEW};
	/* DOWNOUT->UP, DRAIN, UPIN, DOWN->UP and extending targets */
	const uint32_t        tgts[]   = {0, 1, 2, 3, 16};
	const uint32_t        status[] = {PO_COMP_ST_DOWNOUT, PO_COMP_ST_DOWN, PO_COMP_ST_DOWN,
					  PO_COMP_ST_DOWN, PO_COMP_ST_DOWN};
	int                   i;

	for (i = 0; i < 2; i++) {
		struct jm_test_ctx *ctx = i == 0 ? &ex : &chk;

		jtc_init(ctx, 4, 1, 4, OC_RP_2G1, g_verbose);
		assert_int_equal(jtc_extend_rank(ctx, 4), tgts[4]);
		jtc_update_targets(ctx, MAP_EXCLUDE, tgts[0], 1, false);
		jtc_update_targets(ctx, MAP_FINISH_REBUILD, tgts[0], 1, false);
		jtc_update_targets(ctx, MAP_REINT, tgts[0], 1, false);
		jtc_update_targets(ctx, MAP_DRAIN, tgts[1], 1, false);
		jtc_update_targets(ctx, MAP_EXCLUDE, tgts[3], 1, false);
		jtc_update_targets(ctx, MAP_REINT, tgts[3], 1, false);
	}

	for (i = 0; i < ARRAY_SIZE(tgts); i++) {
		struct pool_component *ex_comp  = &jtc_find_target(&ex, tgts[i])->ta_comp;
		struct pool_component *chk_comp = &jtc_find_target(&chk, tgts[i])->ta_comp;
		uint32_t               ver;

		jtc_update_targets(&ex, MAP_EXCLUDE, tgts[i], 1, false);
		pool_map_comp_mark_lost(chk.po_map, chk_comp,
					pool_comp_fallback(chk_comp, true, NULL));
		ver = pool_map_get_version(chk.po_map);

		assert_int_equal(ex_comp->co_status, status[i]);
		assert_int_equal(chk_comp->co_status, status[i]);
		assert_int_equal(chk_comp->co_flags, ex_comp->co_flags);
		/* the map versions differ, so a new co_fseq is the version of the change */
		if (ex_comp->co_fseq == ex.ver) {
			assert_int_equal(chk_comp->co_fseq, ver);
		} else {
			assert_int_equal(chk_comp->co_fseq, ex_comp->co_fseq);
			assert_int_equal(chk_comp->co_out_ver, ver);
		}
	}

	assert_int_equal(pool_comp_fallback(&new_comp, true, NULL), PO_COMP_ST_NEW);

	jtc_fini(&ex);
	jtc_fini(&chk);
}

/*
 * Extend ranks into existing nodes. The CURRENT layout skips the new targets, so the old
 * targets of these nodes must still be reusable once they are all used, otherwise placing
 * a wide object with node fault domain loops forever.
 */
static void
_extend_rank_into_existing_node(daos_oclass_id_t oc, uint32_t obj_nr)
{
	struct jm_test_ctx ctx;
	struct pool_buf   *buf;
	uint32_t           ver;
	uint32_t           i;
	/* clang-format off */
	uint32_t           tree[] = {0,       /* metadata */
				     2, 1, 2, /* root */
				     1, 0, 1, /* node 0 */
				     1, 2, 1, /* node 2 */
				     4, 5};   /* new ranks */
	/* clang-format on */

	jtc_init(&ctx, 4, 1, 2, OC_UNKNOWN, g_verbose);

	ver = pool_map_get_version(ctx.po_map) + 1;
	assert_success(gen_pool_buf(ctx.po_map, &buf, ver, ARRAY_SIZE(tree), 2, 4, tree, 2, NULL));
	assert_success(pool_map_extend(ctx.po_map, ver, buf));
	D_FREE(buf);

	/* targets 8 - 11 are on the new ranks */
	for (i = 8; i < 12; i++)
		jtc_set_status_on_target(&ctx, POOL_EXTEND, i);

	for (i = 0; i < obj_nr; i++) {
		struct daos_obj_md    md     = {.omd_fdom_lvl = PO_COMP_TP_NODE};
		struct pl_obj_layout *layout = NULL;

		gen_oid(&md.omd_id, i + 1, UINT64_MAX, oc);
		md.omd_ver = pool_map_get_version(ctx.po_map);
		assert_success(pl_obj_place(ctx.pl_map, PLT_LAYOUT_VERSION, &md, 0, NULL, &layout));
		pl_obj_layout_free(layout);
	}

	jtc_fini(&ctx);
}

static void
extend_rank_into_existing_node(void **state)
{
	_extend_rank_into_existing_node(OC_RP_2GX, 100);
	_extend_rank_into_existing_node(OC_RP_3GX, 100);
	_extend_rank_into_existing_node(OC_EC_2P1GX, 100);
	_extend_rank_into_existing_node(OC_EC_2P2GX, 100);
}

/*
 * ------------------------------------------------
 * End Test Cases
 * ------------------------------------------------
 */
static int
placement_test_setup(void **state)
{
	assert_success(obj_class_init());

	return pl_init();
}

static int
placement_test_teardown(void **state)
{
	pl_fini();
	obj_class_fini();

	return 0;
}

/*
 * Asymmetric pool create / baseline DOWNOUT invariant tests.
 *
 * These tests directly exercise the invariants introduced by the removal of
 * PO_COMPF_NEVER_UP:
 *   - pool_comp_is_creation_downout / _failed_downout / _drain_downout
 *     classification is stable across reint / revert / drain flows.
 *   - update_one_tgt MAP_REVERT_REBUILD picks the correct target state from
 *     the (co_fseq vs co_ver) tri-way judge.
 *   - gen_pool_buf propagates DOWNOUT up the domain tree for asymmetric
 *     pool create.
 *   - pool_map_compat accepts an extend against a pool whose targets are
 *     all DOWNOUT (asymmetric-create followed by extend).
 *   - reintegrating a creation-time DOWNOUT rank does not move the layout of
 *     objects that were already placed.
 */

/* Number of objects used by creation_downout_reint_layout_stable(). */
#define JTC_STABILITY_OBJ_NR  200
/* Upper bound on targets per rank / shards per object in that test. */
#define JTC_STABILITY_TGT_MAX 16

static void
creation_downout_classifier(void **state)
{
	struct pool_component comp;

	/* Baseline creation-time DOWNOUT: fseq == co_ver, no flags. */
	memset(&comp, 0, sizeof(comp));
	comp.co_status = PO_COMP_ST_DOWNOUT;
	comp.co_ver    = 1;
	comp.co_fseq   = 1;
	comp.co_flags  = 0;
	assert_true(pool_comp_is_creation_downout(&comp));
	assert_false(pool_comp_is_failed_downout(&comp));
	assert_false(pool_comp_is_drain_downout(&comp));

	/* Real failure DOWNOUT: DOWN2OUT flag, fseq bumped strictly above co_ver. */
	memset(&comp, 0, sizeof(comp));
	comp.co_status = PO_COMP_ST_DOWNOUT;
	comp.co_ver    = 3;
	comp.co_fseq   = 7;
	comp.co_flags  = PO_COMPF_DOWN2OUT;
	assert_false(pool_comp_is_creation_downout(&comp));
	assert_true(pool_comp_is_failed_downout(&comp));
	assert_false(pool_comp_is_drain_downout(&comp));

	/* Drain-produced DOWNOUT: no DOWN2OUT flag, fseq > co_ver. */
	memset(&comp, 0, sizeof(comp));
	comp.co_status = PO_COMP_ST_DOWNOUT;
	comp.co_ver    = 3;
	comp.co_fseq   = 8;
	comp.co_flags  = 0;
	assert_false(pool_comp_is_creation_downout(&comp));
	assert_false(pool_comp_is_failed_downout(&comp));
	assert_true(pool_comp_is_drain_downout(&comp));

	/* Not DOWNOUT: none of the classifiers should match. */
	memset(&comp, 0, sizeof(comp));
	comp.co_status = PO_COMP_ST_UPIN;
	comp.co_ver    = 1;
	comp.co_fseq   = 1;
	assert_false(pool_comp_is_creation_downout(&comp));
	assert_false(pool_comp_is_failed_downout(&comp));
	assert_false(pool_comp_is_drain_downout(&comp));

	/*
	 * Baseline reint failure round-trip: MAP_REVERT_REBUILD's baseline
	 * branch leaves co_fseq alone, so the baseline classifier is still true
	 * after a failed reint attempt.
	 */
	memset(&comp, 0, sizeof(comp));
	comp.co_status = PO_COMP_ST_DOWNOUT;
	comp.co_ver    = 1;
	comp.co_fseq   = 1;
	comp.co_in_ver = 1;
	assert_true(pool_comp_is_creation_downout(&comp));
}

static void
revert_rebuild_three_way(void **state)
{
	struct pool_map           *po_map;
	struct pl_map             *pl_map;
	struct pool_target        *tgt0, *tgt1, *tgt2, *tgt3;
	struct pool_target_id      ids[4];
	struct pool_target_id_list tgts;
	uint32_t                   map_ver;
	uint32_t                   ver_hint = 0;
	int                        rc;

	/* 1 pd, 4 fault domains, 1 rank each, 1 target each: 4 targets total. */
	gen_maps(1, 4, 1, 1, &po_map, &pl_map);

	assert_int_equal(pool_map_find_target(po_map, 0, &tgt0), 1);
	assert_int_equal(pool_map_find_target(po_map, 1, &tgt1), 1);
	assert_int_equal(pool_map_find_target(po_map, 2, &tgt2), 1);
	assert_int_equal(pool_map_find_target(po_map, 3, &tgt3), 1);

	/*
	 * Force each target into PO_COMP_ST_UP with a distinct (co_fseq,
	 * co_ver) relationship so MAP_REVERT_REBUILD picks a different branch
	 * for each one. co_ver is fixed at gen time (== 1), so we bump co_fseq
	 * to place it above/below/equal. tgt0 needs co_ver > co_fseq: raise
	 * co_ver above co_fseq to simulate a fresh extend UP.
	 */

	/* tgt0: fresh extend UP (co_fseq < co_ver). */
	tgt0->ta_comp.co_status = PO_COMP_ST_UP;
	tgt0->ta_comp.co_ver    = 5;
	tgt0->ta_comp.co_fseq   = 1;
	tgt0->ta_comp.co_in_ver = 6;
	tgt0->ta_comp.co_flags  = 0;

	/* tgt1: baseline reint UP (co_fseq == co_ver). */
	tgt1->ta_comp.co_status = PO_COMP_ST_UP;
	tgt1->ta_comp.co_ver    = 1;
	tgt1->ta_comp.co_fseq   = 1;
	tgt1->ta_comp.co_in_ver = 7; /* bumped by MAP_REINT before revert */
	tgt1->ta_comp.co_flags  = 0;

	/* tgt2: real failure reint (co_fseq > co_ver), no DOWN2UP. */
	tgt2->ta_comp.co_status = PO_COMP_ST_UP;
	tgt2->ta_comp.co_ver    = 1;
	tgt2->ta_comp.co_fseq   = 5;
	tgt2->ta_comp.co_in_ver = 7;
	tgt2->ta_comp.co_flags  = PO_COMPF_DOWN2OUT;

	/* tgt3: real DOWN interrupted mid-rebuild (co_fseq > co_ver) with DOWN2UP. */
	tgt3->ta_comp.co_status = PO_COMP_ST_UP;
	tgt3->ta_comp.co_ver    = 1;
	tgt3->ta_comp.co_fseq   = 5;
	tgt3->ta_comp.co_in_ver = 7;
	tgt3->ta_comp.co_flags  = PO_COMPF_DOWN2UP;

	ver_hint = pool_map_get_version(po_map);
	if (ver_hint < 8)
		ver_hint = 8; /* stay above all forced co_ver / co_fseq */
	rc = pool_map_set_version(po_map, ver_hint);
	assert_success(rc);

	ids[0].pti_id   = tgt0->ta_comp.co_id;
	ids[1].pti_id   = tgt1->ta_comp.co_id;
	ids[2].pti_id   = tgt2->ta_comp.co_id;
	ids[3].pti_id   = tgt3->ta_comp.co_id;
	tgts.pti_ids    = ids;
	tgts.pti_number = 4;

	rc = ds_pool_map_tgts_update(NULL /* pool_uuid */, po_map, &tgts, MAP_REVERT_REBUILD,
				     false /* exclude_rank */, &map_ver, false /* print */);
	assert_success(rc);

	/* tgt0: fresh extend revert -> NEW, co_in_ver cleared. */
	assert_int_equal(tgt0->ta_comp.co_status, PO_COMP_ST_NEW);
	assert_int_equal(tgt0->ta_comp.co_in_ver, 0);

	/*
	 * tgt1: baseline reint revert -> DOWNOUT, co_out_ver records the
	 * revert version, see pool_map_tgts_dropped_after(). co_fseq must be
	 * untouched to preserve the classifier.
	 */
	assert_int_equal(tgt1->ta_comp.co_status, PO_COMP_ST_DOWNOUT);
	assert_true(tgt1->ta_comp.co_out_ver > tgt1->ta_comp.co_ver);
	assert_int_equal(tgt1->ta_comp.co_fseq, tgt1->ta_comp.co_ver);
	assert_true(pool_comp_is_creation_downout(&tgt1->ta_comp));
	assert_false(pool_comp_is_failed_downout(&tgt1->ta_comp));

	/* tgt2: real reint revert without DOWN2UP -> DOWNOUT (real failed_downout). */
	assert_int_equal(tgt2->ta_comp.co_status, PO_COMP_ST_DOWNOUT);
	assert_false(pool_comp_is_creation_downout(&tgt2->ta_comp));
	assert_true(pool_comp_is_failed_downout(&tgt2->ta_comp));

	/* tgt3: DOWN2UP revert -> DOWN. */
	assert_int_equal(tgt3->ta_comp.co_status, PO_COMP_ST_DOWN);

	free_pool_and_placement_map(po_map, pl_map);
}

static void
gen_pool_buf_baseline_domain_propagation(void **state)
{
	/*
	 * Compressed fault-domain tree: [md_flags, root, node_A, node_B,
	 * rank_ids...]. md_flags = 0 means only NODE domains above rank.
	 * Root has 2 children (nodes), each node has 2 ranks. tuple = (level,
	 * id, nr_children).
	 */
	/* clang-format off */
	uint32_t         domains[] = {
		0,               /* metadata flags: NODE-above-rank only */
		2,    1,  2,     /* root: level=2, ROOT_ID=1, 2 children */
		1,  100,  2,     /* node A: level=1, id=100, 2 children */
		1,  101,  2,     /* node B: level=1, id=101, 2 children */
		10, 11,          /* node A's ranks */
		20, 21           /* node B's ranks */
	};
	/* clang-format on */
	const uint32_t   ndomains       = ARRAY_SIZE(domains);
	const uint32_t   nnodes         = 4;
	const uint32_t   tgt_per_rank   = 1;
	const uint32_t   ntargets       = nnodes * tgt_per_rank;
	d_rank_t         downout_arr[3] = {10, 11, 20};
	d_rank_list_t    downout_ranks  = {.rl_nr = 3, .rl_ranks = downout_arr};
	struct pool_buf *buf            = NULL;
	uint32_t         node_a_downout = 0, node_b_downout = 0;
	uint32_t         rank_downout = 0;
	int              i, rc;

	rc = gen_pool_buf(NULL /* map */, &buf, 1 /* map_version */, ndomains, nnodes, ntargets,
			  domains, tgt_per_rank, &downout_ranks);
	assert_success(rc);
	assert_non_null(buf);

	for (i = 0; i < buf->pb_domain_nr + buf->pb_node_nr; i++) {
		struct pool_component *c = &buf->pb_comps[i];

		if (c->co_type != PO_COMP_TP_RANK && c->co_type != PO_COMP_TP_NODE)
			continue;
		if (c->co_type == PO_COMP_TP_NODE && c->co_status == PO_COMP_ST_DOWNOUT) {
			/*
			 * Baseline domain propagation must preserve the baseline
			 * invariant so pool_comp_is_creation_downout keeps working
			 * on parent domains too.
			 */
			assert_int_equal(c->co_fseq, c->co_ver);
			if (c->co_id == 100)
				node_a_downout = 1;
			else if (c->co_id == 101)
				node_b_downout = 1;
		}
		if (c->co_type == PO_COMP_TP_RANK && c->co_status == PO_COMP_ST_DOWNOUT)
			rank_downout++;
	}

	assert_int_equal(node_a_downout, 1); /* all children DOWNOUT */
	assert_int_equal(node_b_downout, 0); /* mixed, must stay UPIN */
	assert_int_equal(rank_downout, 3);   /* exactly the three ranks we requested */

	pool_buf_free(buf);
}

/*
 * A partially excluded domain must stay usable, and each fully excluded domain must drop out
 * of the usable count exactly once.
 */
static void
gen_pool_buf_avail_domain_nr(void **state)
{
	/* clang-format off */
	uint32_t         domains[] = {
		0,               /* metadata flags: NODE-above-rank only */
		2,    1,  3,     /* root: level=2, ROOT_ID=1, 3 children */
		1,  100,  2,     /* node A: level=1, id=100, 2 children */
		1,  101,  2,     /* node B: level=1, id=101, 2 children */
		1,  102,  2,     /* node C: level=1, id=102, 2 children */
		10, 11,          /* node A's ranks */
		20, 21,          /* node B's ranks */
		30, 31           /* node C's ranks */
	};
	/* clang-format on */
	const uint32_t   ndomains     = ARRAY_SIZE(domains);
	const uint32_t   nnodes       = 6;
	const uint32_t   tgt_per_rank = 1;
	const uint32_t   ntargets     = nnodes * tgt_per_rank;
	struct pool_buf *buf          = NULL;
	uint32_t         all_dom_nr;
	int              rc;

	/* No excluded rank: every domain is usable. */
	rc = gen_pool_buf(NULL /* map */, &buf, 1 /* map_version */, ndomains, nnodes, ntargets,
			  domains, tgt_per_rank, NULL /* downout_ranks */);
	assert_success(rc);
	all_dom_nr = buf->pb_domain_nr;
	assert_int_equal(pool_buf_avail_domain_nr(buf), all_dom_nr);
	pool_buf_free(buf);

	/*
	 * Exclude all of node A and one rank of node B. Node A becomes DOWNOUT and must not
	 * be counted; node B is only partially out and stays usable.
	 */
	{
		d_rank_t      downout_arr[3] = {10, 11, 20};
		d_rank_list_t downout_ranks  = {.rl_nr = 3, .rl_ranks = downout_arr};

		rc = gen_pool_buf(NULL /* map */, &buf, 1 /* map_version */, ndomains, nnodes,
				  ntargets, domains, tgt_per_rank, &downout_ranks);
		assert_success(rc);
		assert_int_equal(buf->pb_domain_nr, all_dom_nr);
		assert_int_equal(pool_buf_avail_domain_nr(buf), all_dom_nr - 1);
		pool_buf_free(buf);
	}

	/* Exclude both of node A's and node C's ranks: two domains drop out. */
	{
		d_rank_t      downout_arr[4] = {10, 11, 30, 31};
		d_rank_list_t downout_ranks  = {.rl_nr = 4, .rl_ranks = downout_arr};

		rc = gen_pool_buf(NULL /* map */, &buf, 1 /* map_version */, ndomains, nnodes,
				  ntargets, domains, tgt_per_rank, &downout_ranks);
		assert_success(rc);
		assert_int_equal(pool_buf_avail_domain_nr(buf), all_dom_nr - 2);
		pool_buf_free(buf);
	}
}

static void
pool_map_compat_all_downout_extend(void **state)
{
	struct pool_map    *po_map;
	struct pl_map      *pl_map;
	struct pool_target *tgt;
	struct pool_domain *dom;
	struct pool_buf    *buf = NULL;
	uint32_t            new_ver;
	int                 rc;
	/* clang-format off */
	/*
	 * Extend a single NEW rank (id=5) under the existing NODE whose co_id
	 * is 0. NODE 0 is intentionally set to baseline DOWNOUT before extend,
	 * so gen_pool_buf() copies the DOWNOUT status into the extend buf and
	 * pool_map_compat() sees a DOWNOUT existing shared domain. Before the
	 * whitelist fix this failed with -DER_INVAL; after the fix it must
	 * succeed.
	 */
	uint32_t                domains[] = {
		0,               /* metadata flags: NODE-above-rank only */
		2,   1,   1,     /* root: level=2, ROOT_ID=1, 1 child (NODE 0) */
		1,   0,   1,     /* existing NODE 0, 1 new rank child */
		5                /* new rank id */
	};
	/* clang-format on */

	/*
	 * Build a 2-NODE / 2-rank / 4-target pool then simulate the outcome
	 * of an asymmetric create: NODE 0, rank 0 and its two targets sit at
	 * baseline DOWNOUT while NODE 1 stays UPIN.
	 */
	gen_maps(1, 2, 1, 2, &po_map, &pl_map);

	assert_int_equal(pool_map_find_target(po_map, 0, &tgt), 1);
	tgt->ta_comp.co_status = PO_COMP_ST_DOWNOUT;
	tgt->ta_comp.co_fseq   = tgt->ta_comp.co_ver;
	tgt->ta_comp.co_flags  = 0;
	assert_int_equal(pool_map_find_target(po_map, 1, &tgt), 1);
	tgt->ta_comp.co_status = PO_COMP_ST_DOWNOUT;
	tgt->ta_comp.co_fseq   = tgt->ta_comp.co_ver;
	tgt->ta_comp.co_flags  = 0;

	assert_true(pool_map_find_ranks(po_map, 0, &dom) > 0);
	dom->do_comp.co_status = PO_COMP_ST_DOWNOUT;
	dom->do_comp.co_fseq   = dom->do_comp.co_ver;

	assert_true(pool_map_find_domain(po_map, PO_COMP_TP_NODE, 0, &dom) > 0);
	dom->do_comp.co_status = PO_COMP_ST_DOWNOUT;
	dom->do_comp.co_fseq   = dom->do_comp.co_ver;

	new_ver = pool_map_get_version(po_map) + 1;
	rc      = gen_pool_buf(po_map, &buf, new_ver, ARRAY_SIZE(domains), 1 /* nnodes */,
			       2 /* ntargets */, domains, 2 /* dss_tgt_nr */, NULL /* downout_ranks */);
	assert_success(rc);
	assert_non_null(buf);

	/*
	 * pool_map_extend runs pool_map_compat internally. With the DOWN /
	 * DRAIN / DOWNOUT whitelist fix the DOWNOUT NODE 0 in the extend buf
	 * is accepted; otherwise this returns -DER_INVAL.
	 */
	rc = pool_map_extend(po_map, new_ver, buf);
	pool_buf_free(buf);
	assert_success(rc);

	free_pool_and_placement_map(po_map, pl_map);
}

/*
 * Mark \a rank, its RANK domain, its parent NODE domain and all of its targets as a
 * creation-time DOWNOUT component, i.e. exactly what gen_pool_buf() produces for a rank
 * passed in via downout_ranks (co_fseq == co_ver == pool creation map version, no flags).
 */
static void
jtc_set_creation_downout_rank(struct pool_map *po_map, uint32_t rank)
{
	struct pool_domain *dom;
	struct pool_target *tgts;
	int                 tgt_nr;
	int                 i;

	tgt_nr = pool_map_find_target_by_rank_idx(po_map, rank, -1 /* all targets */, &tgts);
	assert_true(tgt_nr > 0);
	for (i = 0; i < tgt_nr; i++) {
		tgts[i].ta_comp.co_status = PO_COMP_ST_DOWNOUT;
		tgts[i].ta_comp.co_fseq   = tgts[i].ta_comp.co_ver;
		tgts[i].ta_comp.co_flags  = PO_COMPF_NONE;
		assert_true(pool_comp_is_creation_downout(&tgts[i].ta_comp));
	}

	assert_true(pool_map_find_ranks(po_map, rank, &dom) > 0);
	dom->do_comp.co_status = PO_COMP_ST_DOWNOUT;
	dom->do_comp.co_fseq   = dom->do_comp.co_ver;
	dom->do_comp.co_flags  = PO_COMPF_NONE;

	/*
	 * gen_pool_buf() propagates DOWNOUT up the domain tree when every child is DOWNOUT.
	 * The standard test pool has one rank per NODE domain, so the NODE goes DOWNOUT too.
	 */
	assert_true(pool_map_find_domain(po_map, PO_COMP_TP_NODE, rank, &dom) > 0);
	dom->do_comp.co_status = PO_COMP_ST_DOWNOUT;
	dom->do_comp.co_fseq   = dom->do_comp.co_ver;
	dom->do_comp.co_flags  = PO_COMPF_NONE;
}

static struct pl_map *
jtc_pl_map_new(struct pool_map *po_map)
{
	struct pl_map_init_attr mia = {0};
	struct pl_map          *pl_map;

	mia.ia_type        = PL_TYPE_JUMP_MAP;
	mia.ia_ring.domain = PO_COMP_TP_RANK;
	assert_success(pl_map_create(po_map, &mia, &pl_map));

	return pl_map;
}

static int
jtc_place_at_ver(struct pl_map *pl_map, daos_obj_id_t oid, uint32_t allow_ver,
		 struct pl_obj_layout **layout)
{
	struct daos_obj_md md = {0};

	md.omd_id  = oid;
	md.omd_ver = allow_ver;

	return pl_obj_place(pl_map, PLT_LAYOUT_VERSION, &md, 0 /* mode */, NULL /* shard_md */,
			    layout);
}

/* Number of distinct ranks a layout lands on. Test maps below put one rank per fault
 * domain, so this is also the number of distinct fault domains the layout spans.
 */
static uint32_t
jtc_layout_distinct_ranks(struct pl_obj_layout *layout)
{
	uint32_t nr = 0;
	int      i, j;

	for (i = 0; i < layout->ol_nr; i++) {
		bool dup = false;

		for (j = 0; j < i; j++) {
			if (layout->ol_shards[j].po_rank == layout->ol_shards[i].po_rank)
				dup = true;
		}
		if (!dup)
			nr++;
	}

	return nr;
}

/* Ask placement how many distinct fault domains this map can really spread the replicas
 * of \a oclass over. Whatever it lands on is the map's real redundancy capability for
 * that class, regardless of how many domains the map buffer claims to have.
 */
static uint32_t
jtc_measure_deliverable_domains(struct pl_map *pl_map, daos_oclass_id_t oclass, uint32_t *shard_nr)
{
	struct pl_obj_layout *layout = NULL;
	daos_obj_id_t         oid;
	uint32_t              nr;

	gen_oid(&oid, 1, UINT_MAX, oclass);
	assert_success(jtc_place_at_ver(pl_map, oid, 1 /* allow_ver */, &layout));
	nr = jtc_layout_distinct_ranks(layout);
	if (shard_nr != NULL)
		*shard_nr = layout->ol_nr;
	pl_obj_layout_free(layout);

	return nr;
}

/*
 * Pool create must not advertise a redundancy factor that the pool map cannot deliver.
 *
 * Asymmetric pool create marks the whole subtree of an excluded rank DOWNOUT, and
 * gen_pool_buf() propagates that up to the parent domain. A fully excluded domain therefore
 * still occupies an entry in pb_comps and is still counted by pb_domain_nr, even though it
 * cannot hold a single shard.
 *
 * init_pool_metadata() admits/clamps rd_fac by requiring rd_fac + 1 domains. This test
 * builds a map with 3 domains of which 1 is fully excluded, and asserts two things:
 *
 *  1. The pre-fix admission quantity, pb_domain_nr, is unsound: the rd_fac it admits is
 *     strictly more than placement can deliver on this map. This half uses only the
 *     pb_domain_nr counter that predates the fix, and is what makes this a regression
 *     test rather than a restatement of the new helper.
 *
 *  2. The rd_fac that pool_buf_rf_check() actually admits -- both on the explicit path and
 *     on the default-clamp path -- is deliverable by placement.
 *
 * Note that init_pool_metadata() itself needs an rdb transaction and cannot be reached from
 * a unit test; this covers the decision it delegates to, not the call site.
 */
static void
pool_create_rf_excludes_downout_domains(void **state)
{
	/* clang-format off */
	uint32_t         domains[] = {
		0,               /* metadata flags: NODE-above-rank only */
		2,    1,  3,     /* root: level=2, ROOT_ID=1, 3 children */
		1,  100,  1,     /* node A: level=1, id=100, 1 child */
		1,  101,  1,     /* node B: level=1, id=101, 1 child */
		1,  102,  1,     /* node C: level=1, id=102, 1 child */
		10,              /* node A's rank */
		20,              /* node B's rank */
		30               /* node C's rank */
	};
	/* clang-format on */
	const uint32_t        ndomains       = ARRAY_SIZE(domains);
	const uint32_t        nnodes         = 3;
	const uint32_t        tgt_per_rank   = 2;
	const uint32_t        ntargets       = nnodes * tgt_per_rank;
	d_rank_t              downout_arr[1] = {10}; /* all of node A */
	d_rank_list_t         downout_ranks  = {.rl_nr = 1, .rl_ranks = downout_arr};
	struct pool_buf      *buf            = NULL;
	struct pool_map      *po_map         = NULL;
	struct pl_map        *pl_map         = NULL;
	struct pl_obj_layout *layout         = NULL;
	daos_obj_id_t         oid;
	uint64_t              rd_fac;
	uint32_t              deliverable;
	uint32_t              prefix_rd_fac;
	uint32_t              shard_nr;
	int                   rc;

	rc = gen_pool_buf(NULL /* map */, &buf, 1 /* map_version */, ndomains, nnodes, ntargets,
			  domains, tgt_per_rank, &downout_ranks);
	assert_success(rc);
	assert_non_null(buf);

	assert_success(pool_map_create(buf, 1 /* version */, &po_map));
	pl_map = jtc_pl_map_new(po_map);

	/*
	 * (1) The bug. Admitting rd_fac against pb_domain_nr -- the counter the code used
	 * before the fix -- promises more redundancy than placement can deliver. Probe with
	 * the replicated class that pre-fix rd_fac licenses and see where its replicas
	 * really land.
	 */
	assert_true(buf->pb_domain_nr > 0);
	prefix_rd_fac = buf->pb_domain_nr - 1;
	assert_int_equal(prefix_rd_fac, 2); /* OC_RP_3G1 is the class rd_fac=2 licenses */

	deliverable = jtc_measure_deliverable_domains(pl_map, OC_RP_3G1, &shard_nr);
	assert_int_equal(shard_nr, prefix_rd_fac + 1);
	assert_true(deliverable > 0);
	/* Two of the three replicas share a fault domain: rd_fac=2 is not honored. */
	assert_true(prefix_rd_fac + 1 > deliverable);

	/*
	 * (2) The contract. Whatever rd_fac pool create admits must be deliverable, on both
	 * the explicit and the default-clamp path, and anything above that must be refused.
	 */
	rd_fac = prefix_rd_fac;
	assert_int_equal(pool_buf_rf_check(buf, &rd_fac, false /* clamp */), -DER_INVAL);

	rd_fac = prefix_rd_fac;
	assert_success(pool_buf_rf_check(buf, &rd_fac, true /* clamp */));
	assert_true(rd_fac + 1 <= deliverable);

	rd_fac = deliverable - 1;
	assert_success(pool_buf_rf_check(buf, &rd_fac, false /* clamp */));
	assert_int_equal(rd_fac, deliverable - 1);

	/*
	 * Cross-check the admitted value concretely: rd_fac=1 licenses OC_RP_2G1, whose two
	 * replicas do land on the 2 usable domains.
	 */
	assert_int_equal(deliverable, 2);

	gen_oid(&oid, 3, UINT_MAX, OC_RP_2G1);
	assert_success(jtc_place_at_ver(pl_map, oid, 1 /* allow_ver */, &layout));
	assert_int_equal(layout->ol_nr, 2);
	assert_int_equal(jtc_layout_distinct_ranks(layout), 2);
	pl_obj_layout_free(layout);

	pl_map_decref(pl_map);
	pool_map_decref(po_map);
	pool_buf_free(buf);
}

/*
 * pool_map_rf_verify() must not report a redundancy factor as satisfied when the pool map
 * does not have enough usable fault domains to deliver it.
 *
 * This is the same root cause as the pool-create rd_fac admission check, on a second and
 * completely independent path: cont_status_check() -> ds_pool_rf_verify() ->
 * pool_map_rf_verify() is what decides whether a container is flagged unclean for broken RF.
 *
 * pmap_node_check() only visits components for which pmap_comp_failed() is true, and
 * pmap_comp_failed() deliberately matches only PO_COMP_ST_DOWN and *failed* DOWNOUT. A
 * creation-time DOWNOUT domain -- the kind asymmetric pool create produces -- is neither, so
 * it is invisible to the entire scan: pf_node_nr stays 0, pmap_fail_stat_check() takes its
 * "pf_newfail_nr == 0" early return, and every rf is reported as satisfied. A pool with two
 * usable fault domains therefore certifies rf=2, and even rf=5.
 *
 * Unlike a runtime failure, a creation-time exclusion is not a transient condition that
 * rebuild will heal, so ignoring it is not conservative -- the domains are simply not there.
 * This test asks placement what the map can really deliver and requires pool_map_rf_verify()
 * to agree with it.
 *
 * Written entirely against API that predates the fix, so it compiles, runs and fails on the
 * unfixed tree.
 */
static void
pool_map_rf_verify_counts_downout_domains(void **state)
{
	/* clang-format off */
	uint32_t         domains[] = {
		0,               /* metadata flags: NODE-above-rank only */
		2,    1,  3,     /* root: level=2, ROOT_ID=1, 3 children */
		1,  100,  1,     /* node A: level=1, id=100, 1 child */
		1,  101,  1,     /* node B: level=1, id=101, 1 child */
		1,  102,  1,     /* node C: level=1, id=102, 1 child */
		10,              /* node A's rank */
		20,              /* node B's rank */
		30               /* node C's rank */
	};
	/* clang-format on */
	const uint32_t   ndomains       = ARRAY_SIZE(domains);
	const uint32_t   nnodes         = 3;
	const uint32_t   tgt_per_rank   = 2;
	const uint32_t   ntargets       = nnodes * tgt_per_rank;
	d_rank_t         downout_arr[1] = {10}; /* all of node A */
	d_rank_list_t    downout_ranks  = {.rl_nr = 1, .rl_ranks = downout_arr};
	struct pool_buf *buf            = NULL;
	struct pool_map *po_map         = NULL;
	struct pl_map   *pl_map         = NULL;
	uint32_t         deliverable;
	uint32_t         shard_nr;
	int              rc;

	rc = gen_pool_buf(NULL /* map */, &buf, 1 /* map_version */, ndomains, nnodes, ntargets,
			  domains, tgt_per_rank, &downout_ranks);
	assert_success(rc);
	assert_non_null(buf);

	assert_success(pool_map_create(buf, 1 /* version */, &po_map));
	pl_map = jtc_pl_map_new(po_map);

	/* Ground truth: how many distinct fault domains can this map really spread over? */
	deliverable = jtc_measure_deliverable_domains(pl_map, OC_RP_3G1, &shard_nr);
	assert_int_equal(shard_nr, 3);
	assert_int_equal(deliverable, 2); /* node A is excluded, so only B and C are usable */

	/*
	 * Everything up to rf == deliverable - 1 is genuinely satisfiable and must be accepted,
	 * at both redundancy levels this tree expresses.
	 */
	assert_success(
	    pool_map_rf_verify(po_map, 1 /* last_ver */, DAOS_PROP_CO_REDUN_RANK, deliverable - 1));
	assert_success(
	    pool_map_rf_verify(po_map, 1 /* last_ver */, DAOS_PROP_CO_REDUN_NODE, deliverable - 1));

	/*
	 * Anything beyond it is not deliverable and must be reported as broken. Without the fix
	 * these all return 0, certifying redundancy the pool does not have.
	 */
	assert_int_equal(
	    pool_map_rf_verify(po_map, 1 /* last_ver */, DAOS_PROP_CO_REDUN_RANK, deliverable),
	    -DER_RF);
	assert_int_equal(
	    pool_map_rf_verify(po_map, 1 /* last_ver */, DAOS_PROP_CO_REDUN_NODE, deliverable),
	    -DER_RF);
	assert_int_equal(
	    pool_map_rf_verify(po_map, 1 /* last_ver */, DAOS_PROP_CO_REDUN_RANK, deliverable + 3),
	    -DER_RF);

	pl_map_decref(pl_map);
	pool_map_decref(po_map);
	pool_buf_free(buf);
}

/* Force every target of \a rank into DOWNOUT, mimicking exactly what
 * update_tgt_down_drain_to_downout() leaves behind: PO_COMPF_DOWN2OUT is set only when the
 * target went through DOWN, i.e. for a real failure, and never for a drain.
 */
static void
jtc_force_rank_downout(struct pool_map *po_map, d_rank_t rank, bool from_failure, uint32_t fseq,
		       uint32_t out_ver)
{
	struct pool_domain *dom;
	int                 i;

	dom = pool_map_find_dom_by_rank(po_map, rank);
	assert_non_null(dom);
	assert_true(dom->do_target_nr > 0);

	for (i = 0; i < dom->do_target_nr; i++) {
		struct pool_component *comp = &dom->do_targets[i].ta_comp;

		comp->co_status  = PO_COMP_ST_DOWNOUT;
		comp->co_flags   = from_failure ? PO_COMPF_DOWN2OUT : 0;
		comp->co_fseq    = fseq;
		comp->co_out_ver = out_ver;
	}
	dom->do_comp.co_status = PO_COMP_ST_DOWNOUT;
}

/*
 * A drained DOWNOUT target must never be counted as a failed domain by the RF check, while a
 * genuinely failed one must be.
 *
 * This is the invariant pmap_comp_failed() / pmap_comp_failed_earlier() exist to enforce. The
 * two DOWNOUT flavors are distinguished purely by PO_COMPF_DOWN2OUT, which
 * update_tgt_down_drain_to_downout() sets only when the previous status was DOWN:
 *
 *   drain:   UPIN -> DRAIN -> DOWNOUT, no DOWN2OUT  -> not a failure, data was moved off
 *   failure: UPIN -> DOWN  -> DOWNOUT, DOWN2OUT set -> a failure, data was lost
 *
 * Draining is a deliberate admin operation that relocates the data first, so it must not
 * consume any part of the pool's failure budget. The test pins both halves, so it cannot pass
 * vacuously: with rf=0 the drained domain must still verify clean, while the failed domain
 * must produce -DER_RF.
 */
static void
pool_map_rf_verify_ignores_drain_downout(void **state)
{
	/* clang-format off */
	uint32_t         domains[] = {
		0,               /* metadata flags: NODE-above-rank only */
		2,    1,  4,     /* root: level=2, ROOT_ID=1, 4 children */
		1,  100,  1,     /* node A */
		1,  101,  1,     /* node B */
		1,  102,  1,     /* node C */
		1,  103,  1,     /* node D */
		10, 20, 30, 40   /* the four ranks */
	};
	/* clang-format on */
	const uint32_t   ndomains     = ARRAY_SIZE(domains);
	const uint32_t   nnodes       = 4;
	const uint32_t   tgt_per_rank = 2;
	const uint32_t   ntargets     = nnodes * tgt_per_rank;
	/*
	 * out_ver is ahead of last_ver so that pmap_comp_failed_earlier() does not discard the
	 * failure as old news -- the drain/failure distinction is what has to decide the outcome.
	 */
	const uint32_t   last_ver = 5;
	const uint32_t   fseq     = 6;
	const uint32_t   out_ver  = 7;
	struct pool_buf *buf      = NULL;
	struct pool_map *po_map   = NULL;
	int              rc;

	/* A drained domain is not a failure: even with no failure budget at all, rf=0 holds. */
	rc = gen_pool_buf(NULL /* map */, &buf, 1 /* map_version */, ndomains, nnodes, ntargets,
			  domains, tgt_per_rank, NULL /* downout_ranks */);
	assert_success(rc);
	assert_success(pool_map_create(buf, 1 /* version */, &po_map));

	jtc_force_rank_downout(po_map, 10, false /* from_failure */, fseq, out_ver);
	assert_success(pool_map_rf_verify(po_map, last_ver, DAOS_PROP_CO_REDUN_RANK, 0 /* rf */));
	assert_success(pool_map_rf_verify(po_map, last_ver, DAOS_PROP_CO_REDUN_NODE, 0 /* rf */));

	pool_map_decref(po_map);
	pool_buf_free(buf);
	buf    = NULL;
	po_map = NULL;

	/*
	 * The same domain in the same DOWNOUT state, reached through a failure instead, must be
	 * counted -- otherwise the assertions above would pass for the wrong reason.
	 */
	rc = gen_pool_buf(NULL /* map */, &buf, 1 /* map_version */, ndomains, nnodes, ntargets,
			  domains, tgt_per_rank, NULL /* downout_ranks */);
	assert_success(rc);
	assert_success(pool_map_create(buf, 1 /* version */, &po_map));

	jtc_force_rank_downout(po_map, 10, true /* from_failure */, fseq, out_ver);
	assert_int_equal(pool_map_rf_verify(po_map, last_ver, DAOS_PROP_CO_REDUN_RANK, 0 /* rf */),
			 -DER_RF);
	/* One failure is within an rf=1 budget, so that must still verify clean. */
	assert_success(pool_map_rf_verify(po_map, last_ver, DAOS_PROP_CO_REDUN_RANK, 1 /* rf */));

	pool_map_decref(po_map);
	pool_buf_free(buf);
}

/*
 * Reintegrating a creation-time DOWNOUT rank must not change the layout of objects that were
 * already placed.
 *
 * A creation-time DOWNOUT component (co_fseq == co_ver) has been part of the pool map since
 * the pool was created, and sits at its natural position in the fault domain tree rather than
 * at the tail. If comp_is_skipped() treats it like a MAP_EXTEND addition once MAP_REINT flips
 * it to UP, dom_avail_children() trims it off the end of its parent's child array and the jump
 * hash modulus drops from N to N-1. That silently rewrites the layout of every object -- both
 * for the current version and, worse, for historical map versions -- so previously written
 * data can no longer be found.
 *
 * This test pins the invariant: for a fixed allow_version, the layout before and after the
 * MAP_REINT must be identical, while the reint scan must still report shards to migrate onto
 * the reintegrated rank.
 */
static void
creation_downout_reint_layout_stable(void **state)
{
	struct pool_map           *po_map;
	struct pl_map             *pl_map;
	struct pl_map             *reint_pl_map;
	struct pl_obj_layout      *layouts[JTC_STABILITY_OBJ_NR] = {0};
	daos_obj_id_t              oids[JTC_STABILITY_OBJ_NR];
	struct pool_target        *tgts;
	struct pool_target_id      ids[JTC_STABILITY_TGT_MAX];
	struct pool_target_id_list tgt_list;
	uint32_t                   tgt_ranks[JTC_STABILITY_TGT_MAX];
	uint32_t                   shard_ids[JTC_STABILITY_TGT_MAX];
	uint32_t                   base_ver;
	uint32_t                   reint_ver;
	/*
	 * The last fault domain is the interesting one: dom_avail_children() trims skipped
	 * children from the tail, so a DOWNOUT rank in the last domain is what actually shrinks
	 * the modulus.
	 */
	const uint32_t             downout_rank = 3;
	int                        migrate_nr   = 0;
	int                        mismatch_nr  = 0;
	int                        tgt_nr;
	int                        i;
	int                        rc;

	/* 1 pd, 4 fault domains, 1 rank each, 2 targets each: 8 targets. */
	gen_maps(1, 4, 1, 2, &po_map, &pl_map);
	pl_map_decref(pl_map);

	jtc_set_creation_downout_rank(po_map, downout_rank);
	base_ver = pool_map_get_version(po_map);
	pl_map   = jtc_pl_map_new(po_map);

	/* Place objects while the rank is still a creation-time DOWNOUT. */
	for (i = 0; i < JTC_STABILITY_OBJ_NR; i++) {
		gen_oid(&oids[i], i + 1, UINT64_MAX, OC_RP_2G1);
		assert_success(jtc_place_at_ver(pl_map, oids[i], base_ver, &layouts[i]));
	}

	/* Reintegrate the rank: DOWNOUT -> UP, co_fseq and co_ver are left untouched. */
	tgt_nr = pool_map_find_target_by_rank_idx(po_map, downout_rank, -1, &tgts);
	assert_true(tgt_nr > 0 && tgt_nr <= JTC_STABILITY_TGT_MAX);
	for (i = 0; i < tgt_nr; i++)
		ids[i].pti_id = tgts[i].ta_comp.co_id;
	tgt_list.pti_ids    = ids;
	tgt_list.pti_number = tgt_nr;

	reint_ver = base_ver;
	rc        = ds_pool_map_tgts_update(NULL /* pool_uuid */, po_map, &tgt_list, MAP_REINT,
					    false /* exclude_rank */, &reint_ver, false /* print */);
	assert_success(rc);
	reint_ver = pool_map_get_version(po_map);
	assert_true(reint_ver > base_ver);
	assert_int_equal(tgts[0].ta_comp.co_status, PO_COMP_ST_UP);
	assert_int_equal(tgts[0].ta_comp.co_fseq, tgts[0].ta_comp.co_ver);

	reint_pl_map = jtc_pl_map_new(po_map);

	/* Same object, same allow_version -> the layout must not have moved. */
	for (i = 0; i < JTC_STABILITY_OBJ_NR; i++) {
		struct pl_obj_layout *after = NULL;

		assert_success(jtc_place_at_ver(reint_pl_map, oids[i], base_ver, &after));
		if (!plt_obj_layout_match(layouts[i], after)) {
			if (mismatch_nr < 3) {
				print_message("layout of " DF_OID " changed at version %u\n",
					      DP_OID(oids[i]), base_ver);
				print_message("  before reint: ");
				print_layout(layouts[i]);
				print_message("  after reint : ");
				print_layout(after);
			}
			mismatch_nr++;
		}
		pl_obj_layout_free(after);
	}

	/* The reint rebuild must still have work to do, otherwise nothing is ever migrated. */
	for (i = 0; i < JTC_STABILITY_OBJ_NR; i++) {
		struct daos_obj_md md = {.omd_id = oids[i], .omd_ver = reint_ver};

		rc = pl_obj_find_rebuild(reint_pl_map, PLT_LAYOUT_VERSION, &md, NULL /* shard_md */,
					 reint_ver, tgt_ranks, shard_ids, JTC_STABILITY_TGT_MAX);
		assert_true(rc >= 0);
		migrate_nr += rc;
	}

	for (i = 0; i < JTC_STABILITY_OBJ_NR; i++)
		pl_obj_layout_free(layouts[i]);
	pl_map_decref(reint_pl_map);
	free_pool_and_placement_map(po_map, pl_map);

	assert_int_equal(mismatch_nr, 0);
	assert_true(migrate_nr > 0);
}

static void
basic_down2up_test_oid(daos_obj_id_t oid, bool print_lo)
{
	struct pool_map      *po_map;
	struct pl_map        *pl_map;
	uint32_t              num_pd, fdoms_per_pd, nodes_per_fdom, vos_per_tgt, num_tgts;
	uint32_t              i, fault_dom, new_dom;
	uint32_t              down_shard_tgt        = 0;
	uint32_t              down_shard_new_tgt    = 0;
	uint32_t              downout_shard_tgt     = 0;
	uint32_t              downout_shard_new_tgt = 0;
	uint32_t              downout_tgt, down_tgt;
	int                   downout_shard, down_shard;
	struct pl_obj_layout *layout = NULL;
	daos_oclass_id_t      ocid;
	char                  oc_name[16] = {0};

	ocid = daos_obj_id2class(oid);
	daos_oclass_id2name(ocid, oc_name);
	print_message("======== oid " DF_OID ", ocname %s ========\n", DP_OID(oid), oc_name);

	num_pd         = 1;
	fdoms_per_pd   = 8;
	nodes_per_fdom = 1;
	vos_per_tgt    = 2;
	num_tgts       = num_pd * fdoms_per_pd * nodes_per_fdom * vos_per_tgt;
	print_message("\nWith %d PDs, %d fault domains each PD, %d node/rank each domain, "
		      "%d targets each node/rank = %d targets\n",
		      num_pd, fdoms_per_pd, nodes_per_fdom, vos_per_tgt, num_tgts);

	gen_maps(num_pd, fdoms_per_pd, nodes_per_fdom, vos_per_tgt, &po_map, &pl_map);

	print_message("layout for plt_obj_place_mode RW, when all ALIVE\n");
	assert_success(plt_obj_place_mode(oid, &layout, pl_map, DAOS_OO_RW));
	if (print_lo)
		plt_layout_dump(oid, layout);
	downout_shard = -1;
	for (i = 0; i < layout->ol_nr; i++) {
		if (layout->ol_shards[i].po_target == 0 || layout->ol_shards[i].po_target == 1) {
			downout_shard = i;
			break;
		}
	}
	pl_obj_layout_free(layout);

	plt_set_tgt_status(0, PO_COMP_ST_DOWNOUT, NULL, po_map, true);
	plt_set_tgt_status(1, PO_COMP_ST_DOWNOUT, NULL, po_map, true);

	print_message("layout for plt_obj_place_mode RW, after target 0,1 DOWNOUT\n");
	assert_success(plt_obj_place_mode(oid, &layout, pl_map, DAOS_OO_RW));
	if (print_lo)
		plt_layout_dump(oid, layout);

	if (oid.lo % 3 == 0 && downout_shard != -1) {
		down_tgt = layout->ol_shards[downout_shard].po_target;
		print_message("down_tgt %d, downout_shard %d, 2nd remap\n", down_tgt,
			      downout_shard);
	} else {
		down_tgt = 9;
	}
	if (down_tgt % (nodes_per_fdom * vos_per_tgt) == 0)
		downout_tgt = down_tgt + 1;
	else
		downout_tgt = down_tgt - 1;

	downout_shard = -1;
	down_shard    = -1;
	fault_dom     = downout_tgt / (nodes_per_fdom * vos_per_tgt);
	assert(fault_dom == down_tgt / (nodes_per_fdom * vos_per_tgt));
	for (i = 0; i < layout->ol_nr; i++) {
		if (layout->ol_shards[i].po_target == downout_tgt)
			downout_shard = i;
		if (layout->ol_shards[i].po_target == down_tgt)
			down_shard = i;
	}
	if (down_shard != -1)
		down_shard_tgt = layout->ol_shards[down_shard].po_target;
	if (downout_shard != -1)
		downout_shard_tgt = layout->ol_shards[downout_shard].po_target;
	print_message("down_shard %d, down_tgt %d, downout_shard %d, downout_tgt %d\n", down_shard,
		      down_tgt, downout_shard, downout_tgt);
	pl_obj_layout_free(layout);

	plt_set_tgt_status(downout_tgt, PO_COMP_ST_DOWNOUT, NULL, po_map, true);
	plt_set_tgt_status(down_tgt, PO_COMP_ST_DOWN, NULL, po_map, true);

	layout = NULL;
	assert_success(plt_obj_place_mode(oid, &layout, pl_map, DAOS_OO_RW));
	print_message("layout for plt_obj_place_mode RW after target %d DOWNOUT, %d DOWN\n",
		      downout_tgt, down_tgt);
	if (print_lo)
		plt_layout_dump(oid, layout);
	assert_true(plt_layout_with_tgts_on_same_dom_for_same_grp(
			layout, nodes_per_fdom * vos_per_tgt) == false);

	if (downout_shard != -1) {
		downout_shard_new_tgt = layout->ol_shards[downout_shard].po_target;
		new_dom               = downout_shard_new_tgt / (nodes_per_fdom * vos_per_tgt);
		assert_true(new_dom != fault_dom);
		assert_true(downout_shard_new_tgt != downout_shard_tgt);
		print_message("target %d DOWNOUT, shard[%d] changed from tgt[%d]/dom[%d] "
			      "to tgt[%d]/dom[%d]\n",
			      downout_tgt, downout_shard, downout_shard_tgt, fault_dom,
			      downout_shard_new_tgt, new_dom);
		assert(layout->ol_shards[downout_shard].po_rebuilding == 0);
		assert(layout->ol_shards[downout_shard].po_reintegrating == 0);
	}
	if (down_shard != -1) {
		down_shard_new_tgt = layout->ol_shards[down_shard].po_target;
		new_dom            = down_shard_new_tgt / (nodes_per_fdom * vos_per_tgt);
		assert_true(new_dom != fault_dom);
		assert_true(down_shard_new_tgt != down_shard_tgt);
		print_message("target %d DOWN, shard[%d] changed from tgt[%d]/dom[%d] "
			      "to tgt[%d]/dom[%d]\n",
			      down_tgt, down_shard, down_shard_tgt, fault_dom, down_shard_new_tgt,
			      new_dom);
		assert(layout->ol_shards[down_shard].po_rebuilding == 1);
		assert(layout->ol_shards[down_shard].po_reintegrating == 0);
	}
	pl_obj_layout_free(layout);

	plt_set_tgt_status(downout_tgt, PO_COMP_ST_UP, NULL, po_map, true);
	plt_set_tgt_status(down_tgt, PO_COMP_ST_UP, NULL, po_map, true);
	layout = NULL;
	assert_success(plt_obj_place_mode(oid, &layout, pl_map, DAOS_OO_RW));
	print_message("layout for plt_obj_place_mode RW after reintegration with "
		      "both DOWNOUT and DOWN(DOWN2UP), down_shard %d, downout_shard %d\n",
		      down_shard, downout_shard);
	if (print_lo)
		plt_layout_dump(oid, layout);
	if (downout_shard != -1)
		assert(layout->ol_grp_size == 7);
	else
		assert(layout->ol_grp_size == 6);
	assert_true(plt_layout_with_tgts_on_same_dom_for_same_grp(
			layout, nodes_per_fdom * vos_per_tgt) == false);
	for (i = 0; i < layout->ol_nr; i++) {
		if (downout_shard != -1 && layout->ol_shards[i].po_shard == downout_shard) {
			if (layout->ol_shards[i].po_target == downout_shard_new_tgt) {
				assert(layout->ol_shards[i].po_rebuilding == 0);
				assert(layout->ol_shards[i].po_reintegrating == 0);
			} else {
				assert(layout->ol_shards[i].po_target == downout_shard_tgt);
				assert(layout->ol_shards[i].po_rebuilding == 1);
				assert(layout->ol_shards[i].po_reintegrating == 1);
			}
		} else if (down_shard != -1 && layout->ol_shards[i].po_shard == down_shard) {
			if (layout->ol_shards[i].po_target == down_shard_new_tgt) {
				assert(layout->ol_shards[i].po_rebuilding == 1);
				/* assert(layout->ol_shards[i].po_reintegrating == 1); */
			} else {
				assert(layout->ol_shards[i].po_target == down_shard_tgt);
				assert(layout->ol_shards[i].po_rebuilding == 1);
				assert(layout->ol_shards[i].po_reintegrating == 1);
			}
		}
	}
	pl_obj_layout_free(layout);

	layout = NULL;
	assert_success(plt_obj_place_mode(oid, &layout, pl_map, DAOS_OO_RO));
	print_message("layout for plt_obj_place_mode DAOS_OO_RO after reintegration with "
		      "both DOWNOUT and DOWN(DOWN2UP), downout_shard %d, down_shard %d\n",
		      downout_shard, down_shard);
	if (print_lo)
		plt_layout_dump(oid, layout);
	assert(layout->ol_grp_size == 6);
	if (downout_shard != -1) {
		assert(downout_shard_new_tgt == layout->ol_shards[downout_shard].po_target);
		assert(layout->ol_shards[downout_shard].po_rebuilding == 0);
		assert(layout->ol_shards[downout_shard].po_reintegrating == 0);
	}
	if (down_shard != -1) {
		assert(down_shard_tgt == layout->ol_shards[down_shard].po_target);
		assert(layout->ol_shards[down_shard].po_rebuilding == 1);
		/* assert(layout->ol_shards[down_shard].po_reintegrating == 0); */
	}
	assert_true(plt_layout_with_tgts_on_same_dom_for_same_grp(
			layout, nodes_per_fdom * vos_per_tgt) == false);
	pl_obj_layout_free(layout);

	free_pool_and_placement_map(po_map, pl_map);
}

static void
basic_down2up_test(void **state)
{
	daos_obj_id_t oid;
	int           i;

	for (i = 0; i < 800; i++) {
		print_message("test %d oid --- \n", i);
		gen_oid(&oid, i, UINT64_MAX, OC_EC_4P2G2);
		basic_down2up_test_oid(oid, false);
	}
}

/*
 * Rebuild completion and revert by rebuild version.
 *
 * These tests cover what the placement and the pool map do in the cases the completion and
 * the revert of a rebuild, and the order of its cleanup tasks, rely on. They run no rebuild:
 * they ask what the cleanup (obj_reclaim()) and the pool map update ask.
 */
#define JTC_SCOPE_OBJ_NR 200

static void
jtc_pl_refresh(struct jm_test_ctx *ctx)
{
	struct pl_map_init_attr attr = {
	    .ia_type            = PL_TYPE_JUMP_MAP,
	    .ia_jump_map.domain = PO_COMP_TP_RANK,
	};

	pl_map_decref(ctx->pl_map);
	assert_success(pl_map_create(ctx->po_map, &attr, &ctx->pl_map));
}

/* The layout obj_reclaim() checks a local shard against: read only, at the cleanup version. */
static void
jtc_place_reclaim(struct jm_test_ctx *ctx, uint32_t ver, struct pl_obj_layout **layout)
{
	struct daos_obj_md md = {0};

	md.omd_id  = ctx->oid;
	md.omd_ver = ver;
	*layout    = NULL;
	assert_success(
	    pl_obj_place(ctx->pl_map, PLT_LAYOUT_VERSION, &md, DAOS_OO_RO, NULL, layout));
}

/* obj_reclaim() keeps the local copy of @shard on @tgt_id only if this is true (RB_OP_RECLAIM). */
static bool
jtc_reclaim_keeps(struct jm_test_ctx *ctx, struct pl_obj_layout *layout, uint32_t tgt_id,
		  uint32_t shard)
{
	struct pool_target *tgt;

	assert_int_equal(1, pool_map_find_target(ctx->po_map, tgt_id, &tgt));

	return pl_obj_layout_contains(ctx->po_map, layout, tgt->ta_comp.co_rank,
				      tgt->ta_comp.co_index, shard, false);
}

static void
jtc_scope_init(struct jm_test_ctx *ctx, uint32_t o)
{
	uint64_t lo = 0x9e3779b97f4a7c15ULL * (o + 1);

	jtc_init(ctx, 8, 1, 2, OC_RP_2G1, g_verbose);
	jtc_set_object_meta(ctx, OC_RP_2G1, lo, lo >> 32);
}

/*
 * Shard 0 sits on A. A fails and is rebuilt onto B (A is DOWNOUT), the cleanup of that rebuild
 * gets the pool map version R. Then B fails and is rebuilt onto C (B is DOWNOUT, fseq > R).
 *
 * The cleanup of the first rebuild must not be run after the second rebuild completed: the
 * spare B is skipped by its fseq, which is beyond R, see determine_valid_spares(), and C, which
 * holds the data now, is not found.
 */
static void
reclaim_old_version_after_newer_rebuild(void **state)
{
	uint32_t o;
	uint32_t usable = 0;
	uint32_t lost   = 0;

	for (o = 0; o < JTC_SCOPE_OBJ_NR; o++) {
		struct jm_test_ctx    ctx;
		struct pl_obj_layout *layout;
		uint32_t              reclaim_ver;
		int                   tgt_a, tgt_b, tgt_c;

		jtc_scope_init(&ctx, o);
		jtc_place_reclaim(&ctx, pool_map_get_version(ctx.po_map), &layout);
		tgt_a = layout->ol_shards[0].po_target;
		pl_obj_layout_free(layout);
		assert_true(tgt_a >= 0);

		jtc_set_status_on_target(&ctx, DOWN, tgt_a);
		jtc_set_status_on_target(&ctx, DOWNOUT, tgt_a);
		jtc_pl_refresh(&ctx);
		reclaim_ver = pool_map_get_version(ctx.po_map);
		jtc_place_reclaim(&ctx, reclaim_ver, &layout);
		tgt_b = layout->ol_shards[0].po_target;
		assert_true(tgt_b >= 0 && tgt_b != tgt_a);
		assert_true(jtc_reclaim_keeps(&ctx, layout, tgt_b, 0));
		pl_obj_layout_free(layout);

		jtc_set_status_on_target(&ctx, DOWN, tgt_b);
		jtc_set_status_on_target(&ctx, DOWNOUT, tgt_b);
		jtc_pl_refresh(&ctx);
		jtc_place_reclaim(&ctx, pool_map_get_version(ctx.po_map), &layout);
		tgt_c = layout->ol_shards[0].po_target;
		if (tgt_c < 0) {
			pl_obj_layout_free(layout);
			jtc_fini(&ctx);
			continue;
		}
		usable++;
		assert_true(tgt_c != tgt_a && tgt_c != tgt_b);
		/* the cleanup of the second rebuild keeps C */
		assert_true(jtc_reclaim_keeps(&ctx, layout, tgt_c, 0));
		pl_obj_layout_free(layout);

		/* the cleanup of the first rebuild, run late */
		jtc_place_reclaim(&ctx, reclaim_ver, &layout);
		if (!jtc_reclaim_keeps(&ctx, layout, tgt_c, 0)) {
			lost++;
			if (lost == 1)
				print_message("oid %u: A %d B %d C %d, layout@%u shard 0 on %d\n",
					      o, tgt_a, tgt_b, tgt_c, reclaim_ver,
					      (int)layout->ol_shards[0].po_target);
		}
		pl_obj_layout_free(layout);
		jtc_fini(&ctx);
	}

	print_message("late cleanup of the older rebuild drops the data holder: %u of %u\n", lost,
		      usable);
	assert_true(usable > 0);
	assert_int_equal(lost, usable);
}

/*
 * Shard 0 sits on A. A fails and is rebuilt onto C (A is DOWNOUT). A is reintegrated (UP), and
 * is excluded again (DOWN) before the reintegration moved the shard back: the data is on C.
 *
 * The exclusion only aborts the reintegration: A goes back to DOWNOUT with its co_fseq, so a
 * cleanup run at any of these points keeps the copy on C.
 */
static void
reclaim_after_interrupted_reint(void **state)
{
	uint32_t o;
	uint32_t hidden_up      = 0;
	uint32_t hidden_down    = 0;
	uint32_t hidden_downout = 0;

	for (o = 0; o < JTC_SCOPE_OBJ_NR; o++) {
		struct jm_test_ctx    ctx;
		struct pl_obj_layout *layout;
		int                   tgt_a, tgt_c;

		jtc_scope_init(&ctx, o);
		jtc_place_reclaim(&ctx, pool_map_get_version(ctx.po_map), &layout);
		tgt_a = layout->ol_shards[0].po_target;
		pl_obj_layout_free(layout);
		assert_true(tgt_a >= 0);

		jtc_set_status_on_target(&ctx, DOWN, tgt_a);
		jtc_set_status_on_target(&ctx, DOWNOUT, tgt_a);
		jtc_pl_refresh(&ctx);
		jtc_place_reclaim(&ctx, pool_map_get_version(ctx.po_map), &layout);
		tgt_c = layout->ol_shards[0].po_target;
		assert_true(tgt_c >= 0 && tgt_c != tgt_a);
		pl_obj_layout_free(layout);

		/* reintegration of A started, nothing moved yet */
		jtc_set_status_on_target(&ctx, UP, tgt_a);
		jtc_pl_refresh(&ctx);
		jtc_place_reclaim(&ctx, pool_map_get_version(ctx.po_map), &layout);
		if (!jtc_reclaim_keeps(&ctx, layout, tgt_c, 0))
			hidden_up++;
		pl_obj_layout_free(layout);

		/* A is excluded again: reverted to DOWNOUT, see update_one_tgt() */
		jtc_set_status_on_target(&ctx, DOWN, tgt_a);
		assert_int_equal(jtc_find_target(&ctx, tgt_a)->ta_comp.co_status,
				 PO_COMP_ST_DOWNOUT);
		jtc_pl_refresh(&ctx);
		jtc_place_reclaim(&ctx, pool_map_get_version(ctx.po_map), &layout);
		if (!jtc_reclaim_keeps(&ctx, layout, tgt_c, 0)) {
			hidden_down++;
			if (hidden_down == 1)
				print_message("oid %u: A %d C %d, layout shard 0 on %d rb %d\n", o,
					      tgt_a, tgt_c, (int)layout->ol_shards[0].po_target,
					      layout->ol_shards[0].po_rebuilding);
		}
		pl_obj_layout_free(layout);

		/* the completion of the interrupted reintegration has nothing left to do */
		jtc_set_status_on_target(&ctx, DOWNOUT, tgt_a);
		jtc_pl_refresh(&ctx);
		jtc_place_reclaim(&ctx, pool_map_get_version(ctx.po_map), &layout);
		if (!jtc_reclaim_keeps(&ctx, layout, tgt_c, 0))
			hidden_downout++;
		pl_obj_layout_free(layout);
		jtc_fini(&ctx);
	}

	print_message("cleanup does not keep the data holder: reint started %u, excluded again %u,"
		      " DOWNOUT again %u of %u\n",
		      hidden_up, hidden_down, hidden_downout, JTC_SCOPE_OBJ_NR);
	/* while A is UP the layout still goes to C */
	assert_int_equal(hidden_up, 0);
	/* A is DOWNOUT with its co_fseq again as soon as it is excluded: the layout goes to C */
	assert_int_equal(hidden_down, 0);
	assert_int_equal(hidden_downout, 0);
}

static void
jtc_scope_update(struct pool_map *po_map, uint32_t *ids, int nr, int opc, bool exclude_rank)
{
	struct pool_target_id      tgt_ids[4];
	struct pool_target_id_list tgts;
	uint32_t                   map_ver;
	int                        i;

	assert_true(nr <= ARRAY_SIZE(tgt_ids));
	for (i = 0; i < nr; i++)
		tgt_ids[i].pti_id = ids[i];
	tgts.pti_ids    = tgt_ids;
	tgts.pti_number = nr;
	assert_success(ds_pool_map_tgts_update(NULL /* pool_uuid */, po_map, &tgts, opc,
					       exclude_rank, &map_ver, false /* print */));
}

static bool
jtc_scope_has(struct pool_target_id_list *ids, uint32_t id)
{
	int i;

	for (i = 0; i < ids->pti_number; i++)
		if (ids->pti_ids[i].pti_id == id)
			return true;

	return false;
}

/* pool_map_find_rebuild_done_tgts(): the targets a rebuild of a given version may complete */
static void
rebuild_done_tgts_by_version(void **state)
{
	const uint32_t             all = PO_COMP_ST_DOWN | PO_COMP_ST_DRAIN | PO_COMP_ST_UP;
	struct pool_map           *po_map;
	struct pl_map             *pl_map;
	struct pool_target        *tgt;
	struct pool_target_id_list ids;
	uint32_t                   id;
	uint32_t                   nr;
	uint32_t                   ver_down;
	uint32_t                   ver_drain;
	uint32_t                   ver_up;

	/* 4 ranks, 2 targets each */
	gen_maps(1, 4, 1, 2, &po_map, &pl_map);

	/* target 0 is DOWN */
	id = 0;
	jtc_scope_update(po_map, &id, 1, MAP_EXCLUDE, false);
	assert_int_equal(pool_map_find_target(po_map, 0, &tgt), 1);
	ver_down = tgt->ta_comp.co_fseq;
	assert_int_equal(pool_target_event_ver(tgt), ver_down);

	/* target 1 is DOWNOUT, target 7 stays UPIN: not in transition */
	id = 1;
	jtc_scope_update(po_map, &id, 1, MAP_EXCLUDE, false);
	jtc_scope_update(po_map, &id, 1, MAP_FINISH_REBUILD, false);
	assert_int_equal(pool_map_find_target(po_map, 1, &tgt), 1);
	assert_int_equal(tgt->ta_comp.co_status, PO_COMP_ST_DOWNOUT);
	assert_int_equal(pool_target_event_ver(tgt), 0);
	assert_int_equal(pool_map_find_target(po_map, 7, &tgt), 1);
	assert_int_equal(pool_target_event_ver(tgt), 0);

	/* target 2 is DRAIN */
	id = 2;
	jtc_scope_update(po_map, &id, 1, MAP_DRAIN, false);
	assert_int_equal(pool_map_find_target(po_map, 2, &tgt), 1);
	assert_int_equal(tgt->ta_comp.co_status, PO_COMP_ST_DRAIN);
	ver_drain = tgt->ta_comp.co_fseq;
	assert_true(ver_drain > ver_down);

	/* target 3 is UP */
	id = 3;
	jtc_scope_update(po_map, &id, 1, MAP_EXCLUDE, false);
	jtc_scope_update(po_map, &id, 1, MAP_FINISH_REBUILD, false);
	jtc_scope_update(po_map, &id, 1, MAP_REINT, false);
	assert_int_equal(pool_map_find_target(po_map, 3, &tgt), 1);
	assert_int_equal(tgt->ta_comp.co_status, PO_COMP_ST_UP);
	ver_up = tgt->ta_comp.co_in_ver;
	assert_true(ver_up > ver_drain);
	assert_int_equal(pool_target_event_ver(tgt), ver_up);

	/* before the first event: nothing, and an empty list */
	nr = 99;
	assert_success(pool_map_find_rebuild_done_tgts(po_map, ver_down - 1, all, &nr, &ids));
	assert_int_equal(nr, 0);
	assert_int_equal(ids.pti_number, 0);
	assert_null(ids.pti_ids);

	/* an event of the rebuild version itself is covered, a newer one is not */
	assert_success(pool_map_find_rebuild_done_tgts(po_map, ver_down, all, &nr, &ids));
	assert_int_equal(nr, 1);
	assert_int_equal(ids.pti_number, 1);
	assert_true(jtc_scope_has(&ids, 0));
	pool_target_id_list_free(&ids);

	assert_success(pool_map_find_rebuild_done_tgts(po_map, ver_up - 1, all, &nr, &ids));
	assert_int_equal(nr, 2);
	assert_true(jtc_scope_has(&ids, 0));
	assert_true(jtc_scope_has(&ids, 2));
	assert_false(jtc_scope_has(&ids, 3));
	pool_target_id_list_free(&ids);

	assert_success(pool_map_find_rebuild_done_tgts(po_map, ver_up, all, &nr, &ids));
	assert_int_equal(nr, 3);
	assert_true(jtc_scope_has(&ids, 3));
	/* neither the DOWNOUT nor the UPIN targets, at any version */
	assert_false(jtc_scope_has(&ids, 1));
	assert_false(jtc_scope_has(&ids, 7));
	pool_target_id_list_free(&ids);

	assert_success(pool_map_find_rebuild_done_tgts(po_map, UINT32_MAX, all, &nr, NULL));
	assert_int_equal(nr, 3);

	/* by state: what a revert looks for */
	assert_success(pool_map_find_rebuild_done_tgts(
	    po_map, ver_up, PO_COMP_ST_DRAIN | PO_COMP_ST_UP, &nr, &ids));
	assert_int_equal(nr, 2);
	assert_false(jtc_scope_has(&ids, 0));
	assert_true(jtc_scope_has(&ids, 2));
	assert_true(jtc_scope_has(&ids, 3));
	pool_target_id_list_free(&ids);

	/* the count alone, and the list alone */
	assert_success(pool_map_find_rebuild_done_tgts(po_map, ver_drain, all, &nr, NULL));
	assert_int_equal(nr, 2);
	assert_success(pool_map_find_rebuild_done_tgts(po_map, ver_drain, all, NULL, &ids));
	assert_int_equal(ids.pti_number, 2);
	pool_target_id_list_free(&ids);

	free_pool_and_placement_map(po_map, pl_map);
}

/*
 * Complete or revert the rebuild of @ver, whose task has the targets @ids. On revert, @down
 * gets the targets for the retry (@ids plus the targets left DOWN) and @down_ver the lowest
 * co_fseq of the DOWN ones.
 */
static uint32_t
jtc_scope_end_down(struct pool_map *po_map, int opc, uint32_t ver, uint32_t *ids, int nr,
		   struct pool_target_id_list *down, uint32_t *down_ver)
{
	struct pool_target_id      tgt_ids[8];
	struct pool_target_id_list tgts;
	uint32_t                   map_ver = 99;
	int                        i;

	assert_true(nr <= ARRAY_SIZE(tgt_ids));
	for (i = 0; i < nr; i++)
		tgt_ids[i].pti_id = ids[i];
	tgts.pti_ids    = tgt_ids;
	tgts.pti_number = nr;
	assert_success(ds_pool_map_rebuild_end(NULL /* pool_uuid */, po_map, opc, ver,
					       nr > 0 ? &tgts : NULL, &map_ver, false, down,
					       down_ver));
	return map_ver;
}

static uint32_t
jtc_scope_end(struct pool_map *po_map, int opc, uint32_t ver, uint32_t *ids, int nr)
{
	return jtc_scope_end_down(po_map, opc, ver, ids, nr, NULL, NULL);
}

static struct pool_target *
jtc_scope_tgt(struct pool_map *po_map, uint32_t id)
{
	struct pool_target *tgt;

	assert_int_equal(pool_map_find_target(po_map, id, &tgt), 1);
	return tgt;
}

/* the domain right above @dom */
static struct pool_domain *
jtc_scope_parent(struct pool_domain *from, struct pool_domain *dom)
{
	int i;

	for (i = 0; from->do_children != NULL && i < from->do_child_nr; i++) {
		struct pool_domain *found;

		if (&from->do_children[i] == dom)
			return from;
		found = jtc_scope_parent(&from->do_children[i], dom);
		if (found != NULL)
			return found;
	}

	return NULL;
}

/*
 * The completion of a rebuild when a target of its task, or the rank of one, got a newer event
 * meanwhile.
 */
static void
finish_rebuild_by_version(void **state)
{
	struct pool_map    *po_map;
	struct pl_map      *pl_map;
	struct pool_target *tgt[2];
	struct pool_domain *dom;
	uint32_t            ids[2];
	uint32_t            ver;
	uint32_t            in_ver;
	uint32_t            dom_in_ver;
	uint32_t            map_ver;
	uint32_t            fseq;

	/* 4 ranks, 2 targets each */
	gen_maps(1, 4, 1, 2, &po_map, &pl_map);

	/*
	 * (a) target 0 is excluded, its rank stays UPIN. The target is reintegrated while the
	 * rebuild of the exclusion runs, then that rebuild completes: the reintegration is not
	 * its business.
	 */
	ids[0] = 0;
	tgt[0] = jtc_scope_tgt(po_map, 0);
	jtc_scope_update(po_map, ids, 1, MAP_EXCLUDE, false);
	ver = tgt[0]->ta_comp.co_fseq;
	jtc_scope_update(po_map, ids, 1, MAP_REINT, false);
	assert_int_equal(tgt[0]->ta_comp.co_status, PO_COMP_ST_UP);
	in_ver = tgt[0]->ta_comp.co_in_ver;
	assert_true(in_ver > ver);
	map_ver = pool_map_get_version(po_map);
	assert_int_equal(jtc_scope_end(po_map, MAP_FINISH_REBUILD, ver, ids, 1), 0);
	assert_int_equal(tgt[0]->ta_comp.co_status, PO_COMP_ST_UP);
	assert_int_equal(tgt[0]->ta_comp.co_in_ver, in_ver);
	assert_int_equal(pool_map_get_version(po_map), map_ver);
	/* the rebuild of the reintegration does */
	assert_true(jtc_scope_end(po_map, MAP_FINISH_REBUILD, in_ver, ids, 1) > map_ver);
	assert_int_equal(tgt[0]->ta_comp.co_status, PO_COMP_ST_UPIN);

	/*
	 * (b) the rank of targets 2 and 3 is excluded. Target 3 is reintegrated before the
	 * rebuild of the exclusion completes for target 2: the rank stays UP with it.
	 */
	ids[0] = 2;
	ids[1] = 3;
	tgt[0] = jtc_scope_tgt(po_map, 2);
	tgt[1] = jtc_scope_tgt(po_map, 3);
	dom    = pool_map_find_dom_by_rank(po_map, tgt[0]->ta_comp.co_rank);
	assert_non_null(dom);
	assert_int_equal(tgt[1]->ta_comp.co_rank, tgt[0]->ta_comp.co_rank);
	jtc_scope_update(po_map, ids, 2, MAP_EXCLUDE, true);
	assert_int_equal(dom->do_comp.co_status, PO_COMP_ST_DOWN);
	ver = pool_map_get_version(po_map);
	jtc_scope_update(po_map, &ids[1], 1, MAP_REINT, false);
	assert_int_equal(tgt[1]->ta_comp.co_status, PO_COMP_ST_UP);
	assert_int_equal(dom->do_comp.co_status, PO_COMP_ST_UP);
	in_ver     = tgt[1]->ta_comp.co_in_ver;
	dom_in_ver = dom->do_comp.co_in_ver;
	assert_true(jtc_scope_end(po_map, MAP_FINISH_REBUILD, ver, ids, 2) > 0);
	assert_int_equal(tgt[0]->ta_comp.co_status, PO_COMP_ST_DOWNOUT);
	assert_int_equal(tgt[1]->ta_comp.co_status, PO_COMP_ST_UP);
	assert_int_equal(tgt[1]->ta_comp.co_in_ver, in_ver);
	assert_int_equal(dom->do_comp.co_status, PO_COMP_ST_UP);
	assert_int_equal(dom->do_comp.co_in_ver, dom_in_ver);
	/* the rebuild of the reintegration makes the target, and the rank with it, UPIN */
	assert_true(jtc_scope_end(po_map, MAP_FINISH_REBUILD, in_ver, &ids[1], 1) > 0);
	assert_int_equal(tgt[1]->ta_comp.co_status, PO_COMP_ST_UPIN);
	assert_int_equal(dom->do_comp.co_status, PO_COMP_ST_UPIN);

	/*
	 * (c) the rank of targets 4 and 5 is DOWNOUT. Target 5 is reintegrated, and is excluded
	 * again before that completes. The exclusion only aborts the reintegration: the target
	 * goes back to DOWNOUT with its co_fseq, as its shards are still on the spares of the
	 * first rebuild, see reclaim_after_interrupted_reint(), and the rank with it. Nothing
	 * is left for the completion of the reintegration.
	 */
	ids[0] = 4;
	ids[1] = 5;
	tgt[0] = jtc_scope_tgt(po_map, 4);
	tgt[1] = jtc_scope_tgt(po_map, 5);
	dom    = pool_map_find_dom_by_rank(po_map, tgt[0]->ta_comp.co_rank);
	assert_non_null(dom);
	jtc_scope_update(po_map, ids, 2, MAP_EXCLUDE, true);
	assert_true(
	    jtc_scope_end(po_map, MAP_FINISH_REBUILD, pool_map_get_version(po_map), ids, 2) > 0);
	assert_int_equal(dom->do_comp.co_status, PO_COMP_ST_DOWNOUT);
	jtc_scope_update(po_map, &ids[1], 1, MAP_REINT, false);
	assert_int_equal(dom->do_comp.co_status, PO_COMP_ST_UP);
	ver = pool_map_get_version(po_map);
	fseq = tgt[1]->ta_comp.co_fseq;
	jtc_scope_update(po_map, &ids[1], 1, MAP_EXCLUDE, false);
	assert_int_equal(tgt[1]->ta_comp.co_status, PO_COMP_ST_DOWNOUT);
	assert_int_equal(tgt[1]->ta_comp.co_fseq, fseq);
	assert_true(tgt[1]->ta_comp.co_out_ver > ver);
	/* No child of the rank is UP any more, it does not stay UP; and none is in the pool, it
	 * is not UPIN: DOWNOUT, as before the reintegration.
	 */
	assert_int_equal(dom->do_comp.co_status, PO_COMP_ST_DOWNOUT);
	/* nothing left, the map does not change */
	map_ver = pool_map_get_version(po_map);
	assert_int_equal(jtc_scope_end(po_map, MAP_FINISH_REBUILD, ver, &ids[1], 1), 0);
	assert_int_equal(pool_map_get_version(po_map), map_ver);
	/* and can be reintegrated like any DOWNOUT rank */
	jtc_scope_update(po_map, &ids[1], 1, MAP_REINT, false);
	assert_int_equal(dom->do_comp.co_status, PO_COMP_ST_UP);
	in_ver = pool_map_get_version(po_map);
	assert_true(jtc_scope_end(po_map, MAP_FINISH_REBUILD, in_ver, &ids[1], 1) > 0);
	assert_int_equal(tgt[1]->ta_comp.co_status, PO_COMP_ST_UPIN);
	assert_int_equal(dom->do_comp.co_status, PO_COMP_ST_UPIN);

	/*
	 * (d) target 6 is excluded while rebuilds are disabled, so that it is in the list of
	 * no task. The rebuild of a later event covers it by its version, and completes it;
	 * target 7, which fails after that rebuild was queued, is not covered.
	 */
	ids[0] = 6;
	ids[1] = 7;
	tgt[0] = jtc_scope_tgt(po_map, 6);
	tgt[1] = jtc_scope_tgt(po_map, 7);
	jtc_scope_update(po_map, &ids[0], 1, MAP_EXCLUDE, false);
	ver = pool_map_get_version(po_map);
	jtc_scope_update(po_map, &ids[1], 1, MAP_EXCLUDE, false);
	assert_true(jtc_scope_end(po_map, MAP_FINISH_REBUILD, ver, NULL, 0) > 0);
	assert_int_equal(tgt[0]->ta_comp.co_status, PO_COMP_ST_DOWNOUT);
	assert_int_equal(tgt[1]->ta_comp.co_status, PO_COMP_ST_DOWN);

	free_pool_and_placement_map(po_map, pl_map);
}

/*
 * Targets a revert returns for the retry: the task list plus the targets it leaves DOWN, in
 * the list or not. The rebuild failed for those as well, so its retry has to take them.
 */
static void
revert_rebuild_down_tgts(void **state)
{
	struct pool_map           *po_map;
	struct pl_map             *pl_map;
	struct pool_target_id_list down = {0};
	struct pool_target        *tgt_a;
	struct pool_target        *tgt_b;
	struct pool_target        *tgt_c;
	uint32_t                   id_a = 2;
	uint32_t                   id_b = 0;
	uint32_t                   id_c = 4;
	uint32_t                   ver;
	uint32_t                   map_ver;
	uint32_t                   down_ver = 99;
	uint32_t                   fseq_a;

	gen_maps(1, 4, 1, 2, &po_map, &pl_map);
	tgt_a = jtc_scope_tgt(po_map, id_a);
	tgt_b = jtc_scope_tgt(po_map, id_b);
	tgt_c = jtc_scope_tgt(po_map, id_c);

	/* B is DOWNOUT, and is reintegrated: the rebuild of version @ver, with the list {B} */
	jtc_scope_update(po_map, &id_b, 1, MAP_EXCLUDE, false);
	assert_true(
	    jtc_scope_end(po_map, MAP_FINISH_REBUILD, pool_map_get_version(po_map), &id_b, 1) > 0);
	assert_int_equal(tgt_b->ta_comp.co_status, PO_COMP_ST_DOWNOUT);
	jtc_scope_update(po_map, &id_b, 1, MAP_REINT, false);
	ver = pool_map_get_version(po_map);

	/* nothing else: the revert takes B back, and the retry has the task list only */
	map_ver = pool_map_get_version(po_map);
	assert_true(jtc_scope_end_down(po_map, MAP_REVERT_REBUILD, ver, &id_b, 1, &down,
				       &down_ver) > map_ver);
	assert_int_equal(tgt_b->ta_comp.co_status, PO_COMP_ST_DOWNOUT);
	assert_int_equal(down.pti_number, 1);
	assert_int_equal(down.pti_ids[0].pti_id, id_b);
	assert_int_equal(down_ver, 0);
	pool_target_id_list_free(&down);
	down.pti_number = 0;

	/* no task list and no DOWN target: nothing */
	assert_int_equal(
	    jtc_scope_end_down(po_map, MAP_REVERT_REBUILD, ver, NULL, 0, &down, &down_ver), 0);
	assert_int_equal(down.pti_number, 0);
	assert_null(down.pti_ids);
	assert_int_equal(down_ver, 0);

	/*
	 * A is excluded while rebuilds are disabled, so that no task has it, then B is
	 * reintegrated: its rebuild covers A by its version. C fails after that, and is the
	 * business of a newer rebuild. The revert takes B back, and tells of A, not of C.
	 */
	jtc_scope_update(po_map, &id_a, 1, MAP_EXCLUDE, false);
	fseq_a = tgt_a->ta_comp.co_fseq;
	jtc_scope_update(po_map, &id_b, 1, MAP_REINT, false);
	ver = pool_map_get_version(po_map);
	assert_true(fseq_a < ver);
	jtc_scope_update(po_map, &id_c, 1, MAP_EXCLUDE, false);
	assert_true(jtc_scope_end_down(po_map, MAP_REVERT_REBUILD, ver, NULL, 0, &down, &down_ver) >
		    0);
	assert_int_equal(tgt_b->ta_comp.co_status, PO_COMP_ST_DOWNOUT);
	assert_int_equal(tgt_a->ta_comp.co_status, PO_COMP_ST_DOWN);
	assert_int_equal(tgt_c->ta_comp.co_status, PO_COMP_ST_DOWN);
	assert_int_equal(down.pti_number, 1);
	assert_int_equal(down.pti_ids[0].pti_id, id_a);
	/* with the version of its exclusion: older than the reintegration of the task */
	assert_int_equal(down_ver, fseq_a);
	pool_target_id_list_free(&down);
	down.pti_number = 0;

	/* Once more, B is reverted already: the map does not change, A is still to be done.
	 * It is in the task list this time, and is not returned twice.
	 */
	map_ver = pool_map_get_version(po_map);
	assert_int_equal(
	    jtc_scope_end_down(po_map, MAP_REVERT_REBUILD, ver, &id_a, 1, &down, &down_ver), 0);
	assert_int_equal(pool_map_get_version(po_map), map_ver);
	assert_int_equal(down.pti_number, 1);
	assert_int_equal(down.pti_ids[0].pti_id, id_a);
	assert_int_equal(down_ver, fseq_a);
	pool_target_id_list_free(&down);
	down.pti_number = 0;

	/*
	 * A is reintegrated while it is DOWN, with B: the revert takes it back to DOWN, not
	 * to DOWNOUT. The retry gets the task list {B} and, behind it, the DOWN targets.
	 */
	jtc_scope_update(po_map, &id_a, 1, MAP_REINT, false);
	assert_int_equal(tgt_a->ta_comp.co_status, PO_COMP_ST_UP);
	jtc_scope_update(po_map, &id_b, 1, MAP_REINT, false);
	ver = pool_map_get_version(po_map);
	assert_true(
	    jtc_scope_end_down(po_map, MAP_REVERT_REBUILD, ver, &id_b, 1, &down, &down_ver) > 0);
	assert_int_equal(tgt_b->ta_comp.co_status, PO_COMP_ST_DOWNOUT);
	assert_int_equal(tgt_a->ta_comp.co_status, PO_COMP_ST_DOWN);
	assert_int_equal(down.pti_number, 3);
	assert_int_equal(down.pti_ids[0].pti_id, id_b);
	assert_int_equal(down.pti_ids[1].pti_id, id_a);
	assert_int_equal(down.pti_ids[2].pti_id, id_c);
	/* the first of the two exclusions; the reintegration of A did not change its own */
	assert_int_equal(down_ver, fseq_a);
	assert_true(tgt_c->ta_comp.co_fseq > fseq_a);
	pool_target_id_list_free(&down);

	/* A is reintegrated and excluded again after the revert told of it: that is another
	 * exclusion, of a newer version, and not the one the revert told of.
	 */
	jtc_scope_update(po_map, &id_a, 1, MAP_REINT, false);
	jtc_scope_update(po_map, &id_a, 1, MAP_EXCLUDE, false);
	assert_int_equal(tgt_a->ta_comp.co_status, PO_COMP_ST_DOWN);
	assert_true(tgt_a->ta_comp.co_fseq > ver);
	assert_int_equal(down_ver, fseq_a);

	/* a completion does not tell of any target */
	down.pti_number = 0;
	ver             = pool_map_get_version(po_map);
	assert_true(jtc_scope_end_down(po_map, MAP_FINISH_REBUILD, ver, NULL, 0, &down, &down_ver) >
		    0);
	assert_int_equal(tgt_a->ta_comp.co_status, PO_COMP_ST_DOWNOUT);
	assert_int_equal(down.pti_number, 0);
	assert_null(down.pti_ids);

	free_pool_and_placement_map(po_map, pl_map);
}

/* reintegrate both ranks of the first fault domain, one after the other */
static void
jtc_scope_two_ranks(struct pool_map **po_map, struct pl_map **pl_map, struct pool_domain **rank,
		    struct pool_domain **node, uint32_t *ver)
{
	struct pool_domain *root;
	uint32_t            ids[4] = {0, 1, 2, 3};

	/* 2 fault domains, 2 ranks each, 2 targets each */
	gen_maps(1, 2, 2, 2, po_map, pl_map);
	rank[0] = pool_map_find_dom_by_rank(*po_map, jtc_scope_tgt(*po_map, 0)->ta_comp.co_rank);
	rank[1] = pool_map_find_dom_by_rank(*po_map, jtc_scope_tgt(*po_map, 2)->ta_comp.co_rank);
	assert_non_null(rank[0]);
	assert_non_null(rank[1]);
	assert_ptr_not_equal(rank[0], rank[1]);
	assert_int_equal(pool_map_find_domain(*po_map, PO_COMP_TP_ROOT, PO_COMP_ID_ALL, &root), 1);
	*node = jtc_scope_parent(root, rank[0]);
	assert_non_null(*node);
	assert_ptr_not_equal(*node, root);
	assert_ptr_equal(jtc_scope_parent(root, rank[1]), *node);

	jtc_scope_update(*po_map, ids, 4, MAP_EXCLUDE, true);
	assert_int_equal(rank[0]->do_comp.co_status, PO_COMP_ST_DOWN);
	assert_int_equal(rank[1]->do_comp.co_status, PO_COMP_ST_DOWN);
	assert_int_equal((*node)->do_comp.co_status, PO_COMP_ST_DOWN);
	assert_true(
	    jtc_scope_end(*po_map, MAP_FINISH_REBUILD, pool_map_get_version(*po_map), ids, 4) > 0);
	assert_int_equal(rank[0]->do_comp.co_status, PO_COMP_ST_DOWNOUT);
	assert_int_equal(rank[1]->do_comp.co_status, PO_COMP_ST_DOWNOUT);
	assert_int_equal((*node)->do_comp.co_status, PO_COMP_ST_DOWNOUT);

	jtc_scope_update(*po_map, &ids[0], 2, MAP_REINT, false);
	ver[0] = pool_map_get_version(*po_map);
	jtc_scope_update(*po_map, &ids[2], 2, MAP_REINT, false);
	ver[1] = pool_map_get_version(*po_map);
	assert_int_equal(rank[0]->do_comp.co_status, PO_COMP_ST_UP);
	assert_int_equal(rank[1]->do_comp.co_status, PO_COMP_ST_UP);
	assert_int_equal((*node)->do_comp.co_status, PO_COMP_ST_UP);
}

/*
 * The status of a rank, and of the domain above it, after the completion and the revert of a
 * rebuild: a domain stays UP as long as a child of it is.
 */
static void
rebuild_end_domains(void **state)
{
	struct pool_map    *po_map;
	struct pl_map      *pl_map;
	struct pool_domain *rank[2];
	struct pool_domain *node;
	uint32_t            ver[2];
	uint32_t            in_ver;
	uint32_t            ids[4];
	int                 order;

	/* the ranks complete one after the other */
	jtc_scope_two_ranks(&po_map, &pl_map, rank, &node, ver);
	in_ver = node->do_comp.co_in_ver;
	assert_true(jtc_scope_end(po_map, MAP_FINISH_REBUILD, ver[0], NULL, 0) > 0);
	assert_int_equal(rank[0]->do_comp.co_status, PO_COMP_ST_UPIN);
	assert_int_equal(rank[1]->do_comp.co_status, PO_COMP_ST_UP);
	assert_int_equal(jtc_scope_tgt(po_map, 2)->ta_comp.co_status, PO_COMP_ST_UP);
	assert_int_equal(node->do_comp.co_status, PO_COMP_ST_UP);
	assert_int_equal(node->do_comp.co_in_ver, in_ver);
	assert_true(jtc_scope_end(po_map, MAP_FINISH_REBUILD, ver[1], NULL, 0) > 0);
	assert_int_equal(rank[1]->do_comp.co_status, PO_COMP_ST_UPIN);
	assert_int_equal(node->do_comp.co_status, PO_COMP_ST_UPIN);
	free_pool_and_placement_map(po_map, pl_map);

	/* both ranks complete at once, whatever the order of the targets */
	for (order = 0; order < 3; order++) {
		const uint32_t orders[3][4] = {{0, 1, 2, 3}, {3, 2, 1, 0}, {2, 0, 3, 1}};

		jtc_scope_two_ranks(&po_map, &pl_map, rank, &node, ver);
		memcpy(ids, orders[order], sizeof(ids));
		jtc_scope_update(po_map, ids, 4, MAP_FINISH_REBUILD, true);
		assert_int_equal(rank[0]->do_comp.co_status, PO_COMP_ST_UPIN);
		assert_int_equal(rank[1]->do_comp.co_status, PO_COMP_ST_UPIN);
		assert_int_equal(node->do_comp.co_status, PO_COMP_ST_UPIN);
		assert_int_equal(node->do_comp.co_in_ver, rank[0]->do_comp.co_in_ver);
		assert_int_equal(node->do_comp.co_in_ver, rank[1]->do_comp.co_in_ver);
		free_pool_and_placement_map(po_map, pl_map);
	}

	/* the revert of the first rank leaves the second one, and the domain above, UP */
	jtc_scope_two_ranks(&po_map, &pl_map, rank, &node, ver);
	in_ver = node->do_comp.co_in_ver;
	assert_true(jtc_scope_end(po_map, MAP_REVERT_REBUILD, ver[0], NULL, 0) > 0);
	assert_int_equal(jtc_scope_tgt(po_map, 0)->ta_comp.co_status, PO_COMP_ST_DOWNOUT);
	assert_int_equal(jtc_scope_tgt(po_map, 1)->ta_comp.co_status, PO_COMP_ST_DOWNOUT);
	assert_int_equal(rank[0]->do_comp.co_status, PO_COMP_ST_DOWNOUT);
	assert_int_equal(jtc_scope_tgt(po_map, 2)->ta_comp.co_status, PO_COMP_ST_UP);
	assert_int_equal(rank[1]->do_comp.co_status, PO_COMP_ST_UP);
	assert_int_equal(node->do_comp.co_status, PO_COMP_ST_UP);
	assert_int_equal(node->do_comp.co_in_ver, in_ver);
	/* and the revert of the second rank takes the domain back as well */
	assert_true(jtc_scope_end(po_map, MAP_REVERT_REBUILD, ver[1], NULL, 0) > 0);
	assert_int_equal(rank[1]->do_comp.co_status, PO_COMP_ST_DOWNOUT);
	assert_int_equal(node->do_comp.co_status, PO_COMP_ST_DOWNOUT);
	/* once more: nothing to revert */
	assert_int_equal(jtc_scope_end(po_map, MAP_REVERT_REBUILD, ver[1], NULL, 0), 0);
	free_pool_and_placement_map(po_map, pl_map);

	/* a revert does not take a newer reintegration of the same rank back */
	jtc_scope_two_ranks(&po_map, &pl_map, rank, &node, ver);
	assert_true(jtc_scope_end(po_map, MAP_FINISH_REBUILD, ver[1], NULL, 0) > 0);
	ids[0] = 0;
	ids[1] = 1;
	jtc_scope_update(po_map, ids, 2, MAP_EXCLUDE, false);
	assert_true(
	    jtc_scope_end(po_map, MAP_FINISH_REBUILD, pool_map_get_version(po_map), ids, 2) > 0);
	jtc_scope_update(po_map, &ids[0], 1, MAP_REINT, false);
	ver[0] = pool_map_get_version(po_map);
	jtc_scope_update(po_map, &ids[1], 1, MAP_REINT, false);
	in_ver = jtc_scope_tgt(po_map, 1)->ta_comp.co_in_ver;
	assert_true(jtc_scope_end(po_map, MAP_REVERT_REBUILD, ver[0], NULL, 0) > 0);
	assert_int_equal(jtc_scope_tgt(po_map, 0)->ta_comp.co_status, PO_COMP_ST_DOWNOUT);
	assert_int_equal(jtc_scope_tgt(po_map, 1)->ta_comp.co_status, PO_COMP_ST_UP);
	assert_int_equal(jtc_scope_tgt(po_map, 1)->ta_comp.co_in_ver, in_ver);
	free_pool_and_placement_map(po_map, pl_map);

	/*
	 * A rank is DOWNOUT, its two targets are reintegrated one after the other. The first
	 * one completes, the second one is reverted: the rank is in the pool with the first.
	 */
	jtc_scope_two_ranks(&po_map, &pl_map, rank, &node, ver);
	assert_true(jtc_scope_end(po_map, MAP_FINISH_REBUILD, ver[1], NULL, 0) > 0);
	ids[0] = 0;
	ids[1] = 1;
	jtc_scope_update(po_map, ids, 2, MAP_EXCLUDE, true);
	assert_true(
	    jtc_scope_end(po_map, MAP_FINISH_REBUILD, pool_map_get_version(po_map), ids, 2) > 0);
	assert_int_equal(rank[0]->do_comp.co_status, PO_COMP_ST_DOWNOUT);
	assert_int_equal(node->do_comp.co_status, PO_COMP_ST_UPIN);
	jtc_scope_update(po_map, &ids[0], 1, MAP_REINT, false);
	ver[0] = pool_map_get_version(po_map);
	jtc_scope_update(po_map, &ids[1], 1, MAP_REINT, false);
	ver[1] = pool_map_get_version(po_map);
	assert_int_equal(rank[0]->do_comp.co_status, PO_COMP_ST_UP);
	assert_true(jtc_scope_end(po_map, MAP_FINISH_REBUILD, ver[0], NULL, 0) > 0);
	assert_int_equal(jtc_scope_tgt(po_map, 0)->ta_comp.co_status, PO_COMP_ST_UPIN);
	assert_int_equal(jtc_scope_tgt(po_map, 1)->ta_comp.co_status, PO_COMP_ST_UP);
	assert_int_equal(rank[0]->do_comp.co_status, PO_COMP_ST_UP);
	assert_true(jtc_scope_end(po_map, MAP_REVERT_REBUILD, ver[1], NULL, 0) > 0);
	assert_int_equal(jtc_scope_tgt(po_map, 0)->ta_comp.co_status, PO_COMP_ST_UPIN);
	assert_int_equal(jtc_scope_tgt(po_map, 1)->ta_comp.co_status, PO_COMP_ST_DOWNOUT);
	assert_int_equal(rank[0]->do_comp.co_status, PO_COMP_ST_UPIN);
	assert_int_equal(node->do_comp.co_status, PO_COMP_ST_UPIN);
	free_pool_and_placement_map(po_map, pl_map);
}

/*
 * A pool with as many fault domains as the group size: one is DOWNOUT, and the rank extended
 * to replace it is excluded. No spare is left: the placement must reuse the other domains
 * instead of trying the excluded rank forever.
 */
static void
exclude_extending_rank_small_pool(void **state)
{
	struct jm_test_ctx ctx;
	uint32_t           on[2];
	uint32_t           first;

	jtc_init(&ctx, 3, 1, 4, OC_RP_3G1, g_verbose);
	jtc_update_targets(&ctx, MAP_EXCLUDE, 8, 4, true);
	jtc_update_targets(&ctx, MAP_FINISH_REBUILD, 8, 4, true);

	first = jtc_extend_rank(&ctx, 4);
	jtc_update_targets(&ctx, MAP_EXCLUDE, first, 4, true);
	assert_int_equal(jtc_find_target(&ctx, first)->ta_comp.co_status, PO_COMP_ST_DOWN);

	assert_int_equal(jtc_objs_on(&ctx, PLT_LAYOUT_VERSION, OC_RP_3G1, first, 4, on), 0);
	assert_int_equal(on[0] + on[1], 0);
	jtc_fini(&ctx);
}

/*
 * A DOWNOUT rank with its initial co_fseq, but with targets which were placed, as an existing
 * pool may have: it is not skipped, the layouts are the same as with any other DOWNOUT rank.
 */
static void
downout_rank_of_placed_targets_is_not_skipped(void **state)
{
	struct jm_test_ctx  ctx[2];
	struct pool_domain *dom;
	daos_oclass_id_t    oc    = OC_RP_3G2;
	uint32_t            first = 0, o, i, k;
	int                 mode;

	for (k = 0; k < 2; k++) {
		struct pool_domain *root;
		struct pool_domain *node;
		uint32_t            ver;

		jtc_init(&ctx[k], 6, 1, 4, oc, g_verbose);
		first = jtc_extend_rank(&ctx[k], 4);
		ver   = ctx[k].ver;
		for (i = 0; i < 4; i++) {
			struct pool_target *tgt = jtc_find_target(&ctx[k], first + i);

			tgt->ta_comp.co_status  = PO_COMP_ST_DOWNOUT;
			tgt->ta_comp.co_fseq    = ++ver;
			tgt->ta_comp.co_flags   = PO_COMPF_DOWN2OUT;
			tgt->ta_comp.co_out_ver = ver + 4;
		}
		dom = pool_map_find_dom_by_rank(ctx[k].po_map, 6);
		assert_non_null(dom);
		assert_int_equal(
		    pool_map_find_domain(ctx[k].po_map, PO_COMP_TP_ROOT, PO_COMP_ID_ALL, &root), 1);
		/* so did the node added for the rank */
		node = jtc_scope_parent(root, dom);
		assert_non_null(node);
		dom->do_comp.co_status  = PO_COMP_ST_DOWNOUT;
		node->do_comp.co_status = PO_COMP_ST_DOWNOUT;
		if (k == 0) {
			/* their initial co_fseq, as they were left */
			assert_true(pool_comp_is_unplaced(&dom->do_comp));
			assert_true(pool_comp_is_unplaced(&node->do_comp));
		} else {
			/* the reference: failed with the first of the targets */
			dom->do_comp.co_fseq  = ctx[k].ver + 1;
			node->do_comp.co_fseq = ctx[k].ver + 1;
		}
		ctx[k].ver = ver + 4;
		assert_success(pool_map_set_version(ctx[k].po_map, ctx[k].ver));
		jtc_pl_refresh(&ctx[k]);
	}

	for (o = 0; o < JTC_EXCL_OBJ_NR * 2; o++) {
		struct pl_obj_layout *layout[2];
		daos_obj_id_t         oid;

		jtc_wb_gen_oid(&oid, o / 2, oc);
		mode = (o & 1) ? DAOS_OO_RO : 0;
		assert_success(jtc_place_mode(&ctx[0], oid, mode, &layout[0]));
		assert_success(jtc_place_mode(&ctx[1], oid, mode, &layout[1]));
		assert_int_equal(layout[0]->ol_nr, layout[1]->ol_nr);
		for (i = 0; i < layout[0]->ol_nr; i++)
			assert_int_equal(layout[0]->ol_shards[i].po_target,
					 layout[1]->ol_shards[i].po_target);
		pl_obj_layout_free(layout[0]);
		pl_obj_layout_free(layout[1]);
	}

	/* reintegrate one of its targets and exclude it again: both go back to DOWNOUT */
	dom = pool_map_find_dom_by_rank(ctx[0].po_map, 6);
	jtc_update_targets(&ctx[0], MAP_REINT, first, 1, false);
	assert_int_equal(dom->do_comp.co_status, PO_COMP_ST_UP);
	jtc_update_targets(&ctx[0], MAP_EXCLUDE, first, 1, false);
	assert_int_equal(jtc_find_target(&ctx[0], first)->ta_comp.co_status, PO_COMP_ST_DOWNOUT);
	assert_int_equal(dom->do_comp.co_status, PO_COMP_ST_DOWNOUT);

	jtc_fini(&ctx[0]);
	jtc_fini(&ctx[1]);
}

#define WIP(dsc, test) { "WIP PLACEMENT "STR(__COUNTER__)" ("#test"): " dsc, \
			  test, placement_test_setup, placement_test_teardown }
#define T(dsc, test) { "PLACEMENT "STR(__COUNTER__)" ("#test"): " dsc, test, \
			  placement_test_setup, placement_test_teardown }

static const struct CMUnitTest tests[] = {
    /* Standard configurations */
    T("Target for first shard continually goes to DOWN state and "
      "never finishes rebuild. Should still get new target until no more",
      down_continuously),
    T("Object class is verified appropriately", object_class_is_verified),
    T("With all healthy targets, can create layout, nothing is in "
      "rebuild, and no duplicates.",
      all_healthy),
    /* DOWN */
    T("Take a target down in a system with no servers available, but "
      "should still collocate",
      down_to_target),
    T("Target for first shard continually goes to DOWN state and "
      "never finishes rebuild. Should still get new target until no more",
      down_continuously),
    /* DOWNOUT */
    T("Rebuild first shard's target repeatedly", chained_rebuild_completes_first_shard),
    T("Rebuild all shards' targets", chained_rebuild_completes_all_at_once),
    /* UP */
    T("For each shard at a time, take the shard's target "
      "DOWN->DOWNOUT->UP. Then verify that the reintegration looks "
      "correct",
      one_is_being_reintegrated),
    T("With all targets being reintegrated, make sure the correct "
      "targets are being rebuilt.",
      all_are_being_reintegrated),
    T("Take a single shard's target down, downout, then again with the "
      "new target. Then reintegrate the first downed target, "
      "then the second.",
      down_up_sequences),
    T("Take a single shard's target down, downout, then again with the "
      "new target. Then reintegrate the second downed target, "
      "then the first (Reverse of previous test).",
      down_up_sequences1),
    T("multiple shard targets go down, then are reintegrated in the "
      "same order they were brought down",
      down_back_to_up_in_same_order),
    T("multiple targets go down for the same shard, then are reintegrated "
      "in reverse order than how they were brought down",
      down_back_to_up_in_reverse_order),
    /* DRAIN */
    T("Drain all shards with extra domains", drain_all_with_extra_domains),
    T("Drain all shards with extra targets", drain_all_with_enough_targets),
    T("Drain the target of the first shard repeatedly until there is no "
      "where to drain to.",
      drain_target_same_shard_repeatedly_for_all_shards),
    /* NEW */
    T("A server is added and an object id is chosen that requires "
      "data movement to the new server",
      one_server_is_added),
    /* Multiple */
    T("Placement can handle multiple states (excluding addition)",
      placement_handles_multiple_states),
    T("Placement can handle multiple states (including addition)",
      placement_handles_multiple_states_with_addition),
    /* Non-standard system setups*/
    T("Non-standard system configurations. All healthy", unbalanced_config),
    T("shards in the same group not in the same domain", same_group_shards_not_in_same_domain),
    T("shards in the same group not in the same domain with multiple objects",
      same_group_shards_not_in_same_domain_multiple_objs),
    T("large shards over limited targets", large_shards_over_limited_targets),
    T("multiple shards in the same target", multiple_shards_in_the_same_target),
    T("shards over xpf", shards_over_xpf),
    T("same group shards not in the same domain fail",
      same_group_shards_not_in_same_domain_with_fail),
    T("fail shard during reintegration", fail_shard_during_reintegration),
    T("fail reintegrate ranks", fail_reintegrate_multiple_ranks),
    T("fail multiple ranks", fail_multiple_ranks),
    T("Basic DOWN2UP test", basic_down2up_test),
    /* Asymmetric pool create / baseline DOWNOUT invariants */
    T("creation_downout / failed_downout / drain_downout classifiers agree with invariants",
      creation_downout_classifier),
    T("MAP_REVERT_REBUILD tri-way judge picks NEW / baseline DOWNOUT / real DOWNOUT / DOWN",
      revert_rebuild_three_way),
    T("gen_pool_buf propagates DOWNOUT up to parent domains when all children are excluded",
      gen_pool_buf_baseline_domain_propagation),
    T("gen_pool_buf excludes fully-DOWNOUT domains from the usable domain count",
      gen_pool_buf_avail_domain_nr),
    T("pool create rd_fac is admitted against usable domains only",
      pool_create_rf_excludes_downout_domains),
    T("pool_map_rf_verify accounts for creation-time DOWNOUT fault domains",
      pool_map_rf_verify_counts_downout_domains),
    T("RF check ignores drained DOWNOUT but counts failed DOWNOUT",
      pool_map_rf_verify_ignores_drain_downout),
    T("pool_map_compat accepts extending under an existing DOWNOUT parent domain",
      pool_map_compat_all_downout_extend),
    T("reintegrating a creation-time DOWNOUT rank keeps existing layouts stable",
      creation_downout_reint_layout_stable),
    T("no stale read source", no_stale_read_source),
    T("extension preserves read sources without historical spares",
      extension_preserves_read_sources),
    T("no hidden peer source", no_hidden_peer_source),
    T("relocation peer allocation failure", relocation_peer_alloc_failure),
    T("extend a rank into an existing node", extend_rank_into_existing_node),
    T("late cleanup of an older rebuild after a newer one",
      reclaim_old_version_after_newer_rebuild),
    T("cleanup after an interrupted reintegration", reclaim_after_interrupted_reint),
    T("rebuild completion by version", finish_rebuild_by_version),
    T("domains after the completion and the revert of a rebuild", rebuild_end_domains),
    T("targets a revert leaves DOWN, for the retry", revert_rebuild_down_tgts),
    T("targets a rebuild may complete by its version", rebuild_done_tgts_by_version),
    T("exclude reintegrating target", exclude_reintegrating_target),
    T("exclude draining target", exclude_draining_target),
    T("exclude extending rank", exclude_extending_rank),
    T("exclude a single target of an extending rank", exclude_extending_single_target),
    T("checker marks lost targets the same as exclude", chk_mark_lost_same_as_exclude),
    T("exclude an extending rank of a small pool", exclude_extending_rank_small_pool),
    T("DOWNOUT rank of placed targets is not skipped",
      downout_rank_of_placed_targets_is_not_skipped),
};

int
placement_tests_run(bool verbose, int *sub_tests, int sub_tests_nr, bool list_only)
{
	const char *name = "Jump Map Placement Tests";

	g_verbose = verbose;

	if (list_only) {
		plt_list_tests(name, tests, ARRAY_SIZE(tests));
		return 0;
	}

	return plt_run_tests(name, tests, ARRAY_SIZE(tests), sub_tests, sub_tests_nr);
}
