// Copyright (c) 2009-2012 The Bitcoin Developers
// Copyright (c) 2011-2012 Litecoin Developers
// Copyright (c) 2013 Dogecoin Developers
// Copyright (c) 2014-2026 Corgicoin Developers
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_CRYPTER_H
#define BITCOIN_CRYPTER_H

#include "allocators.h" /* for SecureString */
#include "key.h"
#include "serialize.h"

constexpr unsigned int WALLET_CRYPTO_KEY_SIZE = 32;
constexpr unsigned int WALLET_CRYPTO_SALT_SIZE = 8;

// Passphrase derivation methods. Only method 0 is ever written to a wallet: it is Bitcoin's EVP_BytesToKey with
// SHA-512, which every CorgiCoin release before v4.2 (and any build against OpenSSL < 3) used.
constexpr unsigned int WALLET_DERIVATION_BYTESTOKEY_SHA512 = 0;
// Never stored. CorgiCoin v4.2 to v4.7 built against OpenSSL 3 derived the key with PBKDF2-HMAC-SHA512 instead but
// still recorded method 0, so a method-0 master key may have been made with either; CWallet tries both on unlock.
constexpr unsigned int WALLET_DERIVATION_PBKDF2_SHA512_V4 = 0x80000000;
// Method 2: scrypt (r = 8, p = 1), written only when the wallet is encrypted or its passphrase changed with -walletkdf=scrypt.
// nDeriveIterations is then the cost N, a power of two. It needs about 128 * N * 8 bytes of memory while it runs, which is what
// makes guessing passphrases on a graphics card or a rented farm much more expensive than with the iterated hash of method 0.
constexpr unsigned int WALLET_DERIVATION_SCRYPT = 2;
constexpr unsigned int WALLET_SCRYPT_N = 1u << 15;       // 32 MiB, about a tenth of a second on a current machine
constexpr unsigned int WALLET_SCRYPT_N_MIN = 1u << 14;
constexpr unsigned int WALLET_SCRYPT_N_MAX = 1u << 20;   // a wallet file cannot make the node ask for more than 1 GiB
// The most rounds of method 0 (and of PBKDF2) that are run. A wallet's own count is calibrated to about a tenth of a second,
// a few million rounds; a wallet file from somewhere else can say 4 billion, which would keep the node's RPC lock busy for hours.
constexpr unsigned int WALLET_ROUNDS_MAX = 100000000;

/*
Private key encryption is done based on a CMasterKey,
which holds a salt and random encryption key.

CMasterKeys are encrypted using AES-256-CBC using a key
derived using derivation method nDerivationMethod
(0 == EVP_BytesToKey with EVP_sha512()) and derivation iterations nDeriveIterations.
vchOtherDerivationParameters is provided for alternative algorithms
which may require more parameters (such as scrypt).

Wallet Private Keys are then encrypted using AES-256-CBC
with the double-sha256 of the public key as the IV, and the
master key's key as the encryption key (see keystore.[ch]).
*/

/** Master key for wallet encryption */
class CMasterKey
{
public:
    std::vector<unsigned char> vchCryptedKey;
    std::vector<unsigned char> vchSalt;
    // 0 = EVP_sha512()
    // 1 = scrypt()
    unsigned int nDerivationMethod;
    unsigned int nDeriveIterations;
    // Use this for more parameters to key derivation,
    // such as the various parameters to scrypt
    std::vector<unsigned char> vchOtherDerivationParameters;

    IMPLEMENT_SERIALIZE
    (
        READWRITE(vchCryptedKey);
        READWRITE(vchSalt);
        READWRITE(nDerivationMethod);
        READWRITE(nDeriveIterations);
        READWRITE(vchOtherDerivationParameters);
    )
    CMasterKey()
    {
        // 25000 rounds is just under 0.1 seconds on a 1.86 GHz Pentium M
        // ie slightly lower than the lowest hardware we need bother supporting
        nDeriveIterations = 25000;
        nDerivationMethod = 0;
        vchOtherDerivationParameters = std::vector<unsigned char>(0);
    }
};

// Modern C++11 type alias for secure keying material
using CKeyingMaterial = std::vector<unsigned char, secure_allocator<unsigned char>>;

/** Encryption/decryption context with key information */
class CCrypter
{
private:
    unsigned char chKey[WALLET_CRYPTO_KEY_SIZE];
    unsigned char chIV[WALLET_CRYPTO_KEY_SIZE];
    bool fKeySet;

public:
    bool SetKeyFromPassphrase(const SecureString &strKeyData, const std::vector<unsigned char>& chSalt, const unsigned int nRounds, const unsigned int nDerivationMethod);
    bool Encrypt(const CKeyingMaterial& vchPlaintext, std::vector<unsigned char> &vchCiphertext);
    bool Decrypt(const std::vector<unsigned char>& vchCiphertext, CKeyingMaterial& vchPlaintext);
    bool SetKey(const CKeyingMaterial& chNewKey, const std::vector<unsigned char>& chNewIV);

    void CleanKey()
    {
        OPENSSL_cleanse(&chKey, sizeof chKey);   // not memset: it may be optimised away
        OPENSSL_cleanse(&chIV, sizeof chIV);
        munlock(&chKey, sizeof chKey);
        munlock(&chIV, sizeof chIV);
        fKeySet = false;
    }

    CCrypter()
    {
        fKeySet = false;
    }

    ~CCrypter() noexcept
    {
        CleanKey();
    }
};

bool EncryptSecret(CKeyingMaterial& vMasterKey, const CSecret &vchPlaintext, const uint256& nIV, std::vector<unsigned char> &vchCiphertext);
bool DecryptSecret(const CKeyingMaterial& vMasterKey, const std::vector<unsigned char> &vchCiphertext, const uint256& nIV, CSecret &vchPlaintext);

#endif // BITCOIN_CRYPTER_H
