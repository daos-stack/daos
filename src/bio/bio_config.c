/**
 * (C) Copyright 2021-2024 Intel Corporation.
 * (C) Copyright 2025-2026 Hewlett Packard Enterprise Development LP
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define D_LOGFAC	DD_FAC(bio)

#include <spdk/file.h>
#include <spdk/string.h>
#include <spdk/util.h>
#include <spdk/json.h>
#include <spdk/thread.h>
#include <spdk/nvme.h>
#include <spdk/nvmf_spec.h>
#include <daos_srv/control.h>

#include "bio_internal.h"

/* JSON tags should match encode/decode logic in src/control/server/storage/bdev/backend_json.go */

#define JSON_MAX_CHARS 4096
#define JSON_NOT_FOUND    1
#define BDEV_NAME_MAX_LEN 256

struct
json_config_ctx {
	/* Current "subsystems" array */
	struct spdk_json_val *subsystems;
	/* Current subsystem array position in "subsystems" array */
	struct spdk_json_val *subsystems_it;

	/* Current subsystem name */
	struct spdk_json_val *subsystem_name;

	/* Current "config" array */
	struct spdk_json_val *config;
	/* Current config position in "config" array */
	struct spdk_json_val *config_it;

	/* Whole configuration file read and parsed. */
	size_t json_data_size;
	char *json_data;

	size_t values_cnt;
	struct spdk_json_val *values;
};

static int
cap_string(const struct spdk_json_val *val, void *out)
{
	const struct spdk_json_val **vptr = out;

	if (val->type != SPDK_JSON_VAL_STRING) {
		return -DER_INVAL;
	}

	*vptr = val;
	return 0;
}

static int
cap_object(const struct spdk_json_val *val, void *out)
{
	const struct spdk_json_val **vptr = out;

	if (val->type != SPDK_JSON_VAL_OBJECT_BEGIN) {
		return -DER_INVAL;
	}

	*vptr = val;
	return 0;
}

/* Some DAOS config methods take an object "params" value, others (e.g.
 * NVME_CONF_SET_HOTPLUG_RANGE) take an array "params" value, so the generic capture used by
 * config_entry_decoders must accept either shape.
 */
static int
cap_object_or_array(const struct spdk_json_val *val, void *out)
{
	const struct spdk_json_val **vptr = out;

	if (val->type != SPDK_JSON_VAL_OBJECT_BEGIN && val->type != SPDK_JSON_VAL_ARRAY_BEGIN) {
		return -DER_INVAL;
	}

	*vptr = val;
	return 0;
}

static int
cap_array_or_null(const struct spdk_json_val *val, void *out)
{
	const struct spdk_json_val **vptr = out;

	if (val->type != SPDK_JSON_VAL_ARRAY_BEGIN && val->type != SPDK_JSON_VAL_NULL) {
		return -DER_INVAL;
	}

	*vptr = val;
	return 0;
}

static struct spdk_json_val *
json_value(struct spdk_json_val *key)
{
	return key->type == SPDK_JSON_VAL_NAME ? key + 1 : NULL;
}

static struct spdk_json_object_decoder
subsystem_decoders[] = {
	{"subsystem", offsetof(struct json_config_ctx, subsystem_name), cap_string},
	{"config", offsetof(struct json_config_ctx, config), cap_array_or_null}
};

static struct spdk_json_object_decoder
daos_data_decoders[] = {
	{"config", offsetof(struct json_config_ctx, config), cap_array_or_null}
};

struct
config_entry {
	char			*method;
	struct spdk_json_val	*params;
};

static struct spdk_json_object_decoder config_entry_decoders[] = {
    {"method", offsetof(struct config_entry, method), spdk_json_decode_string},
    {"params", offsetof(struct config_entry, params), cap_object_or_array, true}};

/* HOTPLUG_FILTER_MAX_ENTRIES caps the number of bdev_hotplug_range entries decoded from
 * daos_nvme.conf. spdk_json_decode_array() requires a fixed-size output buffer.
 */
#define HOTPLUG_FILTER_MAX_ENTRIES 64

struct hotplug_filter_entry {
	uint32_t domain;
	uint8_t  begin;
	uint8_t  end;
};

static struct spdk_json_object_decoder hotplug_filter_entry_decoders[] = {
    {"domain", offsetof(struct hotplug_filter_entry, domain), spdk_json_decode_uint32},
    {"begin", offsetof(struct hotplug_filter_entry, begin), spdk_json_decode_uint8},
    {"end", offsetof(struct hotplug_filter_entry, end), spdk_json_decode_uint8},
};

static int
decode_hotplug_filter_entry(const struct spdk_json_val *val, void *out)
{
	struct hotplug_filter_entry *entry = out;

	return spdk_json_decode_object(val, hotplug_filter_entry_decoders,
				       SPDK_COUNTOF(hotplug_filter_entry_decoders), entry);
}

/* Fixed-size array of hotplug filter entries decoded from the bdev_hotplug_range config array.
 * A device's hotplug event is accepted if it matches any entry; zero entries means allow-all
 * (e.g. VMD, where no entries are written to the config at all).
 */
struct hotplug_filter_info {
	struct hotplug_filter_entry entries[HOTPLUG_FILTER_MAX_ENTRIES];
	size_t                      num_entries;
};

struct accel_props_info {
	char		*engine;
	uint16_t	 opt_mask;
};

static struct spdk_json_object_decoder
accel_props_decoders[] = {
	{"accel_engine", offsetof(struct accel_props_info, engine), spdk_json_decode_string},
	{"accel_opts", offsetof(struct accel_props_info, opt_mask), spdk_json_decode_uint16},
};

struct rpc_srv_info {
	bool	 enable;
	char	*sock_addr;
};

