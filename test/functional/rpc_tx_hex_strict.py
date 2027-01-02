#!/usr/bin/env python3
"""A transaction given to decoderawtransaction, signrawtransaction, testmempoolaccept and sendrawtransaction is all hex, or it is refused.

The four read the argument with ParseHex, which goes as far as the string is hex and stops: "<transaction>zz" was the transaction,
an odd last digit was dropped, and "" was an empty one. A transaction pasted with something after it was sent as if it had been clean.
The other calls that take hex data (decodetx, submitblock, importpubkey...) already refuse it.
"""
from test_framework import CorgiTestFramework, JSONRPCException, assert_equal


class TxHexStrictTest(CorgiTestFramework):
    num_nodes = 1

    def refused(self, fn, *args):
        try:
            fn(*args)
        except JSONRPCException as e:
            return e
        raise AssertionError("accepted: %r" % (args[0][:20] if args and isinstance(args[0], str) else args,))

    def run_test(self):
        node = self.nodes[0]
        node.generate(110)
        coin = node.listunspent()[0]
        signed = node.signrawtransaction(node.createrawtransaction([{"txid": coin["txid"], "vout": coin["vout"]}],
                                                                   {node.getnewaddress(): coin["amount"] - 1}))["hex"]
        txid = node.decoderawtransaction(signed)["txid"]

        bad = {"text after it": signed + "zz", "an odd last digit": signed + "0", "the last digit cut off": signed[:-1],
               "a space in front": " " + signed, "a space behind": signed + " ", "empty": "", "not hex": "xyz" * 20}

        self.log("a clean transaction is taken by all four")
        assert_equal(node.decoderawtransaction(signed)["txid"], txid)
        assert node.signrawtransaction(signed)["hex"]
        assert_equal(node.testmempoolaccept([signed])[0]["allowed"], True)

        for label, h in sorted(bad.items()):
            self.log("a transaction with %s is refused" % label)
            for fn, args in ((node.decoderawtransaction, (h,)), (node.signrawtransaction, (h,)),
                             (node.testmempoolaccept, ([h],)), (node.sendrawtransaction, (h,))):
                e = self.refused(fn, *args)
                assert_equal(e.code, -22)

        self.log("none of it got the transaction into the pool")
        assert_equal(node.getrawmempool(), [])

        self.log("the clean one is still sent")
        assert_equal(node.sendrawtransaction(signed), txid)
        assert_equal(node.getrawmempool(), [txid])


if __name__ == "__main__":
    TxHexStrictTest().main()
