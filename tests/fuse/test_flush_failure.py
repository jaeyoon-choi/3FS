#!/usr/bin/env python3
"""Failed flushes of the write buffer do not lose data silently.

With write_buf_size set, a write returns once its data are in the daemon's buffer.
A stat or read of the file by another process flushes that buffer, and so does a
forked child that closes its copy of the descriptor. The error reply of a failed
flush goes to that process, so the buffer has to stay until the last writer closes
the file. A write through another descriptor drops the buffer if the flush fails,
so the writer's own fsync or close has to report it.

The directory must be on a mount started with ENABLE_WRITE_BUFFER and
SHORT_STORAGE_RETRY. The flushes fail because the storage nodes are made read-only.
"""
import argparse
import ctypes
import errno
import fcntl
import mmap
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


class SharedMapping:
    """mmap.mmap() would hold a copy of the descriptor, whose close flushes the file again."""
    LIBC = ctypes.CDLL(None, use_errno=True)
    LIBC.mmap.restype = ctypes.c_void_p
    LIBC.mmap.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_int, ctypes.c_int, ctypes.c_int, ctypes.c_long]
    LIBC.munmap.argtypes = [ctypes.c_void_p, ctypes.c_size_t]

    def __init__(self, fd, size):
        self.size = size
        self.address = self.LIBC.mmap(None, size, mmap.PROT_READ | mmap.PROT_WRITE, mmap.MAP_SHARED, fd, 0)
        if self.address == ctypes.c_void_p(-1).value:
            raise OSError(ctypes.get_errno(), "mmap")
        ctypes.string_at(self.address, size)  # Reads the pages in, so that a later write does not have to.

    def write(self, offset, data):
        ctypes.memmove(self.address + offset, data, len(data))

    def unmap(self):
        self.LIBC.munmap(self.address, self.size)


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

    def write_dropped_by_other_writer(self):
        path, fd = self.buffered_write()
        self.assertEqual(self.bystander("write_elsewhere", path), ("error", errno.EROFS))
        self.make_storage_read_only(False)  # The writer has to learn of the loss even if storage works again.
        return path, fd

    def check_fsync_writes_data(self, path, fd):
        self.make_storage_read_only(False)
        os.fsync(fd)
        self.assertEqual(self.bystander("read", path), ("ok", DATA))
        os.close(fd)

    def test_data_survive_failure_in_stat(self):
        path, fd = self.buffered_write()
        self.assertEqual(self.bystander("stat", path), ("error", errno.EROFS))
        self.check_fsync_writes_data(path, fd)

    def test_data_survive_failure_in_read(self):
        path, fd = self.buffered_write()
        self.assertEqual(self.bystander("read", path), ("error", errno.EROFS))
        self.check_fsync_writes_data(path, fd)

    def test_data_survive_failure_in_forked_child(self):
        path, fd = self.buffered_write()
        subprocess.run(["true"], check=True)  # Closes its copy of the descriptor. Nobody checks that this fails.
        self.check_fsync_writes_data(path, fd)

    def test_data_survive_failed_fsync(self):
        path, fd = self.buffered_write()
        self.assert_fails(os.fsync, fd)
        self.assert_fails(os.fsync, fd)
        self.check_fsync_writes_data(path, fd)

    def test_data_survive_failed_ioctl_fsync(self):
        path, fd = self.buffered_write()
        self.assert_fails(ioctl_fsync, fd)
        self.check_fsync_writes_data(path, fd)

    def test_data_survive_failed_close_of_other_writer(self):
        path, fd = self.buffered_write()
        other = os.open(path, os.O_WRONLY)
        self.assert_fails(os.close, other)
        self.check_fsync_writes_data(path, fd)

    def test_mapped_write_after_failed_close_survives(self):
        self.make_storage_read_only(False)
        page = mmap.PAGESIZE
        path = ARGS.directory / f"{self._testMethodName}-{time.monotonic_ns()}"
        path.write_bytes(bytes(2 * page))
        fd = os.open(path, os.O_RDWR | os.O_NONBLOCK)  # With O_NONBLOCK, the mount allows a shared mapping.
        self.addCleanup(self.close_quietly, fd)
        mapping = SharedMapping(fd, 2 * page)
        self.make_storage_read_only(True)
        os.pwrite(fd, b"a" * page, 0)
        self.assert_fails(os.close, fd)
        mapping.write(page, b"b" * page)  # Appended to the buffer. No close reports a failure to write it.
        mapping.unmap()
        self.make_storage_read_only(False)
        self.assertEqual(self.bystander("read", path), ("ok", b"a" * page + b"b" * page))

    def test_last_close_drops_data(self):
        path, fd = self.buffered_write()
        self.assert_fails(os.close, fd)
        # The release that drops the data follows the close. A stat fails for as long as they are there.
        deadline = time.monotonic() + 10
        while self.bystander("stat", path)[0] == "error":
            self.assertLess(time.monotonic(), deadline, "the data are still buffered")
            time.sleep(0.1)
        self.make_storage_read_only(False)
        self.assertNotEqual(self.bystander("read", path), ("ok", DATA))

    def test_fsync_reports_failure_in_other_writer(self):
        _, fd = self.write_dropped_by_other_writer()
        self.assert_fails(os.fsync, fd)

    def test_ioctl_fsync_reports_failure_in_other_writer(self):
        _, fd = self.write_dropped_by_other_writer()
        self.assert_fails(ioctl_fsync, fd)

    def test_close_reports_failure_in_other_writer(self):
        _, fd = self.write_dropped_by_other_writer()
        self.assert_fails(os.close, fd)

    def test_failure_in_other_writer_is_reported_once(self):
        _, fd = self.write_dropped_by_other_writer()
        self.assert_fails(os.fsync, fd)
        os.fsync(fd)
        os.close(fd)

    def test_later_open_does_not_report_failure(self):
        path, _ = self.write_dropped_by_other_writer()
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
