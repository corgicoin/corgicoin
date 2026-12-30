#!/usr/bin/env python3
"""A block or transaction hash given to an RPC call is 64 hex characters, or the call is refused.

uint256::SetHex stops at the first character that is not hex, and drops digits beyond 64 from the left. getblock,
getblockheader, getrawtransaction, gettransaction, listsinceblock and bumpfee used it on the argument as it came, so
six junk characters in front of a real hash gave the block of the real hash, and a string that began with a non-hex
character was the hash 0: "block not found" for a mistake in the argument. They now refuse it, as the calls that take
an outpoint already did.
"""
from test_framework import CorgiTestFramework, JSONRPCException, assert_equal


class HashArgumentsTest(CorgiTestFramework):
    num_nodes = 1

    def refused(self, fn, *args):
        try:
            fn(*args)
        except JSONRPCException as e:
            return e
        raise AssertionError("accepted: %r" % (args,))

    def run_test(self):
        node = self.nodes[0]
        node.generate(110)
        bhash = node.getblockhash(1)
        txid = node.getblock(bhash)["tx"][0]
        node.sendtoaddress(node.getnewaddress(), 1)
        wtxid = node.getrawmempool()[0]

        bad = {"empty": "", "63 characters": bhash[1:], "65 characters": bhash + "0", "junk in front": "abcdef" + bhash,
               "junk behind": bhash + "zz", "not hex": "zz" * 32, "spaces": " " + bhash}

        self.log("a good hash is taken by every call")
        assert_equal(node.getblock(bhash)["hash"], bhash)
        assert_equal(node.getblockheader(bhash)["hash"], bhash)
        assert node.getrawtransaction(txid)
        assert_equal(node.gettransaction(wtxid)["txid"], wtxid)
        node.listsinceblock(bhash)

        for label, h in sorted(bad.items()):
            self.log("a hash that is '%s' is refused" % label)
            for name, args in (("getblock", (h,)), ("getblockheader", (h,)), ("getrawtransaction", (h,)),
                               ("gettransaction", (h,)), ("listsinceblock", (h,)), ("bumpfee", (h,))):
                e = self.refused(getattr(node, name), *args)
                assert_equal(e.code, -8)

        self.log("a block that is not there is still 'not found', not a bad argument")
        e = self.refused(node.getblock, "00" * 32)
        assert_equal(e.code, -5)


if __name__ == "__main__":
    HashArgumentsTest().main()
