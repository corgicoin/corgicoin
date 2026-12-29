// Copyright (c) 2009-2010 Satoshi Nakamoto
// Copyright (c) 2009-2012 The Bitcoin developers
// Copyright (c) 2011-2012 Litecoin Developers
// Copyright (c) 2013 Dogecoin Developers
// Copyright (c) 2014-2026 Corgicoin Developers
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include "wallet.h"
#include "coincontrol.h"
#include "walletdb.h"
#include "crypter.h"
#include "ui_interface.h"
#include "base58.h"
#include "logging.h"
#include "bip39.h"
#include <openssl/crypto.h>
#include <boost/algorithm/string/replace.hpp>
#include <random>
#include <thread>

using namespace std;


//////////////////////////////////////////////////////////////////////////////
//
// mapWallet
//

struct CompareValueOnly
{
    bool operator()(const pair<int64, pair<const CWalletTx*, unsigned int> >& t1,
                    const pair<int64, pair<const CWalletTx*, unsigned int> >& t2) const
    {
        return t1.first < t2.first;
    }
};

// Derive the external-chain child at m/44'/HD_COIN_TYPE'/0'/0/nIndex.
static bool DeriveHDChild(const CExtKey& master, uint32_t nIndex, CKey& keyOut)
{
    CExtKey a, b, c, external, child;
    if (!master.Derive(a, 44 | BIP32_HARDENED)) return false;
    if (!a.Derive(b, HD_COIN_TYPE | BIP32_HARDENED)) return false;
    if (!b.Derive(c, 0 | BIP32_HARDENED)) return false;   // account 0'
    if (!c.Derive(external, 0)) return false;              // external chain
    if (!external.Derive(child, nIndex)) return false;
    keyOut = child.key;
    return true;
}

bool CWallet::HDKeyAtIndexIs(uint32_t nIndex, const CKeyID& keyid) const
{
    CKey key;
    if (!IsHDSeedAvailable() || !DeriveHDChild(hdMasterKey, nIndex, key))
        return false;
    return key.GetPubKey().GetID() == keyid;
}

// IV for encrypting the HD mnemonic: derived from the (non-secret) seed
// fingerprint, mirroring how crypted keys use the pubkey hash as IV.
static uint256 HDSeedIV(const CKeyID& id)
{
    uint256 iv;
    memcpy(&iv, &id, sizeof(id)); // 20-byte CKeyID into the first bytes of a 32-byte IV
    return iv;
}

bool CWallet::LoadHDMnemonic(const std::string& mnemonic)
{
    // If either step fails the wallet is left as it was: a master key made from a failed derivation would be a
    // valid-looking key nobody can recover (or, for an all-zero seed, everybody can)
    std::vector<unsigned char> seed = bip39::MnemonicToSeed(mnemonic);
    CExtKey master;
    const bool fDerived = !seed.empty() && master.SetSeed(&seed[0], (unsigned int)seed.size());
    OPENSSL_cleanse(seed.data(), seed.size());
    if (!fDerived)
        return false;
    hdMasterKey = master;
    strHDMnemonic = mnemonic;
    hdSeedId = hdMasterKey.key.GetPubKey().GetID();
    fHDEnabled = true;
    fHDMasterLoaded = true;
    return true;
}

bool CWallet::DecryptHDSeed(const CKeyingMaterial& vMasterKeyIn)
{
    if (vchCryptedHDMnemonic.empty())
        return true; // not an HD-encrypted wallet, or already set
    CSecret sec;
    if (!DecryptSecret(vMasterKeyIn, vchCryptedHDMnemonic, HDSeedIV(hdSeedId), sec))
        return false;
    std::string mnemonic(sec.begin(), sec.end());
    const bool fOk = bip39::CheckMnemonic(mnemonic) && LoadHDMnemonic(mnemonic); // sets hdMasterKey, strHDMnemonic, recomputes hdSeedId
    // strHDMnemonic holds the copy this session needs; this one must not stay on the heap after the unlock
    if (!mnemonic.empty())
        OPENSSL_cleanse(&mnemonic[0], mnemonic.size());
    return fOk;
}

bool CWallet::SetHDSeedFromMnemonic(const std::string& mnemonicIn, std::string& strError)
{
    // The seed hashes the exact string: restoring "a  b" instead of "a b" would give a different, empty wallet
    const std::string mnemonic = bip39::NormaliseMnemonic(mnemonicIn);
    if (!bip39::CheckMnemonic(mnemonic))
    {
        strError = "Invalid BIP39 mnemonic (bad word or checksum)";
        return false;
    }
    if (IsCrypted() && IsLocked())
    {
        strError = "Wallet is locked; unlock it before setting an HD seed";
        return false;
    }

    // Setting the seed the wallet already uses must not rewind the derivation index:
    // the next address would repeat one already handed out.
    const bool fSameSeed = fHDEnabled;
    const CKeyID idBefore = hdSeedId;
    const uint32_t nIndexBefore = nHDExternalIndex;

    // Everything the seed change touches in memory, so a failed write can put it back: the wallet
    // must never run on a seed that is not the one on disk.
    const CExtKey keyBefore = hdMasterKey;
    const bool fEnabledBefore = fHDEnabled;
    const std::string mnemonicBefore = strHDMnemonic;
    const std::vector<unsigned char> cryptedBefore = vchCryptedHDMnemonic;
    auto Restore = [&]() {
        hdMasterKey = keyBefore;
        fHDEnabled = fEnabledBefore;
        strHDMnemonic = mnemonicBefore;
        hdSeedId = idBefore;
        nHDExternalIndex = nIndexBefore;
        vchCryptedHDMnemonic = cryptedBefore;
    };

    if (!LoadHDMnemonic(mnemonic))
    {
        // (it leaves the wallet as it was when the derivation fails)
        strError = "Could not derive the seed from the recovery phrase (key derivation failed)";
        return false;
    }
    nHDExternalIndex = (fSameSeed && hdSeedId == idBefore) ? nIndexBefore : 0;

    if (fFileBacked)
    {
        // Seed id, chain index, phrase and minimum version go in as one unit: a crash or a failed
        // write leaves the old seed in the file, never half of the new one.
        CWalletDB walletdb(strWalletFile);
        if (!walletdb.TxnBegin())
        {
            Restore();
            strError = "Failed to start a wallet transaction";
            return false;
        }
        bool fOk = walletdb.WriteHDSeedId(hdSeedId) && walletdb.WriteHDChain(nHDExternalIndex);
        if (fOk && IsCrypted())
        {
            std::vector<unsigned char> ct;
            CSecret sec(mnemonic.begin(), mnemonic.end());
            if (!EncryptSecret(vMasterKey, sec, HDSeedIV(hdSeedId), ct))
            {
                walletdb.TxnAbort();
                Restore();
                strError = "Failed to encrypt HD seed";
                return false;
            }
            vchCryptedHDMnemonic = ct;
            fOk = walletdb.WriteCryptedHDMnemonic(ct) && walletdb.EraseHDMnemonic(); // no plaintext phrase on disk
        }
        else if (fOk)
            fOk = walletdb.WriteHDMnemonic(mnemonic);
        if (fOk)
            fOk = SetMinVersion(HDWalletFeature(), &walletdb);
        if (fRegTest && GetArg("-testwalletwritefault", "") == "hdseed")
            fOk = false; // test hook (regtest only): fail the write so the rollback can be checked
        if (!fOk)
        {
            walletdb.TxnAbort();
            Restore();
            strError = "Failed to write HD seed to wallet";
            return false;
        }
        if (!walletdb.TxnCommit())
        {
            Restore();
            strError = "Failed to commit the HD seed to the wallet file";
            return false;
        }
        SyncKeys();
    }
    else
        SetMinVersion(HDWalletFeature());
    return true;
}

void CWallet::SyncKeys()
{
    if (fFileBacked && !fDeferKeySync && !CWalletDB(strWalletFile).Sync())
        throw std::runtime_error("CWallet::SyncKeys() : could not write the wallet to disk");
}

namespace {
// defers SyncKeys for the keys made while it lives
struct CDeferKeySync
{
    bool& flag;
    const bool fBefore;
    CDeferKeySync(bool& flagIn) : flag(flagIn), fBefore(flagIn) { flag = true; }
    ~CDeferKeySync() { flag = fBefore; }
};
}

CPubKey CWallet::GenerateNewKey()
{
    bool fCompressed = CanSupportFeature(WalletFeature::FEATURE_COMPRPUBKEY); // default to compressed public keys if we want 0.6.0 wallets

    CKey key;

    // HD path: derive the next external-chain child from the seed. Works for
    // unencrypted wallets and unlocked encrypted ones (doc/hd-wallet-spec.md).
    if (fHDEnabled && !IsLocked())
    {
        if (!fHDMasterLoaded)
            throw std::runtime_error("CWallet::GenerateNewKey() : the HD seed is not available (it could not be decrypted when the wallet was unlocked), so no new keys can be made");
        if (!DeriveHDChild(hdMasterKey, nHDExternalIndex, key))
            throw std::runtime_error("CWallet::GenerateNewKey() : HD derivation failed");
        // The same index can come up twice: restoring a phrase derives keys ahead, and restoring one that is already
        // in the wallet derives the same keys again. A key that is already there is the one asked for, not a failure.
        if (!HaveKey(key.GetPubKey().GetID()) && !AddKey(key))
            throw std::runtime_error("CWallet::GenerateNewKey() : AddKey failed");
        {
            // where it sits, for whoever has to find it again from the recovery phrase
            CKeyMetadata meta = mapKeyMetadata[key.GetPubKey().GetID()];
            meta.strHDKeypath = strprintf("m/44'/%u'/0'/0/%u", (unsigned)HD_COIN_TYPE, (unsigned)nHDExternalIndex);
            SetKeyMetadata(key.GetPubKey(), meta);
        }
        nHDExternalIndex++;
        if (fFileBacked && !CWalletDB(strWalletFile).WriteHDChain(nHDExternalIndex))
            throw std::runtime_error("CWallet::GenerateNewKey() : could not save the HD index");
        SyncKeys();
        if (fCompressed)
            SetMinVersion(WalletFeature::FEATURE_COMPRPUBKEY);
        return key.GetPubKey();
    }

    RandAddSeedPerfmon();
    key.MakeNewKey(fCompressed);

    // Compressed public keys were introduced in version 0.6.0
    if (fCompressed)
        SetMinVersion(WalletFeature::FEATURE_COMPRPUBKEY);

    if (!AddKey(key))
        throw std::runtime_error("CWallet::GenerateNewKey() : AddKey failed");
    return key.GetPubKey();
}

void CWallet::SetKeyMetadata(const CPubKey& vchPubKey, const CKeyMetadata& meta)
{
    LOCK(cs_wallet);
    mapKeyMetadata[vchPubKey.GetID()] = meta;
    if (fFileBacked)
        CWalletDB(strWalletFile).WriteKeyMetadata(vchPubKey, meta);
}

bool CWallet::AddKeyWithMetadata(const CKey& key, const CKeyMetadata& meta)
{
    LOCK(cs_wallet);
    const CPubKey pubkey = key.GetPubKey();
    const CKeyID keyid = pubkey.GetID();
    const bool fHad = mapKeyMetadata.count(keyid) != 0;
    const CKeyMetadata metaBefore = fHad ? mapKeyMetadata[keyid] : CKeyMetadata();
    mapKeyMetadata[keyid] = meta;           // in memory only: AddKey then does not stamp "now" or write it
    if (!AddKey(key))
    {
        if (fHad)
            mapKeyMetadata[keyid] = metaBefore;
        else
            mapKeyMetadata.erase(keyid);
        return false;
    }
    if (fFileBacked)
        CWalletDB(strWalletFile).WriteKeyMetadata(pubkey, meta);
    return true;
}

bool CWallet::AddKey(const CKey& key)
{
    // A key that arrives now is new to this wallet as of now. (Keys the wallet already had when this was added have no time:
    // it is 0, "unknown", not the day they were encrypted or the day the wallet was upgraded.)
    {
        LOCK(cs_wallet);
        if (!mapKeyMetadata.count(key.GetPubKey().GetID()))
            SetKeyMetadata(key.GetPubKey(), CKeyMetadata(GetTime()));
    }
    if (!CCryptoKeyStore::AddKey(key))
        return false;
    if (!fFileBacked)
        return true;
    if (!IsCrypted() && !CWalletDB(strWalletFile).WriteKey(key.GetPubKey(), key.GetPrivKey()))
        return false;
    SyncKeys();
    return true;
}

