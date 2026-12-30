/**
 * (C) Copyright 2019-2021 Intel Corporation.
 * (C) Copyright 2025-2026 Hewlett Packard Enterprise Development LP
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */

#include <stdarg.h>
#include <stddef.h>
#include <setjmp.h>
#include <cmocka.h>

#include <gurt/types.h>
#include <spdk/stdinc.h>
#include <spdk/nvme.h>
#include <spdk/env.h>
#include "nvme_internal.h"

#include "../include/nvme_control_common.h"
#include "../include/nvme_control.h"

#if D_HAS_WARNING(4, "-Wframe-larger-than=")
	#pragma GCC diagnostic ignored "-Wframe-larger-than="
#endif

#define MAX_MOCK_PCI_DEVS 16

static struct ret_t	*test_ret;
static int               mock_pci_dev_count;

/**
 * ==============================
 * nvme_control mock functions
 * ==============================
 */

static int
mock_get_health_logs(struct spdk_nvme_ctrlr *ctrlr,
		     struct health_entry *health)
{
	struct spdk_nvme_health_information_page hp;

	memset(&hp, 0, sizeof(hp));
	health->page = hp;

	(void)ctrlr;
	return 0;
}

/**
 * ===================
 * SPDK mock functions
 * ===================
 */

static int
mock_spdk_nvme_probe_ok(const struct spdk_nvme_transport_id *trid,
			void *cb_ctx, spdk_nvme_probe_cb pcb,
			spdk_nvme_attach_cb acb,
			spdk_nvme_remove_cb rcb)
{
	(void)trid;
	(void)cb_ctx;
	(void)pcb;
	(void)acb;
	(void)rcb;
	return 0;
}

static int
mock_spdk_nvme_probe_fail(const struct spdk_nvme_transport_id *trid,
			  void *cb_ctx, spdk_nvme_probe_cb pcb,
			  spdk_nvme_attach_cb acb,
			  spdk_nvme_remove_cb rcb)
{
	(void)trid;
	(void)cb_ctx;
	(void)pcb;
	(void)acb;
	(void)rcb;
	return -1;
}

static int
mock_copy_ctrlr_data(struct nvme_ctrlr_t *ctrlr, const struct spdk_nvme_ctrlr_data *cdata)
{
	(void)ctrlr;
	(void)cdata;
	return 0;
}

/*
 * Return a unique device per call from a static local pool (indexed by
 * mock_pci_dev_count, reset in teardown).
 */
static struct spdk_pci_device *
mock_spdk_nvme_ctrlr_get_pci_device(struct spdk_nvme_ctrlr *ctrlr)
{
	static struct spdk_pci_device devs[MAX_MOCK_PCI_DEVS];

	(void)ctrlr;
	assert_true(mock_pci_dev_count < MAX_MOCK_PCI_DEVS);
	return &devs[mock_pci_dev_count++];
}

static int
mock_spdk_pci_device_get_numa_id(struct spdk_pci_device *dev)
{
	(void)dev;
	return 1;
}

static const char *
mock_spdk_pci_device_get_type(const struct spdk_pci_device *dev)
{
	(void)dev;
	return "pci";
}

/**
 * ===================
 * Test functions
 * ===================
 */

