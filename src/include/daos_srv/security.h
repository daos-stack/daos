/*
 * (C) Copyright 2019-2024 Intel Corporation.
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */

/**
 * ds_sec: Security Framework Server Internal Declarations
 */

#ifndef __DAOS_SRV_SECURITY_H__
#define __DAOS_SRV_SECURITY_H__

#include <daos_types.h>
#include <daos_security.h>
#include <daos_srv/pool.h>
#include <daos/security.h>

/**
 * Allocate the default ACL for DAOS pools.
 *
 * \return	Newly allocated struct daos_acl
 */
struct daos_acl *
ds_sec_alloc_default_daos_pool_acl(void);

/**
 * Allocate the default ACL for DAOS containers.
 *
 * \return	Newly allocated struct daos_acl
 */

struct daos_acl *
ds_sec_alloc_default_daos_cont_acl(void);

/**
 * Obtain the origin name specified by the security credential.
 *
 * \param[in]	cred		User's security credential
 * \param[out]  machine		Hostname of the machine that generated the credential.
 *
 * \return	0		Success
 *		-DER_INVAL	Invalid input
 *		-DER_BADPATH	Can't connect to the control plane socket at
 *				the expected path
 *		-DER_NOMEM	Out of memory
 *		-DER_NOREPLY	No response from control plane
 *		-DER_MISC	Error in control plane communications
 *		-DER_PROTO	Unexpected or corrupt payload from control plane
 */
int
ds_sec_cred_get_origin(d_iov_t *cred, char **machine);

/**
 * Derive the pool security capabilities for the given user credential, using
 * the pool ownership information, pool ACL, and requested flags.
 *
 * \param[in]	flags		Requested DAOS_PC flags
 * \param[in]	cred		User's security credential
 * \param[in]	ownership	Pool ownership information
 * \param[in]	acl		Pool ACL
 * \param[out]	capas		Capability bits for this user
 *
 * \return	0		Success
 *		-DER_INVAL	Invalid input
 *		-DER_BADPATH	Can't connect to the control plane socket at
 *				the expected path
 *		-DER_NOMEM	Out of memory
 *		-DER_NOREPLY	No response from control plane
 *		-DER_MISC	Error in control plane communications
 *		-DER_PROTO	Unexpected or corrupt payload from control plane
 */
int
ds_sec_pool_get_capabilities(uint64_t flags, d_iov_t *cred,
			     struct d_ownership *ownership,
			     struct daos_acl *acl, uint64_t *capas);

/**
 * Derive the container security capabilities for the given user credential,
 * using the container ownership information, container ACL, and requested
 * flags.
 *
 * This function assumes the credential was acquired internally and was
 * previously validated with the control plane.
 *
 * \param[in]	flags		Requested DAOS_COO flags
 * \param[in]	cred		User's security credential
 * \param[in]	ownership	Container ownership information
 * \param[in]	acl		Container ACL
 * \param[out]	capas		Capability bits for this user
 *
 * \return	0		Success
 *		-DER_INVAL	Invalid input
 *		-DER_NOMEM	Out of memory
 */
int
ds_sec_cont_get_capabilities(uint64_t flags, d_iov_t *cred, struct d_ownership *ownership,
			     struct daos_acl *acl, uint64_t *capas);

/**
 * Determine if the pool connection can be established based on the calculated
 * set of pool capabilities.
 *
 * \param[in]	pool_capas	Capability bits acquired via
 *				ds_sec_pool_get_capabilities
 *
 * \return	True		Access allowed
 *		False		Access denied
 */
bool
ds_sec_pool_can_connect(uint64_t pool_capas);

/**
 * Determine if a pool handle with given security capabilities can create a
 * container.
 *
 * \param[in]	pool_capas	Capability bits acquired via
 *				ds_sec_pool_get_capabilities
 *
 * \return	True		Operation allowed
 *		False		Operation forbidden
 */
