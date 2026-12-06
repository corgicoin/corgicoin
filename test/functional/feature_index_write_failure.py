#!/usr/bin/env python3
"""A block whose index entry cannot be stored is refused, and the node goes on and takes the block when it is offered again.

-testfailindexwrite=<height> (regtest only) makes the index write for the block at that height fail, as a full disk or a
database error would. The node must stay up at the height below, not mark the block bad, and sync when the fault is gone.
"""
import os

from test_framework import CorgiTestFramework, assert_equal, wait_until


class IndexWriteFailureTest(CorgiTestFramework):
    num_nodes = 2
    extra_args = [["-testfailindexwrite=12"], []]

    def run_test(self):
        victim, miner = self.nodes
        miner.generate(25)

        self.log("the node takes blocks up to the one whose index write fails, and refuses that one")
        self.connect_nodes(0, 1)
        wait_until(lambda: victim.getblockcount() >= 11, what="the blocks before the failing one")
        wait_until(lambda: self.in_log(victim, "WriteBlockIndex failed"), what="the failed index write to be logged")
        assert_equal(victim.getblockcount(), 11)
        victim.getinfo()                                   # still up and answering

        self.log("the block is not marked bad: with the fault gone the node syncs")
        victim.stop()
        victim.extra_args = []
        victim.start()
        self.connect_nodes(0, 1)
        self.sync_blocks()
        assert_equal(victim.getblockcount(), 25)

    def in_log(self, node, text):
        with open(node.debug_log, errors="replace") as f:
            return text in f.read()


if __name__ == "__main__":
    IndexWriteFailureTest().main()
