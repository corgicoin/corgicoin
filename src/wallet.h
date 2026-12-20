// Copyright (c) 2009-2010 Satoshi Nakamoto
// Copyright (c) 2009-2012 The Bitcoin developers
// Copyright (c) 2011-2012 Litecoin Developers
// Copyright (c) 2013 Dogecoin Developers
// Copyright (c) 2014-2026 Corgicoin Developers
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_WALLET_H
#define BITCOIN_WALLET_H

#include <memory>

#include "main.h"
#include "key.h"
#include "keystore.h"
#include "script.h"
#include "ui_interface.h"
#include "logging.h"
#include "bip32.h"

class CWalletTx;
class CReserveKey;
class COutput;
class CCoinControl;

#include "walletdb.h"

/** (client) version numbers for particular wallet features */
enum class WalletFeature
{
    FEATURE_BASE = 10500, // the earliest version new wallets supports (only useful for getinfo's clientversion output)

    FEATURE_WALLETCRYPT = 40000, // wallet encryption
    FEATURE_COMPRPUBKEY = 60000, // compressed public keys
    // BIP32/39 hierarchical deterministic keys. This is the client version that first had them (4.5.0.0): the
    // wallet's minimum version is compared with CLIENT_VERSION, so a number below the client versions of the 4.x
    // releases that predate HD (130000 was) let those releases open an HD wallet. They skip the HD records and top
    // the key pool up with random keys that the recovery phrase does not cover.
    FEATURE_HD = 4050000,

    // What releases before this gate recorded for an HD wallet. Only used with -walletcompat.
    FEATURE_HD_LEGACY = 130000,

    // A wallet whose passphrase is derived with scrypt (-walletkdf=scrypt). Older releases cannot derive that key: they would say
    // "incorrect passphrase" for the right one, so the wallet is marked as needing this version and they say what is wrong.
    // It is the first release that has it, 4.11.0.0: 4.10.0.0 is out without scrypt and would open such a wallet (the minimum
    // version is compared with CLIENT_VERSION). static_assert in wallet.cpp.
    FEATURE_SCRYPT_KDF = 4110000,

    FEATURE_LATEST = 4050000
};

/** The minimum version to record for an HD wallet, and for a wallet made or upgraded to the latest format. With
 *  -walletcompat the old, low number: any 4.x release then opens the wallet, as before. Those that predate HD skip the HD
 *  records and top the key pool up with random keys that the recovery phrase does not cover, so use it only to open a
 *  wallet in an old release on purpose. */
WalletFeature HDWalletFeature();

/** Wallet background threads still running (the flush thread, key pool top-ups, the relock timer). Shutdown() waits for them before it
 *  frees the wallet and the process exits: one still running then locks a mutex that is being destroyed (an abort at exit). The
 *  code that starts such a thread counts it before starting it, and the thread uncounts itself when it ends (WalletThreadGuard). */
extern std::atomic<int> nWalletThreadsRunning;
struct WalletThreadGuard
{
    ~WalletThreadGuard() { nWalletThreadsRunning--; }
};
WalletFeature LatestWalletFeature();

// BIP44 coin type for CorgiCoin HD derivation: m/44'/HD_COIN_TYPE'/0'/0/index.
// Wallet-local only (not consensus); fixed so a seed always maps to the same
// addresses. See doc/hd-wallet-spec.md.
static constexpr uint32_t HD_COIN_TYPE = 99;


/** What the wallet knows about a key besides the key: when it was made or imported, and for an HD key where it sits.
 *  A wallet that restores from a key's birth time instead of from the first block saves a rescan of the whole chain. */
class CKeyMetadata
{
public:
    int64 nCreateTime;          // seconds since the epoch; 0 if unknown (a key from before this was recorded)
    std::string strHDKeypath;   // "m/44'/99'/0'/0/7" for an HD key, empty otherwise

    CKeyMetadata() : nCreateTime(0) {}
    explicit CKeyMetadata(int64 nCreateTimeIn) : nCreateTime(nCreateTimeIn) {}

    IMPLEMENT_SERIALIZE
    (
        if (!(nType & SER_GETHASH))
            READWRITE(nVersion);
        READWRITE(nCreateTime);
        READWRITE(strHDKeypath);
    )
};

/** A key pool entry */
class CKeyPool
{
public:
    int64 nTime;
    CPubKey vchPubKey;

