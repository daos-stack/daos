"""
  (C) Copyright 2018-2024 Intel Corporation.
  (C) Copyright 2025-2026 Hewlett Packard Enterprise Development LP

  SPDX-License-Identifier: BSD-2-Clause-Patent
"""
# pylint: disable=too-many-lines
import re
import time
from collections import defaultdict
from grp import getgrgid
from logging import getLogger
from pwd import getpwuid

from dmg_utils_base import DmgCommandBase
from dmg_utils_params import DmgTransportCredentials, DmgYamlParameters
from exception_utils import CommandFailure
from general_utils import dict_to_str, get_numeric_list, list_to_str


class DmgJsonCommandFailure(CommandFailure):
    """Exception raised when a dmg --json command fails."""


def get_dmg_command(group, cert_dir, bin_dir, config_file, config_temp=None, hostlist_suffix=None):
    """Get a dmg command object.

    Args:
        group (str): daos_server group name
        cert_dir (str): directory in which to copy certificates
        bin_dir (str): location of the dmg executable
        config_file (str): configuration file name and path
        config_temp (str, optional): file name and path to use to generate the
            configuration file locally and then copy it to all the hosts using
            the config_file specification. Defaults to None, which creates and
            utilizes the file specified by config_file.
        hostlist_suffix (str, optional): Suffix to append to each host name.
            Defaults to None.

    Returns:
        DmgCommand: the dmg command object

    """
    transport_config = DmgTransportCredentials(cert_dir)
    config = DmgYamlParameters(config_file, group, transport_config)
    command = DmgCommand(bin_dir, config, hostlist_suffix)
    if config_temp:
        # Setup the DaosServerCommand to write the config file data to the
        # temporary file and then copy the file to all the hosts using the
        # assigned filename
        command.temporary_file = config_temp
    return command


