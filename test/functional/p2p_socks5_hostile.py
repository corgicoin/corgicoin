#!/usr/bin/env python3
"""A SOCKS5 proxy that answers with a hostile address length cannot make the node write past its buffer.

The reply to a connect request carries an address; for a domain name its length is one byte, and the node read it
through a signed char: 0x80 or more became a negative count, which recv() takes as a huge one, so a proxy that then
sent more than the 256-byte buffer holds overran it. The node now reads exactly the bytes the length byte says.
"""
import socket
import threading

from test_framework import CorgiTestFramework, free_port, wait_until

PROXY_PORT = free_port()


class Socks5HostileTest(CorgiTestFramework):
    num_nodes = 1
    extra_args = [["-proxy=127.0.0.1:%d" % PROXY_PORT]]

    def serve(self, srv, results):
        conn, _ = srv.accept()
        conn.settimeout(10)
        conn.recv(16)                       # greeting
        conn.sendall(b"\x05\x00")
        conn.recv(512)                      # connect request
        # success, then a domain-name address of "length" 0xff followed by far more than the node's 256-byte buffer
        conn.sendall(b"\x05\x00\x00\x03\xff" + b"A" * 4000)
        results.append("sent")
        try:
            conn.recv(1)
        except OSError:
            pass
        conn.close()

    def run_test(self):
        node = self.nodes[0]
        srv = socket.socket()
        srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        srv.bind(("127.0.0.1", PROXY_PORT))
        srv.listen(1)
        results = []
        t = threading.Thread(target=self.serve, args=(srv, results), daemon=True)
        t.start()
        self.log("asking the node to connect through a proxy that lies about the address length")
        node.addnode("203.0.113.9:8333", "onetry")
        wait_until(lambda: results, what="the proxy to be asked")
        # the node must still be up and answering after it
        for _ in range(3):
            assert node.getblockcount() == 0
        wait_until(lambda: "SOCKS5 connected" in open(node.debug_log, errors="replace").read(), what="the SOCKS5 reply to be read in full")
        srv.close()


if __name__ == "__main__":
    Socks5HostileTest().main()
