/**
 * (C) Copyright 2021-2024 Intel Corporation.
 * (C) Copyright 2025 Google LLC
 * (C) Copyright 2025-2026 Hewlett Packard Enterprise Development LP
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 */
#include <daos/pool_map.h>
#include "rpc.h"

#define DF_MAP                 DF_UUID ": map=%p"
#define DP_MAP(pool_uuid, map) DP_UUID(pool_uuid), map

static void
update_tgt_up_to_upin(uuid_t pool_uuid, struct pool_map *map, struct pool_target *target,
		      bool print_changes, uint32_t *version)
{
	D_DEBUG(DB_MD, DF_MAP ": change " DF_TARGET " to UPIN\n", DP_MAP(pool_uuid, map),
		DP_TARGET(target));
	target->ta_comp.co_flags = PO_COMPF_IN_VER_UP;
	/*
	 * Do not refresh co_in_ver, keep it as the map version when the target became UP, that
	 * is when the target started to serve I/O. DTX logic depends on that to check whether
	 * the target (re-)joined the system after some DTX or not, see pool_comp_joined_after().
	 */
	++(*version);
	target->ta_comp.co_status = PO_COMP_ST_UPIN;
	if (print_changes)
		D_PRINT(DF_MAP ": " DF_TARGET " is reintegrated.\n", DP_MAP(pool_uuid, map),
			DP_TARGET(target));
	D_INFO(DF_MAP ": " DF_TARGET " is reintegrated.\n", DP_MAP(pool_uuid, map),
	       DP_TARGET(target));
}

static void
update_tgt_down_drain_to_downout(uuid_t pool_uuid, struct pool_map *map, struct pool_target *target,
				 bool print_changes, uint32_t *version)
{
	if (target->ta_comp.co_status == PO_COMP_ST_DOWN)
		target->ta_comp.co_flags = PO_COMPF_DOWN2OUT;

	D_DEBUG(DB_MD, DF_MAP ": change " DF_TARGET " to DOWNOUT %p fseq %u\n",
		DP_MAP(pool_uuid, map), DP_TARGET(target), map, target->ta_comp.co_fseq);
	target->ta_comp.co_status = PO_COMP_ST_DOWNOUT;
	target->ta_comp.co_out_ver = ++(*version);

	if (print_changes)
		D_PRINT(DF_MAP ": " DF_TARGET " is excluded\n", DP_MAP(pool_uuid, map),
			DP_TARGET(target));
	D_INFO(DF_MAP ": " DF_TARGET " is excluded\n", DP_MAP(pool_uuid, map), DP_TARGET(target));
}

/*
 * Updates a single target by the operation given in opc
 * If something changed, *version is incremented
 *
 * 1: if the target status is updated successfully.
 * 0: if there's nothing to do.
 * < 0: failure happened.
 */