bool
ds_sec_pool_can_create_cont(uint64_t pool_capas);

/**
 * Determine if a pool handle with given security capabilities can delete a
 * container.
 *
 * \param[in]	pool_capas	Capability bits acquired via
 *				ds_sec_pool_get_capabilities
 *
 * \return	True		Operation allowed
 *		False		Operation forbidden
 */
bool
ds_sec_pool_can_delete_cont(uint64_t pool_capas);

/**
 * Determine if the container can be opened based on the calculated set of
 * container capabilities.
 *
 * \param[in]	cont_capas	Capability bits acquired via
 *				ds_sec_cont_get_capabilities
 *
 * \return	True		Access allowed
 *		False		Access denied
 */
bool
ds_sec_cont_can_open(uint64_t cont_capas);

/**
 * Determine if the container can be deleted by the user with the given
 * credential, based on the container ACL and ownership information.
 *
 * \param[in]	pool_flags	Parent pool handle flags
 * \param[in]	cred		Pool's security credential
 * \param[in]	ownership	Container ownership information
 * \param[in]	acl		Container ACL
 *
 * \return	True		Operation allowed
 *		False		Operation forbidden
 */
bool
ds_sec_cont_can_delete(uint64_t pool_flags, d_iov_t *cred,
		       struct d_ownership *ownership, struct daos_acl *acl);

/**
 * Determine if the container properties can be viewed based on the container
 * security capabilities.
 *
 * \param[in]	cont_capas	Capability bits acquired via
 *				ds_sec_cont_get_capabilities
 *
 * \return	True		Access allowed
 *		False		Access denied
 */
bool
ds_sec_cont_can_get_props(uint64_t cont_capas);

/**
 * Determine if the container properties can be modified based on the container
 * security capabilities.
 *
 * \param[in]	cont_capas	Capability bits acquired via
 *				ds_sec_cont_get_capabilities
 *
 * \return	True		Access allowed
 *		False		Access denied
 */
bool
ds_sec_cont_can_set_props(uint64_t cont_capas);

/**
 * Determine if the container Access Control List can be viewed based on the
 * container security capabilities.
 *
 * \param[in]	cont_capas	Capability bits acquired via
 *				ds_sec_cont_get_capabilities
 *
 * \return	True		Access allowed
 *		False		Access denied
 */
bool
ds_sec_cont_can_get_acl(uint64_t cont_capas);

/**
 * Determine if the container Access Control List can be modified based on the
 * container security capabilities.
 *
 * \param[in]	cont_capas	Capability bits acquired via
 *				ds_sec_cont_get_capabilities
 *
 * \return	True		Access allowed
 *		False		Access denied
 */
bool
ds_sec_cont_can_set_acl(uint64_t cont_capas);

/**
 * Determine if the container ownership can be modified based on the container
 * security capabilities.
 *
 * \param[in]	cont_capas	Capability bits acquired via
 *				ds_sec_cont_get_capabilities
 *
 * \return	True		Access allowed
 *		False		Access denied
 */
bool
ds_sec_cont_can_set_owner(uint64_t cont_capas);

/**
 * Determine if the container can be written based on the container security
 * capabilities.
 *
 * \param[in]	cont_capas	Capability bits acquired via
 *				ds_sec_cont_get_capabilities
 *
 * \return	True		Access allowed
 *		False		Access denied
 */
bool
ds_sec_cont_can_write_data(uint64_t cont_capas);

/**
 * Calculate the new capability after enable CONT_CAPA_WRITE_DATA.
 *
 * \param[in]	cont_capas	Input capability.
 *
 * \return	Output capability
 */
uint64_t
ds_sec_cont_capa_write_data_enable(uint64_t cont_capas);

/**
 * Calculate the new capability after disable CONT_CAPA_WRITE_DATA.
 *
 * \param[in]	cont_capas	Input capability.
 *
 * \return	Output capability
 */
uint64_t
ds_sec_cont_capa_write_data_disable(uint64_t cont_capas);

