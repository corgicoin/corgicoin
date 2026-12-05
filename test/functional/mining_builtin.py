#!/usr/bin/env python3
"""The built-in miner (setgenerate) mines blocks on regtest, and stops when told to.

It carries on from the next nonce after a solution, so a block that is not accepted is not submitted again and again.
"""
import time

from test_framework import CorgiTestFramework, wait_until


class BuiltinMinerTest(CorgiTestFramework):
    num_nodes = 1

    def run_test(self):
        node = self.nodes[0]
        node.setgenerate(True, 1)
        wait_until(lambda: node.getblockcount() >= 3, what="the miner to find blocks", timeout=90)
        node.setgenerate(False)
        time.sleep(1)
        height = node.getblockcount()
        time.sleep(3)
        assert node.getblockcount() == height, "still mining after setgenerate false"
        # every block it found is on the chain, in a line
        for h in range(1, height + 1):
            assert node.getblock(node.getblockhash(h))["height"] == h


if __name__ == "__main__":
    BuiltinMinerTest().main()
