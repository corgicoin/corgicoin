#!/usr/bin/env python3
"""A block on a fork from below the last checkpoint is refused and not stored; a fork from above it still is (#253).

Regtest has no checkpoints, so -regtestcheckpoint makes block 20 the last one."""
import time

from test_framework import CorgiTestFramework, assert_equal, wait_until


class CheckpointForkTest(CorgiTestFramework):
    num_nodes = 3

    def tips(self, node):
        return {t["hash"] for t in node.getchaintips()}

    def run_test(self):
        a, b, c = self.nodes          # a: the node under test; b: forks above the checkpoint; c: forks below it

        self.log("c shares the first 10 blocks, b the first 25")
        a.generate(10)
        self.connect_nodes(2, 0)
        self.sync_blocks([a, c])
        self.disconnect_nodes(2, 0)
        a.generate(15)
        self.connect_nodes(1, 0)
        self.sync_blocks([a, b])
        self.disconnect_nodes(1, 0)
        a.generate(5)
        assert_equal(a.getblockcount(), 30)

        # The forks have to be newer than the checkpoint, or ProcessBlock's older check ("timestamp before last checkpoint")
        # refuses them before the rule under test is reached. Blocks mined quickly run ahead of the clock (each must be later
        # than the median of the ones before it), so wait until the clock has passed a's last block.
        tip_time = a.getblock(a.getbestblockhash())["time"]
        wait_until(lambda: time.time() > tip_time + 1, timeout=120, what="the clock to pass a's last block")
        deep = c.generate(2)          # heights 11 and 12, on a fork from block 10
        shallow = b.generate(2)       # heights 26 and 27, on a fork from block 25

        self.log("the checkpoint is block 20")
        checkpoint = a.getblockhash(20)
        a.stop()
        a.start(["-regtestcheckpoint=20:%s" % checkpoint])

        self.log("a fork from above the checkpoint is stored as a side branch")
        for h in shallow:
            a.submitblock(b.getblock(h, False))
        assert shallow[-1] in self.tips(a), "the fork from block 25 was not stored"
        assert_equal(a.getblockcount(), 30)

        self.log("a fork from below it is refused and not stored")
        a.submitblock(c.getblock(deep[0], False))
        assert deep[0] not in self.tips(a), "the fork from block 10 was stored"
        try:
            a.getblock(deep[0])
        except Exception:
            pass
        else:
            raise AssertionError("block %s is in the index" % deep[0])
        log = open(a.debug_log, errors="replace").read()
        assert "timestamp before last checkpoint" not in log, "refused by the older check, not the one under test"
        assert "forked chain older than last checkpoint (height 11, checkpoint 20)" in log
        assert_equal(a.getblockcount(), 30)

        self.log("without a checkpoint the same block is stored")
        a.stop()
        a.start()
        a.submitblock(c.getblock(deep[0], False))
        assert deep[0] in self.tips(a), "the fork from block 10 was not stored without a checkpoint"


if __name__ == "__main__":
    CheckpointForkTest().main()
