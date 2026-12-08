"""DAOS functions for building go"""

import json
import os
import re
import subprocess  # nosec B404

from SCons.Script import Configure, Dir, Exit, File, GetOption, Glob, Scanner

GO_COMPILER = 'go'
# go list Deps per package directory; every file of a package shares one result
_GO_PKG_DEPS = {}
include_re = re.compile(r'\#include [<"](\S+[>"])', re.M)


def _is_valgrind_build(env):
    """Return True if Go artifacts should be built with the Go 1.25+ "valgrind" tag.

    BUILD_GO_VALGRIND=1 makes the Go runtime cooperate with Memcheck.
    """
    if not env.get('BUILD_GO_VALGRIND'):
        return False
    if env.get('SANITIZERS'):
        Exit('BUILD_GO_VALGRIND=1 is incompatible with SANITIZERS')
    return True


def _go_list(env, path_name):
    """Run go list on a package or file under src/control"""
    rc = subprocess.run([env.d_go_bin, 'list', '--json', '-mod=vendor', path_name],
                        cwd='src/control', stdout=subprocess.PIPE, check=True, env=env['ENV'])
    return json.loads(rc.stdout.decode('utf-8'))


def _go_pkg_deps(env, pkg_dir):
    """Return the deps of a package, including those of its build-tag-gated files"""
    data = _go_list(env, f'./{pkg_dir}')
    deps = set(data.get('Deps', []))
    # A package listing skips files behind tags such as fault_injection, so list those one by one.
    for name in data.get('IgnoredGoFiles', []):
        deps.update(_go_list(env, os.path.join(pkg_dir, name)).get('Deps', []))
    return sorted(deps)


def _scan_go_file(node, env, _path):
    """Scanner for go code"""
    src_dir = os.path.dirname(str(node))
    includes = []
    pkg_dir = os.path.dirname(str(node)[12:])
    if pkg_dir not in _GO_PKG_DEPS:
        _GO_PKG_DEPS[pkg_dir] = _go_pkg_deps(env, pkg_dir)
    for dep in _GO_PKG_DEPS[pkg_dir]:
        if not dep.startswith('github.com/daos-stack/daos'):
            continue

        deps_dir = dep[31:]
        includes.extend(Glob(f'src/{deps_dir}/*.go'))

    contents = node.get_contents()
    src_dir = os.path.dirname(str(node))
    for my_line in contents.splitlines():
        line = my_line.decode('utf-8')
        if line == 'import "C"':
            # With this line present in a go file all .c and .h files from the same directory will
            # be built so mark them all as dependencies.
            # https://go.p2hp.com/src/cmd/cgo/doc.go
            includes.extend(Glob(f'{src_dir}/*.c'))
            includes.extend(Glob(f'{src_dir}/*.h'))
        if line.startswith('#include'):
            new = include_re.findall(line)
            for dep in new:
                header = dep[:-1]
                if dep[-1] == '"':
                    includes.append(File(os.path.join(src_dir, header)))
                else:
                    # For angle-bracket includes, only track DAOS headers (in src/include/).
                    # Skip system headers like <stdlib.h>, <stdint.h>, etc.
                    daos_hdr = os.path.join(Dir('#').abspath, 'src', 'include', header)
                    if os.path.exists(daos_hdr):
                        includes.append(daos_hdr)

    return includes


def get_min_go_version():
    """Get go minimum version from go.mod"""
    go_mod_path = os.path.join(Dir('#').abspath, "src", "control", "go.mod")
    with open(go_mod_path, 'r') as f:
        for line in f:
            if line.startswith('go '):  # e.g. "go 1.21"
                parts = line.split()
                return get_go_version("go" + parts[1])
    return None


def get_go_version(output):
    """Capture only the version after 'go'"""
    ver_re = re.compile(r'go([0-9\.]+)')
    groups = ver_re.findall(output)
    if not groups or len(groups) == 0:
        return None
    return groups[0]


