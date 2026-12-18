// Run with:  node --experimental-global-webcrypto --test contrib/webwallet/tests/
// (Node 18 needs the flag for crypto.subtle; Node 19 and later have it.)
import test from "node:test";
import assert from "node:assert/strict";
import "./browser-globals.mjs";
import { validateMnemonicChecksum, hash160, toHex, openWallet } from "../wallet.js";
import { parseTransaction, verifiedValue, serialize, p2pkhScript, txid, buildAndSign, isImmature, COIN } from "../tx.js";
import { createHash } from "node:crypto";
import { readFileSync, readdirSync } from "node:fs";

const ABANDON12 = "abandon abandon abandon abandon abandon abandon abandon abandon abandon abandon abandon about";
const ABANDON24 = Array(23).fill("abandon").concat(["art"]).join(" ");

test("a valid phrase passes the checksum", async () => {
  assert.equal(await validateMnemonicChecksum(ABANDON12), true);
  assert.equal(await validateMnemonicChecksum(ABANDON24), true);
});

test("a phrase of valid words with a wrong one fails the checksum", async () => {
  assert.equal(await validateMnemonicChecksum(Array(12).fill("abandon").join(" ")), false);
  assert.equal(await validateMnemonicChecksum(ABANDON12.replace("about", "ability")), false);
  assert.equal(await validateMnemonicChecksum(ABANDON12.replace("abandon", "zoo")), false);
});

test("wrong lengths and unknown words fail", async () => {
  assert.equal(await validateMnemonicChecksum("abandon abandon"), false);
  assert.equal(await validateMnemonicChecksum(ABANDON12.replace("about", "notaword")), false);
  assert.equal(await validateMnemonicChecksum(""), false);
});

async function sampleTx(values) {
  const script = p2pkhScript(await hash160(new Uint8Array(33).fill(2)));
  const tx = {
    version: 1,
    vin: [{ txid: "11".repeat(32), vout: 0, script: new Uint8Array([1, 2, 3]) }],
    vout: values.map((v) => ({ value: v, script })),
    locktime: 0,
  };
  const raw = serialize(tx);
  return { hex: toHex(raw), id: await txid(raw), script };
}

test("the value comes from the transaction, and the transaction must be the one named", async () => {
  const { hex, id, script } = await sampleTx([150000000000n, 5n]);
  assert.equal(await verifiedValue(hex, { txid: id, vout: 0 }, script), 150000000000n);
  assert.equal(await verifiedValue(hex, { txid: id, vout: 1 }, script), 5n);
  // a server that sends some other transaction under this id
  const other = await sampleTx([1n]);
  await assert.rejects(verifiedValue(other.hex, { txid: id, vout: 0 }, script), /not /);
  // an output that is not there
  await assert.rejects(verifiedValue(hex, { txid: id, vout: 2 }, script), /no output/);
  // an output that pays another address
  await assert.rejects(verifiedValue(hex, { txid: id, vout: 0 }, p2pkhScript(new Uint8Array(20).fill(7))), /does not pay/);
});

test("bytes that are not exactly one transaction are refused", async () => {
  const { hex } = await sampleTx([10n]);
  await assert.rejects(parseTransaction(hex + "00"), /exactly one/);
  await assert.rejects(parseTransaction(hex.slice(0, -10)), /./);
  await assert.rejects(parseTransaction("zz"), /not hex/);
  await assert.rejects(parseTransaction(""), /not hex/);
  const parsed = await parseTransaction(hex);
  assert.equal(parsed.outputs.length, 1);
  assert.equal(parsed.outputs[0].value, 10n);
});

test("change too small to send back is shown as part of the fee", async () => {
  const w = await openWallet(ABANDON12, "main", 2);
  const [a, b] = w.accounts;
  a.utxos = [{ txid: "11".repeat(32), vout: 0, value: (12n * COIN + COIN / 2n).toString() }];
  const r = await buildAndSign({ accounts: [a], toAddr: b.address, amountSats: 11n * COIN, net: "main", changeAddr: b.address });
  assert.equal(r.change, 0n);
  assert.equal(r.fee, COIN + COIN / 2n);
  assert.equal(r.dropped, COIN / 2n);
});

test("a block reward is not spent before it matures", () => {
  assert.equal(isImmature({ coinbase: true, confirmations: 30 }), true);
  assert.equal(isImmature({ coinbase: true, confirmations: null }), true);
  assert.equal(isImmature({ coinbase: true, confirmations: 31 }), false);
  assert.equal(isImmature({ coinbase: false, confirmations: 1 }), false);
});

test("the vendored files are the ones that were checked", () => {
  const dir = new URL("../vendor/", import.meta.url);
  const listed = new Map(readFileSync(new URL("SHA256SUMS", dir), "utf8").trim().split("\n").map((l) => l.trim().split(/\s+/).reverse()));
  const files = readdirSync(dir).filter((n) => n !== "SHA256SUMS").sort();
  assert.deepEqual(files, [...listed.keys()].sort());
  for (const name of files) {
    const text = readFileSync(new URL(name, dir), "latin1").replace(/\r\n/g, "\n");      // as committed
    assert.equal(createHash("sha256").update(text, "latin1").digest("hex"), listed.get(name), name);
  }
});
