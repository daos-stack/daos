/**
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
/**
 * ds_pool: Preparation of a reintegration, an extension or a manual discard
 *
 * Before targets are changed to UP, the ranks they are on prepare them: recover the
 * containers, reset stable epochs, discard. The reply "prepared" of a rank has to stay true
 * until the pool map is changed, although other requests, restarts and changes of the
 * configuration happen in between. What makes it so:
 *
 * - On the pool service leader, the slot of the pool: one attempt at a time may go towards
 *   the commit, and once it started to commit no other one starts to work.
 * - The grant: a rank works for an attempt only after the leader granted it, once per rank
 *   and attempt, and "prepared" only counts from the job instance which was granted.
 * - The configuration generation: once the reintegration mode or the version of the pool
 *   changed, an attempt which was screened before gets no grant anymore.
 *
 * This is the state of that protocol and its rules, without RPC, RDB or locks: its callers
 * serialize the calls for a pool. They also have to see to what the rules rely upon: a slot
 * is initialized once per leader term; a job instance number is never used twice, also not
 * after a restart of the engine; a request is only sent for an attempt which has the slot;
 * pool_prep_commit_begin() is only called once every rank of the attempt replied "prepared"
 * and pool_prep_attempt_ready() accepted each of these replies.
 */

#ifndef __POOL_SRV_PREP_H__
#define __POOL_SRV_PREP_H__

#include <uuid/uuid.h>
#include <daos/common.h>

/** An attempt: the handling of one request by the leader. Nothing has ppi_seq 0. */
struct pool_prep_id {
	/** leader term */
	uint64_t ppi_term;
	uint64_t ppi_seq;
};

static inline int
pool_prep_id_cmp(const struct pool_prep_id *a, const struct pool_prep_id *b)
{
	if (a->ppi_term != b->ppi_term)
		return a->ppi_term < b->ppi_term ? -1 : 1;
	if (a->ppi_seq != b->ppi_seq)
		return a->ppi_seq < b->ppi_seq ? -1 : 1;
	return 0;
}

#define DF_PREP_ID     DF_U64 "." DF_U64
#define DP_PREP_ID(id) (id)->ppi_term, (id)->ppi_seq

/** What is prepared for. */
enum pool_prep_op {
	POOL_PREP_REINT  = 1,
	POOL_PREP_EXTEND = 2,
	/** manual discard */
	POOL_PREP_DISCARD = 3,
};

/** What an attempt is screened with, read again whenever it is relied upon. */
struct pool_prep_cfg {
	uint32_t ppc_map_ver;
	/** DAOS_REINT_MODE_* stored in RDB */
	uint32_t ppc_reint_mode;
	/** global version of the pool */
	uint32_t ppc_global_ver;
	/** the pool is enabled for the incremental reintegration, ds_pool_prop_incr_enabled */
	bool     ppc_enabled;
	/**
	 * pool_recov_debt_seq() of the record of the debts: a preparation which was
	 * screened before a debt was made is not relied upon after it.
	 */
	uint64_t ppc_debt_seq;
	/**
	 * The sequence of what the leader tells the targets by container, see struct
	 * pool_prep_cont_in: a preparation which was screened with another one is another
	 * preparation. Nothing sets it yet, it is 0.
	 */
	uint64_t ppc_policy_seq;
};

enum pool_prep_slot_state {
	POOL_PREP_SLOT_EMPTY = 0,
	/** its attempt may get grants, and replies */
	POOL_PREP_SLOT_ALIVE,
	/** its attempt decided to commit: no grant anymore */
	POOL_PREP_SLOT_COMMITTING,
};

struct pool_prep_grant {
	d_rank_t ppg_rank;
	bool     ppg_granted;
	/** the job instance which was granted */
	uint64_t ppg_instance;
};

/** Of a pool, on its pool service leader, in DRAM: gone with the leadership. */
struct pool_prep_slot {
	uint64_t                pps_term;
	/** sequence of the last attempt */
	uint64_t                pps_seq;
	uint64_t                pps_cfg_gen;
	/** enum pool_prep_slot_state */
	uint32_t                pps_state;
	/** the attempt in the slot, if not empty */
	struct pool_prep_id     pps_id;
	/** enum pool_prep_op */
	uint32_t                pps_op;
	struct pool_prep_cfg    pps_cfg;
	uint32_t                pps_rank_nr;
	struct pool_prep_grant *pps_ranks;
};

void
pool_prep_slot_init(struct pool_prep_slot *slot, uint64_t term);

void
pool_prep_slot_fini(struct pool_prep_slot *slot);

