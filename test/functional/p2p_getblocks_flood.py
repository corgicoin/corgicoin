#!/usr/bin/env python3
"""getblocks is rate limited per peer, like getheaders: a burst of 100, then one a second.

Each answer walks up to 500 blocks and queues their announcements, and the request was logged every time, so thousands
of them in one write kept the message thread busy and filled the log. Excess requests are not answered at once and are
not scored, and only the first refusal is logged; the newest refused one is answered when a token is back.
"""
import struct

from mininode import P2PConnection
from test_framework import CorgiTestFramework, assert_equal, wait_until


class GetblocksFloodTest(CorgiTestFramework):
    num_nodes = 1

    def run_test(self):
        node = self.nodes[0]
        node.generate(20)
        genesis = bytes.fromhex(node.getblockhash(0))[::-1]
        payload = struct.pack("<i", 70000) + b"\x01" + genesis + b"\x00" * 32
        p = P2PConnection(node.p2p_port)
        wait_until(lambda: p.got_verack, what="verack")

        self.log("one answered request announces the chain")
        p.send("getblocks", payload)
        wait_until(lambda: p.counts.get("inv", 0) >= 1, what="an inv")

        self.log("300 more in one write")
        for _ in range(300):
            p.send("getblocks", payload)
        log = lambda: open(node.debug_log, errors="replace").read()
        wait_until(lambda: "getblocks from" in log(), what="the first refusal to be logged")
        assert_equal(node.getblockcount(), 20)          # the node is still answering
        assert_equal(len(node.getpeerinfo()), 1)        # and the peer was not scored away
        text = log()
        assert_equal(text.count("getblocks from"), 1)   # logged once, not 200 times
        assert "getblocks 1 to" not in text and "getblocks 0 to" not in text   # the per-request line is a debug one now
        p.close()


if __name__ == "__main__":
    GetblocksFloodTest().main()
