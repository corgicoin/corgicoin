#!/usr/bin/env python3
"""What a pool asks of the node: long poll, reasons for a refused block, the aux work counters, one mempool entry."""
import struct
import threading
import time
from decimal import Decimal

from test_framework import CorgiTestFramework, assert_equal, assert_raises_rpc_error


class PoolFeaturesTest(CorgiTestFramework):
    num_nodes = 1
    extra_args = [["-paytxfee=0.001"]]                  # so that the wallet's transaction has a fee to report

    def long_poll(self, longpollid):
        """getblocktemplate with that id, on a thread of its own: returns (thread, list that gets the answer)."""
        answer = []
        t = threading.Thread(target=lambda: answer.append(self.nodes[0].getblocktemplate({"longpollid": longpollid})), daemon=True)
        t.start()
        return t, answer

    def run_test(self):
        node = self.nodes[0]
        node.generate(200)                          # merged mining starts at block 200

        self.log("long poll: waits while the template is current, answers when a block arrives")
        first = node.getblocktemplate()
        t, answer = self.long_poll(first["longpollid"])
        t.join(2)
        assert t.is_alive(), answer
        node.getblockcount()                        # a waiting call holds no lock
        node.generate(1)
        t.join(30)
        assert not t.is_alive()
        assert_equal(answer[0]["previousblockhash"], node.getbestblockhash())
        self.log("an id of an earlier block is answered at once, a malformed one refused")
        t, answer = self.long_poll(first["longpollid"])
        t.join(30)
        assert_equal(answer[0]["height"], 202)
        assert_raises_rpc_error(-8, "longpollid", node.getblocktemplate, {"longpollid": "x"})

        self.log("why a block is refused")
        tmpl = node.getblocktemplate()
        best = node.getblock(node.getbestblockhash())
        header = node.getblockheader(node.getbestblockhash(), False)
        raw = header + "%02x" % len(best["tx"]) + "".join(node.getrawtransaction(x) for x in best["tx"])
        assert_equal(node.submitblock(raw), "duplicate")
        block = bytearray.fromhex(raw)
        block[36] ^= 1                               # the merkle root, so also the hash
        reasons = []
        for nonce in range(64):                      # about every other nonce meets the regtest target
            block[76:80] = struct.pack("<I", nonce)
            reasons.append(node.submitblock(bytes(block).hex()))
            if reasons[-1] != "high-hash":
                break
        assert_equal(reasons[-1], "bad-txnmrklroot")
        assert_equal(tmpl["height"], node.getblockcount() + 1)

        self.log("stale merged-mining work is refused as unknown, and is counted")
        addr = node.getnewaddress()
        before = node.getmininginfo()["auxwork"]
        work = node.createauxblock(addr)
        assert_equal(node.createauxblock(addr)["hash"], work["hash"])
        node.generate(1)
        node.createauxblock(addr)                    # the tip moved: the old work is dropped
        assert_raises_rpc_error(-8, "block hash unknown", node.submitauxblock, work["hash"], "00")
        after = node.getmininginfo()["auxwork"]
        assert_equal([after[k] - before[k] for k in ("built", "reused", "submitted", "accepted", "stale")], [2, 1, 1, 0, 1])

        self.log("getmempoolentry")
        parent = node.sendtoaddress(node.getnewaddress(), 10)
        e = node.getmempoolentry(parent)
        assert e["size"] > 0 and e["fee"] > 0, e
        assert_equal(e["modifiedfee"], e["fee"])
        assert_equal((e["depends"], e["spentby"]), ([], []))
        assert abs(e["time"] - time.time()) < 600
        node.prioritisetransaction(parent, 0, 100000000)
        assert_equal(node.getmempoolentry(parent)["modifiedfee"], e["fee"] + Decimal(1))
        assert_raises_rpc_error(-5, "not in the memory pool", node.getmempoolentry, "00" * 32)
        assert_raises_rpc_error(-8, "64 hex", node.getmempoolentry, "zz")
        node.generate(1)
        assert_raises_rpc_error(-5, "not in the memory pool", node.getmempoolentry, parent)


if __name__ == "__main__":
    PoolFeaturesTest().main()
