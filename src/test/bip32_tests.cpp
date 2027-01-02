// Copyright (c) 2013-2026 The Bitcoin/Corgicoin developers
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <boost/test/unit_test.hpp>

#include "bip32.h"
#include "base58.h"
#include "util.h"   // ParseHex

#include <string>
#include <vector>

using namespace std;

// BIP32 private-side test vectors (the xprv column of the official vectors).
// Version bytes are Bitcoin mainnet (0x0488ADE4), per the BIP, so the base58
// strings match exactly.

static const vector<unsigned char> XPRV_VERSION = {0x04, 0x88, 0xAD, 0xE4};

struct Derivation { uint32_t child; const char* xprv; };

BOOST_AUTO_TEST_SUITE(bip32_tests)

static void TestVector(const string& seedhex, const vector<Derivation>& path)
{
    vector<unsigned char> seed = ParseHex(seedhex.c_str());
    CExtKey key;
    key.SetSeed(&seed[0], (unsigned int)seed.size());

    for (size_t i = 0; i < path.size(); i++)
    {
        if (i != 0)
        {
            CExtKey child;
            BOOST_CHECK(key.Derive(child, path[i].child));
            key = child;
        }
        BOOST_CHECK_EQUAL(key.ToBase58(XPRV_VERSION), string(path[i].xprv));

        // Round-trip the xprv back and confirm equality
        CExtKey decoded;
        vector<unsigned char> ver;
        BOOST_CHECK(decoded.SetBase58(path[i].xprv, ver));
        BOOST_CHECK(ver == XPRV_VERSION);
        BOOST_CHECK(decoded == key);
    }
}

BOOST_AUTO_TEST_CASE(bip32_vector1)
{
    // Official BIP32 Test Vector 1
    TestVector("000102030405060708090a0b0c0d0e0f", {
        {0, "xprv9s21ZrQH143K3QTDL4LXw2F7HEK3wJUD2nW2nRk4stbPy6cq3jPPqjiChkVvvNKmPGJxWUtg6LnF5kejMRNNU3TGtRBeJgk33yuGBxrMPHi"},
        {0x80000000, "xprv9uHRZZhk6KAJC1avXpDAp4MDc3sQKNxDiPvvkX8Br5ngLNv1TxvUxt4cV1rGL5hj6KCesnDYUhd7oWgT11eZG7XnxHrnYeSvkzY7d2bhkJ7"},
        {1, "xprv9wTYmMFdV23N2TdNG573QoEsfRrWKQgWeibmLntzniatZvR9BmLnvSxqu53Kw1UmYPxLgboyZQaXwTCg8MSY3H2EU4pWcQDnRnrVA1xe8fs"},
        {0x80000002, "xprv9z4pot5VBttmtdRTWfWQmoH1taj2axGVzFqSb8C9xaxKymcFzXBDptWmT7FwuEzG3ryjH4ktypQSAewRiNMjANTtpgP4mLTj34bhnZX7UiM"},
        {2, "xprvA2JDeKCSNNZky6uBCviVfJSKyQ1mDYahRjijr5idH2WwLsEd4Hsb2Tyh8RfQMuPh7f7RtyzTtdrbdqqsunu5Mm3wDvUAKRHSC34sJ7in334"},
        {1000000000, "xprvA41z7zogVVwxVSgdKUHDy1SKmdb533PjDz7J6N6mV6uS3ze1ai8FHa8kmHScGpWmj4WggLyQjgPie1rFSruoUihUZREPSL39UNdE3BBDu76"},
    });
}

BOOST_AUTO_TEST_CASE(bip32_determinism_and_serialization)
{
    // Same seed must always yield the same derivation (the HD guarantee),
    // and every serialized xprv must round-trip. No external strings, so no
    // transcription risk — vector1 already pins values to the official set.
    vector<unsigned char> seed = ParseHex("fffcf9f6f3f0edeae7e4e1dedbd8d5d2cfccc9c6c3c0bdbab7b4b1aeaba8a5a29f9c999693908d8a8784817e7b7875726f6c696663605d5a5754514e4b484542");
    const uint32_t path[] = {0u, 0xFFFFFFFFu, 1u, 0xFFFFFFFEu, 2u};

    auto derivePath = [&]() {
        CExtKey k; k.SetSeed(&seed[0], (unsigned int)seed.size());
        for (uint32_t c : path) { CExtKey child; BOOST_CHECK(k.Derive(child, c)); k = child; }
        return k;
    };

    CExtKey a = derivePath();
    CExtKey b = derivePath();
    BOOST_CHECK(a == b);                       // deterministic
    BOOST_CHECK_EQUAL((int)a.nDepth, 5);

    // Serialize -> deserialize -> re-serialize is stable (catches padding bugs)
    string s = a.ToBase58(XPRV_VERSION);
    CExtKey decoded; vector<unsigned char> ver;
    BOOST_CHECK(decoded.SetBase58(s, ver));
    BOOST_CHECK(decoded == a);
    BOOST_CHECK_EQUAL(decoded.ToBase58(XPRV_VERSION), s);
}

