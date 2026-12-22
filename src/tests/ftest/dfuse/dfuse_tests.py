#!/usr/bin/env python3
"""Standalone DFuse functional tests for an existing DFuse mount."""

#
# (C) Copyright 2026 Hewlett Packard Enterprise Development LP
# SPDX-License-Identifier: BSD-2-Clause-Patent
#
# Run DFuse tests against an existing DFuse mount.

import argparse
import ctypes
import errno
import fnmatch
import json
import logging
import os
import stat
import subprocess  # nosec
import sys
import tempfile
import time
from contextlib import contextmanager

LOG = logging.getLogger(os.path.basename(__file__))


class DfuseTestError(Exception):
    """Raised when a DFuse test expectation is not met."""


def require(condition, message):
    """Raise a test failure when a condition is false."""
    if not condition:
        raise DfuseTestError(message)


def pil4dfs_preloaded():
    """Return whether PIL4DFS is present in LD_PRELOAD."""
    return "libpil4dfs.so" in os.environ.get("LD_PRELOAD", "")


@contextmanager
def dfuse_test_directory(mount_point, prefix, files, directories=()):
    """Create an isolated test directory with explicit cleanup for the supplied entries."""
    previous_directory = os.getcwd()
    mount_point = os.path.abspath(mount_point)
    os.chdir(mount_point)
    directory = os.path.abspath(tempfile.mkdtemp(prefix=prefix, dir="."))
    relative_directory = os.path.relpath(directory, mount_point)
    try:
        yield relative_directory
    finally:
        try:
            for name in files:
                path = os.path.join(directory, name)
                try:
                    os.unlink(path)
                except FileNotFoundError:
                    pass
            for name in directories:
                path = os.path.join(directory, name)
                try:
                    os.rmdir(path)
                except FileNotFoundError:
                    pass
            os.rmdir(directory)
        finally:
            os.chdir(previous_directory)


def stat_inode(path):
    """Get the kernel-visible inode number using the system stat utility.

    PIL4DFS synthesizes path-based inode values for intercepted Python stat calls (DAOS-20229).
    By default, PIL4DFS bypasses the stat utility, which returns the DFuse inode.
    """
    result = subprocess.run(
        ["stat", "-c", "%i", "--", path], capture_output=True, check=False, text=True)
    if result.returncode:
        raise DfuseTestError(f"stat failed for {path}: {result.stderr.strip()}")
    try:
        return int(result.stdout.strip())
    except ValueError as error:
        raise DfuseTestError(f"invalid inode value for {path}: {result.stdout!r}") from error


def verify_links(path_a, path_b, expected=2):
    """Check that two paths share an inode and have the expected link count."""
    stat_a = os.stat(path_a)
    stat_b = os.stat(path_b)
    LOG.debug("stat(%s): %s", path_a, stat_a)
    LOG.debug("stat(%s): %s", path_b, stat_b)
    # PIL4DFS reports path-based inode numbers, so use stat to obtain DFuse inode numbers
    # when the stat utility is bypassed.
    if pil4dfs_preloaded():
        inode_a = stat_inode(path_a)
        inode_b = stat_inode(path_b)
    else:
        inode_a = stat_a.st_ino
        inode_b = stat_b.st_ino
    require(inode_a == inode_b, f"hardlink inode mismatch: {path_a}, {path_b}")
    require(stat_a.st_nlink == expected,
            f"expected {expected} links for {path_a}, got {stat_a.st_nlink}")
    require(stat_b.st_nlink == expected,
            f"expected {expected} links for {path_b}, got {stat_b.st_nlink}")


def verify_missing(path):
    """Verify that a path no longer exists."""
    try:
        os.stat(path)
    except FileNotFoundError:
        return
    raise DfuseTestError(f"path still exists: {path}")


