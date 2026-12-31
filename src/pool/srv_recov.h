/**
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
/**
 * ds_pool: what the pool service remembers of reintegrations which did not complete
 *
 * Two things, each of which has to survive a change of the pool service leader, a change of
 * the reintegration mode and the removal of the incremental reintegration windows:
 *
 * - The targets which owe a full preparation. A reintegration which kept the data of its
 *   targets and was given up leaves them with data which nothing vouches for. Whatever the
 *   windows say afterwards, such a target is prepared in full the next time it is
 *   reintegrated, and it cannot be reintegrated without a preparation of its data. The debt
 *   is paid when the transaction which changes the target to UP is committed for a full
 *   preparation which was confirmed, and by nothing else.
 * - The rounds which must not be reused: a target, with the pool map version it became UP
 *   at, of a reintegration which is being given up. Such a round is neither completed nor
 *   taken over. It is forgotten once the target is not UP in that round anymore.
 *
 * The rebuild which runs is not recorded here: the chain of rebuild tasks which is not over
 * has a marker of its own, struct pool_started below, and a chain which does not end cleanly
 * puts the whole pool in debt.
 *
 * Nothing in here accesses RDB or the engine: the functions work on pool maps and on the
 * value of ds_pool_prop_reint_recov.
 */

#ifndef __POOL_SRV_RECOV_H__
#define __POOL_SRV_RECOV_H__

#include <daos/pool_map.h>

/*
 * The layout of the value. Layouts 1 and 2, and layout 3 with tasks, are of builds which
 * were not released (the global version which keeps the record is not): none is converted,
 * a value of them is one which cannot be read.
 */
#define POOL_RECOV_LAYOUT 3

/*
 * Value of ds_pool_prop_reint_recov: struct pool_recov_hdr, followed by
 *   uint32_t                owe[prh_owe_nr]		target IDs, ascending
 *   (padding to 8 bytes)
 *   struct pool_recov_round closed[prh_closed_nr]	ascending by target ID, then version
 *   uint32_t                paid[prh_paid_nr]		target IDs, ascending
 *   (padding to 8 bytes)
 *   struct pool_recov_base  bases[prh_base_nr]	ascending by target ID, then version
 *
 * Which targets owe a full preparation:
 * - while the pool was never put in debt as a whole (prh_dirty_gen is 0): those of owe;
 * - since it was: every target but those of paid. owe is empty then: a debt of one target is
 *   made by taking it out of paid.
 */
struct pool_recov_hdr {
	/** POOL_RECOV_LAYOUT */
	uint32_t prh_layout;
	/** pool map version this value was written with */
	uint32_t prh_map_ver;
	/** targets which owe a full preparation */
	uint32_t prh_owe_nr;
	/** rounds which must not be reused */
	uint32_t prh_closed_nr;
	/** 0 */
	uint32_t prh_pad2;
	uint32_t prh_pad;
	/** how often the whole pool was put in debt; 0: never */
	uint64_t prh_dirty_gen;
	/** how often a debt was made, of the pool or of a target */
	uint64_t prh_debt_seq;
	/** targets which paid since the pool was last put in debt */
	uint32_t prh_paid_nr;
	/** baselines of rounds */
	uint32_t prh_base_nr;
};

/**
 * The baseline of a round which keeps its data: how often the whole pool had been put in
 * debt when the target became UP. The round is published only if that is still so.
 *
 * Part of the format of the record, which keeps, checks and prunes what is stored. Nothing
 * sets or checks a baseline yet: that comes with whoever publishes a round.
 */
struct pool_recov_base {
	uint32_t prb_id;
	/** co_in_ver of the target in that round */
	uint32_t prb_in_ver;
	uint64_t prb_dirty_gen;
};

/** A round of a target: the reintegration which made it UP at prr_in_ver. */
struct pool_recov_round {
	uint32_t prr_id;
	/** co_in_ver of the target in that round */
	uint32_t prr_in_ver;
};

/**
 * An instance of a rebuild task, and a generation of what is recorded of one: a term of the
 * pool service leader and a number which that term gives once. pri_seq is 0 for "none".
 */
struct pool_recov_inst {
	uint64_t pri_term;
	uint64_t pri_seq;
};

static inline bool
pool_recov_inst_eq(const struct pool_recov_inst *a, const struct pool_recov_inst *b)
{
	return a->pri_term == b->pri_term && a->pri_seq == b->pri_seq;
}

/**
 * The highest operation of a rebuild task, RB_OP_UPGRADE: this file does not depend on the
 * rebuild module, srv_pool.c asserts that the two are the same.
 */