/** To be read before the screening of a request, and passed to pool_prep_attempt_start(). */
static inline uint64_t
pool_prep_cfg_gen(struct pool_prep_slot *slot)
{
	return slot->pps_cfg_gen;
}

/**
 * The reintegration mode is about to be changed, or a pool upgrade starts or ends: an attempt
 * which is alive is given up, and what was screened before gets no slot.
 *
 * \return	0; -DER_BUSY if an attempt is committing: nothing is changed, retry later;
 *		-DER_OVERFLOW if the generations are used up.
 */
int
pool_prep_cfg_change(struct pool_prep_slot *slot);

/**
 * Take the slot for a new attempt, which gives up the one which is alive.
 *
 * \param[in]	cfg_gen	pool_prep_cfg_gen() before the request was screened
 * \param[in]	cfg	what it was screened with
 * \param[in]	ranks	the ranks which are asked to prepare
 * \param[out]	id	the attempt
 *
 * \return	0; -DER_AGAIN if an attempt is committing: the whole request is to be
 *		submitted again; -DER_STALE if the configuration changed since the
 *		screening: screen again; -DER_OVERFLOW if the attempts of this term are used
 *		up; -DER_INVAL; -DER_NOMEM. The slot is as before in all of these.
 */
int
pool_prep_attempt_start(struct pool_prep_slot *slot, uint64_t cfg_gen, enum pool_prep_op op,
			const struct pool_prep_cfg *cfg, const d_rank_t *ranks, uint32_t rank_nr,
			struct pool_prep_id *id);

/**
 * A rank asks for the grant to work for the attempt, with a new job instance.
 *
 * \param[in]	cur	the configuration now, read before this call
 * \param[out]	dropped	optional: the attempt was given up by this call
 *
 * \return	0 if granted, also again for the same instance as long as \a cur is what the
 *		attempt was screened with; -DER_NO_PERM if not.
 */
int
pool_prep_attempt_grant(struct pool_prep_slot *slot, const struct pool_prep_id *id, d_rank_t rank,
			uint64_t instance, const struct pool_prep_cfg *cur, bool *dropped);

/**
 * A rank replied "prepared" with a job instance.
 *
 * \return	0 if it is the reply of the instance which was granted for the attempt, and
 *		the attempt is alive; -DER_NO_PERM otherwise: it must not be used to commit.
 */
int
pool_prep_attempt_ready(struct pool_prep_slot *slot, const struct pool_prep_id *id, d_rank_t rank,
			uint64_t instance);

/**
 * The attempt has all its replies and is going to commit.
 *
 * \return	0; -DER_AGAIN if it is not the attempt which is alive: do not commit.
 */
int
pool_prep_commit_begin(struct pool_prep_slot *slot, const struct pool_prep_id *id);

/**
 * The commit has its result. After a success, to be called only once the pool map cached
 * by the leader is the new one.
 */
void
pool_prep_commit_end(struct pool_prep_slot *slot, const struct pool_prep_id *id);

/** The attempt returns without committing: it only empties the slot if it is its own. */
void
pool_prep_attempt_end(struct pool_prep_slot *slot, const struct pool_prep_id *id);

/** What a commit checks in its transaction, before anything which cannot be undone. */
struct pool_prep_commit {
	struct pool_prep_cfg ppm_cfg;
	/**
	 * Change counter of the container directory. For a pool which does not have it: 1
	 * while the flag which the request set when it listed the containers is still set.
	 */
	uint64_t             ppm_dir_ver;
	/** incremental mode only: the reintegration can be incremental */
	bool                 ppm_incr;
	/**
	 * It could, by the windows, but a container of the pool had a snapshot when the
	 * attempt was evaluated: the ranks were prepared in full, and the commit records a
	 * reintegration in full.
	 */
	bool                 ppm_snap;
	/**
	 * A target of the request owes a full preparation: the ranks were asked to reply
	 * only after their discard, see POOL_PREP_F_SYNC_DISCARD.
	 */
	bool                 ppm_owes;
	/**
	 * The targets refuse the work of older rebuilds, see POOL_PREP_F_ISOLATE: a debt
	 * of theirs is paid by a preparation in full.
	 */
	bool                 ppm_isolate;
};

