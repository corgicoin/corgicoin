#!/usr/bin/env python3
"""A node with mainnet parameters (everything else here runs regtest): it starts on an empty data directory, has the genesis
block it should and the minimum chain work set, and stops cleanly. It connects to nothing and listens to nobody."""
import os
import subprocess

from test_framework import CorgiTestFramework, assert_equal, wait_until

GENESIS = "9c470b340cab2862451303837e1d3ddfeea9ed2eba2c04d206551654cab0b82d"


class MainnetStartTest(CorgiTestFramework):
    num_nodes = 1

    def run_test(self):
        node = self.nodes[0]
        node.stop()
        datadir = os.path.join(self.tmpdir, "mainnet")
        os.makedirs(datadir, exist_ok=True)
        with open(os.path.join(datadir, "corgicoin.conf"), "w") as f:
            f.write("rpcuser=u\nrpcpassword=not-a-secret-test-only\n")
        base = [os.path.abspath(self.options.corgicoind), "-datadir=" + datadir, "-rpcport=%d" % node.rpc_port]

        def rpc(*args):
            r = subprocess.run(base + list(args), stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, timeout=60)
            return r.stdout.strip() if r.returncode == 0 else None

        p = subprocess.Popen(base + ["-server", "-connect=0", "-listen=0", "-dnsseed=0", "-upnp=0"],
                             stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, cwd=datadir)
        try:
            wait_until(lambda: rpc("getblockcount") is not None, timeout=120, what="the mainnet node's RPC")
            assert_equal(rpc("getblockcount"), "0")
            assert_equal(rpc("getblockhash", "0"), GENESIS)
            chain = rpc("getblockchaininfo")
            assert '"minimumchainwork" : "' in chain and '"minimumchainwork" : "0"' not in chain, chain
            rpc("stop")
            assert_equal(p.wait(timeout=60), 0)
        finally:
            if p.poll() is None:
                p.kill()


if __name__ == "__main__":
    MainnetStartTest().main()
