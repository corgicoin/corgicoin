#!/usr/bin/env python3
"""A "tx" record whose stored hash is not the hash of its transaction is not loaded.

LoadWallet only logged "hash mismatch" and kept the transaction in the wallet under the wrong hash: its coins stayed in the
balance, nothing that spends or confirms it could find it, and a rescan then added it a second time under its real hash. It is
now left out, and a rescan finds it.
"""
import os

from test_framework import CorgiTestFramework, assert_equal


class TxHashMismatchTest(CorgiTestFramework):
    num_nodes = 1

    def run_test(self):
        node = self.nodes[0]
        node.generate(110)
        balance = node.getbalance()
        value = node.gettransaction(node.getblock(node.getblockhash(1))["tx"][0])["amount"]
        assert 0 < value < balance
        txid = node.getblock(node.getblockhash(1))["tx"][0]   # the first coinbase: the one that has matured
        wallet = os.path.join(node.datadir, "regtest", "wallet.dat")
        node.stop()
        with open(wallet, "rb") as f:
            data = bytearray(f.read())
        # the key of the record: its length (35), the type, the type string "tx" and the hash, in the order the bytes are stored
        key = b"\x23\x00\x01\x02tx" + bytes.fromhex(txid)[::-1]
        assert data.count(key) >= 1
        i = data.find(key)
        while i >= 0:                  # the record, and any copy of its key the file holds
            data[i + len(key) - 1] ^= 0x01
            i = data.find(key, i + 1)
        with open(wallet, "wb") as f:
            f.write(bytes(data))

        self.log("the record is stored under another hash than its transaction's")
        node.start()
        assert_equal(node.getbalance(), balance - value)    # the coinbase of block 1 is not counted
        assert_equal([t for t in node.listtransactions("*", 1000) if t["txid"] == txid], [])
        with open(node.debug_log, errors="replace") as f:
            assert "hash mismatch" in f.read()
        node.stop()

        self.log("-rescan finds the transaction again, once")
        node.start(extra_args=["-rescan"])
        assert_equal(node.getbalance(), balance)
        assert_equal(len([t for t in node.listtransactions("*", 1000) if t["txid"] == txid]), 1)


if __name__ == "__main__":
    TxHashMismatchTest().main()
