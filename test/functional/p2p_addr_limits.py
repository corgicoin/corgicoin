#!/usr/bin/env python3
"""Addresses from a peer are taken at a limited rate.

  burst    a peer that sends three messages of 1000 addresses has about 1000 of them taken (a burst of 1000, then one every ten seconds);
           before, every one was taken, stored and remembered for that peer;
  alive    the node goes on answering the peer: the excess is ignored, and no penalty is given.
"""
from mininode import P2PConnection
from test_framework import CorgiTestFramework, assert_equal, wait_until


class AddrLimitsTest(CorgiTestFramework):
    num_nodes = 1

    def run_test(self):
        node = self.nodes[0]
        peer = P2PConnection(node.p2p_port)
        wait_until(lambda: peer.got_verack, what="handshake")

        self.log("three full addr messages: only the burst is taken")
        for m in range(3):
            peer.send_addrs([("%d.%d.%d.1" % (20 + m, i // 250, i % 250), 9999) for i in range(1000)])
        peer.send("ping", b"\x00" * 8)
        wait_until(lambda: peer.counts.get("pong", 0) >= 1, what="the node to have read all three")
        [info] = node.getpeerinfo()
        assert 900 <= info["addr_known"] <= 1100, info["addr_known"]

        self.log("the peer is not punished")
        assert_equal(node.getconnectioncount(), 1)
        peer.close()


if __name__ == "__main__":
    AddrLimitsTest().main()