def renameat2(path_old, path_new, flags):
    """Rename a path with Linux renameat2 flags."""
    libc = ctypes.CDLL(None, use_errno=True)
    renameat2_function = getattr(libc, "renameat2", None)
    if renameat2_function is None:
        raise DfuseTestError("renameat2 is unavailable")
    renameat2_function.argtypes = (
        ctypes.c_int, ctypes.c_char_p, ctypes.c_int, ctypes.c_char_p, ctypes.c_uint)
    renameat2_function.restype = ctypes.c_int
    result = renameat2_function(
        -100, os.fsencode(path_old), -100, os.fsencode(path_new), flags)
    if result:
        error = ctypes.get_errno()
        raise OSError(error, os.strerror(error), path_new)


def daos_filesystem_command(command, *args):
    """Run a daos filesystem command without LD_PRELOAD."""
    # PIL4DFS may reinsert LD_PRELOAD into the child process's copied environment.
    preload = os.environ.pop("LD_PRELOAD", None)
    try:
        result = subprocess.run(
            ["daos", "--json", "filesystem", command, *args],
            capture_output=True, check=False, text=True)
    finally:
        if preload is not None:
            os.environ["LD_PRELOAD"] = preload
    if result.returncode:
        raise DfuseTestError(
            f"daos filesystem {command} failed: "
            f"{result.stderr.strip()} {result.stdout.strip()}")
    try:
        data = json.loads(result.stdout)
        if data["status"] != 0 or data["error"] is not None:
            raise DfuseTestError(f"daos filesystem {command} failed: {data}")
        response = data["response"]
        if not isinstance(response, dict):
            raise ValueError(f"invalid response: {response!r}")
        return response
    except (ValueError, KeyError, TypeError) as error:
        raise DfuseTestError(
            f"invalid daos filesystem {command} response: {error}") from error


def daos_filesystem_query(path, inode=None):
    """Query DFuse information for a path or a specific inode."""
    args = ("--inode", str(inode)) if inode is not None else ()
    return daos_filesystem_command("query", *args, path)


def daos_filesystem_evict(path):
    """Evict the DFuse inode for a path."""
    return daos_filesystem_command("evict", path)


def dfuse_inode_count(path):
    """Query DFuse inode usage while the specified path is open."""
    response = daos_filesystem_query(path)
    count = response.get("inodes")
    if not isinstance(count, int) or isinstance(count, bool):
        raise DfuseTestError(f"invalid DFuse inode count: {count!r}")
    return count


def dfuse_evict_and_wait(path, mount_point):
    """Evict a DFuse inode and wait for it to leave the inode table."""
    response = daos_filesystem_evict(os.path.abspath(path))
    inode = response.get("inode")
    if not isinstance(inode, int) or isinstance(inode, bool):
        raise DfuseTestError(f"invalid DFuse eviction inode: {inode!r}")
    for attempt in range(10):
        response = daos_filesystem_query(mount_point, inode)
        resident = response.get("resident")
        if not isinstance(resident, bool):
            raise DfuseTestError(f"invalid DFuse inode residency: {resident!r}")
        if not resident:
            return
        if attempt < 9:
            time.sleep(1)
    raise DfuseTestError(f"DFuse inode {inode} still resident after eviction")


def test_hardlink_basic(mount_point):
    """Create a hardlink and verify shared inode, contents, and EEXIST handling.

    Checks the shared inode, its link count, and contents, including through dfuse_cb_link.
    """
    mount_point = os.path.abspath(mount_point)
    with dfuse_test_directory(mount_point, ".hardlink-basic.", ("file", "link")) as test_dir:
        base = dfuse_inode_count(os.path.abspath(test_dir))
        file_path = os.path.join(test_dir, "file")
        link_path = os.path.join(test_dir, "link")

        with open(file_path, "w", encoding="utf-8") as file_obj:
            file_obj.write("hello")
        os.link(file_path, link_path)
        verify_links(file_path, link_path)
        # Both names share one DFuse inode, so only one new inode is tracked.
        # PIL4DFS can bypass DFuse; querying the file keeps its inode tracked during the count.
        inodes = dfuse_inode_count(os.path.abspath(file_path))
        require(inodes == base + 1, f"expected {base + 1} DFuse inodes, got {inodes}")

        # Read through the link, then rewrite through the original name.
        with open(link_path, encoding="utf-8") as file_obj:
            require(file_obj.read() == "hello", "initial content mismatch")
        with open(file_path, "w", encoding="utf-8") as file_obj:
            file_obj.write("world")
        with open(link_path, encoding="utf-8") as file_obj:
            require(file_obj.read() == "world", "updated content mismatch")

        # Linking onto an existing name must fail without changing the existing links.
        try:
            os.link(file_path, link_path)
        except FileExistsError:
            pass
        else:
            raise DfuseTestError("link onto an existing name unexpectedly succeeded")
        verify_links(file_path, link_path)


