#!/usr/bin/env python3
"""The data directory looks after itself.

  coin set   one that cannot be opened is deleted and rebuilt from the blocks;
  leftovers  temporary files of an unfinished write of peers.dat, banlist.dat or anchors.dat are removed at start, nothing else;
  version    the data directory records the newest release that ran on it;
  log        with -debuglogmaxkb debug.log is moved aside while the node runs.
"""
import glob
import os

from test_framework import CorgiTestFramework, assert_equal


class HousekeepingTest(CorgiTestFramework):
    num_nodes = 1

    def run_test(self):
        node = self.nodes[0]
        node.generate(30)
        balance, tip = node.getbalance(), node.getbestblockhash()
        d = os.path.join(node.datadir, "regtest")
        log = os.path.join(d, "debug.log")

        self.log("a coin set that cannot be opened is rebuilt")
        node.stop()
        for name in glob.glob(os.path.join(d, "chainstate", "MANIFEST-*")) + [os.path.join(d, "chainstate", "CURRENT")]:
            with open(name, "wb") as f:
                f.write(b"garbage\n" * 10)
        leftovers = [os.path.join(d, n) for n in ("peers.dat.0a1f", "banlist.dat.ffff", "anchors.dat.1234")]
        kept = [os.path.join(d, n) for n in ("peers.dat.old", "wallet.dat.0a1f", "peers.dat.0a1f5")]
        for name in leftovers + kept:
            with open(name, "wb") as f:
                f.write(b"x")
        node.start()
        assert_equal((node.getbestblockhash(), node.getbalance()), (tip, balance))
        with open(log, errors="replace") as f:
            assert "cannot be opened: deleting it and rebuilding" in f.read()
        node.generate(1)

        self.log("leftover temporary files are gone, other files are not")
        assert_equal([os.path.exists(p) for p in leftovers], [False] * 3)
        assert_equal([os.path.exists(p) for p in kept], [True] * 3)

        self.log("the data directory is stamped with the release")
        with open(os.path.join(d, "version")) as f:
            stamp = int(f.read())
        assert stamp > 4000000, stamp

        self.log("debug.log is moved aside while the node runs")
        node.stop()
        node.extra_args = ["-debuglogmaxkb=20"]
        node.start()
        node.generate(100)
        assert os.path.exists(log + ".old")
        assert os.path.getsize(log) < 60000, os.path.getsize(log)


if __name__ == "__main__":
    HousekeepingTest().main()
