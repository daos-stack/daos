"""
  (C) Copyright 2020-2024 Intel Corporation.
  (C) Copyright 2025-2026 Hewlett Packard Enterprise Development LP

  SPDX-License-Identifier: BSD-2-Clause-Patent
"""
import os

import security_test_base as secTestBase
from cont_security_test_base import ContSecurityTestBase
from pool_security_test_base import PoolSecurityTestBase
from security_test_base import create_acl_file, generate_acl_file, read_acl_file

PERMISSIONS = ["r", "w", "rw", "rwd", "rwdt", "rwdtT",
               "rwdtTa", "rwdtTaA", "rwdtTaAo"]


class SecurityContACLTest(ContSecurityTestBase, PoolSecurityTestBase):
    # pylint: disable=too-many-public-methods,too-many-ancestors
    """Test container ACL operations."""

    def test_cont_user_acl(self):
        """
        Description:
            DAOS-4838: Verify container user security with ACL.
            DAOS-4390: Test daos_cont_set_owner
            DAOS-4839: Verify container group user with ACL.
            DAOS-4840: Verify container user and group access with
                       ACL grant/remove modification.
            DAOS-4841: Verify container ACL works when servers
                       not sync with client compute hosts.
        Test container 5 users enforcement order:
            (defined on test.yaml)
            OWNER: container owner assigned with the permissions.
            user:  container user assigned with the permissions.
            user-group: container user-group assigned with the permissions.
            GROUP: container group assigned with the permissions.
            EVERYONE: everyone assigned with the permissions.
        Test container user acl permissions:
            w  - set_container_attribute or data
            r  - get_container_attribute or data
            T  - set_container_property
            t  - get_container_property
            a  - get_container_acl_list
            A  - update_container_acl
            o  - set_container_owner
            d  - destroy_container
        Steps:
            (1)Setup
            (2)Create pool and container with acl
            (3)Verify container permissions rw, rw-attribute
            (4)Verify container permissions tT, rw-property
            (5)Verify container permissions aA, rw-acl
            (6)Verify container permission o, set-owner
            (7)Verify container permission d, delete
            (8)Cleanup

        :avocado: tags=all,daily_regression
        :avocado: tags=vm
        :avocado: tags=security,container,container_acl,cont_user_sec,cont_group_sec,cont_sec
        :avocado: tags=SecurityContACLTest,test_cont_user_acl
        """
        test_users = self.params.get("daos_users", "/run/container_user_acl/*")
        permission_variants = self.params.get("permissions", "/run/container_user_acl/*")
        self.pool = self.get_pool()

        for test_user in test_users:
            for permission_variant in permission_variants:
                cont_permission, expect_read, expect_write = permission_variant
                self._run_container_user_acl_variant(
                    test_user, cont_permission, expect_read, expect_write)

    def _run_container_user_acl_variant(
            self, test_user_name, cont_permission, expect_read, expect_write):
        """Run one container ACL user and permission variant."""
        self.log_step(
            f"Setup container user acl test for user {test_user_name} "
            f"and permissions {cont_permission}.")
        new_test_user = self.params.get("new_user", "/run/container_user_acl/*")
        new_test_group = self.params.get("new_group", "/run/container_user_acl/*")
        attribute_name, attribute_value = self.params.get("attribute", "/run/container_user_acl/*")
        property_name, property_value = self.params.get("property", "/run/container_user_acl/*")
        acl_file_name = os.path.join(self.tmp, "cont_test_acl.txt")
        test_user = test_user_name
        test_user_type = secTestBase.get_user_type(test_user)
        base_acl_entries = self.get_base_acl_entries(test_user)
        if test_user == "user":
            test_user = self.current_user
        if test_user == "group":
            test_user = self.current_group
        self.log_step(f"Start testing container acl on user: {test_user}")

        # Create pool and container with acl
        self.log_step(
            f"Create a container with acl using the shared pool\n"
            f"   base_acl_entries= {base_acl_entries}\n")
        secTestBase.create_acl_file(acl_file_name, base_acl_entries)
        container = self.create_container_with_daos(self.pool, None, acl_file_name)

        # Verify container permissions rw, rw-attribute
        permission_type = "attribute"
        self.log_step(f"Verify container permission {permission_type}")

        with container.no_exception():
            container.update_acl(entry=secTestBase.acl_entry(test_user_type, test_user, "rw"))
        self.verify_cont_rw_attribute(container, "write", "pass", attribute_name, attribute_value)
        self.setup_container_acl_and_permission(
            container, test_user_type, test_user, permission_type, cont_permission)
        self.log_step(f"Verify container_attribute: write, expect: {expect_write}")
        self.verify_cont_rw_attribute(
            container, "write", expect_write, attribute_name, attribute_value)
        self.log_step(f"Verify container_attribute: read, expect: {expect_read}")
        self.verify_cont_rw_attribute(container, "read", expect_read, attribute_name)

        # Verify container permissions tT rw-property
        permission_type = "property"
        self.log_step("Verify container permission tT, rw-property")
        self.log_step(
            f"Update container-acl {test_user_type}, {test_user}, permission_type:"
            f" {permission_type} with {cont_permission}")
        self.setup_container_acl_and_permission(
            container, test_user_type, test_user, permission_type, cont_permission)
        self.log_step(f"Verify container_attribute: read, expect: {expect_read}")
        self.verify_cont_rw_property(container, "read", expect_read)
        self.log_step(f"Verify container_attribute: write, expect: {expect_write}")
        self.verify_cont_rw_property(
            container, "write", expect_write, property_name, property_value)
        # Update container label so it is in-sync
        if expect_write == "pass" and property_name.lower() == "label":
            container.label.update(property_value)
        self.log_step(f"Verify container_attribute: read, expect: {expect_read}")
        self.verify_cont_rw_property(container, "read", expect_read)

        # Verify container permissions aA, rw-acl
        permission_type = "acl"
        self.log_step("Verify container permission aA, rw-acl ")
        self.log_step(
            f"Update container-acl {test_user_type}, {test_user}, permission_type:"
            f" {permission_type} with {cont_permission}")
        expect = "pass"  # User who created the container has full acl access.
        self.setup_container_acl_and_permission(
            container, test_user_type, test_user, permission_type, cont_permission)
        self.log_step(f"Verify container_acl: write, expect: {expect}")
        self.verify_cont_rw_acl(
            container, "write", expect,
            secTestBase.acl_entry(test_user_type, test_user, cont_permission))
        self.log_step(f"Verify container_acl: read, expect: {expect}")
        self.verify_cont_rw_acl(container, "read", expect)

        # Verify container permission o, set-owner
        self.log_step("Verify container permission o, set-owner")
        permission_type = "ownership"
        expect = "deny"
        if "w" in cont_permission:
            expect = "pass"
        self.log_step(
            f"Update container-set ownership {test_user_type}, {test_user}, "
            f"permission_type: {permission_type} with {cont_permission}")
        self.setup_container_acl_and_permission(
            container, test_user_type, test_user, permission_type, cont_permission)
        self.log_step(f"Verify container_ownership: write, expect: {expect}")
        self.verify_cont_set_owner(container, expect, new_test_user + "@", new_test_group + "@")

        # Verify container permission A acl-write after set container
        #  to a different owner.
        if cont_permission == "w":
            permission_type = "acl"
            expect = "deny"
            self.log_step(
                f"Verify container_acl write after changed "
                f"ownership: expect: {expect}")
            self.verify_cont_rw_acl(container, "write", expect,
                                    secTestBase.acl_entry(
                                        test_user_type, test_user,
                                        cont_permission))

        # Verify container permission d, delete
        self.log_step("Verify cont-delete on container and pool with/without d permission.")
        permission_type = "delete"
        c_permission = "rwaAtTod"
        p_permission = "rctd"
        expect = "pass"
        if "r" not in cont_permission:  # remove d from cont_permission
            c_permission = "rwaAtTo"
        if "w" not in cont_permission:  # remove d from pool_permission
            p_permission = "rct"
        if cont_permission == "":
            expect = "deny"
        with container.no_exception():
            container.update_acl(
                entry=secTestBase.acl_entry(test_user_type, test_user, c_permission))
        self.update_pool_acl_entry("update", secTestBase.acl_entry("user", "OWNER", p_permission))
        self.verify_cont_delete(container, expect)
        if expect == "pass":  # Container deleted
            container.skip_cleanup()

        # Cleanup
        # Restore pool permissions in case they were altered
        self.update_pool_acl_entry("update", secTestBase.acl_entry("user", "OWNER", "rctd"))

        if expect != "pass":
            self.destroy_containers(container)

    def test_cont_security_basics(self):
        """Test basic container create/destroy/open/close/query.

        :avocado: tags=all,daily_regression
        :avocado: tags=vm
        :avocado: tags=security,container,container_acl
        :avocado: tags=SecurityContACLTest,test_cont_security_basics
        """
        acl_args = {
            "tmp_dir": self.tmp,
            "user": self.current_user,
            "group": self.current_group,
            "permissions": PERMISSIONS,
        }
        expected_acl = generate_acl_file("default", acl_args)

        pool = self.get_pool()
        container = self.create_container_with_daos(pool)
        if not container:
            self.fail("An expected container could not be created")

        cont_acl = self.get_container_acl_list(container)
        if not self.compare_acl_lists(cont_acl, expected_acl):
            self.fail(
                f"ACL permissions mismatch:\n\tContainer ACL: {cont_acl}"
                f"\n\tExpected ACL: {expected_acl}")

        if self.destroy_containers(container):
            self.fail(f"Unable to destroy container {container}")

        expected_acl = generate_acl_file("valid", acl_args)
        container = self.create_container_with_daos(pool, "valid")
        if not container:
            self.fail("An expected container could not be created")

        cont_acl = self.get_container_acl_list(container, True)
        if not self.compare_acl_lists(cont_acl, expected_acl):
            self.fail(
                f"ACL permissions mismatch:\n\tContainer ACL: {cont_acl}"
                f"\n\tExpected ACL: {expected_acl}")

        if self.destroy_containers(container):
            self.fail(f"Unable to destroy container {container}")

        generate_acl_file("invalid", acl_args)
        container = self.create_container_with_daos(pool, "invalid")
        if container:
            self.fail(f"Did not expect the container {container} to be created")

        self.cleanup(["valid", "invalid", "default"])

    def test_cont_delete_acl_invalid_inputs(self):
        """Test delete-acl with invalid principals.

        :avocado: tags=all,daily_regression
        :avocado: tags=vm
        :avocado: tags=security,container,container_acl,daos_cmd
        :avocado: tags=SecurityContACLTest,test_cont_delete_acl_invalid_inputs
        """
        pool = self.get_pool()
        container = self.get_container(pool)
        invalid_principals = self.params.get("invalid_principals", "/run/delete_container_acl/*")

        test_errs = []
        for principal in invalid_principals:
            with container.no_exception():
                result = container.delete_acl(principal)
            test_errs.extend(self.error_handling(result, "-1003"))
        if test_errs:
            errors = "\n".join(test_errs)
            self.fail(f"container delete-acl command expected to fail:\n{errors}")

    def test_cont_delete_valid_acl(self):
        """Test successful container ACL entry deletion.

        :avocado: tags=all,daily_regression
        :avocado: tags=vm
        :avocado: tags=security,container,container_acl,daos_cmd
        :avocado: tags=SecurityContACLTest,test_cont_delete_valid_acl
        """
        pool = self.get_pool()
        container = self.get_container(pool)
        principals_table = {
            entry.split(":")[2]: entry
            for entry in self.get_container_acl_list(container)
        }
        for principal, entry in principals_table.items():
            result = container.delete_acl(principal)
            if entry in result.stdout_text:
                self.fail(f"Found acl that was to be deleted in output: {result.stdout_text}")

    def test_cont_delete_acl_no_perm(self):
        """Test delete-acl fails without permission.

        :avocado: tags=all,daily_regression
        :avocado: tags=vm
        :avocado: tags=security,container,container_acl,daos_cmd
        :avocado: tags=SecurityContACLTest,test_cont_delete_acl_no_perm
        """
        pool = self.get_pool()
        container = self.get_container(pool)
        principals = [
            entry.split(":")[2]
            for entry in self.get_container_acl_list(container)
        ]
        pool.update_acl(False, entry="A::EVERYONE@:rw")

        test_errs = []
        for principal in principals:
            with container.as_user("root"):
                with container.no_exception():
                    result = container.delete_acl(principal)
            test_errs.extend(self.error_handling(result, "-1001"))
        if test_errs:
            errors = "\n".join(test_errs)
            self.fail(f"container delete-acl command expected to fail:\n{errors}")

    def test_cont_get_acl_valid(self):
        """Test get-acl with valid output filenames.

        :avocado: tags=all,pr,daily_regression
        :avocado: tags=vm
        :avocado: tags=security,container,container_acl,daos_cmd
        :avocado: tags=SecurityContACLTest,test_cont_get_acl_valid
        """
        pool = self.get_pool()
        container = self.get_container(pool)

        test_errs = []
        for verbose in [True, False]:
            for outfile in self.params.get("valid_out_filename", "/run/get_container_acl/*"):
                path_to_file = os.path.join(self.tmp, f"{outfile}_{verbose}")
                with container.no_exception():
                    container.get_acl(verbose, path_to_file)
                file_acl = read_acl_file(path_to_file)
                self.acl_file_diff(container, file_acl)
                with container.no_exception():
                    container.get_acl(verbose, path_to_file)
                test_errs.extend(self.error_handling(container.daos.result, "file exists"))
        if test_errs:
            errors = "\n".join(test_errs)
            self.fail(f"container get-acl command expected to fail:\n{errors}")

    def test_cont_get_acl_no_perm(self):
        """Test get-acl fails without permission.

        :avocado: tags=all,daily_regression
        :avocado: tags=vm
        :avocado: tags=security,container,container_acl,daos_cmd
        :avocado: tags=SecurityContACLTest,test_cont_get_acl_no_perm
        """
        pool = self.get_pool()
        container = self.get_container(pool)
        pool.update_acl(False, entry="A::EVERYONE@:rw")

        with container.as_user("root"):
            with container.no_exception():
                container.get_acl(outfile="outfile.txt")
        test_errs = self.error_handling(container.daos.result, "-1001")
        if test_errs:
            errors = "\n".join(test_errs)
            self.fail(f"container get-acl command expected to fail:\n{errors}")

    def test_cont_overwrite_acl_invalid_inputs(self):
        """Test overwrite-acl with invalid filenames.

        :avocado: tags=all,daily_regression
        :avocado: tags=vm
        :avocado: tags=security,container,container_acl,daos_cmd
        :avocado: tags=SecurityContACLTest,test_cont_overwrite_acl_invalid_inputs
        """
        pool = self.get_pool()
        container = self.get_container(pool)
        cont_acl = self.get_container_acl_list(container)
        invalid_filenames = self.params.get("invalid_acl_filename",
                                            "/run/overwrite_container_acl/*")

        test_errs = []
        for acl_file in invalid_filenames:
            with container.no_exception():
                result = container.overwrite_acl(acl_file)
            test_errs.extend(self.error_handling(result, "no such file or directory"))
            self.acl_file_diff(container, cont_acl)
        if test_errs:
            errors = "\n".join(test_errs)
            self.fail(f"container overwrite-acl command expected to fail:\n{errors}")

    def test_cont_overwrite_invalid_acl_file(self):
        """Test overwrite-acl with invalid ACL file contents.

        :avocado: tags=all,daily_regression
        :avocado: tags=vm
        :avocado: tags=security,container,container_acl,daos_cmd
        :avocado: tags=SecurityContACLTest,test_cont_overwrite_invalid_acl_file
        """
        pool = self.get_pool()
        container = self.get_container(pool)
        cont_acl = self.get_container_acl_list(container)
        invalid_contents = self.params.get("invalid_acl_file_content",
                                           "/run/overwrite_container_acl/*")
        path_to_file = os.path.join(self.tmp, "test_overwrite_acl_file.txt")

        test_errs = []
        for content in invalid_contents:
            create_acl_file(path_to_file, content)
            exp_err = "-1003"
            if content == []:
                exp_err = "no entries"
            with container.no_exception():
                result = container.overwrite_acl(path_to_file)
            test_errs.extend(self.error_handling(result, exp_err))
            self.acl_file_diff(container, cont_acl)
        if test_errs:
            errors = "\n".join(test_errs)
            self.fail(f"container overwrite-acl command expected to fail:\n{errors}")

    def test_cont_overwrite_valid_acl_file(self):
        """Test overwrite-acl with valid ACL file contents.

        :avocado: tags=all,daily_regression
        :avocado: tags=vm
        :avocado: tags=security,container,container_acl,daos_cmd
        :avocado: tags=SecurityContACLTest,test_cont_overwrite_valid_acl_file
        """
        pool = self.get_pool()
        container = self.get_container(pool)
        valid_contents = self.params.get("valid_acl_file", "/run/overwrite_container_acl/*")
        path_to_file = os.path.join(self.tmp, "test_overwrite_acl_file.txt")

        for content in valid_contents:
            create_acl_file(path_to_file, content)
            with container.no_exception():
                container.overwrite_acl(path_to_file)
            self.acl_file_diff(container, content)

    def test_cont_overwrite_acl_no_perm(self):
        """Test overwrite-acl fails without permission.

        :avocado: tags=all,daily_regression
        :avocado: tags=vm
        :avocado: tags=security,container,container_acl,daos_cmd
        :avocado: tags=SecurityContACLTest,test_cont_overwrite_acl_no_perm
        """
        pool = self.get_pool()
        container = self.get_container(pool)
        cont_acl = self.get_container_acl_list(container)
        valid_contents = self.params.get("valid_acl_file", "/run/overwrite_container_acl/*")
        path_to_file = os.path.join(self.tmp, "test_overwrite_acl_file.txt")
        pool.update_acl(False, entry="A::EVERYONE@:rw")

        test_errs = []
        for content in valid_contents:
            create_acl_file(path_to_file, content)
            with container.as_user("root"):
                with container.no_exception():
                    result = container.overwrite_acl(path_to_file)
            test_errs.extend(self.error_handling(result, "-1001"))
            post_test_acls = self.get_container_acl_list(container)
            if not self.compare_acl_lists(cont_acl, post_test_acls):
                self.fail(f"Previous ACL:\n{cont_acl} Post command ACL:{post_test_acls}")
        if test_errs:
            errors = "\n".join(test_errs)
            self.fail(f"container overwrite-acl command expected to fail:\n{errors}")

    def test_cont_update_acl_invalid_inputs(self):
        """Test update-acl with invalid entries and filenames.

        :avocado: tags=all,daily_regression
        :avocado: tags=vm
        :avocado: tags=security,container,container_acl,daos_cmd
        :avocado: tags=SecurityContACLTest,test_cont_update_acl_invalid_inputs
        """
        pool = self.get_pool()
        container = self.get_container(pool)
        cont_acl = self.get_container_acl_list(container)
        invalid_entries = self.params.get("invalid_acl_entries", "/run/update_container_acl/*")
        invalid_filenames = self.params.get("invalid_acl_filename", "/run/update_container_acl/*")

        test_errs = []
        for entry in invalid_entries:
            with container.no_exception():
                container.update_acl(entry=entry)
            test_errs.extend(self.error_handling(container.daos.result, "-1003"))
            self.acl_file_diff(container, cont_acl)
        for acl_file in invalid_filenames:
            with container.no_exception():
                container.update_acl(acl_file=acl_file)
            test_errs.extend(self.error_handling(
                container.daos.result, "no such file or directory"))
            self.acl_file_diff(container, cont_acl)
        if test_errs:
            errors = "\n".join(test_errs)
            self.fail(f"container update-acl command expected to fail:\n{errors}")

    def test_cont_update_invalid_acl(self):
        """Test update-acl with invalid ACL file contents.

        :avocado: tags=all,daily_regression
        :avocado: tags=vm
        :avocado: tags=security,container,container_acl,daos_cmd
        :avocado: tags=SecurityContACLTest,test_cont_update_invalid_acl
        """
        pool = self.get_pool()
        container = self.get_container(pool)
        cont_acl = self.get_container_acl_list(container)
        invalid_contents = self.params.get("invalid_acl_file_content",
                                           "/run/update_container_acl/*")
        path_to_file = os.path.join(self.tmp, "test_acl_file.txt")

        test_errs = []
        for content in invalid_contents:
            create_acl_file(path_to_file, content)
            exp_err = "-1003"
            if content == []:
                exp_err = "no entries"
            with container.no_exception():
                container.update_acl(acl_file=path_to_file)
            test_errs.extend(self.error_handling(container.daos.result, exp_err))
            self.acl_file_diff(container, cont_acl)
        if test_errs:
            errors = "\n".join(test_errs)
            self.fail(f"container update-acl command expected to fail:\n{errors}")

    def test_cont_update_acl_file(self):
        """Test updating ACL entries from a valid ACL file.

        :avocado: tags=all,daily_regression
        :avocado: tags=vm
        :avocado: tags=security,container,container_acl,daos_cmd
        :avocado: tags=SecurityContACLTest,test_cont_update_acl_file
        """
        pool = self.get_pool()
        container = self.get_container(pool)
        cont_acl = self.get_container_acl_list(container)
        path_to_file = os.path.join(self.tmp, "test_acl_file.txt")

        ace_to_add = ["A:G:my_great_test@:rw", "A::my_new_principal@:rwTao"]
        create_acl_file(path_to_file, cont_acl + ace_to_add)
        container.update_acl(acl_file=path_to_file)
        self.acl_file_diff(container, cont_acl + ace_to_add)

        ace_to_add_2 = ["A:G:my_great_test@:rwd", "A::my_new_principal@:rw"]
        create_acl_file(path_to_file, ace_to_add_2)
        container.update_acl(acl_file=path_to_file)
        self.acl_file_diff(container, cont_acl + ace_to_add_2)

        ace_to_add_3 = ["A:G:new_new_principal@:rwd", "A::last_one@:rw"]
        create_acl_file(path_to_file, ace_to_add_3)
        container.update_acl(acl_file=path_to_file)
        self.acl_file_diff(container, cont_acl + ace_to_add_2 + ace_to_add_3)

    def test_cont_update_acl_no_perm(self):
        """Test update-acl fails without permission.

        :avocado: tags=all,daily_regression
        :avocado: tags=vm
        :avocado: tags=security,container,container_acl,daos_cmd
        :avocado: tags=SecurityContACLTest,test_cont_update_acl_no_perm
        """
        pool = self.get_pool()
        container = self.get_container(pool)
        cont_acl = self.get_container_acl_list(container)
        valid_contents = self.params.get("valid_acl_file", "/run/update_container_acl/*")
        path_to_file = os.path.join(self.tmp, "test_acl_file.txt")
        pool.update_acl(False, entry="A::EVERYONE@:rw")

        test_errs = []
        for content in valid_contents:
            create_acl_file(path_to_file, content)
            with container.no_exception():
                with container.as_user("root"):
                    container.update_acl(acl_file=path_to_file)
            test_errs.extend(self.error_handling(container.daos.result, "-1001"))
            self.acl_file_diff(container, cont_acl)
        if test_errs:
            errors = "\n".join(test_errs)
            self.fail(f"container update-acl command expected to fail:\n{errors}")

    def _create_cont_with_acl(self, cont_type):
        """Create a pool and container with an ownership-reclaim ACL."""
        acl_file_name = os.path.join(self.tmp, "cont_test_owner_acl.txt")
        acl_entries = [
            secTestBase.acl_entry("user", self.current_user, "rwdaAtTo"),
        ]
        secTestBase.create_acl_file(acl_file_name, acl_entries)

        pool = self.get_pool()
        container = self.create_container_with_daos(
            pool, acl_file=acl_file_name, cont_type=cont_type)
        return pool, container

    @staticmethod
    def _get_ownership(container):
        result = container.get_acl()
        return {
            "user": result["response"]["owner_user"],
            "group": result["response"]["owner_group"],
        }

    def _check_ownership(self, container, exp_user, exp_group):
        ownership = self._get_ownership(container)
        self.assertEqual(ownership["user"], exp_user, "user owner doesn't match")
        self.assertEqual(ownership["group"], exp_group, "group owner doesn't match")

    def test_cont_set_owner_no_check_non_posix(self):
        """Test set-owner no-check behavior for non-POSIX containers.

        :avocado: tags=all,daily_regression
        :avocado: tags=vm
        :avocado: tags=security,container,cont_sec,cont_set_owner
        :avocado: tags=SecurityContACLTest,test_cont_set_owner_no_check_non_posix
        """
        fake_user = "fakeuser"
        fake_grp = "fakegroup"
        der_nonexist = "-1005"

        _, container = self._create_cont_with_acl(cont_type="python")

        with container.no_exception():
            result = container.set_owner(user=fake_user, group=None)
        self.verify_daos_pool_cont_result(result, "set owner to fake user", "fail", der_nonexist)

        with container.no_exception():
            result = container.set_owner(user=None, group=fake_grp)
        self.verify_daos_pool_cont_result(result, "set owner to fake group", "fail", der_nonexist)

        with container.no_exception():
            result = container.set_owner(user=fake_user, uid=123, no_check=True)
        self.verify_daos_pool_cont_result(
            result, "set owner with uid", "fail", "for POSIX containers only")

        with container.no_exception():
            result = container.set_owner(group=fake_grp, gid=123, no_check=True)
        self.verify_daos_pool_cont_result(
            result, "set owner with gid", "fail", "for POSIX containers only")

        with container.no_exception():
            result = container.set_owner(user=fake_user, group=fake_grp, no_check=True)
        self.verify_daos_pool_cont_result(result, "set owner with no-check", "pass", None)

    def test_cont_set_owner_no_check_posix(self):
        """Test set-owner no-check behavior for POSIX containers.

        :avocado: tags=all,daily_regression
        :avocado: tags=vm
        :avocado: tags=security,container,cont_sec,cont_set_owner
        :avocado: tags=SecurityContACLTest,test_cont_set_owner_no_check_posix
        """
        fake_user = "fakeuser"
        fake_grp = "fakegroup"
        der_nonexist = "-1005"

        _, container = self._create_cont_with_acl(cont_type="posix")

        with container.no_exception():
            result = container.set_owner(user=fake_user, group=None)
        self.verify_daos_pool_cont_result(result, "set owner to fake user", "fail", der_nonexist)

        with container.no_exception():
            result = container.set_owner(user=None, group=fake_grp)
        self.verify_daos_pool_cont_result(result, "set owner to fake group", "fail", der_nonexist)

        with container.no_exception():
            result = container.set_owner(user=fake_user, no_check=True)
        self.verify_daos_pool_cont_result(
            result, "set owner to user with no-check", "fail", "requires --uid")

        with container.no_exception():
            result = container.set_owner(group=fake_grp, no_check=True)
        self.verify_daos_pool_cont_result(
            result, "set owner to group with no-check", "fail", "requires --gid")

        with container.no_exception():
            result = container.set_owner(user=fake_user, uid=123, group=fake_grp, gid=456)
        self.verify_daos_pool_cont_result(
            result, "set owner with uid/gid without no-check", "fail", "--no-check is required")

        with container.no_exception():
            result = container.set_owner(
                user=fake_user, uid=123, group=fake_grp, gid=456, no_check=True)
        self.verify_daos_pool_cont_result(
            result, "set owner with uid/gid with no-check", "pass", None)

    def test_cont_dmg_set_owner(self):
        """Test ownership changes through dmg.

        :avocado: tags=all,daily_regression
        :avocado: tags=vm
        :avocado: tags=security,control,container,cont_sec,cont_set_owner
        :avocado: tags=SecurityContACLTest,test_cont_dmg_set_owner
        """
        test_user = "fakeuser@"
        test_group = "fakegroup@"

        pool, container = self._create_cont_with_acl(cont_type="python")
        orig_owner = self._get_ownership(container)
        dmg = self.get_dmg_command()

        with dmg.no_exception():
            result = dmg.cont_set_owner(pool.identifier, container.identifier)
        self.verify_daos_pool_cont_result(
            result, "set owner with no user or group", "fail", "at least one")
        self._check_ownership(container, orig_owner["user"], orig_owner["group"])

        with dmg.no_exception():
            result = dmg.cont_set_owner(pool.identifier, container.identifier, user=test_user)
        self.verify_daos_pool_cont_result(result, "set owner user", "pass", None)
        self._check_ownership(container, test_user, orig_owner["group"])

        with dmg.no_exception():
            result = dmg.cont_set_owner(pool.identifier, container.identifier, group=test_group)
        self.verify_daos_pool_cont_result(result, "set owner group", "pass", None)
        self._check_ownership(container, test_user, test_group)

        with dmg.no_exception():
            result = dmg.cont_set_owner(
                pool.identifier, container.identifier, user="fakeuser2", group="fakegroup2")
        self.verify_daos_pool_cont_result(result, "set owner user and group", "pass", None)
        self._check_ownership(container, "fakeuser2@", "fakegroup2@")

        with dmg.no_exception():
            result = dmg.cont_set_owner(
                pool.label.value, container.label.value, user=orig_owner["user"])
        self.verify_daos_pool_cont_result(result, "set owner user with labels", "pass", None)
        self._check_ownership(container, orig_owner["user"], "fakegroup2@")

        with dmg.no_exception():
            result = dmg.cont_set_owner(pool.uuid, container.uuid, group=orig_owner["group"])
        self.verify_daos_pool_cont_result(result, "set owner group with UUIDs", "pass", None)
        self._check_ownership(container, orig_owner["user"], orig_owner["group"])