bool CWallet::LoadKey(const CKey& key)
{
    LOCK(cs_KeyStore);
    if (!IsCrypted())
        return CCryptoKeyStore::AddKey(key);
    // a plaintext key in an encrypted wallet: keep it aside until the next unlock
    bool fCompressed = false;
    CSecret vchSecret = key.GetSecret(fCompressed);
    CPubKey vchPubKey = key.GetPubKey();
    mapUnencryptedKeys[vchPubKey.GetID()] = {vchPubKey, vchSecret, fCompressed};
    return true;
}

bool CWallet::LoadCryptedKey(const CPubKey &vchPubKey, const std::vector<unsigned char> &vchCryptedSecret)
{
    SetMinVersion(WalletFeature::FEATURE_WALLETCRYPT);
    LOCK(cs_KeyStore);
    if (!IsCrypted() && !mapKeys.empty())
    {
        // Plaintext keys were loaded before the first encrypted one (the "key" records sort first). Normal
        // encryption never leaves any; see mapUnencryptedKeys.
        for (const auto& [keyID, secret] : mapKeys)
        {
            CKey key;
            if (!key.SetSecret(secret.first, secret.second))
                return false;
            mapUnencryptedKeys[keyID] = {key.GetPubKey(), secret.first, secret.second};
        }
        mapKeys.clear();
        LogPrintf("Wallet: %u plaintext key(s) found next to encrypted ones; they will be encrypted on the next unlock\n",
                  (unsigned int)mapUnencryptedKeys.size());
    }
    return CCryptoKeyStore::AddCryptedKey(vchPubKey, vchCryptedSecret);
}

void CWallet::EncryptLeftoverPlaintextKeys()
{
    std::map<CKeyID, UnencryptedKey> mapPending;
    {
        LOCK(cs_KeyStore);
        if (mapUnencryptedKeys.empty() || !IsCrypted() || IsLocked())
            return;
        mapPending.swap(mapUnencryptedKeys);
    }
    unsigned int nDone = 0;
    for (const auto& [keyID, item] : mapPending)
    {
        CKey key;
        // AddKey encrypts the key, and WriteCryptedKey erases its plaintext "key" record
        if (key.SetSecret(item.vchSecret, item.fCompressed) && key.GetPubKey() == item.vchPubKey && AddKey(key))
        {
            nDone++;
            continue;
        }
        LOCK(cs_KeyStore);
        mapUnencryptedKeys[keyID] = item;   // keep it usable and try again on the next unlock
    }
    LogPrintf("Wallet: encrypted %u leftover plaintext key(s) and erased their plaintext records (%u failed)\n",
              nDone, (unsigned int)(mapPending.size() - nDone));
}

bool CWallet::HaveKey(const CKeyID &address) const
{
    LOCK(cs_KeyStore);
    return CCryptoKeyStore::HaveKey(address) || mapUnencryptedKeys.count(address) > 0;
}

bool CWallet::GetKey(const CKeyID &address, CKey& keyOut) const
{
    LOCK(cs_KeyStore);
    if (CCryptoKeyStore::GetKey(address, keyOut))
        return true;
    // only while unlocked, like every other key in an encrypted wallet
    auto mi = mapUnencryptedKeys.find(address);
    if (mi == mapUnencryptedKeys.end() || IsLocked())
        return false;
    return keyOut.SetSecret(mi->second.vchSecret, mi->second.fCompressed);
}

bool CWallet::GetPubKey(const CKeyID &address, CPubKey& vchPubKeyOut) const
{
    LOCK(cs_KeyStore);
    if (CCryptoKeyStore::GetPubKey(address, vchPubKeyOut))
        return true;
    auto mi = mapUnencryptedKeys.find(address);
    if (mi == mapUnencryptedKeys.end())
        return false;
    vchPubKeyOut = mi->second.vchPubKey;
    return true;
}

void CWallet::GetKeys(std::set<CKeyID> &setAddress) const
{
    LOCK(cs_KeyStore);
    CCryptoKeyStore::GetKeys(setAddress);
    for (const auto& item : mapUnencryptedKeys)
        setAddress.insert(item.first);
}

bool CWallet::AddCryptedKey(const CPubKey &vchPubKey, const vector<unsigned char> &vchCryptedSecret)
{
    if (!CCryptoKeyStore::AddCryptedKey(vchPubKey, vchCryptedSecret))
        return false;
    if (!fFileBacked)
        return true;
    {
        LOCK(cs_wallet);
        if (pwalletdbEncryption)
            return pwalletdbEncryption->WriteCryptedKey(vchPubKey, vchCryptedSecret);
        else
            return CWalletDB(strWalletFile).WriteCryptedKey(vchPubKey, vchCryptedSecret);
    }
    return false;
}

bool CWallet::AddCScript(const CScript& redeemScript)
{
    if (!CCryptoKeyStore::AddCScript(redeemScript))
        return false;
    if (!fFileBacked)
        return true;
    return CWalletDB(strWalletFile).WriteCScript(Hash160(redeemScript), redeemScript);
}

// -walletkdf=scrypt: encrypt, and change the passphrase of, a wallet with the memory-hard derivation
static_assert(CLIENT_VERSION >= static_cast<int>(WalletFeature::FEATURE_SCRYPT_KDF),
              "a release with scrypt wallets must be numbered at least FEATURE_SCRYPT_KDF, or it cannot open its own");

static bool WantScryptKDF()
{
    return GetArg("-walletkdf", "") == "scrypt";
}

// Milliseconds since nStart, at least 1: the key-derivation calibration divides by this, and a fast machine can finish
// a short derivation inside one clock tick
static double ElapsedMillis(int64 nStart)
{
    int64 nElapsed = GetTimeMillis() - nStart;
    return nElapsed < 1 ? 1.0 : (double)nElapsed;
}

bool CWallet::UnlockWithMasterKey(const SecureString& strWalletPassphrase, const CMasterKey& kMasterKey, CKeyingMaterial& vMasterKeyOut)
{
    // Method 0 is Bitcoin's EVP_BytesToKey, but CorgiCoin v4.2 to v4.7 built against OpenSSL 3 wrote PBKDF2-derived
    // master keys under the same number. Try both. A wrong key is caught by the master key's padding and length
    // (a 32-byte key encrypts to 48 bytes; a wrong key decrypts to exactly 32 bytes with probability ~2^-128) and
    // then by CCryptoKeyStore::Unlock, which checks a decrypted private key against its public key.
    std::vector<unsigned int> vMethods;
    if (kMasterKey.nDerivationMethod == WALLET_DERIVATION_BYTESTOKEY_SHA512)
        vMethods = {WALLET_DERIVATION_BYTESTOKEY_SHA512, WALLET_DERIVATION_PBKDF2_SHA512_V4};
    else
        vMethods = {kMasterKey.nDerivationMethod};

    for (unsigned int nMethod : vMethods)
    {
        CCrypter crypter;
        if (!crypter.SetKeyFromPassphrase(strWalletPassphrase, kMasterKey.vchSalt, kMasterKey.nDeriveIterations, nMethod))
            continue;
        if (!crypter.Decrypt(kMasterKey.vchCryptedKey, vMasterKeyOut) || vMasterKeyOut.size() != WALLET_CRYPTO_KEY_SIZE)
            continue;
        if (CCryptoKeyStore::Unlock(vMasterKeyOut))
        {
            EncryptLeftoverPlaintextKeys();
            if (nMethod == WALLET_DERIVATION_PBKDF2_SHA512_V4)
                LogPrintf("Wallet unlocked with the v4.2-v4.7 PBKDF2 passphrase derivation; changing the passphrase "
                          "(it may be the same one) re-encrypts it with the standard derivation\n");
            return true;
        }
    }
    return false;
}

bool CWallet::Unlock(const SecureString& strWalletPassphrase)
{
    // Not refused when the wallet is already unlocked: the passphrase is checked the same way, and walletpassphrase uses
    // that to extend an unlock. (It returned false here, so a second walletpassphrase failed with "incorrect passphrase".)
    CKeyingMaterial vMasterKey;

    {
        LOCK(cs_wallet);
        for (const MasterKeyMap::value_type& pMasterKey : mapMasterKeys)
        {
            if (UnlockWithMasterKey(strWalletPassphrase, pMasterKey.second, vMasterKey))
            {
                // Make the HD seed usable for this unlocked session. If it cannot be decrypted the wallet still
                // unlocks (its existing keys work), but it cannot make new keys: say so, and getwalletinfo reports it
                if (!DecryptHDSeed(vMasterKey))
                    LogPrintf("Unlock: the HD seed could not be decrypted; existing keys work but no new keys can be derived (hdseed_available is false)\n");
                return true;
            }
        }
    }
    return false;
}

bool CWallet::ChangeWalletPassphrase(const SecureString& strOldWalletPassphrase, const SecureString& strNewWalletPassphrase)
{
    bool fWasLocked = IsLocked();

    {
        LOCK(cs_wallet);
        Lock();

        CCrypter crypter;
        CKeyingMaterial vMasterKey;
        for (MasterKeyMap::value_type& pMasterKey : mapMasterKeys)
        {
            if (UnlockWithMasterKey(strOldWalletPassphrase, pMasterKey.second, vMasterKey))
            {
                // Keep the current master key: if the new one cannot be derived, encrypted or written, the old
                // passphrase must keep working in memory as well as on disk
                const CMasterKey kOldMasterKey = pMasterKey.second;

                // A wallet that uses scrypt stays on scrypt (going back to the weaker derivation by changing a passphrase would
                // be a silent downgrade), and -walletkdf=scrypt moves a wallet to it.
                const bool fScrypt = WantScryptKDF() || kOldMasterKey.nDerivationMethod == WALLET_DERIVATION_SCRYPT;
                if (fScrypt)
                {
                    pMasterKey.second.nDerivationMethod = WALLET_DERIVATION_SCRYPT;
                    pMasterKey.second.nDeriveIterations = WALLET_SCRYPT_N;
                    LogPrintf("Wallet passphrase changed, derived with scrypt, N = %i\n", pMasterKey.second.nDeriveIterations);
                }
                else
                {
                // Re-encrypt with the standard derivation (this also migrates a v4.2-v4.7 PBKDF2 master key)
                pMasterKey.second.nDerivationMethod = WALLET_DERIVATION_BYTESTOKEY_SHA512;
                int64 nStartTime = GetTimeMillis();
                crypter.SetKeyFromPassphrase(strNewWalletPassphrase, pMasterKey.second.vchSalt, pMasterKey.second.nDeriveIterations, pMasterKey.second.nDerivationMethod);
                pMasterKey.second.nDeriveIterations = pMasterKey.second.nDeriveIterations * (100 / ElapsedMillis(nStartTime));

                nStartTime = GetTimeMillis();
                crypter.SetKeyFromPassphrase(strNewWalletPassphrase, pMasterKey.second.vchSalt, pMasterKey.second.nDeriveIterations, pMasterKey.second.nDerivationMethod);
                pMasterKey.second.nDeriveIterations = (pMasterKey.second.nDeriveIterations + pMasterKey.second.nDeriveIterations * 100 / ElapsedMillis(nStartTime)) / 2;

                if (pMasterKey.second.nDeriveIterations < 25000)
                    pMasterKey.second.nDeriveIterations = 25000;

                LogPrintf("Wallet passphrase changed to an nDeriveIterations of %i\n", pMasterKey.second.nDeriveIterations);
                }

                // The database can fail by returning false or by throwing (it cannot open its file): either way the
                // old master key goes back, so memory and disk agree
                // the wallet is marked as needing a release that has scrypt before the key that needs it is written
                if (pMasterKey.second.nDerivationMethod == WALLET_DERIVATION_SCRYPT)
                    SetMinVersion(WalletFeature::FEATURE_SCRYPT_KDF);
                bool fPersisted = false;
                try
                {
                    fPersisted = crypter.SetKeyFromPassphrase(strNewWalletPassphrase, pMasterKey.second.vchSalt, pMasterKey.second.nDeriveIterations, pMasterKey.second.nDerivationMethod) &&
                                 crypter.Encrypt(vMasterKey, pMasterKey.second.vchCryptedKey) &&
                                 CWalletDB(strWalletFile).WriteMasterKey(pMasterKey.first, pMasterKey.second);
                }
                catch (...)
                {
                    pMasterKey.second = kOldMasterKey;
                    if (fWasLocked)
                        Lock();   // verifying the old passphrase unlocked the key store
                    else
                        DecryptHDSeed(vMasterKey); // Lock() above wiped the HD seed; the wallet stays unlocked
                    throw;
                }
                if (!fPersisted)
                {
                    pMasterKey.second = kOldMasterKey;
                    if (fWasLocked)
                        Lock();
                    else
                        DecryptHDSeed(vMasterKey);
                    return false;
                }
                if (fWasLocked)
                    Lock();
                else
                    DecryptHDSeed(vMasterKey); // Lock() at the top wiped the HD seed: without this an unlocked HD wallet could not make keys
                return true;
            }
        }
    }

    return false;
}