    CKeyPool()
    {
        nTime = GetTime();
    }

    CKeyPool(const CPubKey& vchPubKeyIn)
    {
        nTime = GetTime();
        vchPubKey = vchPubKeyIn;
    }

    IMPLEMENT_SERIALIZE
    (
        if (!(nType & SER_GETHASH))
            READWRITE(nVersion);
        READWRITE(nTime);
        READWRITE(vchPubKey);
    )
};

/** A CWallet is an extension of a keystore, which also maintains a set of transactions and balances,
 * and provides the ability to create new transactions.
 */
class CWallet : public CCryptoKeyStore
{
private:
    bool SelectCoins(int64 nTargetValue, std::set<std::pair<const CWalletTx*,unsigned int> >& setCoinsRet, int64& nValueRet,
                     const CCoinControl* coinControl = nullptr) const;

    std::unique_ptr<CWalletDB> pwalletdbEncryption;

    // the current wallet version: clients below this version are not able to load the wallet
    int nWalletVersion = static_cast<int>(WalletFeature::FEATURE_BASE);

    // the maximum wallet format version: memory-only variable that specifies to what version this wallet may be upgraded
    int nWalletMaxVersion = static_cast<int>(WalletFeature::FEATURE_BASE);

public:
    mutable CCriticalSection cs_wallet;

    std::string strWalletFile;
    bool fFileBacked = false;

    std::set<int64> setKeyPool;
    bool fDeferKeySync = false;         // under cs_wallet: a refill of the key pool syncs once at its end, not for each key
    void SyncKeys();                    // new keys on the disk before they are used

    /** Transactions given up with abandontransaction: while unconfirmed they are not tracked again if a peer relays
     *  them, and their inputs stay available. Persisted as "abandoned" records. */
    std::set<uint256> setAbandoned;


    using MasterKeyMap = std::map<unsigned int, CMasterKey>;
    MasterKeyMap mapMasterKeys;
    unsigned int nMasterKeyMaxID = 0;

    CWallet() = default;

    CWallet(std::string strWalletFileIn)
        : strWalletFile(std::move(strWalletFileIn)), fFileBacked(true)
    {
    }

    std::map<uint256, CWalletTx> mapWallet;
    std::map<uint256, int> mapRequestCount;

    std::map<CTxDestination, std::string> mapAddressBook;

    CPubKey vchDefaultKey;

    // --- HD (BIP32/39) wallet state (doc/hd-wallet-spec.md) ---------------
    // In-memory master key derived from the seed; fHDEnabled gates HD keygen.
    CExtKey hdMasterKey;
    bool fHDEnabled = false;
    uint32_t nHDExternalIndex = 0;   // next external chain child index
    std::string strHDMnemonic;       // recovery phrase (in memory; empty while an encrypted wallet is locked)
    bool fHDMasterLoaded = false;    // hdMasterKey and strHDMnemonic hold the seed (false while locked, or if it failed to decrypt)
    CKeyID hdSeedId;                 // fingerprint of the HD master pubkey (non-secret)
    std::vector<unsigned char> vchCryptedHDMnemonic; // encrypted phrase (crypted wallets)

    bool IsHDEnabled() const { return fHDEnabled; }
    bool IsHDSeedAvailable() const { return fHDEnabled && fHDMasterLoaded; }
    // whether the key at external-chain index nIndex of the wallet's recovery phrase is the one with this ID (false if the seed is not available)
    bool HDKeyAtIndexIs(uint32_t nIndex, const CKeyID& keyid) const;
    std::string GetHDMnemonic() const { return strHDMnemonic; }
    CKeyID GetHDSeedId() const { return hdSeedId; }
    // Set the HD seed from a BIP39 mnemonic, persist it (encrypted if the
    // wallet is encrypted and unlocked), and reset the keypool to HD keys.
    bool SetHDSeedFromMnemonic(const std::string& mnemonic, std::string& strError);
    // After a seed was restored from a phrase: derive keys ahead of the last one the chain shows in use (nGap past it, at
    // least 1), rescan the block chain for what they received, and move the next-address counter past the last used key.
    // Without it a restored wallet knows only the first -keypool keys, shows no balance until -rescan, and misses coins
    // on later keys. nUsedRet is the number of keys up to and including the last used one.
    bool RestoreHDKeys(unsigned int nGap, int& nUsedRet, std::string& strError);
    // Everything that taking a phrase into use means, for sethdseed and the GUI alike: set the seed; with fRestore (a phrase
    // that was typed in) derive -hdrestoregap keys ahead and rescan; and rebuild the key pool unless the seed is the one the
    // wallet already had.
    bool UseHDSeed(const std::string& mnemonic, bool fRestore, int& nUsedRet, std::string& strError);
    // Decrypt the stored HD mnemonic using the master key (called from Unlock).
    bool DecryptHDSeed(const CKeyingMaterial& vMasterKeyIn);
    // Load-time setup (no persistence, no counter reset) — used by CWalletDB.
    bool LoadHDMnemonic(const std::string& mnemonic);
    void LoadHDChain(uint32_t nExternalIndex) { nHDExternalIndex = nExternalIndex; }
    void LoadHDSeedId(const CKeyID& id) { hdSeedId = id; fHDEnabled = true; }
    void LoadCryptedHDMnemonic(const std::vector<unsigned char>& vch) { vchCryptedHDMnemonic = vch; fHDEnabled = true; }

