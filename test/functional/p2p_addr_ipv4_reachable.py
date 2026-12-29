#!/usr/bin/env python3
"""A node with no address of its own still keeps the IPv4 addresses its peers send.

An address was kept only when its network was marked reachable, and IPv4 was marked so only once the node had learnt a
routable address of its own (-externalip, or one a peer reported). A node behind a NAT, started with none, threw away every
address it was sent, so its address book stayed empty. IPv4 is now reachable from the start unless -onlynet leaves it out.
"""
import time

from mininode import P2PConnection
from test_framework import CorgiTestFramework, assert_equal, wait_until


class AddrIPv4ReachableTest(CorgiTestFramework):
    num_nodes = 1

    def run_test(self):
        node = self.nodes[0]
        assert_equal(len(node.getnodeaddresses(0)), 0)
        peer = P2PConnection(node.p2p_port)
        wait_until(lambda: peer.got_verack, what="handshake")
        peer.send_addrs([("8.8.%d.8" % k, 8333) for k in range(1, 21)])
        peer.send("ping", b"\x00" * 8)
        wait_until(lambda: peer.counts.get("pong", 0) >= 1, what="the node to have read the addresses")
        wait_until(lambda: len(node.getnodeaddresses(0)) == 20, what="the 20 routable addresses to be kept")
        peer.close()


if __name__ == "__main__":
    AddrIPv4ReachableTest().main()
