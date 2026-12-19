#!/usr/bin/env python3
"""-reindex rebuilds the block index and chain state from the block files, and recovers a node whose last block is damaged.

The old files are moved into a reindex-<time> folder and read from there, so the rebuild never appends to a file it is reading.
"""
import glob
import os
import subprocess
import time
import shutil

from test_framework import CorgiTestFramework, assert_equal


class ReindexTest(CorgiTestFramework):
    num_nodes = 1

    def run_test(self):
        node = self.nodes[0]
        addr = node.getnewaddress()
        node.generate(130)
        node.sendtoaddress(addr, 5)
        node.generate(1)
        tip = node.getbestblockhash()
        balance = node.getbalance()
        node.stop()
        node.process.wait(timeout=60)
        datadir = os.path.join(node.datadir, "regtest")

        self.log("-reindex gives the same tip and balance, and keeps the old files")
        node.start(extra_args=["-reindex"])
        assert_equal(node.getblockcount(), 131)
        assert_equal(node.getbestblockhash(), tip)
        assert_equal(node.getbalance(), balance)
        olds = glob.glob(os.path.join(datadir, "reindex-*"))
        assert_equal(len(olds), 1)
        assert os.path.exists(os.path.join(olds[0], "blk0001.dat"))
        node.stop()
        node.process.wait(timeout=60)

        self.log("a start without -reindex on the rebuilt files works")
        node.start()
        assert_equal(node.getbestblockhash(), tip)
        node.stop()
        node.process.wait(timeout=60)

        self.log("the last 100 bytes of the file zeroed: -reindex drops the damaged block and keeps the rest")
        blk = os.path.join(datadir, "blk0001.dat")
        size = os.path.getsize(blk)
        with open(blk, "r+b") as f:
            f.seek(size - 100)
            f.write(b"\x00" * 100)
        node.start(extra_args=["-reindex"])
        assert_equal(node.getblockcount(), 130)
        tip, balance = node.getbestblockhash(), node.getbalance()
        node.stop()
        node.process.wait(timeout=60)

        def marker():
            return os.path.join(datadir, "reindex.pending")

        def check(what):
            assert_equal(node.getbestblockhash(), tip, what)
            assert_equal(node.getbalance(), balance, what)
            assert not os.path.exists(marker()), what

        self.log("stopped before the files were moved: the next start moves them and rebuilds, without -reindex")
        with open(marker(), "w") as f:
            f.write("moving reindex-1\n")
        node.start()
        check("moving")
        assert os.path.exists(os.path.join(datadir, "reindex-1", "blk0001.dat"))
        node.stop()
        node.process.wait(timeout=60)

        self.log("stopped after the old index was removed, before the marker said so: the next start carries on")
        os.remove(os.path.join(datadir, "blkindex.dat"))
        with open(marker(), "w") as f:
            f.write("moving reindex-1\n")
        node.start()
        check("index removed")
        node.stop()
        node.process.wait(timeout=60)

        self.log("stopped during the replay: the next start replays again over what is there")
        with open(marker(), "w") as f:
            f.write("replaying reindex-1\n")
        node.start(extra_args=["-reindex"])          # given again: resumes, and does not move the rebuilt files aside
        check("replaying")
        node.stop()
        node.process.wait(timeout=60)

        self.log("killed at moments of a rebuild: the next start finishes it")
        for delay in (0.3, 0.6, 1.0, 1.5):
            p = subprocess.Popen([self.options.corgicoind, "-datadir=" + node.datadir, "-regtest", "-reindex", "-keypool=10", "-listen=0",
                                  "-port=%d" % node.p2p_port, "-rpcport=%d" % node.rpc_port],
                                 stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            time.sleep(delay)
            p.kill()
            p.wait(timeout=60)
            node.start()
            check("killed after %.1f s" % delay)
            node.stop()
            node.process.wait(timeout=60)


if __name__ == "__main__":
    ReindexTest().main()
