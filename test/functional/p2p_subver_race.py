#!/usr/bin/env python3
"""getpeerinfo while peers are saying who they are.

A peer's user agent is written by the version handler while getpeerinfo copies it holding only the list of peers, which is
another lock: a std::string being resized and copied at the same moment. It has a lock of its own now. The race itself is
only seen by a ThreadSanitizer build (the tsan job runs this); in any build every user agent must come out whole.
"""

from mininode import P2PConnection
from test_framework import CorgiTestFramework, assert_equal, wait_until

class SubverRaceTest(CorgiTestFramework):
    num_nodes = 1

    def run_test(self):
        node = self.nodes[0]
        seen = set()
        for rnd in range(8):
            peers = []
            for i in range(14):
                # different lengths, so that the string is allocated again each time
                agent = ("/race%d-%d:" % (rnd, i)).encode() + b"x" * (10 + 17 * i) + b"/"
                peers.append((P2PConnection(node.p2p_port, subver=agent), agent.decode()))
            for _ in range(25):
                for info in node.getpeerinfo():
                    seen.add(info["subver"])
            wait_until(lambda: all(p.got_verack for p, _ in peers), what="verack")
            infos = node.getpeerinfo()
            assert_equal(len(infos), len(peers))
            assert_equal(sorted(i["subver"] for i in infos), sorted(a for _, a in peers))
            for p, _ in peers:
                p.close()
            wait_until(lambda: node.getconnectioncount() == 0, what="the peers to be gone")
        for s in seen:      # a copy taken while the version was being handled is empty or whole, never half of it
            assert s == "" or s.startswith("/race"), s
            if s:
                assert s.endswith("/"), s

if __name__ == "__main__":
    SubverRaceTest().main()