    // check whether we are allowed to upgrade (or already support) to the named feature
    bool CanSupportFeature(WalletFeature wf) { return nWalletMaxVersion >= static_cast<int>(wf); }

    // Outputs the user has set aside with `lockunspent`. Locked coins are
    // skipped by coin selection and listunspent. Memory-only, like Bitcoin
    // Core: every lock is released on restart.
    std::set<COutPoint> setLockedCoins;
    void LockCoin(const COutPoint& output);
    void UnlockCoin(const COutPoint& output);
    void UnlockAllCoins();
    bool IsLockedCoin(const uint256& hash, unsigned int n) const;
    void ListLockedCoins(std::vector<COutPoint>& vOutpts) const;

    /** The other wallet transactions that spend an output this one spends (a double spend, or a malleated twin). */
    std::set<uint256> GetConflicts(const CWalletTx& wtx) const;
    /** True if wtx is not in the main chain and a transaction that conflicts with it is. Such a transaction can never
     *  confirm: what it paid, and its change, are not the wallet's to count or to spend. */
    bool IsConflicted(const CWalletTx& wtx) const;
    // With a coinControl that has selected outputs, only those are returned.
    void AvailableCoins(std::vector<COutput>& vCoins, bool fOnlyConfirmed=true, const CCoinControl* coinControl = nullptr) const;
    bool SelectCoinsMinConf(int64 nTargetValue, int nConfMine, int nConfTheirs, std::vector<COutput> vCoins, std::set<std::pair<const CWalletTx*,unsigned int> >& setCoinsRet, int64& nValueRet) const;

    // keystore implementation
    // Generate a new key
    CPubKey GenerateNewKey();
    // Adds a key to the store, and saves it to disk.
    bool AddKey(const CKey& key) override;
    // Adds a key to the store, without saving it to disk (used by LoadWallet)
    bool LoadKey(const CKey& key);

    bool LoadMinVersion(int nVersion) { nWalletVersion = nVersion; nWalletMaxVersion = std::max(nWalletMaxVersion, nVersion); return true; }

    // Adds an encrypted key to the store, and saves it to disk.
    bool AddCryptedKey(const CPubKey &vchPubKey, const std::vector<unsigned char> &vchCryptedSecret) override;
    // Adds an encrypted key to the store, without saving it to disk (used by LoadWallet)
    bool LoadCryptedKey(const CPubKey &vchPubKey, const std::vector<unsigned char> &vchCryptedSecret);

    // Plaintext keys found in an encrypted wallet. v4.5-v4.7 lost the compression flag of HD keys, so encryptwallet
    // stored their encrypted copies under the wrong public key and left the plaintext records behind; such a
    // wallet then refused to load. These keys are recognised while the wallet is locked and encrypted (and their
    // plaintext records erased) on the next unlock.
    struct UnencryptedKey { CPubKey vchPubKey; CSecret vchSecret; bool fCompressed; };
    std::map<CKeyID, UnencryptedKey> mapUnencryptedKeys;
    void EncryptLeftoverPlaintextKeys();
    bool HaveKey(const CKeyID &address) const override;
    bool GetKey(const CKeyID &address, CKey& keyOut) const override;
    bool GetPubKey(const CKeyID &address, CPubKey& vchPubKeyOut) const override;
    void GetKeys(std::set<CKeyID> &setAddress) const override;
    bool AddCScript(const CScript& redeemScript) override;
    bool LoadCScript(const CScript& redeemScript) { return CCryptoKeyStore::AddCScript(redeemScript); }

