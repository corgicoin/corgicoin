#!/usr/bin/env python3
"""After encryptwallet no private key may be left readable in wallet.dat, not even in the unused parts of its pages: the file is
rewritten for that reason, and Berkeley DB fills new pages from recycled memory without clearing it."""
import os

from test_framework import CorgiTestFramework, assert_equal

B58 = "123456789ABCDEFGHJKLMNPQRSTUVWXYZabcdefghijkmnopqrstuvwxyz"


def wif_secret(wif):
    """The 32-byte secret in a WIF private key."""
    n = 0
    for c in wif:
        n = n * 58 + B58.index(c)
    return n.to_bytes((n.bit_length() + 7) // 8, "big")[1:33]


class EncryptSlackTest(CorgiTestFramework):
    num_nodes = 1

    def run_test(self):
        node = self.nodes[0]
        d = os.path.join(node.datadir, "regtest")
        wallet = os.path.join(d, "wallet.dat")
        for keys in (1, 100, 400):
            for _ in range(keys):
                node.getnewaddress()
            node.generate(1)
            dump = os.path.join(node.datadir, "dump%i.txt" % keys)
            node.dumpwallet(dump)
            with open(dump) as f:
                secrets = [wif_secret(line.split()[0]) for line in f if line.strip() and not line.startswith("#")]
            assert len(secrets) > keys
            node.encryptwallet("test passphrase")
            node.process.wait(timeout=60)
            with open(wallet, "rb") as f:
                data = f.read()
            left = sum(1 for s in secrets if s in data)
            self.log("%i keys, %i pages: %i secrets readable in wallet.dat" % (len(secrets), len(data) // 4096, left))
            assert_equal(left, 0)
            os.remove(wallet)           # an unencrypted wallet again for the next size
            node.start()


if __name__ == "__main__":
    EncryptSlackTest().main()
