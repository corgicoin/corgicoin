#!/usr/bin/env python3
"""The original wallet file that a rewrite replaces is overwritten with zeros before it is deleted.

Encrypting a wallet rewrites wallet.dat and then deletes the original (wallet.dat.rewrite-orig), which at that point holds
the unencrypted keys. Deleting only unlinks it, so its blocks kept those keys. The rewrite now overwrites everything
after the first page (the one Berkeley DB reads to remove the file) with zeros and flushes it first. A regtest-only
fault, -testrewritefault=keeporig, leaves the overwritten file in place so that it can be read here; without it the
file is gone, as before (wallet_rewrite_safety.py checks that).
"""
import os
import struct

from test_framework import CorgiTestFramework, assert_equal

PASSPHRASE = "zero the original passphrase"


class RewriteOrigZeroedTest(CorgiTestFramework):
    num_nodes = 1

    def run_test(self):
        node = self.nodes[0]
        node.stop()
        node.start(["-testrewritefault=keeporig"])
        node.generate(3)
        addr = node.getnewaddress()
        key = node.dumpprivkey(addr)
        self.log("encrypting: the rewrite succeeds and the original is kept only because of the test hook")
        node.encryptwallet(PASSPHRASE)
        node.process.wait(timeout=60)
        wallet = os.path.join(node.datadir, "regtest", "wallet.dat")
        orig = wallet + ".rewrite-orig"
        assert os.path.exists(orig), "the original was not left by the hook"
        data = open(orig, "rb").read()
        page = struct.unpack("<I", data[20:24])[0]
        assert page >= 512 and len(data) > 2 * page, (page, len(data))
        self.log("the original is %d bytes with %d byte pages: everything after the first page must be zero" % (len(data), page))
        rest = data[page:]
        assert rest.count(0) == len(rest), "%d non-zero bytes left in the original" % (len(rest) - rest.count(0))
        self.log("the new wallet is intact: it unlocks and holds the same key")
        os.remove(orig)
        node.start()
        node.walletpassphrase(PASSPHRASE, 60)
        assert_equal(node.dumpprivkey(addr), key)
        assert "could not overwrite" not in open(node.debug_log, errors="replace").read()


if __name__ == "__main__":
    RewriteOrigZeroedTest().main()
