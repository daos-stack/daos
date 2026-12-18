# Copyright 2019-2023 Intel Corporation
# Copyright 2025-2026 Hewlett Packard Enterprise Development LP
#
# Permission is hereby granted, free of charge, to any person obtaining a copy
# of this software and associated documentation files (the "Software"), to deal
# in the Software without restriction, including without limitation the rights
# to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
# copies of the Software, and to permit persons to whom the Software is
# furnished to do so, subject to the following conditions:
#
# The above copyright notice and this permission notice shall be included in
# all copies or substantial portions of the Software.
#
# THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
# IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
# FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
# AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
# LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
# OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
# SOFTWARE.
"""Wrapper for Modules so we can load an MPI before builds or tests"""

import argparse
import collections
import errno
import os
import shutil
import subprocess  # nosec
import sys
import threading
from subprocess import PIPE, Popen  # nosec

import distro


class _env_module():  # pylint: disable=invalid-name
    """Class for utilizing Modules component to load environment modules"""

    env_module_init = None
    _mpi_map = {"mpich": ['mpi/mpich-x86_64', 'gnu-mpich'],
                "openmpi": ['mpi/openmpi3-x86_64', 'gnu-openmpi', 'mpi/openmpi-x86_64']}

    def __init__(self, silent=False):
        """Load Modules for initializing environment variables"""
        # Leap 15's lmod-lua doesn't include the usual module path
        # in it's MODULEPATH, for some unknown reason
        os.environ["MODULEPATH"] = ":".join([os.path.join(os.sep, "usr", "share", "modules"),
                                             os.path.join(os.sep, "usr", "share", "modulefiles"),
                                             os.path.join(os.sep, "etc", "modulefiles")]
                                            + os.environ.get("MODULEPATH", "").split(":"))
        self._silent = silent
        self._module_load = self._init_mpi_module()

    def _module_func(self, command, *arguments, env=None,
                     inherit_environment=False):  # pylint: disable=no-self-use
        num_args = len(arguments)
        cmd = ['/usr/share/lmod/lmod/libexec/lmod', 'python', command]
        if num_args == 1 and arguments[0] is not None:
            cmd += arguments[0].split()
        else:
            cmd += list(arguments)

        # pylint: disable=consider-using-with
        try:
            if not self._silent:
                print(' '.join(cmd))
            child_env = env
            if inherit_environment:
                child_env = None
            elif child_env is None:
                child_env = os.environ.copy()
            proc = Popen(cmd, stdout=PIPE, stderr=PIPE, env=child_env)
        except OSError as error:
            if error.errno == errno.ENOENT:
                return None, None
            raise

        stdout, stderr = proc.communicate()

        if sys.version_info[0] > 2:
            ns = {}
            # pylint: disable-next=exec-used
            exec(stdout.decode(), ns)  # nosec

            return ns['_mlstatus'], stderr.decode()

        # Should not get to this point.
        assert False

        # pylint: disable-next=exec-used
        # exec(stdout.decode()) # nosec

        # return _mlstatus, stderr.decode() # pylint: disable=undefined-variable

    def _init_mpi_module(self):
        """Init mpi module function"""
        return self._mpi_module

    def _mpi_module(self, mpi):
        """Attempt to load the requested module"""
        load = []
        unload = []

        if mpi in self._mpi_map:
            for key, value in self._mpi_map.items():
                if key == mpi:
                    load = value
                else:
                    unload += value
        else:
            # Support forcing specific mpi modules
            load.append(mpi)
            unload = [item for value in self._mpi_map.values() for item in value if item != mpi]

        for to_load in load:
            if self._module_func('is-loaded', to_load)[0]:
                return True

        for to_unload in unload:
            if self._module_func('is-loaded', to_unload)[0]:
                self._module_func('unload', to_unload)

        for to_load in load:
            if not self._silent:
                print(f"Trying to load {to_load}")
            if self._module_func('is-avail', to_load)[0] and self._module_func('load', to_load)[0]:
                if not self._silent:
                    print(f'Loaded {to_load}')
                return True

        return False

    def _mpi_module_old(self, mpi):
        """Attempt to load the requested module"""
        load = []
        for key, value in self._mpi_map.items():
            if key == mpi:
                load = value

        self._module_func('purge')
        for to_load in load:
            self._module_func('load', to_load)
            print(f'Looking for {to_load}')
            if shutil.which('mpirun'):
                print('Loaded {to_load}')
                return True
        return False

    @staticmethod
    def setup_pkg_config(exe_path):
        """Setup PKG_CONFIG_PATH as not all platforms set it"""
        dirname = os.path.dirname(os.path.dirname(exe_path))
        pkg_path = os.environ.get("PKG_CONFIG_PATH", None)
        pkg_paths = []
        if pkg_path:
            pkg_paths = pkg_path.split(":")
        for path in ["lib", "lib64"]:
            check_path = os.path.join(dirname, path, "pkgconfig")
            if check_path in pkg_paths:
                continue
            if os.path.exists(check_path):
                pkg_paths.append(check_path)
        os.environ["PKG_CONFIG_PATH"] = ":".join(pkg_paths)

    def load_mpi(self, mpi):
        """Invoke the mpi loader"""
        if not self._module_load(mpi):
            print(f'No {mpi} found\n')
            return False
        exe_path = shutil.which('mpirun')
        if not exe_path:
            print(f'No mpirun found in path. Could not configure {mpi}\n')
            return False
        self.setup_pkg_config(exe_path)
        return True

    def show_avail(self):
        """List available modules"""
        try:
            status, output = self._module_func('avail')
            if not status:
                print("Modules doesn't appear to be installed")
        except subprocess.CalledProcessError:
            print("Could not invoke module avail")
        return output

    def get_map(self, key):
        """Return the mpi map"""
        return self._mpi_map[key]

    @staticmethod
    def _mutate_environment(start, stop, writer_id, key_count):
        """Continuously mutate test-only environment keys."""
        prefix = f"DAOS_EFAULT_REPRO_{os.getpid()}_{writer_id}_"
        keys = [f"{prefix}{index}" for index in range(key_count)]
        values = ("x", "x" * 32, "x" * 128)
        start.wait()
        try:
            while not stop.is_set():
                for index, key in enumerate(keys):
                    os.environ[key] = values[index % len(values)]
                for key in keys:
                    os.environ.pop(key, None)
        finally:
            for key in keys:
                os.environ.pop(key, None)

    @staticmethod
    def _run_environment_race(mode, iterations, writers, keys_per_writer, module_name):
        """Stress Lmod startup while worker threads mutate the process environment."""
        start = threading.Event()
        stop = threading.Event()
        threads = [
            threading.Thread(
                target=_env_module._mutate_environment,
                args=(start, stop, writer_id, keys_per_writer),
                daemon=True,
            )
            for writer_id in range(writers)
        ]
        for thread in threads:
            thread.start()

        errors = collections.Counter()
        lmod = _env_module(silent=True)
        start.set()
        try:
            for _ in range(iterations):
                try:
                    lmod._module_func(
                        'is-loaded', module_name, inherit_environment=(mode == 'inherited'))
                except OSError as error:
                    errors[error.errno] += 1
        finally:
            stop.set()
            for thread in threads:
                thread.join()
            other_errors = sum(count for number, count in errors.items() if number != errno.EFAULT)
            print(f"mode={mode} launches={iterations} EFAULT={errors[errno.EFAULT]} "
                  f"other_errors={other_errors}")
        return errors[errno.EFAULT]

    @staticmethod
    def _run_environment_race_cli():
        """Run the opt-in subprocess environment race diagnostic."""
        parser = argparse.ArgumentParser(
            description=_env_module._run_environment_race_cli.__doc__)
        parser.add_argument('--stress-env-race', action='store_true',
                            help='stress the Lmod subprocess environment race')
        parser.add_argument('--iterations', type=int, default=1000)
        parser.add_argument('--writers', type=int, default=4)
        parser.add_argument('--keys-per-writer', type=int, default=128)
        parser.add_argument('--module', default='mpi/openmpi3-x86_64')
        parser.add_argument('--mode', choices=('inherited', 'snapshot', 'both'), default='both')
        parser.add_argument('--expect-efault', action='store_true',
                            help='exit nonzero if inherited mode does not reproduce EFAULT')
        args = parser.parse_args()

        if not args.stress_env_race:
            parser.error('pass --stress-env-race to run the diagnostic')
        if args.iterations < 1 or args.writers < 1 or args.keys_per_writer < 1:
            parser.error('iterations, writers and keys-per-writer must be positive')
        if args.expect_efault and args.mode == 'snapshot':
            parser.error('--expect-efault requires inherited mode')

        modes = ('inherited', 'snapshot') if args.mode == 'both' else (args.mode,)
        inherited_efaults = 0
        for mode in modes:
            failures = _env_module._run_environment_race(
                mode, args.iterations, args.writers, args.keys_per_writer, args.module)
            if mode == 'inherited':
                inherited_efaults = failures

        if args.expect_efault and inherited_efaults == 0:
            print('EFAULT was not reproduced; increase --iterations or --writers')
            return 1
        return 0