static int
update_one_tgt(uuid_t pool_uuid, struct pool_map *map, struct pool_target *target, int opc,
	       uint32_t *version, bool print_changes)
{
	int rc = 0;

	D_ASSERTF(target->ta_comp.co_status == PO_COMP_ST_UP ||
		  target->ta_comp.co_status == PO_COMP_ST_NEW ||
		  target->ta_comp.co_status == PO_COMP_ST_UPIN ||
		  target->ta_comp.co_status == PO_COMP_ST_DOWN ||
		  target->ta_comp.co_status == PO_COMP_ST_DRAIN ||
		  target->ta_comp.co_status == PO_COMP_ST_DOWNOUT,
		  "%u\n", target->ta_comp.co_status);

	switch (opc) {
	case MAP_EXCLUDE:
		switch (target->ta_comp.co_status) {
		case PO_COMP_ST_DOWN:
		case PO_COMP_ST_DOWNOUT:
		case PO_COMP_ST_DRAIN:
			/* Nothing to do, already excluded */
			D_INFO(DF_MAP ": Skip exclude down " DF_TARGET "\n", DP_MAP(pool_uuid, map),
			       DP_TARGET(target));
			break;
		case PO_COMP_ST_UP:
		case PO_COMP_ST_UPIN:
			D_DEBUG(DB_MD, DF_MAP ": change " DF_TARGET " to DOWN\n",
				DP_MAP(pool_uuid, map), DP_TARGET(target));
			target->ta_comp.co_status = PO_COMP_ST_DOWN;
			target->ta_comp.co_fseq = ++(*version);
			if (print_changes)
				D_PRINT(DF_MAP ": " DF_TARGET " is down.\n", DP_MAP(pool_uuid, map),
					DP_TARGET(target));
			D_INFO(DF_MAP ": " DF_TARGET " is down.\n", DP_MAP(pool_uuid, map),
			       DP_TARGET(target));
			rc = 1;
			break;
		case PO_COMP_ST_NEW:
			/*
			 * TODO: Add some handling for what happens when
			 * addition fails. Probably need to remove these
			 * targets from the pool map, rather than setting them
			 * to a different state
			 */
			return -DER_NOSYS;
		}
		break;
	case MAP_DRAIN:
		switch (target->ta_comp.co_status) {
		case PO_COMP_ST_DOWN:
		case PO_COMP_ST_DRAIN:
		case PO_COMP_ST_DOWNOUT:
			/* Nothing to do, already excluded / draining */
			D_INFO(DF_MAP ": Skip drain down " DF_TARGET "\n", DP_MAP(pool_uuid, map),
			       DP_TARGET(target));
			break;
		case PO_COMP_ST_NEW:
			D_ERROR(DF_MAP ": Can't drain new " DF_TARGET "\n", DP_MAP(pool_uuid, map),
				DP_TARGET(target));
			return -DER_BUSY;
		case PO_COMP_ST_UP:
			D_ERROR(DF_MAP ": Can't drain reint " DF_TARGET "\n",
				DP_MAP(pool_uuid, map), DP_TARGET(target));
			return -DER_BUSY;
		case PO_COMP_ST_UPIN:
			D_DEBUG(DB_MD, DF_MAP ": change " DF_TARGET " to DRAIN\n",
				DP_MAP(pool_uuid, map), DP_TARGET(target));
			target->ta_comp.co_status = PO_COMP_ST_DRAIN;
			target->ta_comp.co_fseq = ++(*version);
			if (print_changes)
				D_PRINT(DF_MAP ": " DF_TARGET " is draining.\n",
					DP_MAP(pool_uuid, map), DP_TARGET(target));
			D_INFO(DF_MAP ": " DF_TARGET " is draining.\n", DP_MAP(pool_uuid, map),
			       DP_TARGET(target));
			rc = 1;
			break;
		}
		break;
	case MAP_REINT:
		switch (target->ta_comp.co_status) {
		case PO_COMP_ST_NEW:
			/* Nothing to do, already added */
			D_INFO(DF_MAP ": Can't reint new " DF_TARGET "\n", DP_MAP(pool_uuid, map),
			       DP_TARGET(target));
			return -DER_BUSY;
		case PO_COMP_ST_UP:
		case PO_COMP_ST_UPIN:
			/* Nothing to do, already added */
			D_INFO(DF_MAP ": Skip reint up " DF_TARGET "\n", DP_MAP(pool_uuid, map),
			       DP_TARGET(target));
			break;
		case PO_COMP_ST_DRAIN:
			D_ERROR(DF_MAP ": Can't reint rebuilding " DF_TARGET "\n",
				DP_MAP(pool_uuid, map), DP_TARGET(target));
			return -DER_BUSY;
		case PO_COMP_ST_DOWN:
			target->ta_comp.co_flags |= PO_COMPF_DOWN2UP;
		case PO_COMP_ST_DOWNOUT:
			D_DEBUG(DB_MD, DF_MAP ": change " DF_TARGET " to UP\n",
				DP_MAP(pool_uuid, map), DP_TARGET(target));
			target->ta_comp.co_status = PO_COMP_ST_UP;
			target->ta_comp.co_in_ver = ++(*version);
			if (print_changes)
				D_PRINT(DF_MAP ": " DF_TARGET " start reintegration.\n",
					DP_MAP(pool_uuid, map), DP_TARGET(target));
			D_INFO(DF_MAP ": " DF_TARGET " start reintegration.\n",
			       DP_MAP(pool_uuid, map), DP_TARGET(target));
			rc = 1;
			break;
		}
		break;
	case MAP_EXTEND:
		switch (target->ta_comp.co_status) {
		case PO_COMP_ST_NEW:
			target->ta_comp.co_status = PO_COMP_ST_UP;
			target->ta_comp.co_in_ver = ++(*version);
			D_DEBUG(DB_MD, DF_MAP ": change " DF_TARGET " to UP\n",
				DP_MAP(pool_uuid, map), DP_TARGET(target));
			if (print_changes)
				D_PRINT(DF_MAP ": " DF_TARGET " is being extended.\n",
					DP_MAP(pool_uuid, map), DP_TARGET(target));
			D_INFO(DF_MAP ": " DF_TARGET " is being extended.\n",
			       DP_MAP(pool_uuid, map), DP_TARGET(target));
			rc = 1;
			break;
		case PO_COMP_ST_UP:
		case PO_COMP_ST_UPIN:
			/* Nothing to do, already added */
			D_INFO(DF_MAP ": Skip extend " DF_TARGET "\n", DP_MAP(pool_uuid, map),
			       DP_TARGET(target));
			break;
		case PO_COMP_ST_DOWN:
		case PO_COMP_ST_DRAIN:
		case PO_COMP_ST_DOWNOUT:
			D_ERROR(DF_MAP ": Can't extend " DF_TARGET "\n", DP_MAP(pool_uuid, map),
				DP_TARGET(target));
			return -DER_BUSY;
		}
		break;
	case MAP_ADD_IN:
		switch (target->ta_comp.co_status) {
		case PO_COMP_ST_UPIN:
		case PO_COMP_ST_DOWNOUT:
		case PO_COMP_ST_DOWN:
		case PO_COMP_ST_DRAIN:
		case PO_COMP_ST_NEW:
			/* Nothing to do */
			D_INFO(DF_MAP ": Skip ADD_IN " DF_TARGET "\n", DP_MAP(pool_uuid, map),
			       DP_TARGET(target));
			break;
		case PO_COMP_ST_UP:
			update_tgt_up_to_upin(pool_uuid, map, target, print_changes, version);
			rc = 1;
			break;
		}
		break;
	case MAP_EXCLUDE_OUT:
		switch (target->ta_comp.co_status) {
		case PO_COMP_ST_UPIN:
		case PO_COMP_ST_DOWNOUT:
		case PO_COMP_ST_NEW:
		case PO_COMP_ST_UP:
			/* Nothing to do */
			D_INFO(DF_MAP ": Skip EXCLUDE_OUT " DF_TARGET "\n", DP_MAP(pool_uuid, map),
			       DP_TARGET(target));
			break;
		case PO_COMP_ST_DOWN:
		case PO_COMP_ST_DRAIN:
			update_tgt_down_drain_to_downout(pool_uuid, map, target, print_changes,
							 version);
			rc = 1;
			break;
		}
		break;
	case MAP_FINISH_REBUILD:
		switch (target->ta_comp.co_status) {
		case PO_COMP_ST_UPIN:
		case PO_COMP_ST_DOWNOUT:
		case PO_COMP_ST_NEW:
			/* Nothing to do */
			D_INFO(DF_MAP ": Skip FINISH_REBUILD " DF_TARGET "\n",
			       DP_MAP(pool_uuid, map), DP_TARGET(target));
			break;
		case PO_COMP_ST_DOWN:
		case PO_COMP_ST_DRAIN:
			update_tgt_down_drain_to_downout(pool_uuid, map, target, print_changes,
							 version);
			rc = 1;
			break;
		case PO_COMP_ST_UP:
			update_tgt_up_to_upin(pool_uuid, map, target, print_changes, version);
			rc = 1;
			break;
		}
		break;
	case MAP_REVERT_REBUILD:
		switch (target->ta_comp.co_status) {
		case PO_COMP_ST_UPIN:
		case PO_COMP_ST_DOWNOUT:
		case PO_COMP_ST_DOWN:
		case PO_COMP_ST_NEW:
			/* Nothing to do. DOWN can not be revert. */
			D_INFO(DF_MAP ": Skip REVERT_REBUILD " DF_TARGET "\n",
			       DP_MAP(pool_uuid, map), DP_TARGET(target));
			break;
		case PO_COMP_ST_DRAIN: /* revert DRAIN to UPIN */
			target->ta_comp.co_status = PO_COMP_ST_UPIN;
			target->ta_comp.co_fseq = 0;
			++(*version);
			rc = 1;
			break;
		case PO_COMP_ST_UP:
			/*
			 * A UP target can come from three prior states, distinguished by the
			 * relationship between co_fseq and co_ver (never touched by MAP_REINT
			 * or MAP_EXTEND, so this is stable):
			 *
			 *   co_fseq <  co_ver : fresh MAP_EXTEND (NEW->UP). fseq was
			 *                       initialized to 1 in gen_pool_buf() and co_ver
			 *                       is the extend map version, which is > 1.
			 *                       Revert to NEW.
			 *   co_fseq == co_ver : baseline creation-DOWNOUT reintegration
			 *                       (see pool_comp_is_creation_downout()).
			 *                       Revert to DOWNOUT, preserving the invariant
			 *                       (do not touch co_out_ver).
			 *   co_fseq >  co_ver : real UPIN->DOWN/DRAIN->DOWNOUT->UP or
			 *                       UPIN->DOWN->UP (DOWN2UP). MAP_EXCLUDE bumped
			 *                       co_fseq strictly above co_ver. Revert to
			 *                       DOWN if DOWN2UP flag is set, otherwise
			 *                       DOWNOUT.
			 *
			 * Do NOT rely on co_in_ver here: both MAP_EXTEND and MAP_REINT bump
			 * it on the UP transition, so it cannot distinguish these cases.
			 */
			if (target->ta_comp.co_fseq < target->ta_comp.co_ver) {
				D_DEBUG(DB_MD, DF_MAP ": change " DF_TARGET " to NEW\n",
					DP_MAP(pool_uuid, map), DP_TARGET(target));
				target->ta_comp.co_status = PO_COMP_ST_NEW;
				target->ta_comp.co_in_ver = 0;
				++(*version);
			} else if (target->ta_comp.co_fseq == target->ta_comp.co_ver) {
				D_DEBUG(DB_MD,
					DF_MAP ": revert baseline reint " DF_TARGET " to DOWNOUT\n",
					DP_MAP(pool_uuid, map), DP_TARGET(target));
				target->ta_comp.co_status = PO_COMP_ST_DOWNOUT;
				/*
				 * Restore co_in_ver == co_ver == co_fseq to keep every baseline
				 * invariant intact so subsequent reint attempts behave the same
				 * as the very first attempt.
				 */
				target->ta_comp.co_in_ver = target->ta_comp.co_ver;
				++(*version);
			} else {
				if (target->ta_comp.co_flags & PO_COMPF_DOWN2UP) {
					D_DEBUG(DB_MD,
						DF_MAP ": change " DF_TARGET " to DOWN fseq %u\n",
						DP_MAP(pool_uuid, map), DP_TARGET(target),
						target->ta_comp.co_fseq);
					target->ta_comp.co_status = PO_COMP_ST_DOWN;
				} else {
					D_DEBUG(DB_MD,
						DF_MAP ": change " DF_TARGET
						" to DOWNOUT fseq %u\n",
						DP_MAP(pool_uuid, map), DP_TARGET(target),
						target->ta_comp.co_fseq);
					target->ta_comp.co_status = PO_COMP_ST_DOWNOUT;
				}
				target->ta_comp.co_out_ver = ++(*version);
			}
			if (print_changes)
				D_PRINT(DF_MAP ": " DF_TARGET " is reverted.\n",
					DP_MAP(pool_uuid, map), DP_TARGET(target));
			D_INFO(DF_MAP ": " DF_TARGET " is reverted.\n", DP_MAP(pool_uuid, map),
			       DP_TARGET(target));
			rc = 1;
			break;
		}
		break;
	default:
		D_ERROR(DF_MAP ": Invalid pool target operation: %d\n", DP_MAP(pool_uuid, map),
			opc);
		D_ASSERT(0);
	}

	return rc;
}

