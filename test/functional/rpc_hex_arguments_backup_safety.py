#!/usr/bin/env python3
"""Smaller RPC hardening: hex arguments are checked, backupwallet's temporary file is private and is not followed through a link.

  hex       burncoin, decodeburn, getwork and getworkex refuse an argument that is not a hex string (it was parsed as far as it went before);
  backup    a leftover <backup>.tmp that is a symlink to another file is replaced by a new file, not written through: the file it pointed
            to is unchanged; the backup is readable by its owner alone (POSIX);
  export    exportblocks to a name that is a dangling symlink is refused, as a name that exists is.
"""
import os
import sys

from test_framework import CorgiTestFramework, JSONRPCException, assert_equal


class HexBackupSafetyTest(CorgiTestFramework):
    num_nodes = 1

    def refused(self, call, *args):
        try:
            call(*args)
        except JSONRPCException as e:
            return e
        raise AssertionError("accepted: %r" % (args,))

    def run_test(self):
        node = self.nodes[0]
        node.generate(3)

        self.log("a hex argument that is not hex is refused, with the parameter error")
        for call, args in ((node.burncoin, (1, "zz")), (node.burncoin, (1, "abc")), (node.decodeburn, ("6a4cxx",)), (node.getwork, ("nothex",))):
            e = self.refused(call, *args)
            assert e.error["code"] == -8, e.error

        if os.name == "nt":
            self.log("the link checks need POSIX symlinks: skipped on Windows")
            return

        self.log("a leftover temporary file that is a symlink is not written through")
        victim = os.path.join(self.tmpdir, "victim.txt")
        with open(victim, "w") as f:
            f.write("keep me")
        dest = os.path.join(self.tmpdir, "backup.dat")
        os.symlink(victim, dest + ".tmp")
        node.backupwallet(dest)
        with open(victim) as f:
            assert_equal(f.read(), "keep me")
        assert os.path.getsize(dest) > 1000
        assert not os.path.lexists(dest + ".tmp")

        self.log("the backup can be read by its owner alone")
        mode = os.stat(dest).st_mode & 0o777
        assert mode == 0o600, oct(mode)

        self.log("exportblocks does not create a file through a dangling symlink")
        target = os.path.join(self.tmpdir, "not-yet.dat")
        link = os.path.join(self.tmpdir, "export.dat")
        os.symlink(target, link)
        self.refused(node.exportblocks, link)
        assert not os.path.exists(target)


if __name__ == "__main__":
    HexBackupSafetyTest().main()
