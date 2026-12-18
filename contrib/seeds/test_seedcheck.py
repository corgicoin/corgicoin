#!/usr/bin/env python3
"""python3 contrib/seeds/test_seedcheck.py — seedcheck.py against a node faked on 127.0.0.1."""
import os
import socket
import struct
import sys
import tempfile
import threading
import unittest

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import makeseeds  # noqa: E402
import seedcheck  # noqa: E402

MAGIC = bytes.fromhex("c0c0c0c0")


def entry(ip, port):
    return struct.pack("<IQ", 0, 1) + b"\x00" * 10 + b"\xff\xff" + socket.inet_aton(ip) + struct.pack(">H", port)


def fake_node(server):
    while True:
        try:
            conn, _ = server.accept()
        except OSError:
            return
        with conn:
            try:
                while True:
                    header = makeseeds.read_exact(conn, 24)
                    command = header[4:16].rstrip(b"\x00")
                    makeseeds.read_exact(conn, struct.unpack("<I", header[16:20])[0])
                    if command == b"version":
                        body = struct.pack("<iQq", 70014, 1, 0) + b"\x00" * 52 + b"\x00" * 8 + makeseeds.varstr(b"/CorgiCoin:4/") + struct.pack("<i", 123)
                        conn.sendall(makeseeds.frame(MAGIC, "version", body))
                    elif command == b"getaddr":
                        conn.sendall(makeseeds.frame(MAGIC, "addr", bytes([2]) + entry("127.0.0.2", 1) + entry("10.1.2.3", 2)))
            except (OSError, ConnectionError):
                pass


class SeedCheckTest(unittest.TestCase):
    def setUp(self):
        self.server = socket.socket()
        self.server.bind(("127.0.0.1", 0))
        self.server.listen(8)
        self.port = self.server.getsockname()[1]
        threading.Thread(target=fake_node, args=(self.server,), daemon=True).start()

    def tearDown(self):
        self.server.close()

    def test_lists_are_read_from_the_node_source(self):
        names, addresses = seedcheck.read_seeds(os.path.join(os.path.dirname(__file__), "..", "..", "src", "net.cpp"))
        self.assertIn("seed1.corgicoin.co", names)
        self.assertIn("104.131.90.19", addresses)

    def test_a_node_is_checked_and_asked_for_addresses(self):
        result = seedcheck.check("127.0.0.1", self.port, MAGIC, 5)
        self.assertTrue(result["ok"], result)
        self.assertEqual(result["height"], 123)
        self.assertEqual(seedcheck.ask_addresses("127.0.0.1", self.port, MAGIC, 5), [("127.0.0.2", 1), ("10.1.2.3", 2)])

    def test_exit_status_says_whether_a_seed_answers(self):
        with tempfile.NamedTemporaryFile("w", suffix=".cpp", delete=False) as f:
            f.write('static const char *strDNSSeed[][2] = {\n};\nunsigned int pnSeed[] =\n{\n    0x0100007f,  // 127.0.0.1\n};\n')
        try:
            args = ["--net-cpp", f.name, "--timeout", "3", "--magic", MAGIC.hex()]
            self.assertEqual(seedcheck.main(args + ["--port", str(self.port)]), 0)
            self.server.close()
            self.assertEqual(seedcheck.main(args + ["--port", "1"]), 1)
        finally:
            os.unlink(f.name)


if __name__ == "__main__":
    unittest.main()