def test_hardlink_unlink(mount_point):
    """Remove hardlinks one at a time and verify the file survives until the last is removed.

    When routed through DFuse, exercises dfuse_hardlink_removed versus final inode removal.
    """
    mount_point = os.path.abspath(mount_point)
    with dfuse_test_directory(
            mount_point, ".hardlink-unlink.", ("name_0", "name_1", "name_2")) as test_dir:
        base = dfuse_inode_count(os.path.abspath(test_dir))
        names = [os.path.join(test_dir, f"name_{index}") for index in range(3)]
        with open(names[0], "w", encoding="utf-8") as file_obj:
            file_obj.write("data")
        os.link(names[0], names[1])
        os.link(names[0], names[2])
        require(os.stat(names[0]).st_nlink == 3, "expected 3 links")
        # All three names share a single DFuse inode.
        inodes = dfuse_inode_count(os.path.abspath(names[0]))
        require(inodes == base + 1, f"expected {base + 1} DFuse inodes, got {inodes}")

        # Remove the first two links; the file remains readable through the survivors.
        os.unlink(names[0])
        require(os.stat(names[1]).st_nlink == 2, "expected 2 links after first unlink")
        with open(names[2], encoding="utf-8") as file_obj:
            require(file_obj.read() == "data", "content mismatch after first unlink")

        os.unlink(names[1])
        require(os.stat(names[2]).st_nlink == 1, "expected 1 link after second unlink")
        with open(names[2], encoding="utf-8") as file_obj:
            require(file_obj.read() == "data", "content mismatch after second unlink")

        # Evicting the surviving name drains the shared inode back to the baseline.
        dfuse_evict_and_wait(names[2], mount_point)
        inodes = dfuse_inode_count(os.path.abspath(test_dir))
        require(inodes == base, f"expected {base} DFuse inodes after eviction, got {inodes}")
        # The file still exists; the final unlink removes it.
        require(os.stat(names[2]).st_nlink == 1, "expected 1 link after eviction")
        os.unlink(names[2])
        verify_missing(names[2])