    bool Unlock(const SecureString& strWalletPassphrase);
    /** Lock the wallet. Waits for cs_wallet, so key generation, signing and dumps that are under way finish first
     *  (a relock in the middle of them used to make them throw). */
    bool Lock();
    /** Forget the HD recovery phrase and master key in memory (an encrypted wallet that is locked keeps only the
     *  encrypted phrase, so memory dumps, swap and crash reports no longer hold the root secret). */
    void WipeHDSecrets();
    // Derive the key for one master key from the passphrase, decrypt the master key and unlock the keystore with it
    bool UnlockWithMasterKey(const SecureString& strWalletPassphrase, const CMasterKey& kMasterKey, CKeyingMaterial& vMasterKeyOut);
    bool ChangeWalletPassphrase(const SecureString& strOldWalletPassphrase, const SecureString& strNewWalletPassphrase);
    /** Encrypt the wallet. The file is then rewritten so that BDB leaves no unencrypted key in slack space; the rewrite can fail
     *  after the encryption is already committed, and *pfRewritten (if given) says whether it did not. */
    bool EncryptWallet(const SecureString& strWalletPassphrase, bool* pfRewritten = nullptr);

    void MarkDirty();
    bool AddToWallet(const CWalletTx& wtxIn);
    bool AddToWalletIfInvolvingMe(const CTransaction& tx, const CBlock* pblock, bool fUpdate = false, bool fFindBlock = false);
    bool EraseFromWallet(uint256 hash);
    bool AbandonTransaction(const uint256& hashTx, std::string& strError);
    void TransactionsReplaced(const std::set<uint256>& setReplaced);
    void WalletUpdateSpent(const CTransaction& prevout);
    int ScanForWalletTransactions(CBlockIndex* pindexStart, bool fUpdate = false);
    int ScanForWalletTransaction(const uint256& hashTx);
    void ReacceptWalletTransactions();
    void ResendWalletTransactions();
    int64 GetBalance() const;
    int64 GetUnconfirmedBalance() const;
    int64 GetImmatureBalance() const;
    bool CreateTransaction(const std::vector<std::pair<CScript, int64> >& vecSend, CWalletTx& wtxNew, CReserveKey& reservekey, int64& nFeeRet,
                           const CCoinControl* coinControl = nullptr);
    bool CreateTransaction(CScript scriptPubKey, int64 nValue, CWalletTx& wtxNew, CReserveKey& reservekey, int64& nFeeRet);
    bool CommitTransaction(CWalletTx& wtxNew, CReserveKey& reservekey);
    std::string SendMoney(CScript scriptPubKey, int64 nValue, CWalletTx& wtxNew, bool fAskFee=false);
    std::string SendMoneyToDestination(const CTxDestination &address, int64 nValue, CWalletTx& wtxNew, bool fAskFee=false);

    bool NewKeyPool();
    bool TopUpKeyPool();
    int64 AddReserveKey(const CKeyPool& keypool);
    void ReserveKeyFromKeyPool(int64& nIndex, CKeyPool& keypool);
    void KeepKey(int64 nIndex);
    void ReturnKey(int64 nIndex);
    bool GetKeyFromPool(CPubKey &key, bool fAllowReuse=true);
    int64 GetOldestKeyPoolTime();
    void GetAllReserveKeys(std::set<CKeyID>& setAddress);

    // scripts followed but not spendable (importaddress, importpubkey): see AddWatchOnly
    std::set<CScript> setWatchOnly;
    // when each key was made, and where an HD key sits (see CKeyMetadata)
    std::map<CKeyID, CKeyMetadata> mapKeyMetadata;
    void SetKeyMetadata(const CPubKey& vchPubKey, const CKeyMetadata& meta);
    // Add a key and its metadata: the key is written first and the metadata after it, so a key that fails to be added leaves no
    // metadata record behind. (AddKey on its own stamps "now" on a key with no metadata.)
    bool AddKeyWithMetadata(const CKey& key, const CKeyMetadata& meta);
    bool LoadKeyMetadata(const CPubKey& vchPubKey, const CKeyMetadata& meta) { mapKeyMetadata[vchPubKey.GetID()] = meta; return true; }
    bool AddWatchOnly(const CScript& script);
    // all of them or none: a script that cannot be saved takes back the ones added before it
    bool AddWatchOnlyScripts(const std::vector<CScript>& vScripts);
    bool VerifyKeys(int& nKeysChecked, int& nHDChecked, std::vector<std::string>& vProblems);
    bool LoadWatchOnly(const CScript& script) { setWatchOnly.insert(script); return true; }
    bool IsWatchOnly(const CTxOut& txout) const { return setWatchOnly.count(txout.scriptPubKey) != 0 && !::IsMine(*this, txout.scriptPubKey); }
    bool IsWatchOnlyTx(const CTransaction& tx) const;
    int64 GetWatchOnlyBalance(int nMinDepth) const;

