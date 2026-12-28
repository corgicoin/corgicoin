#!/usr/bin/env python3
"""A data directory the node makes is private to its owner, whatever the umask it was started with.

The default data directory (~/.corgicoin) was created before the node set its umask, so under the usual umask of 022 it was
readable by everybody on the machine (what is in it was private already). Not for Windows.
"""
import os
import subprocess
import sys
import tempfile
import time

from test_framework import CorgiTestFramework, RPCProxy, RPC_PASS, RPC_USER, assert_equal, free_port, wait_until


def DEFAULT_DATADIR(home):
    """Where the node puts its data directory when none is given (GetDefaultDataDir)."""
    if sys.platform == "darwin":
        return os.path.join(home, "Library", "Application Support", "CorgiCoin")
    return os.path.join(home, ".corgicoin")


class DatadirModeTest(CorgiTestFramework):
    num_nodes = 0

    def run_test(self):
        if os.name == "nt":
            self.skip_test("file modes are not used on Windows")
        home = tempfile.mkdtemp(prefix="corgi_home_", dir=self.tmpdir)
        if sys.platform == "darwin":
            # the node makes "Library/Application Support" one level deep, so Library has to be there, as it is in a real home
            os.mkdir(os.path.join(home, "Library"))
        rpc_port = free_port()
        args = [os.path.abspath(self.options.corgicoind), "-regtest", "-server", "-listen=0", "-upnp=0", "-dnsseed=0",
                "-printtoconsole=0", "-rpcuser=" + RPC_USER, "-rpcpassword=" + RPC_PASS,
                "-port=%d" % free_port(), "-rpcport=%d" % rpc_port]
        env = dict(os.environ, HOME=home)
        proc = subprocess.Popen(args, env=env, cwd=home, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                                preexec_fn=lambda: os.umask(0o022))
        rpc = RPCProxy(rpc_port)
        try:
            def up():
                try:
                    rpc.getblockcount()
                    return True
                except Exception:
                    return False
            wait_until(up, timeout=60, what="the node to start")
            datadir = DEFAULT_DATADIR(home)
            assert os.path.isdir(datadir), os.listdir(home)
            assert_equal(oct(os.stat(datadir).st_mode & 0o777), oct(0o700))
            assert_equal(oct(os.stat(os.path.join(datadir, "regtest")).st_mode & 0o777), oct(0o700))
        finally:
            try:
                rpc.stop()
            except Exception:
                pass
            try:
                proc.wait(timeout=60)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait()


if __name__ == "__main__":
    DatadirModeTest().main()