static void
update_one_dom(struct pool_map *map, struct pool_domain *dom, struct pool_target *tgt,
	       int opc, bool exclude_rank, uint32_t *version)
{
	bool updated = false;

	switch(opc) {
	case MAP_REINT:
		if (dom->do_comp.co_status == PO_COMP_ST_DOWNOUT ||
		    dom->do_comp.co_status == PO_COMP_ST_DOWN)
			update_dom_status_by_tgt_id(map, tgt->ta_comp.co_id, PO_COMP_ST_UP,
						    *version, &updated, false);
		break;
	case MAP_EXTEND:
		if (dom->do_comp.co_status == PO_COMP_ST_NEW)
			update_dom_status_by_tgt_id(map, tgt->ta_comp.co_id, PO_COMP_ST_UP,
						    *version, &updated, false);
		break;
	case MAP_EXCLUDE:
		/* Only change the dom status if it is from SWIM eviction */
		if (exclude_rank &&
		    !(dom->do_comp.co_status & (PO_COMP_ST_DOWN | PO_COMP_ST_DOWNOUT)) &&
		    pool_map_node_status_match(dom, PO_COMP_ST_DOWN | PO_COMP_ST_DOWNOUT))
			update_dom_status_by_tgt_id(map, tgt->ta_comp.co_id, PO_COMP_ST_DOWN,
						    *version, &updated, false);
		break;
	default:
		break;
	}

	if (updated)
		(*version)++;
}