def test_hardlink_rename_edge_cases(mount_point):
    """Verify ordinary, same-inode, and flagged rename behavior."""
    files = ("ordinary_src", "ordinary_victim", "same_a", "same_b",
             "noreplace_src", "noreplace_dst", "noreplace_victim",
             "exchange_a", "exchange_b")
    with dfuse_test_directory(mount_point, ".hardlink-rename-edge-cases.", files) as test_dir:
        # Renaming a regular file onto a regular file replaces only the destination name.
        ordinary_src = os.path.join(test_dir, "ordinary_src")
        ordinary_victim = os.path.join(test_dir, "ordinary_victim")
        with open(ordinary_src, "w", encoding="utf-8") as file_obj:
            file_obj.write("source")
        with open(ordinary_victim, "w", encoding="utf-8") as file_obj:
            file_obj.write("victim")
        os.rename(ordinary_src, ordinary_victim)
        verify_missing(ordinary_src)
        require(os.stat(ordinary_victim).st_nlink == 1,
                "ordinary rename destination has unexpected link count")
        with open(ordinary_victim, encoding="utf-8") as file_obj:
            require(file_obj.read() == "source", "ordinary rename lost source content")

        # Renaming one alias onto another alias of the same file is a successful no-op.
        same_a = os.path.join(test_dir, "same_a")
        same_b = os.path.join(test_dir, "same_b")
        with open(same_a, "w", encoding="utf-8") as file_obj:
            file_obj.write("same")
        os.link(same_a, same_b)
        verify_links(same_a, same_b)
        os.rename(same_a, same_b)
        verify_links(same_a, same_b)
        with open(same_a, encoding="utf-8") as file_obj:
            require(file_obj.read() == "same", "same-inode rename changed content")

        # RENAME_NOREPLACE succeeds for a missing destination and fails atomically at an
        # existing destination.
        noreplace_src = os.path.join(test_dir, "noreplace_src")
        noreplace_dst = os.path.join(test_dir, "noreplace_dst")
        noreplace_victim = os.path.join(test_dir, "noreplace_victim")
        with open(noreplace_src, "w", encoding="utf-8") as file_obj:
            file_obj.write("move")
        # Unlike os.rename, renameat2 accepts flags; RENAME_NOREPLACE atomically rejects an
        # existing destination instead of replacing it.
        renameat2(noreplace_src, noreplace_dst, 1)
        verify_missing(noreplace_src)
        with open(noreplace_dst, encoding="utf-8") as file_obj:
            require(file_obj.read() == "move", "noreplace moved the wrong content")

        with open(noreplace_src, "w", encoding="utf-8") as file_obj:
            file_obj.write("keep")
        with open(noreplace_victim, "w", encoding="utf-8") as file_obj:
            file_obj.write("victim")
        try:
            renameat2(noreplace_src, noreplace_victim, 1)
        except OSError as error:
            require(error.errno == errno.EEXIST,
                    f"noreplace existing destination returned errno {error.errno}")
        else:
            raise DfuseTestError("noreplace rename unexpectedly replaced a destination")
        with open(noreplace_src, encoding="utf-8") as file_obj:
            require(file_obj.read() == "keep", "noreplace failure changed the source")
        with open(noreplace_victim, encoding="utf-8") as file_obj:
            require(file_obj.read() == "victim", "noreplace failure changed the destination")

        # RENAME_EXCHANGE is not currently supported by DFuse.
        exchange_a = os.path.join(test_dir, "exchange_a")
        exchange_b = os.path.join(test_dir, "exchange_b")
        with open(exchange_a, "w", encoding="utf-8") as file_obj:
            file_obj.write("left")
        with open(exchange_b, "w", encoding="utf-8") as file_obj:
            file_obj.write("right")
        try:
            renameat2(exchange_a, exchange_b, 2)
        except OSError as error:
            require(error.errno in (errno.ENOTSUP, errno.EOPNOTSUPP),
                    f"exchange returned unexpected errno {error.errno}")
        else:
            raise DfuseTestError("exchange unexpectedly succeeded")
        with open(exchange_a, encoding="utf-8") as file_obj:
            require(file_obj.read() == "left", "exchange failure changed the first file")
        with open(exchange_b, encoding="utf-8") as file_obj:
            require(file_obj.read() == "right", "exchange failure changed the second file")


