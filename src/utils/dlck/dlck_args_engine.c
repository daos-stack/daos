/**
 * (C) Copyright 2025-2026 Hewlett Packard Enterprise Development LP
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */

#include <string.h>
#include <stdbool.h>
#include <argp.h>

#include "dlck_args.h"

static struct argp_option args_engine_options[] = {
    {"pinned_numa_node", KEY_ENGINE_NUMA_NODE, 0, 0,
     "Bind to cores within the specified NUMA node.", GROUP_OPTIONS},
    {"mem_size", KEY_ENGINE_MAX_DMA_BUF_SIZE, "N", 0,
     "Maximum DMA buffer size. Default: " STRINGIFY(DLCK_DEFAULT_MAX_DMA_BUF_SIZE) "."},
    {"hugepage_size", KEY_ENGINE_HUGEPAGE_SIZE, "N", 0,
     "Passes the configured hugepage size(2MB or 1GB). Default: " STRINGIFY(
	 DLCK_DEFAULT_NVME_HUGEPAGE_SIZE) "."},
    {"targets", KEY_ENGINE_TARGETS, "N", 0,
     "Number of targets to use. Default: " STRINGIFY(DLCK_DEFAULT_TARGETS) "."},
    {"storage", KEY_ENGINE_STORAGE, "PATH", 0, "Storage path."},
    {"nvme", KEY_ENGINE_NVME, "PATH", 0, "NVMe config file."},
    {"no_nvme", KEY_ENGINE_NO_NVME, 0, 0, "Run without an NVMe config file."},
    {0}};

static void
args_engine_init(struct dlck_args_engine *args)
{
	memset(args, 0, sizeof(*args));
	/** set defaults */
	args->max_dma_buf_size   = DLCK_DEFAULT_MAX_DMA_BUF_SIZE;
	args->nvme_hugepage_size = DLCK_DEFAULT_NVME_HUGEPAGE_SIZE;
	args->targets            = DLCK_DEFAULT_TARGETS;
}

static int
args_engine_check(struct argp_state *state, struct dlck_args_engine *args)
{
	if (args->storage_path == NULL) {
		RETURN_FAIL(state, EINVAL, "Storage path not provided");
	}

	if (args->nvme_conf == NULL && !args->no_nvme) {
		RETURN_FAIL(state, EINVAL, "Either --nvme or --no_nvme must be provided");
	}

	if (args->nvme_conf != NULL && args->no_nvme) {
		RETURN_FAIL(state, EINVAL, "--nvme and --no_nvme are mutually exclusive");
	}

	if (d_fault_inject_is_enabled()) {
		if (args->targets > 1) {
			RETURN_FAIL(state, EINVAL,
				    "Fault injection requires targets == 1, actual targets == %u",
				    args->targets);
		}
	}

	return 0;
}

error_t
args_engine_parser(int key, char *arg, struct argp_state *state)
{
	struct dlck_args_engine *args = state->input;
	int                      rc   = 0;

	/** state changes */
	switch (key) {
	case ARGP_KEY_INIT:
		args_engine_init(args);
		return 0;
	case ARGP_KEY_END:
		return args_engine_check(state, args);
	case ARGP_KEY_SUCCESS:
	case ARGP_KEY_FINI:
		return 0;
	}

	/** options */
	switch (key) {
	case KEY_ENGINE_NUMA_NODE:
		rc = parse_unsigned(arg, &args->numa_node, state);
		break;
	case KEY_ENGINE_MAX_DMA_BUF_SIZE:
		rc = parse_unsigned(arg, &args->max_dma_buf_size, state);
		break;
	case KEY_ENGINE_HUGEPAGE_SIZE:
		rc = parse_unsigned(arg, &args->nvme_hugepage_size, state);
		break;
	case KEY_ENGINE_TARGETS:
		rc = parse_unsigned(arg, &args->targets, state);
		break;
	case KEY_ENGINE_STORAGE:
		args->storage_path = arg;
		break;
	case KEY_ENGINE_NVME:
		args->nvme_conf = arg;
		break;
	case KEY_ENGINE_NO_NVME:
		args->no_nvme = true;
		break;
	default:
		return ARGP_ERR_UNKNOWN;
	}

	return rc;
}

struct argp argp_engine = {args_engine_options, args_engine_parser, NULL, NULL, NULL};
