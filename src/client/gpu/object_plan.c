/*
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "object_types.h"
#include <errno.h>
#include <string.h>
int
dg_plan_init(struct dg_object_plan *p, dg_object_encoder encode, void *arg)
{
	size_t n = 0;
	if (!p || !encode)
		return EINVAL;
	memset(p, 0, sizeof(*p));
	int rc = encode(arg, p->bytes, sizeof(p->bytes), &n);
	if (rc)
		return rc;
	if (n < 8 || n > sizeof(p->bytes) || memcmp(p->bytes, "CRTP\1\0\0\0", 8))
		return EPROTO;
	p->size = (uint32_t)n;
	return 0;
}
static int
add_patch(struct dg_object_plan *p, uint32_t offset, uint32_t width, uint32_t kind)
{
	if (!p || !kind || kind > DG_RECX_LENGTH || !width || offset < 8 || offset > p->size ||
	    width > p->size - offset || p->patch_count >= DG_OBJECT_PATCHES)
		return EINVAL;
	for (uint32_t j = 0; j < p->patch_count; j++) {
		const struct dg_patch *a = &p->patches[j];
		if (a->kind == kind ||
		    (offset < a->offset + a->width && a->offset < offset + width))
			return EPROTO;
	}
	p->patches[p->patch_count++] = (struct dg_patch){kind, offset, width};
	return 0;
}
int
dg_plan_locate(const struct dg_object_plan *p, dg_object_encoder encode, void *arg, void *field,
	       uint32_t width, uint32_t *offset)
{
	uint8_t saved[257], low[DG_OBJECT_TEMPLATE_SIZE], high[DG_OBJECT_TEMPLATE_SIZE];
	size_t  nl = 0, nh = 0;
	if (!p || !encode || !field || !width || width > sizeof(saved) || !offset)
		return EINVAL;
	memcpy(saved, field, width);
	memset(field, 0, width);
	int rc = encode(arg, low, sizeof(low), &nl);
	if (!rc) {
		memset(field, 0xff, width);
		rc = encode(arg, high, sizeof(high), &nh);
	}
	memcpy(field, saved, width); /* including every error path */
	if (rc)
		return rc;
	if (nl != p->size || nh != p->size)
		return EPROTO;
	uint32_t start = p->size, changed = 0;
	for (uint32_t i = 0; i < p->size; i++) {
		if (low[i] != high[i]) {
			if (!changed)
				start = i;
			if (low[i] || high[i] != 0xff || i != start + changed)
				return EPROTO;
			changed++;
		} else if (p->bytes[i] != low[i])
			return EPROTO;
	}
	if (changed != width)
		return EPROTO;
	*offset = start;
	return 0;
}
int
dg_plan_record(struct dg_object_plan *p, dg_object_encoder encode, void *arg, void *field,
	       uint32_t width, uint32_t kind)
{
	uint32_t offset;
	if (kind == DG_BULK)
		return EINVAL;
	int rc = dg_plan_locate(p, encode, arg, field, width, &offset);
	return rc ? rc : add_patch(p, offset, width, kind);
}
int
dg_plan_bulk(struct dg_object_plan *p, uint32_t offset)
{
	/* One u32 length plus the CPU-compatible one-segment CRTK descriptor. */
	return add_patch(p, offset, 44, DG_BULK);
}
