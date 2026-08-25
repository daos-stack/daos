"""
  (C) Copyright 2026 Hewlett Packard Enterprise Development LP

  SPDX-License-Identifier: BSD-2-Clause-Patent
"""
import os

from exception_utils import CommandFailure
from node_auth_test_base import NodeAuthTestBase


class PoolNodeAuthTest(NodeAuthTestBase):
    """Tests for per-pool node certificate authentication.

    :avocado: recursive
    """

    def test_pool_cert_lifecycle(self):
        """node-auth enable, status, issue, connect, disable.

        :avocado: tags=all,daily_regression
        :avocado: tags=vm
        :avocado: tags=security,pool,pool_cert
        :avocado: tags=PoolNodeAuthTest,test_pool_cert_lifecycle
        """
        self.setup_pool_with_cert_auth()

        status = self.get_dmg_command().pool_node_auth_status(pool=str(self.pool.uuid))
        if not status["response"]["enabled"]:
            self.fail("status does not report node auth enabled after enable")
        certs = status["response"]["certificates"]
        if len(certs) != 1:
            self.fail(f"expected 1 cert after enable, got {len(certs)}")

        host = self.hostlist_clients[0:1]
        cert, key = self.issue_client_cert(node=str(host[0]))
        self.install_node_cert(cert, key, host)
        self.check_node_cert_on(host)
        self.expect_connect_succeeds(host)

        self.get_dmg_command().pool_node_auth_disable(pool=str(self.pool.uuid))
        status = self.get_dmg_command().pool_node_auth_status(pool=str(self.pool.uuid))
        if status["response"]["enabled"]:
            self.fail("status still reports node auth enabled after disable")
        self.check_node_cert_on(host)
        self.remove_node_cert(host)
        self.expect_connect_succeeds(host)

    def test_pool_cert_import_mode(self):
        """A pool CA and node cert minted without a system connection work.

        :avocado: tags=all,daily_regression
        :avocado: tags=vm
        :avocado: tags=security,pool,pool_cert
        :avocado: tags=PoolNodeAuthTest,test_pool_cert_import_mode
        """
        self.pool = self.get_pool(connect=False)
        admin_ca_cert, admin_ca_key = self.generate_pool_ca("offline")
        self.get_dmg_command().pool_node_auth_enable(
            pool=str(self.pool.uuid), cert=admin_ca_cert)
        self.register_cleanup(self._disable_pool_cert_auth, pool=self.pool)

        certs = self.get_dmg_command().pool_node_auth_status(
            pool=str(self.pool.uuid))["response"]["certificates"]
        expected_cn = f"DAOS Pool CA {str(self.pool.uuid).lower()}"
        if len(certs) != 1 or expected_cn not in certs[0]["subject"]:
            self.fail(f"imported CA is not the installed bundle: {certs}")

        host = self.hostlist_clients[0:1]
        cert, key = self.generate_client_cert(admin_ca_key, node=str(host[0]))
        self.install_node_cert(cert, key, host)
        self.check_node_cert_on(host)
        self.expect_connect_succeeds(host)

    def test_enable_evicts_open_handles(self):
        """enable evicts handles opened before the requirement existed.

        :avocado: tags=all,daily_regression
        :avocado: tags=vm
        :avocado: tags=security,pool,pool_cert
        :avocado: tags=PoolNodeAuthTest,test_enable_evicts_open_handles
        """
        self.pool = self.get_pool(connect=False)
        self.pool.connect()
        resp = self.enable_pool_cert_auth()["response"]
        if resp["handles_evicted"] < 1:
            self.fail(f"expected handles_evicted >= 1, got {resp['handles_evicted']}")
        self.assert_pool_handle_evicted()
        self.expect_connect_rejected(self.hostlist_clients[0:1], "DER_NO_NODE_CERT")

    def test_pool_cert_rejections(self):
        """Negative cases: no cert, CN mismatch, stale CA, unusable file.

        A key owned by root is usable only by an agent that runs as root; either way the check
        must predict the connect.

        :avocado: tags=all,daily_regression
        :avocado: tags=vm
        :avocado: tags=security,pool,pool_cert
        :avocado: tags=PoolNodeAuthTest,test_pool_cert_rejections
        """
        self.setup_pool_with_cert_auth()
        host = self.hostlist_clients[0:1]

        self.check_node_cert_on(host, expect_pass=False)
        self.expect_connect_rejected(host, "DER_NO_NODE_CERT")

        cert, key = self.issue_client_cert(node="nonexistent-host-name")
        self.install_node_cert(cert, key, host, refusal="cannot be used on this node")
        self.expect_connect_rejected(host, "DER_NO_NODE_CERT")
        self.plant_node_cert(cert, key, host)
        self.check_node_cert_on(host, expect_pass=False)
        self.expect_connect_rejected(host, "DER_BAD_CERT")

        cert, key = self.issue_client_cert(node=str(host[0]))
        self.plant_node_cert(cert, key, host, file_owner="root")
        if self.check_node_cert_on(host, expect_pass=None).passed:
            self.expect_connect_succeeds(host)
        else:
            self.expect_connect_rejected(host, "DER_BAD_CERT")

        _, stale_ca_key = self.generate_pool_ca("stale")
        cert, key = self.generate_client_cert(stale_ca_key, node=str(host[0]))
        self.plant_node_cert(cert, key, host)
        self.expect_connect_rejected(host, "DER_BAD_CERT")

        self.plant_node_cert(cert, cert, host)
        self.expect_connect_rejected(host, "DER_BAD_CERT")
        self.pool = self.get_pool(connect=False)
        self.plant_node_cert(cert, cert, host)
        self.expect_connect_rejected(host, "DER_BAD_CERT")
        self.remove_node_cert(host)
        self.expect_connect_succeeds(host)

    def remove_ca_and_key(self, fingerprint):
        """Remove a CA from the pool and verify that its key is gone from the driver."""
        resp = self.get_dmg_command().pool_node_auth_remove_ca(
            pool=str(self.pool.uuid), fingerprint=fingerprint)["response"]
        if "deleted_key_path" not in resp:
            self.fail(f"remove-ca did not report a deleted key: {resp}")
        if os.path.exists(resp["deleted_key_path"]):
            self.fail(f"remove-ca left {resp['deleted_key_path']} on the driver")

    def test_pool_cert_multi_ca(self):
        """Back out of a CA rotation, then complete one.

        :avocado: tags=all,daily_regression
        :avocado: tags=vm
        :avocado: tags=security,pool,pool_cert
        :avocado: tags=PoolNodeAuthTest,test_pool_cert_multi_ca
        """
        self.setup_pool_with_cert_auth()
        host = self.hostlist_clients[0:1]

        cert, key = self.issue_client_cert(node=str(host[0]))
        self.install_node_cert(cert, key, host)
        self.expect_connect_succeeds(host)

        self.get_dmg_command().pool_node_auth_add_ca(pool=str(self.pool.uuid))
        status = self.get_dmg_command().pool_node_auth_status(pool=str(self.pool.uuid))
        certs = status["response"]["certificates"]
        if len(certs) != 2:
            self.fail(f"expected 2 certs after add-ca, got {len(certs)}")
        first_fp = certs[0]["fingerprint"]
        second_fp = certs[1]["fingerprint"]

        cert, key = self.issue_client_cert(node=str(host[0]))
        self.install_node_cert(cert, key, host)
        self.expect_connect_succeeds(host)

        self.remove_ca_and_key(second_fp)
        status = self.get_dmg_command().pool_node_auth_status(pool=str(self.pool.uuid))
        remaining = status["response"]["certificates"]
        if len(remaining) != 1 or remaining[0]["fingerprint"] != first_fp:
            self.fail("remove-ca --fingerprint did not remove the right CA")
        self.expect_connect_rejected(host, "DER_BAD_CERT")

        cert, key = self.issue_client_cert(node=str(host[0]))
        self.install_node_cert(cert, key, host)
        self.expect_connect_succeeds(host)

        self.get_dmg_command().pool_node_auth_add_ca(pool=str(self.pool.uuid))
        status = self.get_dmg_command().pool_node_auth_status(pool=str(self.pool.uuid))
        third_fp = status["response"]["certificates"][1]["fingerprint"]
        cert, key = self.issue_client_cert(node=str(host[0]))
        self.install_node_cert(cert, key, host)
        self.remove_ca_and_key(first_fp)
        self.expect_connect_succeeds(host)

        try:
            self.get_dmg_command().pool_node_auth_remove_ca(
                pool=str(self.pool.uuid), fingerprint=third_fp)
        except CommandFailure as error:
            if "last CA" not in str(error):
                self.fail(f"unexpected error: {error}")
        else:
            self.fail("remove-ca of the last CA should have been refused")
        status = self.get_dmg_command().pool_node_auth_status(pool=str(self.pool.uuid))
        if not status["response"]["enabled"]:
            self.fail("node auth disabled by a refused remove-ca")
