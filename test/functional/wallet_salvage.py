#!/usr/bin/env python3
"""-salvagewallet: the keys of wallet.dat are recovered into a new file, transactions are found again by the rescan, the old file is
kept; a file from which no key can be read is left exactly as it was."""
import glob
import hashlib
import os
import shutil
import subprocess

from test_framework import CorgiTestFramework, JSONRPCException, assert_equal, assert_raises_rpc_error


def digest(path):
    with open(path, "rb") as f:
        return hashlib.sha256(f.read()).hexdigest()


class SalvageTest(CorgiTestFramework):
    num_nodes = 1

    def run_test(self):
        node = self.nodes[0]
        node.generate(110)
        addr = node.getnewaddress("savings")
        node.sendtoaddress(addr, 25)
        node.generate(1)
        balance, key = node.getbalance(), node.dumpprivkey(addr)
        d = os.path.join(node.datadir, "regtest")
        wallet = os.path.join(d, "wallet.dat")

        self.log("salvage: the same keys, names and balance, and the old file kept")
        node.stop()
        node.start(extra_args=["-salvagewallet"])
        assert_equal(node.getbalance(), balance)
        assert_equal(node.dumpprivkey(addr), key)
        assert_equal(node.getaccount(addr), "savings")
        assert_equal(len(glob.glob(wallet + ".*.bak")), 1)
        node.stop()
        node.start()
        assert_equal(node.getbalance(), balance)
        for _ in range(3):              # salvaging a salvaged wallet, again and again, stays loadable
            node.stop()
            node.start(extra_args=["-salvagewallet"])
            assert_equal(node.getbalance(), balance)

        self.log("a partly damaged wallet: pages wiped one at a time. It never crashes, and what is left is recovered")
        node.stop()
        node.start()
        addrs = [node.getnewaddress() for _ in range(30)]
        keys = {a: node.dumpprivkey(a) for a in addrs}
        node.stop()
        shutil.copytree(d, d + ".whole")
        pages = os.path.getsize(wallet) // 4096
        started = 0
        for page in range(1, pages, 4):
            shutil.rmtree(d)
            shutil.copytree(d + ".whole", d)
            with open(wallet, "r+b") as f:
                f.seek(page * 4096)
                f.write(bytes(4096))
            node.start(extra_args=["-salvagewallet"])
            kept = 0
            for a, k in keys.items():
                try:
                    kept += node.dumpprivkey(a) == k
                except JSONRPCException:
                    pass
            assert kept >= 15, "page %d: only %d of %d keys" % (page, kept, len(keys))
            started += 1
            node.stop()
        assert started >= 3, pages
        shutil.rmtree(d)
        shutil.copytree(d + ".whole", d)
        node.start()

        self.log("an encrypted wallet: the encrypted keys come back and no plain one")
        node.encryptwallet("salvage passphrase")
        node.process.wait(timeout=60)
        node.start(extra_args=["-salvagewallet"])
        assert_equal(node.getbalance(), balance)
        assert_raises_rpc_error(-13, None, node.dumpprivkey, addr)
        node.walletpassphrase("salvage passphrase", 60)
        assert_equal(node.dumpprivkey(addr), key)

        self.log("nothing to read: the start fails and the file is as it was")
        node.stop()
        with open(wallet, "wb") as f:
            f.write(os.urandom(65536))
        sha = digest(wallet)
        r = subprocess.run([os.path.abspath(self.options.corgicoind), "-datadir=" + node.datadir, "-regtest", "-salvagewallet",
                            "-listen=0", "-port=%d" % node.p2p_port, "-rpcport=%d" % node.rpc_port],
                           stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=120)
        assert r.returncode != 0, r
        assert b"EXCEPTION" not in r.stderr, r       # it says why, it does not crash
        assert_equal(digest(wallet), sha)


if __name__ == "__main__":
    SalvageTest().main()