    bool IsMine(const CTxIn& txin) const;
    int64 GetDebit(const CTxIn& txin) const;
    bool IsMine(const CTxOut& txout) const
    {
        return ::IsMine(*this, txout.scriptPubKey);
    }
    int64 GetCredit(const CTxOut& txout) const
    {
        if (!MoneyRange(txout.nValue))
            throw std::runtime_error("CWallet::GetCredit() : value out of range");
        return (IsMine(txout) ? txout.nValue : 0);
    }
    bool IsChange(const CTxOut& txout) const;
    int64 GetChange(const CTxOut& txout) const
    {
        if (!MoneyRange(txout.nValue))
            throw std::runtime_error("CWallet::GetChange() : value out of range");
        return (IsChange(txout) ? txout.nValue : 0);
    }
    bool IsMine(const CTransaction& tx) const
    {
        for (const CTxOut& txout : tx.vout)
            // If output is less than minimum value, then don't include transaction.
            // This is to help deal with dust spam bloating the wallet.
            if (IsMine(txout) && txout.nValue >= nMinimumInputValue)
                return true;
        return false;
    }
    bool IsFromMe(const CTransaction& tx) const
    {
        return (GetDebit(tx) > 0);
    }
    int64 GetDebit(const CTransaction& tx) const
    {
        int64 nDebit = 0;
        for (const CTxIn& txin : tx.vin)
        {
            nDebit += GetDebit(txin);
            if (!MoneyRange(nDebit))
                throw std::runtime_error("CWallet::GetDebit() : value out of range");
        }
        return nDebit;
    }
    int64 GetCredit(const CTransaction& tx) const
    {
        int64 nCredit = 0;
        for (const CTxOut& txout : tx.vout)
        {
            nCredit += GetCredit(txout);
            if (!MoneyRange(nCredit))
                throw std::runtime_error("CWallet::GetCredit() : value out of range");
        }
        return nCredit;
    }
    int64 GetChange(const CTransaction& tx) const
    {
        int64 nChange = 0;
        for (const CTxOut& txout : tx.vout)
        {
            nChange += GetChange(txout);
            if (!MoneyRange(nChange))
                throw std::runtime_error("CWallet::GetChange() : value out of range");
        }
        return nChange;
    }
    void SetBestChain(const CBlockLocator& loc);

    int LoadWallet(bool& fFirstRunRet);

    bool SetAddressBookName(const CTxDestination& address, const std::string& strName);

    bool DelAddressBookName(const CTxDestination& address);

    void UpdatedTransaction(const uint256 &hashTx);

    void PrintWallet(const CBlock& block);

    void Inventory(const uint256 &hash)
    {
        {
            LOCK(cs_wallet);
            auto mi = mapRequestCount.find(hash);
            if (mi != mapRequestCount.end())
                (*mi).second++;
        }
    }

    int GetKeyPoolSize()
    {
        return setKeyPool.size();
    }

    bool GetTransaction(const uint256 &hashTx, CWalletTx& wtx);

    bool SetDefaultKey(const CPubKey &vchPubKey);

    // signify that a particular wallet feature is now used. this may change nWalletVersion and nWalletMaxVersion if those are lower
    bool SetMinVersion(WalletFeature, CWalletDB* pwalletdbIn = nullptr, bool fExplicit = false);

    // change which version we're allowed to upgrade to (note that this does not immediately imply upgrading to that format)
    bool SetMaxVersion(int nVersion);

    // get the current wallet format (the oldest client version guaranteed to understand this wallet)
    int GetVersion() { return nWalletVersion; }