void CWallet::SetBestChain(const CBlockLocator& loc)
{
    CWalletDB walletdb(strWalletFile);
    walletdb.WriteBestBlock(loc);
}

// This class implements an addrIncoming entry that causes pre-0.4
// clients to crash on startup if reading a private-key-encrypted wallet.
class CCorruptAddress
{
public:
    IMPLEMENT_SERIALIZE
    (
        if (nType & SER_DISK)
            READWRITE(nVersion);
    )
};

std::atomic<int> nWalletThreadsRunning(0);

WalletFeature HDWalletFeature()
{
    return GetBoolArg("-walletcompat", false) ? WalletFeature::FEATURE_HD_LEGACY : WalletFeature::FEATURE_HD;
}

WalletFeature LatestWalletFeature()
{
    return GetBoolArg("-walletcompat", false) ? WalletFeature::FEATURE_HD_LEGACY : WalletFeature::FEATURE_LATEST;
}

bool CWallet::SetMinVersion(WalletFeature nVersion, CWalletDB* pwalletdbIn, bool fExplicit)
{
    if (nWalletVersion >= static_cast<int>(nVersion))
        return true;

    // when doing an explicit upgrade, if we pass the max version permitted, upgrade all the way
    if (fExplicit && static_cast<int>(nVersion) > nWalletMaxVersion)
            nVersion = LatestWalletFeature();

    nWalletVersion = static_cast<int>(nVersion);

    if (static_cast<int>(nVersion) > nWalletMaxVersion)
        nWalletMaxVersion = static_cast<int>(nVersion);

    if (fFileBacked)
    {
        std::unique_ptr<CWalletDB> ownedWalletdb;
        CWalletDB* pwalletdb = pwalletdbIn;
        if (!pwalletdbIn)
        {
            ownedWalletdb = std::make_unique<CWalletDB>(strWalletFile);
            pwalletdb = ownedWalletdb.get();
        }
        if (nWalletVersion >= 40000)
        {
            // Versions prior to 0.4.0 did not support the "minversion" record.
            // Use a CCorruptAddress to make them crash instead.
            CCorruptAddress corruptAddress;
            pwalletdb->WriteSetting("addrIncoming", corruptAddress);
        }
        if (nWalletVersion > 40000)
            pwalletdb->WriteMinVersion(nWalletVersion);
    }

    return true;
}

bool CWallet::SetMaxVersion(int nVersion)
{
    // cannot downgrade below current version
    if (nWalletVersion > nVersion)
        return false;

    nWalletMaxVersion = nVersion;

    return true;
}

bool CWallet::EncryptWallet(const SecureString& strWalletPassphrase, bool* pfRewritten)
{
    if (IsCrypted())
        return false;

    CKeyingMaterial vMasterKey;
    RandAddSeedPerfmon();

    vMasterKey.resize(WALLET_CRYPTO_KEY_SIZE);
    if (!GetRandBytesChecked(&vMasterKey[0], WALLET_CRYPTO_KEY_SIZE))
    {
        LogPrintf("EncryptWallet() : could not generate a random master key\n");
        return false;
    }

    CMasterKey kMasterKey;

    RandAddSeedPerfmon();
    kMasterKey.vchSalt.resize(WALLET_CRYPTO_SALT_SIZE);
    if (!GetRandBytesChecked(&kMasterKey.vchSalt[0], WALLET_CRYPTO_SALT_SIZE))
    {
        LogPrintf("EncryptWallet() : could not generate a random salt\n");
        return false;
    }

    CCrypter crypter;
    if (WantScryptKDF())
    {
        // a fixed cost: the work is in the memory, not in a count that has to be timed
        kMasterKey.nDerivationMethod = WALLET_DERIVATION_SCRYPT;
        kMasterKey.nDeriveIterations = WALLET_SCRYPT_N;
        LogPrintf("Encrypting Wallet with scrypt, N = %i\n", kMasterKey.nDeriveIterations);
    }
    else
    {
    int64 nStartTime = GetTimeMillis();
    crypter.SetKeyFromPassphrase(strWalletPassphrase, kMasterKey.vchSalt, 25000, kMasterKey.nDerivationMethod);
    kMasterKey.nDeriveIterations = 2500000 / ElapsedMillis(nStartTime);

    nStartTime = GetTimeMillis();
    crypter.SetKeyFromPassphrase(strWalletPassphrase, kMasterKey.vchSalt, kMasterKey.nDeriveIterations, kMasterKey.nDerivationMethod);
    kMasterKey.nDeriveIterations = (kMasterKey.nDeriveIterations + kMasterKey.nDeriveIterations * 100 / ElapsedMillis(nStartTime)) / 2;

    if (kMasterKey.nDeriveIterations < 25000)
        kMasterKey.nDeriveIterations = 25000;

    LogPrintf("Encrypting Wallet with an nDeriveIterations of %i\n", kMasterKey.nDeriveIterations);
    }

    if (!crypter.SetKeyFromPassphrase(strWalletPassphrase, kMasterKey.vchSalt, kMasterKey.nDeriveIterations, kMasterKey.nDerivationMethod))
        return false;
    if (!crypter.Encrypt(vMasterKey, kMasterKey.vchCryptedKey))
        return false;

    {
        LOCK(cs_wallet);
        mapMasterKeys[++nMasterKeyMaxID] = kMasterKey;
        if (fFileBacked)
        {
            pwalletdbEncryption = std::make_unique<CWalletDB>(strWalletFile);
            if (!pwalletdbEncryption->TxnBegin())
            {
                mapMasterKeys.erase(nMasterKeyMaxID--);
                pwalletdbEncryption.reset();
                return false;
            }
            if (!pwalletdbEncryption->WriteMasterKey(nMasterKeyMaxID, kMasterKey))
            {
                pwalletdbEncryption->TxnAbort();
                pwalletdbEncryption.reset();
                mapMasterKeys.erase(nMasterKeyMaxID--);
                LogPrintf("EncryptWallet() : could not write the master key\n");
                return false;
            }
        }

        if (!EncryptKeys(vMasterKey))
        {
            if (fFileBacked)
                pwalletdbEncryption->TxnAbort();
            exit(1); //We now probably have half of our keys encrypted in memory, and half not...die and let the user reload their unencrypted wallet.
        }

        // Encrypt an existing plaintext HD seed in the same transaction.
        if (fHDEnabled && !strHDMnemonic.empty())
        {
            std::vector<unsigned char> ct;
            CSecret sec(strHDMnemonic.begin(), strHDMnemonic.end());
            if (!EncryptSecret(vMasterKey, sec, HDSeedIV(hdSeedId), ct))
            {
                if (fFileBacked)
                    pwalletdbEncryption->TxnAbort();
                exit(1);
            }
            vchCryptedHDMnemonic = ct;
            if (fFileBacked)
            {
                if (!pwalletdbEncryption->WriteCryptedHDMnemonic(ct) || !pwalletdbEncryption->EraseHDMnemonic())
                {
                    pwalletdbEncryption->TxnAbort();
                    exit(1); // keys are encrypted in memory only: die and let the user reload the unencrypted wallet
                }
            }
        }

        // Encryption was introduced in version 0.4.0
        SetMinVersion(WalletFeature::FEATURE_WALLETCRYPT, pwalletdbEncryption.get(), true);
        if (kMasterKey.nDerivationMethod == WALLET_DERIVATION_SCRYPT)
            SetMinVersion(WalletFeature::FEATURE_SCRYPT_KDF, pwalletdbEncryption.get());

        if (fFileBacked)
        {
            if (!pwalletdbEncryption->TxnCommit())
                exit(1); //We now have keys encrypted in memory, but no on disk...die to avoid confusion and let the user reload their unencrypted wallet.

            pwalletdbEncryption.reset();
        }

        Lock();
        Unlock(strWalletPassphrase);
        NewKeyPool();
        Lock();

        // Need to completely rewrite the wallet file; if we don't, bdb might keep
        // bits of the unencrypted private key in slack space in the database file.
        const bool fRewritten = RewriteWalletStorage(strWalletFile);
        if (!fRewritten)
            LogPrintf("EncryptWallet() : the wallet is encrypted, but %s could not be rewritten: the old file may still hold unencrypted keys in free space\n", strWalletFile.c_str());
        if (pfRewritten)
            *pfRewritten = fRewritten;

    }
    NotifyStatusChanged(this);

    return true;
}

// Watch-only scripts: followed, never spent. They are kept apart from the keys so that nothing that picks coins to spend can
// pick one of these (IsMine stays false for them).
// Check what the wallet holds: every private key has to produce the public key it is filed under, and for an HD wallet every key
// derived so far has to be there. Nothing is changed. A locked wallet cannot be checked: the caller says so.
bool CWallet::VerifyKeys(int& nKeysChecked, int& nHDChecked, std::vector<std::string>& vProblems)
{
    LOCK2(cs_main, cs_wallet);
    nKeysChecked = 0;
    nHDChecked = 0;
    if (IsLocked())
        return false;

    std::set<CKeyID> setKeys;
    GetKeys(setKeys);
    for (const CKeyID& keyid : setKeys)
    {
        CKey key;
        CPubKey pubkey;
        if (!GetKey(keyid, key))
        {
            vProblems.push_back("the private key for " + CBitcoinAddress(keyid).ToString() + " cannot be read");
            continue;
        }
        if (!GetPubKey(keyid, pubkey) || !pubkey.IsValid())
        {
            vProblems.push_back("no public key for " + CBitcoinAddress(keyid).ToString());
            continue;
        }
        if (key.GetPubKey().GetID() != keyid || key.GetPubKey() != pubkey)
            vProblems.push_back("the private key filed under " + CBitcoinAddress(keyid).ToString() + " belongs to a different public key");
        nKeysChecked++;
    }

    if (fHDEnabled)
    {
        if (!fHDMasterLoaded)
        {
            vProblems.push_back("the HD seed is not available, so the HD keys could not be re-derived");
        }
        else
        {
            for (uint32_t i = 0; i < nHDExternalIndex; i++)
            {
                if (vProblems.size() >= 100)
                {
                    // enough to know the wallet is not right: not a list as long as the index, and not the time it takes to make it
                    vProblems.push_back("more problems were found; the check stopped after 100");
                    break;
                }
                CKey key;
                if (!DeriveHDChild(hdMasterKey, i, key))
                {
                    vProblems.push_back(strprintf("HD key %u could not be derived", (unsigned)i));
                    continue;
                }
                if (!HaveKey(key.GetPubKey().GetID()))
                    vProblems.push_back(strprintf("HD key %u (%s) is missing from the wallet", (unsigned)i, CBitcoinAddress(key.GetPubKey().GetID()).ToString().c_str()));
                nHDChecked++;
            }
        }
    }
    return true;
}

bool CWallet::AddWatchOnly(const CScript& script)
{
    LOCK(cs_wallet);
    if (::IsMine(*this, script))
        return false;   // the wallet holds the key: it is not watch-only
    const bool fNew = setWatchOnly.insert(script).second;
    if (fFileBacked && !CWalletDB(strWalletFile).WriteWatchOnly(script))
    {
        if (fNew)
            setWatchOnly.erase(script);     // not saved: not kept in memory either
        return false;
    }
    MarkDirty();                            // what is counted changes
    return true;
}

bool CWallet::AddWatchOnlyScripts(const std::vector<CScript>& vScripts)
{
    LOCK(cs_wallet);
    for (const CScript& script : vScripts)
        if (::IsMine(*this, script))
            return false;
    std::vector<CScript> vAdded;
    for (const CScript& script : vScripts)
    {
        const bool fNew = setWatchOnly.insert(script).second;
        if (fFileBacked && !CWalletDB(strWalletFile).WriteWatchOnly(script))
        {
            if (fNew)
                setWatchOnly.erase(script);
            for (const CScript& done : vAdded)
            {
                setWatchOnly.erase(done);
                if (fFileBacked)
                    CWalletDB(strWalletFile).EraseWatchOnly(done);
            }
            return false;
        }
        if (fNew)
            vAdded.push_back(script);
    }
    MarkDirty();
    return true;
}

bool CWallet::IsWatchOnlyTx(const CTransaction& tx) const
{
    LOCK(cs_wallet);
    for (const CTxOut& txout : tx.vout)
        if (IsWatchOnly(txout))
            return true;
    // one that spends a watch-only coin: it has to be kept to know the coin is gone
    for (const CTxIn& txin : tx.vin)
    {
        auto mi = mapWallet.find(txin.prevout.hash);
        if (mi != mapWallet.end() && txin.prevout.n < (*mi).second.vout.size() && IsWatchOnly((*mi).second.vout[txin.prevout.n]))
            return true;
    }
    return false;
}

