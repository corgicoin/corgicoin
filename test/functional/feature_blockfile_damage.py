#!/usr/bin/env python3
"""What a node does today when its block file is damaged: a cut-off tail or a flipped byte stops it at start-up; a zeroed tail now does too (it used to run on with the damaged tip).

This records the behaviour (plan 2.1) so that a change to it, such as a verified -reindex that repairs the node instead of refusing,
(plan 2.3), shows up as a deliberate change to this test. The damage is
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

        self.log("the last 100 bytes zeroed: the node finds the bad block, cannot undo it, and refuses to start with a message that says what to do")
        shutil.copyfile(good, blk)
        zero_tail()
        try:
            node.start()
        except AssertionFailed as e:
            assert "exited during startup" in str(e), str(e)
        else:
            raise AssertionFailed("the node started with a damaged tip block")
        log = open(node.debug_log, errors="replace").read()
        tail = log[log.rfind("Verifying last"):]
        assert "found bad block at 30" in tail, tail[:600]
        assert "Reorganize() : DisconnectBlock" in tail and "failed" in tail
        assert "cannot move the best chain back to block 29" in tail and "Restore the block files" in tail, tail[-600:]
        assert "Done loading" not in tail

        self.log("with the file back the node starts on the same chain")
        shutil.copyfile(good, blk)
        node.start()
        assert_equal(node.getblockcount(), 30)


if __name__ == "__main__":
    BlockFileDamageTest().main()