enum pool_prep_commit_diff {
	POOL_PREP_SAME = 0,
	POOL_PREP_DIFF_MAP_VER,
	POOL_PREP_DIFF_REINT_MODE,
	POOL_PREP_DIFF_CONT_DIR,
	POOL_PREP_DIFF_GLOBAL_VER,
	POOL_PREP_DIFF_INCR,
	POOL_PREP_DIFF_OWES,
	/** a debt was made, of the pool or of a target, whoever owes */
	POOL_PREP_DIFF_DEBT,
	/** what the leader tells the targets by container changed */
	POOL_PREP_DIFF_POLICY,
};

/**
 * \param[in]	prep	what the attempt prepared with
 * \param[in]	now	the same, read in the transaction of the commit
 * \param[out]	diff	optional: the first which differs
 *
 * \return	0; -DER_AGAIN if one of them differs: do not commit.
 */
int
pool_prep_commit_check(const struct pool_prep_commit *prep, const struct pool_prep_commit *now,
		       enum pool_prep_commit_diff *diff);

/*
 * The rank side: at most one job per pool prepares its targets. A job is registered before
 * it asks the leader for its grant and stays registered until it exited; what it cleaned
 * is kept after a success, for the next attempt with the same parameters.
 */

/** A target to prepare. */
struct pool_prep_tgt {
	/** target index on the rank */
	uint32_t ppt_idx;
	/**
	 * Pool map version at which the target was excluded (co_fseq), 0 for a target
	 * which is extended: the exclusion it is prepared for.
	 */
	uint32_t ppt_fseq;
};

/**
 * tpi_flags: the request is replied "prepared" only once the discard of the job is over and
 * verified, in every reintegration mode. For targets which owe a full preparation: what
 * commits them takes their data as discarded.
 */
#define POOL_PREP_F_SYNC_DISCARD (1U << 0)

/**
 * A container of the pool as POOL_TGT_PREP lists it (tpi_cont_bulk): the containers which
 * the targets of the request are to have, and what the leader tells of each.
 */
struct pool_prep_cont_in {
	uuid_t   pci_uuid;
	/** POOL_PREP_CONT_F_*, any other bit must be 0 */
	uint64_t pci_flags;
	/** must be 0 */
	uint64_t pci_reserved;
};

/**
 * Nothing of the container is kept on the targets of the request, whatever their stable
 * epoch of it is: it is discarded and migrated from epoch 0.
 */
#define POOL_PREP_CONT_F_FULL (1ULL << 0)
#define POOL_PREP_CONT_F_ALL  POOL_PREP_CONT_F_FULL

static inline bool
pool_prep_cont_in_valid(const struct pool_prep_cont_in *cont)
{
	return (cont->pci_flags & ~POOL_PREP_CONT_F_ALL) == 0 && cont->pci_reserved == 0;
}
/**
 * tpi_flags: no rebuild task of the pool ran or was queued on the pool service leader when
 * the request was evaluated. Whatever rebuild work of a pool map version up to the one of the
 * request reaches the targets from now on is of an execution which is over, or of another
 * leader: it is refused, until the targets are UPIN again.
 */
#define POOL_PREP_F_ISOLATE (1U << 1)
#define POOL_PREP_F_ALL     (POOL_PREP_F_SYNC_DISCARD | POOL_PREP_F_ISOLATE)

/** What a job is asked to do. Two requests with the same parameters ask for the same. */
struct pool_prep_params {
	/** enum pool_prep_op */
	uint32_t              ppp_op;
	/** DAOS_REINT_MODE_* */
	uint32_t              ppp_reint_mode;
	uint32_t              ppp_map_ver;
	/** reset the stable epoch of all the containers */
	bool                  ppp_reset_all;
	/** POOL_PREP_F_SYNC_DISCARD */
	bool                  ppp_sync_discard;
	/** POOL_PREP_F_ISOLATE */
	bool                  ppp_isolate;
	/**
	 * The count of the strict rebuild executions which the leader had allocated in its
	 * term when the request was screened: an execution of that term up to it was sent,
	 * or could have been, before the preparation, see ds_pool_child_rebuild_old(). Of the
	 * first request of an attempt; it does not make a request another one.
	 */
	uint32_t              ppp_gen_bound;
	/**
	 * pool_prep_cfg::ppc_debt_seq of the leader. A request of after a debt is not the
	 * same preparation as one of before it, whatever else is the same: nothing which
	 * the job before cleaned or replied is taken over, the debt may be for what an old
	 * modification did since.
	 */
	uint64_t              ppp_debt_seq;
	/**
	 * pool_prep_cfg::ppc_policy_seq of the leader. A request with another one is not the
	 * same preparation: the containers may be told otherwise, see struct pool_prep_cont_in.
	 */
	uint64_t              ppp_policy_seq;
	/** manual discard only: seconds to wait after the discard */
	uint32_t              ppp_quiesce_sec;
	uint32_t              ppp_tgt_nr;
	/** sorted by index */
	struct pool_prep_tgt *ppp_tgts;
};

