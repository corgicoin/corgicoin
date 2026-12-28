#!/usr/bin/env python3
"""sethdseed says when it takes the place of the wallet's seed, and a copy of the wallet as it was is kept first.

A second sethdseed (with a phrase, or without one for a fresh phrase) swapped the seed with nothing to show for it: gethdseed
then shows the new phrase only, and the addresses made from the old one cannot be restored from it. With -walletbackupdir a
copy of the wallet is now written before the seed goes, and the result names the old seed. The same phrase again (it is how a
restore is finished) changes nothing, so it names nothing and writes no copy.
"""
import glob
import os

from test_framework import CorgiTestFramework, assert_equal

PASSPHRASE = "a passphrase for the test wallet"


class SetHdSeedReplacedTest(CorgiTestFramework):
    num_nodes = 1
    extra_args = [["-walletbackupdir=copies"]]

    def run_test(self):
        node = self.nodes[0]
        folder = os.path.join(node.datadir, "regtest", "copies")

        def replaced():
            return sorted(glob.glob(os.path.join(folder, "wallet-*-replaced*.dat")))

        node.encryptwallet(PASSPHRASE)
        node.process.wait(timeout=60)
        node.stop()
        node.start()
        node.walletpassphrase(PASSPHRASE, 600)

        self.log("a first phrase")
        first = node.sethdseed()
        assert_equal(node.gethdseed(True)["mnemonic"], first["mnemonic"])
        before = len(replaced())

        self.log("another one replaces it: the result names the old seed, and the wallet as it was is copied")
        second = node.sethdseed()
        assert second["mnemonic"] != first["mnemonic"]
        assert_equal(second["replaced_hdseedid"], first["hdseedid"])
        assert_equal(len(replaced()), before + 1)

        self.log("the same phrase again replaces nothing")
        again = node.sethdseed(second["mnemonic"], False)
        assert "replaced_hdseedid" not in again, again
        assert_equal(again["hdseedid"], second["hdseedid"])
        assert_equal(len(replaced()), before + 1)


if __name__ == "__main__":
    SetHdSeedReplacedTest().main()