#define POOL_RECOV_OP_MAX 3

/** The value above, in memory. */
struct pool_recov {
	uint32_t                 pr_map_ver;
	uint32_t                 pr_owe_nr;
	uint32_t                *pr_owe;
	uint32_t                 pr_closed_nr;
	struct pool_recov_round *pr_closed;
	/** see struct pool_recov_hdr */
	uint64_t                 pr_dirty_gen;
	uint64_t                 pr_debt_seq;
	uint32_t                 pr_paid_nr;
	uint32_t                *pr_paid;
	uint32_t                 pr_base_nr;
	struct pool_recov_base  *pr_bases;
	/** changed since it was decoded */
	bool                     pr_dirty;
};

void
pool_recov_free(struct pool_recov *rec);

/**
 * No value (\a buf is NULL) is a record of nothing.
 *
 * \param[in]	map_ver	version of the pool map the value is read with: a value which was
 *			written with a later one, or has a round which began at no version or
 *			at a later one than the value was written with, is not consistent
 *
 * \return	0, -DER_NOTSUPPORTED for a layout which is not known, -DER_INVAL for a value
 *		which is not consistent, -DER_NOMEM.
 */
int
pool_recov_decode(const void *buf, size_t len, uint32_t map_ver, struct pool_recov **recp);

/**
 * \param[out]	bufp	the value, to be freed with D_FREE(); NULL if the record is of
 *			nothing: there is no value to keep then
 */
int
pool_recov_encode(struct pool_recov *rec, uint32_t map_ver, void **bufp, size_t *lenp);

/** Whether target \a id owes a full preparation. */
bool
pool_recov_owes(struct pool_recov *rec, uint32_t id);

/**
 * Target \a id owes a full preparation from now on. Also for a target which owes already:
 * the sequence of the debts moves on, so that who looked before can tell.
 */
int
pool_recov_owe_add(struct pool_recov *rec, uint32_t id);

/** The debt of target \a id is paid. */
int
pool_recov_owe_del(struct pool_recov *rec, uint32_t id);

/**
 * The whole pool is put in debt: every target owes a full preparation from now on, whatever
 * it owed or paid before. What is kept on the targets is not known to be complete and clean
 * anymore, e.g. a rebuild ended in a way which is not known to be clean.
 *
 * \return	0, -DER_OVERFLOW if the count cannot go on: it is not used twice.
 */
int
pool_recov_distrust_all(struct pool_recov *rec);

/** Whether the record is one of nothing: it has no value then. */
bool
pool_recov_is_empty(const struct pool_recov *rec);

/** The round of target \a id which began at \a in_ver must not be reused. */
int
pool_recov_close(struct pool_recov *rec, uint32_t id, uint32_t in_ver);

bool
pool_recov_closed(struct pool_recov *rec, uint32_t id, uint32_t in_ver);

/**
 * Forget the closed rounds which are over: those of a target which \a map does not have, or
 * which is not UP in that round anymore.
 */
void
pool_recov_prune(struct pool_recov *rec, struct pool_map *map);

/**
 * What a reintegration in full does to the debts of the targets among \a ids which \a map
 * has just changed to UP, that is at a version above \a ver_before, the version of the pool
 * map before the change. To be called for a reintegration whose preparation was in full and
 * was confirmed, with the pool map of its transaction.
 *
 * - \a isolated: it is confirmed that no work of an older rebuild can still modify these
 *   targets. Their debts are paid.
 * - Not \a isolated: the full preparation may have been followed by an old modification,
 *   so it proves nothing for later. A target which owes still owes; one which did not owe,
 *   and is reintegrated in full for another reason, owes from now on: otherwise its next
 *   reintegration could keep data which this one does not vouch for.
 *
 * \return	0, or the error of the debt which could not be recorded: the change must not
 *		be committed then. A payment which cannot be recorded is a debt which stays.
 */
int
pool_recov_reint_paid(struct pool_recov *rec, struct pool_map *map, uint32_t ver_before,
		      const uint32_t *ids, uint32_t nr, bool isolated);

/**
 * How often a debt was made, by the value of the record as it is stored, without decoding
 * all of it: what a preparation was screened with, see struct pool_prep_cfg. 0 for no
 * record and for one of before the debts were counted; UINT64_MAX for a record which is in
 * quarantine (\a quarantined) or whose header cannot be read: every target owes then, and
 * that is not the same as any count.
 */