BOOST_AUTO_TEST_CASE(bip32_hardened_bit)
{
    vector<unsigned char> seed = ParseHex("000102030405060708090a0b0c0d0e0f");
    CExtKey m;
    m.SetSeed(&seed[0], (unsigned int)seed.size());

    // Hardened (0') and non-hardened (0) derivations must differ
    CExtKey hardened, normal;
    BOOST_CHECK(m.Derive(hardened, 0x80000000));
    BOOST_CHECK(m.Derive(normal, 0));
    BOOST_CHECK(!(hardened == normal));
    BOOST_CHECK_EQUAL((int)hardened.nDepth, 1);
    BOOST_CHECK_EQUAL(hardened.nChild, 0x80000000u);
}

static bool FailingHmac(const unsigned char*, int, const unsigned char*, int, unsigned char out[64])
{
    memset(out, 0xAA, 64);   // like a failed HMAC: whatever was in the buffer, not a hash
    return false;
}

BOOST_AUTO_TEST_CASE(bip32_fails_closed_when_hmac_fails)
{
    vector<unsigned char> seed = ParseHex("000102030405060708090a0b0c0d0e0f");
    CExtKey m;
    BOOST_CHECK(m.SetSeed(&seed[0], (unsigned int)seed.size()));
    const string before = m.ToBase58(XPRV_VERSION);

    // a master key must never be built from a failed HMAC, and the existing key is left alone
    vector<unsigned char> other = ParseHex("fffcf9f6f3f0edeae7e4e1dedbd8d5d2");
    BOOST_CHECK(!m.SetSeed(&other[0], (unsigned int)other.size(), FailingHmac));
    BOOST_CHECK_EQUAL(m.ToBase58(XPRV_VERSION), before);

    // nor a child
    CExtKey child;
    BOOST_CHECK(!m.Derive(child, 0, FailingHmac));
    BOOST_CHECK(!m.Derive(child, 0x80000000, FailingHmac));

    // the real primitive still works through the same calls
    BOOST_CHECK(m.Derive(child, 0));
}

// an HMAC whose left half is chosen by the test: the order n (not a key), or n - 1
static unsigned char g_il[32];
static bool FixedIL(const unsigned char*, int, const unsigned char*, int, unsigned char out[64])
{
    memcpy(out, g_il, 32);
    memset(out + 32, 0x11, 32);
    return true;
}

static void SetIL(const char* hex)
{
    vector<unsigned char> v = ParseHex(hex);
    BOOST_REQUIRE_EQUAL(v.size(), 32u);
    memcpy(g_il, &v[0], 32);
}

BOOST_AUTO_TEST_CASE(bip32_seed_length_and_invalid_master)
{
    vector<unsigned char> seed = ParseHex("000102030405060708090a0b0c0d0e0f");
    CExtKey m;
    BOOST_REQUIRE(m.SetSeed(&seed[0], (unsigned int)seed.size()));
    const string before = m.ToBase58(XPRV_VERSION);

    // BIP32: 128 to 512 bits
    vector<unsigned char> longseed(65, 0x42), shortseed(15, 0x42);
    BOOST_CHECK(!m.SetSeed(&longseed[0], 65));
    BOOST_CHECK(!m.SetSeed(&shortseed[0], 15));
    BOOST_CHECK(!m.SetSeed(&seed[0], 0));
    BOOST_CHECK(!m.SetSeed(nullptr, 16));
    BOOST_CHECK_EQUAL(m.ToBase58(XPRV_VERSION), before);
    vector<unsigned char> s16(16, 0x42), s64(64, 0x42);
    CExtKey a, b;
    BOOST_CHECK(a.SetSeed(&s16[0], 16));
    BOOST_CHECK(b.SetSeed(&s64[0], 64));

    // IL = n is not a key: refused (it used to throw out of SetSecret), and the key is as it was
    SetIL("FFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFEBAAEDCE6AF48A03BBFD25E8CD0364141");
    BOOST_CHECK(!m.SetSeed(&seed[0], (unsigned int)seed.size(), FixedIL));
    SetIL("0000000000000000000000000000000000000000000000000000000000000000");
    BOOST_CHECK(!m.SetSeed(&seed[0], (unsigned int)seed.size(), FixedIL));
    BOOST_CHECK_EQUAL(m.ToBase58(XPRV_VERSION), before);
}

