#!/usr/bin/env python3
"""Soak test: regtest nodes that mine and pay each other while some are killed, restarted or cut off.

    contrib/soak/soak.py [--minutes 10] [--nodes 4] [--seed N] [--corgicoind build/corgicoind] [--alt-corgicoind PATH]

Each round does one disruption and then heals the network. After that every node must be running, have the same tip and
the same set of unspent outputs, and now and then pass verifychain. With --alt-corgicoind (an earlier release, say) every
second node runs that build instead. A recovery over 30 seconds is logged: without -headersfirst a node that missed
blocks can take minutes to ask for them again. The seed is printed: the same seed makes the same choices (timing still differs).
"""
import argparse
import os
import random
import sys
import threading
import time
from decimal import Decimal

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "test", "functional"))
from test_framework import CorgiTestFramework, assert_equal, wait_until  # noqa: E402

parser = argparse.ArgumentParser(add_help=False)
parser.add_argument("--minutes", type=float, default=10)
parser.add_argument("--nodes", type=int, default=4)
parser.add_argument("--seed", type=int, default=random.randrange(1 << 30))
parser.add_argument("--sync-timeout", type=float, default=900, help="longest the nodes may take to agree again after a round")
parser.add_argument("--node-arg", action="append", default=[], help="an option every node is run with (may be repeated)")
OPTIONS, rest = parser.parse_known_args()
sys.argv[1:] = rest


class SoakTest(CorgiTestFramework):
    num_nodes = OPTIONS.nodes
    extra_args = [OPTIONS.node_arg] * OPTIONS.nodes

    def node_binary(self, index):
        if self.options.alt_corgicoind and index % 2:
            return self.options.alt_corgicoind
        return self.options.corgicoind

    # -- network ----------------------------------------------------------
    def connected(self, a, b):
        return any(p["addr"] == self.nodes[b].p2p_addr for p in self.nodes[a].getpeerinfo())

    def mesh(self, group):
        for i, a in enumerate(group):
            for b in group[i + 1:]:
                if not self.connected(a, b):
                    self.connect_nodes(a, b)

    def cut(self, left, right):
        for a in left:
            for b in right:
                for src, dst in ((a, b), (b, a)):
                    if self.connected(src, dst):
                        self.nodes[src].disconnectnode(self.nodes[dst].p2p_addr)
        wait_until(lambda: not any(self.connected(a, b) or self.connected(b, a) for a in left for b in right),
                   what="the partition")

    # -- load ---------------------------------------------------------------
    def pay(self, group, count):
        for _ in range(count):
            src, dst = self.rng.choice(group), self.rng.choice(group)
            node = self.nodes[src]
            if node.getbalance() < 100:
                continue
            try:
                node.sendtoaddress(self.nodes[dst].getnewaddress(), Decimal(self.rng.randrange(1, 50)))
            except Exception as e:           # no confirmed coins just now: the load goes on
                self.skipped.append(str(e))

    def mine(self, index, blocks):
        self.nodes[index].generate(blocks)

    # -- disruptions --------------------------------------------------------
    def round_kill(self, everyone):
        victim = self.rng.choice(everyone)
        others = [i for i in everyone if i != victim]
        node = self.nodes[victim]

        def keep_busy():
            try:
                for _ in range(50):
                    node.generate(1)
            except Exception:
                pass                    # the node is killed under us
        busy = threading.Thread(target=keep_busy)
        busy.start()
        time.sleep(self.rng.uniform(0.05, 1.5))
        node.kill()
        busy.join(timeout=60)
        self.pay(others, 3)
        self.mine(self.rng.choice(others), self.rng.randrange(1, 5))
        node.start()
        return "killed node%d while it mined" % victim

    def round_restart(self, everyone):
        victim = self.rng.choice(everyone)
        others = [i for i in everyone if i != victim]
        self.nodes[victim].stop()
        self.pay(others, 5)
        self.mine(self.rng.choice(others), self.rng.randrange(1, 10))
        extra = self.rng.choice([[], [], ["-reindex"], ["-rescan"]])
        self.nodes[victim].start(extra)
        return "restarted node%d %s" % (victim, " ".join(extra))

    def round_partition(self, everyone):
        shuffled = self.rng.sample(everyone, len(everyone))
        at = self.rng.randrange(1, len(shuffled))
        left, right = shuffled[:at], shuffled[at:]
        self.mesh(everyone)
        self.cut(left, right)
        for group in (left, right):
            self.mesh(group)
            self.pay(group, 4)
            self.mine(self.rng.choice(group), self.rng.randrange(1, 12))
        return "partitioned %s from %s" % (left, right)

    def round_load(self, everyone):
        for _ in range(5):
            self.pay(everyone, 4)
            self.mine(self.rng.choice(everyone), 1)
        return "load"

    # -- invariants ---------------------------------------------------------
    def knows(self, index, method):
        return any(line.split()[:1] == [method] for line in self.nodes[index].help().splitlines())

    def heal_and_check(self, everyone, deep):
        for i in everyone:
            assert self.nodes[i].process.poll() is None, "node%d is not running" % i
        self.mesh(everyone)
        # one block on the longest chain settles a tie between equal branches
        self.mine(max(everyone, key=lambda i: self.nodes[i].getblockcount()), 1)
        started = time.time()
        heights = [self.nodes[i].getblockcount() for i in everyone]
        self.sync_blocks(timeout=OPTIONS.sync_timeout)
        took = time.time() - started
        if took > self.slowest:
            self.slowest = took
        if took > 30:
            self.log("slow to agree: %.0f s, from heights %s" % (took, heights))
        # an earlier release does not have every check: its nodes are held to the tip alone (sync_blocks above)
        able = [i for i in everyone if self.knows(i, "gettxoutsetinfo")]
        first = self.nodes[able[0]].gettxoutsetinfo()
        for i in able[1:]:
            other = self.nodes[i].gettxoutsetinfo()
            for key in ("height", "bestblock", "txouts", "total_amount", "hash_serialized"):
                if key in first:
                    assert_equal(other.get(key), first[key])
        if deep:
            for i in [i for i in everyone if self.knows(i, "verifychain")]:
                assert_equal(self.nodes[i].verifychain(2, 100), True)

    def run_test(self):
        self.rng = random.Random(OPTIONS.seed)
        self.skipped = []
        self.slowest = 0
        everyone = list(range(self.num_nodes))
        self.log("seed %d, %d nodes, %g minutes" % (OPTIONS.seed, self.num_nodes, OPTIONS.minutes))
        self.mesh(everyone)
        for i in everyone:
            self.mine(i, 40)
            self.sync_blocks(timeout=180)

        deadline = time.time() + OPTIONS.minutes * 60
        rounds = 0
        while time.time() < deadline:
            rounds += 1
            action = self.rng.choice([self.round_kill, self.round_restart, self.round_partition, self.round_load])
            what = action(everyone)
            self.heal_and_check(everyone, deep=rounds % 5 == 0)
            self.log("round %d: %s; height %d" % (rounds, what, self.nodes[0].getblockcount()))
        self.log("%d rounds held; slowest recovery %.0f s; %d payments could not be made" % (rounds, self.slowest, len(self.skipped)))


if __name__ == "__main__":
    SoakTest().main()
