#!/usr/bin/env python3
"""An amount with more than 8 decimal places is refused, not rounded.

An RPC amount went through a double and was rounded to the nearest satoshi without a word: 0.123456789 was sent as
0.12345679, and an amount under half a satoshi became 0. Such an amount is now an "Invalid amount" error (-3). Amounts with up to
8 decimals, written as a caller's floating point would, are taken as before.
"""
from decimal import Decimal

from test_framework import CorgiTestFramework, assert_equal, assert_raises_rpc_error


class AmountDecimalsTest(CorgiTestFramework):
    num_nodes = 1

    def run_test(self):
        node = self.nodes[0]
        node.generate(101)
        to = node.getnewaddress()

        self.log("more than 8 decimals is refused")
        balance = node.getbalance()
        for amount in (Decimal("0.123456789"), Decimal("0.100000001"), Decimal("0.000000009"), Decimal("0.000000001")):
            assert_raises_rpc_error(-3, "Invalid amount", node.sendtoaddress, to, amount)
        assert_equal(node.getbalance(), balance)       # nothing was sent

        self.log("8 decimals and fewer are taken, as a float would write them")
        for amount in (Decimal("0.1"), Decimal("0.12345678"), Decimal("0.00000001"), Decimal("1.1"), Decimal("0.3")):
            txid = node.sendtoaddress(to, amount)
            assert len(txid) == 64
        node.generate(1)
        assert_equal(node.getreceivedbyaddress(to), Decimal("0.1") + Decimal("0.12345678") + Decimal("0.00000001") + Decimal("1.1") + Decimal("0.3"))


if __name__ == "__main__":
    AmountDecimalsTest().main()
