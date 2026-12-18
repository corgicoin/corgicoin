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


if __name__ == "__main__":
    CheckWalletTest().main()