/**
 * A container which was cleaned on a target: discarded, with its stable epoch at zero.
 * It is identified by the target, the container, and the preparation it was cleaned for:
 * the pool map version of that preparation and the exclusion of the target. It is only
 * found again with all of them, so it does not outlive that round of the target.
 */
struct pool_prep_cleaned {
	uint32_t pcl_tgt;
	uint32_t pcl_map_ver;
	uint32_t pcl_fseq;
	uuid_t   pcl_cont;
	/**
	 * The generation of the storage it was cleaned on, see pool_prep_gen_bind(): it says
	 * nothing of the target under another generation, whatever else is the same.
	 */
	uint64_t pcl_gen;
};

enum pool_prep_job_phase {
	/** registered, asking the leader for its grant: nothing is changed */
	POOL_PREP_JOB_WAIT_GRANT = 1,
	/** granted: freezing, planning, recovering the containers, resetting */
	POOL_PREP_JOB_WORKING,
	/** the discard was handed over to the discard ULT, which is running */
	POOL_PREP_JOB_DISCARDING,
	/** succeeded */
	POOL_PREP_JOB_DONE,
	POOL_PREP_JOB_FAILED,
	/** exited after it was canceled */
	POOL_PREP_JOB_CANCELED,
};

struct pool_prep_job {
	/** never used twice, also not after a restart of the engine */
	uint64_t                  ppj_instance;
	/** the attempt it works for */
	struct pool_prep_id       ppj_id;
	struct pool_prep_params   ppj_params;
	/** enum pool_prep_job_phase */
	uint32_t                  ppj_phase;
	/** it must not start another step */
	bool                      ppj_cancel;
	/** "prepared" was replied while its discard goes on: its targets may be UP */
	bool                      ppj_replied;
	/** of POOL_PREP_JOB_FAILED */
	int                       ppj_rc;
	/** a request of its attempt was replied before it exited */
	bool                      ppj_waited;
	/** of POOL_PREP_JOB_FAILED: the error was told, to the attempt ppj_told_id */
	bool                      ppj_told;
	struct pool_prep_id       ppj_told_id;
	uint32_t                  ppj_cleaned_nr;
	uint32_t                  ppj_cleaned_cap;
	/** ppj_cleaned is sorted, and has each record once */
	bool                      ppj_cleaned_sorted;
	struct pool_prep_cleaned *ppj_cleaned;
};

/** Of a pool on a rank, in DRAM. */
struct pool_prep_rank {
	/** the highest attempt which was granted here */
	struct pool_prep_id   ppr_max_id;
	/**
	 * The highest attempt a request was seen of. The leader gave up every older attempt
	 * when it started that one: their requests are refused, and so is a grant which
	 * arrives for one of their jobs.
	 */
	struct pool_prep_id   ppr_seen_id;
	struct pool_prep_job *ppr_job;
	/**
	 * The last job which failed, kept for its error apart from ppr_job, until a newer
	 * attempt may start over or another job is granted. Nothing of what it cleaned is
	 * used.
	 */
	struct pool_prep_job *ppr_failed;
	/** what became of the preparation of each target, see pool_prep_res_get() */
	uint32_t              ppr_res_nr;
	uint32_t              ppr_res_cap;
	struct pool_prep_res *ppr_res;
};

/**
 * What became of the preparation of a target for the round it is reintegrated or extended
 * in, for who writes to the target in that round: a migration. The jobs and what they leave
 * (ppr_job, ppr_failed) are of the last attempt on the rank, which may be for other targets
 * or a later round; this is kept by target, and a job only changes what it began.
 */
enum pool_prep_result {
	/**
	 * Nothing is known: no job was granted for the target in that round, or the engine
	 * was restarted since. Not a success.
	 */
	POOL_PREP_RES_LOST = 0,
	/** the job works, or its discard goes on */
	POOL_PREP_RES_PENDING,
	/** the job succeeded, and its discard was verified */
	POOL_PREP_RES_DONE,
	/** the job succeeded and had nothing to discard */
	POOL_PREP_RES_NOT_NEEDED,
	/** the job failed or was canceled */
	POOL_PREP_RES_FAILED,
};

