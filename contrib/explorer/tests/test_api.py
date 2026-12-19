"""Tests for the explorer's public API: what a request may cost the node, and what a wallet may be told."""
import hashlib
import sys
import threading
from pathlib import Path

import pytest

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))
import explorer  # noqa: E402

B58 = "123456789ABCDEFGHJKLMNPQRSTUVWXYZabcdefghijkmnopqrstuvwxyz"


def b58check(version: int, payload: bytes) -> str:
    raw = bytes([version]) + payload
    raw += hashlib.sha256(hashlib.sha256(raw).digest()).digest()[:4]
    n = int.from_bytes(raw, "big")
    out = ""
    while n:
        n, r = divmod(n, 58)
        out = B58[r] + out
    return out


HASH = bytes(range(20))
ADDR = b58check(28, HASH)
TXID = "ab" * 32


class FakeRPC:
    def __init__(self):
        self.calls = []

    def call(self, method, *params):
        self.calls.append(method)
        if method == "getblockcount":
            return 120
        if method == "getrawtransaction":
            if params[0] == TXID:
                return "0100000000"
            raise RuntimeError("No information available about transaction")
        if method == "sendrawtransaction":
            return "cd" * 32
        raise AssertionError(method)


@pytest.fixture
def client(tmp_path):
    db = explorer.open_db(tmp_path / "e.db")
    db.execute("INSERT INTO blocks VALUES (100, 'h100', 1700000000, '1d00ffff', 1.0, 300, 1)")
    db.execute("INSERT INTO txs VALUES (?, 100, 0, 1700000000, 0)", (TXID,))
    db.execute("INSERT INTO outputs VALUES (?, 0, ?, 500000000, NULL)", (TXID, ADDR))
    db.commit()
    rpc = FakeRPC()
    app = explorer.create_app(rpc, tmp_path / "e.db")
    app.config["TESTING"] = True
    c = app.test_client()
    c.rpc = rpc
    c.db = db
    c.tmp = tmp_path
    return c


def test_script_for_address():
    assert explorer.script_for_address(ADDR) == "76a914" + HASH.hex() + "88ac"
    assert explorer.script_for_address(b58check(22, HASH)) == "a914" + HASH.hex() + "87"
    assert explorer.script_for_address(b58check(113, HASH)) == "76a914" + HASH.hex() + "88ac"
    assert explorer.script_for_address(b58check(99, HASH)) is None          # not a CorgiCoin prefix
    assert explorer.script_for_address(ADDR[:-1] + ("2" if ADDR[-1] != "2" else "3")) is None   # bad checksum
    assert explorer.script_for_address("not an address") is None
    assert explorer.script_for_address("") is None


def test_utxos_do_not_ask_the_node_for_each_coin(client):
    r = client.get(f"/api/address/{ADDR}/utxos")
    assert r.status_code == 200
    j = r.get_json()
    assert j["count"] == 1
    assert j["utxos"][0]["scriptPubKey"] == "76a914" + HASH.hex() + "88ac"
    assert j["utxos"][0]["confirmations"] == 21
    assert j["utxos"][0]["coinbase"] is False       # the web wallet holds back block rewards that have not matured
    assert "getrawtransaction" not in client.rpc.calls      # it used to make one node call per coin (up to 500)


def test_address_totals_cover_every_output_but_the_list_is_capped(client):
    for i in range(1, 700):
        client.db.execute("INSERT INTO outputs VALUES (?, ?, ?, 1000, ?)", (TXID, i, ADDR, "ee" * 32 if i % 2 else None))
    client.db.commit()
    j = client.get(f"/api/address/{ADDR}").get_json()
    assert len(j["outputs"]) == explorer.MAX_ADDRESS_ROWS
    assert j["truncated"] is True
    assert j["received"] == 500000000 + 699 * 1000
    unspent_small = len([i for i in range(1, 700) if i % 2 == 0])
    assert j["balance"] == 500000000 + unspent_small * 1000