static struct spdk_json_object_decoder
rpc_srv_decoders[] = {
	{"enable", offsetof(struct rpc_srv_info, enable), spdk_json_decode_bool},
	{"sock_addr", offsetof(struct rpc_srv_info, sock_addr), spdk_json_decode_string},
};

struct auto_faulty_info {
	bool     enable;
	uint32_t max_io_errs;
	uint32_t max_csum_errs;
};

static struct spdk_json_object_decoder auto_faulty_decoders[] = {
    {"enable", offsetof(struct auto_faulty_info, enable), spdk_json_decode_bool},
    {"max_io_errs", offsetof(struct auto_faulty_info, max_io_errs), spdk_json_decode_uint32},
    {"max_csum_errs", offsetof(struct auto_faulty_info, max_csum_errs), spdk_json_decode_uint32},
};

static int
is_addr_in_allowlist(char *pci_addr, const struct spdk_pci_addr *allowlist,
		     int num_allowlist_devices)
{
	int			i;
	struct spdk_pci_addr    tmp;

	if (spdk_pci_addr_parse(&tmp, pci_addr) != 0) {
		D_ERROR("invalid transport address %s\n", pci_addr);
		return -DER_INVAL;
	}

	for (i = 0; i < num_allowlist_devices; i++) {
		if (spdk_pci_addr_compare(&tmp, &allowlist[i]) == 0) {
			return 1;
		}
	}

	return 0;
}

/*
 * Convert a transport id in the BDF form of "5d0505:01:00.0" or something
 * similar to the VMD address in the form of "0000:5d:05.5" that can be parsed
 * by DPDK.
 *
 * \param dst String to be populated as output.
 * \param src Input bdf.
 */
static int
traddr_to_vmd(char *dst, const char *src)
{
	char            *traddr_tmp = NULL;
	char            *vmd_addr   = NULL;
	char		*ptr;
	const char	 ch = ':';
	char		 addr_split[3];
	int		 position;
	int		 iteration;
	int		 n, rc = 0;
	int		 vmd_addr_left_len;
	int              len;

	D_ALLOC(vmd_addr, SPDK_NVMF_TRADDR_MAX_LEN + 1);
	if (vmd_addr == NULL)
		return -DER_NOMEM;

	strncat(vmd_addr, "0000:", SPDK_NVMF_TRADDR_MAX_LEN);
	len = strnlen(vmd_addr, SPDK_NVMF_TRADDR_MAX_LEN + 1);
	if ((len == 0) || (len == SPDK_NVMF_TRADDR_MAX_LEN + 1)) {
		D_FREE(vmd_addr);
		return -DER_INVAL;
	}
	vmd_addr_left_len = SPDK_NVMF_TRADDR_MAX_LEN - len;

	D_STRNDUP(traddr_tmp, src, SPDK_NVMF_TRADDR_MAX_LEN);
	if (traddr_tmp == NULL) {
		D_GOTO(out, rc = -DER_NOMEM);
	}

	/* Only the first chunk of data from the traddr is useful */
	ptr = strchr(traddr_tmp, ch);
	if (ptr == NULL) {
		D_ERROR("Transport id not valid\n");
		D_GOTO(out, rc = -DER_INVAL);
	}
	position = ptr - traddr_tmp;
	traddr_tmp[position] = '\0';

	ptr = traddr_tmp;
	iteration = 0;
	while (*ptr != '\0') {
		n = snprintf(addr_split, sizeof(addr_split), "%s", ptr);
		if (n < 0) {
			D_ERROR("snprintf failed\n");
			D_GOTO(out, rc = -DER_INVAL);
		}
		if (vmd_addr_left_len > strnlen(addr_split, sizeof(addr_split) - 1)) {
			strncat(vmd_addr, addr_split, vmd_addr_left_len);
			vmd_addr_left_len -= strnlen(addr_split, sizeof(addr_split) - 1);
		} else {
			D_GOTO(out, rc = -DER_INVAL);
		}

		if (iteration != 0) {
			if (vmd_addr_left_len > 2) {
				strncat(vmd_addr, ".", vmd_addr_left_len);
				vmd_addr_left_len -= 1;
			} else {
				D_GOTO(out, rc = -DER_INVAL);
			}
			ptr = ptr + 3;
			/** Hack alert!  Reuse existing buffer to ensure new
			 *  string is null terminated.
			 */
			addr_split[0] = ptr[0];
			addr_split[1] = '\0';
			strncat(vmd_addr, addr_split, vmd_addr_left_len);
			vmd_addr_left_len -= 1;
			break;
		}
		if (vmd_addr_left_len > 1) {
			strncat(vmd_addr, ":", vmd_addr_left_len);
			vmd_addr_left_len -= 1;
		} else {
			D_GOTO(out, rc = -DER_INVAL);
		}
		ptr = ptr + 2;
		iteration++;
	}
	n = snprintf(dst, SPDK_NVMF_TRADDR_MAX_LEN, "%s", vmd_addr);
	if (n < 0 || n > SPDK_NVMF_TRADDR_MAX_LEN) {
		D_ERROR("snprintf failed\n");
		rc = -DER_INVAL;
	}

out:
	D_FREE(traddr_tmp);
	D_FREE(vmd_addr);
	return rc;
}

static int
opts_add_pci_addr(struct spdk_env_opts *opts, char *traddr)
{
	struct spdk_pci_addr	**list = &opts->pci_allowed;
	struct spdk_pci_addr	 *tmp1 = *list;
	struct spdk_pci_addr     *tmp2;
	size_t			  count = opts->num_pci_addr;
	int			  rc;

	rc = is_addr_in_allowlist(traddr, *list, count);
	if (rc < 0)
		return rc;
	if (rc == 1)
		return 0;

	D_REALLOC_ARRAY(tmp2, tmp1, count, count + 1);
	if (tmp2 == NULL)
		return -DER_NOMEM;

	*list = tmp2;
	if (spdk_pci_addr_parse(*list + count, traddr) < 0) {
		D_ERROR("Invalid address %s\n", traddr);
		return -DER_INVAL;
	}

	opts->num_pci_addr++;
	return 0;
}

