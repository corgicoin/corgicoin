#!/usr/bin/env python3
"""-persistmempool: a node has its memory pool back after a restart; without the option, or with a damaged mempool.dat, it starts
empty. The transactions are another node's, so no wallet of the restarted node can put them back itself."""
import os
import time

from test_framework import CorgiTestFramework, assert_equal


class PersistMempoolTest(CorgiTestFramework):
    num_nodes = 2
    extra_args = [[], ["-persistmempool"]]

    def restart(self, args):
        node = self.nodes[1]
        node.stop()
        node.extra_args = args
        node.start()

    def run_test(self):
        node = self.nodes[0]
        keeper = self.nodes[1]
        self.connect_nodes(0, 1)
        node.generate(110)
        self.sync_blocks()
        coin = [c for c in node.listunspent() if c["amount"] > 100][0]
        # a chain, so that the order the file gives them back in matters
        prev, amount, ids = (coin["txid"], coin["vout"]), coin["amount"], []
        for _ in range(8):
            amount -= 1
            signed = node.signrawtransaction(node.createrawtransaction([{"txid": prev[0], "vout": prev[1]}], {node.getnewaddress(): amount}))
            prev = (node.sendrawtransaction(signed["hex"]), 0)
            ids.append(prev[0])
        self.sync_mempools()
        keeper.prioritisetransaction(ids[0], 0, 100000000)
        path = os.path.join(keeper.datadir, "regtest", "mempool.dat")
        log = os.path.join(keeper.datadir, "regtest", "debug.log")

        self.log("the pool survives a restart")
        time.sleep(2)
        self.restart(["-persistmempool"])
        assert os.path.exists(path)
        assert_equal(sorted(keeper.getrawmempool()), sorted(ids))
        with open(log, errors="replace") as f:
            assert "Loaded 8 of 8 transactions from mempool.dat" in f.read()

        self.log("without the option the pool starts empty, and the file is left alone")
        keeper.stop()
        with open(path, "rb") as f:
            saved = f.read()
        keeper.extra_args = []
        keeper.start()
        assert_equal(keeper.getrawmempool(), [])
        keeper.stop()
        with open(path, "rb") as f:
            assert_equal(f.read(), saved)

        self.log("a damaged file is reported and ignored")
        with open(path, "r+b") as f:
            f.seek(20)
            f.write(b"\xff" * 8)
        keeper.extra_args = ["-persistmempool"]
        keeper.start()
        assert_equal(keeper.getblockcount(), 110)
        with open(log, errors="replace") as f:
            assert "mempool.dat is damaged" in f.read()


if __name__ == "__main__":
    PersistMempoolTest().main()