def test_health_says_how_far_the_index_is_behind(client):
    r = client.get("/api/health")                        # the node says 120, the index has 100
    assert r.status_code == 503 and r.get_json()["lag"] == 20
    client.db.execute("INSERT INTO blocks VALUES (118, 'h118', 1700000000, '1d00ffff', 1.0, 300, 1)")
    client.db.commit()
    r = client.get("/api/health")
    assert r.status_code == 200 and r.get_json() == {"ok": True, "node_height": 120, "index_height": 118, "lag": 2}

    def down(method, *params):
        raise RuntimeError("refused")
    client.rpc.call = down
    r = client.get("/api/health")
    assert r.status_code == 503 and r.get_json()["ok"] is False


def test_rawtx(client):
    assert client.get(f"/api/rawtx/{TXID}").get_json()["hex"] == "0100000000"
    assert client.get("/api/rawtx/nothex").status_code == 400
    assert client.get("/api/rawtx/" + "00" * 32).status_code == 404


def test_broadcast_takes_only_a_transaction_sized_hex(client):
    post = lambda body: client.post("/api/broadcast", json={"hex": body})
    assert post("zz").status_code == 400
    assert post("abc").status_code == 400                       # odd length
    assert post("00" * 100_001).status_code == 400              # over 100 kB as a transaction
    assert client.post("/api/broadcast", data="0" * 600_000, content_type="text/plain").status_code == 413
    assert post("0100000000").status_code == 200


def test_broadcast_is_rate_limited(client):
    codes = [client.post("/api/broadcast", json={"hex": "0100000000"}).status_code for _ in range(15)]
    assert codes[:10] == [200] * 10
    assert 429 in codes[10:]


def test_wallet_page_has_a_content_security_policy(client):
    r = client.get("/wallet/")
    assert r.status_code == 200
    csp = r.headers["Content-Security-Policy"]
    assert "script-src 'self'" in csp and "'unsafe-inline'" not in csp.split("style-src")[0]
    assert r.headers["Cache-Control"] == "no-store"
    assert r.headers["X-Content-Type-Options"] == "nosniff"


def test_wallet_on_a_port_of_its_own(client):
    wallet = explorer.create_app(client.rpc, client.tmp / "e.db", wallet_only=True).test_client()
    assert wallet.get("/wallet/").status_code == 200
    assert "Content-Security-Policy" in wallet.get("/wallet/").headers
    assert wallet.get("/wallet/app.js").status_code == 200
    assert wallet.get("/corgi.png").status_code == 200
    assert wallet.get("/api/address/" + ADDR).status_code == 200
    assert wallet.get("/").headers["Location"].endswith("/wallet/")
    for path in ("/richlist", "/network", "/search?q=1", "/api/chaininfo", "/api/health", "/tx/" + TXID):
        assert wallet.get(path).status_code == 404, path

    main = explorer.create_app(client.rpc, client.tmp / "e.db", wallet_url="{scheme}://{host}:8081/wallet/").test_client()
    for path in ("/wallet", "/wallet/", "/wallet/app.js"):
        r = main.get(path, base_url="http://node.example:8080")
        assert (r.status_code, r.headers["Location"]) == (302, "http://node.example:8081/wallet/"), path
    r = main.get("/wallet/", base_url="http://[::1]:8080")
    assert r.headers["Location"] == "http://[::1]:8081/wallet/"
    assert main.get("/richlist").status_code == 200


def test_wallet_page_loads_nothing_from_elsewhere(client):
    r = client.get("/wallet/")
    assert "//fonts." not in r.get_data(as_text=True) and "https://" not in r.headers["Content-Security-Policy"]
    assert client.get("/wallet/fonts/fonts.css").status_code == 200
    assert client.get("/wallet/fonts/bungee-400.ttf").data[:4] == b"\x00\x01\x00\x00"


