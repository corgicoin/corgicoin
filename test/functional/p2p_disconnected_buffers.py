#!/usr/bin/env python3
"""A peer that has gone leaves nothing of what it queued behind.

A disconnected peer's object is kept for fifteen minutes. A peer that announced 50000 transactions (1.8 MB) and left cost the
node about 4 MB of its request queue for those fifteen minutes, so one that reconnected once a second held several gigabytes.
The node frees the queues of a peer once no thread is using it. This connects 40 times, announces 50000 transactions each
time and leaves, and checks that the process has not grown by anything near 40 times that.
"""
import os
import struct
import time

from mininode import P2PConnection
from test_framework import CorgiTestFramework, wait_until


def rss_mb(pid):
    with open("/proc/%d/status" % pid) as f:
        for line in f:
            if line.startswith("VmRSS"):
                return int(line.split()[1]) // 1024
    raise AssertionError("no VmRSS")


class DisconnectedBuffersTest(CorgiTestFramework):
    num_nodes = 1

    def run_test(self):
        node = self.nodes[0]
        if not os.path.exists("/proc/%d/status" % node.process.pid):
            self.skip_test("needs /proc")
        # A sanitizer keeps what is freed in a quarantine (AddressSanitizer: 256 MB by default) and maps shadow memory for what is
        # used: the size of the process says nothing about what the node still holds
        with open("/proc/%d/maps" % node.process.pid) as f:
            maps = f.read().lower()
        with open("/proc/%d/exe" % node.process.pid, "rb") as f:
            exe = f.read()
        if "asan" in maps or "tsan" in maps or b"__asan_init" in exe or b"__tsan_init" in exe:
            self.skip_test("the node is a sanitizer build, whose memory use is not what the node holds")
        node.generate(3)
        start = rss_mb(node.process.pid)
        for i in range(40):
            peer = P2PConnection(node.p2p_port)
            wait_until(lambda: peer.got_verack, what="verack")
            peer.send_inv([(1, os.urandom(32)) for _ in range(50000)])
            peer.send("ping", struct.pack("<Q", i))
            wait_until(lambda: peer.counts.get("pong", 0) >= 1, timeout=60, what="the node to take in announcement %d" % (i + 1))
            peer.close()
        wait_until(lambda: len(node.getpeerinfo()) == 0, what="the peers to be gone")
        time.sleep(3)   # the node looks at its disconnected peers every 50 ms
        grown = rss_mb(node.process.pid) - start
        self.log("the node grew by %d MB over 40 peers that each announced 50000 transactions" % grown)
        # 40 peers kept for fifteen minutes took about 160 MB; one peer's queues, freed and reused, a few tens
        assert grown < 80, "the node grew by %d MB: what a disconnected peer queued is still held" % grown


if __name__ == "__main__":
    DisconnectedBuffersTest().main()
