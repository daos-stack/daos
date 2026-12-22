'''
  (C) Copyright 2026 Hewlett Packard Enterprise Development LP

  SPDX-License-Identifier: BSD-2-Clause-Patent
'''
import ctypes
import random
import time

from apricot import TestWithServers
from pydaos.raw import daos_cref

DAOS_PC_RW = 2
DER_NO_HDL = 1002


class PoolConnectMany(TestWithServers):
    """Test a pool with many pool handles.

    :avocado: recursive
    """

    def __init__(self, *args, **kwargs):
        """Initialize a PoolConnectMany object."""
        super().__init__(*args, **kwargs)
        self.libdaos = None
        self.handles = None

    def _log_progress(self, label, done, count, start):
        """Log progress every 5000 operations and at the end."""
        if done % 5000 == 0 or done == count:
            self.log.info("%s: %d/%d in %.1f s", label, done, count, time.time() - start)

    def _connect(self, count):
        """Connect count pool handles, without requesting pool info.

        Returns:
            float: elapsed time in seconds
        """
        pool = self.pool.identifier.encode()
        group = self.server_group.encode()
        self.handles = (ctypes.c_uint64 * count)()
        start = time.time()
        for index in range(count):
            rc = self.libdaos.daos_pool_connect(
                pool, group, ctypes.c_uint(DAOS_PC_RW),
                ctypes.byref(self.handles, index * ctypes.sizeof(ctypes.c_uint64)), None, None)
            if rc != 0:
                self.fail(f"Pool connect {index} failed: {rc}")
            self._log_progress("connect", index + 1, count, start)
        return time.time() - start

    def _disconnect(self):
        """Disconnect all pool handles, including evicted ones.

        Returns:
            float: elapsed time in seconds
        """
        count = len(self.handles)
        start = time.time()
        for index in range(count):
            rc = self.libdaos.daos_pool_disconnect(ctypes.c_uint64(self.handles[index]), None)
            if rc != 0:
                self.fail(f"Pool disconnect {index} failed: {rc}")
            self._log_progress("disconnect", index + 1, count, start)
        return time.time() - start

    def _query(self, index):
        """Query the pool using handle index.

        Returns:
            tuple: (rc, pool service leader rank, elapsed time in seconds)
        """
        info = daos_cref.PoolInfo()
        info.pi_bits = ctypes.c_ulong(0)
        start = time.time()
        rc = self.libdaos.daos_pool_query(
            ctypes.c_uint64(self.handles[index]), None, ctypes.byref(info), None, None)
        return rc, info.pi_leader, time.time() - start

    def test_pool_connect_many(self):
        """Test pool service leader switch and handle eviction with many pool handles.

        Test Description:
            Connect many handles to a pool, stop the pool service leader, and
            verify that the new leader serves the existing handles promptly and steadily. Then
            evict all handles with dmg and verify that the handles are no longer valid.
            See DAOS-20172 and DAOS-20249.

        :avocado: tags=all,full_regression
        :avocado: tags=hw,medium
        :avocado: tags=pool,pool_connect
        :avocado: tags=PoolConnectMany,test_pool_connect_many
        """
        handles = self.params.get("handles", "/run/test/*")
        connect_timeout = self.params.get("connect_timeout", "/run/test/*")
        failover_timeout = self.params.get("failover_timeout", "/run/test/*")
        stable_window = self.params.get("stable_window", "/run/test/*")
        query_bound = self.params.get("query_bound", "/run/test/*")
        samples = self.params.get("samples", "/run/test/*", 100)

        self.libdaos = self.context.libdaos
        self.pool = self.get_pool()
        # On failure, leave the handles to the forced pool destroy in tearDown, since
        # disconnecting them one by one may block for a long time.

        self.log_step(f"Connect {handles} pool handles")
        elapsed = self._connect(handles)
        self.log.info("Connected %d handles in %.1f s", handles, elapsed)
        if elapsed > connect_timeout:
            self.fail(f"Connecting {handles} handles took {elapsed:.1f} s > {connect_timeout} s")

        self.log_step("Stop the pool service leader")
        rc, leader, _ = self._query(0)
        if rc != 0:
            self.fail(f"Pool query failed: {rc}")
        self.log.info("Pool service leader before stopping: %d", leader)
        rc = self.libdaos.daos_pool_stop_svc(ctypes.c_uint64(self.handles[0]), None)
        if rc != 0:
            self.fail(f"daos_pool_stop_svc failed: {rc}")

        self.log_step("Verify that a new leader serves the existing handles")
        start = time.time()
        while True:
            rc, new_leader, _ = self._query(handles - 1)
            if rc == 0:
                break
            if time.time() - start > failover_timeout:
                self.fail(f"Pool query still failing after {failover_timeout} s: {rc}")
            self.log.info("Pool query returned %d; retrying", rc)
            time.sleep(1)
        self.log.info("Pool query succeeded %.1f s after stopping the leader; new leader: %d",
                      time.time() - start, new_leader)
        if new_leader == leader:
            self.fail(f"Pool service leader is still {leader}")

        # Pool queries report the leader rank but not its term. A query that fails or is slow
        # also catches leadership changes that re-elect the same rank.
        self.log_step(f"Verify that leader {new_leader} remains stable for {stable_window} s")
        end = time.time() + stable_window
        while time.time() < end:
            rc, current, duration = self._query(0)
            if rc != 0 or current != new_leader or duration > query_bound:
                self.fail(f"Pool query returned {rc} with leader {current} in {duration:.1f} s")
            time.sleep(1)

        self.log_step("Create and destroy a container with a new connection")
        container = self.get_container(self.pool)
        container.destroy()

        self.log_step("Evict all pool handles with dmg")
        start = time.time()
        self.pool.evict()
        self.log.info("dmg pool evict took %.1f s", time.time() - start)

        self.log_step("Verify that the pool handles have been evicted")
        indexes = {0, handles - 1} | set(random.sample(range(handles), samples))  # nosec
        for index in sorted(indexes):
            rc, _, _ = self._query(index)
            if rc != -DER_NO_HDL:
                self.fail(f"Pool query with evicted handle {index} returned {rc}, "
                          f"expected {-DER_NO_HDL}")
        self.pool.query()

        self.log_step("Release the evicted pool handles")
        self.log.info("Released %d handles in %.1f s", handles, self._disconnect())
        self.log.info("Test passed")