def test_hardlink_rename(mount_point):
    """Test single-link, hardlink, clobber, and cross-directory rename cases.

    Cross-directory cases move the original name and a subsequently created name.
    """
    files = ("single", "single_moved", "hl_a", "hl_b", "hl_c", "clobber_src",
             "clobber_src_link", "victim", "survivor", "move_a", "move_b",
             "move_sub/move_dst", "primary", "secondary", "sec_sub/sec_moved")
    with dfuse_test_directory(
            mount_point, ".hardlink-rename.", files, ("move_sub", "sec_sub")) as test_dir:
        # A single-link rename moves the file and removes the old name.
        single = os.path.join(test_dir, "single")
        single_moved = os.path.join(test_dir, "single_moved")
        with open(single, "w", encoding="utf-8") as file_obj:
            file_obj.write("one")
        os.rename(single, single_moved)
        require(os.stat(single_moved).st_nlink == 1, "expected 1 link after rename")
        verify_missing(single)

        # Renaming a hardlink preserves the other name and the link count.
        path_a = os.path.join(test_dir, "hl_a")
        path_b = os.path.join(test_dir, "hl_b")
        path_c = os.path.join(test_dir, "hl_c")
        with open(path_a, "w", encoding="utf-8") as file_obj:
            file_obj.write("two")
        os.link(path_a, path_b)
        verify_links(path_a, path_b)
        os.rename(path_b, path_c)
        verify_links(path_a, path_c)
        with open(path_c, encoding="utf-8") as file_obj:
            require(file_obj.read() == "two", "content mismatch after hardlink rename")

        # Clobbering one hardlink must not mark its inode unlinked while another survives.
        # In DFuse, this exercises dfuse_hardlink_removed rather than dfuse_oid_unlinked.
        clobber_src = os.path.join(test_dir, "clobber_src")
        clobber_src_link = os.path.join(test_dir, "clobber_src_link")
        victim = os.path.join(test_dir, "victim")
        survivor = os.path.join(test_dir, "survivor")
        with open(clobber_src, "w", encoding="utf-8") as file_obj:
            file_obj.write("src")
        os.link(clobber_src, clobber_src_link)
        with open(victim, "w", encoding="utf-8") as file_obj:
            file_obj.write("victim")
        os.link(victim, survivor)
        verify_links(victim, survivor)

        # An open handle exposes stale link counts if the live inode is marked unlinked.
        fd = os.open(survivor, os.O_RDONLY)
        try:
            os.rename(clobber_src, victim)
            require(os.fstat(fd).st_nlink == 1,
                    "clobbered hardlink wrongly reports an open-handle link count other than 1")
            require(os.stat(survivor).st_nlink == 1,
                    "survivor should have 1 link after clobber")
            with open(survivor, encoding="utf-8") as file_obj:
                require(file_obj.read() == "victim", "survivor content mismatch")
            # The destination now shares the source inode with its remaining link.
            verify_links(victim, clobber_src_link)
            with open(victim, encoding="utf-8") as file_obj:
                require(file_obj.read() == "src", "renamed source content mismatch")
            verify_missing(clobber_src)
        finally:
            os.close(fd)

        # Moving the original name across directories must preserve the other name and data.
        move_sub = os.path.join(test_dir, "move_sub")
        os.mkdir(move_sub)
        move_a = os.path.join(test_dir, "move_a")
        move_b = os.path.join(test_dir, "move_b")
        move_dst = os.path.join(move_sub, "move_dst")
        with open(move_a, "w", encoding="utf-8") as file_obj:
            file_obj.write("link")
        os.link(move_a, move_b)
        verify_links(move_a, move_b)
        os.rename(move_a, move_dst)
        verify_links(move_dst, move_b)
        for path in (move_dst, move_b):
            with open(path, encoding="utf-8") as file_obj:
                require(file_obj.read() == "link", f"content mismatch: {path}")
        verify_missing(move_a)
        require(os.listdir(move_sub) == ["move_dst"], "moved name missing from directory")

        # Moving the later link can exercise the secondary-match path of
        # dfuse_ie_dentry_replace rather than the primary-name update.
        sec_sub = os.path.join(test_dir, "sec_sub")
        os.mkdir(sec_sub)
        primary = os.path.join(test_dir, "primary")
        secondary = os.path.join(test_dir, "secondary")
        sec_moved = os.path.join(sec_sub, "sec_moved")
        with open(primary, "w", encoding="utf-8") as file_obj:
            file_obj.write("data")
        os.link(primary, secondary)
        # Look up both names before renaming to populate the tracked DFuse dentries.
        verify_links(primary, secondary)
        os.rename(secondary, sec_moved)
        verify_links(sec_moved, primary)
        for path in (sec_moved, primary):
            with open(path, encoding="utf-8") as file_obj:
                require(file_obj.read() == "data", f"content mismatch: {path}")
        verify_missing(secondary)
        require(os.listdir(sec_sub) == ["sec_moved"], "secondary name missing from directory")


