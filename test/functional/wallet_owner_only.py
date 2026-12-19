#!/usr/bin/env python3
"""Files that hold keys or a login are their owner's alone: dumpwallet, exportwalletencrypted, backupwallet and the RPC cookie.
Elsewhere that is mode 0600. On Windows a new file takes its folder's permissions, so the folder used here lets every user read
what is in it, and none of the files the node writes there may."""
import os
import subprocess

from test_framework import CorgiTestFramework, wait_until


def readers(path):
    """The accounts icacls names on a file, and whether any entry is inherited."""
    out = subprocess.run(["icacls", path], capture_output=True, text=True, check=True).stdout
    lines = [line.replace(path, "").strip() for line in out.splitlines() if ":(" in line]
    return lines


class OwnerOnlyTest(CorgiTestFramework):
    num_nodes = 1

    def check(self, path):
        assert os.path.getsize(path) > 0, path
        if os.name != "nt":
            assert os.stat(path).st_mode & 0o077 == 0, (path, oct(os.stat(path).st_mode))
            return
        entries = readers(path)
        assert len(entries) == 2, (path, entries)           # the user and SYSTEM
        assert not any("(I)" in e for e in entries), (path, entries)

    def run_test(self):
        node = self.nodes[0]
        folder = os.path.abspath(os.path.join(node.datadir, "shared"))
        os.mkdir(folder)
        if os.name == "nt":
            # every user may read the folder and what is made in it (S-1-5-32-545: Users)
            subprocess.run(["icacls", folder, "/grant", "*S-1-5-32-545:(OI)(CI)R"], capture_output=True, check=True)
            plain = os.path.join(folder, "plain.txt")
            with open(plain, "w") as f:
                f.write("x")
            assert len(readers(plain)) > 2, "the folder was meant to be shared"

        self.log("a dump, an encrypted export and a backup, written into a folder others may read")
        for name, call in (("dump.txt", lambda p: node.dumpwallet(p)),
                           ("export.bin", lambda p: node.exportwalletencrypted(p, "a passphrase for the export")),
                           ("backup.dat", node.backupwallet)):
            path = os.path.join(folder, name)
            call(path)
            self.check(path)

        self.log("a backup into the folder itself, and the cookie")
        node.backupwallet(folder)
        self.check(os.path.join(folder, "wallet.dat"))
        conf = os.path.join(node.datadir, "corgicoin.conf")
        text = open(conf).read()
        node.stop()
        node.process.wait(timeout=60)
        with open(conf, "w") as f:
            f.write("regtest=1\n")
        cookie = os.path.join(node.datadir, "regtest", ".cookie")
        process = subprocess.Popen([os.path.abspath(self.options.corgicoind), "-datadir=" + node.datadir, "-regtest", "-server",
                                    "-listen=0", "-port=%d" % node.p2p_port, "-rpcport=%d" % node.rpc_port],
                                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        try:
            wait_until(lambda: os.path.exists(cookie) and os.path.getsize(cookie) > 0, what="the cookie")
            self.check(cookie)
        finally:
            # stopped while the configuration still names no login, so the client uses the cookie
            subprocess.run([os.path.abspath(self.options.corgicoind), "-datadir=" + node.datadir, "-regtest",
                            "-rpcport=%d" % node.rpc_port, "stop"], capture_output=True, timeout=60)
            try:
                process.wait(timeout=60)
            finally:
                if process.poll() is None:
                    process.kill()
                with open(conf, "w") as f:
                    f.write(text)


if __name__ == "__main__":
    OwnerOnlyTest().main()
