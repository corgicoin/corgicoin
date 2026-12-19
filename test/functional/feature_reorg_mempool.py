#!/usr/bin/env python3
"""After a reorganisation the mempool holds only transactions whose inputs exist.

The transactions of the disconnected blocks are put back in the mempool, and it was done without looking at their
inputs, so a transaction that spent a coinbase of the losing chain stayed in the pool for good: listed by getrawmempool
and offered to peers, with an input that is nowhere on the chain. They are put back oldest block first, so that a child
whose parent was in the block before it finds the parent.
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

        self.log("chain B: a parent in one block and its child in the next, both spending what both chains have")
        self.disconnect_nodes(0, 1)
        coin = sorted((c for c in b.listunspent() if c["confirmations"] >= 60), key=lambda c: -c["confirmations"])[0]
        raw = b.createrawtransaction([{"txid": coin["txid"], "vout": coin["vout"]}], {b.getnewaddress(): coin["amount"] - Decimal("0.001")})
        parent = b.sendrawtransaction(b.signrawtransaction(raw)["hex"])
        b.generate(1)
        assert parent in b.getblock(b.getbestblockhash())["tx"]
        amount = b.getrawtransaction(parent, 1)["vout"][0]["value"]
        raw = b.createrawtransaction([{"txid": parent, "vout": 0}], {b.getnewaddress(): Decimal(str(amount)) - Decimal("0.001")})
        child = b.sendrawtransaction(b.signrawtransaction(raw)["hex"])
        b.generate(1)
        assert child in b.getblock(b.getbestblockhash())["tx"]

        self.log("chain A outgrows them: both come back to B's mempool (the parent's block is put back first)")
        a.generate(3)
        self.connect_nodes(0, 1)
        wait_until(lambda: b.getbestblockhash() == a.getbestblockhash(), what="node B to follow the longer chain", timeout=90)
        assert b.getblockcount() == 83, b.getblockcount()
        assert_equal(sorted(b.getrawmempool()), sorted([parent, child]))


if __name__ == "__main__":
    ReorgMempoolTest().main()