int64 CWallet::GetWatchOnlyBalance(int nMinDepth) const
{
    int64 nTotal = 0;
    LOCK2(cs_main, cs_wallet);
    for (const auto& item : mapWallet)
    {
        const CWalletTx& wtx = item.second;
        if (!wtx.IsFinal() || wtx.GetBlocksToMaturity() > 0 || wtx.GetDepthInMainChain() < nMinDepth)
            continue;
        for (unsigned int i = 0; i < wtx.vout.size(); i++)
            if (IsWatchOnly(wtx.vout[i]) && !wtx.IsSpent(i))
                nTotal += wtx.vout[i].nValue;
    }
    return nTotal;
}

void CWallet::WalletUpdateSpent(const CTransaction &tx)
{
    // Anytime a signature is successfully verified, it's proof the outpoint is spent.
    // Update the wallet spent flag if it doesn't know due to wallet.dat being
    // restored from backup or the user making copies of wallet.dat.
    {
        LOCK(cs_wallet);
        for (const CTxIn& txin : tx.vin)
        {
            auto mi = mapWallet.find(txin.prevout.hash);
            if (mi != mapWallet.end())
            {
                CWalletTx& wtx = (*mi).second;
                if (!wtx.IsSpent(txin.prevout.n) && (IsMine(wtx.vout[txin.prevout.n]) || IsWatchOnly(wtx.vout[txin.prevout.n])))
                {
                    LogPrintf("WalletUpdateSpent found spent coin %sbc %s\n", FormatMoney(wtx.GetCredit()).c_str(), wtx.GetHash().ToString().c_str());
                    wtx.MarkSpent(txin.prevout.n);
                    wtx.WriteToDisk();
                    NotifyTransactionChanged(this, txin.prevout.hash, ChangeType::CT_UPDATED);
                }
            }
        }
    }
}

void CWallet::MarkDirty()
{
    {
        LOCK(cs_wallet);
        for (std::pair<const uint256, CWalletTx>& item : mapWallet)
            item.second.MarkDirty();
    }
}

bool CWallet::AddToWallet(const CWalletTx& wtxIn)
{
    uint256 hash = wtxIn.GetHash();
    {
        LOCK(cs_wallet);
        // Inserts only if not already there, returns tx inserted or tx found
        pair<map<uint256, CWalletTx>::iterator, bool> ret = mapWallet.insert({hash, wtxIn});
        CWalletTx& wtx = (*ret.first).second;
        wtx.BindWallet(this);
        bool fInsertedNew = ret.second;
        if (fInsertedNew)
            wtx.nTimeReceived = GetAdjustedTime();

        bool fUpdated = false;
        if (!fInsertedNew)
        {
            // Merge
            if (wtxIn.hashBlock != 0 && wtxIn.hashBlock != wtx.hashBlock)
            {
                wtx.hashBlock = wtxIn.hashBlock;
                fUpdated = true;
            }
            if (wtxIn.nIndex != -1 && (wtxIn.vMerkleBranch != wtx.vMerkleBranch || wtxIn.nIndex != wtx.nIndex))
            {
                wtx.vMerkleBranch = wtxIn.vMerkleBranch;
                wtx.nIndex = wtxIn.nIndex;
                fUpdated = true;
            }
            if (wtxIn.fFromMe && wtxIn.fFromMe != wtx.fFromMe)
            {
                wtx.fFromMe = wtxIn.fFromMe;
                fUpdated = true;
            }
            fUpdated |= wtx.UpdateSpent(wtxIn.vfSpent);
        }

        //// debug print
        LogPrintf("AddToWallet %s  %s%s\n", wtxIn.GetHash().ToString().substr(0,10).c_str(), (fInsertedNew ? "new" : ""), (fUpdated ? "update" : ""));

        // Write to disk
        if (fInsertedNew || fUpdated)
            if (!wtx.WriteToDisk())
                return false;

        // -walletnotify: tell the operator's command about a transaction that is new to the wallet or has changed (it
        // confirmed, say). %s is the transaction id, which is hex, so nothing a peer sent reaches the shell.
        if (fInsertedNew || fUpdated)
        {
            std::string strCmd = GetArg("-walletnotify", "");
            if (!strCmd.empty())
            {
                boost::replace_all(strCmd, "%s", hash.GetHex());
                // a rescan can produce thousands of these at once: they are queued and run a few at a time, and a failure
                // here must not throw into AddToWallet's callers
                if (!QueueNotifyCommand(strCmd))
                    LogPrintf("-walletnotify: could not queue the command for %s\n", hash.ToString().c_str());
            }
        }
#ifndef QT_GUI
        // If default receiving address gets used, replace it with a new one
        CScript scriptDefaultKey;
        scriptDefaultKey.SetDestination(vchDefaultKey.GetID());
        for (const CTxOut& txout : wtx.vout)
        {
            if (txout.scriptPubKey == scriptDefaultKey)
            {
                CPubKey newDefaultKey;
                if (GetKeyFromPool(newDefaultKey, false))
                {
                    SetDefaultKey(newDefaultKey);
                    SetAddressBookName(vchDefaultKey.GetID(), "");
                }
            }
        }
#endif
        // since AddToWallet is called directly for self-originating transactions, check for consumption of own coins
        WalletUpdateSpent(wtx);

        // Notify UI of new or updated transaction
        NotifyTransactionChanged(this, hash, fInsertedNew ? ChangeType::CT_NEW : ChangeType::CT_UPDATED);
    }
    return true;
}

// Add a transaction to the wallet, or update it.
// pblock is optional, but should be provided if the transaction is known to be in a block.
// If fUpdate is true, existing transactions will be updated.
bool CWallet::AddToWalletIfInvolvingMe(const CTransaction& tx, const CBlock* pblock, bool fUpdate, bool fFindBlock)
{
    uint256 hash = tx.GetHash();
    {
        LOCK(cs_wallet);
        bool fExisted = mapWallet.count(hash);
        if (fExisted && !fUpdate) return false;
        if (setAbandoned.count(hash))
        {
            // A copy still circulating among peers must not bring an abandoned transaction back...
            if (!pblock)
                return false;
            // ...but one that was mined after all is real: track it again
            setAbandoned.erase(hash);
            if (fFileBacked)
                CWalletDB(strWalletFile).EraseAbandoned(hash);
        }
        if (fExisted || IsMine(tx) || IsFromMe(tx) || IsWatchOnlyTx(tx))
        {
            CWalletTx wtx(this,tx);
            // Get merkle branch if transaction was found in a block
            if (pblock)
                wtx.SetMerkleBranch(pblock);
            return AddToWallet(wtx);
        }
        else
            WalletUpdateSpent(tx);
    }
    return false;
}

bool CWallet::AbandonTransaction(const uint256& hashTx, std::string& strError)
{
    LOCK(cs_wallet);
    if (!mapWallet.count(hashTx))
    {
        strError = "Invalid or non-wallet transaction id";
        return false;
    }

    // The transaction and every wallet transaction that spends from it, none of which may be in a block
    CTxDB txdb("r");
    std::set<uint256> setAbandon;
    std::vector<uint256> vTodo(1, hashTx);
    while (!vTodo.empty())
    {
        const uint256 hash = vTodo.back();
        vTodo.pop_back();
        if (!setAbandon.insert(hash).second)
            continue;
        if (txdb.ContainsTx(hash))
        {
            strError = hash == hashTx ? "Transaction not eligible for abandonment: it is in a block"
                                      : "Transaction not eligible for abandonment: a transaction that spends it is in a block";
            return false;
        }
        for (const std::pair<const uint256, CWalletTx>& item : mapWallet)
            for (const CTxIn& txin : item.second.vin)
                if (txin.prevout.hash == hash)
                    vTodo.push_back(item.first);
    }

    // Out of this node's pool (a peer may still hold a copy), then hand back the coins they spent
    for (const uint256& hash : setAbandon)
    {
        LOCK(mempool.cs);
        if (mempool.exists(hash))
        {
            CTransaction tx = mempool.lookup(hash);
            mempool.remove(tx);
        }
    }
    for (const uint256& hash : setAbandon)
    {
        for (const CTxIn& txin : mapWallet[hash].vin)
        {
            if (setAbandon.count(txin.prevout.hash))
                continue;
            auto mi = mapWallet.find(txin.prevout.hash);
            if (mi == mapWallet.end() || txin.prevout.n >= mi->second.vout.size() || !mi->second.IsSpent(txin.prevout.n))
                continue;

            // Only if nothing else spends it: a transaction in a block, or one waiting in the pool
            CTxIndex txindex;
            if (txdb.ReadTxIndex(txin.prevout.hash, txindex) && txin.prevout.n < txindex.vSpent.size() && !txindex.vSpent[txin.prevout.n].IsNull())
                continue;
            {
                LOCK(mempool.cs);
                if (mempool.mapNextTx.count(txin.prevout))
                    continue;
            }
            mi->second.MarkUnspent(txin.prevout.n);
            mi->second.MarkDirty();
            mi->second.WriteToDisk();
            NotifyTransactionChanged(this, mi->first, ChangeType::CT_UPDATED);
        }
    }

    // Stop tracking them, and remember that, so a copy relayed later is not taken back in
    for (const uint256& hash : setAbandon)
    {
        mapWallet.erase(hash);
        setAbandoned.insert(hash);
        if (fFileBacked)
        {
            CWalletDB walletdb(strWalletFile);
            walletdb.EraseTx(hash);
            walletdb.WriteAbandoned(hash);
        }
        NotifyTransactionChanged(this, hash, ChangeType::CT_DELETED);
    }
    return true;
}

// The pool took these out for a replacement that pays more (another party's, or a copy of this wallet's): the wallet stops counting
// them, as for an abandoned transaction, or their change would stay in the balance, their coins would stay spent, and they would be
// sent again (and, put back into the pool without its fee checks, would push the replacement out). One that is in a block is left.
void CWallet::TransactionsReplaced(const std::set<uint256>& setReplaced)
{
    LOCK(cs_wallet);
    for (const uint256& hash : setReplaced)
    {
        if (!mapWallet.count(hash))
            continue;
        std::string strError;
        if (!AbandonTransaction(hash, strError))
            LogPrintf("CWallet::TransactionsReplaced() : %s kept: %s\n", hash.ToString().substr(0,10).c_str(), strError.c_str());
    }
}

bool CWallet::EraseFromWallet(uint256 hash)
{
    if (!fFileBacked)
        return false;
    {
        LOCK(cs_wallet);
        if (mapWallet.erase(hash))
            CWalletDB(strWalletFile).EraseTx(hash);
    }
    return true;
}


bool CWallet::IsMine(const CTxIn &txin) const
{
    {
        LOCK(cs_wallet);
        auto mi = mapWallet.find(txin.prevout.hash);
        if (mi != mapWallet.end())
        {
            const CWalletTx& prev = (*mi).second;
            if (txin.prevout.n < prev.vout.size())
                if (IsMine(prev.vout[txin.prevout.n]))
                    return true;
        }
    }
    return false;
}

int64 CWallet::GetDebit(const CTxIn &txin) const
{
    {
        LOCK(cs_wallet);
        auto mi = mapWallet.find(txin.prevout.hash);
        if (mi != mapWallet.end())
        {
            const CWalletTx& prev = (*mi).second;
            if (txin.prevout.n < prev.vout.size())
                if (IsMine(prev.vout[txin.prevout.n]))
                    return prev.vout[txin.prevout.n].nValue;
        }
    }
    return 0;
}

bool CWallet::IsChange(const CTxOut& txout) const
{
    CTxDestination address;

    // TODO: fix handling of 'change' outputs. The assumption is that any
    // payment to a TX_PUBKEYHASH that is mine but isn't in the address book
    // is change. That assumption is likely to break when we implement multisignature
    // wallets that return change back into a multi-signature-protected address;
    // a better way of identifying which outputs are 'the send' and which are
    // 'the change' will need to be implemented (maybe extend CWalletTx to remember
    // which output, if any, was change).
    if (ExtractDestination(txout.scriptPubKey, address) && ::IsMine(*this, address))
    {
        LOCK(cs_wallet);
        if (!mapAddressBook.count(address))
            return true;
    }
    return false;
}

int64 CWalletTx::GetTxTime() const
{
    return nTimeReceived;
}

