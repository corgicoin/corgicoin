// Copyright (c) 2009-2012 The Bitcoin developers
// Copyright (c) 2011-2012 Litecoin Developers
// Copyright (c) 2013 Dogecoin Developers
// Copyright (c) 2014-2026 Corgicoin Developers
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <map>

#include <openssl/ecdsa.h>
#include <openssl/obj_mac.h>
#ifdef USE_LIBSECP256K1
#include <secp256k1.h>
#endif

#include "key.h"

// Generate a private key from just the secret parameter
int EC_KEY_regenerate_key(EC_KEY *eckey, BIGNUM *priv_key)
{
    int ok = 0;
    BN_CTX *ctx = nullptr;
    EC_POINT *pub_key = nullptr;

    if (!eckey) return 0;

    const EC_GROUP *group = EC_KEY_get0_group(eckey);

    if ((ctx = BN_CTX_new()) == nullptr)
        goto err;

    pub_key = EC_POINT_new(group);

    if (pub_key == nullptr)
        goto err;

    if (!EC_POINT_mul(group, pub_key, priv_key, nullptr, nullptr, ctx))
        goto err;

    EC_KEY_set_private_key(eckey,priv_key);
    EC_KEY_set_public_key(eckey,pub_key);

    ok = 1;

err:

    if (pub_key)
        EC_POINT_free(pub_key);
    if (ctx != nullptr)
        BN_CTX_free(ctx);

    return(ok);
}

// Perform ECDSA key recovery (see SEC1 4.1.6) for curves over (mod p)-fields
// recid selects which key is recovered
// if check is nonzero, additional checks are performed
int ECDSA_SIG_recover_key_GFp(EC_KEY *eckey, ECDSA_SIG *ecsig, const unsigned char *msg, int msglen, int recid, int check)
{
    if (!eckey) return 0;

    int ret = 0;
    BN_CTX *ctx = nullptr;

    BIGNUM *x = nullptr;
    BIGNUM *e = nullptr;
    BIGNUM *order = nullptr;
    BIGNUM *sor = nullptr;
    BIGNUM *eor = nullptr;
    BIGNUM *field = nullptr;
    EC_POINT *R = nullptr;
    EC_POINT *O = nullptr;
    EC_POINT *Q = nullptr;
    BIGNUM *rr = nullptr;
    BIGNUM *zero = nullptr;
    int n = 0;
    int i = recid / 2;

    const EC_GROUP *group = EC_KEY_get0_group(eckey);
    if ((ctx = BN_CTX_new()) == nullptr) { ret = -1; goto err; }
    BN_CTX_start(ctx);
    order = BN_CTX_get(ctx);
    if (!EC_GROUP_get_order(group, order, ctx)) { ret = -2; goto err; }
    x = BN_CTX_get(ctx);
    if (!BN_copy(x, order)) { ret=-1; goto err; }
    if (!BN_mul_word(x, i)) { ret=-1; goto err; }

    const BIGNUM *sig_r, *sig_s;
    ECDSA_SIG_get0(ecsig, &sig_r, &sig_s);
    if (!BN_add(x, x, sig_r)) { ret=-1; goto err; }
    field = BN_CTX_get(ctx);
    if (!EC_GROUP_get_curve_GFp(group, field, nullptr, nullptr, ctx)) { ret=-2; goto err; }
    if (BN_cmp(x, field) >= 0) { ret=0; goto err; }
    if ((R = EC_POINT_new(group)) == nullptr) { ret = -2; goto err; }
    if (!EC_POINT_set_compressed_coordinates_GFp(group, R, x, recid % 2, ctx)) { ret=0; goto err; }
    if (check)
    {
        if ((O = EC_POINT_new(group)) == nullptr) { ret = -2; goto err; }
        if (!EC_POINT_mul(group, O, nullptr, R, order, ctx)) { ret=-2; goto err; }
        if (!EC_POINT_is_at_infinity(group, O)) { ret = 0; goto err; }
    }
    if ((Q = EC_POINT_new(group)) == nullptr) { ret = -2; goto err; }
    n = EC_GROUP_get_degree(group);
    e = BN_CTX_get(ctx);
    if (!BN_bin2bn(msg, msglen, e)) { ret=-1; goto err; }
    if (8*msglen > n) BN_rshift(e, e, 8-(n & 7));
    zero = BN_CTX_get(ctx);
    BN_zero(zero);
    if (!BN_mod_sub(e, zero, e, order, ctx)) { ret=-1; goto err; }
    rr = BN_CTX_get(ctx);

    if (!BN_mod_inverse(rr, sig_r, order, ctx)) { ret=-1; goto err; }
    sor = BN_CTX_get(ctx);
    if (!BN_mod_mul(sor, sig_s, rr, order, ctx)) { ret=-1; goto err; }
    eor = BN_CTX_get(ctx);
    if (!BN_mod_mul(eor, e, rr, order, ctx)) { ret=-1; goto err; }
    if (!EC_POINT_mul(group, Q, eor, R, sor, ctx)) { ret=-2; goto err; }
    if (!EC_KEY_set_public_key(eckey, Q)) { ret=-2; goto err; }

    ret = 1;

err:
    if (ctx) {
        BN_CTX_end(ctx);
        BN_CTX_free(ctx);
    }
    if (R != nullptr) EC_POINT_free(R);
    if (O != nullptr) EC_POINT_free(O);
    if (Q != nullptr) EC_POINT_free(Q);
    return ret;
}

