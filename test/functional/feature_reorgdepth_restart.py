#!/usr/bin/env python3
"""A fork that -maxreorgdepth refused is not taken when the node is restarted.

Node a has -maxreorgdepth=5. It and b share 10 blocks, then a mines 7 and b mines 10 on its own: b's chain has more work and forks 7
blocks back, so a keeps its chain and refuses it. b's blocks stay in a's block index, above a's tip.

At a start, the blocks that a batch of the initial download left waiting are restored and connected (-blocksyncbatch). They used to
be picked as "the unconnected entry with the most work", which is b's tip, and were connected without the reorganisation check: the
refused fork was taken after a restart. Only blocks that extend the best chain are restored now.
"""
import time

from test_framework import CorgiTestFramework, assert_equal, wait_until


class ReorgDepthRestartTest(CorgiTestFramework):
    num_nodes = 2
    extra_args = [["-maxreorgdepth=5", "-blocksyncseconds=1"], []]

    def log_text(self, node):
        with open(node.debug_log, errors="replace") as f:
            return f.read()

    def run_test(self):
        a, b = self.nodes
        self.connect_nodes(0, 1)
        b.generate(10)
        self.sync_blocks(timeout=120)

        self.disconnect_nodes(0, 1)
        a.generate(7)
        b.generate(10)
        mine = a.getbestblockhash()
        self.connect_nodes(0, 1)
        wait_until(lambda: "not reorganising" in self.log_text(a), timeout=60, what="a to refuse the deep fork")
        assert_equal(a.getbestblockhash(), mine)

        self.log("restarted with the limit, a still has its own chain, now and after the restored blocks would have been connected")
        a.stop()
        a.start()
        assert_equal(a.getbestblockhash(), mine)
        time.sleep(8)                       # well over -blocksyncseconds: a restored batch would be connected by now
        assert_equal(a.getbestblockhash(), mine)
        assert_equal(a.getblockcount(), 17)


if __name__ == "__main__":
    ReorgDepthRestartTest().main()
