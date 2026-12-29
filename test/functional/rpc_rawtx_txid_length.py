#!/usr/bin/env python3
"""createrawtransaction and signrawtransaction take a txid of exactly 64 hex characters.

Both checked only that the string was hex of even length, so "00", or a txid with a character cut off at each end, was
read as far as it went and the transaction spent some other outpoint that does not exist: the mistake showed up later as
a missing input, or not at all. gettxout, lockunspent and the other outpoint arguments already check the length.
"""
from test_framework import CorgiTestFramework, JSONRPCException, assert_equal


class RawTxTxidLengthTest(CorgiTestFramework):
    num_nodes = 1

    def refused(self, fn, *args):
        try:
            fn(*args)
        except JSONRPCException as e:
            return e
        raise AssertionError("accepted: %r" % (args,))

    def run_test(self):
        node = self.nodes[0]
        node.generate(2)
        txid = node.getblock(node.getblockhash(1))["tx"][0]
        dest = node.getnewaddress()

        self.log("createrawtransaction: a txid of 64 hex characters is taken")
        assert node.createrawtransaction([{"txid": txid, "vout": 0}], {dest: 1})

        for label, bad in (("empty", ""), ("one byte", "00"), ("62 characters", txid[2:]), ("66 characters", txid + "00"),
                           ("63 characters", txid[1:]), ("not hex", "zz" * 32)):
            self.log("createrawtransaction: a txid that is %s is refused" % label)
            e = self.refused(node.createrawtransaction, [{"txid": bad, "vout": 0}], {dest: 1})
            assert_equal(e.code, -8)

        self.log("signrawtransaction: the same for the txid of a previous output")
        raw = node.createrawtransaction([{"txid": txid, "vout": 0}], {dest: 1})
        script = "76a914" + "00" * 20 + "88ac"
        for label, bad in (("one byte", "00"), ("62 characters", txid[2:]), ("66 characters", txid + "00")):
            e = self.refused(node.signrawtransaction, raw, [{"txid": bad, "vout": 0, "scriptPubKey": script}])
            assert_equal(e.code, -22)
        try:
            node.signrawtransaction(raw, [{"txid": txid, "vout": 0, "scriptPubKey": script}])
        except JSONRPCException as e:
            assert "txid" not in str(e), "a 64 character txid was refused: %s" % e   # (it may fail for another reason: the script is made up)


if __name__ == "__main__":
    RawTxTxidLengthTest().main()
