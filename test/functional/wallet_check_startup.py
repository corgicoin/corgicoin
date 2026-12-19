#!/usr/bin/env python3
"""-checkwallet: the wallet's keys are checked at start-up and the result is logged; without it nothing is checked."""
from test_framework import CorgiTestFramework, assert_equal


class CheckWalletTest(CorgiTestFramework):
    num_nodes = 1

    def log_text(self):
        with open(self.nodes[0].debug_log, errors="replace") as f:
            return f.read()

    def run_test(self):
        node = self.nodes[0]
        node.generate(5)
        assert "-checkwallet:" not in self.log_text()
        checked = node.verifywallet()
        assert_equal(checked["ok"], True)

        self.log("with -checkwallet the start reports what verifywallet reports")
        node.stop()
        node.start(extra_args=["-checkwallet"])
        assert "-checkwallet: %d keys and %d HD keys checked, 0 problems" % (checked["keys_checked"], checked["hd_keys_checked"]) in self.log_text()
        assert_equal(node.getblockcount(), 5)

        self.log("an encrypted wallet starts locked: -checkwallet says to run verifywallet after unlocking, and does not warn")
        node.encryptwallet("check passphrase")
        node.process.wait(timeout=60)
        log_before = len(self.log_text())
        node.start(extra_args=["-checkwallet"])
        new_log = self.log_text()[log_before:]
        assert "-checkwallet: wallet is encrypted: run verifywallet after walletpassphrase" in new_log
        assert "The wallet check found problems" not in new_log
        assert "the check could not be run" not in new_log
        node.walletpassphrase("check passphrase", 60)
        assert_equal(node.verifywallet()["ok"], True)


if __name__ == "__main__":
    CheckWalletTest().main()
