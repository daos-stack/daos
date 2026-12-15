/*
 * (C) Copyright 2024 Intel Corporation.
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */

#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <setjmp.h>
#include <cmocka.h>
#include <daos/tests_lib.h>
#include <daos/rsvc.h>

#define RANK_LIST(name, ...)                                                                       \
	d_rank_t      _##name##_array[] = {__VA_ARGS__};                                           \
	d_rank_list_t name = {.rl_nr = ARRAY_SIZE(_##name##_array), .rl_ranks = _##name##_array};

static d_rank_t
at(d_rank_list_t *ranks, int index)
{
	assert_true(index >= 0);
	assert_true(index < ranks->rl_nr);
	return ranks->rl_ranks[index];
}

static void
copy(struct rsvc_client *dst, struct rsvc_client *src)
{
	int rc;

	*dst = *src;

	rc = d_rank_list_dup(&dst->sc_ranks, src->sc_ranks);
	assert_rc_equal(rc, 0);
}

static void
assert_leader_equal(struct rsvc_client *x, struct rsvc_client *y)
{
	assert_int_equal(x->sc_leader_known, y->sc_leader_known);
	assert_int_equal(at(x->sc_ranks, x->sc_leader_index), at(y->sc_ranks, y->sc_leader_index));
	assert_int_equal(x->sc_leader_term, y->sc_leader_term);
	assert_int_equal(x->sc_leader_aliveness, y->sc_leader_aliveness);
}

static void
assert_leader_unknown(struct rsvc_client *x)
{
	assert_false(x->sc_leader_known);
	assert_int_equal(x->sc_leader_index, -1);
	assert_int_equal(x->sc_leader_term, -1);
	assert_int_equal(x->sc_leader_aliveness, 0);
}

static void
prepare(struct rsvc_client *client, d_rank_list_t *ranks, int leader_index)
{
	crt_endpoint_t   ep   = {.ep_grp = NULL, .ep_tag = 0};
	struct rsvc_hint hint = {.sh_flags = RSVC_HINT_VALID, .sh_term = 1};
	int              rc;

	rc = rsvc_client_init(client, ranks);
	assert_rc_equal(rc, 0);

	/* Simulate rsvc_client_choose to avoid randomization. */
	assert_true(0 <= leader_index && leader_index < ranks->rl_nr);
	client->sc_next = (leader_index + 1) % client->sc_ranks->rl_nr;
	ep.ep_rank      = client->sc_ranks->rl_ranks[leader_index];

	hint.sh_rank = ep.ep_rank;
	rc           = rsvc_client_complete_rpc(client, &ep, 0 /* rc_crt */, 0 /* rc_svc */, &hint);
	assert_rc_equal(rc, RSVC_CLIENT_PROCEED);
}

static bool
subtract_cb(d_rank_t rank, void *arg)
{
	d_rank_list_t *ranks_to_subtract = arg;

	return d_rank_list_find(ranks_to_subtract, rank, NULL);
}

static void
rsvc_test_subtract_below_leader(void **state)
{
	struct rsvc_client client;
	struct rsvc_client client_tmp;
	RANK_LIST(ranks, 0, 1, 2, 3, 4);
	RANK_LIST(ranks_to_subtract, 0);

	prepare(&client, &ranks, 2 /* leader_index */);

	copy(&client_tmp, &client);
	rsvc_client_subtract(&client, subtract_cb, &ranks_to_subtract);
	assert_int_equal(client.sc_ranks->rl_nr, client_tmp.sc_ranks->rl_nr - 1);
	assert_leader_equal(&client, &client_tmp);
	assert_int_equal(at(client.sc_ranks, client.sc_next),
			 at(client_tmp.sc_ranks, client_tmp.sc_next));
	rsvc_client_fini(&client_tmp);

	rsvc_client_fini(&client);
}

static void
rsvc_test_subtract_leader(void **state)
{
	struct rsvc_client client;
	struct rsvc_client client_tmp;
	RANK_LIST(ranks, 0, 1, 2, 3, 4);
	RANK_LIST(ranks_to_subtract, 2);

	prepare(&client, &ranks, 2 /* leader_index */);

	copy(&client_tmp, &client);
	rsvc_client_subtract(&client, subtract_cb, &ranks_to_subtract);
	assert_int_equal(client.sc_ranks->rl_nr, ranks.rl_nr - 1);
	assert_leader_unknown(&client);
	assert_int_equal(at(client.sc_ranks, client.sc_next),
			 at(client_tmp.sc_ranks, client_tmp.sc_next));
	rsvc_client_fini(&client_tmp);

	rsvc_client_fini(&client);
}

static void
rsvc_test_subtract_next(void **state)
{
	struct rsvc_client client;
	struct rsvc_client client_tmp;
	RANK_LIST(ranks, 0, 1, 2, 3, 4);
	RANK_LIST(ranks_to_subtract, 3);

	prepare(&client, &ranks, 2 /* leader_index */);

	copy(&client_tmp, &client);
	rsvc_client_subtract(&client, subtract_cb, &ranks_to_subtract);
	assert_int_equal(client.sc_ranks->rl_nr, client_tmp.sc_ranks->rl_nr - 1);
	assert_leader_equal(&client, &client_tmp);
	assert_int_equal(at(client.sc_ranks, client.sc_next), 4);
	rsvc_client_fini(&client_tmp);

	rsvc_client_fini(&client);
}

static void
rsvc_test_subtract_next_wrap(void **state)
{
	struct rsvc_client client;
	struct rsvc_client client_tmp;
	RANK_LIST(ranks, 0, 1, 2, 3, 4);
	RANK_LIST(ranks_to_subtract, 4);

	prepare(&client, &ranks, 3 /* leader_index */);

	copy(&client_tmp, &client);
	rsvc_client_subtract(&client, subtract_cb, &ranks_to_subtract);
	assert_int_equal(client.sc_ranks->rl_nr, client_tmp.sc_ranks->rl_nr - 1);
	assert_leader_equal(&client, &client_tmp);
	assert_int_equal(at(client.sc_ranks, client.sc_next), 0);
	rsvc_client_fini(&client_tmp);

	rsvc_client_fini(&client);
}

static void
rsvc_test_subtract_next_end_up_empty(void **state)
{
	struct rsvc_client client;
	struct rsvc_client client_tmp;
	RANK_LIST(ranks, 0);
	RANK_LIST(ranks_to_subtract, 0);

	prepare(&client, &ranks, 0 /* leader_index */);

	copy(&client_tmp, &client);
	rsvc_client_subtract(&client, subtract_cb, &ranks_to_subtract);
	assert_int_equal(client.sc_ranks->rl_nr, client_tmp.sc_ranks->rl_nr - 1);
	assert_leader_unknown(&client);
	assert_int_equal(client.sc_next, -1);
	rsvc_client_fini(&client_tmp);

	rsvc_client_fini(&client);
}

static void
rsvc_test_subtract_above_next(void **state)
{
	struct rsvc_client client;
	struct rsvc_client client_tmp;
	RANK_LIST(ranks, 0, 1, 2, 3, 4);
	RANK_LIST(ranks_to_subtract, 4);

	prepare(&client, &ranks, 2 /* leader_index */);

	copy(&client_tmp, &client);
	rsvc_client_subtract(&client, subtract_cb, &ranks_to_subtract);
	assert_int_equal(client.sc_ranks->rl_nr, client_tmp.sc_ranks->rl_nr - 1);
	assert_leader_equal(&client, &client_tmp);
	assert_int_equal(at(client.sc_ranks, client.sc_next),
			 at(client_tmp.sc_ranks, client_tmp.sc_next));
	rsvc_client_fini(&client_tmp);

	rsvc_client_fini(&client);
}

static int
complete(struct rsvc_client *client, d_rank_t rank, int rc_crt, int rc_svc, struct rsvc_hint *hint)
{
	crt_endpoint_t ep = {.ep_grp = NULL, .ep_rank = rank, .ep_tag = 0};

	return rsvc_client_complete_rpc(client, &ep, rc_crt, rc_svc, hint);
}

/*
 * The service has moved to other ranks. The replicas the client knows are either gone or
 * still have their databases, and reply NOTLEADER without a hint: once all of them have been
 * tried, the client must be told (once) to get the replicas from somewhere else.
 */
static void
rsvc_test_stale(void **state)
{
	struct rsvc_client client;
	RANK_LIST(ranks, 4, 7);
	int i;
	int rc;

	prepare(&client, &ranks, 0 /* leader_index */);
	assert_false(rsvc_client_stale(&client));

	for (i = 0; i < 3; i++) {
		rc = complete(&client, 4, 0, -DER_NOTLEADER, NULL);
		assert_int_equal(rc, RSVC_CLIENT_RECHOOSE);
		assert_false(rsvc_client_stale(&client));
		/* no reply counts as well */
		rc = complete(&client, 7, i == 1 ? -DER_TIMEDOUT : 0, -DER_NOTLEADER, NULL);
		assert_int_equal(rc, RSVC_CLIENT_RECHOOSE);
		assert_true(rsvc_client_stale(&client));
		assert_false(rsvc_client_stale(&client));
	}

	/* a removed replica does not count, the one which is left has to fail as well */
	rc = complete(&client, 7, 0, -DER_NOTREPLICA, NULL);
	assert_int_equal(rc, RSVC_CLIENT_RECHOOSE);
	assert_int_equal(client.sc_ranks->rl_nr, 1);
	assert_false(rsvc_client_stale(&client));
	rc = complete(&client, 4, 0, -DER_NOTLEADER, NULL);
	assert_int_equal(rc, RSVC_CLIENT_RECHOOSE);
	assert_true(rsvc_client_stale(&client));
	rc = complete(&client, 4, 0, -DER_NOTREPLICA, NULL);
	assert_int_equal(rc, RSVC_CLIENT_RECHOOSE);
	assert_int_equal(client.sc_ranks->rl_nr, 0);
	assert_false(rsvc_client_stale(&client));

	rsvc_client_fini(&client);
}

/* What the caller does when the replicas are stale: a new list, no leader, a new round. */
static void
rsvc_test_refresh(void **state)
{
	struct rsvc_client client;
	RANK_LIST(ranks, 4, 7);
	RANK_LIST(new_ranks, 3, 1, 2, 3);
	crt_endpoint_t ep = {.ep_grp = NULL};
	int            rc;

	prepare(&client, &ranks, 0 /* leader_index */);
	rc = complete(&client, 4, 0, -DER_NOTLEADER, NULL);
	assert_int_equal(rc, RSVC_CLIENT_RECHOOSE);
	rc = complete(&client, 7, 0, -DER_NOTLEADER, NULL);
	assert_int_equal(rc, RSVC_CLIENT_RECHOOSE);

	rc = rsvc_client_refresh(&client, &new_ranks);
	assert_rc_equal(rc, 0);
	/* sorted, without the duplicate */
	assert_int_equal(client.sc_ranks->rl_nr, 3);
	assert_int_equal(at(client.sc_ranks, 0), 1);
	assert_int_equal(at(client.sc_ranks, 2), 3);
	assert_leader_unknown(&client);
	assert_false(rsvc_client_stale(&client));
	rc = rsvc_client_choose(&client, &ep);
	assert_rc_equal(rc, 0);
	assert_true(ep.ep_rank >= 1 && ep.ep_rank <= 3);

	/* the failures before do not count for the new replicas */
	rc = complete(&client, 1, 0, -DER_NOTLEADER, NULL);
	assert_int_equal(rc, RSVC_CLIENT_RECHOOSE);
	rc = complete(&client, 2, 0, -DER_NOTLEADER, NULL);
	assert_int_equal(rc, RSVC_CLIENT_RECHOOSE);
	assert_false(rsvc_client_stale(&client));

	rsvc_client_fini(&client);
}

/* Every replica has to fail, not as many RPCs as there are replicas. */
static void
rsvc_test_stale_all_replicas(void **state)
{
	struct rsvc_client client;
	RANK_LIST(ranks, 0, 1, 2, 3);
	int rc;

	prepare(&client, &ranks, 0 /* leader_index */);

	/* e.g., several RPCs to the leader which is gone, and the search which wraps */
	rc = complete(&client, 0, -DER_TIMEDOUT, 0, NULL);
	assert_int_equal(rc, RSVC_CLIENT_RECHOOSE);
	rc = complete(&client, 0, -DER_TIMEDOUT, 0, NULL);
	assert_int_equal(rc, RSVC_CLIENT_RECHOOSE);
	rc = complete(&client, 3, 0, -DER_NOTLEADER, NULL);
	assert_int_equal(rc, RSVC_CLIENT_RECHOOSE);
	rc = complete(&client, 0, -DER_TIMEDOUT, 0, NULL);
	assert_int_equal(rc, RSVC_CLIENT_RECHOOSE);
	rc = complete(&client, 1, 0, -DER_NOTLEADER, NULL);
	assert_int_equal(rc, RSVC_CLIENT_RECHOOSE);
	assert_false(rsvc_client_stale(&client));

	/* deleting a replica keeps what is known of the ones after it: 1 and 3 failed */
	rc = complete(&client, 0, 0, -DER_NOTREPLICA, NULL);
	assert_int_equal(rc, RSVC_CLIENT_RECHOOSE);
	assert_int_equal(client.sc_ranks->rl_nr, 3);
	assert_false(rsvc_client_stale(&client));
	rc = complete(&client, 3, 0, -DER_NOTLEADER, NULL);
	assert_int_equal(rc, RSVC_CLIENT_RECHOOSE);
	assert_false(rsvc_client_stale(&client));
	rc = complete(&client, 2, 0, -DER_NOTLEADER, NULL);
	assert_int_equal(rc, RSVC_CLIENT_RECHOOSE);
	assert_true(rsvc_client_stale(&client));
	assert_false(rsvc_client_stale(&client));

	rsvc_client_fini(&client);
}

/* A leader change must not look like a stale replica list. */
static void
rsvc_test_stale_not_on_failover(void **state)
{
	struct rsvc_client client;
	struct rsvc_hint   hint = {.sh_flags = RSVC_HINT_VALID, .sh_term = 2, .sh_rank = 2};
	RANK_LIST(ranks, 0, 1, 2);
	int rc;

	prepare(&client, &ranks, 0 /* leader_index */);

	/* the leader is gone, rank 1 does not know the new one yet, then it does */
	rc = complete(&client, 0, -DER_TIMEDOUT, 0, NULL);
	assert_int_equal(rc, RSVC_CLIENT_RECHOOSE);
	rc = complete(&client, 1, 0, -DER_NOTLEADER, NULL);
	assert_int_equal(rc, RSVC_CLIENT_RECHOOSE);
	assert_false(rsvc_client_stale(&client));
	rc = complete(&client, 1, 0, -DER_NOTLEADER, &hint);
	assert_int_equal(rc, RSVC_CLIENT_RECHOOSE);
	assert_false(rsvc_client_stale(&client));

	/* the new leader is stepping up: the count starts again from the hint */
	rc = complete(&client, 2, 0, -DER_NOTLEADER, NULL);
	assert_int_equal(rc, RSVC_CLIENT_RECHOOSE);
	rc = complete(&client, 0, -DER_TIMEDOUT, 0, NULL);
	assert_int_equal(rc, RSVC_CLIENT_RECHOOSE);
	assert_false(rsvc_client_stale(&client));

	/* a reply of the leader ends the search: all of them have to fail again */
	rc = complete(&client, 2, 0, 0, &hint);
	assert_int_equal(rc, RSVC_CLIENT_PROCEED);
	rc = complete(&client, 1, 0, -DER_NOTLEADER, NULL);
	assert_int_equal(rc, RSVC_CLIENT_RECHOOSE);
	assert_false(rsvc_client_stale(&client));
	rc = complete(&client, 2, -DER_TIMEDOUT, 0, NULL);
	assert_int_equal(rc, RSVC_CLIENT_RECHOOSE);
	assert_false(rsvc_client_stale(&client));
	rc = complete(&client, 0, -DER_TIMEDOUT, 0, NULL);
	assert_int_equal(rc, RSVC_CLIENT_RECHOOSE);
	assert_true(rsvc_client_stale(&client));

	rsvc_client_fini(&client);
}

int
main(void)
{
	/* clang-format off */
	const struct CMUnitTest tests[] = {
		cmocka_unit_test(rsvc_test_subtract_below_leader),
		cmocka_unit_test(rsvc_test_subtract_leader),
		cmocka_unit_test(rsvc_test_subtract_next),
		cmocka_unit_test(rsvc_test_subtract_next_wrap),
		cmocka_unit_test(rsvc_test_subtract_next_end_up_empty),
		cmocka_unit_test(rsvc_test_subtract_above_next),
		cmocka_unit_test(rsvc_test_stale),
		cmocka_unit_test(rsvc_test_refresh),
		cmocka_unit_test(rsvc_test_stale_all_replicas),
		cmocka_unit_test(rsvc_test_stale_not_on_failover)
	};
	/* clang-format on */

	return cmocka_run_group_tests(tests, NULL, NULL);
}
