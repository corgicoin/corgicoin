#!/usr/bin/env python3
"""peers.dat is not replaced by a file that did not reach the disk.

The address book is written to a temporary file, which was then renamed over peers.dat whether or not writing and flushing it
had worked: a full disk at shutdown left an empty (or cut) file in the place of the good one, and the node started the next
time with no addresses. -testfailaddrdbwrite (regtest only) makes the write fail, as a full disk would. The old file must stay
as it was, with no temporary file left beside it.
"""
import glob
import os

from mininode import P2PConnection
from test_framework import CorgiTestFramework, assert_equal, wait_until


class AddrDbWriteFailureTest(CorgiTestFramework):
    num_nodes = 1
    extra_args = [["-externalip=8.8.4.4"]]

    def feed(self, node, base, n):
        peer = P2PConnection(node.p2p_port)
        wait_until(lambda: peer.got_verack, what="handshake")
        peer.send_addrs([("8.8.%d.%d" % (base, k), 8333) for k in range(1, n + 1)])
        peer.send("ping", b"\x00" * 8)
        wait_until(lambda: peer.counts.get("pong", 0) >= 1, what="the node to have read the addresses")
        peer.close()

    def run_test(self):
        node = self.nodes[0]
        d = os.path.join(node.datadir, "regtest")
        path = os.path.join(d, "peers.dat")

        self.log("20 addresses are stored at shutdown")
        self.feed(node, 1, 20)
        wait_until(lambda: len(node.getnodeaddresses(0)) == 20, what="the addresses to be kept")
        node.stop()
        with open(path, "rb") as f:
            good = f.read()
        assert len(good) > 100

        self.log("5 more, and a shutdown whose write fails: the file is as it was")
        node.extra_args = ["-externalip=8.8.4.4", "-testfailaddrdbwrite=1"]
        node.start()
        assert_equal(len(node.getnodeaddresses(0)), 20)
        self.feed(node, 2, 5)
        wait_until(lambda: len(node.getnodeaddresses(0)) == 25, what="the 5 more to be kept")
        node.stop()
        with open(path, "rb") as f:
            assert f.read() == good, "peers.dat was replaced although its write failed"
        assert_equal(glob.glob(os.path.join(d, "peers.dat.*")), [])
        with open(node.debug_log, errors="replace") as f:
            assert "the file was left as it was" in f.read()

        self.log("without the fault the 25 are stored")
        node.extra_args = ["-externalip=8.8.4.4"]
        node.start()
        assert_equal(len(node.getnodeaddresses(0)), 20)
        self.feed(node, 2, 5)
        wait_until(lambda: len(node.getnodeaddresses(0)) == 25, what="the 5 more to be kept")
        node.stop()
        node.start()
        assert_equal(len(node.getnodeaddresses(0)), 25)


if __name__ == "__main__":
    AddrDbWriteFailureTest().main()