static void *
read_file(const char *filename, size_t *size)
{
	FILE *file = fopen(filename, "r");
	void *data;

	if (file == NULL)
		/* errno is set by fopen */
		return NULL;

	data = spdk_posix_file_load(file, size);
	fclose(file);
	return data;
}

static int
read_config(const char *config_file, struct json_config_ctx *ctx)
{
	struct spdk_json_val	*values = NULL;
	void			*json = NULL;
	void			*end;
	ssize_t			 values_cnt;
	ssize_t			 rc;
	size_t			 json_size;

	json = read_file(config_file, &json_size);
	if (!json) {
		D_ERROR("Read config file %s failed: '%s'\n", config_file, spdk_strerror(errno));
		return -DER_INVAL;
	}

	rc = spdk_json_parse(json, json_size, NULL, 0, &end,
			     SPDK_JSON_PARSE_FLAG_ALLOW_COMMENTS);
	if (rc < 0) {
		D_ERROR("Parsing config failed: %s\n", spdk_strerror(-rc));
		D_GOTO(free_json, rc = -DER_INVAL);
	}

	values_cnt = rc;
	D_ALLOC_ARRAY(values, values_cnt);
	if (values == NULL)
		D_GOTO(free_json, rc = -DER_NOMEM);

	rc = spdk_json_parse(json, json_size, values, values_cnt, &end,
			     SPDK_JSON_PARSE_FLAG_ALLOW_COMMENTS);
	if (rc != values_cnt) {
		D_ERROR("Parsing config failed, want %zd values got %zd\n", values_cnt, rc);
		D_GOTO(free_values, rc = -DER_INVAL);
	}

	ctx->json_data = json;
	ctx->json_data_size = json_size;

	ctx->values = values;
	ctx->values_cnt = values_cnt;

	return 0;

free_values:
	D_FREE(values);
free_json:
	D_FREE(json);

	return rc;
}

static int
load_vmd_subsystem_config(struct json_config_ctx *ctx, bool *vmd_enabled)
{
	struct config_entry	 cfg = {};
	int			 rc;

	D_ASSERT(ctx->config_it != NULL);
	D_ASSERT(vmd_enabled != NULL);

	rc = spdk_json_decode_object(ctx->config_it, config_entry_decoders,
				     SPDK_COUNTOF(config_entry_decoders), &cfg);
	if (rc < 0) {
		D_ERROR("Failed to decode config entry: %s\n", spdk_strerror(-rc));
		return -DER_INVAL;
	}

	if (strcmp(cfg.method, NVME_CONF_ENABLE_VMD) == 0)
		*vmd_enabled = true;

	D_FREE(cfg.method);
	return 0;
}

static int
add_traddrs_from_bdev_subsys(struct json_config_ctx *ctx, bool vmd_enabled,
			     struct spdk_env_opts *opts)
{
	struct config_entry	 cfg = {};
	struct spdk_json_val	*key, *value;
	char			*traddr;
	int			 rc = 0;

	D_ASSERT(ctx->config_it != NULL);

	rc = spdk_json_decode_object(ctx->config_it, config_entry_decoders,
				     SPDK_COUNTOF(config_entry_decoders), &cfg);
	if (rc < 0) {
		D_ERROR("Failed to decode config entry: %s\n", spdk_strerror(-rc));
		return -DER_INVAL;
	}

	if (strcmp(cfg.method, NVME_CONF_ATTACH_CONTROLLER) != 0) {
		goto free_method;
	}

	if (cfg.params == NULL) {
		D_ERROR("bad config entry %s with nil params\n", cfg.method);
		D_GOTO(free_method, rc = -DER_INVAL);
	}

	D_ALLOC(traddr, SPDK_NVMF_TRADDR_MAX_LEN + 1);
	if (traddr == NULL)
		D_GOTO(free_method, rc = -DER_NOMEM);

	key = spdk_json_object_first(cfg.params);

	while (key != NULL) {
		if (spdk_json_strequal(key, "traddr")) {
			value = json_value(key);
			if (!value || value->len > SPDK_NVMF_TRADDR_MAX_LEN) {
				D_ERROR("Invalid json value\n");
				D_GOTO(free_traddr, rc = -DER_INVAL);
			}
			memcpy(traddr, value->start, value->len);
			traddr[value->len] = '\0';
			D_DEBUG(DB_MGMT, "Adding transport address '%s' to SPDK allowed list",
				traddr);

			if (vmd_enabled) {
				if (strncmp(traddr, "0", 1) != 0) {
					/*
					 * We can assume this is the transport id of the
					 * backing NVMe SSD behind the VMD. DPDK will
					 * not recognize this transport ID, instead need
					 * to pass VMD address as the whitelist param.
					 */
					rc = traddr_to_vmd(traddr, traddr);
					if (rc != 0) {
						D_ERROR("Invalid traddr %s (rc: %d)\n", traddr, rc);
						goto free_traddr;
					}

					D_DEBUG(DB_MGMT, "\t- VMD backing address reverted to "
						"'%s'\n", traddr);
				}
			}

			rc = opts_add_pci_addr(opts, traddr);
			if (rc != 0) {
				D_ERROR("spdk env add pci: %d\n", rc);
				goto free_traddr;
			}
		}
		key = spdk_json_next(key);
	}

free_traddr:
	D_FREE(traddr);
free_method:
	D_FREE(cfg.method);

	/* Decode functions return positive RC for success or not-found */
	if (rc > 0)
		rc = 0;
	return rc;
}