struct pool_prep_res {
	/** target index on the rank */
	uint32_t prs_idx;
	/** the round: struct pool_prep_tgt::ppt_fseq */
	uint32_t prs_fseq;
	/** the job, see struct pool_prep_job::ppj_instance; later jobs have higher ones */
	uint64_t prs_instance;
	/** enum pool_prep_result */
	uint32_t prs_result;
	/** of POOL_PREP_RES_FAILED */
	int      prs_rc;
	/** the generation of the storage the job worked on, see pool_prep_gen_bind() */
	uint64_t prs_gen;
};

/**
 * A step of a job on a target whose storage is of generation \a now (0: it has none): the
 * first step binds the job to it, every later one finds the same or the job is void. A
 * target whose pool child was restarted or whose storage was replaced since the first step
 * is another target: what the job froze, found and cleaned there is gone or was never there.
 *
 * \return	0, -DER_NO_HDL if the generation changed or there is none.
 */
static inline int
pool_prep_gen_bind(uint64_t *bound, uint64_t now)
{
	if (now == 0)
		return -DER_NO_HDL;
	if (*bound == 0)
		*bound = now;
	return *bound == now ? 0 : -DER_NO_HDL;
}

/** What a target which was prepared for a reintegration knows when work of a rebuild arrives. */
struct pool_prep_old_view {
	/** the preparation was told that no rebuild of the pool went on */
	bool     pov_isolate;
	/** the pool map version of the preparation */
	uint32_t pov_fence_ver;
	/** the leader term of the preparation */
	uint64_t pov_prep_term;
	/** the strict executions its leader had allocated when it screened the preparation */
	uint32_t pov_prep_gen;
	/** the leader term this engine knows from the pool service */
	uint64_t pov_iv_term;
	/** the target is UPIN in a pool map newer than the one of the preparation */
	bool     pov_upin_after;
};

/** The count of a rebuild generation: its high 12 bits are not of the count. */
#define POOL_PREP_GEN_COUNT(gen) ((gen) & 0xfffff)

/**
 * Whether work of a rebuild is old for a target which was prepared, see
 * ds_pool_child_rebuild_old(): of an execution which is over, or of another pool service
 * leader. \a ver is the pool map version of a migration, 0 for a cleanup; \a term and
 * \a gen are looked at for a cleanup only.
 */
static inline bool
pool_prep_work_old(const struct pool_prep_old_view *v, uint32_t ver, uint64_t term, uint32_t gen)
{
	bool old;

	if (!v->pov_isolate || v->pov_upin_after)
		return false;
	if (ver != 0)
		old = ver <= v->pov_fence_ver;
	else
		old = term < v->pov_prep_term || term < v->pov_iv_term ||
		      (term == v->pov_prep_term && POOL_PREP_GEN_COUNT(gen) <= v->pov_prep_gen);
	return old;
}

/**
 * Before the grant of a job is asked: make room for the results of the targets of
 * \a params, so that pool_prep_res_begin() cannot fail. Nothing for a manual discard.
 */
int
pool_prep_res_reserve(struct pool_prep_rank *rank, const struct pool_prep_params *params);

/**
 * Job \a instance was granted and may change its targets: their preparation is pending for
 * the rounds of \a params, whatever was known of them, unless a later job began there.
 */
void
pool_prep_res_begin(struct pool_prep_rank *rank, const struct pool_prep_params *params,
		    uint64_t instance);

/**
 * Job \a instance is over with \a rc; \a discarded if that is the result of its discard.
 * It tells the result of the targets it began and no later job began since: a callback of
 * an old job does not claim a newer round.
 */
void
pool_prep_res_end(struct pool_prep_rank *rank, const struct pool_prep_params *params,
		  uint64_t instance, int rc, bool discarded);

/**
 * Job \a instance worked on target \a idx under the generation \a gen of its storage, to be
 * told before pool_prep_res_end(). Only for what that job began.
 */
void
pool_prep_res_bind(struct pool_prep_rank *rank, uint32_t idx, uint64_t instance, uint64_t gen);

/**
 * What became of the preparation of target \a idx for the round \a fseq, for who works on
 * the storage of generation \a gen. A job which succeeded on another generation, or which
 * is not known to have worked on any, prepared another target: lost.
 *
 * \param[out]	rc	the error of POOL_PREP_RES_FAILED
 */
enum pool_prep_result
pool_prep_res_get(struct pool_prep_rank *rank, uint32_t idx, uint32_t fseq, uint64_t gen, int *rc);

/**
 * What the results \a a and \a b of two targets of a rank mean together, for who has to wait
 * for all of them: a failure or a loss of one is that of the rank, whatever the others are,
 * and is not waited for; else what is pending is; else all succeeded.
 */
