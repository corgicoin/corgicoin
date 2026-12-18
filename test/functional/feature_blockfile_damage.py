#!/usr/bin/env python3
"""What a node does today when its block file is damaged: a cut-off tail or a flipped byte stops it at start-up; a zeroed tail does not.

This records the current behaviour (plan 2.1) so that a change to it, such as a verified -reindex or rolling the best-chain
pointer back past an unreadable tail block (plan 2.2/2.3), shows up as a deliberate change to this test. The damage is
what a crash leaves behind: the last block only partly on disk, or the index ahead of the data.
"""
import os
import shutil

from test_framework import CorgiTestFramework, AssertionFailed, assert_equal


class BlockFileDamageTest(CorgiTestFramework):
    num_nodes = 1

    def run_test(self):
        node = self.nodes[0]
        node.generate(30)
        node.stop()
        blk = os.path.join(node.datadir, "regtest", "blk0001.dat")
        good = blk + ".good"
        shutil.copyfile(blk, good)
        size = os.path.getsize(blk)

        def damage(label, fn):
            shutil.copyfile(good, blk)
            fn()
            self.log("%s: the node must refuse to start" % label)
            try:
                node.start()
            except AssertionFailed as e:
                assert "exited during startup" in str(e), str(e)
            else:
                raise AssertionFailed("the node started on a damaged block file (%s)" % label)
            with open(node.stderr_log, errors="replace") as f:
                err = f.read()
            assert "Error loading blkindex.dat" in err, (label, err[-300:])
            log = open(node.debug_log, errors="replace").read()
            assert "ReadFromDisk" in log[log.rfind("Verifying last"):], label
            assert "Done loading" not in log[log.rfind("Verifying last"):], label

        def truncate():
            with open(blk, "r+b") as f:
                f.truncate(size - 100)

        def zero_tail():
            with open(blk, "r+b") as f:
                f.seek(size - 100)
                f.write(b"\x00" * 100)

        def flip_byte():
            with open(blk, "r+b") as f:
                f.seek(size // 3)
                b = f.read(1)
                f.seek(size // 3)
                f.write(bytes([b[0] ^ 0xFF]))

        damage("the last 100 bytes cut off", truncate)
        damage("one byte flipped a third of the way in", flip_byte)

        self.log("the last 100 bytes zeroed: the node starts, finds the bad block, and cannot roll back from it")
        # KNOWN FAULT, recorded as it is today (plan 2.2): the check at start-up finds block 30 unreadable and tries to move the
        # best-chain pointer back to 29, but undoing block 30 needs its transactions, which are the damaged part, so the move fails
        # and the node runs on with block 30 as its tip. A fix makes this test fail on purpose: update it with the fix.
        shutil.copyfile(good, blk)
        zero_tail()
        node.start()
        log = open(node.debug_log, errors="replace").read()
        tail = log[log.rfind("Verifying last"):]
        assert "found bad block at 30" in tail, tail[:600]
        assert "moving best chain pointer back to block 29" in tail
        assert "Reorganize() : DisconnectBlock" in tail and "failed" in tail
        assert_equal(node.getblockcount(), 30)          # still on the damaged tip
        node.stop()

        self.log("with the file back the node starts on the same chain")
        shutil.copyfile(good, blk)
        node.start()
        assert_equal(node.getblockcount(), 30)


if __name__ == "__main__":
    BlockFileDamageTest().main()
