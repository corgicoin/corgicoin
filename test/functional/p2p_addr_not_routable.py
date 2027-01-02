#!/usr/bin/env python3
"""Multicast and reserved IPv4 addresses are not kept as peers.

IsRoutable accepted 224.0.0.0/4 (multicast) and 240.0.0.0/4 (reserved), so a peer could fill the address book with
addresses that never name a host, which the node then dialled and passed on. They are refused now, with the addresses that are not
routable already (10/8, 127/8 and so on). Ordinary public addresses are kept.
"""
from mininode import P2PConnection
from test_framework import CorgiTestFramework, assert_equal, wait_until

BAD = ["224.0.0.1", "224.5.6.7", "232.1.2.3", "239.255.255.250", "240.0.0.1", "250.1.2.3", "255.255.255.254"]
GOOD = ["8.8.%d.8" % k for k in range(1, 6)]


class AddrNotRoutableTest(CorgiTestFramework):
    num_nodes = 1

    def run_test(self):
        node = self.nodes[0]
        peer = P2PConnection(node.p2p_port)
        wait_until(lambda: peer.got_verack, what="handshake")
        peer.send_addrs([(h, 8333) for h in BAD + GOOD])
        peer.send("ping", b"\x00" * 8)
        wait_until(lambda: peer.counts.get("pong", 0) >= 1, what="the node to have read the addresses")
        wait_until(lambda: len(node.getnodeaddresses(0)) >= len(GOOD), what="the good addresses to be kept")
        kept = sorted(a["address"] for a in node.getnodeaddresses(0))
        self.log("kept: %s" % kept)
        assert_equal(kept, sorted(GOOD))
        peer.close()


if __name__ == "__main__":
    AddrNotRoutableTest().main()
