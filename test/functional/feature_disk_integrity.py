#!/usr/bin/env python3
"""A byte of an old transaction changed on disk: the node notices when it reads it, and blames neither a peer nor the chain.

The damaged transaction is not handed out, cannot be spent, and its block is not served as it is. A block from a peer that
spends it is not connected; with the file repaired the node follows that chain, so nothing was marked invalid.
"""
import os
from decimal import Decimal

from test_framework import AssertionFailed, CorgiTestFramework, assert_equal, assert_raises_rpc_error, wait_until


class DiskIntegrityTest(CorgiTestFramework):
    num_nodes = 2
    extra_args = [["-checkblocks=1"], []]       # the start-up check would otherwise find the damage and move the tip back

    def patch(self, path, at, byte):
        with open(path, "r+b") as f:
            f.seek(at)
            f.write(byte)

    def run_test(self):
        node, other = self.nodes
        self.connect_nodes(0, 1)
        node.generate(130)
        self.sync_blocks()
        block_hash = node.getblockhash(5)
        txid = node.getblock(block_hash)["tx"][0]
        raw = bytes.fromhex(node.getrawtransaction(txid))
        spend = node.signrawtransaction(node.createrawtransaction([{"txid": txid, "vout": 0}], {other.getnewaddress(): Decimal(100)}))
        assert spend["complete"]

        node.stop()
        path = os.path.join(node.datadir, "regtest", "blk0001.dat")
        with open(path, "rb") as f:
            data = f.read()
        at = data.index(raw) + len(raw) - 5           # the last byte of the output script, before the lock time
        self.patch(path, at, bytes([data[at] ^ 0x01]))
        node.start()

        self.log("the damaged transaction is not handed out, spent or served")
        assert_equal(node.getblockcount(), 130)
        assert_raises_rpc_error(None, None, node.getrawtransaction, txid)
        assert_raises_rpc_error(None, None, node.getblock, block_hash)
        assert_raises_rpc_error(None, None, node.sendrawtransaction, spend["hex"])
        assert_equal(node.getrawmempool(), [])

        self.log("a block that spends it, mined by a sound node, is not connected here")
        other.sendrawtransaction(spend["hex"])
        other.generate(1)
        self.connect_nodes(0, 1)
        other.generate(1)
        assert_equal(other.getblockcount(), 132)
        log = os.path.join(node.datadir, "regtest", "debug.log")

        def noticed():
            with open(log, errors="replace") as f:
                return "on disk is damaged" in f.read()
        wait_until(noticed, what="the node to read the damaged transaction while connecting")
        assert node.getblockcount() < 132

        self.log("with the byte put back the node follows: nothing was marked invalid")
        node.stop()
        self.patch(path, at, bytes([data[at]]))
        node.start()
        self.connect_nodes(0, 1)
        other.generate(1)
        self.sync_blocks()
        assert_equal(node.getbestblockhash(), other.getbestblockhash())

        self.log("damage in a recent block is found by the start-up check, which names the block and tries to move back past it")
        height = node.getblockcount()
        tip = node.getblock(node.getbestblockhash())["tx"][0]
        tip_raw = bytes.fromhex(node.getrawtransaction(tip))
        node.stop()
        with open(path, "rb") as f:
            data = f.read()
        last = data.index(tip_raw) + len(tip_raw) - 5
        self.patch(path, last, bytes([data[last] ^ 0x01]))
        try:
            node.start(["-checkblocks=6"])
        except AssertionFailed as e:
            assert "exited during startup" in str(e), str(e)
        else:
            raise AssertionFailed("the node started on a damaged tip block")
        with open(log, errors="replace") as f:
            text = f.read()
        text = text[text.rfind("Verifying last"):]
        assert "found bad block at %d" % height in text, text[:600]
        assert "cannot move the best chain back" in text, text[-600:]
        self.patch(path, last, bytes([data[last]]))
        node.start()
        assert_equal(node.getblockcount(), height)


if __name__ == "__main__":
    DiskIntegrityTest().main()
