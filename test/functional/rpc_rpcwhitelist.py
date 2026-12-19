#!/usr/bin/env python3
"""-rpcwhitelist=<user>:<methods>: that user may call those methods and no others, singly or in a batch; a user that no line
names may call everything. A malformed line stops the node; a line for a user with no login is warned about."""
import base64
import http.client
import json
import os
import sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "contrib"))
import rpcauth as rpcauth_tool  # noqa: E402

from test_framework import CorgiTestFramework, assert_equal  # noqa: E402


def post(node, user, password, body):
    auth = "Basic " + base64.b64encode(("%s:%s" % (user, password)).encode()).decode()
    conn = http.client.HTTPConnection("127.0.0.1", node.rpc_port, timeout=30)
    try:
        conn.request("POST", "/", json.dumps(body), {"Authorization": auth})
        return json.loads(conn.getresponse().read())
    finally:
        conn.close()


def request(method):
    return {"method": method, "params": [], "id": method}


class RPCWhitelistTest(CorgiTestFramework):
    num_nodes = 1

    def run_test(self):
        node = self.nodes[0]
        reader, reader_pass, _ = rpcauth_tool.make("reader")
        other, other_pass, _ = rpcauth_tool.make("other")
        mute, mute_pass, _ = rpcauth_tool.make("mute")
        node.stop()
        node.start(["-rpcauth=" + reader, "-rpcauth=" + other, "-rpcauth=" + mute,
                    "-rpcwhitelist=reader:getblockcount", "-rpcwhitelist=reader: getbestblockhash", "-rpcwhitelist=mute:",
                    "-rpcwhitelist=raeder:getblockcount"])

        self.log("a line for a user with no login is warned about; the users that have one are not")
        with open(node.debug_log, errors="replace") as f:
            log = f.read()
        log = log[log.rfind("CorgiCoin version"):]
        assert "-rpcwhitelist names the user raeder, which has no login" in log
        for user in ("reader", "mute"):
            assert "-rpcwhitelist names the user %s," % user not in log, user

        self.log("a listed user may call what is listed, from both lines, and nothing else")
        assert_equal(post(node, "reader", reader_pass, request("getblockcount"))["result"], 0)
        assert_equal(post(node, "reader", reader_pass, request("getbestblockhash"))["error"], None)
        for method in ("getnewaddress", "stop", "help", "GETBLOCKCOUNT", "nosuchmethod"):
            reply = post(node, "reader", reader_pass, request(method))
            assert_equal(reply["error"]["message"], "Method not allowed for this user")
        assert_equal(post(node, "mute", mute_pass, request("getblockcount"))["error"]["message"], "Method not allowed for this user")

        self.log("in a batch each call is checked")
        replies = post(node, "reader", reader_pass, [request("getnewaddress"), request("getblockcount")])
        assert_equal(replies[0]["error"]["message"], "Method not allowed for this user")
        assert_equal(replies[1]["result"], 0)

        self.log("a user no line names, and the framework's own login, may call everything")
        assert_equal(post(node, "other", other_pass, request("getnewaddress"))["error"], None)
        assert_equal(node.getblockcount(), 0)

        self.log("a malformed line stops the node")
        for bad in ("noseparator", ":getblockcount"):
            node.stop()
            try:
                node.start(["-rpcwhitelist=" + bad])
            except Exception:
                pass
            else:
                raise AssertionError("%r was accepted" % bad)
            node.process.wait(timeout=30)
            assert_equal(node.process.returncode, 1)     # a refused start exits non-zero
            node._note_exit()
            with open(node.stderr_log, errors="replace") as f:
                assert "-rpcwhitelist is <user>" in f.read()
            node.start()


if __name__ == "__main__":
    RPCWhitelistTest().main()
