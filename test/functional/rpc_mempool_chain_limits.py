#!/usr/bin/env python3
"""Chain limits of the pool, enforced with -mempoolreplacement so that cheap children cannot pin a replaceable transaction.

  descendants  of 101 children offered to one transaction, 24 are taken, and the transaction can still be replaced;
  ancestors    a chain is 25 long at most;
  off          without -mempoolreplacement nothing is bounded.
"""
from decimal import Decimal

from test_framework import CorgiTestFramework, assert_equal, assert_raises_rpc_error


class ChainLimitsTest(CorgiTestFramework):
    num_nodes = 2
    extra_args = [["-mempoolreplacement"], []]

    def send(self, node, outpoints, outputs, signal=False):
        raw = node.createrawtransaction([{"txid": t, "vout": v} for t, v in outpoints], outputs)
        if signal:
            pos = 8 + 2 + 72 + 2          # version, input count, outpoint, script length (empty), in hex digits
            assert_equal(raw[pos:pos + 8], "ffffffff")
            raw = raw[:pos] + "fdffffff" + raw[pos + 8:]
        signed = node.signrawtransaction(raw)
        assert signed["complete"]
        return node.sendrawtransaction(signed["hex"])

    def fan(self, node, coin, outputs, signal):
        """A transaction with that many outputs of 100, and the rest (less 2) in one more."""
        out = {node.getnewaddress(): 100 for _ in range(outputs)}
        out[node.getnewaddress()] = coin["amount"] - 100 * outputs - Decimal(2)
        return self.send(node, [(coin["txid"], coin["vout"])], out, signal)

    def run_test(self):
        a, b = self.nodes
        a.generate(110)
        b.generate(110)

        self.log("101 children offered to one transaction: 24 are taken")
        coin = [c for c in a.listunspent() if c["amount"] > 20000][0]
        parent = self.fan(a, coin, 101, signal=True)
        for vout in range(24):
            self.send(a, [(parent, vout)], {a.getnewaddress(): 98})
        for vout in range(24, 101):
            assert_raises_rpc_error(-22, "too-long-mempool-chain", self.send, a, [(parent, vout)], {a.getnewaddress(): 98})
        assert_equal(len(a.getrawmempool()), 25)

        self.log("so the transaction can still be replaced")
        new = self.send(a, [(coin["txid"], coin["vout"])], {a.getnewaddress(): coin["amount"] - 500})
        assert_equal(a.getrawmempool(), [new])
        a.generate(1)

        self.log("a chain is 25 long at most")
        coin = [c for c in a.listunspent() if c["amount"] > 20000][0]
        prev, amount = (coin["txid"], coin["vout"]), coin["amount"]
        for _ in range(25):
            amount -= 2
            prev = (self.send(a, [prev], {a.getnewaddress(): amount}), 0)
        assert_raises_rpc_error(-22, "too-long-mempool-chain", self.send, a, [prev], {a.getnewaddress(): amount - 2})
        assert_equal(len(a.getrawmempool()), 25)

        self.log("without -mempoolreplacement nothing is bounded")
        coin = [c for c in b.listunspent() if c["amount"] > 20000][0]
        prev, amount = (coin["txid"], coin["vout"]), coin["amount"]
        for _ in range(30):
            amount -= 2
            prev = (self.send(b, [prev], {b.getnewaddress(): amount}), 0)
        assert_equal(len(b.getrawmempool()), 30)


if __name__ == "__main__":
    ChainLimitsTest().main()