static inline enum pool_prep_result
pool_prep_res_merge(enum pool_prep_result a, enum pool_prep_result b)
{
	if (a == POOL_PREP_RES_FAILED || b == POOL_PREP_RES_FAILED)
		return POOL_PREP_RES_FAILED;
	if (a == POOL_PREP_RES_LOST || b == POOL_PREP_RES_LOST)
		return POOL_PREP_RES_LOST;
	if (a == POOL_PREP_RES_PENDING || b == POOL_PREP_RES_PENDING)
		return POOL_PREP_RES_PENDING;
	return a == POOL_PREP_RES_DONE || b == POOL_PREP_RES_DONE ? POOL_PREP_RES_DONE
								  : POOL_PREP_RES_NOT_NEEDED;
}

/**
 * Whether what job \a instance told of the targets of \a params still holds for the storage
 * they have now: \a gens[idx] is the generation of target idx, 0 if it has none. A success
 * on another generation does not: "prepared" must not be replied again for it. What is
 * pending, or was not told by that job, is not judged here.
 */
bool
pool_prep_res_current(struct pool_prep_rank *rank, const struct pool_prep_params *params,
		      uint64_t instance, const uint64_t *gens, uint32_t gen_nr);

/** What to do with a request, see pool_prep_rank_request(). */
enum pool_prep_act {
	/** register a job; a job which had exited was forgotten */
	POOL_PREP_ACT_NEW = 1,
	/** register a job which takes over what the job before cleaned */
	POOL_PREP_ACT_NEW_INHERIT,
	/** the job works for this attempt: wait for it, reply its state and instance */
	POOL_PREP_ACT_WAIT_SAME,
	/** a job of an earlier attempt does the same: wait for it, then ask again */
	POOL_PREP_ACT_WAIT_OLD,
	/** the job was canceled: wait until it exited, then ask again */
	POOL_PREP_ACT_CANCEL_WAIT,
	/** a job which must not be canceled is running: reply "still preparing" */
	POOL_PREP_ACT_PREPARING,
	/** manual discard: an active one does the same, reply "reused" */
	POOL_PREP_ACT_REUSED,
	/** manual discard: refused, something else is running; nothing is canceled */
	POOL_PREP_ACT_BUSY,
	/** the request is of an attempt older than one seen here: reply an error */
	POOL_PREP_ACT_STALE,
	/**
	 * A job which did the same failed: reply its error, pool_prep_rank_failed_rc(), and
	 * do nothing else. The error is told to one attempt: the one of the job if its
	 * request still waited for it; otherwise, as that request replied "still preparing"
	 * and is gone, the first newer attempt which asks for the same. That attempt gets the
	 * same answer whenever it asks again, and only an attempt newer than it starts over.
	 * A request for something else neither gets the error nor uses it up; it is dropped
	 * once another job is granted. The error of a manual discard is only for its own
	 * attempt: the next command does not get it.
	 */
	POOL_PREP_ACT_FAILED,
};

/** Copy \a src, with its targets sorted. -DER_INVAL for a target which is there twice. */
int
pool_prep_params_copy(struct pool_prep_params *dst, const struct pool_prep_params *src);

void
pool_prep_params_fini(struct pool_prep_params *params);

/** Operation, mode, pool map version, targets with their exclusions, and reset_all. */
bool
pool_prep_params_same(const struct pool_prep_params *a, const struct pool_prep_params *b);

void
pool_prep_rank_fini(struct pool_prep_rank *rank);

/**
 * Decide what to do with a request, under the preparation lock of the pool. To be asked
 * again after any wait without the lock.
 *
 * \param[in]	params		of the request, targets sorted (pool_prep_params_copy())
 * \param[out]	skip_quiesce	the manual discard which is running shall skip its wait
 */
enum pool_prep_act
pool_prep_rank_request(struct pool_prep_rank *rank, const struct pool_prep_id *id,
		       const struct pool_prep_params *params, bool *skip_quiesce);

/**
 * The error to reply after pool_prep_rank_request() returned POOL_PREP_ACT_FAILED. To be
 * read under the same lock: the next request may drop it.
 */
static inline int
pool_prep_rank_failed_rc(struct pool_prep_rank *rank)
{
	D_ASSERT(rank->ppr_failed != NULL);
	return rank->ppr_failed->ppj_rc;
}

/**
 * Register the job of a request for which pool_prep_rank_request() returned
 * POOL_PREP_ACT_NEW or POOL_PREP_ACT_NEW_INHERIT (\a inherit), before the grant is asked.
 */
