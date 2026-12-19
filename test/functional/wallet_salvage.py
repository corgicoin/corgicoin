#!/usr/bin/env python3
"""-salvagewallet: the keys of wallet.dat are recovered into a new file, transactions are found again by the rescan, the old file is
kept; a file from which no key can be read is left exactly as it was."""
import glob
import hashlib
import os
import shutil
import struct
import subprocess

from test_framework import AssertionFailed, CorgiTestFramework, JSONRPCException, assert_equal, assert_raises_rpc_error

PAGE = 4096


def digest(path):
    with open(path, "rb") as f:
        return hashlib.sha256(f.read()).hexdigest()


def key_record(pubkey_hex):
    """The start of the key of a plaintext "key" record: the type as a serialized string, then the public key."""
    pub = bytes.fromhex(pubkey_hex)
    return b"\x03key" + bytes([len(pub)]) + pub


B58 = "123456789ABCDEFGHJKLMNPQRSTUVWXYZabcdefghijkmnopqrstuvwxyz"


def wif_secret(wif):
    """The 32-byte secret in a WIF private key (version byte, secret, optional compression flag, 4-byte checksum)."""
    n = 0
    for c in wif:
        n = n * 58 + B58.index(c)
    raw = n.to_bytes((n.bit_length() + 7) // 8, "big")
    return raw[1:33]


def pages_with(data, needle):
    """The pages holding needle inside an item. A page's items sit from its hf_offset (the u16 at byte 22 of the page
    header) to its end; bytes below that are free space, where an item moved off by a split or a delete can still be
    read with a hex editor but by no salvage, aggressive or not."""
    pages, i = set(), data.find(needle)
    while i >= 0:
        page = i // PAGE
        hf_offset = struct.unpack_from("<H", data, page * PAGE + 22)[0]
        if i - page * PAGE >= hf_offset:
            pages.add(page)
        i = data.find(needle, i + 1)
    return pages


def plaintext_key_records(path):
    """How many live plaintext "key" records (a compressed or an uncompressed public key after the type) the file holds:
    in an item of a leaf page (type 5), not in free space. Berkeley DB does not clear recycled cache pages when it makes
    new ones, so bytes of an older file can sit in a new file's unused space; that is not something a salvage brings back."""
    with open(path, "rb") as f:
        data = f.read()
    count = 0
    for needle in (b"\x03key\x21", b"\x03key\x41"):
        i = data.find(needle)
        while i >= 0:
            page = i // PAGE
            hf_offset = struct.unpack_from("<H", data, page * PAGE + 22)[0]
            if data[page * PAGE + 25] == 5 and i - page * PAGE >= hf_offset:
                count += 1
            i = data.find(needle, i + 1)
    return count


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

        self.log("a partly damaged wallet: pages wiped one at a time. It never crashes, and every key with a copy on a page that is left is recovered")
        node.stop()
        node.start()
        addrs = [node.getnewaddress() for _ in range(30)]
        keys = {a: node.dumpprivkey(a) for a in addrs}
        pubkeys = {a: node.validateaddress(a)["pubkey"] for a in addrs}
        node.stop()
        shutil.copytree(d, d + ".whole")
        with open(wallet, "rb") as f:
            whole = f.read()
        # A btree's internal pages hold copies of record keys but never their values, so a key counts as "on a page"
        # only where its secret is too (the value of a plaintext key record is the DER private key, secret included).
        key_pages = {a: pages_with(whole, key_record(pubkeys[a])) & pages_with(whole, wif_secret(keys[a])) for a in addrs}
        assert all(key_pages.values()), "a key record was not found in the file: the check below would prove nothing"
        pages = len(whole) // PAGE
        started = 0
        for page in range(1, pages, 4):
            shutil.rmtree(d)
            shutil.copytree(d + ".whole", d)
            with open(wallet, "r+b") as f:
                f.seek(page * PAGE)
                f.write(bytes(PAGE))
            # a key whose record, value included (or an old copy of it, which the aggressive pass reads), is on a page that was not wiped must come back
            expected = sorted(a for a in addrs if key_pages[a] - {page})
            node.start(extra_args=["-salvagewallet"])
            lost = []
            for a in expected:
                try:
                    if node.dumpprivkey(a) != keys[a]:
                        lost.append(a)
                except JSONRPCException:
                    lost.append(a)
            assert not lost, "page %d: %d of the %d keys on pages left were not recovered: %s" % (page, len(lost), len(expected), lost)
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
        node.stop()
        assert_equal(plaintext_key_records(wallet), 0, "a plaintext key record is in the salvaged file of an encrypted wallet")

        self.log("an encrypted wallet whose master key's page is lost: still no plaintext key comes back")
        with open(wallet, "rb") as f:
            data = f.read()
        mkey_pages = pages_with(data, b"\x04mkey") - {0}       # (never the meta page)
        if mkey_pages:
            shutil.copy(wallet, wallet + ".before-mkey-loss")
            with open(wallet, "r+b") as f:
                for page in mkey_pages:
                    f.seek(page * PAGE)
                    f.write(bytes(PAGE))
            backups = len(glob.glob(wallet + ".*.bak"))
            try:
                node.start(extra_args=["-salvagewallet"])
                node.stop()
            except AssertionFailed:
                pass                    # a wallet with keys it cannot unlock may be refused; what matters is what was written
            if len(glob.glob(wallet + ".*.bak")) > backups:
                assert_equal(plaintext_key_records(wallet), 0, "with the mkey lost, plaintext keys came back beside the encrypted ones")
            shutil.copy(wallet + ".before-mkey-loss", wallet)
            os.remove(wallet + ".before-mkey-loss")
        else:
            self.log("(no mkey record found in the file: case skipped)")

        self.log("nothing to read: the start fails and the file is as it was")
        with open(wallet, "wb") as f:
            f.write(os.urandom(65536))
        sha = digest(wallet)
        r = subprocess.run([os.path.abspath(self.options.corgicoind), "-datadir=" + node.datadir, "-regtest", "-salvagewallet",
                            "-listen=0", "-port=%d" % node.p2p_port, "-rpcport=%d" % node.rpc_port],
                           stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=120)
        assert r.returncode != 0, r
        assert b"EXCEPTION" not in r.stderr, r       # it says why, it does not crash
        assert_equal(digest(wallet), sha)

        self.log("the wallet file missing beside a salvage's .bak, or its .salvage.tmp (a salvage stopped between its renames): no empty wallet")
        cmd = [os.path.abspath(self.options.corgicoind), "-datadir=" + node.datadir, "-regtest",
               "-listen=0", "-port=%d" % node.p2p_port, "-rpcport=%d" % node.rpc_port]
        os.remove(wallet)
        assert glob.glob(wallet + ".*.bak")
        r = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=120)
        assert r.returncode != 0, r
        assert b"salvagewallet" in r.stderr, r
        assert not os.path.exists(wallet), "a new, empty wallet was made beside the salvage's backup"
        for bak in glob.glob(wallet + ".*.bak"):
            os.remove(bak)
        with open(wallet + ".salvage.tmp", "wb") as f:
            f.write(b"x")
        r = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=120)
        assert r.returncode != 0, r
        assert b"salvage.tmp" in r.stderr, r
        assert not os.path.exists(wallet)


if __name__ == "__main__":
    SalvageTest().main()