/**
 * Determine if the container can be read based on the container security
 * capabilities.
 *
 * \param[in]	cont_capas	Capability bits acquired via
 *				ds_sec_cont_get_capabilities
 *
 * \return	True		Access allowed
 *		False		Access denied
 */
bool
ds_sec_cont_can_read_data(uint64_t cont_capas);

/**
 * Determine if the container can be opened exclusively based on the container
 * security capabilities. Note that this function does not include the logic of
 * ds_sec_cont_can_open, that is, even if this function returns true, one
 * usually still needs to call ds_sec_cont_can_open.
 *
 * \param[in]	cont_capas	Capability bits acquired via
 *				ds_sec_cont_get_capabilities
 *
 * \return	True		Access allowed
 *		False		Access denied
 */
bool
ds_sec_cont_can_open_ex(uint64_t cont_capas);

/**
 * Determine if all container handles, including those from other users, can be
 * evicted based on the container security capabilities.
 *
 * \param[in]	cont_capas	Capability bits acquired via
 *				ds_sec_cont_get_capabilities
 *
 * \return	True		Access allowed
 *		False		Access denied
 */
bool
ds_sec_cont_can_evict_all(uint64_t cont_capas);

/**
 * Determine if the container can be modified based on the container security
 * capabilities.
 *
 * \param[in]	cont_capas	Capability bits acquired via
 *				ds_sec_cont_get_capabilities
 *
 * \return	True		Access allowed
 *		False		Access denied
 */
bool
ds_sec_cont_can_modify(uint64_t cont_capas);

/**
 * Get the security capabilities for a rebuild container handle created by the
 * DAOS server.
 *
 * @return	Bits representing security capabilities
 */
uint64_t
ds_sec_get_rebuild_cont_capabilities(void);

/**
 * Get the security capabilities for a container handle that can perform
 * administrative tasks.
 *
 * @return	Bits representing security capabilities
 */
uint64_t
ds_sec_get_admin_cont_capabilities(void);

/**
 * Return a positive integer if \a cred_x and \a cred_y are of the same user,
 * return 0 if they are not, or return an error.
 *
 * \param[in]	cred_x	User's security credential
 * \param[in]	cred_y	User's security credential
 *
 * \return	0	Not of the same user
 *		>0	Of the same user
 *		<0	Error
 */
int
ds_sec_creds_are_same_user(d_iov_t *cred_x, d_iov_t *cred_y);

/**
 * Validate a per-pool node certificate and proof-of-possession against the
 * pool's CA bundle and per-CN revocation watermarks via control-plane dRPC.
 *
 * \param[in]	pool_uuid		Pool UUID
 * \param[in]	handle_uuid		Pool handle UUID
 * \param[in]	pool_ca			PEM-encoded pool intermediate CA bundle (required)
 * \param[in]	machine			Credential machine name for CN cross-check (required)
 * \param[in]	cert_watermarks		Per-CN revocation watermarks (may be NULL)
 * \param[in]	node_cert		PEM-encoded node certificate (required)
 * \param[in]	pop_sig		PoP signature (required)
 * \param[in]	pop_payload	Signed PoP payload (required)
 *
 * \return	0		Success
 *		-DER_INVAL	A required argument is NULL
 *		-DER_NO_NODE_CERT	Pool requires a node certificate; none presented
 *		-DER_BAD_CERT	Chain validation failed or cert revoked
 *		-DER_NO_PERM	PoP verification failed
 *		-DER_*		Other dRPC transport or unmarshal errors
 */
int
ds_sec_validate_node_cert(uuid_t pool_uuid, uuid_t handle_uuid, d_iov_t *pool_ca,
			  const char *machine, d_iov_t *cert_watermarks, d_iov_t *node_cert,
			  d_iov_t *pop_sig, d_iov_t *pop_payload);

#endif /* __DAOS_SRV_SECURITY_H__ */