    /** Address book entry changed.
     * @note called with lock cs_wallet held.
     */
    boost::signals2::signal<void (CWallet *wallet, const CTxDestination &address, const std::string &label, bool isMine, ChangeType status)> NotifyAddressBookChanged;

    /** Wallet transaction added, removed or updated.
     * @note called with lock cs_wallet held.
     */
    boost::signals2::signal<void (CWallet *wallet, const uint256 &hashTx, ChangeType status)> NotifyTransactionChanged;
};

/** A key allocated from the key pool. */
class CReserveKey
{
protected:
    CWallet* pwallet;
    int64 nIndex = -1;
    CPubKey vchPubKey;
public:
    CReserveKey(CWallet* pwalletIn) : pwallet(pwalletIn)
    {
    }

    ~CReserveKey() noexcept
    {
        if (!fShutdown)
            ReturnKey();
    }

    void ReturnKey();
    CPubKey GetReservedKey();
    void KeepKey();
};


/** A transaction with a bunch of additional info that only the owner cares about. 
 * It includes any unrecorded transactions needed to link it back to the block chain.
 */
class CWalletTx : public CMerkleTx
{
private:
    const CWallet* pwallet;

public:
    std::vector<CMerkleTx> vtxPrev;
    std::map<std::string, std::string> mapValue;
    std::vector<std::pair<std::string, std::string> > vOrderForm;
    unsigned int fTimeReceivedIsTxTime = false;
    unsigned int nTimeReceived = 0;  // time received by this node
    char fFromMe = false;
    std::string strFromAccount;
    std::vector<char> vfSpent; // which outputs are already spent

    // memory only
    mutable bool fDebitCached = false;
    mutable bool fCreditCached = false;
    mutable bool fAvailableCreditCached = false;
    mutable bool fChangeCached = false;
    mutable int64 nDebitCached = 0;
    mutable int64 nCreditCached = 0;
    mutable int64 nAvailableCreditCached = 0;
    mutable int64 nChangeCached = 0;

    CWalletTx()
    {
        Init(nullptr);
    }

    CWalletTx(const CWallet* pwalletIn)
    {
        Init(pwalletIn);
    }

    CWalletTx(const CWallet* pwalletIn, const CMerkleTx& txIn) : CMerkleTx(txIn)
    {
        Init(pwalletIn);
    }

    CWalletTx(const CWallet* pwalletIn, const CTransaction& txIn) : CMerkleTx(txIn)
    {
        Init(pwalletIn);
    }

    void Init(const CWallet* pwalletIn)
    {
        pwallet = pwalletIn;
        vtxPrev.clear();
        mapValue.clear();
        vOrderForm.clear();
        strFromAccount.clear();
        vfSpent.clear();
    }

    IMPLEMENT_SERIALIZE
    (
        CWalletTx* pthis = const_cast<CWalletTx*>(this);
        if (fRead)
            pthis->Init(nullptr);
        char fSpent = false;

        if (!fRead)
        {
            pthis->mapValue["fromaccount"] = pthis->strFromAccount;

            std::string str;
            for (char f : vfSpent)
            {
                str += (f ? '1' : '0');
                if (f)
                    fSpent = true;
            }
            pthis->mapValue["spent"] = str;
        }

        nSerSize += SerReadWrite(s, *static_cast<CMerkleTx*>(pthis), nType, nVersion,ser_action);
        READWRITE(vtxPrev);
        READWRITE(mapValue);
        READWRITE(vOrderForm);
        READWRITE(fTimeReceivedIsTxTime);
        READWRITE(nTimeReceived);
        READWRITE(fFromMe);
        READWRITE(fSpent);

        if (fRead)
        {
            pthis->strFromAccount = pthis->mapValue["fromaccount"];

            if (mapValue.count("spent"))
                for (char c : pthis->mapValue["spent"])
                    pthis->vfSpent.push_back(c != '0');
            else
                pthis->vfSpent.assign(vout.size(), fSpent);
        }

        pthis->mapValue.erase("fromaccount");
        pthis->mapValue.erase("version");
        pthis->mapValue.erase("spent");
    )

    // marks certain txout's as spent
    // returns true if any update took place
    bool UpdateSpent(const std::vector<char>& vfNewSpent)
    {
        bool fReturn = false;
        for (unsigned int i = 0; i < vfNewSpent.size(); i++)
        {
            if (i == vfSpent.size())
                break;

            if (vfNewSpent[i] && !vfSpent[i])
            {
                vfSpent[i] = true;
                fReturn = true;
                fAvailableCreditCached = false;
            }
        }
        return fReturn;
    }

