#!/usr/bin/env python3
"""Every block is synced to disk before its block index entry is written, also during initial block download.

During initial block download only every 500th block was fsynced. The block index (Berkeley DB, DB_TXN_WRITE_NOSYNC) can
reach the disk at any time after a commit, checkpoint or not, so after a power loss the index could name blocks that were
never on disk. Now WriteToDisk syncs the block file for every block, before the index entry is written.

A node that has not reached -minimumchainwork counts as downloading, which is where the sync used to be skipped. It is run
under strace (Linux, strace installed and allowed to trace) and the test counts the fsyncs of blk0001.dat.
"""
import os
import re
import shutil
import stat
import subprocess
import sys

from test_framework import CorgiTestFramework, assert_equal


class BlockfileSyncTest(CorgiTestFramework):
    num_nodes = 1

    def run_test(self):
        node = self.nodes[0]
        if not sys.platform.startswith("linux") or not shutil.which("strace"):
            self.skip_test("needs Linux and strace")
        probe = subprocess.run(["strace", "-f", "-e", "trace=fsync", "-o", os.devnull, "true"], capture_output=True)
        if probe.returncode != 0:
            self.skip_test("strace is not allowed to trace here")

        node.stop()
        trace = os.path.join(self.tmpdir, "trace.log")
        wrapper = os.path.join(self.tmpdir, "strace-node.sh")
        with open(wrapper, "w") as f:
            f.write('#!/bin/sh\nexec strace -f -e trace=openat,open,fsync,fdatasync,close -o "%s" "%s" "$@"\n' % (trace, node.binary))
        os.chmod(wrapper, os.stat(wrapper).st_mode | stat.S_IXUSR)
        node.binary = wrapper
        node.start(["-minimumchainwork=" + "f" * 64])

        self.log("blocks are written while the node counts as downloading")
        node.generate(30)
        assert_equal(node.getblockcount(), 30)
        node.stop()
        node.process.wait(timeout=60)

        self.log("the block file was fsynced for every block")
        fds = set()               # descriptors that are open on blk0001.dat (one process, so a descriptor means the same to every thread)
        synced = 0
        with open(trace, errors="replace") as f:
            for line in f:
                m = re.match(r"(?:\d+\s+)?open(?:at)?\(.*blk0001\.dat.*\)\s+=\s+(\d+)", line)
                if m:
                    fds.add(m.group(1))
                    continue
                m = re.match(r"(?:\d+\s+)?close\((\d+)\)", line)
                if m:
                    fds.discard(m.group(1))
                    continue
                m = re.match(r"(?:\d+\s+)?f(?:data)?sync\((\d+)\)", line)
                if m and m.group(1) in fds:
                    synced += 1
        assert synced >= 30, "blk0001.dat was fsynced %d time(s) for 30 blocks (%d lines of trace)" % (
            synced, sum(1 for _ in open(trace, errors="replace")))
        self.log("blk0001.dat fsynced %d time(s)" % synced)


if __name__ == "__main__":
    BlockfileSyncTest().main()
