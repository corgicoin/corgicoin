#!/usr/bin/env python3
"""A rescan that meets a damaged block says so, instead of silently leaving its payments out."""
import os

from test_framework import CorgiTestFramework, assert_equal


class RescanDamagedTest(CorgiTestFramework):
    num_nodes = 2

    def run_test(self):
        node, other = self.nodes
        node.generate(110)
        address = other.getnewaddress()
        txid = node.sendtoaddress(address, 5)
        node.generate(5)
        raw = bytes.fromhex(node.getrawtransaction(txid))

        self.log("a sound chain: the rescan finds the payment and there is no warning")
        key = other.dumpprivkey(address)
        node.importprivkey(key)
        assert "could not be read" not in node.getinfo()["errors"]

        self.log("one byte of that transaction flipped in the block file: the next rescan warns")
        blk = os.path.join(node.datadir, "regtest", "blk0001.dat")
        with open(blk, "r+b") as f:
            data = f.read()
            assert_equal(data.count(raw), 1)
            pos = data.index(raw) + len(raw) - 10
            f.seek(pos)
            f.write(bytes([data[pos] ^ 0xFF]))
        node.importaddress(other.getnewaddress())
        assert "1 block(s) could not be read" in node.getinfo()["errors"], node.getinfo()["errors"]
        log = open(node.debug_log, errors="replace").read()
        assert "ScanForWalletTransactions() : block 111 could not be read" in log


if __name__ == "__main__":
    RescanDamagedTest().main()
