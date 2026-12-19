/*
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
/**
 * This file is part of CaRT testing: bulk handles on device (GPU) memory.
 *
 * The tests need memory device support (D_MEM_DEVICE=1), a GPU runtime (CUDA or ROCm) with a
 * device, and a transport that registers device memory (D_PROVIDER, D_INTERFACE, D_DOMAIN).
 * They are skipped without D_MEM_DEVICE or a GPU.
 */
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <stddef.h>
#include <setjmp.h>
#include <dlfcn.h>

#include <cmocka.h>

#include <cart/api.h>
#include <gurt/common.h>

#define MEM_BUF_SIZE (1 << 20)

/* GPU runtimes are loaded at run time so that the test has no GPU build dependency */
struct gpu_rt {
	d_mem_type_t type;
	const char  *libs[2];
	const char  *get_count;
	const char  *malloc_dev;
	const char  *free_dev;
};

static const struct gpu_rt gpu_rts[] = {
    {D_MEM_TYPE_CUDA,
     {"libcudart.so.12", "libcudart.so"},
     "cudaGetDeviceCount",
     "cudaMalloc",
     "cudaFree"},
    {D_MEM_TYPE_ROCM, {"libamdhip64.so", NULL}, "hipGetDeviceCount", "hipMalloc", "hipFree"},
};

static struct {
	bool  ready;
	void *handle;
	int (*malloc_dev)(void **ptr, size_t size);
	int (*free_dev)(void *ptr);
	d_mem_dev_t   mem_dev;
	void         *buf;
	crt_context_t ctx;
} mem_test;

static bool
gpu_rt_load(const struct gpu_rt *rt)
{
	int (*get_count)(int *count);
	int   count  = 0;
	void *handle = NULL;
	int   i;

	for (i = 0; i < ARRAY_SIZE(rt->libs) && handle == NULL; i++) {
		if (rt->libs[i] != NULL)
			handle = dlopen(rt->libs[i], RTLD_NOW);
	}
	if (handle == NULL)
		return false;

	get_count           = dlsym(handle, rt->get_count);
	mem_test.malloc_dev = dlsym(handle, rt->malloc_dev);
	mem_test.free_dev   = dlsym(handle, rt->free_dev);
	if (get_count == NULL || mem_test.malloc_dev == NULL || mem_test.free_dev == NULL ||
	    get_count(&count) != 0 || count <= 0) {
		dlclose(handle);
		return false;
	}

	mem_test.handle          = handle;
	mem_test.mem_dev.md_type = rt->type;
	/* the runtime allocates on its current device, which is device 0 by default */
	mem_test.mem_dev.md_device_id = 0;
	return true;
}

static int
mem_test_setup(void **state)
{
	int i;
	int rc;

	if (getenv("D_MEM_DEVICE") == NULL) {
		print_message("D_MEM_DEVICE is not set, tests are skipped\n");
		return 0;
	}

	for (i = 0; i < ARRAY_SIZE(gpu_rts); i++) {
		if (gpu_rt_load(&gpu_rts[i]))
			break;
	}
	if (i == ARRAY_SIZE(gpu_rts)) {
		print_message("no GPU runtime or device, tests are skipped\n");
		return 0;
	}

	rc = mem_test.malloc_dev(&mem_test.buf, MEM_BUF_SIZE);
	if (rc != 0 || mem_test.buf == NULL) {
		print_message("cannot allocate device memory: %d\n", rc);
		return -1;
	}

	rc = crt_init(NULL, 0);
	if (rc != 0) {
		print_message("crt_init() failed: " DF_RC "\n", DP_RC(rc));
		return -1;
	}

	rc = crt_context_create(&mem_test.ctx);
	if (rc != 0) {
		print_message("crt_context_create() failed: " DF_RC "\n", DP_RC(rc));
		crt_finalize();
		return -1;
	}

	mem_test.ready = true;
	return 0;
}

static int
mem_test_teardown(void **state)
{
	if (mem_test.ready) {
		crt_context_destroy(mem_test.ctx, true);
		crt_finalize();
	}
	if (mem_test.buf != NULL)
		mem_test.free_dev(mem_test.buf);
	if (mem_test.handle != NULL)
		dlclose(mem_test.handle);
	return 0;
}

/** D_MEM_DEVICE is seen by CaRT. */
static void
test_mem_device_check(void **state)
{
	if (!mem_test.ready)
		skip();

	assert_int_equal(crt_mem_device_check(), 0);
}

/** A bulk handle on device memory is created, and freed. */
static void
test_bulk_device(void **state)
{
	d_sg_list_t sgl;
	d_iov_t     iov;
	crt_bulk_t  bulk = CRT_BULK_NULL;
	int         rc;

	if (!mem_test.ready)
		skip();

	d_iov_set(&iov, mem_test.buf, MEM_BUF_SIZE);
	sgl.sg_nr     = 1;
	sgl.sg_nr_out = 0;
	sgl.sg_iovs   = &iov;

	rc = crt_bulk_create_with_mdev(mem_test.ctx, &sgl, CRT_BULK_RW, &mem_test.mem_dev, &bulk);
	assert_int_equal(rc, 0);
	assert_non_null(bulk);

	rc = crt_bulk_free(bulk);
	assert_int_equal(rc, 0);
}

int
main(int argc, char **argv)
{
	const struct CMUnitTest tests[] = {
	    cmocka_unit_test(test_mem_device_check),
	    cmocka_unit_test(test_bulk_device),
	};

	return cmocka_run_group_tests_name("utest_mem", tests, mem_test_setup, mem_test_teardown);
}