class DmgCommand(DmgCommandBase):
    # pylint: disable=too-many-public-methods
    """Defines a object representing a dmg command with helper methods."""

    # As the handling of these regular expressions are moved inside their
    # respective methods, they should be removed from this definition.
    METHOD_REGEX = {
        "run":
            r"(.*)",
    }

    def _get_new(self):
        """Get a new object based upon this one.

        Returns:
            DmgCommand: a new DmgCommand object
        """
        return DmgCommand(self._path, self.yaml, self.hostlist_suffix)

    def network_scan(self, provider=None):
        """Get the result of the dmg network scan command.

        Args:
            provider (str): name of network provider tied to the device

        Raises:
            CommandFailure: if the dmg network scan command fails.

        Returns:
            dict: the dmg json command output converted to a python dictionary

        """
        # Sample json output for --provider=all. Output is abbreviated.
        # {
        #   "response": {
        #     "host_errors": {},
        #     "HostFabrics": {
        #     "7046809990821404843": {
        #         "HostFabric": {
        #           "Interfaces": [
        #             {
        #               "Provider": "ofi+tcp",
        #               "Device": "ib1",
        #               "NumaNode": 1,
        #               "Priority": 0,
        #               "NetDevClass": 32
        #             },
        #             {
        #               "Provider": "ofi+tcp",
        #               "Device": "ib0",
        #               "NumaNode": 0,
        #               "Priority": 1,
        #               "NetDevClass": 32
        #             },
        #             {
        #               "Provider": "ofi+verbs;ofi_rxm",
        #               "Device": "ib0",
        #               "NumaNode": 0,
        #               "Priority": 2,
        #               "NetDevClass": 32
        #             },
        #             {
        #               "Provider": "ofi+verbs;ofi_rxm",
        #               "Device": "ib1",
        #               "NumaNode": 1,
        #               "Priority": 3,
        #               "NetDevClass": 32
        #             }
        #           ],
        #           "Providers": [
        #             "ofi+verbs;ofi_rxm",
        #             "ofi+verbs",
        #             "ofi+tcp",
        #             "ofi+sockets"
        #           ],
        #           "NumaCount": 2,
        #           "CoresPerNuma": 24
        #         },
        #         "HostSet": "localhost:10001"
        #       }
        #     }
        #   },
        #   "error": null,
        #   "status": 0
        # }
        return self._get_json_result(("network", "scan"), provider=provider)

    def storage_scan(self, verbose=False):
        """Get the result of the dmg storage scan command.

        Args:
            verbose (bool, optional): create verbose output. Defaults to False.

        Raises:
            CommandFailure: if the dmg storage scan command fails.

        Returns:
            dict: the dmg json command output converted to a python dictionary

        """
        # Sample json output. --verbose and non-verbose combined. Output is
        # abbreviated.
        # {
        #     "response": {
        #         "host_errors": {},
        #         "HostStorage": {
        #         "5044895924483624073": {
        #             "storage": {
        #             "nvme_devices": [
        #                 {
        #                     "info": "",
        #                     "model": "INTEL SSDPED1K750GA",
        #                     "serial": "PHKS750500GU750BGN",
        #                     "pci_addr": "0000:90:00.0",
        #                     "fw_rev": "E2010435",
        #                     "socket_id": 1,
        #                     "health_stats": null,
        #                     "namespaces": [
        #                       {
        #                         "id": 1 ,
        #                         "size": 750156374016
        #                       }
        #                     ],
        #                   "smd_devices": null
        #                 },
        #                 {
        #                     "info": "",
        #                     "model": "",
        #                     "serial": "",
        #                     "pci_addr": "0000:da:00.0",
        #                     "fw_rev": "",
        #                     "socket_id": 1,
        #                     "health_stats": null,
        #                     "namespaces": [
        #                       {
        #                         "id": 1,
        #                         "size": 750156374016
        #                       }
        #                   ],
        #                   "smd_devices": null
        #                 }
        #             ],
        #             "scm_modules": null,
        #             "scm_namespaces": [
        #                 {
        #                     "uuid": "2270f4a6-b24b-4dba-a450-6f2d5d688708",
        #                     "blockdev": "pmem1",
        #                     "dev": "namespace1.0",
        #                     "numa_node": 1,
        #                     "size": 3183575302144,
        #                     "mount": null
        #                 },
        #                 {
        #                     "uuid": "7963f81a-0a6b-4cca-9845-bb68f0e81c46",
        #                     "blockdev": "pmem0",
        #                     "dev": "namespace0.0",
        #                     "numa_node": 0,
        #                     "size": 3183575302144,
        #                     "mount": null
        #                 }
        #             ],
        #             "scm_mount_points": null,
        #             "smd_info": null,
        #             "reboot_required": false
        #           },
        #           "hosts": "localhost:10001"
        #         }
        #       }
        #     },
        #     "error": null,
        #     "status": 0
        # }
        return self._get_json_result(("storage", "scan"), verbose=verbose)

    def storage_format(self, force=False, timeout=30, verbose=False):
        """Get the result of the dmg storage format command.

        Args:
            force (bool): force storage format on a host, stopping any
                running engines (CAUTION: destructive operation).
                This will create control-plane related metadata i.e. superblock
                file and reformat if the storage media is available and
                formattable.  Defaults to False
            timeout: seconds after which the format is considered a failure and
                times out.
            verbose (bool): show results of each SCM & NVMe device format
                operation.

        Returns:
            CmdResult: an avocado CmdResult object containing the dmg command
                information, e.g. exit status, stdout, stderr, etc.

        Raises:
            CommandFailure: if the dmg storage format command fails.

        """
        saved_timeout = self.timeout
        try:
            self.timeout = timeout
            self._get_result(
                ("storage", "format"), force=force, verbose=verbose)
        finally:
            self.timeout = saved_timeout
        return self.result

    def storage_set_faulty(self, host, uuid, force=True):
        """Get the result of the 'dmg storage set nvme-faulty' command.

        Args:
            host (str): Identifier of host on which action should be performed.
            uuid (str): Device UUID to query.
            force (bool, optional): Force setting device state to FAULTY.
                Defaults to True.
        """
        return self._get_json_result(
            ("storage", "set", "nvme-faulty"), host=host, uuid=uuid,
            force=force)

    def storage_query_list_devices(self, rank=None, health=False, uuid=None):
        """Get the result of the 'dmg storage query list-devices' command.

        Args:
            rank (int, optional): Limit response to devices on this rank.
                Defaults to None.
            health (bool, optional): Include device health in response.
                Defaults to false.
            uuid (str, optional): device UUID. Defaults to None.

        Raises:
            CommandFailure: if the dmg storage query list-devices command fails.

        Returns:
            dict: the dmg json command output converted to a python dictionary

        """
        return self._get_json_result(
            ("storage", "query", "list-devices"), rank=rank, health=health,
            uuid=uuid)

    def storage_query_list_pools(self, uuid=None, rank=None, verbose=False):
        """Get the result of the 'dmg storage query list-pools' command.

        Args:
            uuid (str): Device UUID to query. Defaults to None.
            rank (int, optional): Limit response to pools on this rank.
                Defaults to None.
            verbose (bool, optional): create verbose output. Defaults to False.

        Raises:
            CommandFailure: if the dmg storage query list-pools command fails.

        Returns:
            dict: the dmg json command output converted to a python dictionary

        """
        return self._get_json_result(
            ("storage", "query", "list-pools"), uuid=uuid, rank=rank, verbose=verbose)

    def storage_led_identify(self, timeout=None, reset=False, ids=None):
        """Get the result of the 'dmg storage led identify".

        Args:
            timeout (str, optional): Length of time for LED to blink. Defaults to None.
            reset (bool, optional): Reset the LED status to previous state. Defaults to False.
            ids (str, optional): Comma separated device id. Defaults to None.

        Returns:
            dict: JSON formatted dmg command result.

        Raises:
            CommandFailure: if the dmg storage led identify command fails.

        """
        return self._get_json_result(
            ("storage", "led", "identify"), timeout=timeout,
            reset=reset, ids=ids)

    def storage_led_check(self, ids=None):
        """Get the result of the 'dmg storage led check".

        Args:
            ids (str, optional): Comma separated device id. Defaults to None.

        Returns:
            dict: JSON formatted dmg command result.

        Raises:
            CommandFailure: if the dmg storage led check command fails.

        """
        return self._get_json_result(
            ("storage", "led", "check"), ids=ids)

    def storage_replace_nvme(self, host, old_uuid, new_uuid):
        """Get the result of the 'dmg storage replace nvme' command.

        Args:
            host (str): Identifier of host on which action should be performed.
            old_uuid (str): Old NVME Device ID.
            new_uuid (str): New NVME Device ID replacing the old device.

        Returns:
            dict: JSON formatted dmg command result.

        Raises:
            CommandFailure: if the dmg storage query command fails.

        """
        return self._get_json_result(
            ("storage", "replace", "nvme"), host=host, old_uuid=old_uuid,
            new_uuid=new_uuid)

    def storage_scan_nvme_health(self):
        """Get the result of the 'dmg storage scan --nvme-health' command.

        Returns:
            CmdResult: an avocado CmdResult object containing the dmg command
                information, e.g. exit status, stdout, stderr, etc.

        Raises:
            CommandFailure: If dmg storage scan --nvme-health command fails.

        """
        return self._get_result(("storage", "scan"), nvme_health=True)

    def storage_query_usage(self, **kwargs):
        """Get the result of the 'dmg storage query usage' command.

        Raises:
            CommandFailure: if the dmg storage query usage command fails.

        Returns:
            dict: the dmg json command output converted to a python dictionary

        """
        # {
        #   "response": {
        #     "host_errors": {},
        #     "HostStorage": {
        #       "12630866472711427587": {
        #         "storage": {
        #           "nvme_devices": [
        #             {
        #               "info": "",
        #               "model": "INTEL SSDPEDMD400G4",
        #               "serial": "CVFT534200AY400BGN",
        #               "pci_addr": "0000:05:00.0",
        #               "fw_rev": "8DV10131",
        #               "vendor_id": "0x8086",
        #               "pci_type": "",
        #               "socket_id": 0,
        #               "health_stats": null,
        #               "namespaces": [
        #                 {
        #                   "id": 1,
        #                   "size": 400088457216
        #                 }
        #               ],
        #               "smd_devices": [
        #                 {
        #                   "role_bits": 0,
        #                   "uuid": "259608d1-c469-4684-9986-9f7708b20ca3",
        #                   "tgt_ids": [ 0, 1, 2, 3, 4, 5, 6, 7 ],
        #                   "rank": 0,
        #                   "total_bytes": 398358216704,
        #                   "avail_bytes": 0,
        #                   "usable_bytes": 0
        #                   "cluster_size": 1073741824,
        #                   "meta_size": 0,
        #                   "meta_wal_size": 0,
        #                   "rdb_size": 134217728,
        #                   "rdb_wal_size": 268435456,
        #                   "roles": "NA",
        #                   "has_sys_xs": false,
        #                   "ctrlr": {
        #                     "info": "",
        #                     "model": "",
        #                     "serial": "",
        #                     "pci_addr": "",
        #                     "fw_rev": "",
        #                     "vendor_id": "",
        #                     "pci_type": "",
        #                     "socket_id": 0,
        #                     "health_stats": null,
        #                     "namespaces": null,
        #                     "smd_devices": null,
        #                     "dev_state": "UNKNOWN",
        #                     "led_state": "OFF"
        #                   },
        #                   "ctrlr_namespace_id": 1
        #                 }
        #               ]
        #               "dev_state": "NORMAL",
        #               "led_state": "NA",
        #             }
        #           ],
        #           "scm_modules": null,
        #           "scm_namespaces": [
        #             {
        #               "uuid": "",
        #               "blockdev": "ramdisk",
        #               "dev": "",
        #               "numa_node": 0,
        #               "size": 17179869184,
        #               "mount": {
        #                 "class": "ram",
        #                 "device_list": null,
        #                 "info": "",
        #                 "path": "/mnt/daos",
        #                 "rank": 0,
        #                 "total_bytes": 17179869184,
        #                 "avail_bytes": 0
        #                 "usable_bytes": 0
        #               }
        #             }
        #           ],
        #           "scm_mount_points": null,
        #           "smd_info": null,
        #           "reboot_required": false
        #         },
        #         "hosts": "wolf-67:10001"
        #       }
        #     }
        #   },
        #   "error": null,
        #   "status": 0
        # }
        return self._get_json_result(("storage", "query", "usage"), **kwargs)

    def server_set_logmasks(self, masks=None, streams=None, subsystems=None, raise_exception=None):
        """Set engine log-masks at runtime.

        Args:
            masks (str, optional): log masks to set. Defaults to None.
            streams (str, optional): log debug streams to set. Defaults to None.
            subsystems (str, optional): logging subsystems to enable. Defaults to None (interpreted
                as enable all).
            raise_exception (bool, optional): whether or not to raise an exception if the command
                fails. This overrides the self.exit_status_exception
                setting if defined. Defaults to None.

        Raises:
            CommandFailure: if the dmg server set logmasks command fails.

        Returns:
            dict: the dmg json command output converted to a python dictionary

        """
        # Example JSON output:
        # {
        #   "response": {
        #     "host_errors": {}
        #   },
        #   "error": null,
        #   "status": 0
        # }

        return self._get_json_result(("server", "set-logmasks"),
                                     raise_exception=raise_exception, masks=masks, streams=streams,
                                     subsystems=subsystems)

    def support_collect_log(self, stop_on_error=None, target_folder=None, archive=None,
                            extra_logs_dir=None, target_host=None):
        """Collect logs for debug purpose.

        Args:
            stop_on_error (bool, optional): Stop the collect-log command on very first error.
            target (str, optional): Target Folder location to copy logs
            archive (bool, optional): Archive the log/config files
            extra_logs_dir (str, optional): Collect the Logs from given custom directory
            target-host (str, optional): R sync all the logs to target system
        Raises:
            CommandFailure: if the dmg support collect-log command fails.

        Returns:
            dict: the dmg json command output converted to a python dictionary

        """
        kwargs = {
            "stop_on_error": stop_on_error,
            "target_folder": target_folder,
            "archive": archive,
            "extra_logs_dir": extra_logs_dir,
            "target_host": target_host,
        }

        return self._get_json_result(("support", "collect-log"), **kwargs)

    def pool_create(self, scm_size, uid=None, gid=None, nvme_size=None,
                    target_list=None, svcn=None, acl_file=None, size=None,
                    tier_ratio=None, properties=None, label=None, nranks=None,
                    mem_ratio=None):
        # pylint: disable=too-many-arguments
        """Create a pool with the dmg command.

        The uid and gid method arguments can be specified as either an integer
        or a string.  If an integer value is specified it will be converted into
        the corresponding user/group name string.

        Args:
            scm_size (int): SCM pool size to create.
            uid (object, optional): User ID with privileges. Defaults to None.
            gid (object, optional): Group ID with privileges. Defaults to None.
            nvme_size (str, optional): NVMe size. Defaults to None.
            target_list (list, optional): a list of storage server unique
                identifiers (ranks) for the DAOS pool
            svcn (str, optional): Number of pool service replicas. Defaults to
                None, in which case the default value is set by the server.
            acl_file (str, optional): ACL file. Defaults to None.
            size (str, optional): NVMe pool size to create with tier_ratio.
                Defaults to None.
            tier_ratio (str, optional): SCM pool size to create as a ratio of
                size. Defaults to None.
            properties (str, optional): Comma separated name:value string
                Defaults to None
            label (str, optional): Pool label. Defaults to None.
            nranks (str, optional): Number of ranks to use. Defaults to None
            mem_ratio (str, optional): memory file to metadata storage size ratio.
                Defaults to None.

        Raises:
            CommandFailure: if the 'dmg pool create' command fails and
                self.exit_status_exception is set to True.

        Returns:
            dict: a dictionary containing the 'uuid' and 'svc' of the new pool
                successfully extracted form the dmg command result.

        """
        kwargs = {
            "user": getpwuid(uid).pw_name if isinstance(uid, int) else uid,
            "group": getgrgid(gid).gr_name if isinstance(gid, int) else gid,
            "size": size,
            "tier_ratio": tier_ratio,
            "scm_size": scm_size,
            "nvme_size": nvme_size,
            "nsvc": svcn,
            "acl_file": acl_file,
            "properties": properties,
            "label": label,
            "nranks": nranks,
            "mem_ratio": mem_ratio
        }

        if target_list is not None:
            kwargs["ranks"] = ",".join([str(target) for target in target_list])

        # Extract the new pool UUID and SVC list from the command output
        data = {}
        # Sample json output.
        # "response": {
        #   "uuid": "ebac9285-61ec-4d2e-aa2d-4d0f7dd6b7d6",
        #   "svc_reps": [
        #     0
        #   ],
        #   "tgt_ranks": [
        #     0,
        #     1
        #   ],
        #   "tier_bytes": [
        #     256000000,
        #     0
        #   ],
        #   "mem_file_bytes": 256000000
        # },
        # "error": null,
        # "status": 0
        output = self._get_json_result(("pool", "create"), json_err=True, **kwargs)
        if output["error"] is not None:
            self.log.error(output["error"])
            if self.exit_status_exception:
                raise DmgJsonCommandFailure(output["error"])

        if output["response"] is None:
            return data

        data["status"] = output["status"]
        data["uuid"] = output["response"]["uuid"]
        data["svc"] = ",".join([str(svc) for svc in output["response"]["svc_reps"]])
        data["leader"] = output["response"]["svc_ldr"]
        data["ranks"] = ",".join([str(r) for r in output["response"]["tgt_ranks"]])
        data["scm_per_rank"] = output["response"]["tier_bytes"][0]
        data["nvme_per_rank"] = output["response"]["tier_bytes"][1]

        # Maintain backwards compatibility with v2.6.1, where this does not exist
        if "memfile_per_rank" in output["response"]:
            data["memfile_per_rank"] = output["response"]["mem_file_bytes"]

        return data

    def pool_delete_acl(self, pool, principal):
        """Delete the acl for a given pool.

        Args:
            pool (str): Pool for which to delete the ACL.
            principal (str): principal to be deleted

        Returns:
            CmdResult: Object that contains exit status, stdout, and other
                information.

        Raises:
            CommandFailure: if the dmg pool delete-acl command fails.

        """
        return self._get_result(
            ("pool", "delete-acl"), pool=pool, principal=principal)

    def pool_destroy(self, pool, force=True, recursive=True):
        """Destroy a pool with the dmg command.

        Args:
            pool (str): Pool UUID to destroy.
            force (bool, optional): Force removal of pool. Defaults to True.
            recursive (bool, optional): Remove pool with containers. Defaults to True.

        Returns:
            CmdResult: Object that contains exit status, stdout, and other information.

        Raises:
            CommandFailure: if the dmg pool destroy command fails.

        """
        return self._get_result(("pool", "destroy"), pool=pool, force=force, recursive=recursive)

    def pool_drain(self, pool, ranks, tgt_idx=None, wait=False):
        """Drain a daos_server from the pool.

        Args:
            pool (str): Pool uuid.
            ranks (str): Comma separated daos_server-rank ranges to drain e.g.
                "0,2-5".
            tgt_idx (list, optional): targets to drain on ranks e.g. "1,2".
                Defaults to None.
            wait (bool, optional): if True, pass --wait so dmg blocks until the
                triggered rebuild completes. Defaults to False.

        Returns:
            CmdResult: Object that contains exit status, stdout, and other
                       information.

        Raises:
            CommandFailure: if the dmg pool drain command fails.

        """
        return self._get_result(
            ("pool", "drain"), pool=pool, ranks=ranks, tgt_idx=tgt_idx, wait=wait)

    def pool_evict(self, pool):
        """Evict a pool.

        Args:
            pool (str):  UUID of DAOS pool to evict connection to

        Returns:
            CmdResult: Object that contains exit status, stdout, and other
                information.

        Raises:
            CommandFailure: if the dmg pool evict command fails.

        """
        return self._get_result(("pool", "evict"), pool=pool)

    def pool_exclude(self, pool, ranks, tgt_idx=None, force=False, wait=False):
        """Exclude a daos_server from the pool.

        Args:
            pool (str): Pool uuid.
            ranks (str): Comma separated daos_server-rank ranges to exclude e.g.
                "0,2-5".
            tgt_idx (list, optional): targets to exclude on ranks e.g. "1,2".
                Defaults to None.
            force (bool, optional): force exclusion regardless of data loss. Defaults to False
            wait (bool, optional): if True, pass --wait so dmg blocks until the
                triggered rebuild completes. Defaults to False.

        Returns:
            CmdResult: Object that contains exit status, stdout, and other
                       information.

        Raises:
            CommandFailure: if the dmg pool exclude command fails.

        """
        return self._get_result(
            ("pool", "exclude"), pool=pool, ranks=ranks, tgt_idx=tgt_idx, force=force,
            wait=wait)

    def pool_extend(self, pool, ranks, wait=False):
        """Extend the daos_server pool.

        Args:
            pool (str): Pool uuid.
            ranks (str): Comma separated daos_server-rank ranges to extend e.g.
                "0,2-5".
            wait (bool, optional): if True, pass --wait so dmg blocks until the
                triggered rebuild completes. Defaults to False.

        Returns:
            CmdResult: Object that contains exit status, stdout, and other
                       information.

        Raises:
            CommandFailure: if the dmg pool extend command fails.

        """
        return self._get_result(
            ("pool", "extend"), pool=pool, ranks=ranks, wait=wait)

    def pool_get_acl(self, pool):
        """Get the ACL for a given pool.

        Args:
            pool (str): Pool for which to get the ACL.

        Returns:
            CmdResult: Object that contains exit status, stdout, and other
                information.

        Raises:
            CommandFailure: if the dmg pool get-acl command fails.

        """
        return self._get_result(("pool", "get-acl"), pool=pool)

    def pool_get_prop(self, pool, name=None):
        """Get the Property for a given pool.

        Args:
            pool (str): Pool for which to get the property.
            name (str or list, optional): Name(s) of specific properties to get. Defaults to None,
                which will get all properties.

        Returns:
            CmdResult: Object that contains exit status, stdout, and other
                information.

        Raises:
            CommandFailure: if the dmg pool get-prop command fails.

        """
        names = None
        if isinstance(name, (list, tuple)):
            names = list_to_str(name, ',')
        elif name is not None:
            names = str(name)
        return self._get_json_result(("pool", "get-prop"), pool=pool, name=names)

    def pool_list(self, no_query=False, verbose=False):
        """List pools.

        Args:
            no_query (bool, optional): If True, do not query for pool stats.
            verbose (bool, optional): If True, use verbose mode.

        Raises:
            CommandFailure: if the dmg pool pool list command fails.

        Returns:
            dict: the dmg json command output converted to a python dictionary

        """
        # Sample verbose JSON Output:
        # {
        #     "response": {
        #         "status": 0,
        #         "pools": [
        #             {
        #                 "uuid": "517217db-47c4-4bb9-aae5-e38ca7b3dafc",
        #                 "label": "mkp1",
        #                 "svc_reps": [
        #                     0
        #                 ],
        #                 "total_targets": 8,
        #                 "disabled_targets": 0,
        #                 "usage": [
        #                     {
        #                         "tier_name": "SCM",
        #                         "size": 3000000000,
        #                         "free": 2995801112,
        #                         "imbalance": 0
        #                     },
        #                     {
        #                         "tier_name": "NVME",
        #                         "size": 47000000000,
        #                         "free": 26263322624,
        #                         "imbalance": 36
        #                     }
        #                 ]
        #             }
        #         ]
        #     },
        #     "error": null,
        #     "status": 0
        # }
        return self._get_json_result(
            ("pool", "list"), no_query=no_query, verbose=verbose)

    def pool_overwrite_acl(self, pool, acl_file):
        """Overwrite the acl for a given pool.

        Args:
            pool (str): Pool for which to overwrite the ACL.
            acl_file (str): ACL file to update

        Returns:
            CmdResult: Object that contains exit status, stdout, and other
                information.

        Raises:
            CommandFailure: if the dmg pool overwrite-acl command fails.

        """
        return self._get_result(
            ("pool", "overwrite-acl"), pool=pool, acl_file=acl_file)

    def pool_query(self, pool, show_enabled=False, health_only=False):
        """Query a pool with the dmg command.

        Args:
            pool (str): Pool UUID or label to query.
            show_enabled (bool, optional): Display enabled ranks.
            health_only (bool, optional): Only perform pool health related queries.

        Raises:
            CommandFailure: if the dmg pool query command fails.

        Returns:
            dict: the dmg json command output converted to a python dictionary

        """
        # Sample JSON output
        # {
        #     "response": {
        #         "status": 0,
        #         "uuid": "EDAE0965-7A6E-48BD-A71C-A29F199C679F",
        #         "total_targets": 8,
        #         "active_targets": 8,
        #         "total_engines": 1,
        #         "disabled_targets": 0,
        #         "version": 1,
        #         "svc_ldr": 0,
        #         "rebuild": {
        #             "status": 0,
        #             "state": "idle",
        #             "objects": 0,
        #             "records": 0
        #         },
        #         "scm": {
        #             "total": 16000000000,
        #             "free": 15999992320,
        #             "min": 1999999040,
        #             "max": 1999999040,
        #             "mean": 1999999040
        #         },
        #         "nvme": {
        #             "total": 32000000000,
        #             "free": 31999950848,
        #             "min": 3999993856,
        #             "max": 3999993856,
        #             "mean": 3999993856
        #         },
        #         "enabled_ranks": [0,1,3],
        #         "disabled_ranks": [2]
        #     },
        #     "error": null,
        #     "status": 0
        # }
        return self._get_json_result(("pool", "query"), pool=pool,
                                     show_enabled=show_enabled, health_only=health_only)

    def pool_discard(self, pool, ranks, quiesce_sec=None):
        """Submit an asynchronous discard of all targets on the selected ranks.

        Args:
            pool (str): Pool UUID or label.
            ranks (str): Comma-separated engine rank ranges.
            quiesce_sec (int, optional): Quiescence duration in seconds; 0 disables it.
                Defaults to None, which uses the dmg default.

        Returns:
            CmdResult: Command result. Poll pool_query_discard for completion.

        Raises:
            CommandFailure: if the command fails.
        """
        return self._get_result(
            ("pool", "discard"), pool=pool, ranks=ranks, quiesce_sec=quiesce_sec)

    def pool_query_discard(self, pool, ranks):
        """Query the per-rank progress of a pool discard.

        Args:
            pool (str): Pool UUID or label.
            ranks (str): Comma-separated engine rank ranges.

        Returns:
            dict: The dmg JSON output, including response.states.

        Raises:
            CommandFailure: if the command fails.
        """
        return self._get_json_result(("pool", "query-discard"), pool=pool, ranks=ranks)

    def pool_query_targets(self, pool, rank=None, target_idx=None):
        """Call dmg pool query-targets.

        Args:
            pool (str): Pool UUID or label
            rank (str, optional): Engine rank of the targets to be queried
            target_idx (str, optional): Comma-separated list of target idx(s) to be queried

        Raises:
            CommandFailure: if the command fails.

        Returns:
            dict: the dmg json command output converted to a python dictionary

        """
        return self._get_json_result(("pool", "query-targets"), pool=pool,
                                     rank=rank, target_idx=target_idx)

    def pool_reintegrate(self, pool, ranks, tgt_idx=None, wait=False):
        """Reintegrate a daos_server to the pool.

        Args:
            pool (str): Pool uuid.
            ranks (str): Comma separated daos_server-rank ranges to reintegrate
                e.g. "0,2-5".
            tgt_idx (list, optional): targets to reintegrate on ranks e.g. "1,2".
                Defaults to None.
            wait (bool, optional): if True, pass --wait so dmg blocks until the
                triggered rebuild completes. Defaults to False.

        Returns:
            CmdResult: Object that contains exit status, stdout, and other
                       information.

        Raises:
            CommandFailure: if the dmg pool reintegrate command fails.

        """
        return self._get_result(
            ("pool", "reintegrate"), pool=pool, ranks=ranks, tgt_idx=tgt_idx, wait=wait)

    def pool_rebuild_start(self, pool):
        """Rebuild start request submitted to pool.

        Args:
            pool (str): Pool label or uuid.

        Returns:
            CmdResult: Object that contains exit status, stdout, and other information.

        Raises:
            CommandFailure: if the command fails.

        """
        return self._get_result(("pool", "rebuild", "start"), pool=pool)

    def pool_rebuild_stop(self, pool, force=False):
        """Rebuild stop request submitted to pool.

        Args:
            pool (str): Pool label or uuid.
            force (bool): Force stop rebuild.

        Returns:
            CmdResult: Object that contains exit status, stdout, and other information.

        Raises:
            CommandFailure: if the command fails.

        """
        return self._get_result(("pool", "rebuild", "stop"), pool=pool, force=force)

    def pool_set_prop(self, pool, properties):
        """Set property for a given Pool.

        Args:
            pool (str): Pool uuid for which property is supposed to be set.
            properties (str): Property in the form of key:val[,key:val...]

        Returns:
            CmdResult: Object that contains exit status, stdout, and other information.

        Raises:
            CommandFailure: if the dmg pool set-prop command fails.

        """
        return self._get_result(("pool", "set-prop"), pool=pool, properties=properties)

    def pool_update_acl(self, pool, acl_file=None, entry=None):
        """Update the acl for a given pool.

        Args:
            pool (str): Pool for which to update the ACL.
            acl_file (str, optional): ACL file to update
            entry (str, optional): entry to be updated

        Returns:
            CmdResult: Object that contains exit status, stdout, and other
                information.

        Raises:
            CommandFailure: if the dmg pool update-acl command fails.

        """
        return self._get_result(
            ("pool", "update-acl"), pool=pool, acl_file=acl_file, entry=entry)

    def pool_upgrade(self, pool):
        """Call dmg pool upgrade.

        Args:
            pool (str): pool to upgrade

        Returns:
            dict: the dmg json command output converted to a python dictionary

        Raises:
            CommandFailure: if the command fails.

        """
        return self._get_json_result(("pool", "upgrade"), pool=pool)

    def pool_node_auth_enable(self, pool, daos_ca_key=None, output=None, cert=None):
        """Enable node authentication (generate or import a pool CA)."""
        return self._get_json_result(
            ("pool", "node-auth", "enable"), pool=pool,
            daos_ca_key=daos_ca_key, output=output, cert=cert)

    def pool_node_auth_generate_ca(self, pool, daos_ca_cert=None, daos_ca_key=None,
                                   output=None):
        """Generate a pool CA key pair without contacting the system."""
        return self._get_json_result(
            ("pool", "node-auth", "generate-ca"), pool=pool,
            daos_ca_cert=daos_ca_cert, daos_ca_key=daos_ca_key, output=output)

    def pool_node_auth_add_ca(self, pool, daos_ca_key=None, output=None, cert=None):
        """Add a CA to the pool's bundle (rotation)."""
        return self._get_json_result(
            ("pool", "node-auth", "add-ca"), pool=pool,
            daos_ca_key=daos_ca_key, output=output, cert=cert)

    def pool_node_auth_remove_ca(self, pool, fingerprint):
        """Remove a CA from the pool's bundle by fingerprint."""
        return self._get_json_result(
            ("pool", "node-auth", "remove-ca"), pool=pool, fingerprint=fingerprint)

    def pool_node_auth_disable(self, pool):
        """Disable node authentication (remove all pool CAs)."""
        return self._get_json_result(("pool", "node-auth", "disable"), pool=pool)

    def pool_node_auth_status(self, pool):
        """Show the pool's CA bundle and revocation watermarks."""
        return self._get_json_result(("pool", "node-auth", "status"), pool=pool)

    def pool_node_auth_generate_cert(self, pool, pool_ca_key=None, output=None, node=None,
                                     tenant=None):
        """Mint client certs signed by the pool CA without contacting the system."""
        return self._get_json_result(
            ("pool", "node-auth", "generate-cert"), pool=pool, pool_ca_key=pool_ca_key,
            output=output, node=node, tenant=tenant)

    def pool_node_auth_issue(self, pool, pool_ca_key=None, output=None, node=None, tenant=None,
                             replace=False):
        """Mint client certs signed by the pool CA, postdated past any watermark."""
        return self._get_json_result(
            ("pool", "node-auth", "issue"), pool=pool, pool_ca_key=pool_ca_key,
            output=output, node=node, tenant=tenant, replace=replace)

    def pool_node_auth_revoke(self, pool, node=None, tenant=None):
        """Advance the revocation watermark for an identity (no CA key needed)."""
        return self._get_json_result(
            ("pool", "node-auth", "revoke"), pool=pool, node=node, tenant=tenant)

    def cont_set_owner(self, pool, cont, user=None, group=None):
        """Dmg container set-owner to the specified new user/group.

        Args:
            pool (str): Pool label or UUID.
            cont (str): Container label or UUID.
            user (str): new user for the container.
            group (str): new group for the container.

        Returns:
            CmdResult: Object that contains exit status, stdout, and other
                       information.

        Raises:
            CommandFailure: if the dmg pool reintegrate command fails.

        """
        return self._get_json_result(
            ("cont", "set-owner"), pool=pool, cont=cont, user=user, group=group)

    def system_cleanup(self, machinename=None, verbose=True):
        """Release all resources associated with the specified machine.

        Args:
            machinename (str): Specify machine to clean up resources for.
            verbose (bool): Retrieve list of pools cleaned up and handle counts.

        Raises:
            CommandFailure: if the dmg system cleanup command fails.

        Returns:
            dict: dictionary of output in JSON format
        """
        # Sample output:
        #  "response": {
        #    "results": [
        #      {
        #        "status": 0,
        #        "msg": "",
        #        "pool_id": "591ab37d-9efe-4b90-a102-afce50adb8cd",
        #        "count": 6
        #      },
        #      {
        #        "status": 0,
        #        "msg": "",
        #        "pool_id": "168824c4-0000-41e1-a93c-6013a12ae53f",
        #        "count": 6
        #      }
        #    ]
        #  },
        #  "error": null,
        #  "status": 0
        # }

        return self._get_json_result(
            ("system", "cleanup"), machinename=machinename, verbose=verbose)

    def system_clear_exclude(self, ranks=None, rank_hosts=None):
        """Call dmg system clear-exclude.

        Either ranks or rank_hosts is required.

        Args:
            ranks (str, optional): Comma separated rank-ranges to exclude e.g. "0,2-5".
            rank_hosts (str, optional): hostlist representing hosts whose managed ranks are to be
                operated on.

        Raises:
            CommandFailure: if the command fails.

        Returns:
            dict: the dmg json command output converted to a python dictionary

        """
        return self._get_json_result(
            ("system", "clear-exclude"), ranks=ranks, rank_hosts=rank_hosts)

    def system_drain(self, ranks=None, rank_hosts=None):
        """Call dmg system drain.

        Either ranks or rank_hosts is required.

        Args:
            ranks (str, optional): Comma separated rank-ranges to exclude e.g. "0,2-5".
            rank_hosts (str, optional): hostlist representing hosts whose managed ranks are to be
                operated on.

        Raises:
            CommandFailure: if the command fails.

        Returns:
            dict: the dmg json command output converted to a python dictionary

        """
        return self._get_json_result(
            ("system", "drain"), ranks=ranks, rank_hosts=rank_hosts)

    def system_erase(self):
        """Erase system metadata prior to reformat.

        Raises:
            CommandFailure: if the command fails.

        Returns:
            dict: the dmg json command output converted to a python dictionary

        """
        return self._get_json_result(("system", "erase"))

    def system_exclude(self, ranks=None, rank_hosts=None):
        """Call dmg system exclude.

        Either ranks or rank_hosts is required.

        Args:
            ranks (str, optional): Comma separated rank-ranges to exclude e.g. "0,2-5".
            rank_hosts (str, optional): hostlist representing hosts whose managed ranks are to be
                operated on.

        Raises:
            CommandFailure: if the command fails.

        Returns:
            dict: the dmg json command output converted to a python dictionary

        """
        return self._get_json_result(
            ("system", "exclude"), ranks=ranks, rank_hosts=rank_hosts)

    def system_get_prop(self, properties=None):
        """Call dmg system get-prop.

        Args:
            properties (str, optional): Comma separated properties to get.

        Raises:
            CommandFailure: if the command fails.

        Returns:
            dict: the dmg json command output converted to a python dictionary

        """
        return self._get_json_result(("system", "get-prop"), properties=properties)

    def system_leader_query(self):
        """Call dmg system leader-query.

        Raises:
            CommandFailure: if the command fails.

        Returns:
            dict: the dmg json command output converted to a python dictionary

        """
        return self._get_json_result(("system", "leader-query"))

    def system_query(self, ranks=None, verbose=True):
        """Query system to obtain the status of the servers.

        Args:
            ranks (str): Specify specific ranks to obtain it's status. Use
                comma separated rank-ranges for multiple ranks e.g. "0,2-5".
                Defaults to None, which means report all available ranks.
            verbose (bool): To obtain detailed query report

        Raises:
            CommandFailure: if the dmg system query command fails.

        Returns:
            dict: the dmg json command output converted to a python dictionary

        """
        # Sample output:
        # {
        # "response": {
        #     "members": [
        #     {
        #         "addr": "10.8.1.11:10001",
        #         "state": "joined",
        #         "fault_domain": "/wolf-11.wolf.example.com",
        #         "rank": 0,
        #         "uuid": "e7f2cb06-a111-4d55-a6a5-b494b70d62ab",
        #         "fabric_uri": "ofi+sockets://192.168.100.11:31416",
        #         "fabric_contexts": 17,
        #         "secondary_fabric_uri": "",
        #         "secondary_fabric_contexts": 0,
        #         "info": "",
        #         "last_update": "",
        #         "incarnation": 10
        #     },
        #     {
        #         "addr": "10.8.1.74:10001",
        #         "state": "excluded",
        #         "fault_domain": "/wolf-74.wolf.example.com",
        #         "rank": 1,
        #         "uuid": "db36ab28-fdb0-4822-97e6-89547393ed03",
        #         "fabric_uri": "ofi+sockets://192.168.100.74:31416",
        #         "fabric_contexts": 17,
        #         "secondary_fabric_uri": "",
        #         "secondary_fabric_contexts": 0,
        #         "info": "",
        #         "last_update": "",
        #         "incarnation": 12
        #     }
        #     ]
        # },
        # "error": null,
        # "status": 0
        # }
        return self._get_json_result(
            ("system", "query"), ranks=ranks, verbose=verbose)

    def system_reintegrate(self, ranks=None, rank_hosts=None):
        """Call dmg system reintegrate.

        Args:
            ranks (str, optional): Comma separated rank-ranges to exclude e.g. "0,2-5".
            rank_hosts (str, optional): hostlist representing hosts whose managed ranks are to be
                operated on.

        Raises:
            CommandFailure: if the dmg system reintegrate command fails.

        Returns:
            dict: the dmg json command output converted to a python dictionary

        """
        return self._get_json_result(
            ("system", "reintegrate"), ranks=ranks, rank_hosts=rank_hosts)

    def system_rebuild_start(self, verbose=False):
        """Call dmg system rebuild start.

        Args:
            verbose (str, optional): Print pool identifiers

        Raises:
            CommandFailure: if the dmg system rebuild start command fails.

        Returns:
            dict: the dmg json command output converted to a python dictionary

        """
        return self._get_json_result(
            ("system", "rebuild", "start"), verbose=verbose)

    def system_rebuild_stop(self, verbose=False, force=False):
        """Call dmg system rebuild stop.

        Args:
            verbose (bool, optional): Print pool identifiers
            force (bool, optional): Forcibly stop interactive rebuild

        Raises:
            CommandFailure: if the command fails

        Returns:
            dict: the dmg json command output converted to a python dictionary

        """
        return self._get_json_result(
            ("system", "rebuild", "stop"), verbose=verbose, force=force)

    def system_rebuild_stop_retry(self, timeout=60, interval=3, verbose=False, force=False):
        """Call dmg system rebuild stop.

        Retries the command until it succeeds or the timeout is reached.

        Args:
            timeout (int, optional): Maximum time to wait for rebuild to stop
            interval (int, optional): Time to wait between retries
            verbose (bool, optional): Print pool identifiers
            force (bool, optional): Forcibly stop interactive rebuild

        Raises:
            CommandFailure: if the command fails for any reason other than
                DER_NONEXIST or if the timeout is reached.

        Returns:
            CmdResult: Object that contains exit status, stdout, and other information.
        """
        rebuild_stopped = defaultdict(lambda: False)
        time_start = time.time()
        while True:
            with self.no_exception():
                result = self.system_rebuild_stop(verbose=verbose, force=force)

            # If the command did not error, all is good
            if result['status'] == 0:
                return result

            # The command errored, but anything other than DER_NONEXIST is a real error
            if 'DER_NONEXIST' not in result['error']:
                raise CommandFailure(
                    f'Unexpected error stopping rebuild: {result["error"]}')

            # The command failed with DER_NONEXIST,
            # so keep a running check of which pools have stopped rebuild
            # Once a pool stops, its entry in rebuild_stopped is latched True,
            # so a later DER_NONEXIST (post-stop) won't reset it.
            for pool_result in result['response']['results']:
                rebuild_stopped[pool_result['id']] |= pool_result['errored'] is False

            # If all pools have stopped rebuild, all is good
            if all(rebuild_stopped.values()):
                return result

            # If we exceed the max wait time, fail the test
            if time.time() - time_start > timeout:
                raise CommandFailure(f'Failed to stop rebuild after {timeout} seconds')

            # Otherwise, sleep and retry
            pools_not_stopped = [pool for pool in rebuild_stopped if not rebuild_stopped[pool]]
            self.log.info(
                'Waiting for rebuild to stop on %d pools: %s. Retrying in %s seconds...',
                len(pools_not_stopped), ', '.join(pools_not_stopped), interval)
            time.sleep(interval)

    def system_self_heal_eval(self):
        """Call dmg system self-heal eval.

        Raises:
            CommandFailure: if the command fails.

        Returns:
            dict: the dmg json command output converted to a python dictionary

        """
        return self._get_json_result(("system", "self-heal", "eval"))

    def system_set_prop(self, properties=None):
        """Call dmg system set-prop.

        Args:
            properties (str): properties in the form of key:val[,key:val...]

        Raises:
            CommandFailure: if the command fails.

        Returns:
            dict: the dmg json command output converted to a python dictionary

        """
        return self._get_json_result(("system", "set-prop"), properties=properties)

    def system_initialize(self, hosts=None, timeout=None):
        """Start the engines on the formatted hosts and wait for them to join.

        Args:
            hosts (NodeSet, optional): hosts whose engines to start. Defaults to None, which
                uses the dmg host list.
            timeout (str, optional): time to wait for the engines to join, e.g. "2m".
                Defaults to None, which waits until the engines join.

        Raises:
            CommandFailure: if the dmg system initialize command fails.

        Returns:
            CmdResult: an avocado CmdResult object containing the dmg command
                information, e.g. exit status, stdout, stderr, etc.

        """
        return self._get_result(("system", "initialize"), host_list=hosts, timeout=timeout)

    def system_extend(self, hosts=None, timeout=None):
        """Start the engines on newly formatted hosts and wait for them to join.

        Args:
            hosts (NodeSet, optional): hosts whose engines to start. Defaults to None, which
                uses the dmg host list.
            timeout (str, optional): time to wait for the engines to join, e.g. "2m".
                Defaults to None, which waits until the engines join.

        Raises:
            CommandFailure: if the dmg system extend command fails.

        Returns:
            CmdResult: an avocado CmdResult object containing the dmg command
                information, e.g. exit status, stdout, stderr, etc.

        """
        return self._get_result(("system", "extend"), host_list=hosts, timeout=timeout)

    def system_start(self, ranks=None, ignore_admin_excluded=False):
        """Start the system.

        Args:
            ranks (str, optional): Comma separated rank-ranges to start e.g.
                "0,2-5". Defaults to None.
            ignore_admin_excluded (bool, optional): Ignore admin-excluded ranks
                in list of ranks specified

        Raises:
            CommandFailure: if the dmg system start command fails.

        Returns:
            dict: a dictionary of host ranks and their unique states.

        """
        self._get_result(("system", "start"), ranks=ranks,
                         ignore_admin_excluded=ignore_admin_excluded)

        # Populate a dictionary with host set keys for each unique state
        data = {}
        match = re.findall(
            r"(?:\[*([0-9-,]+)\]*)\s+([A-Za-z]+)\s+(.*)",
            self.result.stdout_text)
        for info in match:
            for rank in get_numeric_list(info[0]):
                data[rank] = info[1].strip()
        return data

    def system_stop(self, force=False, ranks=None):
        """Stop the system.

        Args:
            force (bool, optional): whether to force the stop. Defaults to
                False.
            ranks (str, optional): Comma separated rank-ranges to stop e.g.
                "0,2-5". Defaults to None.

        Raises:
            CommandFailure: if the dmg system stop command fails.

        Returns:
            dict: a dictionary of host ranks and their unique states.

        """
        self._get_result(("system", "stop"), force=force, ranks=ranks)

        # Populate a dictionary with host set keys for each unique state, ex:
        #   Rank Operation Result
        #   ---- --------- ------
        #   0    stop      want Stopped, got Ready
        data = {}
        match = re.findall(
            r"(?:\[*([0-9-,]+)\]*)\s+([A-Za-z]+)\s+(.*)",
            self.result.stdout_text)
        for info in match:
            for rank in get_numeric_list(info[0]):
                data[rank] = info[1].strip()
        return data

    def config_generate(self, mgmt_svc_replicas, num_engines=None, scm_only=False,
                        net_class=None, net_provider=None, use_tmpfs_scm=False,
                        control_metadata_path=None, allow_numa_imbalance=False):
        """Produce a server configuration.

        Args:
            mgmt_svc_replicas (str): Comma separated list of MS replica addresses.
            num_pmem (int): Number of SCM (pmem) devices required per
                storage host in DAOS system. Defaults to None.
            scm_only (bool, option): Whether to omit NVMe from generated config.
                Defaults to False.
            net_class (str): Network class preferred. Defaults to None.
                i.e. "ethernet"|"infiniband"
            net_provider (str): Network provider preferred. Defaults to None.
                i.e. "ofi+tcp" etc.
            use_tmpfs_scm (bool, optional): Whether to use a ramdisk instead of PMem
                as SCM. Defaults to False.
            control_metadata_path (str): External directory provided to store control
                metadata in MD-on-SSD mode. Defaults to None.
            allow_numa_imbalance (bool, optional): Whether to allow NUMA imbalance in
                the generated config.

        Returns:
            CmdResult: Object that contains exit status, stdout, and other
                information.

        """
        return self._get_result(
            ("config", "generate"), mgmt_svc_replicas=mgmt_svc_replicas,
            num_engines=num_engines, scm_only=scm_only, net_class=net_class,
            net_provider=net_provider, use_tmpfs_scm=use_tmpfs_scm,
            control_metadata_path=control_metadata_path,
            allow_numa_imbalance=allow_numa_imbalance)

    def telemetry_metrics_list(self, host):
        """List telemetry metrics.

        Args:
            host (str): Server host from which to obtain the metrics

        Raises:
            CommandFailure: if the dmg system query command fails.

        Returns:
            dict: the dmg json command output converted to a python dictionary

        """
        return self._get_json_result(
            ("telemetry", "metrics", "list"), host=host)

    def telemetry_metrics_query(self, host, metrics=None):
        """Query telemetry metrics.

        Args:
            host (str): Server host from which to obtain the metrics
            metrics (str, None): Comma-separated list of metric names to query.
                Defaults to None which will query all metric names.

        Raises:
            CommandFailure: if the dmg system query command fails.

        Returns:
            dict: the dmg json command output converted to a python dictionary

        """
        # Sample output (metric="process_start_time_seconds"):
        # {
        # "response": {
        #   "metric_sets": [
        #     {
        #       "name": "process_start_time_seconds",
        #       "description": "Start time of the process since unix epoch in
        #                       seconds.",
        #       "type": 3,
        #       "metrics": [
        #         {
        #           "labels": {},
        #           "value": 1622576326.6
        #         }
        #       ]
        #     }
        #   ]
        # },
        # "error": null,
        # "status": 0
        # }
        return self._get_json_result(
            ("telemetry", "metrics", "query"), host=host, metrics=metrics)

    def _parse_pool_list(self, key=None, **kwargs):
        """Parse the dmg pool list json output for the requested information.

        Args:
            key (str, optional): pool list json dictionary key in
                ["response"]["pools"]. Defaults to None.

        Raises:
            CommandFailure: if the dmg pool list command fails.

        Returns:
            list: list of all the pool items in the dmg pool list json output
                for the requested json dictionary key. This will be an empty
                list if the key does not exist or the json output was not in
                the expected format.

        """
        pool_list = self.pool_list(**kwargs)
        try:
            if pool_list["response"]["pools"] is None:
                return []
            if key:
                return [pool[key] for pool in pool_list["response"]["pools"]]
            return pool_list["response"]["pools"]
        except KeyError:
            return []

    def get_pool_list_all(self, **kwargs):
        """Get a list of all the pool information from dmg pool list.

        Raises:
            CommandFailure: if the dmg pool list command fails.

        Returns:
            list: a list of dictionaries containing information for each pool
                from the dmg pool list json output

        """
        return self._parse_pool_list(**kwargs)

    def get_pool_list_uuids(self, **kwargs):
        """Get a list of pool UUIDs from dmg pool list.

        Raises:
            CommandFailure: if the dmg pool list command fails.

        Returns:
            list: a sorted list of UUIDs for each pool from the dmg pool list
                json output

        """
        return sorted(self._parse_pool_list("uuid", **kwargs))

    def get_pool_list_labels(self, **kwargs):
        """Get a list of pool labels from dmg pool list.

        Raises:
            CommandFailure: if the dmg pool list command fails.

        Returns:
            list: a sorted list of labels for each pool from the dmg pool list
                json output

        """
        return sorted(self._parse_pool_list("label", **kwargs))

    def get_pool_list_svc_reps(self, **kwargs):
        """Get a list of lists of pool svc_reps from dmg pool list.

        Raises:
            CommandFailure: if the dmg pool list command fails.

        Returns:
            list: a list of lists of pool svc_reps for each pool from the dmg
                pool list json output

        """
        return self._parse_pool_list("svc_reps", **kwargs)

    def version(self):
        """Call dmg version.

        Returns:
            dict: the dmg json command output converted to a python dictionary

        Raises:
            CommandFailure: if the dmg version command fails.

        """
        return self._get_json_result(("version",))

    def server_version(self):
        """Call dmg server-version.

        Returns:
            dict: the dmg json command output converted to a python dictionary

        Raises:
            CommandFailure: if the dmg server-version command fails.

        """
        return self._get_json_result(("server-version",))

    def check_enable(self, pool=None, stop=True):
        """Call dmg check enable.

        Args:
            pool (str): Pool label or UUID. Defaults to None.
            stop (bool): Stop the system first before enabling checker. Defaults to True.

        Returns:
            dict: the dmg json command output converted to a python dictionary

        """
        if stop:
            self.system_stop(force=True)

        return self._get_json_result(("check", "enable"), pool=pool)

    def check_get_policy(self, classes=None):
        """Call dmg check get-policy [get-policy-OPTIONS] [Classes].

        Args:
            classes (str, optional): Inconsistency class names. Defaults to None.

        Returns:
            dict: the dmg json command output converted to a python dictionary.

        """
        return self._get_json_result(("check", "get-policy"), classes=classes)

    def check_set_policy(self, reset_defaults=False, all_interactive=False, policies=None):
        """Call dmg check set-policy [options] [policies].

        Args:
            reset_defaults (bool, optional): Set all policies to default action. Defaults to False.
            all_interactive (bool, optional): Set all policies to interactive. Defaults to False.
            policies (str, optional): The policies for DAOS checker. Defaults to None.

        Returns:
            dict: the dmg json command output converted to a python dictionary.

        """
        return self._get_json_result(
            ("check", "set-policy"), reset_defaults=reset_defaults,
            all_interactive=all_interactive, policies=policies)

    def check_repair(self, seq_num, action):
        """Call dmg check repair.

        Args:
            seq_num (str): Pool ID to repair.
            action (str): Repair action number.

        Returns:
            dict: the dmg json command output converted to a python dictionary

        """
        return self._get_json_result(("check", "repair"), seq_num=seq_num, action=action)

    def check_start(self, pool=None, dry_run=False, reset=False, failout=None, auto=None,
                    find_orphans=False, policies=None):
        """Call dmg check start.

        Args:
            pool (str): Pool label or UUID. Defaults to None.
            dry_run (bool): Scan only; do not initiate repairs. Defaults to False.
            reset (bool): Reset the system check state. Defaults to False.
            failout (str): Stop on failure [on|off]. Defaults to None.
            auto (str): Attempt to automatically repair problems [on|off]. Defaults to
                None.
            find_orphans (bool): Find orphaned pools. Defaults to False.
            policies (str): Set repair policies. Defaults to None.

        Returns:
            dict: the dmg json command output converted to a python dictionary

        """
        return self._get_json_result(
            ("check", "start"), pool=pool, dry_run=dry_run, reset=reset, failout=failout,
            auto=auto, find_orphans=find_orphans, policies=policies)

    def check_stop(self, pool=None):
        """Call dmg check stop.

        Args:
            pool (str): Pool label or UUID. Defaults to None.

        Returns:
            dict: the dmg json command output converted to a python dictionary

        """
        return self._get_json_result(("check", "stop"), pool=pool)

    def check_query(self, pool=None):
        """Call dmg check query.

        Args:
            pool (str): Pool label or UUID. Defaults to None.

        Returns:
            dict: the dmg json command output converted to a python dictionary

        """
        return self._get_json_result(("check", "query"), pool=pool)

    def check_disable(self, pool=None, start=True):
        """Call dmg check disable.

        Args:
            pool (str): Pool label or UUID. Defaults to None.
            start (bool): Start the system after disabling checker. Defaults to True.

        Returns:
            dict: the dmg json command output converted to a python dictionary

        """
        res = self._get_json_result(("check", "disable"), pool=pool)

        if start:
            self.system_start()

        return res

    def faults_mgmt_svc_pool(self, pool, checker_report_class):
        """Call dmg faults mgmt-svc pool <pool> <checker_report_class>

        Args:
            pool (str): Pool label or UUID.
            checker_report_class (str): Fault type to inject such as
                CIC_POOL_NONEXIST_ON_MS.

        Returns:
            dict: the dmg json command output converted to a python dictionary

        """
        return self._get_json_result(
            ("faults", "mgmt-svc", "pool"), pool=pool,
            checker_report_class=checker_report_class)

    def faults_pool_svc(self, pool, checker_report_class):
        """Call dmg faults pool-svc <pool> <checker_report_class>

        Args:
            pool (str): Pool label or UUID.
            checker_report_class (str): Fault type to inject such as
                CIC_POOL_NONEXIST_ON_ENGINE.

        Returns:
            dict: the dmg json command output converted to a python dictionary

        """
        return self._get_json_result(
            ("faults", "pool-svc"), pool=pool, checker_report_class=checker_report_class)