/*
 * Domain status after MAP_FINISH_REBUILD and MAP_REVERT_REBUILD.
 *
 * It is derived bottom up from the children, once per domain, after all the targets of the
 * request are updated, so that it does not depend on the order of the targets.
 *
 * UP domain:
 * - stays UP while a child is UP: a newer rebuild completes or reverts that child;
 * - else UPIN if a child is UPIN or DRAIN;
 * - else, on completion: DOWNOUT if all children are DOWN or DOWNOUT (the reintegrated child
 *   was excluded again), UPIN otherwise;
 * - else, on revert: back to its previous status, which (co_fseq, co_ver, co_flags) tell as
 *   for a target, see update_one_tgt().
 *
 * DOWN domain: DOWNOUT on completion with exclude_rank, once all children are DOWN or DOWNOUT.
 */
struct dom_derive_arg {
	struct pool_map *dda_map;
	/* per target index in the pool map: updated by this request */
	uint8_t         *dda_tgts;
	int              dda_opc;
	bool             dda_exclude_rank;
	uint32_t         dda_version;
	bool             dda_updated;
};

/* Whether any child of @dom, or with @all every child, is in one of @status. */
static bool
dom_child_match(struct pool_domain *dom, uint32_t status, bool all)
{
	int i;

	if (dom->do_children == NULL) {
		for (i = 0; i < dom->do_target_nr; i++)
			if (!(dom->do_targets[i].ta_comp.co_status & status) == all)
				return !all;
	} else {
		for (i = 0; i < dom->do_child_nr; i++)
			if (!(dom->do_children[i].do_comp.co_status & status) == all)
				return !all;
	}

	return all;
}