uint64_t
pool_recov_debt_seq(const void *buf, size_t len, bool quarantined);

/**
 * The highest count of debts a record may have. UINT64_MAX is not a count: it is what
 * pool_recov_debt_seq() says of a record which cannot be used.
 */
#define POOL_RECOV_DEBT_SEQ_MAX (UINT64_MAX - 1)

/**
 * The record as a transaction reads it.
 *
 * A value which cannot be read (-DER_INVAL, -DER_NOTSUPPORTED of pool_recov_decode()) is not
 * an error: \a recp is NULL and \a unreadable is set. Whether a value can be read may depend
 * on the pool map it is read with, so the same value must not be read again later as if
 * nothing had happened in between: the transaction which finds it unreadable and changes the
 * pool service puts the record in quarantine, durably (see pool_recov_map_update()), and a
 * record in quarantine (\a quarantined) is not decoded at all.
 *
 * \return	0, -DER_NOMEM.
 */
int
pool_recov_load(const void *buf, size_t len, bool quarantined, uint32_t map_ver,
		struct pool_recov **recp, bool *unreadable);

/**
 * Whether the reintegration of targets \a ids, which are excluded in \a map, may start, by
 * what they owe.
 *
 * A target which owes a full preparation (every target, with a record which cannot be read)
 * - is not reintegrated in mode no_data_sync, in which nothing of it is discarded;
 * - is not reintegrated, in any mode, by a leader which does not run the preparation
 *   protocol (\a protocol): nothing of that leader confirms that the target was emptied
 *   before it is published;
 * - is otherwise reintegrated in full, whatever the windows allow (\a owes is set), by a
 *   preparation which waits for its discard.
 *
 * \param[in]	rec		the record, NULL if it cannot be read
 * \param[in]	reint_mode	DAOS_REINT_MODE_*
 * \param[out]	owes		a target of the request owes, and the request is not refused
 *
 * \return	0, -DER_NOTSUPPORTED if the request is refused.
 */
int
pool_recov_reint_decide(struct pool_recov *rec, struct pool_map *map, const uint32_t *ids,
			uint32_t nr, uint32_t reint_mode, bool protocol, bool *owes);

/** Rounds: targets, each with the version it became UP at. Ascending as pool_recov_round. */
struct pool_recov_rounds {
	uint32_t                 prs_nr;
	struct pool_recov_round *prs_rounds;
};

void
pool_recov_rounds_fini(struct pool_recov_rounds *rounds);

/**
 * The rounds of \a map in which a target is being reintegrated with its data kept. To be
 * called with the pool map of a transaction before it is changed.
 *
 * A target which is UP by a reintegration keeps its data unless it is proven that it was
 * prepared in full: the reintegration mode is not incremental (\a incr_mode), or the value of
 * the windows fits \a map and has the target, in this round, in a batch which was prepared in
 * full. A value which is missing, cannot be read, does not fit the map or does not have the
 * round proves nothing: the round counts as one which kept its data.
 *
 * Whatever the mode and the windows say, a round which \a rec has as closed is one of them.
 * A record which cannot be read adds none: a round is closed only if it kept its data, and
 * those are found without the record. A round which was prepared in full completes with any
 * record.
 *
 * \param[in]	win	value of ds_pool_prop_incr_reint_win, NULL if there is none
 * \param[in]	rec	the record, NULL if it cannot be read
 */
int
pool_recov_kept_rounds(struct pool_map *map, const void *win, size_t win_len, bool incr_mode,
		       struct pool_recov *rec, struct pool_recov_rounds *rounds);

/**
 * After the pool map was changed: a target of \a kept which left its round in another way than
 * by its completion owes a full preparation. It left it if it is not UP in that round anymore;
 * it completed if it is UPIN. To be called before pool_recov_prune().
 */
int
pool_recov_left(struct pool_recov *rec, const struct pool_recov_rounds *kept,
		struct pool_map *after);

/**
 * Whether the change of the pool map completes a round which is closed: a target of
 * \a kept, the rounds before the change, whose round is closed in \a rec is UPIN in
 * \a after. If the record cannot be read (\a rec is NULL) every round of \a kept counts as
 * closed.
 */
bool
pool_recov_completes_closed(struct pool_recov *rec, const struct pool_recov_rounds *kept,
			    struct pool_map *after);

/** Where a request comes in which has to ask the record first. */
enum pool_recov_gate {
	/** rebuild start of an administrator */
	PRG_START,
	/** resume of a rebuild which was stopped, or of a paused completion */
	PRG_RESUME,
	/** change of the reintegration mode */
	PRG_MODE,
	/** reintegration */
	PRG_REINT,
};

