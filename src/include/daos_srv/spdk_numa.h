/**
 * (C) Copyright 2026 Volumez LTD.
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */

/**
 * Where DPDK's main lcore runs, shared by the engine and daos_server_helper.
 *
 * When SPDK asks DPDK for memory without naming a NUMA node (NVMe queues, every TRIM), DPDK takes
 * it from its main lcore's node. Left at the default, the main lcore is CPU 0, whose node may have
 * no hugepages.
 */

#ifndef __DAOS_SRV_SPDK_NUMA_H__
#define __DAOS_SRV_SPDK_NUMA_H__

#include <sched.h>
#include <stdio.h>
#include <numa.h>
#include <spdk/env.h>

/** Size of the lcore map buffer passed to daos_spdk_opts_set_main_core() */
#define DAOS_SPDK_LCORE_MAP_LEN 16

/** Fill CPUS with the CPUs of NUMA node NODE that this thread may run on; empty if NODE < 0. */
static inline void
daos_numa_get_allowed_cpus(int node, cpu_set_t *cpus)
{
	cpu_set_t allowed;
	int       cpu;

	CPU_ZERO(cpus);
	if (node < 0 || numa_available() < 0 ||
	    sched_getaffinity(0, sizeof(allowed), &allowed) != 0)
		return;

	for (cpu = 0; cpu < CPU_SETSIZE; cpu++)
		if (CPU_ISSET(cpu, &allowed) && numa_node_of_cpu(cpu) == node)
			CPU_SET(cpu, cpus);
}

/**
 * Start DPDK's main lcore on the first CPU in CPUS; OPTS are left as they are if CPUS is empty.
 * LCORE_MAP holds DAOS_SPDK_LCORE_MAP_LEN bytes and must outlive spdk_env_init().
 */
static inline void
daos_spdk_opts_set_main_core(struct spdk_env_opts *opts, char *lcore_map, const cpu_set_t *cpus)
{
	int cpu = 0;

	while (cpu < CPU_SETSIZE && !CPU_ISSET(cpu, cpus))
		cpu++;
	if (cpu == CPU_SETSIZE)
		return;

	/*
	 * "0@<cpu>" runs DPDK's lcore 0 on CPU cpu. DPDK lcore ids must be below 128,
	 * so lcore 0 works for any CPU number; core_mask "[<cpu>]" would fail past 127.
	 */
	snprintf(lcore_map, DAOS_SPDK_LCORE_MAP_LEN, "0@%d", cpu);
	opts->lcore_map = lcore_map;
	opts->core_mask = NULL; /* SPDK rejects core_mask and lcore_map together */
}

#endif /* __DAOS_SRV_SPDK_NUMA_H__ */