static void
dom_derive_one(struct pool_domain *dom, struct dom_derive_arg *arg)
{
	struct pool_component *comp   = &dom->do_comp;
	const uint32_t         down   = PO_COMP_ST_DOWN | PO_COMP_ST_DOWNOUT;
	uint32_t               status = comp->co_status;

	if (comp->co_status == PO_COMP_ST_UP) {
		if (dom_child_match(dom, PO_COMP_ST_UP, false /* any */))
			return;

		if (dom_child_match(dom, PO_COMP_ST_UPIN | PO_COMP_ST_DRAIN, false /* any */)) {
			/* also on revert: a child completed earlier keeps the domain in */
			status          = PO_COMP_ST_UPIN;
			comp->co_in_ver = arg->dda_version;
		} else if (arg->dda_opc == MAP_FINISH_REBUILD) {
			if (dom_child_match(dom, down, true /* all */)) {
				/* The reintegrated child was excluded again: nothing of the
				 * domain is in the pool.
				 */
				status = PO_COMP_ST_DOWNOUT;
				if (comp->co_flags == PO_COMPF_DOWN2UP)
					comp->co_flags = PO_COMPF_DOWN2OUT;
			} else {
				/* only NEW children left, not expected: unchanged behavior */
				status          = PO_COMP_ST_UPIN;
				comp->co_in_ver = arg->dda_version;
			}
		} else if (comp->co_fseq < comp->co_ver) {
			status          = PO_COMP_ST_NEW;
			comp->co_in_ver = 0;
		} else {
			if (comp->co_fseq > comp->co_ver && comp->co_flags == PO_COMPF_DOWN2UP)
				status = PO_COMP_ST_DOWN;
			else
				status = PO_COMP_ST_DOWNOUT;
			/* Only change to DOWNOUT/DOWN if all of children are DOWNOUT/DOWN */
			if (!dom_child_match(dom, down, true /* all */))
				return;
		}
	} else if (comp->co_status == PO_COMP_ST_DOWN && arg->dda_opc == MAP_FINISH_REBUILD &&
		   arg->dda_exclude_rank) {
		if (!dom_child_match(dom, down, true /* all */))
			return;
		status         = PO_COMP_ST_DOWNOUT;
		comp->co_flags = PO_COMPF_DOWN2OUT;
	}

	if (status == comp->co_status)
		return;

	D_DEBUG(DB_MD, "rank %u id %u status %u --> %u\n", comp->co_rank, comp->co_id,
		comp->co_status, status);
	comp->co_status  = status;
	arg->dda_updated = true;
}