int CWalletTx::GetRequestCount() const
{
    // Returns -1 if it wasn't being tracked
    int nRequests = -1;
    {
        LOCK(pwallet->cs_wallet);
        if (IsCoinBase())
        {
            // Generated block
            if (hashBlock != 0)
            {
                auto mi = pwallet->mapRequestCount.find(hashBlock);
                if (mi != pwallet->mapRequestCount.end())
                    nRequests = (*mi).second;
            }
        }
        else
        {
            // Did anyone request this transaction?
            auto mi = pwallet->mapRequestCount.find(GetHash());
            if (mi != pwallet->mapRequestCount.end())
            {
                nRequests = (*mi).second;

                // How about the block it's in?
                if (nRequests == 0 && hashBlock != 0)
                {
                    auto mi = pwallet->mapRequestCount.find(hashBlock);
                    if (mi != pwallet->mapRequestCount.end())
                        nRequests = (*mi).second;
                    else
                        nRequests = 1; // If it's in someone else's block it must have got out
                }
            }
        }
    }
    return nRequests;
}

void CWalletTx::GetAmounts(int64& nGeneratedImmature, int64& nGeneratedMature, list<pair<CTxDestination, int64> >& listReceived,
                           list<pair<CTxDestination, int64> >& listSent, int64& nFee, string& strSentAccount) const
{
    nGeneratedImmature = nGeneratedMature = nFee = 0;
    listReceived.clear();
    listSent.clear();
    strSentAccount = strFromAccount;

    if (IsCoinBase())
    {
        if (GetBlocksToMaturity() > 0)
            nGeneratedImmature = pwallet->GetCredit(*this);
        else
            nGeneratedMature = GetCredit();
        return;
    }

    // Compute fee:
    int64 nDebit = GetDebit();
    if (nDebit > 0) // debit>0 means we signed/sent this transaction
    {
        int64 nValueOut = GetValueOut();
        nFee = nDebit - nValueOut;
    }

    // Sent/received.
    for (const CTxOut& txout : vout)
    {
        CTxDestination address;
        vector<unsigned char> vchPubKey;
        if (!ExtractDestination(txout.scriptPubKey, address))
        {
            LogPrintf("CWalletTx::GetAmounts: Unknown transaction type found, txid %s\n",
                   this->GetHash().ToString().c_str());
        }

        // Don't report 'change' txouts
        if (nDebit > 0 && pwallet->IsChange(txout))
            continue;

        if (nDebit > 0)
            listSent.emplace_back(address, txout.nValue);

        if (pwallet->IsMine(txout))
            listReceived.emplace_back(address, txout.nValue);
    }

}

void CWalletTx::GetAccountAmounts(const string& strAccount, int64& nGenerated, int64& nReceived,
                                  int64& nSent, int64& nFee) const
{
    nGenerated = nReceived = nSent = nFee = 0;

    int64 allGeneratedImmature, allGeneratedMature, allFee;
    allGeneratedImmature = allGeneratedMature = allFee = 0;
    string strSentAccount;
    list<pair<CTxDestination, int64> > listReceived;
    list<pair<CTxDestination, int64> > listSent;
    GetAmounts(allGeneratedImmature, allGeneratedMature, listReceived, listSent, allFee, strSentAccount);

    if (strAccount == "")
        nGenerated = allGeneratedMature;
    if (strAccount == strSentAccount)
    {
        for (const std::pair<CTxDestination,int64>& s : listSent)
            nSent += s.second;
        nFee = allFee;
    }
    {
        LOCK(pwallet->cs_wallet);
        for (const std::pair<CTxDestination,int64>& r : listReceived)
        {
            if (pwallet->mapAddressBook.count(r.first))
            {
                auto mi = pwallet->mapAddressBook.find(r.first);
                if (mi != pwallet->mapAddressBook.end() && (*mi).second == strAccount)
                    nReceived += r.second;
            }
            else if (strAccount.empty())
            {
                nReceived += r.second;
            }
        }
    }
}

void CWalletTx::AddSupportingTransactions(CTxDB& txdb)
{
    vtxPrev.clear();

    const int COPY_DEPTH = 3;
    if (SetMerkleBranch() < COPY_DEPTH)
    {
        vector<uint256> vWorkQueue;
        for (const CTxIn& txin : vin)
            vWorkQueue.push_back(txin.prevout.hash);

        // This critsect is OK because txdb is already open
        {
            LOCK(pwallet->cs_wallet);
            map<uint256, const CMerkleTx*> mapWalletPrev;
            set<uint256> setAlreadyDone;
            // by index, and a copy of the hash: the queue grows below, and a push_back that reallocates it leaves a range-for iterator (and a
            // reference to an element) pointing at freed memory
            for (size_t iQueue = 0; iQueue < vWorkQueue.size(); iQueue++)
            {
                const uint256 hash = vWorkQueue[iQueue];
                if (setAlreadyDone.count(hash))
                    continue;
                setAlreadyDone.insert(hash);

                CMerkleTx tx;
                auto mi = pwallet->mapWallet.find(hash);
                if (mi != pwallet->mapWallet.end())
                {
                    tx = (*mi).second;
                    for (const CMerkleTx& txWalletPrev : (*mi).second.vtxPrev)
                        mapWalletPrev[txWalletPrev.GetHash()] = &txWalletPrev;
                }
                else if (mapWalletPrev.count(hash))
                {
                    tx = *mapWalletPrev[hash];
                }
                else if (!fClient && txdb.ReadDiskTx(hash, tx))
                {
                    ;
                }
                else
                {
                    LogPrintf("ERROR: AddSupportingTransactions() : unsupported transaction\n");
                    continue;
                }

                int nDepth = tx.SetMerkleBranch();
                vtxPrev.push_back(tx);

                if (nDepth < COPY_DEPTH)
                {
                    for (const CTxIn& txin : tx.vin)
                        vWorkQueue.push_back(txin.prevout.hash);
                }
            }
        }
    }

    reverse(vtxPrev.begin(), vtxPrev.end());
}

bool CWalletTx::WriteToDisk()
{
    return CWalletDB(pwallet->strWalletFile).WriteTx(GetHash(), *this);
}

// Scan the block chain (starting in pindexStart) for transactions
// from or to us. If fUpdate is true, found transactions that already
// exist in the wallet will be updated.
int CWallet::ScanForWalletTransactions(CBlockIndex* pindexStart, bool fUpdate)
{
    int ret = 0;

    CBlockIndex* pindex = pindexStart;
    int nUnreadable = 0;
    {
        LOCK(cs_wallet);
        while (pindex)
        {
            CBlock block;
            if (!block.ReadFromDisk(pindex, true))
            {
                // Nothing is taken from a block that failed its checks: a damaged transaction would be entered under a wrong hash
                LogError("ScanForWalletTransactions() : block %d could not be read", pindex->nHeight);
                nUnreadable++;
            }
            else
            {
                for (CTransaction& tx : block.vtx)
                {
                    if (AddToWalletIfInvolvingMe(tx, &block, fUpdate))
                        ret++;
                }
            }
            pindex = pindex->pnext;
        }
    }
    if (nUnreadable > 0)    // shown by getinfo and the status bar: without it a payment in such a block is missing without a word
        strMiscWarning = strprintf(_("Warning: %d block(s) could not be read while searching for wallet transactions, so the balance may be incomplete. See debug.log, then restart with -reindex."), nUnreadable);
    return ret;
}

int CWallet::ScanForWalletTransaction(const uint256& hashTx)
{
    CTransaction tx;
    tx.ReadFromDisk(COutPoint(hashTx, 0));
    if (AddToWalletIfInvolvingMe(tx, nullptr, true, true))
        return 1;
    return 0;
}

void CWallet::ReacceptWalletTransactions()
{
    CTxDB txdb("r");
    bool fRepeat = true;
    while (fRepeat)
    {
        LOCK(cs_wallet);
        fRepeat = false;
        vector<CDiskTxPos> vMissingTx;
        for (std::pair<const uint256, CWalletTx>& item : mapWallet)
        {
            CWalletTx& wtx = item.second;
            if (wtx.IsCoinBase() && wtx.IsSpent(0))
                continue;

            CTxIndex txindex;
            bool fUpdated = false;
            if (txdb.ReadTxIndex(wtx.GetHash(), txindex))
            {
                // Update fSpent if a tx got spent somewhere else by a copy of wallet.dat
                if (txindex.vSpent.size() != wtx.vout.size())
                {
                    LogPrintf("ERROR: ReacceptWalletTransactions() : txindex.vSpent.size() %d != wtx.vout.size() %d\n", (int)txindex.vSpent.size(), (int)wtx.vout.size());
                    continue;
                }
                for (unsigned int i = 0; i < txindex.vSpent.size(); i++)
                {
                    if (wtx.IsSpent(i))
                        continue;
                    if (!txindex.vSpent[i].IsNull() && IsMine(wtx.vout[i]))
                    {
                        wtx.MarkSpent(i);
                        fUpdated = true;
                        vMissingTx.push_back(txindex.vSpent[i]);
                    }
                }
                if (fUpdated)
                {
                    LogPrintf("ReacceptWalletTransactions found spent coin %sbc %s\n", FormatMoney(wtx.GetCredit()).c_str(), wtx.GetHash().ToString().c_str());
                    wtx.MarkDirty();
                    wtx.WriteToDisk();
                }
            }
            else
            {
                // Reaccept any txes of ours that aren't already in a block
                if (!wtx.IsCoinBase())
                    wtx.AcceptWalletTransaction(txdb, false);
            }
        }
        if (!vMissingTx.empty())
        {
            // TODO: optimize this to scan just part of the block chain?
            if (ScanForWalletTransactions(pindexGenesisBlock))
                fRepeat = true;  // Found missing transactions: re-do Reaccept.
        }
    }
}

void CWalletTx::RelayWalletTransaction(CTxDB& txdb)
{
    for (const CMerkleTx& tx : vtxPrev)
    {
        if (!tx.IsCoinBase())
        {
            uint256 hash = tx.GetHash();
            if (!txdb.ContainsTx(hash))
                RelayMessage(CInv(static_cast<int>(MsgType::Tx), hash), (CTransaction)tx);
        }
    }
    if (!IsCoinBase())
    {
        uint256 hash = GetHash();
        if (!txdb.ContainsTx(hash))
        {
            LogPrintf("Relaying wtx %s\n", hash.ToString().substr(0,10).c_str());
            RelayMessage(CInv(static_cast<int>(MsgType::Tx), hash), (CTransaction)*this);
        }
    }
}

void CWalletTx::RelayWalletTransaction()
{
   CTxDB txdb("r");
   RelayWalletTransaction(txdb);
}

void CWallet::ResendWalletTransactions()
{
    // Do this infrequently and randomly to avoid giving away
    // that these are our transactions.
    static int64 nNextTime;
    if (GetTime() < nNextTime)
        return;
    bool fFirst = (nNextTime == 0);
    nNextTime = GetTime() + GetRand(30 * 60);
    if (fFirst)
        return;

    // Only do it if there's been a new block since last time
    static int64 nLastTime;
    if (nTimeBestReceived < nLastTime)
        return;
    nLastTime = GetTime();

    // Rebroadcast any of our txes that aren't in a block yet
    LogPrintf("ResendWalletTransactions()\n");
    CTxDB txdb("r");
    {
        LOCK(cs_wallet);
        // Sort them in chronological order
        multimap<unsigned int, CWalletTx*> mapSorted;
        for (std::pair<const uint256, CWalletTx>& item : mapWallet)
        {
            CWalletTx& wtx = item.second;
            // As before for everything else (an unconfirmed payment received is announced again too); the one exception is a transaction that
            // touches a watched address and that we did not send: announcing it would tell the network which addresses this wallet follows
            // (one we sent is still ours to announce, whatever it pays).
            if (!wtx.IsFromMe() && IsWatchOnlyTx(wtx))
                continue;
            // Don't rebroadcast until it's had plenty of time that
            // it should have gotten in already by now.
            if (nTimeBestReceived - static_cast<int64>(wtx.nTimeReceived) > 5 * 60)
                mapSorted.insert({wtx.nTimeReceived, &wtx});
        }
        for (std::pair<const unsigned int, CWalletTx*>& item : mapSorted)
        {
            CWalletTx& wtx = *item.second;
            wtx.RelayWalletTransaction(txdb);
        }
    }
}






//////////////////////////////////////////////////////////////////////////////
//
// Actions
//


int64 CWallet::GetBalance() const
{
    int64 nTotal = 0;
    {
        LOCK(cs_wallet);
        for (const auto& item : mapWallet)
        {
            const CWalletTx* pcoin = &item.second;
            if (pcoin->IsFinal() && pcoin->IsConfirmed())
                nTotal += pcoin->GetAvailableCredit();
        }
    }

    return nTotal;
}