    // make sure balances are recalculated
    void MarkDirty()
    {
        fCreditCached = false;
        fAvailableCreditCached = false;
        fDebitCached = false;
        fChangeCached = false;
    }

    void BindWallet(CWallet *pwalletIn)
    {
        pwallet = pwalletIn;
        MarkDirty();
    }

    void MarkUnspent(unsigned int nOut)
    {
        if (nOut >= vout.size())
            throw std::runtime_error("CWalletTx::MarkUnspent() : nOut out of range");
        vfSpent.resize(vout.size());
        if (vfSpent[nOut])
        {
            vfSpent[nOut] = false;
            fAvailableCreditCached = false;
        }
    }

    void MarkSpent(unsigned int nOut)
    {
        if (nOut >= vout.size())
            throw std::runtime_error("CWalletTx::MarkSpent() : nOut out of range");
        vfSpent.resize(vout.size());
        if (!vfSpent[nOut])
        {
            vfSpent[nOut] = true;
            fAvailableCreditCached = false;
        }
    }

    bool IsSpent(unsigned int nOut) const
    {
        if (nOut >= vout.size())
            throw std::runtime_error("CWalletTx::IsSpent() : nOut out of range");
        if (nOut >= vfSpent.size())
            return false;
        return (!!vfSpent[nOut]);
    }

    int64 GetDebit() const
    {
        if (vin.empty())
            return 0;
        if (fDebitCached)
            return nDebitCached;
        nDebitCached = pwallet->GetDebit(*this);
        fDebitCached = true;
        return nDebitCached;
    }

    int64 GetCredit(bool fUseCache=true) const
    {
        // Must wait until coinbase is safely deep enough in the chain before valuing it
        if (IsCoinBase() && GetBlocksToMaturity() > 0)
            return 0;

        // GetBalance can assume transactions in mapWallet won't change
        if (fUseCache && fCreditCached)
            return nCreditCached;
        nCreditCached = pwallet->GetCredit(*this);
        fCreditCached = true;
        return nCreditCached;
    }

    int64 GetAvailableCredit(bool fUseCache=true) const
    {
        // Must wait until coinbase is safely deep enough in the chain before valuing it
        if (IsCoinBase() && GetBlocksToMaturity() > 0)
            return 0;

        if (fUseCache && fAvailableCreditCached)
            return nAvailableCreditCached;

        int64 nCredit = 0;
        for (unsigned int i = 0; i < vout.size(); i++)
        {
            if (!IsSpent(i))
            {
                const CTxOut &txout = vout[i];
                nCredit += pwallet->GetCredit(txout);
                if (!MoneyRange(nCredit))
                    throw std::runtime_error("CWalletTx::GetAvailableCredit() : value out of range");
            }
        }

        nAvailableCreditCached = nCredit;
        fAvailableCreditCached = true;
        return nCredit;
    }


    int64 GetChange() const
    {
        if (fChangeCached)
            return nChangeCached;
        nChangeCached = pwallet->GetChange(*this);
        fChangeCached = true;
        return nChangeCached;
    }

    void GetAmounts(int64& nGeneratedImmature, int64& nGeneratedMature, std::list<std::pair<CTxDestination, int64> >& listReceived,
                    std::list<std::pair<CTxDestination, int64> >& listSent, int64& nFee, std::string& strSentAccount) const;

    void GetAccountAmounts(const std::string& strAccount, int64& nGenerated, int64& nReceived, 
                           int64& nSent, int64& nFee) const;

    bool IsFromMe() const
    {
        return (GetDebit() > 0);
    }