def test_network_page_numbers_the_peers_instead_of_naming_them(tmp_path):
    class PeerRPC(FakeRPC):
        def call(self, method, *params):
            if method == "getnetworkinfo":
                return {"version": 1, "connections": 2}
            if method == "getpeerinfo":
                return [{"addr": "203.0.113.7:62556", "subver": "/CorgiCoin:4.8.0/", "startingheight": 100, "pingtime": 0.05},
                        {"addr": "198.51.100.9:62556", "subver": "/CorgiCoin:4.8.0/", "startingheight": 101, "pingtime": 0.07}]
            if method == "getrawmempool":
                return []
            return super().call(method, *params)

    explorer.open_db(tmp_path / "e.db").close()
    hidden = explorer.create_app(PeerRPC(), tmp_path / "e.db")
    body = hidden.test_client().get("/network").get_data(as_text=True)
    assert "203.0.113.7" not in body and "198.51.100.9" not in body
    assert "peer 1" in body and "peer 2" in body and "/CorgiCoin:4.8.0/" in body

    shown = explorer.create_app(PeerRPC(), tmp_path / "e.db", show_peer_addresses=True)
    body = shown.test_client().get("/network").get_data(as_text=True)
    assert "203.0.113.7:62556" in body


def _block_rpc(fail_with=None):
    class R:
        def call(self, method, *params):
            if method == "getblockhash":
                return "h%d" % params[0]
            if method == "getblock":
                return {"hash": params[0], "time": 1, "bits": "1e0ffff0", "difficulty": 1.0, "size": 100, "tx": ["a" * 64, "b" * 64]}
            if method == "getrawtransaction":
                if params[0] == "b" * 64 and fail_with is not None:
                    raise fail_with
                return {"vin": [{"coinbase": "00"}], "vout": [{"n": 0, "value": 1.0, "scriptPubKey": {"hex": "51", "addresses": ["x"]}}]}
            raise AssertionError(method)
    return R()


def test_a_transient_node_error_is_not_stored_as_a_transaction_without_outputs(tmp_path):
    db = explorer.open_db(tmp_path / "e.db")
    idx = explorer.Indexer(_block_rpc(explorer.RPCError("RPC getrawtransaction: busy", -28)), tmp_path / "e.db")
    with pytest.raises(explorer.RPCError):
        idx.index_block(db, 5)
    # nothing of the block was kept, not even the transaction before the failing one
    assert db.execute("SELECT COUNT(*) FROM txs").fetchone()[0] == 0
    assert db.execute("SELECT COUNT(*) FROM blocks").fetchone()[0] == 0
    # and indexing it again once the node answers gives the whole block
    explorer.Indexer(_block_rpc(), tmp_path / "e.db").index_block(db, 5)
    assert db.execute("SELECT COUNT(*) FROM outputs").fetchone()[0] == 2


def test_only_the_genesis_transaction_gets_the_no_outputs_fallback(tmp_path):
    db = explorer.open_db(tmp_path / "e.db")
    missing = explorer.RPCError("RPC getrawtransaction: No information available about transaction", -5)
    idx = explorer.Indexer(_block_rpc(missing), tmp_path / "e.db")
    idx.index_block(db, 0)
    assert db.execute("SELECT COUNT(*) FROM txs").fetchone()[0] == 2
    with pytest.raises(explorer.RPCError):
        idx.index_block(db, 7)


def test_expensive_pages_are_cached_and_limited(client):
    client.rpc.call = lambda method, *p: (client.rpc.calls.append(method), [] if method != "getnetworkinfo" else {})[1]
    first = client.get("/network")
    assert first.status_code == 200
    calls = len(client.rpc.calls)
    assert client.get("/network").get_data() == first.get_data()
    assert len(client.rpc.calls) == calls                       # shown again without asking the node

    assert client.get("/richlist").status_code == 200
    client.db.execute("DELETE FROM outputs")
    client.db.commit()
    assert ADDR in client.get("/richlist").get_data(as_text=True)     # the page of a moment ago, not another scan

    codes = [client.get("/richlist").status_code for _ in range(explorer.RATE_LIMITS["page"])]
    assert codes[-1] == 429
    assert client.get("/").status_code != 429                   # the other pages are not counted


def test_each_thread_has_its_own_rpc_session():
    rpc = explorer.CorgiRPC("http://127.0.0.1:1", "u", "p")
    mine = rpc.session
    assert rpc.session is mine
    other = []
    t = threading.Thread(target=lambda: other.append(rpc.session))
    t.start()
    t.join()
    assert other[0] is not mine and other[0].auth == ("u", "p")
