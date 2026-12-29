#!/usr/bin/env python3
"""A JSON object with a very large number of keys is refused, not parsed for as long as it takes.

An object kept in request order is searched key by key as each one is added, so the time to parse one grows with the square of
its size: 20,000 keys took a second, 80,000 took 27 seconds, from a request of 1 MB. An object may now have 10,000 keys.
"""
import base64
import http.client
import json
import time

from test_framework import CorgiTestFramework, RPC_PASS, RPC_USER, assert_equal


class JsonKeyLimitTest(CorgiTestFramework):
    num_nodes = 1

    def post(self, node, n_keys):
        extra = ",".join('"k%d":0' % i for i in range(n_keys))
        body = '{"method":"getblockcount","params":[],"id":1,%s}' % extra
        auth = "Basic " + base64.b64encode(("%s:%s" % (RPC_USER, RPC_PASS)).encode()).decode()
        conn = http.client.HTTPConnection("127.0.0.1", node.rpc_port, timeout=60)
        try:
            conn.request("POST", "/", body, {"Authorization": auth})
            return json.loads(conn.getresponse().read())
        finally:
            conn.close()

    def run_test(self):
        node = self.nodes[0]
        self.log("an object of 10,000 keys is taken")
        start = time.time()
        reply = self.post(node, 9990)           # (the request's own four keys count too)
        assert_equal(reply["result"], 0)
        assert time.time() - start < 20

        self.log("one of 10,001 is refused as a parse error")
        reply = self.post(node, 10001)
        assert_equal(reply["error"]["code"], -32700)
        assert_equal(node.getblockcount(), 0)


if __name__ == "__main__":
    JsonKeyLimitTest().main()
