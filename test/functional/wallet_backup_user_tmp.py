#!/usr/bin/env python3
"""backupwallet does not remove a file of the user's called <backup>.tmp.

The backup was written to <backup>.tmp and renamed into place, and the name was cleared first (a leftover of an earlier,
failed backup), so `backupwallet ~/w.bak` deleted a file the user kept as ~/w.bak.tmp. The copy is now made under a name
of its own (<backup>.tmp followed by eight random hex digits), which is created only if it is not there, so nothing that
was already in the folder is removed, truncated or followed, and nothing is left behind afterwards.
"""
import os

from test_framework import CorgiTestFramework, assert_equal


class BackupUserTmpTest(CorgiTestFramework):
    num_nodes = 1

    def run_test(self):
        node = self.nodes[0]
        node.generate(2)
        folder = os.path.join(self.tmpdir, "backups")
        os.mkdir(folder)
        dest = os.path.join(folder, "w.bak")
        user = dest + ".tmp"
        with open(user, "w") as f:
            f.write("the user's own file")

        self.log("backupwallet next to a file called <backup>.tmp: the file is still there, unchanged")
        node.backupwallet(dest)
        with open(user) as f:
            assert_equal(f.read(), "the user's own file")
        assert os.path.getsize(dest) > 1000, "no backup was made"
        assert_equal(sorted(os.listdir(folder)), ["w.bak", "w.bak.tmp"])

        self.log("a second backup over the first: replaced, and still nothing else in the folder")
        node.generate(1)
        node.backupwallet(dest)
        assert_equal(sorted(os.listdir(folder)), ["w.bak", "w.bak.tmp"])
        with open(user) as f:
            assert_equal(f.read(), "the user's own file")


if __name__ == "__main__":
    BackupUserTmpTest().main()