def test_go():
    """Quick unit test"""
    # pylint: disable=line-too-long
    assert "1.20.10" == get_go_version("go version go1.20.10 linux/amd64")
    assert "1.2.3" == get_go_version("go version go1.2.3 Linux/amd64")
    assert "1.20.10" == get_go_version("go version go1.20.10-daos linux/amd64")
    assert "1.20" == get_go_version("go version go1.20rc2.10 linux/amd64")
    assert "1.22" == get_go_version("go version go1.22-20240109-RC01 cl/597041403 +dcbe772469 X:fieldtrack,boringcrypto linux/amd64")  # noqa: E501
    assert None is get_go_version("go version goquack-moo linux/amd64")


def generate(env):
    """Setup the go compiler"""

    def _check_go_version(context):
        """Check GO Version"""
        context.Display('Checking for Go compiler... ')
        if env.d_go_bin:
            context.Display(env.d_go_bin + '\n')
        else:
            context.Result(0)
            return 0

        context.Display('Getting minimum go version... ')
        min_go_version = get_min_go_version()
        if min_go_version is None:
            context.Result('no minimum go version found in go.mod')
            return 0
        context.Display(min_go_version + '\n')

        context.Display(f'Checking {env.d_go_bin} version... ')
        cmd_rc = subprocess.run([env.d_go_bin, 'version'], check=True, stdout=subprocess.PIPE)
        out = cmd_rc.stdout.decode('utf-8').strip()
        if len(out.split(' ')) < 3:
            context.Result(f'failed to get version from "{out}"')
            return 0

        # go version go1.2.3 Linux/amd64
        go_version = get_go_version(out)
        if go_version is None:
            context.Result(f'failed to get version from "{out}"')
            return 0
        if len([x for x, y in zip(go_version.split('.'), min_go_version.split('.'))
                if int(x) < int(y)]) > 0:
            context.Result(f'{out} is too old (min supported: {min_go_version}) ')
            return 0

        context.Result(go_version)
        return 1

    env.d_go_bin = env.get("GO_BIN", env.WhereIs(GO_COMPILER, os.environ['PATH']))
    env.AddMethod(_is_valgrind_build, 'd_is_valgrind_build')

    if GetOption('help') or GetOption('clean'):
        return

    conf = Configure(env, custom_tests={'CheckGoVersion': _check_go_version})
    if not conf.CheckGoVersion():
        print('no usable Go compiler found (yum install golang?)')
        Exit(1)
    conf.Finish()

    # Must be run from the top of the source dir in order to pick up the vendored modules.
    # Propagate useful GO environment variables from the caller
    if 'GOCACHE' in os.environ:
        env['ENV']['GOCACHE'] = os.environ['GOCACHE']
    if 'GOCACHEPROG' in os.environ:
        env['ENV']['GOCACHEPROG'] = os.environ['GOCACHEPROG']

    # Multiple go jobs can be running at once in scons via the -j option, there is no way to reserve
    # a number of scons job slots for a single command so if jobs is 1 then use that else use a
    # small number to allow progress without overloading the system.
    jobs = GetOption('num_jobs')
    if jobs == 1:
        env["ENV"]["GOMAXPROCS"] = '1'
    else:
        env["ENV"]["GOMAXPROCS"] = '5'

    # If not already set in the environment, define some parameters for the Go toolchain
    # that allow it to download and use a newer version as required to meet the requirements
    # defined in go.mod.
    if 'GOTOOLCHAIN' not in env['ENV']:
        env['ENV']['GOTOOLCHAIN'] = 'auto'
    if 'GOSUMDB' not in env['ENV']:
        env['ENV']['GOSUMDB'] = 'sum.golang.org'
    if 'GOPROXY' not in env['ENV']:
        env['ENV']['GOPROXY'] = 'https://proxy.golang.org,direct'

    env.Append(SCANNERS=Scanner(function=_scan_go_file, skeys=['.go']))


def exists(_env):
    """Tell SCons we exist"""
    return True