BOOST_AUTO_TEST_CASE(bip32_failed_derive_leaves_the_output_alone)
{
    // a parent whose secret is 1: with IL = n - 1 the child is 0, which is not a key
    CExtKey parent;
    const vector<unsigned char> one = ParseHex("0000000000000000000000000000000000000000000000000000000000000001");
    parent.key.SetSecret(CSecret(one.begin(), one.end()), true);
    parent.nDepth = 3;
    vector<unsigned char> seed = ParseHex("000102030405060708090a0b0c0d0e0f");
    CExtKey out;
    BOOST_REQUIRE(out.SetSeed(&seed[0], (unsigned int)seed.size()));
    const string before = out.ToBase58(XPRV_VERSION);

    SetIL("FFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFEBAAEDCE6AF48A03BBFD25E8CD0364140");   // n - 1: child = 0
    BOOST_CHECK(!parent.Derive(out, 7, FixedIL));
    SetIL("FFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFEBAAEDCE6AF48A03BBFD25E8CD0364141");   // n: IL not below the order
    BOOST_CHECK(!parent.Derive(out, 7, FixedIL));
    BOOST_CHECK_EQUAL(out.ToBase58(XPRV_VERSION), before);

    // a child that is good is written whole
    SetIL("0000000000000000000000000000000000000000000000000000000000000005");
    BOOST_CHECK(parent.Derive(out, 7, FixedIL));
    BOOST_CHECK_EQUAL((int)out.nDepth, 4);
    BOOST_CHECK_EQUAL(out.nChild, 7u);

    // the depth is one byte: depth 255 has no children, and nothing wraps to 0
    CExtKey deep = parent;
    deep.nDepth = 255;
    CExtKey kid;
    BOOST_REQUIRE(kid.SetSeed(&seed[0], (unsigned int)seed.size()));
    const string kidBefore = kid.ToBase58(XPRV_VERSION);
    BOOST_CHECK(!deep.Derive(kid, 0));
    BOOST_CHECK_EQUAL(kid.ToBase58(XPRV_VERSION), kidBefore);
}

BOOST_AUTO_TEST_CASE(bip32_an_xpub_is_not_an_xprv)
{
    // the public extended key of BIP32 test vector 1, chain m: 78 bytes like an xprv, but its key part starts 02/03
    const string xpub = "xpub661MyMwAqRbcFtXgS5sYJABqqG9YLmC4Q1Rdap9gSE8NqtwybGhePY2gZ29ESFjqJoCu1Rupje8YtGqsefD265TMg7usUDFdp6W1EGMcet8";
    vector<unsigned char> seed = ParseHex("000102030405060708090a0b0c0d0e0f");
    CExtKey m;
    BOOST_REQUIRE(m.SetSeed(&seed[0], (unsigned int)seed.size()));
    const string before = m.ToBase58(XPRV_VERSION);

    vector<unsigned char> ver;
    BOOST_CHECK(!m.SetBase58(xpub, ver));
    BOOST_CHECK_EQUAL(m.ToBase58(XPRV_VERSION), before);

    // an xprv whose marker byte is not 0
    vector<unsigned char> raw;
    BOOST_REQUIRE(DecodeBase58Check(before, raw));
    BOOST_REQUIRE_EQUAL(raw.size(), 78u);
    BOOST_REQUIRE_EQUAL((int)raw[45], 0);
    raw[45] = 1;
    BOOST_CHECK(!m.SetBase58(EncodeBase58Check(raw), ver));
    // and one whose key is not below the order
    raw[45] = 0;
    vector<unsigned char> n = ParseHex("FFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFEBAAEDCE6AF48A03BBFD25E8CD0364141");
    copy(n.begin(), n.end(), raw.begin() + 46);
    BOOST_CHECK(!m.SetBase58(EncodeBase58Check(raw), ver));
    BOOST_CHECK_EQUAL(m.ToBase58(XPRV_VERSION), before);

    // the real thing still decodes
    CExtKey again;
    BOOST_CHECK(again.SetBase58(before, ver));
    BOOST_CHECK(again == m);
}

BOOST_AUTO_TEST_SUITE_END()
