#!/usr/bin/env python3
"""A SOCKS5 proxy that accepts the connection and never answers cannot hold the node for ever.

The connection to the proxy is read in blocking mode, with no time limit, so a proxy that said nothing held the caller until it
closed. For "addnode <node> onetry" the caller is the RPC server, and no RPC call was answered meanwhile, "stop" included. The
reply to the greeting now has 10 seconds, the reply to the connect request 20.
"""
import socket
import threading
import time

from test_framework import CorgiTestFramework, assert_equal, free_port, wait_until

PROXY_PORT = free_port()


class Socks5StalledTest(CorgiTestFramework):
    num_nodes = 1
    extra_args = [["-proxy=127.0.0.1:%d" % PROXY_PORT]]

    def run_test(self):
        node = self.nodes[0]
        srv = socket.socket()
        srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        srv.bind(("127.0.0.1", PROXY_PORT))
        srv.listen(5)
        held = []

        def accept():
            try:
                while True:
                    conn, _ = srv.accept()
                    held.append(conn)         # taken, read from by nobody, answered never
            except OSError:
                pass

        threading.Thread(target=accept, daemon=True).start()

        done = []

        def call():
            try:
                node.addnode("203.0.113.9:8333", "onetry")
            finally:
                done.append(time.time())

        self.log("asking the node to connect through a proxy that never answers")
        started = time.time()
        t = threading.Thread(target=call, daemon=True)
        t.start()
        try:
            wait_until(lambda: held, what="the proxy to be asked")
            wait_until(lambda: done, timeout=40, what="the call to come back (the proxy's reply has a time limit)")
            assert done[0] - started < 35, "the call took %.0fs" % (done[0] - started)
            self.log("the call came back after %.0fs, and the node answers" % (done[0] - started))
            assert_equal(node.getblockcount(), 0)
        finally:
            # let go of the node whatever happened: a proxy that closes ends a read that had no limit
            for c in held:
                c.close()
            srv.close()
            t.join(30)


if __name__ == "__main__":
    Socks5StalledTest().main()