def check_system_query_status(data):
    """Check if any server crashed.

    Args:
        data (dict): dictionary of system query data obtained from DmgCommand.system_query()

    Returns:
        bool: True if no server crashed, False otherwise.

    """
    log = getLogger()
    failed_states = ("unknown", "excluded", "errored", "unresponsive")
    failed_rank_list = {}

    # Check the state of each rank.
    if "response" in data and "members" in data["response"]:
        for member in data["response"]["members"]:
            rank_info = ["{}: {}".format(key, member[key]) for key in sorted(member)]
            log.debug("Rank %s info:\n  %s", member["rank"], "\n  ".join(rank_info))
            if "state" in member and member["state"].lower() in failed_states:
                failed_rank_list[member["rank"]] = member["state"]

    # Display the details of any failed ranks
    for rank in sorted(failed_rank_list):
        log.debug("Rank %s failed with state '%s'", rank, failed_rank_list[rank])

    # Return True if no ranks failed
    return not bool(failed_rank_list)


def get_json_response(data, key, description):
    """Get the response for the dmg command's json output.

    Also checks for errors in the dmg command's json output.

    Args:
         data (dict): json result from the dmg command
         key (str, optional): dmg command json response key to return. Defaults to None.
         description (str): the dmg command/method description

    Raises:
         CommandFailure: if there are errors detected in the dmg command's json output

    Returns:
         dict: the 'response' or 'response.key' from the command json data
    """
    response = {}
    try:
        if 'error' in data and data['error']:
            raise CommandFailure("{} failed: {}".format(description, data['error']))
        if 'host_errors' in data['response'] and len(data['response']['host_errors']) > 0:
            raise CommandFailure(
                "{} failed: {}".format(description, data['response']['host_errors']))
        response = data['response'][key] if key else data['response']
    except KeyError as error:
        raise CommandFailure("Error parsing {} json output".format(description)) from error
    return response