static void
attach_mock_controllers(void)
{
	struct spdk_nvme_ctrlr_opts	opts = {};
	struct spdk_nvme_transport_id	trid1 = {};
	struct spdk_nvme_transport_id	trid2 = {};
	struct spdk_nvme_ctrlr		ctrlr1;
	struct spdk_nvme_ctrlr		ctrlr2;
	struct ctrlr_entry	       *entry1;
	struct ctrlr_entry	       *entry2;

	memset(&ctrlr1, 0, sizeof(struct spdk_nvme_ctrlr));
	snprintf(ctrlr1.trid.traddr, sizeof(ctrlr1.trid.traddr),
		 "0000:01:00.0");
	ctrlr1.trid.trtype = SPDK_NVME_TRANSPORT_PCIE;
	memset(&ctrlr2, 0, sizeof(struct spdk_nvme_ctrlr));
	snprintf(ctrlr2.trid.traddr, sizeof(ctrlr2.trid.traddr),
		 "0000:02:00.0");
	ctrlr2.trid.trtype = SPDK_NVME_TRANSPORT_PCIE;

	memset(&trid1, 0, sizeof(trid1));
	trid1.trtype = SPDK_NVME_TRANSPORT_PCIE;
	snprintf(trid1.traddr, sizeof(trid1.traddr),
		 "0000:01:00.0");
	memset(&trid2, 0, sizeof(trid2));
	trid2.trtype = SPDK_NVME_TRANSPORT_PCIE;
	snprintf(trid2.traddr, sizeof(trid2.traddr),
		 "0000:02:00.0");

	/* attach_cb gets called with matching trid & ctrlr.trid by probe for
	 * each controller on the bus
	 */
	assert_null(g_controllers);
	attach_cb(NULL, &trid1, &ctrlr1, &opts);
	assert_non_null(g_controllers);
	entry1 = g_controllers;
	attach_cb(NULL, &trid2, &ctrlr2, &opts);
	assert_non_null(g_controllers);
	entry2 = g_controllers;
	assert_ptr_not_equal(entry1, entry2);
}

static void
test_discover_null_controllers(void **state)
{
	(void)state; /*unused*/

	test_ret = _discover(&mock_spdk_nvme_probe_ok, false,
			     &mock_get_health_logs);
	assert_int_equal(test_ret->rc, 0);

	assert_null(test_ret->ctrlrs);
}

static void
test_discover_set_controllers(void **state)
{
	(void)state; /*unused*/

	g_controllers = malloc(sizeof(struct ctrlr_entry));
	g_controllers->ctrlr = NULL;
	g_controllers->nss = NULL;
	g_controllers->health = NULL;
	g_controllers->next = NULL;

	test_ret = _discover(&mock_spdk_nvme_probe_ok, false,
			     &mock_get_health_logs);
	assert_int_equal(test_ret->rc, 0);

	assert_null(test_ret->ctrlrs);
}

static void
test_discover_probe_fail(void **state)
{
	(void)state; /*unused*/

	g_controllers = malloc(sizeof(struct ctrlr_entry));
	g_controllers->ctrlr = NULL;
	g_controllers->nss = NULL;
	g_controllers->health = NULL;
	g_controllers->next = NULL;

	test_ret = _discover(&mock_spdk_nvme_probe_fail, false,
			     &mock_get_health_logs);
	assert_int_equal(test_ret->rc, -1);

	assert_null(test_ret->ctrlrs);
}

static void
test_collect(void **state)
{
	(void)state;

	attach_mock_controllers();

	test_ret = init_ret();

	assert_null(test_ret->ctrlrs);
	_collect(test_ret, &mock_copy_ctrlr_data, &mock_spdk_nvme_ctrlr_get_pci_device,
		 &mock_spdk_pci_device_get_numa_id, &mock_spdk_pci_device_get_type);

	if (test_ret->rc != 0)
		fprintf(stderr, "collect err: %s\n", test_ret->info);
	assert_int_equal(test_ret->rc, 0);
	assert_non_null(test_ret->ctrlrs);
	assert_string_equal(test_ret->ctrlrs->pci_addr, "0000:01:00.0");
	assert_non_null(test_ret->ctrlrs->next);
	assert_string_equal(test_ret->ctrlrs->next->pci_addr, "0000:02:00.0");
	assert_null(test_ret->ctrlrs->next->next);
}

