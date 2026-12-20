// The page logic, run with a stand-in for the page and the explorer.
import test from "node:test";
import assert from "node:assert/strict";
import "./browser-globals.mjs";
import { deriveAddress, openWallet } from "../wallet.js";

const PHRASE = "abandon abandon abandon abandon abandon abandon abandon abandon abandon abandon abandon about";

const elements = {};
const element = () => ({ textContent: "", value: "", className: "",
                         classList: { add() {}, remove() {}, toggle() {} }, appendChild() {} });
globalThis.document = { getElementById: (id) => (elements[id] ??= element()), createElement: element };
globalThis.location = { protocol: "http:", hostname: "localhost", reload() {} };

test("coins past the addresses an encrypted desktop wallet skips are found, within the rate limit", async () => {
  const seed = (await openWallet(PHRASE, "main", 1)).seed;
  const paid = (await deriveAddress(seed, 103, "main")).address;   // a pool of 100 was thrown away, then a few were used
  const asked = [];
  globalThis.fetch = async (url) => {
    asked.push(url);
    if (url === `/api/address/${paid}`)
      return { ok: true, status: 200, json: async () => ({ balance: 700000000, received: 700000000 }) };
    return { ok: false, status: 404 };
  };

  await import("../app.js");
  const $ = (id) => document.getElementById(id);
  $("mnemonic").value = PHRASE;
  $("network").value = "main";
  $("count").value = "20";
  await elements.openBtn.onclick();
  assert.equal(elements.totalBal.textContent, "7");

  await elements.maxBtn.onclick();          // looks for coins to spend: only at the address that was paid
  assert.deepEqual(asked.filter((u) => u.endsWith("/utxos")), [`/api/address/${paid}/utxos`]);
  assert.ok(asked.length <= 240, `${asked.length} requests`);
});