def get_dmg_response(dmg_method, key=None, **kwargs):
    """Get the data from the dmg command's json response key.

    Fail the test if any errors are detected running the dmg command or in the json output.

    Args:
        dmg_method (object): the DmgCommand method from which to get the json response
        key (str, optional): dmg command json response key to return. Defaults to None.
        kwargs (dict): arguments to pass to the DmgCommand method

    Raises:
        CommandFailure: if there is an error running the dmg command or parsing the json output

    Returns:
        dict: the json data in the dmg command response, optionally indexed by the specified key
    """
    try:
        data = dmg_method(**kwargs)
    except CommandFailure as error:
        raise CommandFailure(
            "dmg.{}({}) failed".format(dmg_method.__name__, dict_to_str(kwargs))) from error
    return get_json_response(
        data, key, "dmg.{})({})".format(dmg_method.__name__, dict_to_str(kwargs)))


def get_dmg_smd_info(dmg_method, smd_info_key=None, **kwargs):
    """Get the smd_info entries from the json output of the specified dmg command method.

    Note: only works with dmg methods that produce json output with ['response']['host_storage_map']
        [<key>]['storage']['smd_info'] entries.

    Args:
        dmg_method (object): the DmgCommand storage query method from which to get the json output
        smd_info_key (str, optional): smd_info dictionary key for the value to return. Defaults to
            None which will return the entire smd_info dictionary as the value.
        kwargs (dict): arguments to pass to the DmgCommand storage query method

    Raises:
        CommandFailure: if there is an error running the dmg command or parsing the json output

    Returns:
        dict: a dictionary of host keys and dmg json output smd_info values (type based upon the
            dmg_method and the smd_info_key)
    """
    smd_info = {}
    response = get_dmg_response(dmg_method, 'host_storage_map', **kwargs)
    try:
        for value in response.values():
            if smd_info_key:
                smd_info[value['hosts']] = value['storage']['smd_info'][smd_info_key]
            else:
                smd_info[value['hosts']] = value['storage']['smd_info']
    except KeyError as error:
        raise CommandFailure(
            "Error parsing dmg.{}({}) json output".format(
                dmg_method.__name__, dict_to_str(kwargs))) from error
    return smd_info


