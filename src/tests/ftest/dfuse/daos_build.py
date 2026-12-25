"""
  (C) Copyright 2020-2024 Intel Corporation.
  (C) Copyright 2025-2026 Hewlett Packard Enterprise Development LP
  (C) Copyright 2025 Google LLC

  SPDX-License-Identifier: BSD-2-Clause-Patent
"""

import os
import re
import sys
import time

from apricot import TestWithServers
from ClusterShell.NodeSet import NodeSet
from command_utils_base import EnvironmentVariables
from dfuse_utils import get_dfuse, start_dfuse
from distro_utils import detect
from run_utils import run_remote


def run_build_test(self, cache_mode, il_lib=None):
    """Run an actual test from above."""
    # Create a pool, container and start dfuse.
    self.log_step('Creating a single pool and container')
    pool = self.get_pool(connect=False)
    container = self.get_container(pool)

    cont_attrs = {}

    # How long to cache things for, if caching is enabled.  Set to longer than test run-time.
    cache_time = '2d'
    # Timeout in minutes.  This is per command so up to double this or more as there are two
    # scons commands which can both take a long time.
    build_time = 60

    build_jobs = 6 * 2

    remote_env = EnvironmentVariables()
    remote_env['D_IL_MAX_EQ'] = '0'

    dfuse = get_dfuse(self, self.hostlist_clients)

    if cache_mode == 'writeback':
        build_time *= 2
        cont_attrs['dfuse-data-cache'] = '1m'
        cont_attrs['dfuse-attr-time'] = cache_time
        cont_attrs['dfuse-dentry-time'] = cache_time
        cont_attrs['dfuse-ndentry-time'] = cache_time
    elif cache_mode == 'writethrough':
        build_time *= 2
        cont_attrs['dfuse-data-cache'] = '1m'
        cont_attrs['dfuse-attr-time'] = cache_time
        cont_attrs['dfuse-dentry-time'] = cache_time
        cont_attrs['dfuse-ndentry-time'] = cache_time
        dfuse.disable_wb_cache.value = True
    elif cache_mode == 'metadata':
        build_time *= 2
        cont_attrs['dfuse-data-cache'] = '1m'
        cont_attrs['dfuse-attr-time'] = cache_time
        cont_attrs['dfuse-dentry-time'] = cache_time
        cont_attrs['dfuse-ndentry-time'] = cache_time
        dfuse.disable_wb_cache.value = True
    elif cache_mode == 'data':
        build_time *= 4
        cont_attrs['dfuse-data-cache'] = '1m'
        cont_attrs['dfuse-attr-time'] = '0'
        cont_attrs['dfuse-dentry-time'] = '0'
        cont_attrs['dfuse-ndentry-time'] = '0'
        dfuse.disable_wb_cache.value = True
    elif cache_mode == 'nocache':
        build_time *= 4
        cont_attrs['dfuse-data-cache'] = 'off'
        cont_attrs['dfuse-attr-time'] = '0'
        cont_attrs['dfuse-dentry-time'] = '0'
        cont_attrs['dfuse-ndentry-time'] = '0'
        dfuse.disable_wb_cache.value = True
        dfuse.disable_caching.value = True
    else:
        self.fail(f'Invalid cache_mode: {cache_mode}')

    if il_lib is not None:
        build_time = 5 * 60

    self.log_step('Starting dfuse')
    container.set_attr(attrs=cont_attrs)
    start_dfuse(self, dfuse, pool, container)

    mount_dir = dfuse.mount_dir.value
    build_dir = os.path.join(mount_dir, 'daos')

    remote_env['PATH'] = f"{os.path.join(mount_dir, 'venv', 'bin')}:$PATH"
    remote_env['VIRTUAL_ENV'] = os.path.join(mount_dir, 'venv')
    remote_env['COVFILE'] = os.environ['COVFILE']
    remote_env['HTTPS_PROXY'] = os.environ.get('HTTPS_PROXY', '')
    remote_env['NO_PROXY'] = os.environ.get('NO_PROXY', '')
    remote_env['REPO_FILE_URL'] = os.environ.get('REPO_FILE_URL', '')

    if il_lib is not None:
        remote_env['LD_PRELOAD'] = os.path.join(self.prefix, 'lib64', il_lib)
        remote_env['D_LOG_FILE'] = '/var/tmp/daos_testing/daos-il.log'
        remote_env['DD_MASK'] = 'all'
        remote_env['DD_SUBSYS'] = 'all'
        remote_env['D_LOG_MASK'] = 'WARN,IL=WARN'
        if il_lib == 'libpil4dfs.so':
            remote_env['D_IL_NO_BYPASS'] = '1'
            remote_env['D_IL_COMPATIBLE'] = '1'
            remote_env['D_IL_MAX_EQ'] = '0'

    preload_cmd = remote_env.to_export_str()

    # Set the distro version for the utils/scripts/install-*.sh file
    distro_info = detect()
    distro = f"el{distro_info.version}"
    if "suse" in distro_info.name.lower():
        distro = f"leap{distro_info.version}"
    elif "ubuntu" in distro_info.name.lower():
        distro = "ubuntu"

    revision = __get_daos_build_checkout(self)
    checkout = f'git -C {build_dir} checkout {revision}'
    if re.fullmatch(r'[0-9a-f]{40}', revision):
        # Fork PR heads are reachable via refs/pull, but a normal clone does not fetch them.
        checkout = f'git -C {build_dir} fetch origin {revision} && {checkout}'

    revision = __get_daos_build_checkout(self)
    checkout = f'git -C {build_dir} checkout {revision}'
    if re.fullmatch(r'[0-9a-f]{40}', revision):
        # Fork PR heads are reachable via refs/pull, but a normal clone does not fetch them.
        checkout = f'git -C {build_dir} fetch origin {revision} && {checkout}'

    cmds = [f'{sys.executable} -m venv {mount_dir}/venv',
            f'git clone https://github.com/daos-stack/daos.git {build_dir}',
            checkout,
            f'git -C {build_dir} submodule update --init --recursive',
            f'cp {build_dir}/utils/scripts/helpers/repo-helper-{distro}.sh /tmp/repo-helper.sh',
            'sudo -E /tmp/repo-helper.sh',
            f'cp {build_dir}/utils/scripts/install-{distro}.sh /tmp/install.sh',
            'sudo -E NO_OPENMPI_DEVEL=1 /tmp/install.sh -y',
            'python3 -m pip install pip --upgrade',
            f'python3 -m pip install -r {build_dir}/requirements-build.txt',
            f'scons -C {build_dir} --jobs {build_jobs} --build-deps=only',
            f'daos filesystem query {mount_dir}',
            f'daos filesystem evict {build_dir}',
            f'daos filesystem query {mount_dir}',
            f'scons -C {build_dir} --jobs {build_jobs}',
            f'scons -C {build_dir} --jobs {build_jobs} install --implicit-deps-unchanged',
            f'daos filesystem query {mount_dir}']
    for cmd in cmds:
        # Use a short timeout for most commands, but vary the build timeout based on dfuse mode.
        timeout = 10 * 60
        if cmd.startswith('scons'):
            timeout = build_time * 60
        elif cmd.endswith('install.sh -y'):
            timeout *= 2
        result = __run_command(self, preload_cmd, cmd, timeout)
        if result.passed:
            continue
        if result.timeout and cmd.startswith('git'):
            self.log.info('Retrying command due to timeout')
            result = __run_command(self, preload_cmd, cmd, timeout)
            if result.passed:
                continue
            self.log.info('Retrying command failed')

        self.log.info('Failure detected - debug information:')
        fail_type = 'Failure to build'
        if result.timeout:
            self.log.info('Command timed out')
            run_remote(self.log, self.hostlist_clients, 'ps auwx', timeout=30)
            fail_type = 'Timeout building'

        self.log.error('BuildDaos Test Failed')
        if cmd.startswith('scons'):
            run_remote(
                self.log, self.hostlist_clients, 'cat {}/config.log'.format(build_dir), timeout=30)
        if il_lib is not None:
            self.fail(f'{fail_type} over dfuse with il in mode {cache_mode}')
        else:
            self.fail(f'{fail_type} over dfuse in mode {cache_mode}')

    self.log.info('Test passed')


