/*
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef DAOS_GPU_SCHEMA_FIXTURE_H
#define DAOS_GPU_SCHEMA_FIXTURE_H
#include "../object_types.h"
#include "../namespace_types.h"
#include "../directory_types.h"
#include "../transaction_types.h"
#ifdef __cplusplus
extern "C" {
#endif
int
dg_schema_fixture(uint32_t, uint32_t, struct dg_object_binding *, void **);
void
dg_schema_fixture_free(void *);
int
dg_schema_reference(void *, uint32_t, const void *, const void *, uint64_t, uint64_t,
		    const uint8_t[16], const void *, void *, size_t, size_t *);
int
dg_schema_reply(uint32_t, int32_t, uint32_t, uint64_t, uint64_t, void *, size_t, size_t *);
int
dg_schema_array_fixture(struct dg_object_binding *, struct dg_query_plan *, void **);
int
dg_schema_array_reference(void *, uint32_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
			  const uint8_t[16], const void *, void *, size_t, size_t *);
int
dg_schema_query_reply(int32_t, uint32_t, uint64_t, uint64_t, uint64_t, uint64_t, void *, size_t,
		      size_t *);
int
dg_schema_namespace(uint32_t, struct dg_namespace_plan *, void **);
int
dg_schema_namespace_reference(void *, uint32_t, struct dg_oid, uint32_t, const void *, uint64_t,
			      const uint8_t[16], const void *, void *, size_t, size_t *);
int
dg_schema_file(struct dg_file_plan *, void **);
int
dg_schema_file_reference(void *, uint32_t, struct dg_oid, uint32_t, uint64_t, uint64_t, uint64_t,
			 uint64_t, uint64_t, const uint8_t[16], const void *, void *, size_t,
			 size_t *);
int
dg_schema_file_query(void *, struct dg_oid, uint32_t, struct dg_query_plan *);
int
dg_schema_directory(struct dg_directory_plan *, void **);
int
dg_schema_directory_reference(void *, struct dg_oid, uint32_t, const uint8_t *, void *, size_t,
			      size_t *);
int
dg_schema_directory_epoch_reference(void *, struct dg_oid, uint32_t, const uint8_t *, uint64_t,
				    void *, size_t, size_t *);
int
dg_schema_directory_reply(int32_t, uint32_t, uint64_t, const uint8_t *, const char *, uint32_t,
			  void *, size_t, size_t *);
int
dg_schema_transaction_plan(struct dg_transaction_plan *);
int
dg_schema_transaction(const struct dg_transaction_plan *, const struct dg_transaction *, void *,
		      size_t, size_t *);
int
dg_schema_transaction_reply(int32_t, uint32_t, uint64_t, int32_t, unsigned, void *, size_t,
			    size_t *);
int
dg_schema_akey(uint32_t, struct dg_akey_plan *, void **);
int
dg_schema_akey_reference(void *, struct dg_oid, uint32_t, const uint8_t *, const uint8_t *,
			 uint64_t, void *, size_t, size_t *);
int
dg_schema_akey_reply(const char *, uint32_t, const uint8_t *, void *, size_t, size_t *);
int
dg_schema_xattr(struct dg_namespace_plan *, void **);
int
dg_schema_xattr_reference(void *, struct dg_oid, uint32_t, const uint8_t *, uint32_t,
			  const uint8_t *, uint32_t, uint64_t, const void *, void *, size_t,
			  size_t *);
uint32_t
dg_schema_group(uint64_t, uint32_t);
#ifdef __cplusplus
}
#endif
#endif
