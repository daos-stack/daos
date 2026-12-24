/**
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
/**
 * ds_pool: Incremental Reintegration Windows
 *
 * The pool service records from which stable state of the pool targets were excluded, to
 * tell whether a reintegration may keep the data which is on the targets. Nothing in here
 * accesses RDB or the engine: the functions work on pool maps and on the value of
 * ds_pool_prop_incr_reint_win.
 */

#ifndef __POOL_SRV_INCR_WIN_H__
#define __POOL_SRV_INCR_WIN_H__

#include <daos/pool_map.h>

/*
 * Value of ds_pool_prop_incr_reint_win: struct pool_incr_win_stack, followed by
 *   struct pool_incr_win       wins[iws_win_nr]	oldest first, the last is the top
 *   uint32_t                   tgts[iws_tgt_nr]	members by window, in the same order
 *   struct pool_incr_reint_tgt reint[iws_reint_nr]	the batch being reintegrated
 */

/** A window: the targets excluded from one stable state of the pool, its baseline. */
struct pool_incr_win {
	/** pool map version after the exclusion which opened the window */
	uint32_t iw_open_ver;
	/** number of members */
	uint32_t iw_tgt_nr;
};

/** State of a target of the batch being reintegrated, pool_incr_reint_tgt::irt_state. */
enum {
	/** being reintegrated */
	IRT_UP = 1,
	/** became UPIN */
	IRT_DONE = 2,
	/** reverted by its rebuild */
	IRT_REVERTED = 3,
	/** excluded again while being reintegrated */
	IRT_EXCLUDED = 4,
};

/** A target of the batch being reintegrated. */
struct pool_incr_reint_tgt {
	uint32_t irt_id;
	/** co_in_ver of this reintegration */
	uint32_t irt_in_ver;
	/** IRT_* */
	uint32_t irt_state;
	uint32_t irt_pad;
};

#define POOL_INCR_WIN_LAYOUT 1

enum {
	/** the baseline of the oldest window is a healthy pool: all the targets UPIN */
	IWS_F_BASE_HEALTHY = (1 << 0),
	/** the batch being reintegrated keeps its data; it was prepared in full otherwise */
	IWS_F_REINT_INCR = (1 << 1),
	/** the batch being reintegrated is no longer allowed to complete */
	IWS_F_REINT_INVALID = (1 << 2),
};

struct pool_incr_win_stack {
	/** POOL_INCR_WIN_LAYOUT */
	uint32_t iws_layout;
	/** pool map version this value was written with */
	uint32_t iws_map_ver;
	uint32_t iws_win_nr;
	/** IWS_F_* */
	uint32_t iws_flags;
	/** members of all the windows */
	uint32_t iws_tgt_nr;
	/** the number of windows, from the top, which the batch being reintegrated covers */
	uint32_t iws_reint_win_nr;
	/** targets of the batch being reintegrated, 0 if there is none */
	uint32_t iws_reint_nr;
	uint32_t iws_pad;
};

/** Number of windows a pool keeps: DAOS_POOL_INCR_REINT_WIN_MAX. */
#define POOL_INCR_WIN_MAX_ENV     "DAOS_POOL_INCR_REINT_WIN_MAX"
#define POOL_INCR_WIN_MAX_DEFAULT 4
#define POOL_INCR_WIN_MAX_LIMIT   16

/** The value above, in memory. */
struct pool_incr_stack {
	uint32_t                    pis_map_ver;
	uint32_t                    pis_flags;
	uint32_t                    pis_win_nr;
	struct pool_incr_win        pis_wins[POOL_INCR_WIN_MAX_LIMIT];
	uint32_t                    pis_tgt_nr;
	uint32_t                   *pis_tgts;
	uint32_t                    pis_reint_win_nr;
	uint32_t                    pis_reint_nr;
	struct pool_incr_reint_tgt *pis_reint;
};

/**
 * Why a reintegration is incremental or not. The values are those reported to the control
 * plane (Mgmt__PoolReintRankInfo__Reason): only append.
 */
