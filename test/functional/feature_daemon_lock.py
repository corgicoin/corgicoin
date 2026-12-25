#!/usr/bin/env python3
"""A node started with -daemon holds the data directory lock, as one that is not does.

The lock is taken before the process forks. A record lock belongs to the process that took it, not to a child of a fork, so
the daemon that went on after the parent exited ran with no lock, and a second node could open the same data directory (and
write the same block index, chainstate and wallet files). Here a daemon is started, and then a second node, plain and with
-daemon, is started on its data directory: both must be refused at once, and the first must still be the one that answers.
"""
import os
import subprocess
import sys

from test_framework import CorgiTestFramework, assert_equal, wait_until

if sys.platform == "win32":
    SKIP = "-daemon is not available on Windows"
else:
    SKIP = None


class DaemonLockTest(CorgiTestFramework):
    num_nodes = 1

    def run_test(self):
        if SKIP:
            self.skip_test(SKIP)
        node = self.nodes[0]
        node.stop()
        base = [os.path.abspath(self.options.corgicoind), "-datadir=" + node.datadir, "-regtest", "-rpcport=%d" % node.rpc_port,
                "-rpcuser=u", "-rpcpassword=not-a-secret-test-only"]
        node_args = ["-server", "-listen=0", "-port=%d" % node.p2p_port, "-connect=0", "-dnsseed=0", "-upnp=0", "-keypool=2"]

        class Done:
            pass

        def run(*args, timeout=60):
            # the output goes to a file: a daemon's child keeps the standard streams it inherited open, and a pipe would never reach its end
            out = os.path.join(self.tmpdir, "run_output.txt")
            with open(out, "w") as f:
                r = subprocess.run(base + list(args), stdout=f, stderr=subprocess.STDOUT, timeout=timeout, cwd=node.datadir)
            done = Done()
            done.returncode = r.returncode
            with open(out, errors="replace") as f:
                done.stdout = f.read()
            return done

        first = run("-daemon", *node_args)          # returns when the parent has gone: the child runs on
        assert_equal(first.returncode, 0)
        try:
            def answers():
                r = run("getblockcount")
                return r.returncode == 0 and r.stdout.strip() == "0"
            wait_until(answers, timeout=120, what="the daemon to answer")

            second = run(*node_args, "-rpcport=%d" % (node.rpc_port + 1), "-port=%d" % (node.p2p_port + 1), timeout=60)
            assert second.returncode != 0, "a second node was let into the data directory of a daemon:\n" + second.stdout
            assert "Cannot obtain a lock" in second.stdout + self.debug_text(node), second.stdout

            third = run("-daemon", *node_args, "-rpcport=%d" % (node.rpc_port + 1), "-port=%d" % (node.p2p_port + 1), timeout=60)
            assert third.returncode != 0, "a second daemon was let into the data directory of a daemon:\n" + third.stdout

            assert answers(), "the first daemon stopped answering"
        finally:
            run("stop")
            wait_until(lambda: run("getblockcount").returncode != 0, timeout=60, what="the daemon to stop")

    def debug_text(self, node):
        try:
            with open(node.debug_log, errors="replace") as f:
                return f.read()
        except OSError:
            return ""


if __name__ == "__main__":
    DaemonLockTest().main()
