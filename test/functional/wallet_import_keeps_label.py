#!/usr/bin/env python3
"""importprivkey on a key the wallet already has keeps that key's label unless a new one is given.

The label used to be written before the wallet checked whether it had the key, so importing a key again with no label
(the RPC's default) replaced its label with an empty one.
"""
from test_framework import CorgiTestFramework, assert_equal


class ImportKeepsLabelTest(CorgiTestFramework):
    num_nodes = 2

    def run_test(self):
        node, other = self.nodes
        address = other.getnewaddress()
        secret = other.dumpprivkey(address)

        node.importprivkey(secret, "savings", 0)
        assert_equal(node.getaccount(address), "savings")

        self.log("importing it again with no label keeps the label")
        node.importprivkey(secret)
        assert_equal(node.getaccount(address), "savings")

        self.log("importing it again with a label renames it")
        node.importprivkey(secret, "holiday")
        assert_equal(node.getaccount(address), "holiday")


if __name__ == "__main__":
    ImportKeepsLabelTest().main()
