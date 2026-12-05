#!/usr/bin/env python3
"""After a reorganisation the mempool holds only transactions whose inputs exist.

The transactions of the disconnected blocks are put back in the mempool, and it was done without looking at their
inputs, so a transaction that spent a coinbase of the losing chain stayed in the pool for good: listed by getrawmempool
and offered to peers, with an input that is nowhere on the chain.
"""
from decimal import Decimal

from test_framework import CorgiTestFramework, assert_equal, wait_until


class ReorgMempoolTest(CorgiTestFramework):
    num_nodes = 2

    def run_test(self):
        a, b = self.nodes
        self.connect_nodes(0, 1)
        a.generate(10)
        self.sync_blocks()
        self.disconnect_nodes(0, 1)

        self.log("chain A: a coinbase, 55 blocks on top of it, then a transaction that spends it")
        a.generate(1)
        cb = a.getblock(a.getbestblockhash())["tx"][0]
        a.generate(55)
        coin = [c for c in a.listunspent() if c["txid"] == cb][0]
        raw = a.createrawtransaction([{"txid": cb, "vout": coin["vout"]}], {a.getnewaddress(): coin["amount"] - Decimal("0.001")})
        spend = a.sendrawtransaction(a.signrawtransaction(raw)["hex"])
        a.generate(1)
        assert spend in a.getblock(a.getbestblockhash())["tx"]

        self.log("chain B is longer and does not have that coinbase")
        b.generate(70)
        self.connect_nodes(0, 1)
        wait_until(lambda: a.getbestblockhash() == b.getbestblockhash(), what="node A to follow the longer chain", timeout=90)
        assert a.getblockcount() == 80, a.getblockcount()
        self.log("the spend is not in A's mempool: its input is gone")
        assert spend not in a.getrawmempool(), a.getrawmempool()
        assert_equal(a.getrawmempool(), [])


if __name__ == "__main__":
    ReorgMempoolTest().main()
