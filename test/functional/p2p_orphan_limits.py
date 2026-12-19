#!/usr/bin/env python3
"""Orphan transactions: what one connection may queue up, and what an invalid one costs its sender.

  limit    a connection sends 150 transactions whose parents are unknown: 100 are kept, and another connection can still add;
  invalid  a child with a bad signature arrives before its parent: when the parent comes, the child is dropped and its sender
           is scored (a local peer is only logged, not banned).
"""
import os
import struct
import time

from mininode import P2PConnection
from test_framework import CorgiTestFramework, assert_equal


def stranger(n):
    """A transaction spending an output nobody has seen, paying to a standard script."""
    return (struct.pack("<i", 1) + b"\x01" + n.to_bytes(32, "little") + struct.pack("<I", 0) + b"\x00" + struct.pack("<I", 0xffffffff)
            + b"\x01" + struct.pack("<q", 100000000) + b"\x19\x76\xa9\x14" + b"\x11" * 20 + b"\x88\xac" + struct.pack("<I", 0))


class OrphanLimitsTest(CorgiTestFramework):
    num_nodes = 1

    def log_text(self):
        with open(os.path.join(self.nodes[0].datadir, "regtest", "debug.log"), errors="replace") as f:
            return f.read()

    def wait_log(self, needle, count=1):
        for _ in range(200):
            if self.log_text().count(needle) >= count:
                return
            time.sleep(0.1)
        raise AssertionError("%d x %r did not appear in the log" % (count, needle))

    def connect(self):
        peer = P2PConnection(self.nodes[0].p2p_port)
        for _ in range(100):
            if peer.got_verack:
                return peer
            time.sleep(0.1)
        raise AssertionError("no verack")

    def run_test(self):
        node = self.nodes[0]
        node.generate(101)
        first, second = self.connect(), self.connect()

        self.log("one connection cannot hold more than 100 orphans")
        for i in range(150):
            first.send("tx", stranger(i + 1))
        first.send("ping", struct.pack("<Q", 1))
        second.send("tx", stranger(1000))
        self.wait_log("stored orphan tx", 101)
        time.sleep(1)
        assert_equal(self.log_text().count("stored orphan tx"), 101)

        self.log("an orphan that proves invalid is scored against its sender when the parent arrives")
        utxo = node.listunspent()[0]
        addr = node.getnewaddress()
        amount = float(utxo["amount"])
        parent = node.signrawtransaction(node.createrawtransaction(
            [{"txid": utxo["txid"], "vout": utxo["vout"]}], {addr: amount - 1}))["hex"]
        decoded = node.decoderawtransaction(parent)
        prev = {"txid": decoded["txid"], "vout": 0, "scriptPubKey": decoded["vout"][0]["scriptPubKey"]["hex"]}
        child = node.signrawtransaction(node.createrawtransaction(
            [{"txid": prev["txid"], "vout": 0}], {node.getnewaddress(): amount - 2}), [prev])
        assert_equal(child["complete"], True)
        bad = bytearray.fromhex(child["hex"])
        at = bad.index(b"\x30", 41)         # the DER signature in the input script
        bad[at + 10] ^= 0x01
        third = self.connect()
        third.send("tx", bytes(bad))
        self.wait_log("stored orphan tx", 102)
        second.send("tx", bytes.fromhex(parent))
        self.wait_log("removed invalid orphan tx")
        self.wait_log("misbehaving")
        assert prev["txid"] in node.getrawmempool()
        assert_equal(len(node.getrawmempool()), 1)
        for peer in (first, second, third):
            peer.close()


if __name__ == "__main__":
    OrphanLimitsTest().main()
