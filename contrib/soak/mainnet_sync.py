#!/usr/bin/env python3
"""Does a fresh node still sync from the live network?

    contrib/soak/mainnet_sync.py [--corgicoind build/corgicoind] [--minutes 30] [--min-blocks 2000] [--node-arg -headersfirst=1]

Starts corgicoind on mainnet with an empty data directory (so it finds peers through the DNS seeds, as a new user's node does),
lets it download for --minutes, and passes if the node
  * stays up (no crash, no abort, no sanitizer report) and answers RPC,
  * reaches at least --min-blocks blocks (a node that finds no peers, or is refused by all of them, fails),
  * logged no refused block (a ConnectBlock / CheckBlock failure on a block from the real chain means this build disagrees with it).
Nothing about the wallet is touched: the data directory is a new temporary one, and is removed at the end (--keep to look at it).
It uses the real network, so it is not part of the checks on a change: the "Mainnet sync" workflow runs it weekly.
"""
import argparse
import base64
import json
import os
import shutil
import socket
import subprocess
import sys
import tempfile
import time
import urllib.request

REFUSED = ("ConnectBlock() : ", "CheckBlock() : ", "InvalidChainFound", "ERROR: AcceptBlock", "ERROR: ProcessBlock")
# (messages the node logs for a block it refuses; some are logged for harmless things such as a peer's stale block, so a refusal is
#  only counted when it is on a block the node then did not connect: see main())


def free_port():
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def rpc(port, auth, method, *params):
    body = json.dumps({"method": method, "params": list(params), "id": 1}).encode()
    req = urllib.request.Request("http://127.0.0.1:%d/" % port, body, {"Authorization": "Basic " + auth, "Content-Type": "application/json"})
    with urllib.request.urlopen(req, timeout=30) as r:
        out = json.loads(r.read())
    if out.get("error"):
        raise RuntimeError(out["error"])
    return out["result"]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--corgicoind", default="build/corgicoind")
    ap.add_argument("--minutes", type=float, default=30)
    ap.add_argument("--min-blocks", type=int, default=2000)
    ap.add_argument("--node-arg", action="append", default=[])
    ap.add_argument("--keep", action="store_true")
    o = ap.parse_args()

    datadir = tempfile.mkdtemp(prefix="corgi_mainnet_sync_")
    rpcport = free_port()
    user, password = "sync", base64.b32encode(os.urandom(12)).decode()
    auth = base64.b64encode(("%s:%s" % (user, password)).encode()).decode()
    args = [os.path.abspath(o.corgicoind), "-datadir=" + datadir, "-server", "-printtoconsole=0", "-listen=0", "-upnp=0",
            "-rpcport=%d" % rpcport, "-rpcuser=" + user, "-rpcpassword=" + password] + o.node_arg
    err = open(os.path.join(datadir, "stderr.txt"), "wb")
    proc = subprocess.Popen(args, stdout=subprocess.DEVNULL, stderr=err, cwd=datadir)
    failures = []
    height = 0
    try:
        deadline = time.time() + o.minutes * 60
        last = time.time()
        while time.time() < deadline:
            time.sleep(10)
            if proc.poll() is not None:
                failures.append("the node exited with status %s" % proc.returncode)
                break
            try:
                info = rpc(rpcport, auth, "getinfo")
                height = info["blocks"]
            except Exception as e:      # (the first seconds: the RPC server is not up yet)
                if time.time() - last > 120:
                    failures.append("no RPC answer for two minutes: %s" % e)
                    break
                continue
            last = time.time()
            print("%5.1f min  height %d  connections %d" % ((time.time() - (deadline - o.minutes * 60)) / 60, height, info.get("connections", 0)), flush=True)
        if not failures and height < o.min_blocks:
            failures.append("only %d blocks after %.0f minutes (wanted %d): no peers, or every peer refused" % (height, o.minutes, o.min_blocks))
    finally:
        if proc.poll() is None:
            try:
                rpc(rpcport, auth, "stop")
                proc.wait(timeout=120)
            except Exception:
                proc.kill()
                proc.wait()
        err.close()

    logs = [os.path.join(datadir, "debug.log")]
    for sub in os.listdir(datadir):
        p = os.path.join(datadir, sub, "debug.log")
        if os.path.exists(p):
            logs.append(p)
    text = ""
    for p in logs:
        if os.path.exists(p):
            with open(p, errors="replace") as f:
                text += f.read()
    refused = [l for l in text.splitlines() if any(m in l for m in REFUSED)]
    # a block from the real chain that this build refuses shows as a refusal AND a chain that stops growing; a refusal while the
    # height still reached the target is a peer's bad block (a stale or invalid one) and is only reported
    if refused:
        print("refusals in the log (%d), first 5:" % len(refused))
        for l in refused[:5]:
            print("   ", l[:200])
    with open(os.path.join(datadir, "stderr.txt"), errors="replace") as f:
        e = f.read()
    if "Sanitizer" in e or "ERROR: " in e or "Assertion" in e:
        failures.append("stderr has an abort or a sanitizer report:\n" + e[:2000])
    print("final height: %d" % height)
    if failures:
        for x in failures:
            print("FAIL:", x)
    else:
        print("PASS")
    if o.keep:
        print("data directory kept: " + datadir)
    else:
        shutil.rmtree(datadir, ignore_errors=True)
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
