#!/usr/bin/env python3
"""corgicoin-wallet-migrate, killed part way, and run on wallets that an old release made.

  crash     the tool is killed at moments spread over its run. Each time wallet.dat is byte for byte as before, the new file is either
            absent or a whole wallet (the node shows the same balance, accounts and transactions on it), and the next run succeeds;
  fixtures  the v4.7.0.0 wallets of data/wallets (HD, HD and encrypted with plaintext keys left beside, encrypted with PBKDF2) are
            migrated as they are, never opened by this build first: every address is still the wallet's own and exports the key it
            exports from the wallet.dat, and no plaintext key record stays in an encrypted one.
  killed    a node is killed (SIGKILL) right after getnewaddress, its wallet flush off: the new key may be only in the log. The migration
            replays the log into its copy, and the new address is in the migrated wallet.
Skipped by a build without SQLite.
"""
import hashlib
import json
import os
import shutil
import sqlite3
import subprocess
import time

from test_framework import CorgiTestFramework, TestNode, assert_equal

DATA = os.path.join(os.path.dirname(os.path.abspath(__file__)), "data", "wallets")


def sha256_file(path):
    with open(path, "rb") as f:
        return hashlib.sha256(f.read()).hexdigest()


class MigrateCrashTest(CorgiTestFramework):
    num_nodes = 1

    def setup_nodes(self):
        self.tool = os.path.join(os.path.dirname(os.path.abspath(self.options.corgicoind)),
                                 "corgicoin-wallet-migrate" + (".exe" if os.name == "nt" else ""))
        if not os.path.exists(self.tool):
            self.skip_test("this build has no corgicoin-wallet-migrate, so no SQLite (-DUSE_SQLITE=ON)")
        super().setup_nodes()

    def command(self, datadir):
        return [self.tool, "-datadir=" + datadir, "-regtest"]

    def migrate(self, datadir):
        r = subprocess.run(self.command(datadir), stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, timeout=120)
        assert_equal(r.returncode, 0, r.stdout + r.stderr)

    @staticmethod
    def snapshot(node):
        txs = sorted((t.get("txid", ""), t["category"], str(t["amount"]), t["account"]) for t in node.listtransactions("*", 1000))
        return {"balance": node.getbalance(), "accounts": node.listaccounts(), "txs": txs}

    def crash(self):
        node = self.nodes[0]
        node.generate(101)
        node.sendtoaddress(node.getnewaddress("savings"), 10)
        node.generate(1)
        node.stop()                         # a wallet large enough that there is a run to interrupt
        node.extra_args = ["-keypool=1000"]
        node.start()
        node.keypoolrefill()
        before = self.snapshot(node)
        node.stop()
        node.extra_args = []
        d = os.path.join(node.datadir, "regtest")
        wallet, target = os.path.join(d, "wallet.dat"), os.path.join(d, "wallet.sqlite")
        sha = sha256_file(wallet)

        start = time.time()
        self.migrate(node.datadir)
        whole = time.time() - start
        os.remove(target)

        self.log("kill the tool at 16 moments of a run of %.2f s" % whole)
        absent = complete = left_scratch = 0
        for i in range(16):
            p = subprocess.Popen(self.command(node.datadir), stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            time.sleep(whole * (i + 0.5) / 16)
            p.kill()
            p.wait(timeout=30)
            assert_equal(sha256_file(wallet), sha, "wallet.dat changed (kill %d)" % i)
            stale = sum(n.startswith(".migrate-") for n in os.listdir(d))
            assert stale <= 1, "a run did not remove what the one before left"
            left_scratch += stale
            if os.path.exists(target):
                complete += 1
                node.extra_args = ["-wallet=wallet.sqlite"]
                node.start()
                assert_equal(self.snapshot(node), before)
                node.stop()
                node.extra_args = []
                os.remove(target)
            else:
                absent += 1
        self.log("%d kills left no new wallet, %d a whole one; %d left a scratch directory" % (absent, complete, left_scratch))

        assert left_scratch, "no killed run left a scratch directory: the check below proves nothing"
        self.log("after all that, a run still succeeds and the wallet on it is the same")
        self.migrate(node.datadir)
        assert_equal(sha256_file(wallet), sha)
        node.extra_args = ["-wallet=wallet.sqlite"]
        node.start()
        assert_equal(self.snapshot(node), before)
        node.stop()

        self.log("the next run removed what the killed ones made: no copy of the wallet in a scratch directory, no .tmp")
        left = sorted(n for n in os.listdir(d) if n.endswith(".tmp") or (os.path.isdir(os.path.join(d, n)) and n not in ("database", "chainstate")))
        assert_equal(left, [], "left behind in the data directory: %s" % left)

    def fixture(self, name):
        with open(os.path.join(DATA, name, "info.json")) as f:
            info = json.load(f)
        source = os.path.join(DATA, name, "wallet.dat")
        keys = {}
        for kind in ("dat", "sqlite"):
            node = TestNode(len(self.nodes), self.options.corgicoind, os.path.join(self.tmpdir, name + "-" + kind), None)
            d = os.path.join(node.datadir, "regtest")
            os.makedirs(d, exist_ok=True)
            shutil.copy(source, os.path.join(d, "wallet.dat"))
            if kind == "sqlite":
                self.migrate(node.datadir)
                assert_equal(sha256_file(os.path.join(d, "wallet.dat")), sha256_file(source))
                node.extra_args = ["-wallet=wallet.sqlite"]
            self.nodes.append(node)
            node.start()
            if info["passphrase"]:
                node.walletpassphrase(info["passphrase"], 600)
            for addr in info["addresses"]:
                assert node.validateaddress(addr)["ismine"], (kind, addr)
            keys[kind] = [node.dumpprivkey(a) for a in info["addresses"]]
            node.stop()
            if kind == "sqlite" and info["passphrase"]:
                con = sqlite3.connect(os.path.join(d, "wallet.sqlite"))
                assert_equal(con.execute("SELECT count(*) FROM wallet WHERE substr(key, 1, 4) = x'036b6579'").fetchone()[0], 0)
                con.close()
        assert_equal(keys["sqlite"], keys["dat"])

    def killed(self):
        node = TestNode(len(self.nodes), self.options.corgicoind, os.path.join(self.tmpdir, "killed"), ["-flushwallet=0"])
        self.nodes.append(node)
        node.start()
        node.stop()                         # a wallet.dat that a node closed cleanly once
        node.start()
        old = node.getnewaddress("before")
        new = node.getnewaddress("just made")
        key = node.dumpprivkey(new)
        node.kill()                         # SIGKILL: no flush, no checkpoint, no LSN reset
        d = os.path.join(node.datadir, "regtest")
        sha = sha256_file(os.path.join(d, "wallet.dat"))
        self.migrate(node.datadir)
        assert_equal(sha256_file(os.path.join(d, "wallet.dat")), sha, "wallet.dat changed")
        assert not any(n.startswith(".migrate-") for n in os.listdir(d)), "the scratch directory was left"
        node.extra_args = ["-wallet=wallet.sqlite"]
        node.start()
        for addr in (old, new):
            assert node.validateaddress(addr)["ismine"], addr
        assert_equal(node.dumpprivkey(new), key)
        assert_equal(node.getaccount(new), "just made")
        node.stop()

    def run_test(self):
        self.crash()
        self.log("a node killed right after getnewaddress: the migration recovers the new key from the log")
        self.killed()
        for name in ("v47-hd", "v47-hd-encrypted", "v47-encrypted"):
            self.log("fixture %s, migrated as the old release left it" % name)
            self.fixture(name)


if __name__ == "__main__":
    MigrateCrashTest().main()
