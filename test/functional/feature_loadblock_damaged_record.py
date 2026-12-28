#!/usr/bin/env python3
"""-loadblock goes on after a record it cannot read.

The file is blocks 0-14, a record with the right magic and a plausible size whose contents are not a block, and blocks 15-30. The
import used to stop at the damaged record (one try/catch around the whole loop), so a fresh node ended at block 14; now the record is
skipped and the node ends on the same chain as the source.
"""
import os
import struct

from test_framework import CorgiTestFramework, assert_equal, wait_until


class LoadblockDamagedRecordTest(CorgiTestFramework):
    num_nodes = 2

    def run_test(self):
        source, fresh = self.nodes
        source.generate(30)
        first = os.path.join(source.datadir, "first.dat")
        last = os.path.join(source.datadir, "last.dat")
        assert_equal(source.exportblocks(first, 0, 14)["blocks"], 15)
        assert_equal(source.exportblocks(last, 15, 30)["blocks"], 16)

        with open(first, "rb") as f:
            head = f.read()
        with open(last, "rb") as f:
            tail = f.read()
        magic = head[:4]
        junk = magic + struct.pack("<I", 100) + b"\xff" * 100         # a size that fits, and contents that are no block
        path = os.path.join(source.datadir, "damaged.dat")
        with open(path, "wb") as f:
            f.write(head + junk + tail)

        self.log("a fresh node loads the blocks on both sides of the damaged record")
        fresh.stop()
        fresh.start(["-loadblock=" + path])
        wait_until(lambda: fresh.getblockcount() == 30, timeout=120, what="the blocks after the damaged record to be loaded")
        assert_equal(fresh.getbestblockhash(), source.getbestblockhash())
        with open(fresh.debug_log, errors="replace") as f:
            assert "a damaged record at offset" in f.read()


if __name__ == "__main__":
    LoadblockDamagedRecordTest().main()
