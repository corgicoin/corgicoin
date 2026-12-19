#!/usr/bin/env python3
"""A JSON-RPC batch is bounded: -rpcmaxbatch requests, and -rpcmaxreply bytes of replies.

A batch used to be unbounded: one request body of a few MB could ask for 100,000 getblock calls, and the node built
every reply in memory before sending any of them.
"""
import base64
import json
import urllib.request

from test_framework import CorgiTestFramework, RPC_PASS, RPC_USER, assert_equal

AUTH = "Basic " + base64.b64encode(("%s:%s" % (RPC_USER, RPC_PASS)).encode()).decode()


class BatchLimitTest(CorgiTestFramework):
    num_nodes = 1
    extra_args = [["-rpcmaxbatch=50", "-rpcmaxreply=2000"]]

    def batch(self, node, n, method="getblockcount", params=()):
        body = json.dumps([{"method": method, "params": list(params), "id": i} for i in range(n)]).encode()
        req = urllib.request.Request("http://127.0.0.1:%d/" % node.rpc_port, body, {"Authorization": AUTH})
        return json.loads(urllib.request.urlopen(req, timeout=60).read())

    def run_test(self):
        node = self.nodes[0]
        self.log("a batch at the limit is answered in full")
        r = self.batch(node, 50)
        assert_equal(len(r), 50)
        assert all(x["error"] is None for x in r)

        self.log("one request over the limit gets a single error and nothing is run")
        r = self.batch(node, 51)
        assert isinstance(r, dict), r
        assert_equal(r["error"]["code"], -32600)
        assert "-rpcmaxbatch" in r["error"]["message"]

        self.log("replies past -rpcmaxreply stop the rest of the batch from running")
        node.generate(1)
        h = node.getblockhash(1)
        r = self.batch(node, 50, "getblock", [h, True])
        assert_equal(len(r), 50)
        ran = [x for x in r if x["error"] is None]
        cut = [x for x in r if x["error"] is not None and x["error"]["code"] == -32603]
        assert 0 < len(ran) < 50, len(ran)
        assert_equal(len(ran) + len(cut), 50)
        assert "-rpcmaxreply" in cut[0]["error"]["message"]
        # the ones that ran come first, in order
        assert all(x["error"] is None for x in r[:len(ran)])
        # every reply carries its request's id, the cut ones too
        assert_equal([x["id"] for x in r], list(range(50)))


if __name__ == "__main__":
    BatchLimitTest().main()