def load_mpi(mpi, silent=False):
    """Global function to load MPI into os.environ"""
    # On Ubuntu, MPI stacks use alternatives and need root to change their
    # pointer, so just verify that the desired MPI is loaded
    if distro.id() == "ubuntu":
        updatealternatives = shutil.which('update-alternatives')
        if not updatealternatives:
            print("No update-alternatives found in path.")
            return False
        # pylint: disable=consider-using-with
        try:
            proc = Popen([updatealternatives, '--query', 'mpi'], stdout=PIPE)
        except OSError as error:
            print("Error running update-alternatives")
            if error.errno == errno.ENOENT:
                return False
            raise
        for line in proc.stdout.readlines():
            if line.startswith(b"Value:"):
                if line[line.rfind(b".") + 1:-1].decode() == mpi:
                    return True
                return False
        return False

    if _env_module.env_module_init is None:
        _env_module.env_module_init = _env_module(silent)
    return _env_module.env_module_init.load_mpi(mpi)


def show_avail():
    """Global function to show the available modules"""
    if _env_module.env_module_init is None:
        _env_module.env_module_init = _env_module()
    return _env_module.env_module_init.show_avail()


def get_module_list(key):
    """Global function to show the modules that map to a key"""
    if _env_module.env_module_init is None:
        _env_module.env_module_init = _env_module()
    return _env_module.env_module_init.get_map(key)


if __name__ == '__main__':
    raise SystemExit(_env_module._run_environment_race_cli())
