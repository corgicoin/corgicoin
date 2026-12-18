#!/usr/bin/env python3
"""A node whose peer is feeding it blocks while it starts, rescans the wallet and re-offers its transactions comes up and syncs.

The start-up scans (-rescan, ReacceptWalletTransactions) read the chain and the pool; they take cs_main, as everything else
that does, because the network threads are already running when the second of them runs. This is a smoke test: the race
itself is for ThreadSanitizer (the tsan job); here a missed lock or a wrong lock order shows as a hang, a crash or a wrong balance.
"""
from test_framework import CorgiTestFramework, assert_equal, wait_until


class StartupBlocksArrivingTest(CorgiTestFramework):
    num_nodes = 2

    def run_test(self):
        feeder, node = self.nodes
        self.log("the node has a wallet with transactions in it")
        node.generate(110)
        addr = node.getnewaddress()
        for _ in range(5):
            node.sendtoaddress(addr, 1)
        node.generate(1)
        self.connect_nodes(1, 0)
        self.sync_blocks()
        ntx = len(node.listtransactions("*", 1000))

        for rnd in range(4):
            self.log("round %d: the node restarts with a rescan, its peer mines meanwhile" % rnd)
            node.stop()
            node.process.wait(timeout=60)
            feeder.generate(8)                       # the node is behind when it comes up, and the peer announces more as it starts
            node.start(["-rescan", "-addnode=" + feeder.p2p_addr])
            feeder.generate(8)
            wait_until(lambda: node.getbestblockhash() == feeder.getbestblockhash(), timeout=120,
                       what="the node to catch up after a start with a rescan")
            assert_equal(len(node.listtransactions("*", 1000)), ntx)      # nothing lost or doubled by the rescan
            node.getinfo()


if __name__ == "__main__":
    StartupBlocksArrivingTest().main()