def __run_command(self, preload_cmd, cmd, timeout):
    """Run a command with a preload command and a timeout.

    Args:
        self (object): The test class instance.
        preload_cmd (str): The command to preload before running the main command.
        cmd (str): The command to run.
        timeout (int): The timeout for the command in seconds.

    Returns:
        CommandResult: groups of command results from the same hosts with the same return status
    """
    command = f'{preload_cmd} {cmd}'
    self.log_step(f"Running '{cmd}' with a {timeout}s timeout")
    start = time.time()
    result = run_remote(self.log, self.hostlist_clients, command, verbose=True, timeout=timeout)
    elapsed = time.time() - start
    (minutes, seconds) = divmod(elapsed, 60)
    self.log.info(
        'Command %s completed in %d:%02d (%d%% of timeout)',
        command, minutes, seconds, elapsed / timeout * 100)
    return result


def __get_daos_build_checkout(self):
    """Try to get the SHA or branch to checkout for the version of daos being tested.

    Returns:
        str: The SHA or branch name to checkout
    """
    # Try to get the SHA direct from daos version -j
    daos_version_response = None
    try:
        daos_version_response = self.get_daos_command().version()["response"]
        return daos_version_response["revision"]
    except KeyError:
        pass

    # Try to get the SHA from from the RPM name
    if self.prefix.startswith("/usr"):
        result = run_remote(
            self.log, NodeSet(self.hostlist_clients[0]), "rpm -qf $(which daos)")
        if result.passed:
            package = list(result.all_stdout.values())[0]
            search = re.findall(r"\.g([0-9a-z]+)", package)
            if search:
                return search[0]

    # Try to determine the version from daos version -j
    if daos_version_response:
        try:
            major, minor = daos_version_response["version"].split(".")[:2]
            if bool(int(minor) % 2):
                # Assume odd minor version corresponds to master
                return "origin/master"
            # Assume even versions correspond to a release branch
            return f"origin/release/{major}.{minor}"
        except (KeyError, ValueError):
            pass

    # Default to master
    return "origin/master"


