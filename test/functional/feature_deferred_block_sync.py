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
  4. the block file cut in the middle of the waiting blocks: the ones before the cut are kept, the rest fetched again;
  5. a block of a batch that fails to connect: the blocks before it are connected, it and what is built on it are not, and the
     node takes the honest chain on from there.
"""
import os
import shutil

from mininode import P2PConnection
from rpc_failed_block import FailedBlockTest, MSG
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

    def old_sync_steps(self, peer, node, want):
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

    def run_test(self):
        peer, node = self.nodes
        peer.generate(BLOCKS)
        want = peer.getbestblockhash()

        if "-headersfirst=1" in os.environ.get("CORGI_TEST_NODE_ARGS", "").split():
            # the suite is run with headers-first on every node (the CI job): it will not ask for blocks of a chain below -minimumchainwork,
            # and the first steps need exactly that (a node that downloads for good), on the old getblocks sync
            self.log("headers-first is on for every node: the steps that use the old sync are left out")
        else:
            self.old_sync_steps(peer, node, want)

        self.log("headers-first: the blocks wait while the window moves on past them, and none is asked for twice")
        node.stop()
        shutil.rmtree(os.path.join(node.datadir, "regtest"), ignore_errors=True)      # (not there if the steps above were left out)
        # a floor that the peer's chain reaches: headers-first fetches blocks for it, and the node is downloading until it has them
        self.start(node, ["-headersfirst=1", "-minimumchainwork=%064x" % 100, "-blocksyncbatch=100"])
        self.connect_nodes(1, 0)
        wait_until(lambda: node.getblockcount() == BLOCKS, timeout=90, what="headers-first to bring the chain")
        assert_equal(node.getbestblockhash(), want)
        text = self.log_text(node)
        assert "blocks synced, connecting up to height" in text
        assert "already have block" not in text, "a block that was waiting was asked for again"

        self.log("a block of a batch that fails to connect: the ones before it are connected, and the node goes on")
        K = 50
        node.stop()
        shutil.rmtree(os.path.join(node.datadir, "regtest"))
        self.start(node, NORMAL + ["-blocksyncbatch=%d" % (K + 1)])      # the batch is full with the bad block
        conn = P2PConnection(node.p2p_port, start_height=BLOCKS)
        wait_until(lambda: conn.counts.get("verack", 0) >= 1, what="the peer's handshake")
        for i in range(1, K + 1):
            conn.send("block", bytes.fromhex(peer.getblock(peer.getblockhash(i), False)))
        good_tip = peer.getblockhash(K)
        # a block on block K that is well formed and has its proof of work, but a coinbase that pays too much (only ConnectBlock sees that)
        bad, bad_hash = FailedBlockTest.block_on(None, peer, bytes.fromhex(good_tip)[::-1], peer.getblock(good_tip)["time"] + 1, 0x77, True)
        conn.send("block", bytes.fromhex(bad))
        wait_until(lambda: node.getblockcount() == K, what="the blocks before the bad one to be connected")
        assert_equal(node.getbestblockhash(), good_tip)
        assert MSG in self.log_text(node), "the bad block was not connected-and-refused"
        for i in range(K + 1, BLOCKS + 1):
            conn.send("block", bytes.fromhex(peer.getblock(peer.getblockhash(i), False)))
        wait_until(lambda: node.getblockcount() == BLOCKS, timeout=90, what="the honest chain to go on past the bad block")
        assert_equal(node.getbestblockhash(), want)
        assert_equal(node.getblockhash(K + 1), peer.getblockhash(K + 1))      # (not the bad block, which is in the index but on no chain)
        assert node.getblockhash(K + 1) != bad_hash[::-1].hex()
        assert node.process.poll() is None


if __name__ == "__main__":
    DeferredBlockSyncTest().main()
