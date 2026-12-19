#!/usr/bin/env python3
"""-rpcratelimit caps the calls a login makes a second (stop is always answered); -rpcunixsocket serves RPC on a socket
only its owner may use, which the command-line client can use, and which is removed at shutdown and taken over after a kill."""
import base64
import http.client
import json
import os
import socket
import stat
import subprocess
import time

from test_framework import AssertionFailed, CorgiTestFramework, JSONRPCException, RPC_PASS, RPC_USER, assert_equal

SKIP_EXIT = 77


class UnixConnection(http.client.HTTPConnection):
    def __init__(self, path):
        super().__init__("localhost", timeout=60)
        self.path = path

    def connect(self):
        self.sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.sock.connect(self.path)


def over_socket(path, method, password=RPC_PASS):
    conn = UnixConnection(path)
    auth = "Basic " + base64.b64encode(("%s:%s" % (RPC_USER, password)).encode()).decode()
    try:
        conn.request("POST", "/", json.dumps({"method": method, "params": [], "id": 1}), {"Authorization": auth})
        resp = conn.getresponse()
        raw = resp.read()
        return resp.status, (json.loads(raw)["result"] if resp.status == 200 else None)
    finally:
        conn.close()


class RpcLimitsTest(CorgiTestFramework):
    num_nodes = 1

    def refused(self, node, why):
        try:
            node.start(["-rpcunixsocket=rpc.sock"])
        except AssertionFailed:
            log = open(node.debug_log, errors="replace").read()
            assert why in log[log.rfind("CorgiCoin version"):], why
            node.process.wait(timeout=30)
            assert_equal(node.process.returncode, 1)     # a refused start exits non-zero
            node.stop()
            return
        raise AssertionFailed("the node started: " + why)

    def run_test(self):
        node = self.nodes[0]

        self.log("-rpcratelimit: a burst past twice the limit is refused, waiting refills it, stop is always answered")
        node.stop()
        node.start(["-rpcratelimit=5"])
        time.sleep(2.5)
        done, refused = 0, None
        for _ in range(60):
            try:
                node.getblockcount()
                done += 1
            except JSONRPCException as e:
                refused = e.error
                break
        assert refused and refused["code"] == -32005, (done, refused)
        assert 8 <= done <= 30, done
        time.sleep(1.5)
        node.getblockcount()
        try:
            for _ in range(60):
                node.getblockcount()
        except JSONRPCException:
            pass
        node.stop()                      # with the bucket empty
        assert_equal(node.process.wait(timeout=60), 0)

        if os.name == "nt":
            return
        path = os.path.join(node.datadir, "regtest", "rpc.sock")
        if len(path) >= 100:
            self.log("the data directory's path is too long for a socket: not tested")
            return

        self.log("-rpcunixsocket: the same calls, for the owner only")
        node.start(["-rpcunixsocket=rpc.sock"])
        assert_equal(stat.S_IMODE(os.stat(path).st_mode), 0o600)
        assert_equal(over_socket(path, "getblockcount"), (200, 0))
        assert_equal(over_socket(path, "getblockcount", "wrong" * 5)[0], 401)
        # the client, given a port nothing listens on, so that only the socket can have answered
        out = subprocess.run([os.path.abspath(self.options.corgicoind), "-datadir=" + node.datadir, "-regtest",
                              "-rpcunixsocket=rpc.sock", "-rpcport=1", "getblockcount"], capture_output=True, text=True, timeout=60)
        assert_equal((out.returncode, out.stdout.strip()), (0, "0"))

        self.log("left behind by a killed node, it is taken over; removed at a normal stop")
        node.kill()
        assert os.path.exists(path)
        node.start(["-rpcunixsocket=rpc.sock"])
        assert_equal(over_socket(path, "getblockcount"), (200, 0))
        node.stop()
        node.process.wait(timeout=60)
        assert not os.path.exists(path)

        self.log("a file of that name that is not a socket is left alone, and so is a socket another program answers on")
        with open(path, "w") as f:
            f.write("mine")
        self.refused(node, "not a socket")
        assert_equal(open(path).read(), "mine")
        os.remove(path)
        other = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        other.bind(path)
        other.listen(1)
        self.refused(node, "another program")
        assert os.path.exists(path)
        other.close()
        os.remove(path)
        node.start()


if __name__ == "__main__":
    RpcLimitsTest().main()
