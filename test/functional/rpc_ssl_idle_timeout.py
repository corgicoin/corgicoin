#!/usr/bin/env python3
"""With -rpcssl a client that connects and says nothing is cut off, as it is without TLS.

The wait for a read was timed only without TLS (poll() cannot see the bytes a TLS layer already holds), so idle TLS clients
were never dropped: with -rpcmaxconnections of them open, every other caller was refused until they went. A thread now shuts
down TLS connections whose read has waited longer than -rpcservertimeout, the handshake's wait included.
"""
import http.client
import json
import os
import shutil
import socket
import ssl
import subprocess
import time

from test_framework import CorgiTestFramework, RPCProxy, TestNode, assert_equal, wait_until

SLOTS = 4


class TlsRPCProxy(RPCProxy):
    """The framework's client, over TLS (the node's certificate is a throw-away one)."""

    def _call(self, method, *params):
        self._id += 1
        body = json.dumps({"version": "1.1", "method": method, "params": list(params), "id": self._id})
        conn = http.client.HTTPSConnection("127.0.0.1", self.port, timeout=self.timeout, context=ssl._create_unverified_context())
        try:
            conn.request("POST", "/", body, {"Authorization": self._auth, "Content-Type": "application/json"})
            resp = conn.getresponse()
            raw = resp.read()
        finally:
            conn.close()
        reply = json.loads(raw)
        if reply.get("error"):
            raise Exception(reply["error"])
        return reply["result"]


class RpcSslIdleTimeoutTest(CorgiTestFramework):
    num_nodes = 1

    def setup_nodes(self):
        if os.name == "nt":
            # the timer ends a wait by shutting the socket down, and on Windows that does not wake the wait asio makes for a read
            # (see SSLIOStreamDevice::read), so the connections stay: not working there yet
            self.skip_test("an idle TLS connection is not cut off on Windows")
        if shutil.which("openssl") is None:
            self.skip_test("the openssl program is needed to make a certificate")
        datadir = os.path.join(self.tmpdir, "node0")
        os.makedirs(datadir, exist_ok=True)
        key, cert = os.path.join(datadir, "server.pem"), os.path.join(datadir, "server.cert")
        subprocess.run(["openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-keyout", key, "-out", cert,
                        "-subj", "/CN=test", "-days", "1"], check=True, capture_output=True)
        node = TestNode(0, self.node_binary(0), datadir,
                        ["-rpcssl", "-rpcsslcertificatechainfile=" + cert, "-rpcsslprivatekeyfile=" + key,
                         "-rpcservertimeout=3", "-rpcmaxconnections=%d" % SLOTS])
        node.rpc = TlsRPCProxy(node.rpc_port)
        self.nodes.append(node)
        node.start()

    def run_test(self):
        node = self.nodes[0]
        assert_equal(node.getblockcount(), 0)

        self.log("%d clients connect and say nothing: every slot is taken" % SLOTS)
        idle = [socket.create_connection(("127.0.0.1", node.rpc_port)) for _ in range(SLOTS)]
        time.sleep(0.5)
        try:
            node.getblockcount()
            refused = False
        except Exception:
            refused = True
        assert refused, "a call was served although every slot was held"

        self.log("after the timeout they are cut off and calls are served again")
        def served():
            try:
                return node.getblockcount() == 0
            except Exception:
                return False
        wait_until(served, timeout=15, what="the idle TLS connections to be dropped")
        for s in idle:
            s.close()


if __name__ == "__main__":
    RpcSslIdleTimeoutTest().main()