int
pool_prep_job_register(struct pool_prep_rank *rank, const struct pool_prep_id *id,
		       const struct pool_prep_params *params, uint64_t instance, bool inherit,
		       struct pool_prep_job **jobp);

/**
 * The leader answered the request for the grant of job \a instance.
 *
 * \return	0: the job may work. Otherwise it is not registered anymore and must not
 *		change anything: -DER_NO_PERM if not granted; -DER_STALE if the grant is
 *		late, the job was canceled or a request of a newer attempt was seen meanwhile.
 */
int
pool_prep_job_granted(struct pool_prep_rank *rank, uint64_t instance, bool granted);

/** To be checked by the job before each of its steps. */
static inline bool
pool_prep_job_canceled(struct pool_prep_job *job)
{
	return job->ppj_cancel;
}

/** The job handed its discard over to the discard ULT. */
void
pool_prep_job_discarding(struct pool_prep_job *job);

/** The job exited with \a rc. */
void
pool_prep_job_exit(struct pool_prep_job *job, int rc);

static inline bool
pool_prep_job_running(struct pool_prep_job *job)
{
	return job->ppj_phase == POOL_PREP_JOB_WAIT_GRANT ||
	       job->ppj_phase == POOL_PREP_JOB_WORKING ||
	       job->ppj_phase == POOL_PREP_JOB_DISCARDING;
}

/**
 * Whether a preparation with \a params discards a container which is on one of its targets,
 * is a container of the pool, and has the global stable epoch \a stable_epoch there. What
 * the job before it cleaned for the same preparation is not discarded again, see
 * pool_prep_cleaned_has().
 */
bool
pool_prep_discards(const struct pool_prep_params *params, uint64_t stable_epoch);

/** Record that the job cleaned \a cont on target \a tgt, which is one of its targets. */
int
pool_prep_cleaned_add(struct pool_prep_job *job, uint32_t tgt, const uuid_t cont, uint64_t gen);

/** Whether \a cont on target \a tgt was cleaned for the preparation of this job. */
bool
pool_prep_cleaned_has(struct pool_prep_job *job, uint32_t tgt, const uuid_t cont, uint64_t gen);

/** What a request replies. */
enum pool_prep_reply {
	POOL_PREP_REPLY_READY = 1,
	POOL_PREP_REPLY_PREPARING,
};

/**
 * Whether a request of attempt \a id would be replied "still preparing" now: its job has
 * neither exited nor reached what its request replies "prepared" for. For a request to
 * decide whether to wait; it changes nothing.
 */
bool
pool_prep_reply_pending(struct pool_prep_rank *rank, const struct pool_prep_id *id);

/**
 * The reply of a request of attempt \a id, from the state of the job.
 *
 * \param[out]	reply		enum pool_prep_reply if 0 is returned
 * \param[out]	instance	of the job
 *
 * \return	0; -DER_STALE if no job works for this attempt; -DER_OP_CANCELED; or the
 *		error the job failed with.
 */
int
pool_prep_job_reply(struct pool_prep_rank *rank, const struct pool_prep_id *id,
		    enum pool_prep_reply *reply, uint64_t *instance);

/*
 * How a preparation job goes through its steps. These decide, the job does: see
 * srv_prep_tgt.c and srv_prep_freeze.c for what the callbacks are.
 */

/**
 * What a step tells if its target is not done, as bits: the steps of the targets are run
 * together, and may tell both.
 */
/** something has to be waited for, then the step is run again */
#define PREP_STEP_BLOCKED 1
/** the step did a bounded part of its work, and is run again without waiting */
#define PREP_STEP_MORE    2

/** What step c does with a container of a target. */
enum pool_prep_settle_kind {
	/** not on the target: no DTX */
	POOL_PREP_SETTLE_NONE,
	/** kept: nothing of before the fence modifies it anymore */
	POOL_PREP_SETTLE_KEEP,
	/** discarded or destroyed: nothing of before the fence is left */
	POOL_PREP_SETTLE_DELETE,
};

struct pool_prep_settle_ops {
	enum pool_prep_settle_kind (*so_kind)(void *arg, uint32_t cont);
	/** 1 if a DTX of before the fence is still modifying the container, 0, or < 0 */
	int (*so_modifying)(void *arg, uint32_t cont);
	/**
	 * Resolve a bounded number of the DTXs of before the fence: 0 if none is left,
	 * -DER_AGAIN if there are more, -DER_BUSY if one has to be waited for, or another
	 * error.
	 */
	int (*so_resolve)(void *arg, uint32_t cont);
};