def test_hardlink_setattr(mount_point):
    """Verify attribute changes on one hardlink are visible through the other.

    Exercises chmod, truncate, and fchmod on a shared inode.
    """
    with dfuse_test_directory(mount_point, ".hardlink-setattr.", ("hl_a", "hl_b")) as test_dir:
        path_a = os.path.join(test_dir, "hl_a")
        path_b = os.path.join(test_dir, "hl_b")
        with open(path_a, "w", encoding="utf-8") as file_obj:
            file_obj.write("content")
        os.link(path_a, path_b)
        verify_links(path_a, path_b)

        # Changes through either name are visible through the other.
        os.chmod(path_a, 0o600)
        require(stat.S_IMODE(os.stat(path_b).st_mode) == 0o600,
                "chmod via first name not visible through second")
        os.chmod(path_b, 0o644)
        require(stat.S_IMODE(os.stat(path_a).st_mode) == 0o644,
                "chmod via second name not visible through first")

        # Truncation is shared and does not change the link count.
        os.truncate(path_a, 3)
        require(os.stat(path_b).st_size == 3, "truncate not visible through second name")
        require(os.stat(path_a).st_nlink == 2, "link count changed after truncate")
        with open(path_b, encoding="utf-8") as file_obj:
            require(file_obj.read() == "con", "content mismatch after truncate")

        # Attribute changes on an open handle are also shared.
        with open(path_a, encoding="utf-8") as file_obj:
            os.fchmod(file_obj.fileno(), 0o640)
            require(stat.S_IMODE(os.stat(path_b).st_mode) == 0o640,
                    "fchmod not visible through second name")


def test_hardlink_across_dirs(mount_point):
    """Verify hardlinks in different directories share an inode and contents.

    Evicting the survivor checks that the shared inode can be drained after unlinking one name.
    """
    mount_point = os.path.abspath(mount_point)
    with dfuse_test_directory(
            mount_point, ".hardlink-across-dirs.", ("dir_a/file", "dir_b/link"),
            ("dir_a", "dir_b")) as test_dir:
        dir_a = os.path.join(test_dir, "dir_a")
        dir_b = os.path.join(test_dir, "dir_b")
        os.mkdir(dir_a)
        os.mkdir(dir_b)
        if pil4dfs_preloaded():
            # PIL4DFS can create directories without registering them with DFuse.
            dfuse_inode_count(os.path.abspath(dir_a))
            dfuse_inode_count(os.path.abspath(dir_b))
        base = dfuse_inode_count(os.path.abspath(test_dir))

        file_path = os.path.join(dir_a, "file")
        link_path = os.path.join(dir_b, "link")
        with open(file_path, "w", encoding="utf-8") as file_obj:
            file_obj.write("shared")
        # The original name and the link have different parent directories.
        os.link(file_path, link_path)
        verify_links(file_path, link_path)
        # Both names still share a single DFuse inode.
        inodes = dfuse_inode_count(os.path.abspath(file_path))
        require(inodes == base + 1, f"expected {base + 1} DFuse inodes, got {inodes}")

        # Content is shared across the two directories.
        with open(link_path, encoding="utf-8") as file_obj:
            require(file_obj.read() == "shared", "initial content mismatch")
        with open(file_path, "w", encoding="utf-8") as file_obj:
            file_obj.write("updated")
        with open(link_path, encoding="utf-8") as file_obj:
            require(file_obj.read() == "updated", "updated content mismatch")

        # Removing the link in dir_b leaves the file accessible through dir_a.
        os.unlink(link_path)
        require(os.stat(file_path).st_nlink == 1, "expected 1 link after unlink")
        with open(file_path, encoding="utf-8") as file_obj:
            require(file_obj.read() == "updated", "content mismatch after unlink")

        # Evicting the survivor should drain the shared inode and its per-parent dentries.
        dfuse_evict_and_wait(file_path, mount_point)
        inodes = dfuse_inode_count(os.path.abspath(test_dir))
        require(inodes == base, f"expected {base} DFuse inodes after eviction, got {inodes}")
        # The file still exists; the final unlink removes it.
        require(os.stat(file_path).st_nlink == 1, "expected 1 link after eviction")
        os.unlink(file_path)
        verify_missing(file_path)