static int
check_name_from_bdev_subsys(struct json_config_ctx *ctx)
{
	struct config_entry	 cfg = {};
	struct spdk_json_val	*key, *value;
	char			*name;
	int			 rc = 0;
	int			 roles = 0;

	D_ASSERT(ctx->config_it != NULL);

	rc = spdk_json_decode_object(ctx->config_it, config_entry_decoders,
				     SPDK_COUNTOF(config_entry_decoders), &cfg);
	if (rc < 0) {
		D_ERROR("Failed to decode config entry: %s\n", spdk_strerror(-rc));
		return -DER_INVAL;
	}

	if (strcmp(cfg.method, NVME_CONF_ATTACH_CONTROLLER) != 0 &&
	    strcmp(cfg.method, NVME_CONF_AIO_CREATE) != 0) {
		goto free_method;
	}

	if (cfg.params == NULL) {
		D_ERROR("bad config entry %s with nil params\n", cfg.method);
		D_GOTO(free_method, rc = -DER_INVAL);
	}

	D_ALLOC(name, BDEV_NAME_MAX_LEN + 1);
	if (name == NULL)
		D_GOTO(free_method, rc = -DER_NOMEM);

	key = spdk_json_object_first(cfg.params);
	while (key != NULL) {
		value = json_value(key);
		if (spdk_json_strequal(key, "name")) {
			value = json_value(key);
			if (!value || value->len > BDEV_NAME_MAX_LEN) {
				D_ERROR("Invalid json value\n");
				D_GOTO(free_name, rc = -DER_INVAL);
			}
			memcpy(name, value->start, value->len);
			name[value->len] = '\0';

			D_DEBUG(DB_MGMT, "check bdev name: %s\n", name);
			rc = bdev_name2roles(name);
			if (rc < 0) {
				D_ERROR("bdev_name contains invalid roles: %s\n", name);
				D_GOTO(free_name, rc);
			}
			roles |= rc;
		}
		key = spdk_json_next(key);
	}

free_name:
	D_FREE(name);
free_method:
	D_FREE(cfg.method);
	return rc < 0 ?  rc : roles;
}

static int
decode_subsystem_configs(struct spdk_json_val *json_val, struct json_config_ctx *ctx)
{
	int	rc;

	D_ASSERT(json_val != NULL);
	D_ASSERT(ctx != NULL);

	/* Capture subsystem name and config array */
	rc = spdk_json_decode_object(json_val, subsystem_decoders, SPDK_COUNTOF(subsystem_decoders),
				     ctx);
	if (rc < 0) {
		D_ERROR("Failed to parse vmd subsystem: %s\n", spdk_strerror(-rc));
		return -DER_INVAL;
	}

	D_DEBUG(DB_MGMT, "subsystem '%.*s': found\n", ctx->subsystem_name->len,
		(char *)ctx->subsystem_name->start);

	/* Get 'config' array first configuration entry */
	ctx->config_it = spdk_json_array_first(ctx->config);

	return 0;
}

/* SPDK's stop_on_error applies to a whole config, not individual RPCs. On restart,
 * isolate device attachment so an absent SSD doesn't suppress errors from other
 * methods (in particular bdev_nvme_set_hotplug). Only edit the in-memory copy.
 */
int
bio_read_restart_config(const char *path, void **json, size_t *size,
			struct d_string_buffer_t *attach)
{
	struct json_config_ctx ctx = {};
	struct spdk_json_val  *ss, *entry, *method;
	char                  *dst, *end;
	bool                   first = true;
	int                    rc;

	rc = read_config(path, &ctx);
	if (rc)
		return rc;
	rc = spdk_json_find_array(ctx.values, "subsystems", NULL, &ctx.subsystems);
	if (rc)
		D_GOTO(out, rc = -DER_INVAL);

	for (ss = spdk_json_array_first(ctx.subsystems); ss; ss = spdk_json_next(ss)) {
		rc = decode_subsystem_configs(ss, &ctx);
		if (rc)
			goto out;
		if (spdk_json_strequal(ctx.subsystem_name, "bdev"))
			break;
	}
	if (!ss || !ctx.config_it)
		D_GOTO(out, rc = -DER_INVAL);

	/* Compact the remaining bdev array in place, preserving all other subsystems. */
	dst = ctx.config_it->start;
	end = ctx.config[spdk_json_val_len(ctx.config) - 1].start;
	for (entry = ctx.config_it; entry; entry = spdk_json_next(entry)) {
		char *start = entry->start;
		char *last  = entry[spdk_json_val_len(entry) - 1].start;
		int   len   = last - start + 1;

		if (spdk_json_find_string(entry, "method", NULL, &method))
			D_GOTO(out, rc = -DER_INVAL);
		if (spdk_json_strequal(method, NVME_CONF_ATTACH_CONTROLLER) ||
		    spdk_json_strequal(method, NVME_CONF_AIO_CREATE)) {
			const char *prefix =
			    "{\"subsystems\":[{\"subsystem\":\"bdev\",\"config\":[";

			rc = d_write_string_buffer(attach, "%s%.*s", attach->str ? "," : prefix,
						   len, start);
			if (rc)
				goto out;
			continue;
		}
		if (!first)
			*dst++ = ',';
		memmove(dst, start, len);
		dst += len;
		first = false;
	}
	memset(dst, ' ', end - dst);
	if (attach->str) {
		rc = d_write_string_buffer(attach, "]}]}");
		if (rc)
			goto out;
	}
	*json = ctx.json_data;
	*size = ctx.json_data_size;
out:
	D_FREE(ctx.values);
	if (rc) {
		D_FREE(ctx.json_data);
		d_free_string(attach);
	}
	return rc;
}

static int
add_bdevs_to_opts(struct json_config_ctx *ctx, struct spdk_json_val *bdev_ss, bool vmd_enabled,
		  struct spdk_env_opts *opts)
{
	int	rc;

	D_ASSERT(opts != NULL);

