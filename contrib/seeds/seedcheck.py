#!/usr/bin/env python3
"""Health of the seed nodes: the DNS seeds and the hard-coded pnSeed[] of src/net.cpp.

    contrib/seeds/seedcheck.py [--crawl] [--json] [--net-cpp src/net.cpp] [--port 62556] [--magic c0c0c0c0]

Each DNS name is resolved and each address, resolved or hard-coded, is given a version handshake. With --crawl the nodes
that answer are also asked for the addresses they know, and those are probed too (one step out, at most --limit), which
gives candidates for makeseeds.py. Exit status 1 if a DNS seed does not resolve or no seed answers.
"""
import argparse
import json
import os
import re
import socket
import struct
import sys
import time
from concurrent.futures import ThreadPoolExecutor

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import makeseeds  # noqa: E402


def read_seeds(path):
    """(DNS names, hard-coded addresses) as src/net.cpp lists them."""
    with open(path, encoding="utf-8", errors="replace") as f:
        text = f.read()
    dns = re.search(r"strDNSSeed\[\]\[2\]\s*=\s*\{(.*?)\n\};", text, re.S)
    fixed = re.search(r"pnSeed\[\]\s*=\s*\{(.*?)\n\};", text, re.S)
    if not dns or not fixed:
        raise ValueError("the seed lists were not found in %s" % path)
    names = re.findall(r'\{\s*"[^"]*"\s*,\s*"([^"]+)"\s*\}', dns.group(1))
    # the array holds the address in network byte order, read as a little-endian number
    addresses = [socket.inet_ntoa(struct.pack("<I", int(x, 16))) for x in re.findall(r"^\s*(0x[0-9a-fA-F]+)", fixed.group(1), re.M)]
    return names, addresses


def parse_addr(body):
    """The IPv4 (address, port) pairs of an addr message."""
    if not body:
        return []
    n, i = body[0], 1
    if n == 0xfd:
        n, i = struct.unpack_from("<H", body, 1)[0], 3
    elif n > 0xfd:
        return []
    found = []
    for _ in range(min(n, 1000)):
        entry = body[i:i + 30]
        i += 30
        if len(entry) < 30:
            break
        ip = entry[12:28]
        if ip[:12] == b"\x00" * 10 + b"\xff\xff":
            found.append((socket.inet_ntoa(ip[12:]), struct.unpack(">H", entry[28:30])[0]))
    return found


def ask_addresses(host, port, magic, timeout):
    """Handshake, then getaddr. The addresses the node sent before the time ran out."""
    found = []
    with socket.create_connection((host, port), timeout=timeout) as sock:
        sock.settimeout(timeout)
        payload = (struct.pack("<iQq", makeseeds.PROTOCOL_VERSION, makeseeds.NODE_NETWORK, int(time.time())) + makeseeds.netaddr(host, port)
                   + makeseeds.netaddr("0.0.0.0", 0) + os.urandom(8) + makeseeds.varstr(b"/seedcheck:0.1/") + struct.pack("<i", 0))
        sock.sendall(makeseeds.frame(magic, "version", payload))
        deadline = time.time() + timeout
        try:
            while time.time() < deadline:
                header = makeseeds.read_exact(sock, 24)
                length = struct.unpack("<I", header[16:20])[0]
                if header[:4] != magic or length > 1 << 20:
                    break
                command = header[4:16].rstrip(b"\x00")
                body = makeseeds.read_exact(sock, length)
                if command == b"version":
                    sock.sendall(makeseeds.frame(magic, "verack") + makeseeds.frame(magic, "getaddr"))
                elif command == b"addr":
                    found += parse_addr(body)
                    if len(found) > 1:      # a lone entry is the node announcing itself; the answer is longer
                        break
        except (OSError, ConnectionError):
            pass
    return found


def check(host, port, magic, timeout):
    try:
        info = makeseeds.probe(host, port, magic, timeout)
    except (OSError, ConnectionError, TimeoutError, struct.error, IndexError) as e:
        return {"address": host, "ok": False, "problem": str(e) or type(e).__name__}
    result = {"address": host, "ok": True, "version": info["version"], "height": info["height"], "agent": info["subver"]}
    if "corgicoin" not in info["subver"].lower():
        result.update(ok=False, problem="user agent is not CorgiCoin")
    return result


def run(args):
    magic = bytes.fromhex(args.magic)
    names, fixed = read_seeds(args.net_cpp)
    report = {"dns": {}, "nodes": [], "problems": []}
    hosts = {a: "hard-coded" for a in fixed}
    for name in names:
        try:
            found = sorted({r[4][0] for r in socket.getaddrinfo(name, args.port, socket.AF_INET, socket.SOCK_STREAM)})
        except OSError as e:
            found = []
            report["problems"].append("DNS seed %s does not resolve: %s" % (name, e))
        report["dns"][name] = found
        for a in found:
            hosts.setdefault(a, name)

    with ThreadPoolExecutor(max_workers=16) as pool:
        report["nodes"] = list(pool.map(lambda h: dict(check(h, args.port, magic, args.timeout), source=hosts[h]), sorted(hosts)))
        if args.crawl:
            def ask(h):
                try:
                    return ask_addresses(h, args.port, magic, args.timeout)
                except (OSError, ConnectionError, struct.error):
                    return []
            answering = [n["address"] for n in report["nodes"] if n["ok"]]
            more = sorted({a for found in pool.map(ask, answering) for a, p in found if p == args.port} - set(hosts))[:args.limit]
            report["nodes"] += list(pool.map(lambda h: dict(check(h, args.port, magic, args.timeout), source="crawl"), more))

    if not any(n["ok"] for n in report["nodes"] if n["source"] != "crawl"):
        report["problems"].append("no seed answers")
    return report


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    root = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..")
    ap.add_argument("--net-cpp", default=os.path.join(root, "src", "net.cpp"))
    ap.add_argument("--port", type=int, default=62556)
    ap.add_argument("--magic", default="c0c0c0c0")
    ap.add_argument("--timeout", type=float, default=8.0)
    ap.add_argument("--crawl", action="store_true")
    ap.add_argument("--limit", type=int, default=200, help="most addresses found by crawling that are probed")
    ap.add_argument("--json", action="store_true")
    args = ap.parse_args(argv)
    report = run(args)
    if args.json:
        print(json.dumps(report, indent=2))
    else:
        for name, found in report["dns"].items():
            print("DNS %-28s %s" % (name, " ".join(found) or "(nothing)"))
        for n in report["nodes"]:
            detail = "height %d, protocol %d, %s" % (n["height"], n["version"], n["agent"]) if n["ok"] else n["problem"]
            print("%-4s %-16s %-24s %s" % ("ok" if n["ok"] else "DOWN", n["address"], n["source"], detail))
        for p in report["problems"]:
            print("PROBLEM: %s" % p)
    return 1 if report["problems"] else 0


if __name__ == "__main__":
    sys.exit(main())