/**
 * Whether a request may go on. While a task is being given up, the requests which would go
 * around that are refused, with the reason in \a why; they are not reported as started. A
 * record which cannot be read (\a rec is NULL) is not a record of nothing: what would need
 * to know that no task is being given up is refused as well. A reintegration is not refused
 * for a record which cannot be read: pool_recov_reint_decide() decides on it.
 *
 * What gives a task up and reverts it does not ask: it is the recovery.
 *
 * \return	0, -DER_BUSY.
 */
int
pool_recov_gate(struct pool_recov *rec, enum pool_recov_gate gate, const char **why);

/*
 * The marker of the chain of rebuild tasks which is running: value of
 * ds_pool_prop_rebuild_started. A chain is one dispatch of a rebuild or of an upgrade and its
 * cleanups. The key exists in every pool which keeps the record, with psm_cookie.pri_seq 0
 * when no chain runs: a key which is missing is a record which was lost, not "nothing runs".
 */
#define POOL_STARTED_LAYOUT 1

struct pool_started {
	/** POOL_STARTED_LAYOUT */
	uint32_t               psm_layout;
	/** RB_OP_* of the dispatch which began the chain */
	uint32_t               psm_op;
	/** the chain: a leader term and a number it gives once; pri_seq 0: none */
	struct pool_recov_inst psm_cookie;
	/** pool map version the chain rebuilds for */
	uint32_t               psm_map_ver;
	uint32_t               psm_pad;
};

/**
 * Read the marker. \a buf is NULL if the key does not exist.
 *
 * \return	0, -DER_NONEXIST if there is no key (lost), -DER_NOTSUPPORTED for a layout which
 *		is not known, -DER_INVAL for a value which is not consistent.
 */
int
pool_started_decode(const void *buf, size_t len, struct pool_started *st);

/** The marker of no chain. */
void
pool_started_none(struct pool_started *st);

static inline bool
pool_started_active(const struct pool_started *st)
{
	return st->psm_cookie.pri_seq != 0;
}

/**
 * A chain is dispatched: \a st becomes its marker.
 *
 * \return	0, -DER_BUSY if another chain has the marker: that one has to be ended first,
 *		cleanly or as a debt of the whole pool; -DER_INVAL.
 */
int
pool_started_begin(struct pool_started *st, const struct pool_recov_inst *cookie, uint32_t op,
		   uint32_t map_ver);

/** What to do with the value of the record. */
enum pool_recov_action {
	POOL_RECOV_KEEP = 0,
	POOL_RECOV_WRITE,
	POOL_RECOV_DELETE,
};

/**
 * The record across a change of the pool map, in the transaction of the change: from what
 * was read before the change (\a rec, \a kept) and the pool map after it. It reads nothing
 * else and has no side effect but on \a rec.
 *
 * - A change which completes a round which is closed is refused; with a record which cannot
 *   be read, any round of \a kept counts as closed.
 * - A record which cannot be read is left as it is.
 * - The targets of \a kept which left their round without completing it owe.
 * - The targets of \a paid which the change made UP: see pool_recov_reint_paid().
 * - The closed rounds which are over are forgotten, and so are the baselines of the rounds
 *   which are over.
 *
 * \param[in]	rec		the record before the change, NULL if it cannot be read
 * \param[in]	kept		pool_recov_kept_rounds() of the pool map before the change
 * \param[in]	after		the pool map after the change
 * \param[in]	ver_before	version of the pool map before the change
 * \param[in]	paid		targets of a reintegration whose preparation was in full and
 *				confirmed before this transaction, if any
 * \param[in]	isolated	see pool_recov_reint_paid()
 * \param[out]	action		what to do with the value
 * \param[out]	newp		the new value if \a action is POOL_RECOV_WRITE: D_FREE()
 * \param[out]	quarantine	the record cannot be read: the transaction which commits
 *				this change puts it in quarantine, see pool_recov_load()
 *
 * \return	0, -DER_OP_CANCELED if the change must not be committed, -DER_NOMEM.
 */
int
pool_recov_map_update(struct pool_recov *rec, const struct pool_recov_rounds *kept,
		      struct pool_map *after, uint32_t ver_before, const uint32_t *paid,
		      uint32_t paid_nr, bool isolated, enum pool_recov_action *action, void **newp,
		      size_t *new_lenp, bool *quarantine);

#endif /* __POOL_SRV_RECOV_H__ */