void CKey::SetCompressedPubKey()
{
    EC_KEY_set_conv_form(pkey, POINT_CONVERSION_COMPRESSED);
    fCompressedPubKey = true;
}

void CKey::Reset()
{
    fCompressedPubKey = false;
    if (pkey != nullptr)
        EC_KEY_free(pkey);
    pkey = EC_KEY_new_by_curve_name(NID_secp256k1);
    if (pkey == nullptr)
        throw key_error("CKey::CKey() : EC_KEY_new_by_curve_name failed");
    fSet = false;
}

CKey::CKey()
{
    pkey = nullptr;
    Reset();
}

CKey::CKey(const CKey& b)
{
    pkey = EC_KEY_dup(b.pkey);
    if (pkey == nullptr)
        throw key_error("CKey::CKey(const CKey&) : EC_KEY_dup failed");
    fSet = b.fSet;
    fCompressedPubKey = b.fCompressedPubKey;
}

CKey& CKey::operator=(const CKey& b)
{
    if (!EC_KEY_copy(pkey, b.pkey))
        throw key_error("CKey::operator=(const CKey&) : EC_KEY_copy failed");
    fSet = b.fSet;
    fCompressedPubKey = b.fCompressedPubKey;
    return (*this);
}

CKey::~CKey() noexcept
{
    EC_KEY_free(pkey);
}

bool CKey::IsNull() const
{
    return !fSet;
}

bool CKey::IsCompressed() const
{
    return fCompressedPubKey;
}

void CKey::MakeNewKey(bool fCompressed)
{
    if (!EC_KEY_generate_key(pkey))
        throw key_error("CKey::MakeNewKey() : EC_KEY_generate_key failed");
    if (fCompressed)
        SetCompressedPubKey();
    fSet = true;
}

bool CKey::SetPrivKey(const CPrivKey& vchPrivKey)
{
    if (vchPrivKey.empty())
        return false;
    const unsigned char* pbegin = &vchPrivKey[0];
    if (!d2i_ECPrivateKey(&pkey, &pbegin, vchPrivKey.size()))
    {
        // d2i reuses the key it is given, and may have changed it before it gave up
        fSet = false;
        return false;
    }
    fSet = true;
    return true;
}

bool CKey::SetSecret(const CSecret& vchSecret, bool fCompressed)
{
    EC_KEY_free(pkey);
    pkey = EC_KEY_new_by_curve_name(NID_secp256k1);
    // the old key is gone: whatever happens below, the object must not claim to hold it
    fSet = false;
    if (pkey == nullptr)
        throw key_error("CKey::SetSecret() : EC_KEY_new_by_curve_name failed");
    if (vchSecret.size() != 32)
        throw key_error("CKey::SetSecret() : secret must be 32 bytes");
    BIGNUM *bn = BN_bin2bn(&vchSecret[0],32,BN_new());
    if (bn == nullptr)
        throw key_error("CKey::SetSecret() : BN_bin2bn failed");
    // A private key is a number from 1 to n-1. Zero and anything from n up are not keys (zero would be the point at
    // infinity), however well-formed the encoding around them looks.
    const EC_GROUP* group = EC_KEY_get0_group(pkey);
    const BIGNUM* order = group ? EC_GROUP_get0_order(group) : nullptr;
    if (order == nullptr)
    {
        BN_clear_free(bn);
        throw key_error("CKey::SetSecret() : no curve order");
    }
    if (BN_is_zero(bn) || BN_cmp(bn, order) >= 0)
    {
        BN_clear_free(bn);
        throw key_error("CKey::SetSecret() : secret out of range");
    }
    if (!EC_KEY_regenerate_key(pkey,bn))
    {
        BN_clear_free(bn);
        throw key_error("CKey::SetSecret() : EC_KEY_regenerate_key failed");
    }
    BN_clear_free(bn);
    fSet = true;
    if (fCompressed || fCompressedPubKey)
        SetCompressedPubKey();
    return true;
}