def get_storage_query_device_uuids(dmg, **kwargs):
    """Get each NVMe device uuid from the dmg storage query list-devices command.

    Args:
        dmg (DmgCommand): the DmgCommand class used to call the storage_query_list_devices() method
        kwargs (dict): arguments to pass to the DmgCommand.storage_query_list_devices() method

    Raises:
        CommandFailure: if there is an error running the dmg command or parsing the json output

    Returns:
        dict: a dictionary of host keys and dictionary of device uuid values, e.g.
            <host_1>: {
                <uuid_1>: {'has_sys_xs': true, 'roles': 'data,meta,wal'},
                ...
            },
            ...
    """
    uuids = {}
    smd_info = get_dmg_smd_info(dmg.storage_query_list_devices, 'devices', **kwargs)
    for host, devices in smd_info.items():
        if host not in uuids:
            uuids[host] = {}
        for device in devices:
            try:
                uuids[host][device['uuid']] = {key: device[key] for key in ('has_sys_xs', 'roles')}
            except KeyError as error:
                raise CommandFailure(
                    "Error parsing dmg.storage_query_list_devices({}) json output".format(
                        dict_to_str(kwargs))) from error
    return uuids


def get_storage_query_device_info(dmg, **kwargs):
    """Get the device information from the dmg storage query list-devices command.

    Args:
        dmg (DmgCommand): the DmgCommand class used to call the storage_query_list_devices() method
        kwargs (dict): arguments to pass to the DmgCommand.storage_query_list_devices() method

    Raises:
        CommandFailure: if there is an error running the dmg command or parsing the json output

    Returns:
        list: a list of device information dictionaries
    """
    device_info = []
    smd_info = get_dmg_smd_info(dmg.storage_query_list_devices, 'devices', **kwargs)
    for hosts, devices in smd_info.items():
        for device in devices:
            device_info.append(device)
            device_info[-1]['hosts'] = hosts
    return device_info


def get_storage_query_pool_info(dmg, **kwargs):
    """Get the pool information from the dmg storage query list-pools command.

    Args:
        dmg (DmgCommand): the DmgCommand class used to call the storage_query_list_pools() method
        kwargs (dict): arguments to pass to the DmgCommand.storage_query_list_pools() method

    Raises:
        CommandFailure: if there is an error running the dmg command or parsing the json output

    Returns:
        list: a list of pool information dictionaries
    """
    pool_info = []
    smd_info = get_dmg_smd_info(dmg.storage_query_list_pools, 'pools', **kwargs)
    for hosts, pools in smd_info.items():
        for pool_list in pools.values():
            for pool in pool_list:
                pool_info.append(pool)
                pool_info[-1]['hosts'] = hosts
    return pool_info
