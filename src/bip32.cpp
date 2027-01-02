// Copyright (c) 2013 The Bitcoin Core developers
// Copyright (c) 2026 Corgicoin Developers
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include "bip32.h"

#include "base58.h"
#include "util.h"   // Hash160

#include <cstring>

#include <openssl/hmac.h>
#include <openssl/evp.h>
#include <openssl/bn.h>
#include <openssl/crypto.h>

namespace {

// secp256k1 group order n (the modulus for scalar key arithmetic).
const char* SECP256K1_ORDER_HEX =
    "FFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFEBAAEDCE6AF48A03BBFD25E8CD0364141";

bool HmacSha512(const unsigned char* key, int keylen,
                const unsigned char* data, int datalen,
                unsigned char out[64])
{
    unsigned int len = 64;
    return HMAC(EVP_sha512(), key, keylen, data, datalen, out, &len) != nullptr && len == 64;
}

// Big-endian 32-byte serialization of a BIGNUM, left-padded with zeros.
void BNToBytes32(const BIGNUM* bn, unsigned char out[32])
{
    memset(out, 0, 32);
    int n = BN_num_bytes(bn);
    if (n > 32) n = 32;
    BN_bn2bin(bn, out + (32 - n));
}

void WriteBE32(unsigned char* p, uint32_t x)
{
    p[0] = (x >> 24) & 0xff;
    p[1] = (x >> 16) & 0xff;
    p[2] = (x >> 8) & 0xff;
    p[3] = x & 0xff;
}

uint32_t ReadBE32(const unsigned char* p)
{
    return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) |
           (uint32_t(p[2]) << 8) | uint32_t(p[3]);
}

} // namespace

bool CExtKey::SetSeed(const unsigned char* seed, unsigned int nSeedLen, HmacSha512Fn hmac)
{
    if (hmac == nullptr)
        hmac = HmacSha512;
    // BIP32: a seed is between 128 and 512 bits
    if (seed == nullptr || nSeedLen < 16 || nSeedLen > 64)
        return false;
    static const unsigned char hashkey[] = {'B','i','t','c','o','i','n',' ','s','e','e','d'};
    unsigned char I[64];
    if (!hmac(hashkey, sizeof(hashkey), seed, (int)nSeedLen, I))
    {
        OPENSSL_cleanse(I, sizeof(I));
        return false;
    }

    // IL = 0 or IL >= n is not a key: the seed is refused and this key is left as it was (SetSecret throws for those)
    CKey masterKey;
    try
    {
        CSecret secret(I, I + 32);
        masterKey.SetSecret(secret, true); // HD keys are always compressed
    }
    catch (const key_error&)
    {
        OPENSSL_cleanse(I, sizeof(I));
        return false;
    }
    key = masterKey;
    memcpy(vchChainCode, I + 32, 32);
    nDepth = 0;
    nChild = 0;
    memset(vchFingerprint, 0, 4);
    OPENSSL_cleanse(I, sizeof(I));
    return true;
}