CSecret CKey::GetSecret(bool &fCompressed) const
{
    CSecret vchRet;
    vchRet.resize(32);
    const BIGNUM *bn = EC_KEY_get0_private_key(pkey);
    if (bn == nullptr)
        throw key_error("CKey::GetSecret() : EC_KEY_get0_private_key failed");
    int nBytes = BN_num_bytes(bn);
    int n=BN_bn2bin(bn,vchRet.data() + (32 - nBytes));   // a zero secret has nBytes == 0: do not index vchRet[32]
    if (n != nBytes)
        throw key_error("CKey::GetSecret(): BN_bn2bin failed");
    fCompressed = fCompressedPubKey;
    return vchRet;
}

CPrivKey CKey::GetPrivKey() const
{
    int nSize = i2d_ECPrivateKey(pkey, nullptr);
    if (!nSize)
        throw key_error("CKey::GetPrivKey() : i2d_ECPrivateKey failed");
    CPrivKey vchPrivKey(nSize, 0);
    unsigned char* pbegin = &vchPrivKey[0];
    if (i2d_ECPrivateKey(pkey, &pbegin) != nSize)
        throw key_error("CKey::GetPrivKey() : i2d_ECPrivateKey returned unexpected size");
    return vchPrivKey;
}

bool CKey::SetPubKey(const CPubKey& vchPubKey)
{
    if (vchPubKey.vchPubKey.empty())
        return false;
    const unsigned char* pbegin = &vchPubKey.vchPubKey[0];
    if (!o2i_ECPublicKey(&pkey, &pbegin, vchPubKey.vchPubKey.size()))
        return false;
    fSet = true;
    fCompressedPubKey = false;   // o2i_ECPublicKey took the form from the encoding; keep our flag in step
    if (vchPubKey.vchPubKey.size() == 33)
        SetCompressedPubKey();
    return true;
}

CPubKey CKey::GetPubKey() const
{
    int nSize = i2o_ECPublicKey(pkey, nullptr);
    if (!nSize)
        throw key_error("CKey::GetPubKey() : i2o_ECPublicKey failed");
    std::vector<unsigned char> vchPubKey(nSize, 0);
    unsigned char* pbegin = &vchPubKey[0];
    if (i2o_ECPublicKey(pkey, &pbegin) != nSize)
        throw key_error("CKey::GetPubKey() : i2o_ECPublicKey returned unexpected size");
    return CPubKey(vchPubKey);
}

bool CKey::Sign(uint256 hash, std::vector<unsigned char>& vchSig)
{
    vchSig.clear();
    ECDSA_SIG* sig = ECDSA_do_sign((unsigned char*)&hash, sizeof(hash), pkey);
    if (sig == nullptr)
        return false;

    // (r, s) and (r, n - s) both verify. OpenSSL picks either at random; always emit the lower S, so a third party
    // cannot re-encode a signed transaction under another txid by flipping it (and so the signature is accepted
    // under the low-S relay policy)
    const BIGNUM *sig_r, *sig_s;
    ECDSA_SIG_get0(sig, &sig_r, &sig_s);
    const EC_GROUP* group = EC_KEY_get0_group(pkey);
    const BIGNUM* order = group ? EC_GROUP_get0_order(group) : nullptr;
    if (order != nullptr)
    {
        BIGNUM* halfOrder = BN_dup(order);
        if (halfOrder == nullptr || !BN_rshift1(halfOrder, halfOrder))
        {
            BN_free(halfOrder);
            ECDSA_SIG_free(sig);
            return false;
        }
        if (BN_cmp(sig_s, halfOrder) > 0)
        {
            BIGNUM* newR = BN_dup(sig_r);
            BIGNUM* newS = BN_new();
            if (newR == nullptr || newS == nullptr || !BN_sub(newS, order, sig_s) || !ECDSA_SIG_set0(sig, newR, newS))
            {
                BN_free(newR);
                BN_free(newS);
                BN_free(halfOrder);
                ECDSA_SIG_free(sig);
                return false;
            }
        }
        BN_free(halfOrder);
    }

    const int nSize = i2d_ECDSA_SIG(sig, nullptr);
    if (nSize <= 0)
    {
        ECDSA_SIG_free(sig);
        return false;
    }
    vchSig.resize(nSize);
    unsigned char* pbegin = &vchSig[0];
    const int nWritten = i2d_ECDSA_SIG(sig, &pbegin);
    ECDSA_SIG_free(sig);
    if (nWritten != nSize)
    {
        vchSig.clear();
        return false;
    }
    return true;
}

