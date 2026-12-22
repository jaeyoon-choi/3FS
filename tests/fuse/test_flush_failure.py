#!/usr/bin/env python3
"""Failed flushes of the write buffer do not lose data silently.

With write_buf_size set, a write returns once its data are in the daemon's buffer.
A stat or read of the file by another process flushes that buffer, and the error
reply of a failed flush goes to that process, so the buffer has to stay. A forked
child that closes its copy of the descriptor, or a write through another one, drops
the buffer if the flush fails, so the writer's own fsync or close has to report it.

The directory must be on a mount started with ENABLE_WRITE_BUFFER and
SHORT_STORAGE_RETRY. The flushes fail because the storage nodes are made read-only.
"""
import argparse
import errno
import fcntl
import multiprocessing as mp
import os
from pathlib import Path
import shlex
import subprocess
import time
import unittest

HF3FS_IOC_FSYNC = (2 << 30) | (4 << 16) | (ord("h") << 8) | 11

ARGS = None
DATA = b"important record\n" * 3000  # fits in the write buffer and in one chunk


def read_file(path):
    fd = os.open(path, os.O_RDONLY)  # open() would ignore an error of its own fstat.
    try:
        return os.read(fd, 2 * len(DATA))
    finally:
        os.close(fd)


def write_elsewhere(path):
    """Writes a range not next to the buffered one, which has to flush that first."""
    fd = os.open(path, os.O_WRONLY)
    try:
        return os.pwrite(fd, DATA, 1 << 20)
    finally:
        os.close(fd)


def ioctl_fsync(fd):
    fcntl.ioctl(fd, HF3FS_IOC_FSYNC, bytearray(4))


def run_bystander(connection):
    """Runs operations in a process that never holds the writer's descriptor, so that no child of it closes one."""
    actions = {
        "stat": lambda path: os.stat(path).st_size,
        "read": read_file,
        "write_elsewhere": write_elsewhere,
        "rm": lambda path: subprocess.run(["rm", path]).returncode,
        "set_storage_read_only": set_storage_read_only,
    }
    while True:
        action, argument = connection.recv()
        if action == "stop":
            return
        try:
            connection.send(("ok", actions[action](argument)))
        except OSError as e:
            connection.send(("error", e.errno))


def set_storage_read_only(read_only):
    subprocess.run(shlex.split(ARGS.admin_cli) + ["hot-update-config", "--node-type", "STORAGE", "--string",
                                                  f"server.storage.read_only={str(read_only).lower()}"],
                   check=True, stdout=subprocess.DEVNULL)


class FlushTestCase(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        # Started before any test file is open, so it inherits no descriptor of one.
        context = mp.get_context("fork")  # keeps ARGS
        cls.connection, child = context.Pipe()
        cls.process = context.Process(target=run_bystander, args=(child,))
        cls.process.start()
        cls.addClassCleanup(cls.stop_bystander)

    @classmethod
    def stop_bystander(cls):
        cls.connection.send(("stop", None))
        cls.process.join()

    def bystander(self, action, argument):
        self.connection.send((action, argument))
        self.assertTrue(self.connection.poll(60), f"{action} did not return")
        return self.connection.recv()

    def buffered_write(self):
        path = ARGS.directory / f"{self._testMethodName}-{time.monotonic_ns()}"
        fd = os.open(path, os.O_CREAT | os.O_WRONLY, 0o600)
        self.addCleanup(self.close_quietly, fd)
        self.assertEqual(os.write(fd, DATA), len(DATA))
        return path, fd

    @staticmethod
    def close_quietly(fd):
        try:
            os.close(fd)
        except OSError:
            pass


class TestFlush(FlushTestCase):
    def test_fsync_succeeds_after_flush_in_other_process(self):
        path, fd = self.buffered_write()
        self.assertEqual(self.bystander("stat", path), ("ok", len(DATA)))
        os.fsync(fd)
        self.assertEqual(self.bystander("read", path), ("ok", DATA))

    def test_ioctl_fsync_of_directory_succeeds(self):
        os.listdir(ARGS.directory)  # The daemon numbers directory handles from 0, which could pass for a null pointer.
        fd = os.open(ARGS.directory, os.O_RDONLY | os.O_DIRECTORY)
        self.addCleanup(os.close, fd)
        ioctl_fsync(fd)


class TestFlushFailure(FlushTestCase):
    def setUp(self):
        self.addCleanup(self.make_storage_read_only, False)
        self.make_storage_read_only(True)

    def make_storage_read_only(self, read_only):
        self.assertEqual(self.bystander("set_storage_read_only", read_only), ("ok", None))

    def assert_fails(self, call, fd):
        with self.assertRaises(OSError) as caught:
            call(fd)
        self.assertEqual(caught.exception.errno, errno.EROFS)

    def write_dropped_by_child(self):
        """Has a forked child close its copy of the descriptor. That close fails, which nobody checks."""
        path, fd = self.buffered_write()
        subprocess.run(["true"], check=True)
        self.make_storage_read_only(False)  # The writer has to learn of the loss even if storage works again.
        return path, fd

    def check_data_survive(self, action):
        path, fd = self.buffered_write()
        self.assertEqual(self.bystander(action, path), ("error", errno.EROFS))
        self.make_storage_read_only(False)
        os.fsync(fd)
        self.assertEqual(self.bystander("read", path), ("ok", DATA))

    def test_data_survive_failure_in_stat(self):
        self.check_data_survive("stat")

    def test_data_survive_failure_in_read(self):
        self.check_data_survive("read")

    def test_fsync_reports_failure_in_forked_child(self):
        _, fd = self.write_dropped_by_child()
        self.assert_fails(os.fsync, fd)

    def test_ioctl_fsync_reports_failure_in_forked_child(self):
        _, fd = self.write_dropped_by_child()
        self.assert_fails(ioctl_fsync, fd)

    def test_close_reports_failure_in_forked_child(self):
        _, fd = self.write_dropped_by_child()
        self.assert_fails(os.close, fd)

    def test_fsync_reports_failure_in_other_writer(self):
        path, fd = self.buffered_write()
        self.assertEqual(self.bystander("write_elsewhere", path), ("error", errno.EROFS))
        self.make_storage_read_only(False)
        self.assert_fails(os.fsync, fd)

    def test_failure_in_forked_child_is_reported_once(self):
        _, fd = self.write_dropped_by_child()
        self.assert_fails(os.fsync, fd)
        os.fsync(fd)
        os.close(fd)

    def test_own_fsync_failure_is_reported_once(self):
        _, fd = self.buffered_write()
        self.assert_fails(os.fsync, fd)
        os.fsync(fd)
        os.close(fd)

    def test_later_open_does_not_report_failure(self):
        path, _ = self.write_dropped_by_child()
        fd = os.open(path, os.O_WRONLY)
        self.addCleanup(self.close_quietly, fd)
        os.fsync(fd)

    def test_open_file_can_be_removed(self):
        path, _ = self.buffered_write()
        self.assertEqual(self.bystander("stat", path), ("error", errno.EROFS))
        self.assertEqual(self.bystander("rm", path), ("ok", 0))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("directory", type=Path)
    parser.add_argument("--admin-cli", required=True, help="admin_cli command with its --cfg")
    ARGS, rest = parser.parse_known_args()
    unittest.main(argv=["test_flush_failure.py", "-v", *rest])