/**
 * One pass of step c over the \a nr containers of a target, from \a pos on, with at most
 * \a batches calls of so_resolve.
 *
 * \a pos is where the next pass goes on: the containers before it are settled, and stay so
 * under the fence. It is \a nr once the target is done, and the passes after that find
 * nothing to do: a target which is done does not start over because another one is not.
 *
 * \return	0 if the target is done; PREP_STEP_BLOCKED; PREP_STEP_MORE; or an error.
 */
int
pool_prep_settle_pass(const struct pool_prep_settle_ops *ops, void *arg, uint32_t nr, uint32_t *pos,
		      int batches);

/**
 * After a pass of a step over the targets which returned \a step_rc (PREP_STEP_* bits) and
 * took \a elapsed_ms with what the job did after it: only the time during which something
 * was blocked is added to \a waited_ms, work which goes on is not a wait.
 *
 * \return	whether the job sleeps before the next pass, rather than only yield
 */
bool
pool_prep_wait_sleeps(int step_rc);
void
pool_prep_wait_charge(uint64_t *waited_ms, int step_rc, uint64_t elapsed_ms);

struct pool_prep_plan_ops {
	/** b: survey the targets and decide; 0 or an error */
	int (*po_plan)(void *arg);
	/** c: settle the DTXs for the plan; 0 or an error */
	int (*po_settle)(void *arg);
	/**
	 * d: recover the containers by the plan; 0, an error, or 1 if the targets do not
	 * have the containers of the plan anymore
	 */
	int (*po_recover)(void *arg);
};

/**
 * b to d of a job: plan, settle and recover, again from b as long as po_recover returns 1,
 * \a rounds times at most.
 *
 * \param[out]	planned		times the job planned
 *
 * \return	0; -DER_AGAIN if the containers still changed in the last round; or the
 *		error of a step.
 */
int
pool_prep_plan_rounds(const struct pool_prep_plan_ops *ops, void *arg, int rounds, int *planned);

/** What the leader makes of the replies of the ranks of an attempt. */
struct pool_prep_replies {
	/** error replied by a rank */
	int  pps_rank_rc;
	/** why a rank did not reply */
	int  pps_req_rc;
	/** a rank still prepares */
	bool pps_preparing;
};

/**
 * Of two errors keep the one which is not retryable, whatever their order; of two of the same
 * kind, the first.
 */
void
pool_prep_merge_rc(int *rc, int rc1);

/**
 * Add the reply of a rank: \a replied or not, with \a rc, \a preparing if it replied that
 * it still prepares. A rank whose job ended for something to be waited for
 * (-DER_REINT_PREPARING) still prepares as well: it did not fail.
 *
 * \return	whether the rank failed
 */
bool
pool_prep_replies_add(struct pool_prep_replies *replies, bool replied, int rc, bool preparing);

/**
 * \return	0 if every rank is prepared; the error of a rank; or why a rank did not
 *		reply; or -DER_REINT_PREPARING if none of these and some still prepare.
 */
int
pool_prep_replies_rc(const struct pool_prep_replies *replies);

/** A rank of a batch of events which came alive, and its incarnation by the event (0: none). */
struct pool_alive_rank {
	d_rank_t par_rank;
	uint64_t par_incarnation;
};

/** What pool_alive_batch() does with the ranks of a batch of events which came alive. */
struct pool_alive_ops {
	/** the rank came alive, with this incarnation: a rebuild which waits for it is looked at */
	void (*pao_alive)(void *arg, d_rank_t rank, uint64_t incarnation);
	/** the rank is up in the pool map */
	bool (*pao_is_up)(void *arg, d_rank_t rank);
	/** ask for the pool map to be distributed */
	void (*pao_dist)(void *arg);
};

/**
 * The \a nr ranks of one batch of events which came alive. Every one of them is passed on,
 * whatever was done for the ones before it: a rebuild may wait for any of them. The pool map
 * is asked to be distributed once for the batch, if a rank of it is up in the map and may
 * have restarted without a copy.
 */
static inline void
pool_alive_batch(const struct pool_alive_ops *ops, void *arg, const struct pool_alive_rank *ranks,
		 uint32_t nr)
{
	bool     dist = false;
	uint32_t i;

	for (i = 0; i < nr; i++) {
		ops->pao_alive(arg, ranks[i].par_rank, ranks[i].par_incarnation);
		if (!dist && ops->pao_is_up(arg, ranks[i].par_rank)) {
			ops->pao_dist(arg);
			dist = true;
		}
	}
}

#endif /* __POOL_SRV_PREP_H__ */
