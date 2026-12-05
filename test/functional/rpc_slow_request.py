#!/usr/bin/env python3
"""A request has an overall time limit, not only a no-progress one.

-rpcservertimeout closed a connection that sent nothing for that long, but every byte restarted the clock, so a client
sending one byte every second held a connection slot for as long as it liked. A request now gets three times the timeout
from its first byte to its last.
"""
import socket
import time

from test_framework import CorgiTestFramework, RPC_PASS, RPC_USER, assert_equal

import base64
AUTH = "Basic " + base64.b64encode(("%s:%s" % (RPC_USER, RPC_PASS)).encode()).decode()


class SlowRequestTest(CorgiTestFramework):
    num_nodes = 1
    extra_args = [["-rpcservertimeout=2"]]

    def run_test(self):
        node = self.nodes[0]
        request = ("POST / HTTP/1.1\r\nHost: x\r\nAuthorization: %s\r\nContent-Length: 2\r\n\r\n{}" % AUTH).encode()
        s = socket.create_connection(("127.0.0.1", node.rpc_port), timeout=5)
        start = time.time()
        closed = False
        for i in range(len(request)):
            try:
                s.sendall(request[i:i + 1])
            except OSError:
                closed = True
                break
            time.sleep(1)
            s.settimeout(0.01)
            try:
                if s.recv(1) == b"":
                    closed = True
                    break
            except socket.timeout:
                pass
            except OSError:
                closed = True
                break
            if time.time() - start > 30:
                break
        elapsed = time.time() - start
        self.log("the node closed a one-byte-a-second request after %.1f s" % elapsed)
        assert closed, "the connection was still open after %.1f s" % elapsed
        assert elapsed < 12, elapsed
        # ordinary requests are untouched
        assert_equal(node.getblockcount(), 0)


if __name__ == "__main__":
    SlowRequestTest().main()
