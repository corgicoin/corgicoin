#!/usr/bin/env python3
"""A peer cannot crash the node by announcing, and then sending, a block that was refused for being built on a failed one.

A block built on one that failed to connect is refused and its hash is remembered (setRefusedBlocks), but it is in neither the
block index nor the orphan pool. "Do we have it" said yes for such a hash, and when it was the last block of an inv the node read
mapBlockIndex[hash]: operator[] puts a null entry in the index for it. The block itself then arrived, ProcessBlock found the hash
in the index and read the height from the null pointer: a crash from two blocks of proof of work and no ban.

  1. a block that pays too much is submitted (it fails to connect), and one built on it (refused and remembered);
  2. a peer announces the second one and sends it: the node must stay up, answer, and not hold a null entry for the hash.
"""
from mininode import P2PConnection
from rpc_failed_block import FailedBlockTest
from test_framework import CorgiTestFramework, assert_equal, wait_until


class RefusedBlockInvTest(CorgiTestFramework):
    num_nodes = 1

    def run_test(self):
        node = self.nodes[0]
        node.generate(3)
        tip = node.getbestblockhash()
        tip_time = node.getblock(tip)["time"]
        bad, bad_hash = FailedBlockTest.block_on(None, node, bytes.fromhex(tip)[::-1], tip_time + 60, 0x44, True)
        node.submitblock(bad)
        child, child_hash = FailedBlockTest.block_on(None, node, bad_hash, tip_time + 120, 0x55, False)
        node.submitblock(child)
        assert_equal(node.getblockcount(), 3)

        self.log("the refused block is announced as the last item of an inv, and then sent")
        conn = P2PConnection(node.p2p_port, start_height=3)
        wait_until(lambda: conn.counts.get("verack", 0) >= 1, what="the peer's handshake")
        conn.send_inv([(2, child_hash)])
        conn.send("block", bytes.fromhex(child))
        conn.send_inv([(2, child_hash)])        # (and again: a null entry, if there were one, would be read now)
        # the block message is handled after the inv, in order: this line is logged by ProcessBlock only when it got that far
        wait_until(lambda: node.process.poll() is not None or self.logged(node, "ProcessBlock() : block"),
                   timeout=60, what="the node to deal with the block")
        assert node.process.poll() is None, "the node crashed on a refused block that a peer announced"
        assert_equal(node.getblockcount(), 3)
        node.generate(1)
        assert_equal(node.getblockcount(), 4)

    def logged(self, node, text):
        with open(node.debug_log, errors="replace") as f:
            return text in f.read()


if __name__ == "__main__":
    RefusedBlockInvTest().main()
