#!/usr/bin/env python3
"""During the initial download, the block file is synced, and the blocks are connected, once per batch.

A node that has not reached -minimumchainwork counts as downloading. The blocks it takes in from a peer are written and indexed at
once, but the block file is fsynced, and the blocks are connected, only when -blocksyncbatch blocks (or -blocksyncseconds) have
gathered. The order is the point: a connected block is always on the disk, and a block that is only indexed can be lost with nothing
worse than fetching it again.

  1. the blocks arrive in batches (one connect for many blocks), and the node ends on the same chain as the peer;
  2. kill -9 with blocks waiting: the next start keeps what the disk kept, connects it, and fetches the rest, without -reindex;
  3. the block file cut back to where it was last synced (a lost write): the next start forgets the blocks that are gone and
     fetches them again, without -reindex;
  4. the block file cut in the middle of the waiting blocks: the ones before the cut are kept, the rest fetched again.
"""
import os
import shutil

from test_framework import CorgiTestFramework, assert_equal, wait_until

BLOCKS = 300
FLOOR = "f" * 64           # more work than any chain here: the node counts as downloading all the time
NORMAL = ["-minimumchainwork=" + FLOOR]
HOLD = NORMAL + ["-blocksyncbatch=100000", "-blocksyncseconds=3600"]      # nothing is connected until the node stops


class DeferredBlockSyncTest(CorgiTestFramework):
    num_nodes = 2
    extra_args = [[], HOLD]

    def blk(self, node):
        return os.path.join(node.datadir, "regtest", "blk0001.dat")

    def received(self, node):
        with open(node.debug_log, errors="replace") as f:
            return f.read().count("received block ")

    def log_text(self, node):
        with open(node.debug_log, errors="replace") as f:
            return f.read()

    def start(self, node, args):
        node.extra_args = list(args)       # (the framework adds a node's own arguments to every start)
        node.start()

    def fetch_all_waiting(self, node, peer):
        """Start node with its peer and wait until every block has come in and is waiting (nothing is connected: the batch is huge)."""
        self.start(node, HOLD)
        self.connect_nodes(1, 0)
        wait_until(lambda: self.received(node) >= BLOCKS, timeout=90, what="the blocks to arrive")
        assert_equal(node.getblockcount(), 0)         # all of them wait: none is connected

    def run_test(self):
        peer, node = self.nodes
        peer.generate(BLOCKS)
        want = peer.getbestblockhash()

        self.log("the node takes in %d blocks; they wait for their sync" % BLOCKS)
        node.stop()
        before = os.path.getsize(self.blk(node))      # the genesis block: all that was ever synced
        self.fetch_all_waiting(node, peer)
        assert os.path.getsize(self.blk(node)) > before        # the blocks are in the file already (flushed, not synced)

        self.log("kill -9 with the blocks waiting")
        node.kill()
        self.log("the next start keeps what is in the file, connects it, and has the chain without -reindex")
        self.start(node, NORMAL)
        wait_until(lambda: node.getblockcount() == BLOCKS, timeout=90, what="the kept blocks to be connected")
        assert_equal(node.getbestblockhash(), want)
        assert "were kept, to be connected" in self.log_text(node)
        node.stop()

        self.log("a lost write: the block file back to its size at the last sync, after a kill")
        shutil.rmtree(os.path.join(node.datadir, "regtest"))
        self.start(node, HOLD)
        before = os.path.getsize(self.blk(node))
        node.stop()
        self.fetch_all_waiting(node, peer)
        after = os.path.getsize(self.blk(node))
        assert after > before
        node.kill()
        with open(self.blk(node), "r+b") as f:
            f.truncate(before)
        self.start(node, NORMAL)
        assert_equal(node.getblockcount(), 0)
        assert "did not reach the disk and were forgotten" in self.log_text(node)
        self.connect_nodes(1, 0)
        wait_until(lambda: node.getblockcount() == BLOCKS, timeout=90, what="the forgotten blocks to be fetched again")
        assert_equal(node.getbestblockhash(), want)
        node.stop()

        self.log("the file cut in the middle of the waiting blocks")
        shutil.rmtree(os.path.join(node.datadir, "regtest"))
        self.start(node, HOLD)
        before = os.path.getsize(self.blk(node))
        node.stop()
        self.fetch_all_waiting(node, peer)
        after = os.path.getsize(self.blk(node))
        node.kill()
        with open(self.blk(node), "r+b") as f:
            f.truncate(before + (after - before) // 2 + 7)      # (not on a block boundary)
        self.start(node, NORMAL)
        text = self.log_text(node)
        assert "were kept, to be connected" in text and "did not reach the disk and were forgotten" in text
        self.connect_nodes(1, 0)
        wait_until(lambda: node.getblockcount() == BLOCKS, timeout=90, what="the chain to be complete again")
        assert_equal(node.getbestblockhash(), want)

        self.log("the batches: with the default batch, 300 blocks are connected together, not one by one")
        node.stop()
        shutil.rmtree(os.path.join(node.datadir, "regtest"))
        self.start(node, NORMAL + ["-blocksyncbatch=100"])
        self.connect_nodes(1, 0)
        wait_until(lambda: node.getblockcount() >= BLOCKS - 100, timeout=90, what="the batches to be connected")
        wait_until(lambda: node.getblockcount() == BLOCKS, timeout=90, what="the last blocks (a batch that is not full waits 5 s)")
        assert_equal(node.getbestblockhash(), want)
        assert "blocks synced, connecting up to height" in self.log_text(node)


if __name__ == "__main__":
    DeferredBlockSyncTest().main()
