/*
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define D_LOGFAC DD_FAC(placement)
#include "../../../placement/pl_map.h"
#include "../../../placement/jump_map.h"
#include "../layout_types.h"
/* Exercise the actual CPU target-selection implementation, not a second port. */
int
dg_layout_reference(const struct dg_layout_map *m, struct dg_oid id, uint32_t *out, uint32_t nr)
{
	struct pool_domain *d = calloc(m->domain_count, sizeof(*d));
	struct pool_target *t = calloc(m->target_count, sizeof(*t));
	if (!d || !t) {
		free(d);
		free(t);
		return -1;
	}
	for (uint32_t i = 0; i < m->domain_count; i++) {
		const struct dg_layout_domain *s = &m->domains[i];
		d[i].do_comp.co_id               = s->id;
		d[i].do_comp.co_type   = s->child_count ? PO_COMP_TP_ROOT : PO_COMP_TP_RANK;
		d[i].do_comp.co_status = PO_COMP_ST_UPIN;
		d[i].do_comp.co_ver    = 1;
		d[i].do_child_nr       = s->child_count;
		d[i].do_children       = s->child_count ? d + s->children : NULL;
		d[i].do_targets        = t + s->targets;
		d[i].do_target_nr      = s->target_count;
	}
	for (uint32_t i = 0; i < m->target_count; i++) {
		t[i].ta_comp.co_status = PO_COMP_ST_UPIN;
		t[i].ta_comp.co_ver    = 1;
	}
	uint8_t       used[DG_LAYOUT_DOMAINS / 8 + 1] = {0};
	uint8_t       full[DG_LAYOUT_DOMAINS / 8 + 1] = {0};
	uint8_t       tgts[DG_LAYOUT_TARGETS / 8 + 1] = {0};
	daos_obj_id_t oid                             = {.lo = id.lo, .hi = id.hi};
	for (uint32_t i = 0; i < nr; i++) {
		uint8_t             cur[DG_LAYOUT_DOMAINS / 8 + 1]  = {0};
		uint8_t             real[DG_LAYOUT_DOMAINS / 8 + 1] = {0};
		struct pool_domain *dom                             = NULL;
		struct pool_target *target                          = NULL;
		get_target(d, d, 2, &target, &dom, jm_oid_hash(2, oid), used, full, cur, real, tgts,
			   i, m->version, POST_REBUILD, PO_COMP_TP_RANK, 1, NULL, NULL);
		if (!target) {
			free(d);
			free(t);
			return -1;
		}
		out[i] = target - t;
	}
	free(d);
	free(t);
	return 0;
}
