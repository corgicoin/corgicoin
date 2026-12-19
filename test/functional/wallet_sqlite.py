#!/usr/bin/env python3
"""SQLite wallets (-wallet=wallet.sqlite) and the migration from a wallet.dat (corgicoin-wallet-migrate).

A node runs on a SQLite wallet like on a wallet.dat: sends, accounts, restarts, backupwallet, encryption (after which no unencrypted key may be left in
the file or in its log). Then a wallet.dat that a node has used and encrypted is migrated: the new file holds the same wallet (balance, accounts, every
transaction, the keys), and wallet.dat is not touched. The tool refuses a running node and an unclean wallet.dat, and leaves a private file and
nothing else behind. Skipped by a build without SQLite (-DUSE_SQLITE=ON, which also builds the tool).
"""
import hashlib
import os
import sqlite3
import stat
import subprocess
import threading
import time

from test_framework import CorgiTestFramework, assert_equal, assert_raises_rpc_error

B58 = "123456789ABCDEFGHJKLMNPQRSTUVWXYZabcdefghijkmnopqrstuvwxyz"


def secret_of_wif(wif):
    """The 32 bytes of the private key in a wallet import format string."""
    n = 0
    for c in wif:
        n = n * 58 + B58.index(c)
    raw = n.to_bytes((n.bit_length() + 7) // 8, "big")
    return raw[1:33]


def sha256_file(path):
    with open(path, "rb") as f:
        return hashlib.sha256(f.read()).hexdigest()


class WalletSqliteTest(CorgiTestFramework):
    num_nodes = 2

    def setup_nodes(self):
        # (the tool is built where the daemon is, and only with SQLite)
        self.tool = os.path.join(os.path.dirname(os.path.abspath(self.options.corgicoind)),
                                 "corgicoin-wallet-migrate" + (".exe" if os.name == "nt" else ""))
        if not os.path.exists(self.tool):
            self.skip_test("this build has no corgicoin-wallet-migrate, so no SQLite (-DUSE_SQLITE=ON)")
        self.extra_args = [["-wallet=wallet.sqlite"], []]
        super().setup_nodes()

    def run_tool(self, node, *extra):
        return subprocess.run([self.tool, "-datadir=" + node.datadir, "-regtest"] + list(extra),
                              stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, timeout=120)

    def start_refused(self, node, *extra):
        """corgicoind with these options on node's data directory: its output, which must be a refusal to start."""
        r = subprocess.run([self.options.corgicoind, "-datadir=" + node.datadir, "-regtest", "-server",
                            "-port=%d" % node.p2p_port, "-rpcport=%d" % node.rpc_port, "-printtoconsole=0"] + list(extra),
                           stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, timeout=60)
        return r.stdout + r.stderr

    @staticmethod
    def regtest_dir(node):
        return os.path.join(node.datadir, "regtest")

    def activity(self, node):
        """Mine, pay an address of an account, move between accounts: what a wallet is used for."""
        node.generate(101)
        addr = node.getnewaddress("savings")
        node.sendtoaddress(addr, 10)
        node.generate(1)
        node.move("", "ops", 3)
        node.move("ops", "savings", 1)
        node.sendtoaddress(node.getnewaddress("ops"), 2)
        node.generate(1)
        return addr

    def snapshot(self, node):
        txs = sorted((t.get("txid", ""), t["category"], str(t["amount"]), t["account"]) for t in node.listtransactions("*", 1000))
        return {"balance": node.getbalance(), "accounts": node.listaccounts(), "txs": txs,
                "savings": sorted(node.getaddressesbyaccount("savings"))}

    def run_test(self):
        sq, bdb = self.nodes

        self.log("a node on -wallet=wallet.sqlite: the wallet is that file, not a wallet.dat")
        d = self.regtest_dir(sq)
        assert os.path.exists(os.path.join(d, "wallet.sqlite"))
        assert not os.path.exists(os.path.join(d, "wallet.dat"))
        addr = self.activity(sq)
        before = self.snapshot(sq)
        assert before["balance"] > 0 and len(before["txs"]) > 5

        self.log("it is all still there after a restart")
        sq.stop()
        sq.start()
        assert_equal(self.snapshot(sq), before)

        self.log("backupwallet makes one file that is a wallet of its own")
        backup = os.path.join(sq.datadir, "backup")
        os.makedirs(backup)
        sq.backupwallet(backup)
        assert_equal(sorted(os.listdir(backup)), ["wallet.sqlite"])
        con = sqlite3.connect(os.path.join(backup, "wallet.sqlite"))
        assert con.execute("SELECT count(*) FROM wallet").fetchone()[0] > 10
        con.close()
        backup_file = os.path.join(backup, "backup2.sqlite")
        sq.backupwallet(backup_file)
        assert os.path.getsize(backup_file) > 0

        self.log("backupwallet onto the wallet itself is refused")
        assert_raises_rpc_error(-4, None, sq.backupwallet, d)
        assert_raises_rpc_error(-4, None, sq.backupwallet, os.path.join(d, "wallet.sqlite"))
        assert_equal(self.snapshot(sq), before)

        self.log("encryptwallet leaves no unencrypted key in the file or in its log, even with a reader holding the log")
        key = sq.dumpprivkey(addr)
        secret = secret_of_wif(key)
        assert_equal(len(secret), 32)
        # a reader with a transaction open keeps the checkpoint from finishing, until it lets go
        reader = sqlite3.connect(os.path.join(d, "wallet.sqlite"), check_same_thread=False)
        reader.execute("BEGIN")
        reader.execute("SELECT count(*) FROM wallet").fetchone()

        def let_go():
            time.sleep(4)
            reader.rollback()
            reader.close()
        holder = threading.Thread(target=let_go)
        holder.start()
        sq.encryptwallet("a passphrase")
        sq.process.wait(timeout=90)
        holder.join()
        assert not os.path.exists(os.path.join(d, "wallet.sqlite-wal")) or os.path.getsize(os.path.join(d, "wallet.sqlite-wal")) == 0
        for name in os.listdir(d):
            if name.startswith("wallet.sqlite"):
                with open(os.path.join(d, name), "rb") as f:
                    assert secret not in f.read(), "the private key is still in %s" % name
        con = sqlite3.connect(os.path.join(d, "wallet.sqlite"))
        assert_equal(con.execute("SELECT count(*) FROM wallet WHERE substr(key, 1, 4) = x'036b6579'").fetchone()[0], 0)
        assert con.execute("SELECT count(*) FROM wallet WHERE substr(key, 1, 5) = x'04636b6579'").fetchone()[0] > 0
        con.close()
        sq.start()
        assert_raises_rpc_error(-13, None, sq.dumpprivkey, addr)
        sq.walletpassphrase("a passphrase", 60)
        assert_equal(sq.dumpprivkey(addr), key)
        assert_equal(self.snapshot(sq), before)

        self.log("migrate a wallet.dat that a node has used and encrypted")
        d = self.regtest_dir(bdb)
        addr = self.activity(bdb)
        key = bdb.dumpprivkey(addr)
        bdb.encryptwallet("another passphrase")
        bdb.process.wait(timeout=60)
        bdb.start()
        bdb.walletpassphrase("another passphrase", 60)
        before = self.snapshot(bdb)

        self.log("a running node: the tool refuses, and changes nothing")
        r = self.run_tool(bdb)
        assert r.returncode != 0 and "is in use" in r.stderr, r.stdout + r.stderr
        assert not os.path.exists(os.path.join(d, "wallet.sqlite"))

        bdb.stop()
        sha = sha256_file(os.path.join(d, "wallet.dat"))
        listing = sorted(os.listdir(d))

        self.log("a wallet.dat with a log sequence number in a log file that is not there (a node that did not stop cleanly, its log gone): refused")
        with open(os.path.join(d, "wallet.dat"), "rb") as f:
            original = f.read()
        assert_equal(original[:4], b"\0" * 4, "a stopped node resets the LSN of wallet.dat to log file 0")
        with open(os.path.join(d, "wallet.dat"), "r+b") as f:
            f.write(b"\xff\xff\0\0\x10\0\0\0")       # log file 65535 (little-endian, as the node wrote the file): never there
        r = self.run_tool(bdb)
        assert r.returncode != 0 and "did not stop cleanly" in r.stderr, r.stdout + r.stderr
        assert not os.path.exists(os.path.join(d, "wallet.sqlite"))
        with open(os.path.join(d, "wallet.dat"), "r+b") as f:
            f.write(original[:8])
        assert_equal(sha256_file(os.path.join(d, "wallet.dat")), sha)

        self.log("the same on a page after the first: every page's LSN is read")
        page_size = int.from_bytes(original[20:24], "little")
        assert len(original) >= 2 * page_size, len(original)
        with open(os.path.join(d, "wallet.dat"), "r+b") as f:
            f.seek(page_size)
            f.write(b"\xff\xff\0\0\x10\0\0\0")
        r = self.run_tool(bdb)
        assert r.returncode != 0 and "did not stop cleanly" in r.stderr, r.stdout + r.stderr
        assert not os.path.exists(os.path.join(d, "wallet.sqlite"))
        with open(os.path.join(d, "wallet.dat"), "r+b") as f:
            f.seek(page_size)
            f.write(original[page_size:page_size + 8])
        assert_equal(sha256_file(os.path.join(d, "wallet.dat")), sha)

        self.log("-wallet and -migrateto are names of wallet files, not of the other files of the directory")
        r = self.run_tool(bdb, "-wallet=blkindex.dat")
        assert r.returncode != 0 and "names of files" in r.stderr, r.stdout + r.stderr
        r = self.run_tool(bdb, "-migrateto=debug.log")
        assert r.returncode != 0 and "names of files" in r.stderr, r.stdout + r.stderr

        r = self.run_tool(bdb)
        assert_equal(r.returncode, 0, r.stdout + r.stderr)
        assert "wallet.sqlite" in r.stdout, r.stdout

        self.log("wallet.dat is as it was, and the new file is the only change in the directory: no scratch directory, no .tmp")
        assert_equal(sha256_file(os.path.join(d, "wallet.dat")), sha)
        assert_equal(sorted(os.listdir(d)), sorted(listing + ["wallet.sqlite"]))

        self.log("the new file is private, and one file (no log beside it)")
        if os.name != "nt":
            mode = stat.S_IMODE(os.stat(os.path.join(d, "wallet.sqlite")).st_mode)
            assert_equal(mode & 0o077, 0, "wallet.sqlite has mode %o" % mode)

        self.log("an existing wallet.sqlite is never overwritten")
        r = self.run_tool(bdb)
        assert r.returncode != 0
        assert "exists already" in r.stderr, r.stderr

        self.log("with wallet.sqlite beside wallet.dat, a node without -wallet does not open the stale wallet.dat")
        assert "wallet.sqlite exists" in self.start_refused(bdb)

        self.log("-wallet=blkindex.dat is refused")
        assert "not a wallet" in self.start_refused(bdb, "-wallet=blkindex.dat")

        self.log("a node on the new file: the same wallet, still encrypted")
        bdb.extra_args = ["-wallet=wallet.sqlite"]
        bdb.start()
        assert_raises_rpc_error(-13, None, bdb.dumpprivkey, addr)
        bdb.walletpassphrase("another passphrase", 60)
        assert_equal(bdb.dumpprivkey(addr), key)
        assert_equal(self.snapshot(bdb), before)

        self.log("-wallet takes a file name, not a path")
        bdb.stop()
        bdb.extra_args = ["-wallet=../wallet.sqlite"]
        bad = subprocess.run([self.options.corgicoind, "-datadir=" + bdb.datadir, "-regtest", "-wallet=../wallet.sqlite", "-server",
                              "-port=%d" % bdb.p2p_port, "-rpcport=%d" % bdb.rpc_port, "-printtoconsole=0"],
                             stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, timeout=60)
        assert "not a file name" in bad.stdout + bad.stderr, (bad.stdout + bad.stderr)[-500:]


if __name__ == "__main__":
    WalletSqliteTest().main()