// create a compact signature (65 bytes), which allows reconstructing the used public key
// The format is one header byte, followed by two times 32 bytes for the serialized r and s values.
// The header byte: 0x1B = first key with even y, 0x1C = first key with odd y,
//                  0x1D = second key with even y, 0x1E = second key with odd y
bool CKey::SignCompact(uint256 hash, std::vector<unsigned char>& vchSig)
{
    bool fOk = false;
    ECDSA_SIG *sig = ECDSA_do_sign((unsigned char*)&hash, sizeof(hash), pkey);
    if (sig==nullptr)
        return false;
    const BIGNUM *sig_r, *sig_s;
    ECDSA_SIG_get0(sig, &sig_r, &sig_s);
    vchSig.clear();
    vchSig.resize(65,0);
    int nBitsR = BN_num_bits(sig_r);
    int nBitsS = BN_num_bits(sig_s);
    if (nBitsR <= 256 && nBitsS <= 256)
    {
        int nRecId = -1;
        for (int i=0; i<4; i++)
        {
            CKey keyRec;
            keyRec.fSet = true;
            if (fCompressedPubKey)
                keyRec.SetCompressedPubKey();
            if (ECDSA_SIG_recover_key_GFp(keyRec.pkey, sig, (unsigned char*)&hash, sizeof(hash), i, 1) == 1)
                if (keyRec.GetPubKey() == this->GetPubKey())
                {
                    nRecId = i;
                    break;
                }
        }

        if (nRecId == -1)
        {
            ECDSA_SIG_free(sig);
            throw key_error("CKey::SignCompact() : unable to construct recoverable key");
        }

        vchSig[0] = nRecId+27+(fCompressedPubKey ? 4 : 0);
        BN_bn2bin(sig_r,&vchSig[33-(nBitsR+7)/8]);
        BN_bn2bin(sig_s,&vchSig[65-(nBitsS+7)/8]);
        fOk = true;
    }
    ECDSA_SIG_free(sig);
    return fOk;
}

// reconstruct public key from a compact signature
// This is only slightly more CPU intensive than just verifying it.
// If this function succeeds, the recovered public key is guaranteed to be valid
// (the signature is a valid signature of the given data for that key)
bool CKey::SetCompactSignature(uint256 hash, const std::vector<unsigned char>& vchSig)
{
    if (vchSig.size() != 65)
        return false;
    int nV = vchSig[0];
    if (nV<27 || nV>=35)
        return false;
    ECDSA_SIG *sig = ECDSA_SIG_new();
    BIGNUM *bn_r = BN_bin2bn(&vchSig[1],32,nullptr);
    BIGNUM *bn_s = BN_bin2bn(&vchSig[33],32,nullptr);
    if (sig == nullptr || bn_r == nullptr || bn_s == nullptr || !ECDSA_SIG_set0(sig, bn_r, bn_s))
    {
        // ECDSA_SIG_set0 only takes ownership of r and s when it succeeds
        BN_free(bn_r);
        BN_free(bn_s);
        ECDSA_SIG_free(sig);
        return false;
    }

    EC_KEY_free(pkey);
    pkey = EC_KEY_new_by_curve_name(NID_secp256k1);
    if (pkey == nullptr)
    {
        ECDSA_SIG_free(sig);
        throw key_error("CKey::SetCompactSignature() : EC_KEY_new_by_curve_name failed");
    }
    // a new, uncompressed key: the form is the one the signature says, not the one the object had before
    fCompressedPubKey = false;
    fSet = false;
    if (nV >= 31)
    {
        SetCompressedPubKey();
        nV -= 4;
    }
    bool fRecovered = ECDSA_SIG_recover_key_GFp(pkey, sig, (unsigned char*)&hash, sizeof(hash), nV - 27, 0) == 1;
    ECDSA_SIG_free(sig);
    // pkey was replaced above, so the object holds a usable key only if the recovery worked
    fSet = fRecovered;
    return fRecovered;
}

