#!/usr/bin/env python3
"""-reindex rebuilds the block index and chain state from the block files, and recovers a node whose last block is damaged.

The old files are moved into a reindex-<time> folder and read from there, so the rebuild never appends to a file it is reading.
"""
import glob
import os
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


if __name__ == "__main__":
    ReindexTest().main()
