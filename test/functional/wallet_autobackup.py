#!/usr/bin/env python3
"""-walletbackupdir writes a copy of an encrypted wallet after its passphrase or keys change, never over an earlier one, and
nothing for a wallet that is not encrypted. A copy put in place of wallet.dat opens with the passphrase of its time."""
import glob
import os
import shutil

from test_framework import CorgiTestFramework, assert_equal, assert_raises_rpc_error

FIRST, SECOND = "first passphrase", "second passphrase"


class AutoBackupTest(CorgiTestFramework):
    num_nodes = 2

    def run_test(self):
        node, other = self.nodes
        folder = os.path.join(node.datadir, "regtest", "copies")

        def copies(why="*"):
            return sorted(glob.glob(os.path.join(folder, "wallet-*-%s*.dat" % why)))

        node.stop()
        node.process.wait(timeout=60)
        node.start(["-walletbackupdir=copies"])

        self.log("an unencrypted wallet is never copied: its keys would be in clear text")
        node.importprivkey(other.dumpprivkey(other.getnewaddress()), "a")
        assert_equal(copies(), [])

        self.log("encrypting it writes the first copy, a new passphrase the second")
        node.encryptwallet(FIRST)
        node.process.wait(timeout=60)
        node.stop()
        assert_equal(len(copies("encrypted")), 1)
        node.start(["-walletbackupdir=copies"])
        node.walletpassphrasechange(FIRST, SECOND)
        assert_equal(len(copies("passphrase")), 1)

        self.log("and so does each new key")
        address = other.getnewaddress()
        node.walletpassphrase(SECOND, 600)
        node.importprivkey(other.dumpprivkey(address), "b")
        assert_equal(len(copies("import")), 1)
        other_address = other.getnewaddress()
        node.importprivkey(other.dumpprivkey(other_address), "c")
        assert_equal(len(copies("import")), 2)       # a second one in the same second has a name of its own
        node.importprivkey(other.dumpprivkey(other_address), "c")
        assert_equal(len(copies("import")), 2)       # already held: nothing changed
        if os.name != "nt":
            assert_equal([os.stat(p).st_mode & 0o077 for p in copies()], [0] * 4)

        self.log("and a new recovery phrase, a dump file's keys and an encrypted export's")
        before = len(copies("seed"))
        node.sethdseed()
        assert_equal(len(copies("seed")), before + 1)
        dump = os.path.join(node.datadir, "other.dump")
        export = os.path.join(node.datadir, "other.export")
        dumped = other.getnewaddress()
        other.dumpwallet(dump)
        imported = len(copies("import"))
        node.importwallet(dump)
        assert_equal(len(copies("import")), imported + 1)
        node.importwallet(dump)
        assert_equal(len(copies("import")), imported + 1)      # nothing new in it
        other.getnewaddress()
        other.keypoolrefill()
        other.exportwalletencrypted(export, "a passphrase for the export")
        node.importwalletencrypted(export, "a passphrase for the export")
        assert_equal(len(copies("import")), imported + 2)
        assert node.validateaddress(dumped)["ismine"]

        self.log("the newest copy, put in place of wallet.dat, has the keys and the passphrase")
        newest = max(copies("import"), key=lambda p: os.stat(p).st_mtime_ns)
        other.stop()
        other.process.wait(timeout=60)
        shutil.copyfile(newest, os.path.join(other.datadir, "regtest", "wallet.dat"))
        other.start()
        assert_raises_rpc_error(-14, None, other.walletpassphrase, FIRST, 60)
        other.walletpassphrase(SECOND, 60)
        assert other.validateaddress(other_address)["ismine"]
        assert other.validateaddress(address)["ismine"]


if __name__ == "__main__":
    AutoBackupTest().main()