static void
test_get_controller(void **state)
{
	int			 rc;
	struct spdk_pci_addr	 pci_addr;
	struct ctrlr_entry	*entry = NULL;
	char			*addr1 = "0000:01:00.0";
	char			*addr2 = "0000:02:00.0";
	char			*addr3 = "0000:03:00.0";

	entry = g_controllers;

	(void)state;

	attach_mock_controllers();

	/* check mismatch fails */
	rc = get_controller(&entry, addr2);
	assert_int_equal(rc, 0);
	rc = spdk_pci_addr_parse(&pci_addr, addr1);
	assert_int_equal(rc, 0);
	rc = spdk_pci_addr_compare(&entry->pci_addr, &pci_addr);
	assert_int_equal(rc, 1);

	/* check 2nd ctrlr is found */
	rc = get_controller(&entry, addr2);
	assert_int_equal(rc, 0);
	rc = spdk_pci_addr_parse(&pci_addr, addr2);
	assert_int_equal(rc, 0);
	rc = spdk_pci_addr_compare(&entry->pci_addr, &pci_addr);
	assert_int_equal(rc, 0);

	/* non-existent address should not be found */
	rc = get_controller(&entry, addr3);
	assert_int_equal(rc, -NVMEC_ERR_CTRLR_NOT_FOUND);

	/* check 1st ctrlr is found */
	rc = get_controller(&entry, addr1);
	assert_int_equal(rc, 0);
	rc = spdk_pci_addr_parse(&pci_addr, addr1);
	assert_return_code(rc, 0);
	rc = spdk_pci_addr_compare(&entry->pci_addr, &pci_addr);
	assert_return_code(rc, 0);
}

/*
 * This test should be run with ASan to detect the memory leak fixed by DAOS-19019. It verifies
 * that the opts.pci_allowed buffer built by opts_add_pci_addr() is freed before daos_spdk_init()
 * returns.
 */
static void
test_daos_spdk_init_pci_freed(void **state)
{
	char *pcil[] = {"0000:01:00.0"};

	(void)state;

	test_ret = daos_spdk_init(0, NULL, 1, pcil, 0);
	/* spdk_env_init() is expected to fail in a unit-test context (no hugepages) */
	assert_non_null(test_ret);
}

/*
 * This test should be run with ASan to detect the memory leak fixed by DAOS-19019. It verifies
 * that pci_addr is freed by teardown via clean_ret() -> free_ctrlr_fields().
 */
static void
test_collect_pci_addr_freed(void **state)
{
	(void)state;

	/*
	 * Inject two mock controllers and drive _collect() via function pointers instead of real
	 * SPDK calls.
	 */
	attach_mock_controllers();
	test_ret = init_ret();
	_collect(test_ret, &mock_copy_ctrlr_data, &mock_spdk_nvme_ctrlr_get_pci_device,
		 &mock_spdk_pci_device_get_numa_id, &mock_spdk_pci_device_get_type);
	assert_int_equal(test_ret->rc, 0);
	assert_non_null(test_ret->ctrlrs);
	assert_non_null(test_ret->ctrlrs->pci_addr);
	assert_non_null(test_ret->ctrlrs->next->pci_addr);
}

static int
setup(void **state)
{
	assert_null(test_ret);
	assert_null(g_controllers);

	return 0;
}


static int
teardown(void **state)
{
	clean_ret(test_ret);
	free(test_ret);
	test_ret = NULL;
	cleanup(false);
	mock_pci_dev_count = 0;

	return 0;
}

int
main(void)
{
	const struct CMUnitTest tests[] = {
	    cmocka_unit_test_setup_teardown(test_discover_null_controllers, setup, teardown),
	    cmocka_unit_test_setup_teardown(test_discover_set_controllers, setup, teardown),
	    cmocka_unit_test_setup_teardown(test_discover_probe_fail, setup, teardown),
	    cmocka_unit_test_setup_teardown(test_collect, setup, teardown),
	    cmocka_unit_test_setup_teardown(test_get_controller, setup, teardown),
	    cmocka_unit_test_setup_teardown(test_daos_spdk_init_pci_freed, setup, teardown),
	    cmocka_unit_test_setup_teardown(test_collect_pci_addr_freed, setup, teardown),
	};

	return cmocka_run_group_tests_name("control_nvme_control_ut", tests,
					   NULL, NULL);
}