	rc = decode_subsystem_configs(bdev_ss, ctx);
	if (rc != 0)
		return rc;

	while (ctx->config_it != NULL) {
		rc = add_traddrs_from_bdev_subsys(ctx, vmd_enabled, opts);
		if (rc != 0)
			return rc;
		/* Move on to next subsystem config*/
		ctx->config_it = spdk_json_next(ctx->config_it);
	}

	return rc;
}

static int
check_md_on_ssd_status(struct json_config_ctx *ctx, struct spdk_json_val *bdev_ss)
{
	int	rc;
	int	roles = 0;

	rc = decode_subsystem_configs(bdev_ss, ctx);
	if (rc != 0)
		return rc;

	while (ctx->config_it != NULL) {
		rc = check_name_from_bdev_subsys(ctx);
		if (rc < 0)
			return rc;
		roles |= rc;
		/* Move on to next subsystem config*/
		ctx->config_it = spdk_json_next(ctx->config_it);
	}

	return roles;
}

static int
check_vmd_status(struct json_config_ctx *ctx, struct spdk_json_val *vmd_ss, bool *vmd_enabled)
{
	int	rc;

	D_ASSERT(vmd_enabled != NULL);
	D_ASSERT(*vmd_enabled == false);

	if (vmd_ss == NULL)
		return 0;

	rc = decode_subsystem_configs(vmd_ss, ctx);
	if (rc != 0)
		return rc;

	while (ctx->config_it != NULL) {
		rc = load_vmd_subsystem_config(ctx, vmd_enabled);
		if (rc != 0)
			return rc;
		/* Move on to next subsystem config*/
		ctx->config_it = spdk_json_next(ctx->config_it);
	}

	return rc;
}

/**
 * Set allowed bdev PCI addresses in provided SPDK environment options based on attach bdev RPCs
 * in the JSON config file.
 *
 * \param[in]	nvme_conf	JSON config file path
 * \param[out]	opts		SPDK environment options
 * \param[out]	roles		global nvme bdev roles
 * \param[out]	vmd_enabled	global VMD-enablement flag
 *
 * \returns	 Zero on success, negative on failure (DER)
 */
int
bio_add_allowed_alloc(const char *nvme_conf, struct spdk_env_opts *opts, int *roles,
		      bool *vmd_enabled)
{
	struct json_config_ctx	*ctx;
	struct spdk_json_val	*bdev_ss = NULL;
	struct spdk_json_val    *vmd_ss  = NULL;
	int			 rc = 0;

	D_ASSERT(nvme_conf != NULL);
	D_ASSERT(opts != NULL);
	D_ASSERT(vmd_enabled != NULL);
	D_ASSERT(*vmd_enabled == false);

	D_ALLOC_PTR(ctx);
	if (ctx == NULL)
		return -DER_NOMEM;

	rc = read_config(nvme_conf, ctx);
	if (rc != 0)
		D_GOTO(out, rc);

	/* Capture subsystems array */
	rc = spdk_json_find_array(ctx->values, "subsystems", NULL, &ctx->subsystems);
	if (rc < 0) {
		D_ERROR("Failed to find subsystems key: %s\n", spdk_strerror(-rc));
		D_GOTO(out, rc = -DER_INVAL);
	}

	/* Get first subsystem */
	ctx->subsystems_it = spdk_json_array_first(ctx->subsystems);
	if (ctx->subsystems_it == NULL) {
		D_ERROR("Empty subsystems section\n");
		D_GOTO(out, rc = -DER_INVAL);
	}

	while (ctx->subsystems_it != NULL) {
		/* Capture subsystem name and config array */
		rc = spdk_json_decode_object(ctx->subsystems_it, subsystem_decoders,
					     SPDK_COUNTOF(subsystem_decoders), ctx);
		if (rc < 0) {
			D_ERROR("Failed to parse subsystem configuration: %s\n",
				spdk_strerror(-rc));
			D_GOTO(out, rc = -DER_INVAL);
		}

		if (spdk_json_strequal(ctx->subsystem_name, "bdev"))
			bdev_ss = ctx->subsystems_it;

		if (spdk_json_strequal(ctx->subsystem_name, NVME_PCI_DEV_TYPE_VMD))
			vmd_ss = ctx->subsystems_it;

		/* Move on to next subsystem */
		ctx->subsystems_it = spdk_json_next(ctx->subsystems_it);
	};

	if (bdev_ss == NULL) {
		D_ERROR("Config is missing bdev subsystem\n");
		D_GOTO(out, rc = -DER_INVAL);
	}

	rc = check_vmd_status(ctx, vmd_ss, vmd_enabled);
	if (rc < 0)
		goto out;

	rc = check_md_on_ssd_status(ctx, bdev_ss);
	if (rc < 0)
		goto out;
	*roles = rc;

	rc = add_bdevs_to_opts(ctx, bdev_ss, *vmd_enabled, opts);
out:
	D_FREE(ctx->values);
	D_FREE(ctx->json_data);
	D_FREE(ctx);
	return rc;
}

/* Locate the 'config' entry matching method_name in ctx->values. On success, populates *cfg
 * (caller must D_FREE(cfg->method)). Returns JSON_NOT_FOUND if no match, else a negative DER.
 */
static int
find_daos_config_entry(struct json_config_ctx *ctx, const char *method_name,
		       struct config_entry *cfg)
{
	struct spdk_json_val *daos_data;
	int                   rc;

	/* Capture daos_data JSON object */
	rc = spdk_json_find(ctx->values, "daos_data", NULL, &daos_data,
			    SPDK_JSON_VAL_OBJECT_BEGIN);
	if (rc < 0) {
		D_ERROR("Failed to find 'daos_data' key: %s\n", spdk_strerror(-rc));
		return -DER_INVAL;
	}

	D_ASSERT(daos_data != NULL);