/* Derive the status of the domains above the updated targets; true if @dom has one. */
static bool
dom_derive(struct pool_domain *dom, bool is_root, struct dom_derive_arg *arg)
{
	bool handled = false;
	int  i;

	if (dom->do_children == NULL) {
		for (i = 0; i < dom->do_target_nr; i++)
			if (arg->dda_tgts[&dom->do_targets[i] - pool_map_targets(arg->dda_map)])
				handled = true;
	} else {
		for (i = 0; i < dom->do_child_nr; i++)
			if (dom_derive(&dom->do_children[i], false, arg))
				handled = true;
	}

	if (handled && !is_root)
		dom_derive_one(dom, arg);

	return handled;
}

/*
 * Update "tgts" in "map". A new map version is generated only if actual
 * changes have been made. The pool_uuid parameter may be NULL.
 */
int
ds_pool_map_tgts_update(uuid_t pool_uuid, struct pool_map *map, struct pool_target_id_list *tgts,
			int opc, bool exclude_rank, uint32_t *tgt_map_ver, bool print_changes)
{
	bool            derive_doms = (opc == MAP_FINISH_REBUILD || opc == MAP_REVERT_REBUILD);
	uint8_t        *handled     = NULL;
	uint32_t	version;
	int		i;
	int		rc;

	D_ASSERT(tgts != NULL);

	version = pool_map_get_version(map);
	if (tgt_map_ver != NULL)
		*tgt_map_ver = version;

	if (derive_doms) {
		D_ALLOC_ARRAY(handled, pool_map_target_nr(map));
		if (handled == NULL)
			return -DER_NOMEM;
	}

	for (i = 0; i < tgts->pti_number; i++) {
		struct pool_target	*target = NULL;
		struct pool_domain	*dom = NULL;

		rc = pool_map_find_target(map, tgts->pti_ids[i].pti_id,
					  &target);
		if (rc <= 0) {
			D_ERROR(DF_MAP ": Got request to change nonexistent target %u\n",
				DP_MAP(pool_uuid, map), tgts->pti_ids[i].pti_id);
			D_GOTO(out, rc = -DER_NONEXIST);
		}

		/* only for the per target domain update: a linear search over the ranks */
		if (!derive_doms) {
			dom = pool_map_find_dom_by_rank(map, target->ta_comp.co_rank);
			if (dom == NULL) {
				D_ERROR(DF_MAP ": Got request to change nonexistent rank %u\n",
					DP_MAP(pool_uuid, map), target->ta_comp.co_rank);
				D_GOTO(out, rc = -DER_NONEXIST);
			}
		}

		rc = update_one_tgt(pool_uuid, map, target, opc, &version, print_changes);
		if (rc < 0)
			D_GOTO(out, rc);

		/* if the rank status does not need to change */
		if (rc == 0 && !exclude_rank) {
			D_DEBUG(DB_MD, DF_MAP ": skip target " DF_TARGET "\n",
				DP_MAP(pool_uuid, map), DP_TARGET(target));
			continue;
		}

		if (derive_doms)
			handled[target - pool_map_targets(map)] = 1;
		else
			update_one_dom(map, dom, target, opc, exclude_rank, &version);
		if (tgt_map_ver != NULL && *tgt_map_ver < version)
			*tgt_map_ver = version;
	}

	if (derive_doms) {
		struct dom_derive_arg arg = {0};
		struct pool_domain   *root;

		rc = pool_map_find_domain(map, PO_COMP_TP_ROOT, PO_COMP_ID_ALL, &root);
		D_ASSERT(rc == 1);
		arg.dda_map          = map;
		arg.dda_tgts         = handled;
		arg.dda_opc          = opc;
		arg.dda_exclude_rank = exclude_rank;
		arg.dda_version      = version;
		dom_derive(root, true, &arg);
		if (arg.dda_updated) {
			version++;
			if (tgt_map_ver != NULL)
				*tgt_map_ver = version;
		}
	}

	/* If no target is being changed, let's reset the tgt_map_ver to 0,
	 * so related ULT like rebuild/reintegrate/drain will not be scheduled.
	 */
	if (tgt_map_ver != NULL && *tgt_map_ver == pool_map_get_version(map))
		*tgt_map_ver = 0;

	/* Set the version only if actual changes have been made. */
	if (version > pool_map_get_version(map)) {
		D_DEBUG(DB_MD, DF_MAP ": generating version %u:\n", DP_MAP(pool_uuid, map),
			version);
		rc = pool_map_set_version(map, version);
		D_ASSERTF(rc == 0, ""DF_RC"\n", DP_RC(rc));
	}

	rc = 0;
out:
	D_FREE(handled);
	return rc;
}