def test_demo(mount_point):
    """Open a file, write a basic string, close it, and verify the contents."""
    mount_point = os.path.abspath(mount_point)
    with dfuse_test_directory(mount_point, ".demo.", ("demo.txt",)) as test_dir:
        file_path = os.path.join(test_dir, "demo.txt")

        with open(file_path, "w", encoding="utf-8") as file_obj:
            file_obj.write("basic string")

        with open(file_path, "r", encoding="utf-8") as file_obj:
            require(file_obj.read() == "basic string",
                    "demo file content mismatch")
        os.unlink(file_path)
        verify_missing(file_path)


TESTS = {
    "test_hardlink_basic": test_hardlink_basic,
    "test_hardlink_unlink": test_hardlink_unlink,
    "test_hardlink_rename": test_hardlink_rename,
    "test_hardlink_rename_edge_cases": test_hardlink_rename_edge_cases,
    "test_hardlink_setattr": test_hardlink_setattr,
    "test_hardlink_across_dirs": test_hardlink_across_dirs,
    "test_demo": test_demo,
}


def parse_test_list(parser, value, option):
    """Parse and validate comma-separated test names and wildcard patterns."""
    patterns = value.split(",")
    if not value or any(not pattern for pattern in patterns):
        parser.error(f"{option}: invalid test list: {value}")
    names = []
    unknown = []
    for pattern in patterns:
        matches = [name for name in TESTS if fnmatch.fnmatchcase(name, pattern)]
        if matches:
            names.extend(matches)
        else:
            unknown.append(pattern)
    if unknown:
        parser.error(f"{option}: no matching test(s): {', '.join(unknown)}")
    return list(dict.fromkeys(names))


def main():
    """Parse options and run the selected hardlink cases."""
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("-v", "--verbose", action="store_true", help="show test diagnostics")
    parser.add_argument(
        "-t", "--test", help="select comma-separated test names/patterns, or 'all'")
    parser.add_argument("-x", "--exclude", action="append", default=[],
                        help="exclude comma-separated tests")
    parser.add_argument("-l", "--list", action="store_true", help="list test cases")
    parser.add_argument("mount_point", nargs="?", help="existing DFuse mount point")
    args = parser.parse_args()

    if args.list:
        print("\n".join(TESTS))
        return 0
    if not args.mount_point or not os.path.isdir(args.mount_point):
        parser.error("provide an existing DFuse mount point")

    selected = list(TESTS)
    if args.test is not None and args.test != "all":
        selected = parse_test_list(parser, args.test, "--test")
    excluded = []
    for test_list in args.exclude:
        excluded.extend(parse_test_list(parser, test_list, "--exclude"))
    selected = [name for name in selected if name not in excluded]
    if not selected:
        parser.error("no tests selected after exclusions")

    logging.basicConfig(
        level=logging.DEBUG if args.verbose else logging.WARNING,
        format="%(message)s")
    failed = False
    for name in selected:
        print(f"Running {name}", flush=True)
        try:
            TESTS[name](args.mount_point)
        except (DfuseTestError, OSError) as error:
            print(f"FAIL: {name}: {error}", flush=True)
            failed = True
        else:
            print(f"PASS: {name}", flush=True)
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
