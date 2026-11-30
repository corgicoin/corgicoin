#!/usr/bin/env python3
"""Headers-first: a bad copy of a block, from another peer, does not cancel the request for it.

A block's hash covers its 80-byte header and nothing else, so any peer can send a block with a good block's header and a body that fails
(other transactions, a spoiled merged-mining proof). The node used to stop waiting for the block from everyone as soon as one with that
hash came in, before it was checked: the peer that was asked lost its request (and its timeout), and the block was asked for again.
Now only a block the node holds afterwards ends the other peers' requests; one that fails ends only its sender's.

  1. A first peer gives all the headers and is asked for 64 blocks, which it does not send yet.
  2. A second peer sends block 1's header with no transactions: refused.
  3. The first peer is not asked for block 1 again, and when it sends it, the block is taken.
"""
import struct
import time

from mininode import P2PConnection
from p2p_headers_first import header_bytes, varint
from p2p_headers_first_rerequest import asked
from test_framework import CorgiTestFramework, assert_equal, wait_until

HEIGHT = 100        # below the merged-mining fork height of regtest, so a header is 80 bytes with no proof


class HeadersFirstBadCopyTest(CorgiTestFramework):
    num_nodes = 2
    extra_args = [[], ["-headersfirst=1"]]

    def run_test(self):
        a, node = self.nodes
        a.generate(HEIGHT)
        headers = [header_bytes(a, a.getblockhash(i)) for i in range(1, HEIGHT + 1)]
        first_block = a.getblockhash(1)

        self.log("a first peer gives the headers and is asked for 64 blocks")
        first = P2PConnection(node.p2p_port, start_height=HEIGHT)
        wait_until(lambda: first.counts.get("getheaders", 0) >= 1, what="getheaders to the first peer")
        first.send("headers", varint(HEIGHT) + b"".join(headers))
        wait_until(lambda: len(asked(first)) >= 64, what="the 64 blocks to be asked of the first peer")
        assert_equal(asked(first).count(first_block), 1)

        self.log("a second peer sends block 1's header with no transactions")
        spoiler = P2PConnection(node.p2p_port, start_height=0)
        wait_until(lambda: spoiler.counts.get("verack", 0) >= 1, what="the second peer's handshake")
        spoiler.send("block", headers[0])           # the header and a transaction count of 0: the same hash, a block that fails CheckBlock
        spoiler.send("ping", struct.pack("<Q", 7))  # answered only after the block before it has been handled (a local peer is scored, not dropped)
        wait_until(lambda: spoiler.counts.get("pong", 0) >= 1, what="the node to have handled the bad block")

        self.log("the first peer is not asked for block 1 again (its request stands, and so does its timeout)")
        time.sleep(3)                               # a few message-loop ticks: the old code asked again on the next one
        assert_equal(asked(first).count(first_block), 1)
        assert_equal(node.getblockcount(), 0)

        self.log("the first peer sends the blocks, and they are taken")
        for i in range(1, 65):
            first.send("block", bytes.fromhex(a.getblock(a.getblockhash(i), False)))
        wait_until(lambda: node.getblockcount() >= 64, what="the first 64 blocks to be connected")
        assert node.process.poll() is None


if __name__ == "__main__":
    HeadersFirstBadCopyTest().main()