int64 CWallet::GetUnconfirmedBalance() const
{
    int64 nTotal = 0;
    {
        LOCK(cs_wallet);
        for (const auto& item : mapWallet)
        {
            const CWalletTx* pcoin = &item.second;
            if (!pcoin->IsFinal() || !pcoin->IsConfirmed())
                nTotal += pcoin->GetAvailableCredit();
        }
    }
    return nTotal;
}

int64 CWallet::GetImmatureBalance() const
{
    int64 nTotal = 0;
    {
        LOCK(cs_wallet);
        for (const auto& item : mapWallet)
        {
            const CWalletTx& pcoin = item.second;
            if (pcoin.IsCoinBase() && pcoin.GetBlocksToMaturity() > 0 && pcoin.GetDepthInMainChain() >= 2)
                nTotal += GetCredit(pcoin);
        }
    }
    return nTotal;
}

std::set<uint256> CWallet::GetConflicts(const CWalletTx& wtx) const
{
    std::set<uint256> result;
    // every coinbase has the same null prevout: they never conflict with each other, nor with anything else
    if (wtx.IsCoinBase())
        return result;
    LOCK(cs_wallet);
    const uint256 hash = wtx.GetHash();
    for (const auto& item : mapWallet)
    {
        if (item.first == hash)
            continue;
        if (item.second.IsCoinBase())
            continue;
        for (const CTxIn& other : item.second.vin)
        {
            bool fShared = false;
            for (const CTxIn& mine : wtx.vin)
                if (mine.prevout == other.prevout)
                {
                    fShared = true;
                    break;
                }
            if (fShared)
            {
                result.insert(item.first);
                break;
            }
        }
    }
    return result;
}

bool CWallet::IsConflicted(const CWalletTx& wtx) const
{
    if (wtx.IsCoinBase() || wtx.GetDepthInMainChain() >= 1)
        return false;
    LOCK(cs_wallet);
    for (const uint256& hashOther : GetConflicts(wtx))
    {
        auto it = mapWallet.find(hashOther);
        if (it != mapWallet.end() && it->second.GetDepthInMainChain() >= 1)
            return true;
    }
    return false;
}

// populate vCoins with vector of spendable COutputs
void CWallet::AvailableCoins(vector<COutput>& vCoins, bool fOnlyConfirmed, const CCoinControl* coinControl) const
{
    vCoins.clear();

    {
        LOCK(cs_wallet);
        for (const auto& item : mapWallet)
        {
            const CWalletTx* pcoin = &item.second;

            if (!pcoin->IsFinal())
                continue;

            if (fOnlyConfirmed && !pcoin->IsConfirmed())
                continue;

            if (pcoin->IsCoinBase() && pcoin->GetBlocksToMaturity() > 0)
                continue;

            // If output is less than minimum value, then don't include transaction.
            // This is to help deal with dust spam clogging up create transactions.
            for (unsigned int i = 0; i < pcoin->vout.size(); i++)
                if (!(pcoin->IsSpent(i)) && IsMine(pcoin->vout[i]) && pcoin->vout[i].nValue >= nMinimumInputValue &&
                    !IsLockedCoin(item.first, i) &&
                    (!coinControl || !coinControl->HasSelected() || coinControl->IsSelected(item.first, i)))
                    vCoins.emplace_back(pcoin, i, pcoin->GetDepthInMainChain());
        }
    }
}

void CWallet::LockCoin(const COutPoint& output)
{
    LOCK(cs_wallet);
    setLockedCoins.insert(output);
}

void CWallet::UnlockCoin(const COutPoint& output)
{
    LOCK(cs_wallet);
    setLockedCoins.erase(output);
}

void CWallet::UnlockAllCoins()
{
    LOCK(cs_wallet);
    setLockedCoins.clear();
}

bool CWallet::IsLockedCoin(const uint256& hash, unsigned int n) const
{
    LOCK(cs_wallet);
    return setLockedCoins.count(COutPoint(hash, n)) > 0;
}

void CWallet::ListLockedCoins(std::vector<COutPoint>& vOutpts) const
{
    LOCK(cs_wallet);
    vOutpts.assign(setLockedCoins.begin(), setLockedCoins.end());
}

static void ApproximateBestSubset(vector<pair<int64, pair<const CWalletTx*,unsigned int> > >vValue, int64 nTotalLower, int64 nTargetValue,
                                  vector<char>& vfBest, int64& nBest, int iterations = 1000)
{
    vector<char> vfIncluded;
    // one draw from the system RNG per call, not one per coin per pass: this runs up to 1000 times over every coin, under cs_main
    std::mt19937 rng{static_cast<std::mt19937::result_type>(GetRandInt(std::numeric_limits<int>::max()))};

    vfBest.assign(vValue.size(), true);
    nBest = nTotalLower;

    for (int nRep = 0; nRep < iterations && nBest != nTargetValue; nRep++)
    {
        vfIncluded.assign(vValue.size(), false);
        int64 nTotal = 0;
        bool fReachedTarget = false;
        for (int nPass = 0; nPass < 2 && !fReachedTarget; nPass++)
        {
            for (unsigned int i = 0; i < vValue.size(); i++)
            {
                if (nPass == 0 ? (rng() & 1) : !vfIncluded[i])
                {
                    nTotal += vValue[i].first;
                    vfIncluded[i] = true;
                    if (nTotal >= nTargetValue)
                    {
                        fReachedTarget = true;
                        if (nTotal < nBest)
                        {
                            nBest = nTotal;
                            vfBest = vfIncluded;
                        }
                        nTotal -= vValue[i].first;
                        vfIncluded[i] = false;
                    }
                }
            }
        }
    }
}

bool CWallet::SelectCoinsMinConf(int64 nTargetValue, int nConfMine, int nConfTheirs, vector<COutput> vCoins,
                                 set<pair<const CWalletTx*,unsigned int> >& setCoinsRet, int64& nValueRet) const
{
    setCoinsRet.clear();
    nValueRet = 0;

    // List of values less than target
    pair<int64, pair<const CWalletTx*,unsigned int> > coinLowestLarger;
    coinLowestLarger.first = std::numeric_limits<int64>::max();
    coinLowestLarger.second.first = nullptr;
    vector<pair<int64, pair<const CWalletTx*,unsigned int> > > vValue;
    int64 nTotalLower = 0;

    std::shuffle(vCoins.begin(), vCoins.end(),
        std::mt19937{static_cast<std::mt19937::result_type>(GetRandInt(std::numeric_limits<int>::max()))});

    for (COutput output : vCoins)
    {
        const CWalletTx *pcoin = output.tx;

        if (output.nDepth < (pcoin->IsFromMe() ? nConfMine : nConfTheirs))
            continue;

        int i = output.i;
        int64 n = pcoin->vout[i].nValue;

        pair<int64,pair<const CWalletTx*,unsigned int> > coin = {n, {pcoin, i}};

        if (n == nTargetValue)
        {
            setCoinsRet.insert(coin.second);
            nValueRet += coin.first;
            return true;
        }
        else if (n < nTargetValue + CENT)
        {
            vValue.push_back(coin);
            nTotalLower += n;
        }
        else if (n < coinLowestLarger.first)
        {
            coinLowestLarger = coin;
        }
    }

    if (nTotalLower == nTargetValue)
    {
        for (const auto& value : vValue)
        {
            setCoinsRet.insert(value.second);
            nValueRet += value.first;
        }
        return true;
    }

    if (nTotalLower < nTargetValue)
    {
        if (coinLowestLarger.second.first == nullptr)
            return false;
        setCoinsRet.insert(coinLowestLarger.second);
        nValueRet += coinLowestLarger.first;
        return true;
    }

    // Solve subset sum by stochastic approximation
    sort(vValue.rbegin(), vValue.rend(), CompareValueOnly());
    vector<char> vfBest;
    int64 nBest;

    ApproximateBestSubset(vValue, nTotalLower, nTargetValue, vfBest, nBest, 1000);
    if (nBest != nTargetValue && nTotalLower >= nTargetValue + CENT)
        ApproximateBestSubset(vValue, nTotalLower, nTargetValue + CENT, vfBest, nBest, 1000);

    // If we have a bigger coin and (either the stochastic approximation didn't find a good solution,
    //                                   or the next bigger coin is closer), return the bigger coin
    if (coinLowestLarger.second.first &&
        ((nBest != nTargetValue && nBest < nTargetValue + CENT) || coinLowestLarger.first <= nBest))
    {
        setCoinsRet.insert(coinLowestLarger.second);
        nValueRet += coinLowestLarger.first;
    }
    else {
        for (unsigned int i = 0; i < vValue.size(); i++)
            if (vfBest[i])
            {
                setCoinsRet.insert(vValue[i].second);
                nValueRet += vValue[i].first;
            }

        //// debug print
        LogPrintf("SelectCoins() best subset: ");
        for (unsigned int i = 0; i < vValue.size(); i++)
            if (vfBest[i])
                LogPrintf("%s ", FormatMoney(vValue[i].first).c_str());
        LogPrintf("total %s\n", FormatMoney(nBest).c_str());
    }

    return true;
}

bool CWallet::SelectCoins(int64 nTargetValue, set<pair<const CWalletTx*,unsigned int> >& setCoinsRet, int64& nValueRet,
                          const CCoinControl* coinControl) const
{
    vector<COutput> vCoins;
    AvailableCoins(vCoins, true, coinControl);

    // Coin control: spend exactly the user's selection, or fail if it isn't
    // enough. Stale picks (since spent, or now locked) were already dropped
    // by AvailableCoins.
    if (coinControl && coinControl->HasSelected())
    {
        setCoinsRet.clear();
        nValueRet = 0;
        for (const COutput& out : vCoins)
        {
            nValueRet += out.tx->vout[out.i].nValue;
            setCoinsRet.insert(make_pair(out.tx, out.i));
        }
        return !setCoinsRet.empty() && nValueRet >= nTargetValue;
    }

    return (SelectCoinsMinConf(nTargetValue, 1, 6, vCoins, setCoinsRet, nValueRet) ||
            SelectCoinsMinConf(nTargetValue, 1, 1, vCoins, setCoinsRet, nValueRet) ||
            SelectCoinsMinConf(nTargetValue, 0, 1, vCoins, setCoinsRet, nValueRet));
}




