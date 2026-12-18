"""
  (C) Copyright 2020-2024 Intel Corporation.
  (C) Copyright 2026 Hewlett Packard Enterprise Development LP

  SPDX-License-Identifier: BSD-2-Clause-Patent
"""
from command_utils import CommandWithSubCommand
from command_utils_base import BasicParameter, CommandWithParameters, FormattedParameter


class DaosCommandBase(CommandWithSubCommand):
    """Defines a object representing a daos command."""

    def __init__(self, path):
        """Create a daos Command object.

        Args:
            path (str): path to the daos command
        """
        super().__init__("/run/daos/*", "daos", path)

        self.json = FormattedParameter("-j", False)

    def get_sub_command_class(self):
        # pylint: disable=redefined-variable-type
        """Get the dmg sub command object based upon the sub-command."""
        if self.sub_command.value == "pool":
            self.sub_command_class = self.PoolSubCommand()
        elif self.sub_command.value == "container":
            self.sub_command_class = self.ContainerSubCommand()
        elif self.sub_command.value == "faults":
            self.sub_command_class = self.FaultsSubCommand()
        elif self.sub_command.value == "object":
            self.sub_command_class = self.ObjectSubCommand()
        elif self.sub_command.value == "filesystem":
            self.sub_command_class = self.FilesystemSubCommand()
        elif self.sub_command.value == "system":
            self.sub_command_class = self.SystemSubCommand()
        elif self.sub_command.value == "version":
            self.sub_command_class = self.VersionSubCommand()
        else:
            self.sub_command_class = None

    class PoolSubCommand(CommandWithSubCommand):
        """Defines an object for the daos pool sub command."""

        def __init__(self):
            """Create a daos pool subcommand object."""
            super().__init__("/run/daos/pool/*", "pool")

        def get_sub_command_class(self):
            # pylint: disable=redefined-variable-type
            """Get the daos pool sub command object."""
            if self.sub_command.value == "list":
                self.sub_command_class = self.ListSubCommand()
            elif self.sub_command.value == "list-containers":
                self.sub_command_class = self.ListContainersSubCommand()
            elif self.sub_command.value == "query":
                self.sub_command_class = self.QuerySubCommand()
            elif self.sub_command.value == "stat":
                self.sub_command_class = self.StatSubCommand()
            elif self.sub_command.value == "list-attrs":
                self.sub_command_class = self.ListAttrsSubCommand()
            elif self.sub_command.value == "get-attr":
                self.sub_command_class = self.GetAttrSubCommand()
            elif self.sub_command.value == "set-attr":
                self.sub_command_class = self.SetAttrSubCommand()
            elif self.sub_command.value == "autotest":
                self.sub_command_class = self.AutotestSubCommand()
            else:
                self.sub_command_class = None

        class ListSubCommand(CommandWithParameters):
            """Defines an object for the daos pool list command."""

            def __init__(self):
                """Create a daos pool list command object."""
                super().__init__("/run/daos/pool/list/*", "list")
                self.sys_name = FormattedParameter("--sys-name={}")
                self.no_query = FormattedParameter("--no-query", False)
                self.verbose = FormattedParameter("--verbose", False)

        class CommonPoolSubCommand(CommandWithParameters):
            """Defines an object for the common daos pool sub-command.

            Use BasicParameter for positional parameter subcommands. The
            value passed in defines the position. "pool" comes first, so it gets
            1. Other subcommands get 2 or later. For example set-attr's attr:value
            gets 2 because the order is "daos pool set-attr <attr>:<value>".
            """

            def __init__(self, sub_command):
                """Create a common daos pool sub-command object.

                Args:
                    sub_command (str): sub-command name
                """
                super().__init__("/run/daos/pool/{}/*".format(sub_command), sub_command)
                self.pool = BasicParameter(None, position=1)
                self.sys_name = FormattedParameter("--sys-name={}")
                self.sys = FormattedParameter("--sys={}")

        class ListContainersSubCommand(CommonPoolSubCommand):
            """Defines an object for the daos pool list-containers command."""

            def __init__(self):
                """Create a daos pool list-containers command object."""
                super().__init__("list-containers")

        class QuerySubCommand(CommonPoolSubCommand):
            """Defines an object for the daos pool query command."""

            def __init__(self):
                """Create a daos pool query command object."""
                super().__init__("query")

        class StatSubCommand(CommonPoolSubCommand):
            """Defines an object for the daos pool stat command."""

            def __init__(self):
                """Create a daos pool stat command object."""
                super().__init__("stat")

        class ListAttrsSubCommand(CommonPoolSubCommand):
            """Defines an object for the daos pool list-attr command."""

            def __init__(self):
                """Create a daos pool list-attr command object."""
                super().__init__("list-attrs")
                self.sys_name = FormattedParameter("--sys-name={}")
                self.verbose = FormattedParameter("--verbose", False)

        class GetAttrSubCommand(CommonPoolSubCommand):
            """Defines an object for the daos pool get-attr command."""

            def __init__(self):
                """Create a daos pool get-attr command object."""
                super().__init__("get-attr")
                self.attr = BasicParameter(None, position=2)
                self.sys_name = FormattedParameter("--sys-name={}")

        class SetAttrSubCommand(CommonPoolSubCommand):
            """Defines an object for the daos pool set-attr command."""

            def __init__(self):
                """Create a daos pool set-attr command object."""
                super().__init__("set-attr")
                self.attr = BasicParameter(None, position=2)
                self.sys_name = FormattedParameter("--sys-name={}")

        class AutotestSubCommand(CommonPoolSubCommand):
            """Defines an object for the daos pool autotest command."""

            def __init__(self):
                """Create a daos pool autotest command object."""
                super().__init__("autotest")

    class ContainerSubCommand(CommandWithSubCommand):
        """Defines an object for the daos container sub command."""

        def __init__(self):
            """Create a daos container subcommand object."""
            super().__init__("/run/daos/container/*", "container")

        def get_sub_command_class(self):
            # pylint: disable=redefined-variable-type
            """Get the dmg network sub command object."""
            if self.sub_command.value == "check":
                self.sub_command_class = self.CheckSubCommand()
            elif self.sub_command.value == "clone":
                self.sub_command_class = self.CloneSubCommand()
            elif self.sub_command.value == "create":
                self.sub_command_class = self.CreateSubCommand()
            elif self.sub_command.value == "create-snap":
                self.sub_command_class = self.CreateSnapSubCommand()
            elif self.sub_command.value == "del-attr":
                self.sub_command_class = self.DelAttrSubCommand()
            elif self.sub_command.value == "delete-acl":
                self.sub_command_class = self.DeleteAclSubCommand()
            elif self.sub_command.value == "destroy":
                self.sub_command_class = self.DestroySubCommand()
            elif self.sub_command.value == "destroy-snap":
                self.sub_command_class = self.DestroySnapSubCommand()
            elif self.sub_command.value == "get-acl":
                self.sub_command_class = self.GetAclSubCommand()
            elif self.sub_command.value == "get-attr":
                self.sub_command_class = self.GetAttrSubCommand()
            elif self.sub_command.value == "get-prop":
                self.sub_command_class = self.GetPropSubCommand()
            elif self.sub_command.value == "list":
                self.sub_command_class = self.ListSubCommand()
            elif self.sub_command.value == "list-attrs":
                self.sub_command_class = self.ListAttrsSubCommand()
            elif self.sub_command.value == "list-objects":
                self.sub_command_class = self.ListObjectsSubCommand()
            elif self.sub_command.value == "list-snaps":
                self.sub_command_class = self.ListSnapsSubCommand()
            elif self.sub_command.value == "overwrite-acl":
                self.sub_command_class = self.OverwriteAclSubCommand()
            elif self.sub_command.value == "query":
                self.sub_command_class = self.QuerySubCommand()
            elif self.sub_command.value == "rollback":
                self.sub_command_class = self.RollbackSubCommand()
            elif self.sub_command.value == "set-attr":
                self.sub_command_class = self.SetAttrSubCommand()
            elif self.sub_command.value == "set-owner":
                self.sub_command_class = self.SetOwnerSubCommand()
            elif self.sub_command.value == "set-prop":
                self.sub_command_class = self.SetPropSubCommand()
            elif self.sub_command.value == "stat":
                self.sub_command_class = self.StatSubCommand()
            elif self.sub_command.value == "update-acl":
                self.sub_command_class = self.UpdateAclSubCommand()
            else:
                self.sub_command_class = None

        class CommonContainerSubCommand(CommandWithParameters):
            """Defines an object for the common daos container sub-command."""

            def __init__(self, sub_command):
                """Create a common daos container sub-command object.

                Args:
                    sub_command (str): sub-command name
                """
                super().__init__("/run/daos/container/{}/*".format(sub_command), sub_command)
                self.pool = BasicParameter(None, position=1)
                self.cont = BasicParameter(None, position=2)
                self.sys_name = FormattedParameter("--sys-name={}")
                self.path = FormattedParameter("--path={}")

        class CheckSubCommand(CommonContainerSubCommand):
            """Defines an object for the daos container check command."""

            def __init__(self):
                """Create a daos container check command object."""
                super(DaosCommandBase.ContainerSubCommand.CheckSubCommand, self).__init__("check")
                self.src = FormattedParameter("--epc={}")

        class CloneSubCommand(CommandWithParameters):
            """Defines an object for the daos container clone command."""

            def __init__(self):
                """Create a daos container clone command object."""
                super().__init__("/run/daos/container/clone/*", "clone")
                self.src = FormattedParameter("--src={}")
                self.dst = FormattedParameter("--dst={}")

        class CreateSubCommand(CommonContainerSubCommand):
            """Defines an object for the daos container create command."""

            def __init__(self):
                """Create a daos container create command object."""
                super().__init__("create")
                # pylint: disable=wrong-spelling-in-comment
                # Additional daos container create parameters:
                #  [label]
                #       Optional container label
                self.label = BasicParameter(None, position=3)
                #   --type=<type>
                #           container type (HDF5, POSIX)
                self.type = FormattedParameter("--type={}")
                #   --mode=<mode>
                #           DFS consistency mode (relaxed, balanced)
                self.mode = FormattedParameter("--mode={}")
                #   --oclass=<object_class>
                #           default object class:
                #               S1, S2, S4, SX, RP_2G1, RP_2G2, RP_2GX, RP_3G1,
                #               RP_3G2, RP_3GX, RP_4G1, RP_4G2, RP_4GX, RP_XSF,
                #               S1_ECHO, RP_2G1_ECHO, RP_3G1_ECHO, RP_4G1_ECHO,
                #               RP_3G1_SR, RP_2G1_SR, S1_SR, EC_2P1G1, EC_2P2G1,
                #               EC_8P2G1
                self.oclass = FormattedParameter("--oclass={}")
                #   --dir-oclass=<object_class>
                #           default directory object class:
                #               S1, S2, S4, SX, RP_2G1, RP_2G2, RP_2GX, RP_3G1,
                #               RP_3G2, RP_3GX, RP_4G1, RP_4G2, RP_4GX, RP_XSF,
                #               S1_ECHO, RP_2G1_ECHO, RP_3G1_ECHO, RP_4G1_ECHO,
                #               RP_3G1_SR, RP_2G1_SR, S1_SR, EC_2P1G1, EC_2P2G1,
                #               EC_8P2G1
                self.dir_oclass = FormattedParameter("--dir-oclass={}")
                #   --file-oclass=<object_class>
                #           default file object class:
                #               S1, S2, S4, SX, RP_2G1, RP_2G2, RP_2GX, RP_3G1,
                #               RP_3G2, RP_3GX, RP_4G1, RP_4G2, RP_4GX, RP_XSF,
                #               S1_ECHO, RP_2G1_ECHO, RP_3G1_ECHO, RP_4G1_ECHO,
                #               RP_3G1_SR, RP_2G1_SR, S1_SR, EC_2P1G1, EC_2P2G1,
                #               EC_8P2G1
                self.file_oclass = FormattedParameter("--file-oclass={}")
                #   --chunk-size=BYTES
                #           chunk size of files created. Supports suffixes:
                #               K (KB), M (MB), G (GB), T (TB), P (PB), E (EB)
                self.chunk_size = FormattedParameter("--chunk-size={}")
                #   --properties=<name>:<value>[,<name>:<value>,...]
                #           - supported names:
                #               label, cksum, cksum_size, srv_cksum, rf
                #           - supported values:
                #               label:      <any string>
                #               cksum:      off, crc[16,32,64], sha1
                #               cksum_size: <any size>
                #               srv_cksum:  on, off
                #               rf:         [0-4]
                self.properties = FormattedParameter("--properties={}")
                #   --acl-file=PATH
                #           input file containing ACL
                self.acl_file = FormattedParameter("--acl-file={}", None)
                #   --attrs=<name>:<value>[,<name>:<value>,...]
                #           user-defined attributes
                self.attrs = FormattedParameter("--attrs={}", None)

        class CreateSnapSubCommand(CommonContainerSubCommand):
            """Defines an object for the daos container create-snap command."""

            def __init__(self):
                """Create a daos container create-snap command object."""
                super().__init__("create-snap")
                self.epc = FormattedParameter("--epc={}")
                self.snap = FormattedParameter("--snap={}")

        class DelAttrSubCommand(CommonContainerSubCommand):
            """Defines an object for the daos container del-attr command."""

            def __init__(self):
                """Create a daos container del-attr command object."""
                super().__init__("del-attr")
                self.key = BasicParameter(None, position=3)

        class DeleteAclSubCommand(CommonContainerSubCommand):
            """Defines an object for the daos container delete-acl command."""

            def __init__(self):
                """Create a daos container delete-acl command object."""
                super().__init__("delete-acl")
                self.principal = FormattedParameter("--principal={}")

        class DestroySubCommand(CommonContainerSubCommand):
            """Defines an object for the daos container destroy command."""

            def __init__(self):
                """Create a daos container destroy command object."""
                super().__init__("destroy")
                self.force = FormattedParameter("--force", False)

        class DestroySnapSubCommand(CommonContainerSubCommand):
            """Defines an object for the daos container destroy-snap command."""

            def __init__(self):
                """Create a daos container destroy-snap command object."""
                super().__init__("destroy-snap")
                self.epc = FormattedParameter("--epc={}")
                self.epcrange = FormattedParameter("--epcrange={}")
                self.snap = FormattedParameter("--snap={}")

        class GetAclSubCommand(CommonContainerSubCommand):
            """Defines an object for the daos container get-acl command."""

            def __init__(self):
                """Create a daos container get-acl command object."""
                super().__init__("get-acl")
                # pylint: disable=wrong-spelling-in-comment
                # Additional daos container create parameters:
                #   --verbose
                #           verbose mode (get-acl)
                self.verbose = FormattedParameter("--verbose", False)
                #   --outfile=PATH
                #           write ACL to file (get-acl)
                self.outfile = FormattedParameter("--outfile={}")
                #     -f, --force
                #           overwrite existing outfile
                self.force = FormattedParameter("--force", False)

        class GetAttrSubCommand(CommonContainerSubCommand):
            """Defines an object for the daos container get-attr command."""

            def __init__(self):
                """Create a daos container get-attr command object."""
                super().__init__("get-attr")
                self.attr = BasicParameter(None, position=3)

        class GetPropSubCommand(CommonContainerSubCommand):
            """Defines an object for the daos container get-prop command."""

            def __init__(self):
                """Create a daos container get-prop command object."""
                super().__init__("get-prop")
                self.prop = BasicParameter(None, position=3)

        class ListSubCommand(CommandWithParameters):
            """Defines an object for the daos container list command."""

            def __init__(self):
                """Create a daos container list command object."""
                super().__init__("/run/daos/container/list/*", "list")
                self.pool = BasicParameter(None, position=1)
                self.sys_name = FormattedParameter("--sys-name={}")

        class ListAttrsSubCommand(CommonContainerSubCommand):
            """Defines an object for the daos container list-attrs command."""

            def __init__(self):
                """Create a daos container list-attrs command object."""
                super().__init__("list-attrs")
                self.verbose = FormattedParameter("--verbose", False)

        class ListObjectsSubCommand(CommonContainerSubCommand):
            """Defines an object for the daos container list-objects command."""

            def __init__(self):
                """Create a daos container list-objects command object."""
                super().__init__("list-objects")
                self.epc = FormattedParameter("--epc={}")

        class ListSnapsSubCommand(CommonContainerSubCommand):
            """Defines an object for the daos container list-snaps command."""

            def __init__(self):
                """Create a daos container list-snaps command object."""
                super().__init__("list-snaps")

        class OverwriteAclSubCommand(CommonContainerSubCommand):
            """Defines an object for the daos container overwrite-acl cmd."""

            def __init__(self):
                """Create a daos container overwrite-acl command object."""
                super().__init__("overwrite-acl")
                self.acl_file = FormattedParameter("--acl-file={}")

        class QuerySubCommand(CommonContainerSubCommand):
            """Defines an object for the daos container query command."""

            def __init__(self):
                """Create a daos container query command object."""
                super().__init__("query")

        class RollbackSubCommand(CommonContainerSubCommand):
            """Defines an object for the daos container rollback command."""

            def __init__(self):
                """Create a daos container rollback command object."""
                super().__init__("rollback")
                self.snap = FormattedParameter("--snap={}")
                self.epc = FormattedParameter("--epc={}")

        class SetAttrSubCommand(CommonContainerSubCommand):
            """Defines an object for the daos container set-attr command."""

            def __init__(self):
                """Create a daos container set-attr command object."""
                super().__init__("set-attr")
                self.attr = BasicParameter(None, position=3)

        class SetOwnerSubCommand(CommonContainerSubCommand):
            """Defines an object for the daos container set-owner command."""

            def __init__(self):
                """Create a daos container set-owner command object."""
                super().__init__("set-owner")
                self.user = FormattedParameter("--user={}")
                self.group = FormattedParameter("--group={}")
                self.uid = FormattedParameter("--uid={}")
                self.gid = FormattedParameter("--gid={}")
                self.no_check = FormattedParameter("--no-check", False)

        class SetPropSubCommand(CommonContainerSubCommand):
            """Defines an object for the daos container set-prop command."""

            def __init__(self):
                """Create a daos container set-prop command object."""
                super().__init__("set-prop")
                self.prop = BasicParameter(None, position=3)

        class StatSubCommand(CommonContainerSubCommand):
            """Defines an object for the daos container stat command."""

            def __init__(self):
                """Create a daos container stat command object."""
                super().__init__("stat")

        class UpdateAclSubCommand(CommonContainerSubCommand):
            """Defines an object for the daos container update-acl command."""

            def __init__(self):
                """Create a daos container update-acl command object."""
                super().__init__("update-acl")
                self.acl_file = FormattedParameter("--acl-file={}")
                self.entry = FormattedParameter("--entry={}")

    class FaultsSubCommand(CommandWithSubCommand):
        """Defines an object for the daos faults sub command."""

        def __init__(self):
            """Create a daos faults subcommand object."""
            super().__init__("/run/daos/faults/*", "faults")

        def get_sub_command_class(self):
            # pylint: disable=redefined-variable-type
            """Get the daos faults sub command object."""
            if self.sub_command.value == "container":
                self.sub_command_class = self.ContainerSubCommand()
            elif self.sub_command.value == "set-param":
                self.sub_command_class = self.SetParamSubCommand()
            else:
                self.sub_command_class = None

        class CommonFaultsSubCommand(CommandWithParameters):
            """Defines an object for the common daos faults sub-command."""

            def __init__(self, sub_command):
                """Create a common daos faults sub-command object.

                Args:
                    sub_command (str): sub-command name
                """
                super().__init__("/run/daos/faults/{}/*".format(sub_command), sub_command)
                self.rank = FormattedParameter("--rank={}")
                self.frequency = FormattedParameter("--frequency={}", None)
                self.location = FormattedParameter("--location={}", None)

        class ContainerSubCommand(CommonFaultsSubCommand):
            """Defines an object for the daos faults container command."""

            def __init__(self):
                """Create a daos faults container object."""
                super().__init__("container")
                self.pool = BasicParameter(None, position=1)
                self.cont = BasicParameter(None, position=2)
                self.sys_name = FormattedParameter("--sys-name={}", None)
                self.path = FormattedParameter("--path={}", None)

        class SetParamSubCommand(CommonFaultsSubCommand):
            """Defines an object for the daos faults set-param command."""

            def __init__(self):
                """Create a daos faults set-param object."""
                super().__init__("set-param")
                self.value = FormattedParameter("--value={}", None)

    class ObjectSubCommand(CommandWithSubCommand):
        """Defines an object for the daos object sub command."""

        def __init__(self):
            """Create a daos object subcommand object."""
            super().__init__("/run/daos/object/*", "object")

        def get_sub_command_class(self):
            # pylint: disable=redefined-variable-type
            """Get the dmg network sub command object."""
            if self.sub_command.value == "query":
                self.sub_command_class = self.QuerySubCommand()
            elif self.sub_command.value == "list-keys":
                self.sub_command_class = self.ListKeysSubCommand()
            elif self.sub_command.value == "dump":
                self.sub_command_class = self.DumpSubCommand()
            else:
                self.sub_command_class = None

        class CommonObjectSubCommand(CommandWithParameters):
            """Defines an object for the common daos object sub-command."""

            def __init__(self, sub_command):
                """Create a common daos object sub-command object.

                Args:
                    sub_command (str): sub-command name
                """
                super().__init__("/run/daos/object/{}/*".format(sub_command), sub_command)
                self.pool = BasicParameter(None, position=1)
                self.cont = BasicParameter(None, position=2)
                self.sys_name = FormattedParameter("--sys-name={}")
                self.oid = FormattedParameter("--oid={}")

        class QuerySubCommand(CommonObjectSubCommand):
            """Defines an object for the daos object query command."""

            def __init__(self):
                """Create a daos object query command object."""
                super().__init__("query")

        class ListKeysSubCommand(CommonObjectSubCommand):
            """Defines an object for the daos object list-keys command."""

            def __init__(self):
                """Create a daos object list-keys command object."""
                super().__init__("list-keys")

        class DumpSubCommand(CommonObjectSubCommand):
            """Defines an object for the daos object dump command."""

            def __init__(self):
                """Create a daos object dump command object."""
                super().__init__("dump")

    class FilesystemSubCommand(CommandWithSubCommand):
        """Defines an object for the daos filesystem sub command."""

        def __init__(self):
            """Create a daos filesystem subcommand object."""
            super().__init__("/run/daos/filesystem/*", "filesystem")

        def get_sub_command_class(self):
            # pylint: disable=redefined-variable-type
            """Get the daos filesystem sub command object."""
            if self.sub_command.value == "copy":
                self.sub_command_class = self.CopySubCommand()
            elif self.sub_command.value == "evict":
                self.sub_command_class = self.EvictSubCommand()
            else:
                self.sub_command_class = None

        class CommonFilesystemSubCommand(CommandWithParameters):
            """Defines an object for the common daos filesystem sub-command."""

            def __init__(self, sub_command):
                """Create a common daos filesystem sub-command object.

                Args:
                    sub_command (str): sub-command name
                """
                super().__init__("/run/daos/filesystem/{}/*".format(sub_command), sub_command)

        class CopySubCommand(CommonFilesystemSubCommand):
            """Defines an object for the daos filesystem copy command."""

            def __init__(self):
                """Create a daos filesystem copy command object."""
                super().__init__("copy")
                #   --src=<type>:<pool/cont | path>
                #   supported types are daos, posix
                self.src = FormattedParameter("--src={}")
                #   --src=<type>:<pool/cont | path>
                #   supported types are daos, posix
                self.dst = FormattedParameter("--dst={}")
                # filename to write and read container properties
                self.preserve_props = FormattedParameter("--preserve-props={}")

        class EvictSubCommand(CommonFilesystemSubCommand):
            """Defines an object for the daos filesystem evict command."""

            def __init__(self):
                """Create a daos filesystem evict command object."""
                super().__init__("evict")
                self.path = BasicParameter(None, position=1)

    class SystemSubCommand(CommandWithSubCommand):
        """Defines an object for the daos system subcommand."""

        def __init__(self):
            """Create a daos system subcommand object."""
            super().__init__("/run/daos/system/*", "system")

        def get_sub_command_class(self):
            # pylint: disable=redefined-variable-type
            """Get the daos system sub command object."""
            if self.sub_command.value == "query":
                self.sub_command_class = self.QuerySubCommand()
            else:
                self.sub_command_class = None

        class CommonSystemSubCommand(CommandWithParameters):
            """Defines an object for the common daos system sub-command."""

            def __init__(self, sub_command):
                """Create a common daos system sub-command object.

                Args:
                    sub_command (str): sub-command name
                """
                super().__init__("/run/daos/system/{}/*".format(sub_command), sub_command)

        class QuerySubCommand(CommonSystemSubCommand):
            """Defines an object for the daos system query command."""

            def __init__(self):
                """Create a daos system query command object."""
                super().__init__("query")

    class VersionSubCommand(CommandWithSubCommand):
        """Defines an object for the daos version sub command."""

        def __init__(self):
            """Create a dmg version subcommand object."""
            super().__init__("/run/daos/version/*", "version")