class DaosBuild(TestWithServers):
    """Build DAOS over dfuse.

    :avocado: recursive
    """

    def test_dfuse_daos_build_wb(self):
        """This test builds DAOS on a dfuse filesystem.

        Use cases:
            Create Pool
            Create Posix container
            Mount dfuse
            Checkout and build DAOS sources.

        :avocado: tags=all,pr,daily_regression
        :avocado: tags=vm
        :avocado: tags=build,daosio,dfs,dfuse,daos_cmd
        :avocado: tags=DaosBuild,test_dfuse_daos_build_wb
        """
        run_build_test(self, "writeback")

    def test_dfuse_daos_build_wt(self):
        """This test builds DAOS on a dfuse filesystem.

        Use cases:
            Create Pool
            Create Posix container
            Mount dfuse
            Checkout and build DAOS sources.

        :avocado: tags=all,daily_regression
        :avocado: tags=vm
        :avocado: tags=build,daosio,dfuse
        :avocado: tags=DaosBuild,test_dfuse_daos_build_wt
        """
        run_build_test(self, "writethrough")

    def test_dfuse_daos_build_metadata(self):
        """This test builds DAOS on a dfuse filesystem.

        Use cases:
            Create Pool
            Create Posix container
            Mount dfuse
            Checkout and build DAOS sources.

        :avocado: tags=all,full_regression
        :avocado: tags=vm
        :avocado: tags=build,daosio,dfuse
        :avocado: tags=DaosBuild,test_dfuse_daos_build_metadata
        """
        run_build_test(self, "metadata")

    def test_dfuse_daos_build_data(self):
        """This test builds DAOS on a dfuse filesystem.

        Use cases:
            Create Pool
            Create Posix container
            Mount dfuse
            Checkout and build DAOS sources.

        :avocado: tags=all,full_regression
        :avocado: tags=vm
        :avocado: tags=build,daosio,dfuse
        :avocado: tags=DaosBuild,test_dfuse_daos_build_data
        """
        run_build_test(self, "data")

    def test_dfuse_daos_build_nocache(self):
        """This test builds DAOS on a dfuse filesystem.

        Use cases:
            Create Pool
            Create Posix container
            Mount dfuse
            Checkout and build DAOS sources.

        :avocado: tags=all,full_regression
        :avocado: tags=vm
        :avocado: tags=build,daosio,dfuse
        :avocado: tags=DaosBuild,test_dfuse_daos_build_nocache
        """
        run_build_test(self, "nocache")

    def test_dfuse_daos_build_wt_il(self):
        """This test builds DAOS on a dfuse filesystem.

        Use cases:
            Create Pool
            Create Posix container
            Mount dfuse
            Checkout and build DAOS sources.

        :avocado: tags=all,full_regression
        :avocado: tags=vm
        :avocado: tags=build,daosio,dfuse,ioil
        :avocado: tags=DaosBuild,test_dfuse_daos_build_wt_il
        """
        run_build_test(self, "writethrough", il_lib='libioil.so')

    def test_dfuse_daos_build_wt_pil4dfs(self):
        """This test builds DAOS on a dfuse filesystem.

        Use cases:
            Create Pool
            Create Posix container
            Mount dfuse
            Checkout and build DAOS sources.

        :avocado: tags=all,full_regression
        :avocado: tags=vm
        :avocado: tags=build,daosio,pil4dfs
        :avocado: tags=DaosBuild,test_dfuse_daos_build_wt_pil4dfs
        """
        run_build_test(self, "nocache", il_lib='libpil4dfs.so')