bool CExtKey::Derive(CExtKey& out, uint32_t nChildIn, HmacSha512Fn hmac) const
{
    if (hmac == nullptr)
        hmac = HmacSha512;
    // the depth is one byte: a key at depth 255 has no children (it would wrap to 0)
    if (nDepth == 255)
        return false;

    // Parent fingerprint = first 4 bytes of Hash160(parent compressed pubkey)
    CPubKey pub = key.GetPubKey();
    std::vector<unsigned char> pubbytes = pub.Raw();
    uint160 h = Hash160(pubbytes);
    // out is written only when the child is good: until then it is left alone
    unsigned char childFingerprint[4];
    memcpy(childFingerprint, &h, 4);

    // Build the HMAC data
    unsigned char data[37];
    bool fHardened = (nChildIn & BIP32_HARDENED) != 0;
    bool fCompressed = false;
    CSecret parentSecret = key.GetSecret(fCompressed);
    if (fHardened)
    {
        data[0] = 0x00;
        memcpy(data + 1, &parentSecret[0], 32);
    }
    else
    {
        // serP(point(k_par)) = the 33-byte compressed public key
        if (pubbytes.size() != 33)
            return false;
        memcpy(data, &pubbytes[0], 33);
    }
    WriteBE32(data + 33, nChildIn);

    unsigned char I[64];
    if (!hmac(vchChainCode, 32, data, 37, I))
    {
        OPENSSL_cleanse(I, sizeof(I));
        OPENSSL_cleanse(data, sizeof(data));
        return false;
    }

    // child key = (IL + parent key) mod n
    BN_CTX* ctx = BN_CTX_new();
    BIGNUM* n = nullptr;
    BN_hex2bn(&n, SECP256K1_ORDER_HEX);
    BIGNUM* il = BN_bin2bn(I, 32, nullptr);
    BIGNUM* kpar = BN_bin2bn(&parentSecret[0], 32, nullptr);
    BIGNUM* child = BN_new();

    bool ok = ctx != nullptr && n != nullptr && il != nullptr && kpar != nullptr && child != nullptr;
    // Invalid (negligible) if IL >= n or resulting key is zero
    if (ok && BN_cmp(il, n) >= 0)
        ok = false;
    if (ok && !BN_mod_add(child, il, kpar, n, ctx))
        ok = false;
    if (ok && BN_is_zero(child))
        ok = false;

    if (ok)
    {
        unsigned char childBytes[32];
        BNToBytes32(child, childBytes);
        CSecret childSecret(childBytes, childBytes + 32);
        try
        {
            CKey childKey;
            childKey.SetSecret(childSecret, true);
            out.key = childKey;
            out.nDepth = nDepth + 1;
            memcpy(out.vchFingerprint, childFingerprint, 4);
            out.nChild = nChildIn;
            memcpy(out.vchChainCode, I + 32, 32);
        }
        catch (const key_error&)
        {
            ok = false;
        }
        OPENSSL_cleanse(childBytes, sizeof(childBytes));
    }

    OPENSSL_cleanse(I, sizeof(I));
    OPENSSL_cleanse(data, sizeof(data));
    // IL is as good as the child key (IL plus the parent's key is the child's)
    BN_clear_free(child);
    BN_clear_free(kpar);
    BN_clear_free(il);
    BN_free(n);
    BN_CTX_free(ctx);
    return ok;
}

std::string CExtKey::ToBase58(const std::vector<unsigned char>& vchVersion) const
{
    // version(4) || depth(1) || fingerprint(4) || child(4) || chaincode(32) || 0x00||key(33)
    std::vector<unsigned char> v;
    v.insert(v.end(), vchVersion.begin(), vchVersion.end());
    v.push_back(nDepth);
    v.insert(v.end(), vchFingerprint, vchFingerprint + 4);
    unsigned char child[4];
    WriteBE32(child, nChild);
    v.insert(v.end(), child, child + 4);
    v.insert(v.end(), vchChainCode, vchChainCode + 32);
    v.push_back(0x00);
    bool fCompressed = false;
    CSecret secret = key.GetSecret(fCompressed);
    v.insert(v.end(), secret.begin(), secret.end());
    return EncodeBase58Check(v);
}

bool CExtKey::SetBase58(const std::string& str, std::vector<unsigned char>& vchVersionOut)
{
    std::vector<unsigned char> v;
    if (!DecodeBase58Check(str, v) || v.size() != 4 + 1 + 4 + 4 + 32 + 33)
        return false;
    const unsigned char* p = &v[4];
    // p[41] is the 0x00 private-key marker; p[42..73] is the 32-byte key. An xpub has the same length, and starts its
    // 33 bytes with 02 or 03: it is not a private key, and its x-coordinate is not a secret.
    if (p[41] != 0x00)
        return false;
    CKey newKey;
    try
    {
        CSecret secret(p + 42, p + 74);
        newKey.SetSecret(secret, true);
    }
    catch (const key_error&)
    {
        return false;
    }
    vchVersionOut.assign(v.begin(), v.begin() + 4);
    nDepth = p[0];
    memcpy(vchFingerprint, p + 1, 4);
    nChild = ReadBE32(p + 5);
    memcpy(vchChainCode, p + 9, 32);
    key = newKey;
    return true;
}

bool CExtKey::operator==(const CExtKey& b) const
{
    if (nDepth != b.nDepth || nChild != b.nChild)
        return false;
    if (memcmp(vchFingerprint, b.vchFingerprint, 4) != 0)
        return false;
    if (memcmp(vchChainCode, b.vchChainCode, 32) != 0)
        return false;
    bool c1 = false, c2 = false;
    return key.GetSecret(c1) == b.key.GetSecret(c2);
}
