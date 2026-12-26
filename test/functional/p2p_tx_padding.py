#!/usr/bin/env python3
"""A transaction relayed to other peers is the transaction, not the bytes that came with it.

The tx message handler kept a copy of the whole payload for relay, parsed the transaction from it, and never looked at what
followed. A valid transaction with megabytes of padding was then stored in the relay map and sent on, padding and all, to every
peer that asked for it, and each of those nodes did the same: one small fee-paying transaction made a large message that travels the
whole network. Here a peer sends a valid transaction with 200 kB of padding; a second peer asks for it and must be sent the
transaction's own serialization.
"""
from decimal import Decimal

from mininode import P2PConnection
from test_framework import CorgiTestFramework, assert_equal, wait_until

PADDING = 200000


class TxPaddingTest(CorgiTestFramework):
    num_nodes = 1

    def run_test(self):
        node = self.nodes[0]
        node.generate(110)
        coin = [c for c in node.listunspent() if c["amount"] > 100][0]
        raw = node.createrawtransaction([{"txid": coin["txid"], "vout": coin["vout"]}], {node.getnewaddress(): coin["amount"] - Decimal(5)})
        signed = node.signrawtransaction(raw)
        assert signed["complete"]
        tx = bytes.fromhex(signed["hex"])
        txid = node.decoderawtransaction(signed["hex"])["txid"]

        sender = P2PConnection(node.p2p_port)
        listener = P2PConnection(node.p2p_port)
        wait_until(lambda: sender.got_verack and listener.got_verack, what="the handshakes")

        self.log("a peer sends the transaction with %d bytes of padding after it" % PADDING)
        sender.send("tx", tx + b"\x00" * PADDING)
        wait_until(lambda: txid in listener.inv_txids, what="the transaction to be announced")
        assert txid in node.getrawmempool(), "the transaction was not accepted"

        self.log("another peer asks for it, and is sent the transaction alone")
        listener.send_inv([(1, bytes.fromhex(txid)[::-1])], command="getdata")
        wait_until(lambda: listener.counts.get("tx", 0) >= 1, what="the transaction to be sent")
        sent = listener.messages["tx"][0]
        assert_equal(len(sent), len(tx))
        assert_equal(sent, tx)


if __name__ == "__main__":
    TxPaddingTest().main()