/*
 * Select the targets a rebuild completes (MAP_FINISH_REBUILD) or reverts (MAP_REVERT_REBUILD).
 *
 * Both take the targets covered by the rebuild version, in the task list or not, see
 * pool_map_find_rebuild_done_tgts(). A target reintegrated again since belongs to a newer
 * rebuild. A revert only takes DRAIN and UP targets: DOWN is never reverted.
 *
 * A completion also takes the task targets which are DOWN or DRAIN now, whatever their
 * version. That covers a task target excluded again during its reintegration: its data is
 * on the spares of the earlier rebuild, and the reclaim that follows only keeps them once
 * the target is DOWNOUT.
 */
static int
rebuild_end_tgts(struct pool_map *map, int opc, uint32_t rebuild_ver,
		 struct pool_target_id_list *task_tgts, struct pool_target_id_list *tgts)
{
	const uint32_t down_drain = PO_COMP_ST_DOWN | PO_COMP_ST_DRAIN;
	uint32_t       states     = PO_COMP_ST_DRAIN | PO_COMP_ST_UP;
	unsigned int   i;
	int            rc;

	if (opc == MAP_FINISH_REBUILD)
		states |= PO_COMP_ST_DOWN;

	rc = pool_map_find_rebuild_done_tgts(map, rebuild_ver, states, NULL, tgts);
	if (rc != 0)
		return rc;

	for (i = 0; opc == MAP_FINISH_REBUILD && task_tgts != NULL && i < task_tgts->pti_number;
	     i++) {
		struct pool_target *target = NULL;

		if (pool_map_find_target(map, task_tgts->pti_ids[i].pti_id, &target) <= 0)
			continue;
		if (!(target->ta_comp.co_status & down_drain))
			continue;
		/* no-op if already selected by version */
		rc = pool_target_id_list_append(tgts, &task_tgts->pti_ids[i]);
		if (rc != 0) {
			pool_target_id_list_free(tgts);
			return rc;
		}
	}