enum pool_incr_reason {
	POOL_INCR_NONE = 0,
	/** it can be incremental */
	POOL_INCR_SATISFIED = 1,
	POOL_INCR_NO_WINDOW = 2,
	/** some of the members of the top window: adding the other ones satisfies */
	POOL_INCR_NOT_TOP_WINDOW = 3,
	/** whole windows, but not all of them, or the baseline is not a healthy pool */
	POOL_INCR_ALIGNED_NOT_ALL   = 4,
	POOL_INCR_NOT_ALIGNED       = 5,
	POOL_INCR_RECORD_UNREADABLE = 6,
	/** the configuration of the pool is not one incremental is supported for */
	POOL_INCR_POOL_CONFIG       = 7,
	POOL_INCR_POOL_NOT_UPGRADED = 8,
};

/** What of the pool, besides its map and its windows, decides on incremental. */
struct pool_incr_cfg {
	/** the global version of the pool has the windows */
	bool     pic_upgraded;
	/** placement is the jump map */
	bool     pic_jump_map;
	/** object layout version of the pool */
	uint32_t pic_obj_ver;
};

/** Result of pool_incr_eval(). */
struct pool_incr_eval {
	/** the reintegration can be incremental */
	bool      pie_incr;
	/** enum pool_incr_reason */
	uint32_t  pie_reason;
	/** the targets are all the members of this number of windows from the top, or 0 */
	uint32_t  pie_win_nr;
	/** if not incremental: it would be with these targets in addition; may be none */
	uint32_t  pie_add_nr;
	uint32_t *pie_add;
};

/** The target states of a pool map, taken before the map is changed. */
struct pool_incr_snap_tgt {
	uint32_t ist_id;
	uint32_t ist_status;
	uint32_t ist_in_ver;
	/** UP by a reintegration rather than by an extension */
	bool     ist_reint;
};

/** The state of a domain of a pool map, taken before the map is changed. */
struct pool_incr_snap_dom {
	uint32_t isd_type;
	uint32_t isd_id;
	uint32_t isd_status;
};

struct pool_incr_snap {
	uint32_t                   isn_map_ver;
	/** nothing is DOWN, DRAIN or UP, and the caller knows of no rebuild or upgrade */
	bool                       isn_stable;
	/** stable, and all the targets are UPIN */
	bool                       isn_healthy;
	uint32_t                   isn_tgt_nr;
	/** by target ID */
	struct pool_incr_snap_tgt *isn_tgts;
	uint32_t                   isn_dom_nr;
	/** by type and ID, without the root */
	struct pool_incr_snap_dom *isn_doms;
};

/** What to do with the value after a change of the pool map. */
enum pool_incr_action {
	/** leave the value as it is, or absent */
	POOL_INCR_KEEP = 0,
	/** write the new value */
	POOL_INCR_WRITE = 1,
	/** delete the value */
	POOL_INCR_DELETE = 2,
};

void
pool_incr_stack_free(struct pool_incr_stack *stack);

/**
 * The value is checked for what the code which writes it never produces: sizes and counts
 * which do not agree, a target which is a member twice, a batch which is left with no target
 * being reintegrated, a batch which keeps its data with a target that is not in the windows
 * the batch covers. A value which was changed into another consistent one is not detected:
 * there is no checksum.
 *
 * \return	0, -DER_NOTSUPPORTED for a layout which is not known, -DER_INVAL for a value
 *		which is not consistent, -DER_NOMEM.
 */
int
pool_incr_stack_decode(const void *buf, size_t len, struct pool_incr_stack **stackp);

/** \a bufp is NULL and \a lenp 0 if there is neither a window nor a batch: no value. */
int
pool_incr_stack_encode(struct pool_incr_stack *stack, void **bufp, size_t *lenp);

/** Whether the value is the one of this pool map, see the read rules of the design. */
bool
pool_incr_stack_valid(struct pool_incr_stack *stack, struct pool_map *map);

/**
 * Decode the value and check it against the pool map.
 *
 * \param[in]	buf	the value, NULL if there is none
 * \param[out]	stackp	NULL if there is no value
 *
 * \return	0; -DER_NOMEM; another error if the value cannot be used: "unreadable".
 */
