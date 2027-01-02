#!/usr/bin/env python3
"""A key pool entry that is not one of the wallet's keys does not stop the wallet making addresses.

wallet.dat is a file that gets restored from backups, copied between machines and edited. A "pool" record whose public key is
not a key of the wallet made getnewaddress, getwalletinfo and every send that needs change throw "unknown key in key pool",
once for each such record, and the record stayed in the file to do it again at the next start. Such a record is now removed
and the next one is taken.
"""
import os
import re
import struct

from test_framework import CorgiTestFramework, assert_equal

# the data item of a pool record: its length (46), the type, the version, the time and the public key (33 bytes) after its length byte
POOL_VALUE = re.compile(rb"\x2e\x00\x01.{4}.{8}\x21[\x02\x03].{32}", re.DOTALL)

PAGE = 4096


def live_pool_values(data):
    """The offsets of the last byte of every pool record's public key that is a live item of a leaf page: Berkeley DB leaves the old
    copy of an item in the free space of its page, and the default key, which is stored the same way, is not a pool entry."""
    found = []
    for m in POOL_VALUE.finditer(data):
        page = m.start() // PAGE
        hf_offset = struct.unpack_from("<H", data, page * PAGE + 22)[0]
        if data[page * PAGE + 25] == 5 and m.start() - page * PAGE >= hf_offset and b"defaultkey" not in data[m.start() - 14:m.start()]:
            found.append(m.end() - 1)
    return found


class BadPoolRecordTest(CorgiTestFramework):
    num_nodes = 1

    def run_test(self):
        node = self.nodes[0]
        node.generate(101)
        wallet = os.path.join(node.datadir, "regtest", "wallet.dat")
        node.stop()
        with open(wallet, "rb") as f:
            data = bytearray(f.read())
        found = live_pool_values(bytes(data))
        assert len(found) >= 6, "no pool records found in the file (%d)" % len(found)
        bad = found[::2]
        for last_byte in bad:
            data[last_byte] ^= 0x01          # the same key with one bit changed: a key the wallet does not have
        with open(wallet, "wb") as f:
            f.write(bytes(data))

        self.log("%d of the pool's %d entries name keys that are not in the wallet" % (len(bad), len(found)))
        node.start()
        addrs = set()
        for _ in range(150):                     # more than the pool held: every entry of it is taken once
            addrs.add(node.getnewaddress())
        assert_equal(len(addrs), 150)
        node.getwalletinfo()
        addr = node.getnewaddress()
        txid = node.sendtoaddress(addr, 1)       # a send takes a key for its change
        node.generate(1)
        assert node.gettransaction(txid)["confirmations"] == 1
        with open(node.debug_log, errors="replace") as f:
            removed = f.read().count("is not a key of this wallet: removed")
        assert_equal(removed, len(bad))
        node.stop()

        self.log("the bad entries are gone from the file: none is met again at the next start")
        size = os.path.getsize(node.debug_log)
        node.start()
        for _ in range(150):
            node.getnewaddress()
        node.getwalletinfo()
        with open(node.debug_log, errors="replace") as f:
            f.seek(size)
            assert "is not a key of this wallet" not in f.read()


if __name__ == "__main__":
    BadPoolRecordTest().main()