	return 0;
}

/*
 * Complete (MAP_FINISH_REBUILD) or revert (MAP_REVERT_REBUILD) the rebuild of pool map version
 * "rebuild_ver" in "map", for the targets selected by rebuild_end_tgts().
 *
 * task_tgts	targets of the rebuild task
 * tgt_map_ver	map version after the update; 0 if no target was left (map unchanged)
 * retry_tgts	optional, empty on entry (revert only): targets for the retry of the rebuild,
 *		i.e. task_tgts plus the targets covered by the rebuild which are DOWN after
 *		the revert and still need a rebuild. Free with pool_target_id_list_free().
 * down_ver	required with retry_tgts: lowest co_fseq of these DOWN targets in this map;
 *		0 if there is none
 */
int
ds_pool_map_rebuild_end(uuid_t pool_uuid, struct pool_map *map, int opc, uint32_t rebuild_ver,
			struct pool_target_id_list *task_tgts, uint32_t *tgt_map_ver,
			bool print_changes, struct pool_target_id_list *retry_tgts,
			uint32_t *down_ver)
{
	struct pool_target_id_list tgts = {0};
	struct pool_target_id_list down = {0};
	uint32_t                   task_nr;
	uint32_t                   i;
	uint32_t                   j;
	int                        rc;

	D_ASSERT(opc == MAP_FINISH_REBUILD || opc == MAP_REVERT_REBUILD);

	rc = rebuild_end_tgts(map, opc, rebuild_ver, task_tgts, &tgts);
	if (rc != 0)
		return rc;

	if (tgts.pti_number == 0) {
		if (tgt_map_ver != NULL)
			*tgt_map_ver = 0;
	} else {
		/* a rebuild always completes with exclude_rank */
		rc = ds_pool_map_tgts_update(pool_uuid, map, &tgts, opc, opc == MAP_FINISH_REBUILD,
					     tgt_map_ver, print_changes);
		pool_target_id_list_free(&tgts);
		if (rc != 0)
			return rc;
	}

	if (opc != MAP_REVERT_REBUILD || retry_tgts == NULL)
		return 0;

	/* Built here, before the map update is committed, so that taking over the list cannot
	 * fail after it. Queueing the retry still can, see rebuild_task_complete_schedule().
	 */
	rc = pool_map_find_rebuild_done_tgts(map, rebuild_ver, PO_COMP_ST_DOWN, NULL, &down);
	if (rc != 0)
		return rc;

	D_ASSERT(down_ver != NULL);
	*down_ver = 0;
	for (i = 0; i < down.pti_number; i++) {
		struct pool_target *target = NULL;

		rc = pool_map_find_target(map, down.pti_ids[i].pti_id, &target);
		D_ASSERT(rc == 1 && target != NULL);
		if (i == 0 || target->ta_comp.co_fseq < *down_ver)
			*down_ver = target->ta_comp.co_fseq;
	}

	/* One allocation, under the pool service lock: the task list has no duplicates and is
	 * copied as it is, only the DOWN targets are checked against it.
	 */
	task_nr = task_tgts != NULL ? task_tgts->pti_number : 0;
	rc      = 0;
	if (task_nr + down.pti_number > 0) {
		D_ALLOC_ARRAY(retry_tgts->pti_ids, task_nr + down.pti_number);
		if (retry_tgts->pti_ids == NULL) {
			rc = -DER_NOMEM;
		} else {
			if (task_nr > 0)
				memcpy(retry_tgts->pti_ids, task_tgts->pti_ids,
				       task_nr * sizeof(*task_tgts->pti_ids));
			retry_tgts->pti_number = task_nr;
			for (i = 0; i < down.pti_number; i++) {
				for (j = 0; j < task_nr; j++)
					if (task_tgts->pti_ids[j].pti_id == down.pti_ids[i].pti_id)
						break;
				if (j == task_nr)
					retry_tgts->pti_ids[retry_tgts->pti_number++] =
					    down.pti_ids[i];
			}
		}
	}
	pool_target_id_list_free(&down);

	return rc;
}