bool CWallet::CreateTransaction(const vector<pair<CScript, int64> >& vecSend, CWalletTx& wtxNew, CReserveKey& reservekey, int64& nFeeRet,
                                const CCoinControl* coinControl)
{
    int64 nValue = 0;
    for (const std::pair<CScript, int64>& s : vecSend)
    {
        // Every amount, and every running total, must be a possible amount of money: a signed sum that wraps is
        // undefined behaviour, and a negative one used to be noticed only by looking at the total afterwards
        if (s.second < 0 || !MoneyRange(s.second))
            return false;
        nValue += s.second;
        if (!MoneyRange(nValue))
            return false;
    }
    if (vecSend.empty() || nValue < 0)
        return false;

    wtxNew.BindWallet(this);

    {
        LOCK2(cs_main, cs_wallet);
        // txdb must be opened before the mapWallet lock
        CTxDB txdb("r");
        {
            nFeeRet = nTransactionFee;
            while(true)
            {
                wtxNew.vin.clear();
                wtxNew.vout.clear();
                wtxNew.fFromMe = true;

                int64 nTotalValue = nValue + nFeeRet;
                double dPriority = 0;
                // vouts to the payees
                for (const std::pair<CScript, int64>& s : vecSend)
                    wtxNew.vout.emplace_back(s.second, s.first);

                // Choose coins to use
                set<pair<const CWalletTx*,unsigned int> > setCoins;
                int64 nValueIn = 0;
                if (!SelectCoins(nTotalValue, setCoins, nValueIn, coinControl))
                    return false;
                for (std::pair<const CWalletTx*, unsigned int> pcoin : setCoins)
                {
                    int64 nCredit = pcoin.first->vout[pcoin.second].nValue;
                    dPriority += static_cast<double>(nCredit) * pcoin.first->GetDepthInMainChain();
                }

                int64 nChange = nValueIn - nValue - nFeeRet;
                // if sub-cent change is required, the fee must be raised to at least MIN_TX_FEE
                // or until nChange becomes zero
                // NOTE: this depends on the exact behaviour of GetMinFee
                if (nFeeRet < MIN_TX_FEE && nChange > 0 && nChange < COIN)
                {
                    int64 nMoveToFee = min(nChange, MIN_TX_FEE - nFeeRet);
                    nChange -= nMoveToFee;
                    nFeeRet += nMoveToFee;
                }

                if (nChange > 0)
                {
                    // Note: We use a new key here to keep it from being obvious which side is the change.
                    //  The drawback is that by not reusing a previous key, the change may be lost if a
                    //  backup is restored, if the backup doesn't have the new private key for the change.
                    //  If we reused the old key, it would be possible to add code to look for and
                    //  rediscover unknown transactions that were written with keys of ours to recover
                    //  post-backup change.

                    CScript scriptChange;
                    if (coinControl && coinControl->HasCustomChange())
                    {
                        // Coin control: change goes where the user asked;
                        // no keypool key is used.
                        scriptChange.SetDestination(coinControl->destChange);
                        reservekey.ReturnKey();
                    }
                    else
                    {
                        // Reserve a new key pair from key pool
                        CPubKey vchPubKey = reservekey.GetReservedKey();
                        if (!vchPubKey.IsValid())
                        {
                            LogPrintf("CreateTransaction(): no key for the change: the key pool is empty and the wallet has no default key\n");
                            return false;
                        }
                        scriptChange.SetDestination(vchPubKey.GetID());
                    }

                    // Insert change txn at random position, the last one included: GetRandInt(n) is 0..n-1, so
                    // with n outputs there are n+1 places. (With one recipient the change used to be always
                    // output 0, which made every send of this wallet easy to read off the chain.)
                    auto position = wtxNew.vout.begin()+GetRandInt(wtxNew.vout.size() + 1);
                    wtxNew.vout.insert(position, CTxOut(nChange, scriptChange));
                }
                else
                    reservekey.ReturnKey();

                // Fill vin
                for (const std::pair<const CWalletTx*,unsigned int>& coin : setCoins)
                    wtxNew.vin.emplace_back(coin.first->GetHash(),coin.second);
                // -walletrbf: say that the transaction may be replaced by one that pays more (BIP 125), so bumpfee can
                if (GetBoolArg("-walletrbf", false))
                    for (CTxIn& txin : wtxNew.vin)
                        txin.nSequence = 0xfffffffd;

                // Sign
                int nIn = 0;
                for (const std::pair<const CWalletTx*,unsigned int>& coin : setCoins)
                    if (!SignSignature(*this, *coin.first, wtxNew, nIn++))
                        return false;

                // Limit size
                unsigned int nBytes = ::GetSerializeSize(*static_cast<const CTransaction*>(&wtxNew), SER_NETWORK, PROTOCOL_VERSION);
                if (nBytes >= MAX_BLOCK_SIZE_GEN/5)
                    return false;
                dPriority /= nBytes;

                // Check that enough fee is included
                int64 nPayFee = nTransactionFee * (1 + static_cast<int64>(nBytes) / 1000);
                bool fAllowFree = CTransaction::AllowFree(dPriority);
                int64 nMinFee = wtxNew.GetMinFee(1, fAllowFree, GetMinFee_mode::GMF_SEND);
                if (nFeeRet < max(nPayFee, nMinFee))
                {
                    nFeeRet = max(nPayFee, nMinFee);
                    continue;
                }
                if (nFeeRet > nMaxTxFee)
                {
                    LogPrintf("CreateTransaction() : the fee of %s is over -maxtxfee (%s)\n", FormatMoney(nFeeRet).c_str(), FormatMoney(nMaxTxFee).c_str());
                    return false;
                }

                // Fill vtxPrev by copying from previous transactions vtxPrev
                wtxNew.AddSupportingTransactions(txdb);
                wtxNew.fTimeReceivedIsTxTime = true;

                break;
            }
        }
    }
    return true;
}

bool CWallet::CreateTransaction(CScript scriptPubKey, int64 nValue, CWalletTx& wtxNew, CReserveKey& reservekey, int64& nFeeRet)
{
    vector< pair<CScript, int64> > vecSend;
    vecSend.emplace_back(scriptPubKey, nValue);
    return CreateTransaction(vecSend, wtxNew, reservekey, nFeeRet);
}

// Call after CreateTransaction unless you want to abort
bool CWallet::CommitTransaction(CWalletTx& wtxNew, CReserveKey& reservekey)
{
    {
        LOCK2(cs_main, cs_wallet);

        // Ask the mempool first, without storing anything: a transaction it would refuse must not leave the wallet with its
        // coins marked spent and nothing on the network. (Before, the coins were marked and the refusal came after.)
        {
            CTxDB txdb("r");
            CTxAcceptCheck check;
            check.fTestOnly = true;
            bool fMissingInputs = false;
            if (!wtxNew.CTransaction::AcceptToMemoryPool(txdb, true, &fMissingInputs, &check))
            {
                LogPrintf("CommitTransaction() : the transaction was refused before it was recorded: %s%s\n", check.strReject.c_str(), fMissingInputs ? " (missing inputs)" : "");
                return false;
            }
        }

        LogPrintf("CommitTransaction:\n%s", wtxNew.ToString().c_str());
        {
            // This is only to keep the database open to defeat the auto-flush for the
            // duration of this scope.  This is the only place where this optimization
            // maybe makes sense; please don't do it anywhere else.
            std::unique_ptr<CWalletDB> pwalletdb;
            if (fFileBacked)
                pwalletdb = std::make_unique<CWalletDB>(strWalletFile, "r");

            // Take key pair from key pool so it won't be used again
            reservekey.KeepKey();

            // Add tx to wallet, because if it has change it's also ours,
            // otherwise just for transaction history.
            AddToWallet(wtxNew);

            // Mark old coins as spent
            set<CWalletTx*> setCoins;
            for (const CTxIn& txin : wtxNew.vin)
            {
                CWalletTx &coin = mapWallet[txin.prevout.hash];
                coin.BindWallet(this);
                coin.MarkSpent(txin.prevout.n);
                coin.WriteToDisk();
                NotifyTransactionChanged(this, coin.GetHash(), ChangeType::CT_UPDATED);
            }
        }

        // Track how many getdata requests our transaction gets
        mapRequestCount[wtxNew.GetHash()] = 0;

        // Broadcast
        if (!wtxNew.AcceptToMemoryPool())
        {
            // This must not fail. The transaction has already been signed and recorded.
            LogPrintf("CommitTransaction() : Error: Transaction not valid");
            return false;
        }
        wtxNew.RelayWalletTransaction();
    }
    return true;
}




string CWallet::SendMoney(CScript scriptPubKey, int64 nValue, CWalletTx& wtxNew, bool fAskFee)
{
    CReserveKey reservekey(this);
    int64 nFeeRequired;

    if (IsLocked())
    {
        string strError = _("Error: Wallet locked, unable to create transaction  ");
        LogPrintf("SendMoney() : %s", strError.c_str());
        return strError;
    }
    if (!CreateTransaction(scriptPubKey, nValue, wtxNew, reservekey, nFeeRequired))
    {
        string strError;
        if (nFeeRequired > nMaxTxFee)
            strError = strprintf(_("Error: The fee for this transaction, %s, is more than -maxtxfee (%s). Send less in one transaction, or raise -maxtxfee.  "), FormatMoney(nFeeRequired).c_str(), FormatMoney(nMaxTxFee).c_str());
        else if (nValue + nFeeRequired > GetBalance())
            strError = strprintf(_("Error: This transaction requires a transaction fee of at least %s because of its amount, complexity, or use of recently received funds  "), FormatMoney(nFeeRequired).c_str());
        else
            strError = _("Error: Transaction creation failed  ");
        LogPrintf("SendMoney() : %s", strError.c_str());
        return strError;
    }

    if (fAskFee && !uiInterface.ThreadSafeAskFee(nFeeRequired, _("Sending...")))
        return "ABORTED";

    if (!CommitTransaction(wtxNew, reservekey))
        return _("Error: The transaction was rejected.  This might happen if some of the coins in your wallet were already spent, such as if you used a copy of wallet.dat and coins were spent in the copy but not marked as spent here.");

    return "";
}



string CWallet::SendMoneyToDestination(const CTxDestination& address, int64 nValue, CWalletTx& wtxNew, bool fAskFee)
{
    // Check amount
    if (nValue <= 0)
        return _("Invalid amount");
    if (nValue + nTransactionFee > GetBalance())
        return _("Insufficient funds");

    // Parse Bitcoin address
    CScript scriptPubKey;
    scriptPubKey.SetDestination(address);

    return SendMoney(scriptPubKey, nValue, wtxNew, fAskFee);
}




int CWallet::LoadWallet(bool& fFirstRunRet)
{
    if (!fFileBacked)
        return false;
    fFirstRunRet = false;
    int nLoadWalletRet = CWalletDB(strWalletFile,"cr+").LoadWallet(this);
    if (nLoadWalletRet == DB_NEED_REWRITE)
    {
        if (RewriteWalletStorage(strWalletFile, "\x04pool"))
        {
            setKeyPool.clear();
            // Note: can't top-up keypool here, because wallet is locked.
            // User will be prompted to unlock wallet the next operation
            // the requires a new key.
        }
        nLoadWalletRet = DB_NEED_REWRITE;
    }

    if (nLoadWalletRet != DB_LOAD_OK)
        return nLoadWalletRet;
    fFirstRunRet = !vchDefaultKey.IsValid();

    // HD wallets made by 4.5 to 4.8 carry the old, too low minimum version: raise it, so releases before HD refuse
    // to open them from now on
    if (IsHDEnabled())
    {
        if (GetBoolArg("-walletcompat", false))
        {
            // Put the old number back, so that an older release can open the wallet (the gate cannot otherwise be undone)
            // but never below what a scrypt passphrase needs: an older release would open the wallet and then call the right
            // passphrase incorrect
            int nCompat = static_cast<int>(WalletFeature::FEATURE_HD_LEGACY);
            for (const MasterKeyMap::value_type& pMasterKey : mapMasterKeys)
                if (pMasterKey.second.nDerivationMethod == WALLET_DERIVATION_SCRYPT)
                    nCompat = std::max(nCompat, static_cast<int>(WalletFeature::FEATURE_SCRYPT_KDF));
            if (nWalletVersion > nCompat)
            {
                nWalletVersion = nCompat;
                if (fFileBacked)
                    CWalletDB(strWalletFile).WriteMinVersion(nWalletVersion);
            }
            LogPrintf("-walletcompat: the wallet's minimum version is %d; releases from before HD wallets will open it and ignore the HD seed\n", nWalletVersion);
        }
        else
            SetMinVersion(WalletFeature::FEATURE_HD);
    }

    nWalletThreadsRunning++;
    if (!CreateThread(ThreadFlushWalletDB, &strWalletFile))
        nWalletThreadsRunning--;
    return DB_LOAD_OK;
}


bool CWallet::SetAddressBookName(const CTxDestination& address, const string& strName)
{
    auto mi = mapAddressBook.find(address);
    mapAddressBook[address] = strName;
    NotifyAddressBookChanged(this, address, strName, ::IsMine(*this, address), (mi == mapAddressBook.end()) ? ChangeType::CT_NEW : ChangeType::CT_UPDATED);
    if (!fFileBacked)
        return false;
    return CWalletDB(strWalletFile).WriteName(CBitcoinAddress(address).ToString(), strName);
}

bool CWallet::DelAddressBookName(const CTxDestination& address)
{
    mapAddressBook.erase(address);
    NotifyAddressBookChanged(this, address, "", ::IsMine(*this, address), ChangeType::CT_DELETED);
    if (!fFileBacked)
        return false;
    return CWalletDB(strWalletFile).EraseName(CBitcoinAddress(address).ToString());
}


void CWallet::PrintWallet(const CBlock& block)
{
    {
        LOCK(cs_wallet);
        if (mapWallet.count(block.vtx[0].GetHash()))
        {
            CWalletTx& wtx = mapWallet[block.vtx[0].GetHash()];
            LogPrintf("    mine:  %d  %d  %" PRI64d "", wtx.GetDepthInMainChain(), wtx.GetBlocksToMaturity(), wtx.GetCredit());
        }
    }
    LogPrintf("\n");
}

bool CWallet::GetTransaction(const uint256 &hashTx, CWalletTx& wtx)
{
    {
        LOCK(cs_wallet);
        auto mi = mapWallet.find(hashTx);
        if (mi != mapWallet.end())
        {
            wtx = (*mi).second;
            return true;
        }
    }
    return false;
}

bool CWallet::SetDefaultKey(const CPubKey &vchPubKey)
{
    if (fFileBacked)
    {
        if (!CWalletDB(strWalletFile).WriteDefaultKey(vchPubKey))
            return false;
    }
    vchDefaultKey = vchPubKey;
    return true;
}

bool GetWalletFile(CWallet* pwallet, string &strWalletFileOut)
{
    if (!pwallet->fFileBacked)
        return false;
    strWalletFileOut = pwallet->strWalletFile;
    return true;
}