#ifdef USE_LIBSECP256K1
// Whether a signature is valid is consensus, and master asks OpenSSL's ECDSA_verify, which reads the signature, writes it again and refuses it
// if the bytes differ: only a canonical DER encoding passes. The same rule is applied here before libsecp256k1 reads it, so the two accept the
// same encodings (secp_diff compares them): a sequence of two positive integers in minimal form, short-form lengths, and nothing after it.
// What is left to the library, as to OpenSSL, is the range of r and s, the public key, and the arithmetic.
static bool IsCanonicalDERSignature(const std::vector<unsigned char>& sig)
{
    const size_t n = sig.size();
    if (n < 8 || sig[0] != 0x30 || sig[1] >= 0x80 || (size_t)sig[1] + 2 != n)
        return false;
    size_t pos = 2;
    for (int i = 0; i < 2; i++)
    {
        if (pos + 2 > n || sig[pos] != 0x02 || sig[pos + 1] == 0 || sig[pos + 1] >= 0x80)
            return false;
        const size_t len = sig[pos + 1];
        pos += 2;
        if (pos + len > n)
            return false;
        if (sig[pos] & 0x80)
            return false;                                   // negative
        if (len > 1 && sig[pos] == 0x00 && !(sig[pos + 1] & 0x80))
            return false;                                   // a zero that minimal form does not have
        pos += len;
    }
    return pos == n;
}

bool CKey::Verify(uint256 hash, const std::vector<unsigned char>& vchSig)
{
    static secp256k1_context* ctx = secp256k1_context_create(SECP256K1_CONTEXT_VERIFY);
    if (vchSig.empty() || !fSet || !IsCanonicalDERSignature(vchSig))
        return false;
    // The single byte 0x00 is read by OpenSSL as the point at infinity. Master accepts signatures made to verify under it (anyone can make
    // one), and libsecp256k1 has no such key; to stay exactly as master is, that case is left to OpenSSL on the raw bytes. It is tested for
    // here, not inferred from GetPubKey failing; and any key with no serialisation is left to OpenSSL as well.
    const EC_POINT* point = EC_KEY_get0_public_key(pkey);
    if (point == nullptr || EC_POINT_is_at_infinity(EC_KEY_get0_group(pkey), point))
        return ECDSA_verify(0, (unsigned char*)&hash, sizeof(hash), &vchSig[0], vchSig.size(), pkey) == 1;
    std::vector<unsigned char> pub;
    try
    {
        pub = GetPubKey().Raw();
    }
    catch (const key_error&)
    {
        return ECDSA_verify(0, (unsigned char*)&hash, sizeof(hash), &vchSig[0], vchSig.size(), pkey) == 1;
    }
    secp256k1_pubkey pk;
    if (pub.empty() || !secp256k1_ec_pubkey_parse(ctx, &pk, &pub[0], pub.size()))
        return false;
    secp256k1_ecdsa_signature sg;
    if (!secp256k1_ecdsa_signature_parse_der(ctx, &sg, &vchSig[0], vchSig.size()))
        return false;
    // OpenSSL does not insist on a low S, and a transaction with a high S is valid: the library insists until told
    secp256k1_ecdsa_signature_normalize(ctx, &sg, &sg);
    return secp256k1_ecdsa_verify(ctx, &sg, (const unsigned char*)&hash, &pk) == 1;
}
#else
bool CKey::Verify(uint256 hash, const std::vector<unsigned char>& vchSig)
{
    // -1 = error, 0 = bad sig, 1 = good
    if (vchSig.empty())
        return false;
    if (ECDSA_verify(0, (unsigned char*)&hash, sizeof(hash), &vchSig[0], vchSig.size(), pkey) != 1)
        return false;

    return true;
}
#endif

bool CKey::VerifyCompact(uint256 hash, const std::vector<unsigned char>& vchSig)
{
    CKey key;
    if (!key.SetCompactSignature(hash, vchSig))
        return false;
    if (GetPubKey() != key.GetPubKey())
        return false;

    return true;
}

bool CKey::IsValid()
{
    if (!fSet || EC_KEY_get0_private_key(pkey) == nullptr)
        return false;

    bool fCompr;
    CSecret secret = GetSecret(fCompr);
    CKey key2;
    key2.SetSecret(secret, fCompr);
    return GetPubKey() == key2.GetPubKey();
}
