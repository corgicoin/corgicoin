#!/usr/bin/env python3
"""getblockhash starts from the tip, the first block or where the last call ended: every height must still give the block of the best chain, in any order and across a reorganisation."""
import random

from test_framework import CorgiTestFramework, assert_equal


class GetBlockHashWalkTest(CorgiTestFramework):
    num_nodes = 2

    def chain(self, node):
        """The best chain by following previousblockhash from the tip: the slow way, which does not use getblockhash."""
        hashes = []
        h = node.getbestblockhash()
        while h:
            hashes.append(h)
            h = node.getblock(h).get("previousblockhash")
        return hashes[::-1]

    def check(self, node, label):
        want = self.chain(node)
        top = len(want) - 1
        rnd = random.Random(7)
        order = list(range(top + 1))                       # up
        order += list(range(top, -1, -1))                  # down
        order += [rnd.randint(0, top) for _ in range(60)]  # anywhere
        order += [0, top, 0, top, top // 2, top // 2 + 1, top // 2 - 1]
        for n in order:
            assert_equal(node.getblockhash(n), want[n])
        self.log("%s: %d heights, all as they should be" % (label, len(order)))

    def run_test(self):
        a, b = self.nodes
        a.generate(120)
        self.check(a, "a plain chain")
        for bad in (-1, a.getblockcount() + 1):
            try:
                a.getblockhash(bad)
            except Exception:
                pass
            else:
                raise AssertionError("height %d was accepted" % bad)
        # a reorganisation: b builds a longer branch from block 80, a takes it
        self.connect_nodes(1, 0)
        self.sync_blocks()
        self.disconnect_nodes(0, 1)
        self.old_hash = a.getblockhash(95)
        a.getblockhash(100)                                # leaves the remembered block on the branch that is about to lose
        b.invalidateblock(b.getblockhash(81))
        b.generate(60)
        self.connect_nodes(1, 0)
        self.sync_blocks()
        assert a.getblockcount() >= 140
        # the first question after it is about a height the lost branch had too: the remembered block is the nearest start, and it is no longer on the chain
        assert_equal(a.getblockhash(95), self.chain(a)[95])
        assert a.getblockhash(95) != self.old_hash
        self.check(a, "after a reorganisation")


if __name__ == "__main__":
    GetBlockHashWalkTest().main()