//
// Mark old keypool keys as used,
// and generate all new keys
//
bool CWallet::RestoreHDKeys(unsigned int nGap, int& nUsedRet, std::string& strError)
{
    LOCK2(cs_main, cs_wallet);
    if (!IsHDSeedAvailable() || IsLocked())
    {
        strError = "The HD seed is not available (unlock the wallet first)";
        return false;
    }
    nGap = std::max(1u, nGap);

    // keys 0 .. nDerived-1 are in the key store; mapIndex says which index each one is
    unsigned int nDerived = 0;
    std::map<CKeyID, unsigned int> mapIndex;
    auto DeriveTo = [&](unsigned int nTo) {
        for (; nDerived < nTo; nDerived++)
        {
            CKey key;
            if (!DeriveHDChild(hdMasterKey, nDerived, key))
                return false;
            const CKeyID keyid = key.GetPubKey().GetID();
            // a key that is already here (an earlier restore of the same phrase, or the key pool) is not an error
            const std::string strPath = strprintf("m/44'/%u'/0'/0/%u", (unsigned)HD_COIN_TYPE, (unsigned)nDerived);
            if (!HaveKey(keyid))
            {
                // a restored key may already have years of history: its birth is unknown (0), not today (which would start a later
                // backup's rescan at today and miss everything before it). It is a new key here, so its metadata is new too.
                CKeyMetadata meta(0);
                meta.strHDKeypath = strPath;
                if (!AddKeyWithMetadata(key, meta))
                    return false;
            }
            else
            {
                // a key the wallet has keeps its creation time; it only gets the path if it had none
                auto itMeta = mapKeyMetadata.find(keyid);
                if (itMeta != mapKeyMetadata.end() && itMeta->second.strHDKeypath.empty())
                {
                    CKeyMetadata meta = itMeta->second;
                    meta.strHDKeypath = strPath;
                    SetKeyMetadata(key.GetPubKey(), meta);
                }
            }
            mapIndex[keyid] = nDerived;
        }
        return true;
    };

    // Look for the last key that has been paid. Each round derives nGap keys past the last one found and rescans; it ends
    // when a round finds nothing further.
    int nHighest = -1;
    while (true)
    {
        if (!DeriveTo(static_cast<unsigned int>(nHighest + 1) + nGap))
        {
            strError = "Could not derive the HD keys";
            return false;
        }
        ScanForWalletTransactions(pindexGenesisBlock, true);

        int nFound = nHighest;
        for (const auto& item : mapWallet)
            for (const CTxOut& txout : item.second.vout)
            {
                CTxDestination dest;
                if (!ExtractDestination(txout.scriptPubKey, dest))
                    continue;
                const CKeyID* pkeyid = std::get_if<CKeyID>(&dest);
                auto it = pkeyid ? mapIndex.find(*pkeyid) : mapIndex.end();
                if (it != mapIndex.end())
                    nFound = std::max(nFound, static_cast<int>(it->second));
            }
        if (nFound == nHighest)
            break;
        nHighest = nFound;
        if (nDerived > 1000000)       // a runaway guard: a million keys is not a wallet
            break;
    }

    // The next address is the first one never used. (The keys before it stay in the key store: coins sent to any of them
    // are the wallet's.)
    // (Never lower it: restoring the phrase the wallet already uses must not hand out addresses it has given out before,
    // and those are not on the chain yet.)
    nHDExternalIndex = std::max(nHDExternalIndex, static_cast<uint32_t>(nHighest + 1));
    if (fFileBacked)
        CWalletDB(strWalletFile).WriteHDChain(nHDExternalIndex);
    nUsedRet = nHighest + 1;
    ReacceptWalletTransactions();
    return true;
}

bool CWallet::UseHDSeed(const std::string& mnemonic, bool fRestore, int& nUsedRet, std::string& strError)
{
    // The phrase the wallet already uses: keep its key pool. Rebuilding it would skip a pool's worth of indices, and a later
    // restore, which only looks a key pool ahead of the last used key, would not find addresses past the gap.
    const bool fSameSeed = IsHDEnabled() && !IsLocked() && GetHDMnemonic() == bip39::NormaliseMnemonic(mnemonic);

    if (!SetHDSeedFromMnemonic(mnemonic, strError))
        return false;

    nUsedRet = 0;
    if (fRestore)
    {
        const unsigned int nGap = static_cast<unsigned int>(std::max<int64_t>(1, std::min<int64_t>(GetArg("-hdrestoregap", 1000), 100000)));
        if (!RestoreHDKeys(nGap, nUsedRet, strError))
            return false;
    }

    // Rebuild the keypool so new addresses come from the HD seed.
    if (!fSameSeed)
        NewKeyPool();
    return true;
}

bool CWallet::NewKeyPool()
{
    {
        LOCK(cs_wallet);
        CWalletDB walletdb(strWalletFile);
        for (int64 nIndex : setKeyPool)
            walletdb.ErasePool(nIndex);
        setKeyPool.clear();

        if (IsLocked())
            return false;

        int64 nKeys = max(GetArg("-keypool", 100), static_cast<int64>(0));
        {
            CDeferKeySync defer(fDeferKeySync);
            for (int i = 0; i < nKeys; i++)
            {
                int64 nIndex = i+1;
                walletdb.WritePool(nIndex, CKeyPool(GenerateNewKey()));
                setKeyPool.insert(nIndex);
            }
        }
        SyncKeys();
        LogPrintf("CWallet::NewKeyPool wrote %" PRI64d " new keys\n", nKeys);
    }
    return true;
}

bool CWallet::Lock()
{
    LOCK(cs_wallet);
    if (!CCryptoKeyStore::Lock())
        return false;
    WipeHDSecrets();
    return true;
}

void CWallet::WipeHDSecrets()
{
    LOCK(cs_wallet);
    // Only when the encrypted copy of the phrase exists to bring it back at the next unlock
    if (vchCryptedHDMnemonic.empty())
        return;
    if (!strHDMnemonic.empty())
        OPENSSL_cleanse(&strHDMnemonic[0], strHDMnemonic.size());
    strHDMnemonic.clear();
    strHDMnemonic.shrink_to_fit();
    // CKey assignment (EC_KEY_copy) keeps the private scalar of a key it is given none for: free it explicitly
    hdMasterKey.key.Reset();
    OPENSSL_cleanse(hdMasterKey.vchChainCode, sizeof(hdMasterKey.vchChainCode));
    hdMasterKey = CExtKey();
    fHDMasterLoaded = false;
}

bool CWallet::TopUpKeyPool()
{
    {
        LOCK(cs_wallet);

        if (IsLocked())
            return false;

        CWalletDB walletdb(strWalletFile);

        // Top up key pool
        unsigned int nTargetSize = max(GetArg("-keypool", 100), 0LL);
        if (setKeyPool.size() < nTargetSize + 1)
        {
            {
                CDeferKeySync defer(fDeferKeySync);
                while (setKeyPool.size() < (nTargetSize + 1))
                {
                    int64 nEnd = 1;
                    if (!setKeyPool.empty())
                        nEnd = *(--setKeyPool.end()) + 1;
                    if (!walletdb.WritePool(nEnd, CKeyPool(GenerateNewKey())))
                        throw runtime_error("TopUpKeyPool() : writing generated key failed");
                    setKeyPool.insert(nEnd);
                    LogPrintf("keypool added key %" PRI64d ", size=%d\n", nEnd, (int)setKeyPool.size());
                }
            }
            SyncKeys();
        }
    }
    return true;
}

void CWallet::ReserveKeyFromKeyPool(int64& nIndex, CKeyPool& keypool)
{
    nIndex = -1;
    keypool.vchPubKey = CPubKey();
    {
        LOCK(cs_wallet);

        if (!IsLocked())
            TopUpKeyPool();

        // Get the oldest key
        if(setKeyPool.empty())
            return;

        CWalletDB walletdb(strWalletFile);

        // A pool entry that cannot be read, or that names a key this wallet does not have (the file was edited, restored from
        // somewhere else, or damaged) is of no use to anyone: it is removed and the next one is taken. Throwing made
        // getnewaddress and every send with change fail, once for each such entry, and left the entry in the file to do it
        // again at the next start.
        while (!setKeyPool.empty())
        {
            nIndex = *(setKeyPool.begin());
            setKeyPool.erase(setKeyPool.begin());
            if (walletdb.ReadPool(nIndex, keypool) && keypool.vchPubKey.IsValid() && HaveKey(keypool.vchPubKey.GetID()))
            {
                LogPrintf("keypool reserve %" PRI64d "\n", nIndex);
                return;
            }
            LogPrintf("keypool entry %" PRI64d " is not a key of this wallet: removed\n", nIndex);
            walletdb.ErasePool(nIndex);
        }
        nIndex = -1;
        keypool.vchPubKey = CPubKey();
    }
}

int64 CWallet::AddReserveKey(const CKeyPool& keypool)
{
    {
        LOCK2(cs_main, cs_wallet);
        CWalletDB walletdb(strWalletFile);

        int64 nIndex = 1 + *(--setKeyPool.end());
        if (!walletdb.WritePool(nIndex, keypool))
            throw runtime_error("AddReserveKey() : writing added key failed");
        setKeyPool.insert(nIndex);
        return nIndex;
    }
    return -1;
}

void CWallet::KeepKey(int64 nIndex)
{
    // Remove from key pool
    if (fFileBacked)
    {
        CWalletDB walletdb(strWalletFile);
        walletdb.ErasePool(nIndex);
    }
    LogPrintf("keypool keep %" PRI64d "\n", nIndex);
}

void CWallet::ReturnKey(int64 nIndex)
{
    // Return to key pool
    {
        LOCK(cs_wallet);
        setKeyPool.insert(nIndex);
    }
    LogPrintf("keypool return %" PRI64d "\n", nIndex);
}

bool CWallet::GetKeyFromPool(CPubKey& result, bool fAllowReuse)
{
    int64 nIndex = 0;
    CKeyPool keypool;
    {
        LOCK(cs_wallet);
        ReserveKeyFromKeyPool(nIndex, keypool);
        if (nIndex == -1)
        {
            if (fAllowReuse && vchDefaultKey.IsValid())
            {
                result = vchDefaultKey;
                return true;
            }
            if (IsLocked()) return false;
            result = GenerateNewKey();
            return true;
        }
        KeepKey(nIndex);
        result = keypool.vchPubKey;
    }
    return true;
}

int64 CWallet::GetOldestKeyPoolTime()
{
    int64 nIndex = 0;
    CKeyPool keypool;
    ReserveKeyFromKeyPool(nIndex, keypool);
    if (nIndex == -1)
        return GetTime();
    ReturnKey(nIndex);
    return keypool.nTime;
}

CPubKey CReserveKey::GetReservedKey()
{
    if (nIndex == -1)
    {
        CKeyPool keypool;
        pwallet->ReserveKeyFromKeyPool(nIndex, keypool);
        if (nIndex != -1)
            vchPubKey = keypool.vchPubKey;
        else
        {
            LogPrintf("CReserveKey::GetReservedKey(): Warning: using default key instead of a new key, top up your keypool.");
            vchPubKey = pwallet->vchDefaultKey;
        }
    }
    // may be invalid: no key in the pool, nor a default key; the callers say so
    return vchPubKey;
}

void CReserveKey::KeepKey()
{
    if (nIndex != -1)
        pwallet->KeepKey(nIndex);
    nIndex = -1;
    vchPubKey = CPubKey();
}

void CReserveKey::ReturnKey()
{
    if (nIndex != -1)
        pwallet->ReturnKey(nIndex);
    nIndex = -1;
    vchPubKey = CPubKey();
}

void CWallet::GetAllReserveKeys(set<CKeyID>& setAddress)
{
    setAddress.clear();

    CWalletDB walletdb(strWalletFile);

    LOCK2(cs_main, cs_wallet);
    for (const int64& id : setKeyPool)
    {
        CKeyPool keypool;
        // an entry that is not one of this wallet's keys is not listed (ReserveKeyFromKeyPool removes it when it comes to it)
        if (!walletdb.ReadPool(id, keypool) || !keypool.vchPubKey.IsValid())
            continue;
        CKeyID keyID = keypool.vchPubKey.GetID();
        if (!HaveKey(keyID))
            continue;
        setAddress.insert(keyID);
    }
}

void CWallet::UpdatedTransaction(const uint256 &hashTx)
{
    {
        LOCK(cs_wallet);
        // Only notify UI if this transaction is in this wallet
        auto mi = mapWallet.find(hashTx);
        if (mi != mapWallet.end())
            NotifyTransactionChanged(this, hashTx, ChangeType::CT_UPDATED);
    }
}
