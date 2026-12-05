#!/usr/bin/env python3
"""A -loadblock file that cannot be opened is reported, not skipped without a word."""
import os

from test_framework import CorgiTestFramework, assert_equal


class LoadblockMissingTest(CorgiTestFramework):
    num_nodes = 1

    def run_test(self):
        node = self.nodes[0]
        node.stop()
        missing = os.path.join(node.datadir, "no-such-file.dat")
        node.start(["-loadblock=" + missing])
        assert_equal(node.getblockcount(), 0)     # the node still runs
        log = open(node.debug_log, errors="replace").read()
        assert "-loadblock: cannot open " + missing in log, log[-500:]


if __name__ == "__main__":
    LoadblockMissingTest().main()