int
pool_incr_stack_load(const void *buf, size_t len, struct pool_map *map,
		     struct pool_incr_stack **stackp);

/** Whether the configuration of the pool is one incremental reintegration supports. */
bool
pool_incr_cfg_supported(struct pool_map *map, const struct pool_incr_cfg *cfg);

/**
 * Evaluate whether the reintegration of \a tgts can be incremental. No side effect.
 *
 * \param[in]	map		current pool map
 * \param[in]	stack		the windows, NULL if there is no value
 * \param[in]	unreadable	the value is there and cannot be used
 * \param[in]	tgts		IDs of the targets to reintegrate, DOWN or DOWNOUT
 * \param[out]	eval		result, to be released with pool_incr_eval_fini()
 */
int
pool_incr_eval(struct pool_map *map, struct pool_incr_stack *stack, bool unreadable,
	       const struct pool_incr_cfg *cfg, const uint32_t *tgts, uint32_t tgt_nr,
	       struct pool_incr_eval *eval);

void
pool_incr_eval_fini(struct pool_incr_eval *eval);

/**
 * \param[in]	busy	a rebuild task, of any kind, is queued or running, or the layout of
 *			the pool is being upgraded
 */
int
pool_incr_snap_create(struct pool_map *map, bool busy, struct pool_incr_snap **snapp);

void
pool_incr_snap_free(struct pool_incr_snap *snap);

/**
 * The value after a change of the pool map, to be written in the transaction of the change.
 *
 * \param[in]	old		the value before the change, NULL if there is none
 * \param[in]	before		of the pool map before the change
 * \param[in]	after		the pool map after the change
 * \param[in]	opc		enum map_update_opc
 * \param[in]	eval		for MAP_REINT: pool_incr_eval() in this transaction; NULL for
 *				a reintegration which is prepared in full without it
 * \param[in]	win_max		the number of windows to keep
 * \param[out]	action		what to do with the value
 * \param[out]	newp		the new value if \a action is POOL_INCR_WRITE: D_FREE()
 */
int
pool_incr_map_update(const void *old, size_t old_len, const struct pool_incr_snap *before,
		     struct pool_map *after, int opc, const struct pool_incr_eval *eval,
		     uint32_t win_max, enum pool_incr_action *action, void **newp,
		     size_t *new_lenp);

/**
 * Whether a reintegration of \a tgts may start in a pool whose reintegration mode is
 * incremental: not while any target of the pool is UP, being reintegrated or extended, if
 * the request has a target which is still excluded. The targets which come back together
 * decide which layout the pool goes back to; one more of them changes it for those which
 * are being migrated already.
 *
 * \return	0, or -DER_BUSY.
 */
int
pool_incr_reint_admit(struct pool_map *map, const uint32_t *tgts, uint32_t tgt_nr);

/**
 * Whether the reintegration mode of the pool may change from \a cur to \a new_mode
 * (DAOS_REINT_MODE_*; \a cur may be a value which is none of them, if it is not known):
 * neither away from incremental nor to incremental while any target of the pool is UP.
 *
 * \return	0, or -DER_BUSY.
 */
int
pool_incr_mode_admit(struct pool_map *map, uint32_t cur, uint32_t new_mode);

/** The proof of a target which is UP by a reintegration. */
enum pool_incr_proof {
	/** none which is valid: it must not complete */
	POOL_INCR_PROOF_NONE = 0,
	/** it may use the stable epochs of its containers */
	POOL_INCR_PROOF_INCR = 1,
	/** it was prepared in full: the stable epochs of its containers are zero */
	POOL_INCR_PROOF_FULL = 2,
};

/**
 * A batch which is marked as invalid gives no proof, also if it was prepared in full: the
 * mark is checked before anything else of the record.
 *
 * \param[in]	stack	from pool_incr_stack_load(): NULL if there is none or if it is
 *			unreadable
 */
enum pool_incr_proof
pool_incr_proof_get(struct pool_incr_stack *stack, uint32_t tgt_id, uint32_t in_ver);

#endif /* __POOL_SRV_INCR_WIN_H__ */