	/* Capture config array in ctx */
	rc = spdk_json_decode_object(daos_data, daos_data_decoders,
				     SPDK_COUNTOF(daos_data_decoders), ctx);
	if (rc < 0) {
		D_ERROR("Failed to parse 'daos_data' entry: %s\n", spdk_strerror(-rc));
		return -DER_INVAL;
	}

	/* Get 'config' array first configuration entry */
	ctx->config_it = spdk_json_array_first(ctx->config);

	while (ctx->config_it != NULL) {
		rc = spdk_json_decode_object(ctx->config_it, config_entry_decoders,
					     SPDK_COUNTOF(config_entry_decoders), cfg);
		if (rc < 0) {
			D_ERROR("Failed to decode 'config' entry: %s\n", spdk_strerror(-rc));
			return -DER_INVAL;
		}

		if (strcmp(cfg->method, method_name) == 0)
			return 0;

		/* Move on to next subsystem config */
		ctx->config_it = spdk_json_next(ctx->config_it);
	}

	D_DEBUG(DB_MGMT, "%s entry not found in spdk bootstrap config\n", method_name);
	return JSON_NOT_FOUND;
}

/* Caller responsible for freeing json_config_ctx if returned non-NULL */
static int
decode_daos_object(const char *nvme_conf, const char *method_name,
		   const struct spdk_json_object_decoder *decoders, size_t num_decoders, void *out)
{
	struct json_config_ctx *ctx;
	struct config_entry     cfg = {};
	int                     rc  = 0;

	D_ASSERT(nvme_conf != NULL);
	D_ASSERT(method_name != NULL);

	D_ALLOC_PTR(ctx);
	if (ctx == NULL)
		return -DER_NOMEM;

	rc = read_config(nvme_conf, ctx);
	if (rc != 0)
		goto out;

	rc = find_daos_config_entry(ctx, method_name, &cfg);
	if (rc != 0)
		goto out;

	rc = spdk_json_decode_object(cfg.params, decoders, num_decoders, out);
	if (rc < 0) {
		D_ERROR("Failed to decode '%s' entry: %s)\n", method_name, spdk_strerror(-rc));
		D_GOTO(out, rc = -DER_INVAL);
	}

out:
	D_FREE(cfg.method);
	D_FREE(ctx->values);
	D_FREE(ctx->json_data);
	D_FREE(ctx);
	return rc;
}

/* Caller responsible for freeing json_config_ctx if returned non-NULL */
static int
decode_daos_array(const char *nvme_conf, const char *method_name,
		  spdk_json_decode_fn decode_entry_func, void *out, size_t max_size,
		  size_t *out_size, size_t stride)
{
	struct json_config_ctx *ctx;
	struct config_entry     cfg = {};
	int                     rc  = 0;

	D_ASSERT(nvme_conf != NULL);
	D_ASSERT(method_name != NULL);

	D_ALLOC_PTR(ctx);
	if (ctx == NULL)
		return -DER_NOMEM;

	rc = read_config(nvme_conf, ctx);
	if (rc != 0)
		goto out;

	rc = find_daos_config_entry(ctx, method_name, &cfg);
	if (rc != 0)
		goto out;

	rc = spdk_json_decode_array(cfg.params, decode_entry_func, out, max_size, out_size, stride);
	if (rc < 0) {
		D_ERROR("Failed to decode '%s' entry: %s)\n", method_name, spdk_strerror(-rc));
		D_GOTO(out, rc = -DER_INVAL);
	}

out:
	D_FREE(cfg.method);
	D_FREE(ctx->values);
	D_FREE(ctx->json_data);
	D_FREE(ctx);
	return rc;
}

static struct hotplug_filter_info hotplug_filter = {};

static bool
hotplug_filter_fn(const struct spdk_pci_addr *addr)
{
	size_t i;

	if (hotplug_filter.num_entries == 0) {
		D_DEBUG(DB_MGMT,
			"hotplug filter accept event on %04X:%02X, no entries configured\n",
			addr->domain, addr->bus);
		return true; /* allow all if no filter entries configured */
	}

	for (i = 0; i < hotplug_filter.num_entries; i++) {
		struct hotplug_filter_entry *entry = &hotplug_filter.entries[i];

		if (addr->domain == entry->domain && addr->bus >= entry->begin &&
		    addr->bus <= entry->end) {
			D_DEBUG(DB_MGMT, "hotplug filter accept event on %04X:%02X\n", addr->domain,
				addr->bus);
			return true;
		}
	}

	D_DEBUG(DB_MGMT, "hotplug filter refuse event on %04X:%02X\n", addr->domain, addr->bus);
	return false;
}

/**
 * Set hotplug PCI domain+bus-ID filter ranges in SPDK filter based on values read from JSON
 * config file. A device's hotplug event is accepted if it matches any configured entry; zero
 * entries (or no entry present in the config at all, e.g. VMD) means allow-all.
 *
 * \param[in]	nvme_conf	JSON config file path
 *
 * \returns	 Zero on success, negative on failure (DER)
 */
int
bio_set_hotplug_filter(const char *nvme_conf)
{
	int	rc;
	size_t  i;

	hotplug_filter = (struct hotplug_filter_info){};

	rc = decode_daos_array(nvme_conf, NVME_CONF_SET_HOTPLUG_RANGE, decode_hotplug_filter_entry,
			       hotplug_filter.entries, HOTPLUG_FILTER_MAX_ENTRIES,
			       &hotplug_filter.num_entries, sizeof(struct hotplug_filter_entry));
	if (rc != 0) {
		if (rc == JSON_NOT_FOUND)
			rc = 0;
		return rc;
	}

	for (i = 0; i < hotplug_filter.num_entries; i++) {
		struct hotplug_filter_entry *entry = &hotplug_filter.entries[i];

		D_INFO("'%s' entry %zu read from config: domain=%04X, bus-ids=%02X-%02X\n",
		       NVME_CONF_SET_HOTPLUG_RANGE, i, entry->domain, entry->begin, entry->end);
	}

	D_DEBUG(DB_MGMT, "calling spdk_nvme_pcie_set_hotplug_filter with %zu entries\n",
		hotplug_filter.num_entries);
	spdk_nvme_pcie_set_hotplug_filter(hotplug_filter_fn);

	return 0;
}

