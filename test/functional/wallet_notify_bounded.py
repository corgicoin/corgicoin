#!/usr/bin/env python3
"""-walletnotify commands run a few at a time, however many wallet transactions arrive together.

Each command here records that it started, then stays alive for a while. A burst of transactions used to start one process
for each at once; they are queued now and at most 8 run together. All of them still run in the end.
"""
import os
import sys
import time

from test_framework import CorgiTestFramework, wait_until


class WalletNotifyBoundedTest(CorgiTestFramework):
    num_nodes = 1

    SLOW = (
        "import os, sys, time\n"
        "out, tag = sys.argv[1], sys.argv[2]\n"
        "open(os.path.join(out, 'start.' + tag), 'w').close()\n"
        "try:\n"
        "    delay = float(open(os.path.join(out, 'delay')).read())\n"
        "except (OSError, ValueError):\n"
        "    delay = 0.2\n"
        "time.sleep(delay)\n"
        "open(os.path.join(out, 'end.' + tag), 'w').close()\n"
    )

    def run_test(self):
        node = self.nodes[0]
        out = os.path.join(node.datadir, "bounded")
        os.makedirs(out)
        script = os.path.join(self.tmpdir, "slow_notify.py")
        with open(script, "w") as f:
            f.write(self.SLOW)
        node.stop()
        assert " " not in sys.executable + script + out, "a path with a space: quote it for this platform"
        node.start(["-walletnotify=%s %s %s %%s" % (sys.executable, script, out)])

        node.generate(101)
        wait_until(lambda: len([n for n in os.listdir(out) if n.startswith("end.")]) >= 101, timeout=240,
                   what="the 101 coinbase notifications to finish")
        for n in os.listdir(out):
            os.remove(os.path.join(out, n))

        with open(os.path.join(out, "delay"), "w") as f:
            f.write("3")      # long enough that the sends overlap the commands, short enough that a slow machine finishes them all
        self.log("30 sends in a burst: no more than 8 commands run at the same time")
        addr = node.getnewaddress()
        for _ in range(30):
            node.sendtoaddress(addr, 0.01)
        peak = 0
        deadline = time.time() + 400
        while time.time() < deadline:
            names = os.listdir(out)
            started = {n[6:] for n in names if n.startswith("start.")}
            ended = {n[4:] for n in names if n.startswith("end.")}
            peak = max(peak, len(started - ended))
            if len(ended) >= 30:
                break
            time.sleep(0.05)
        assert len(ended) >= 30, "only %d of 30 commands finished" % len(ended)
        assert peak <= 8, "%d commands ran at the same time" % peak
        if sys.platform == "darwin":
            # macOS system() runs one command at a time per process, so they cannot overlap there; the bound still holds
            self.log("macOS runs the commands one at a time (peak %d): the overlap check is skipped" % peak)
        else:
            assert peak >= 2, "the commands never overlapped (%d): the test proves nothing" % peak


if __name__ == "__main__":
    WalletNotifyBoundedTest().main()
