#!/usr/bin/env python3
"""getblocktemplate's mintime respects the time locks of the transactions it lists.

A transaction with a time-based nLockTime and a non-final input is in the template because it is final at the template's
time. The time is mutable, and mintime said only "above the median of the last 11 blocks", so a pool that moved the time
back below the locktime built a block that no node accepts. mintime is now at least the largest such locktime plus one.
"""
import struct
import time
from decimal import Decimal

from test_framework import CorgiTestFramework, assert_equal


class GbtMintimeTest(CorgiTestFramework):
    num_nodes = 1

    def run_test(self):
        node = self.nodes[0]
        node.generate(60)
        before = node.getblocktemplate()["mintime"]
        # generated blocks run ahead of the clock: wait until the clock is past mintime, so that a locktime can sit between them
        while time.time() < before + 3:
            time.sleep(0.5)

        coin = node.listunspent()[0]
        raw = bytes.fromhex(node.createrawtransaction([{"txid": coin["txid"], "vout": coin["vout"]}],
                                                      {node.getnewaddress(): coin["amount"] - Decimal("0.001")}))
        # one input, empty script: the sequence is at byte 42 (version 4, count 1, txid 32, n 4, script length 1); locktime is last
        locktime = int(time.time()) - 1
        self.log("mintime %d, clock %d" % (before, locktime))
        assert locktime > before
        raw = raw[:42] + struct.pack("<I", 0) + raw[46:-4] + struct.pack("<I", locktime)
        signed = node.signrawtransaction(raw.hex())["hex"]
        txid = node.sendrawtransaction(signed)

        t = node.getblocktemplate()
        assert txid in [x["hash"] for x in t["transactions"]], "the transaction should be in the template"
        self.log("mintime %d, locktime %d" % (t["mintime"], locktime))
        assert_equal(t["mintime"], locktime + 1)
        assert t["curtime"] >= t["mintime"]


if __name__ == "__main__":
    GbtMintimeTest().main()