/**
 * Read acceleration properties from JSON config file to specify which acceleration engine to use
 * and selections of optional capabilities to enable.
 *
 * \param[in]	nvme_conf	JSON config file path
 *
 * \returns	 Zero on success, negative on failure (DER)
 */
int
bio_read_accel_props(const char *nvme_conf)
{
	struct accel_props_info  accel_props = {};
	int			 rc;

	rc = decode_daos_object(nvme_conf, NVME_CONF_SET_ACCEL_PROPS, accel_props_decoders,
				SPDK_COUNTOF(accel_props_decoders), &accel_props);
	if (rc != 0) {
		if (rc == JSON_NOT_FOUND)
			rc = 0;
		return rc;
	}

	D_INFO("'%s' read from config, setting: %s, capabilities: move=%s,crc=%s\n",
	       NVME_CONF_SET_ACCEL_PROPS, accel_props.engine,
	       CHK_FLAG(accel_props.opt_mask, NVME_ACCEL_FLAG_MOVE) ? "true" : "false",
	       CHK_FLAG(accel_props.opt_mask, NVME_ACCEL_FLAG_CRC) ? "true" : "false");

	/* TODO: do something useful with acceleration engine properties */

	return 0;
}

/**
 * Retrieve JSON config settings for option SPDK JSON-RPC server. Read flag to indicate whether to
 * enable the SPDK JSON-RPC server and the socket file address from the JSON config used to
 * initialize SPDK subsystems.
 *
 * \param[in]	nvme_conf	JSON config file path
 * \param[out]	enable		Flag to enable the RPC server
 * \param[out]	sock_addr	Path in which to create socket file
 *
 * \returns	 Zero on success, negative on failure (DER)
 */
int
bio_read_rpc_srv_settings(const char *nvme_conf, bool *enable, const char **sock_addr)
{
	struct rpc_srv_info      rpc_srv_settings = {};
	int			 rc;

	D_ASSERT(enable != NULL);
	D_ASSERT(sock_addr != NULL);
	D_ASSERT(*sock_addr == NULL);

	rc = decode_daos_object(nvme_conf, NVME_CONF_SET_SPDK_RPC_SERVER, rpc_srv_decoders,
				SPDK_COUNTOF(rpc_srv_decoders), &rpc_srv_settings);
	if (rc != 0) {
		if (rc == JSON_NOT_FOUND)
			rc = 0;
		return rc;
	}

	*enable = rpc_srv_settings.enable;
	*sock_addr = rpc_srv_settings.sock_addr;

	D_INFO("'%s' read from config: enabled=%d, addr %s\n", NVME_CONF_SET_SPDK_RPC_SERVER,
	       *enable, (char *)*sock_addr);

	return 0;
}

/**
 * Set output parameters based on JSON config settings for NVMe auto-faulty feature and threshold
 * criteria.
 *
 * \param[in]	nvme_conf	JSON config file path
 * \param[out]	enable		Flag to enable the auto-faulty feature
 * \param[out]	max_io_errs	Max IO errors (threshold) before marking as faulty
 * \param[out]	max_csum_errs	Max checksum errors (threshold) before marking as faulty
 *
 * \returns	 Zero on success, negative on failure (DER)
 */
int
bio_read_auto_faulty_criteria(const char *nvme_conf, bool *enable, uint32_t *max_io_errs,
			      uint32_t *max_csum_errs)
{
	struct auto_faulty_info auto_faulty_criteria = {};
	int                     rc;

	D_ASSERT(enable != NULL);
	D_ASSERT(max_io_errs != NULL);
	D_ASSERT(max_csum_errs != NULL);

	rc = decode_daos_object(nvme_conf, NVME_CONF_SET_AUTO_FAULTY, auto_faulty_decoders,
				SPDK_COUNTOF(auto_faulty_decoders), &auto_faulty_criteria);
	if (rc != 0) {
		if (rc == JSON_NOT_FOUND) {
			rc             = 0;
			D_DEBUG(DB_MGMT, "bdev auto-faulty criteria not set in config\n");
		}
		return rc;
	}

	*enable = auto_faulty_criteria.enable;
	if (*enable == false) {
		*max_io_errs   = UINT32_MAX;
		*max_csum_errs = UINT32_MAX;
		D_DEBUG(DB_MGMT, "bdev auto-faulty criteria disabled\n");
		return 0;
	}

	*max_io_errs = auto_faulty_criteria.max_io_errs;
	if (*max_io_errs == 0)
		*max_io_errs = UINT32_MAX;
	*max_csum_errs = auto_faulty_criteria.max_csum_errs;
	if (*max_csum_errs == 0)
		*max_csum_errs = UINT32_MAX;

	D_INFO("NVMe auto faulty is %s. Criteria: max_io_errs:%u, max_csum_errs:%u\n",
	       *enable ? "enabled" : "disabled", *max_io_errs, *max_csum_errs);

	return 0;
}

struct json_bdev_nvme_ctx {
	struct spdk_json_val *pci_address;
	struct spdk_json_val *ctrlr_data;
	struct spdk_json_val *ns_data;
	struct spdk_json_val *values;
	size_t                values_cnt;
};

static struct spdk_json_object_decoder nvme_decoders[] = {
    {"pci_address", offsetof(struct json_bdev_nvme_ctx, pci_address), cap_string},
    {"ctrlr_data", offsetof(struct json_bdev_nvme_ctx, ctrlr_data), cap_object, false},
    {"ns_data", offsetof(struct json_bdev_nvme_ctx, ns_data), cap_object, false}};