    bool IsConfirmed() const
    {
        // Quick answer in most cases
        if (!IsFinal())
            return false;
        if (GetDepthInMainChain() >= 1)
            return true;
        if (!IsFromMe()) // using wtx's cached debit
            return false;
        // after IsFromMe: the scan is over the whole wallet, and anyone can send us unconfirmed transactions
        if (pwallet->IsConflicted(*this))
            return false;

        // If no confirmations but it's from us, we can still
        // consider it confirmed if all dependencies are confirmed
        std::map<uint256, const CMerkleTx*> mapPrev;
        std::vector<const CMerkleTx*> vWorkQueue;
        vWorkQueue.reserve(vtxPrev.size()+1);
        vWorkQueue.push_back(this);
        for (unsigned int i = 0; i < vWorkQueue.size(); i++)
        {
            const CMerkleTx* ptx = vWorkQueue[i];

            if (!ptx->IsFinal())
                return false;
            if (ptx->GetDepthInMainChain() >= 1)
                continue;
            if (!pwallet->IsFromMe(*ptx))
                return false;
            if (ptx != this) // this one was checked above
            {
                // a dependency that a transaction in the chain conflicts with will never confirm either
                LOCK(pwallet->cs_wallet);
                auto itDep = pwallet->mapWallet.find(ptx->GetHash());
                if (itDep != pwallet->mapWallet.end() && pwallet->IsConflicted(itDep->second))
                    return false;
            }

            if (mapPrev.empty())
            {
                for (const CMerkleTx& tx : vtxPrev)
                    mapPrev[tx.GetHash()] = &tx;
            }

            for (const CTxIn& txin : ptx->vin)
            {
                if (!mapPrev.count(txin.prevout.hash))
                    return false;
                vWorkQueue.push_back(mapPrev[txin.prevout.hash]);
            }
        }
        return true;
    }

    bool WriteToDisk();

    int64 GetTxTime() const;
    int GetRequestCount() const;

    void AddSupportingTransactions(CTxDB& txdb);

    bool AcceptWalletTransaction(CTxDB& txdb, bool fCheckInputs=true);
    bool AcceptWalletTransaction();

    void RelayWalletTransaction(CTxDB& txdb);
    void RelayWalletTransaction();
};




class COutput
{
public:
    const CWalletTx *tx;
    int i;
    int nDepth;

    COutput(const CWalletTx *txIn, int iIn, int nDepthIn)
    {
        tx = txIn; i = iIn; nDepth = nDepthIn;
    }

    std::string ToString() const
    {
        return strprintf("COutput(%s, %d, %d) [%s]", tx->GetHash().ToString().substr(0,10).c_str(), i, nDepth, FormatMoney(tx->vout[i].nValue).c_str());
    }

    void print() const
    {
        LogPrintf("%s\n", ToString().c_str());
    }
};




/** Private key that includes an expiration date in case it never gets used. */
class CWalletKey
{
public:
    CPrivKey vchPrivKey;
    int64 nTimeCreated;
    int64 nTimeExpires;
    std::string strComment;
    //// todo: add something to note what created it (user, getnewaddress, change)
    ////   maybe should have a map<string, string> property map

    CWalletKey(int64 nExpires=0)
    {
        nTimeCreated = (nExpires ? GetTime() : 0);
        nTimeExpires = nExpires;
    }

    IMPLEMENT_SERIALIZE
    (
        if (!(nType & SER_GETHASH))
            READWRITE(nVersion);
        READWRITE(vchPrivKey);
        READWRITE(nTimeCreated);
        READWRITE(nTimeExpires);
        READWRITE(strComment);
    )
};






/** Account information.
 * Stored in wallet with key "acc"+string account name.
 */
class CAccount
{
public:
    CPubKey vchPubKey;

    CAccount()
    {
        SetNull();
    }

    void SetNull()
    {
        vchPubKey = CPubKey();
    }

    IMPLEMENT_SERIALIZE
    (
        if (!(nType & SER_GETHASH))
            READWRITE(nVersion);
        READWRITE(vchPubKey);
    )
};



/** Internal transfers.
 * Database key is acentry<account><counter>.
 */
class CAccountingEntry
{
public:
    std::string strAccount;
    int64 nCreditDebit;
    int64 nTime;
    std::string strOtherAccount;
    std::string strComment;

    CAccountingEntry()
    {
        SetNull();
    }

    void SetNull()
    {
        nCreditDebit = 0;
        nTime = 0;
        strAccount.clear();
        strOtherAccount.clear();
        strComment.clear();
    }

    IMPLEMENT_SERIALIZE
    (
        if (!(nType & SER_GETHASH))
            READWRITE(nVersion);
        // Note: strAccount is serialized as part of the key, not here.
        READWRITE(nCreditDebit);
        READWRITE(nTime);
        READWRITE(strOtherAccount);
        READWRITE(strComment);
    )
};

bool GetWalletFile(CWallet* pwallet, std::string &strWalletFileOut);

#endif