static struct spdk_json_object_decoder nvme_ctrlr_decoders[] = {
    {"model_number", offsetof(struct nvme_ctrlr_t, model), spdk_json_decode_string},
    {"serial_number", offsetof(struct nvme_ctrlr_t, serial), spdk_json_decode_string},
    {"firmware_revision", offsetof(struct nvme_ctrlr_t, fw_rev), spdk_json_decode_string},
    {"vendor_id", offsetof(struct nvme_ctrlr_t, vendor_id), spdk_json_decode_string}};

static struct spdk_json_object_decoder nvme_ns_decoders[] = {
    {"id", offsetof(struct nvme_ns_t, id), spdk_json_decode_uint32}};

/**
 * Fetch bdev controller parameters from spdk_bdev_dump_info_json output.
 *
 * \param[out] *b_info		Device info struct to populate
 * \param[in]	json		Raw JSON to parse
 * \param[in]	json_size	Number of JSON chars
 *
 * \returns	 Zero on success, negative on failure (DER)
 */
int
bio_decode_bdev_params(struct bio_dev_info *b_info, const void *json, int json_size)
{
	char                      *tmp       = NULL;
	char                      *end1      = NULL;
	ssize_t                    rc        = 0;
	char                      *json_data = NULL;
	struct json_bdev_nvme_ctx *ctx;
	void                      *end;

	D_ASSERT(b_info != NULL);
	D_ASSERT(b_info->bdi_ctrlr != NULL);
	D_ASSERT(b_info->bdi_ctrlr->nss != NULL);
	D_ASSERT(json != NULL);
	D_ASSERT(json_size > 0);

	/* Check input is null-terminated */
	if (strnlen(json, JSON_MAX_CHARS) == JSON_MAX_CHARS)
		return -DER_INVAL;

	/* Trim chars to get single valid "nvme" object from array. */
	tmp = strstr(json, "{");
	if (tmp == NULL)
		return -DER_INVAL;
	end1 = strchr(tmp, ']');
	if (end1 == NULL)
		return -DER_INVAL;

	/* Copy input JSON so we don't mutate the original. */
	D_STRNDUP(json_data, tmp, end1 - tmp);
	if (json_data == NULL)
		return -DER_NOMEM;
	json_data[end1 - tmp - 1] = '\0';

	D_ALLOC_PTR(ctx);
	if (ctx == NULL)
		D_GOTO(free_json, rc = -DER_NOMEM);

	/* Calculate number of values in tree before mem alloc. */
	rc = spdk_json_parse(json_data, strnlen(json_data, json_size), NULL, 0, &end,
			     SPDK_JSON_PARSE_FLAG_ALLOW_COMMENTS);
	if (rc < 0) {
		D_ERROR("Parsing bdev-nvme dump failed: %s\n", spdk_strerror(-rc));
		D_GOTO(free_ctx, rc = -DER_INVAL);
	}

	ctx->values_cnt = rc;
	D_ALLOC_ARRAY(ctx->values, ctx->values_cnt);
	if (ctx->values == NULL)
		D_GOTO(free_ctx, rc = -DER_NOMEM);

	/* Populate tree of keys and values from JSON. */
	rc = spdk_json_parse(json_data, strnlen(json_data, json_size), ctx->values, ctx->values_cnt,
			     &end, SPDK_JSON_PARSE_FLAG_ALLOW_COMMENTS);
	if (rc < 0) {
		D_ERROR("Parsing bdev-nvme dump failed: %s\n", spdk_strerror(-rc));
		D_GOTO(free_values, rc = -DER_INVAL);
	}
	if (rc != ctx->values_cnt) {
		D_ERROR("Parsing bdev-nvme dump failed, want %zd values got %zd\n", ctx->values_cnt,
			rc);
		D_GOTO(free_values, rc = -DER_INVAL);
	}

	rc = spdk_json_decode_object_relaxed(ctx->values, nvme_decoders,
					     SPDK_COUNTOF(nvme_decoders), ctx);
	if (rc < 0) {
		D_ERROR("Failed to decode nvme entry (%s)\n", spdk_strerror(-rc));
		D_GOTO(free_values, rc = -DER_INVAL);
	}

	D_ASSERT(ctx->pci_address != NULL);
	D_ASSERT(ctx->ctrlr_data != NULL);
	D_ASSERT(ctx->ns_data != NULL);

	rc = spdk_json_decode_string(ctx->pci_address, &b_info->bdi_traddr);
	if (rc < 0) {
		D_ERROR("Failed to decode string value for pci_address: %s\n", spdk_strerror(-rc));
		D_GOTO(free_values, rc = -DER_INVAL);
	}

	rc = spdk_json_decode_object_relaxed(ctx->ctrlr_data, nvme_ctrlr_decoders,
					     SPDK_COUNTOF(nvme_ctrlr_decoders), b_info->bdi_ctrlr);
	if (rc < 0) {
		D_ERROR("Failed to decode nvme ctrlr_data entry (%s)\n", spdk_strerror(-rc));
		D_GOTO(free_values, rc = -DER_INVAL);
	}

	rc = spdk_json_decode_object_relaxed(
	    ctx->ns_data, nvme_ns_decoders, SPDK_COUNTOF(nvme_ns_decoders), b_info->bdi_ctrlr->nss);
	if (rc < 0) {
		D_ERROR("Failed to decode nvme ns_data entry (%s)\n", spdk_strerror(-rc));
		D_GOTO(free_values, rc = -DER_INVAL);
	}

	rc = 0;
free_values:
	D_FREE(ctx->values);
free_ctx:
	D_FREE(ctx);
free_json:
	D_FREE(json_data);

	return rc;
}
