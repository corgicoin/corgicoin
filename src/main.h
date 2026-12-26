// Copyright (c) 2009-2010 Satoshi Nakamoto
// Copyright (c) 2009-2012 The Bitcoin developers
// Copyright (c) 2011-2012 Litecoin Developers
// Copyright (c) 2013 Dogecoin Developers
// Copyright (c) 2014-2026 Corgicoin Developers
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_MAIN_H
#define BITCOIN_MAIN_H

#include "bignum.h"
#include "net.h"
#include "key.h"
#include "script.h"
#include "db.h"
#include "scrypt.h"
#include "logging.h"
#include "auxpow.h"

#include <atomic>
#include <list>
#include <memory>

class CWallet;
class CBlock;
class CBlockIndex;
class CKeyItem;
class CReserveKey;

class CAddress;
class CInv;
class CRequestTracker;
class CNode;

constexpr unsigned int MAX_BLOCK_SIZE = 1000000;
constexpr unsigned int MAX_BLOCK_SIZE_GEN = MAX_BLOCK_SIZE/2;
constexpr unsigned int MAX_BLOCK_SIGOPS = MAX_BLOCK_SIZE/50;
/** Relay policy, not consensus: the largest transaction and the most signature operations one transaction may have. */
/** Unconfirmed transactions in one chain, the transaction itself included; enforced with -mempoolreplacement */
constexpr unsigned int DEFAULT_ANCESTOR_LIMIT = 25;
constexpr unsigned int DEFAULT_DESCENDANT_LIMIT = 25;
constexpr unsigned int MAX_STANDARD_TX_SIZE = 100000;
constexpr unsigned int MAX_STANDARD_TX_SIGOPS = MAX_BLOCK_SIGOPS/5;
constexpr unsigned int MAX_ORPHAN_TRANSACTIONS = MAX_BLOCK_SIZE/100;
/** Orphans kept for one connection, and checked when one parent arrives */
constexpr unsigned int MAX_ORPHANS_PER_PEER = 100;
constexpr unsigned int MAX_ORPHAN_CHILDREN_CHECKED = 100;
// Orphan blocks (parent not yet known) are held in memory. Cap how many, and how many bytes in total.
constexpr unsigned int MAX_ORPHAN_BLOCKS = 750;
constexpr unsigned int MAX_ORPHAN_BLOCKS_BYTES = 32 * MAX_BLOCK_SIZE;
constexpr unsigned int MAX_LOCATOR_SZ = 101;                    // hashes in a block locator from a peer (an honest one has about 30)
constexpr int MAX_GETBLOCKS_BURST = 100;                           // getblocks answered at once for a peer; then one a second (the newest refused one waits for a token)
constexpr int MAX_GETHEADERS_BURST = 100;                          // getheaders answered at once for a peer; then one a second
constexpr int64 MIN_TX_FEE = 100000000;
constexpr int64 MIN_RELAY_TX_FEE = MIN_TX_FEE;
constexpr int64 MAX_MONEY = 10000000000 * COIN;
inline bool MoneyRange(int64 nValue) { return (nValue >= 0 && nValue <= MAX_MONEY); }
constexpr int COINBASE_MATURITY = 30;
// Threshold for nLockTime: below this value it is interpreted as block number, otherwise as UNIX timestamp.
constexpr unsigned int LOCKTIME_THRESHOLD = 500000000; // Tue Nov  5 00:53:20 1985 UTC
#ifdef USE_UPNP
constexpr int fHaveUPnP = true;
#else
constexpr int fHaveUPnP = false;
#endif

extern CScript COINBASE_FLAGS;

static const uint256 hashGenesisBlockOfficial("0x9c470b340cab2862451303837e1d3ddfeea9ed2eba2c04d206551654cab0b82d");

extern CCriticalSection cs_main;
extern std::map<uint256, CBlockIndex*> mapBlockIndex;
extern uint256 hashGenesisBlock;
extern CBlockIndex* pindexGenesisBlock;
extern std::atomic<int> nBestHeight;   // written under cs_main, read by other threads too
extern CBigNum bnBestChainWork;
/** -minimumchainwork: a chain with less total work than this is never taken for the real, finished one (0: no floor). */
extern CBigNum bnMinimumChainWork;
static const char* const MAINNET_MINIMUM_CHAIN_WORK = "29990c451eb92";   // total work of mainnet block 80000 (hash b9d09330ebf52c48015511933586fa4a01e50e401f6c5219bd9cf404f67e6674), see doc/minimum-chain-work.md
extern CBigNum bnBestInvalidWork;
extern std::set<uint256> setInvalidatedBlocks;
extern uint256 hashBestChain;
/** A pointer that is changed under cs_main and may be read by other threads without it. It converts to and from a plain pointer. */
template<typename T>
class AtomicPtr
{
    std::atomic<T*> p;
public:
    AtomicPtr(T* v = nullptr) : p(v) {}
    AtomicPtr(const AtomicPtr& o) : p(o.p.load()) {}
    AtomicPtr& operator=(T* v) { p.store(v); return *this; }
    operator T*() const { return p.load(); }
    T* operator->() const { return p.load(); }
};
extern AtomicPtr<CBlockIndex> pindexBest;
extern unsigned int nTransactionsUpdated;
extern uint64 nLastBlockTx;
extern uint64 nLastBlockSize;
extern const std::string strMessageMagic;
extern double dHashesPerSec;
extern int64 nHPSTimerStart;
extern int64 nTimeBestReceived;
extern CCriticalSection cs_setpwalletRegistered;
extern std::set<CWallet*> setpwalletRegistered;
extern unsigned char pchMessageStart[4];

// Settings
extern int64 nTransactionFee;
/** The wallet refuses to make a transaction that pays more fee than this (-maxtxfee). It is a guard against a fee
 *  that was set, or computed from a very large transaction, far beyond what was meant. */
extern int64 nMaxTxFee;
extern int64 nMinimumInputValue;

constexpr int DEFAULT_CONNECT_TIMEOUT_MS = 5000;
constexpr int DEFAULT_MAX_MESSAGE_SIZE = 5000;
constexpr int64 FLAT_BLOCK_REWARD = 10000 * COIN;

// Minimum disk space required - used in CheckDiskSpace()
constexpr uint64 nMinDiskSpace = 52428800;

class CReserveKey;
class CTxDB;
class CTxIndex;
class CTxIndexCache;
struct CTxAcceptCheck;

void RegisterWallet(CWallet* pwalletIn);
void UnregisterWallet(CWallet* pwalletIn);
void SyncWithWallets(const CTransaction& tx, const CBlock* pblock = nullptr, bool fUpdate = false);
bool ProcessBlock(CNode* pfrom, CBlock* pblock);
// headers-first sync (headerssync.cpp)
bool HeadersFirstEnabled();
/** Headers-first with this peer: enabled, and the peer speaks 70014 (has the getheaders fix). Never ask any other peer for headers. */
bool HeadersFirstWith(const CNode* pnode);

/** The block's entry in the header index, taken out of it (nullptr if there is none): when a block whose header was taken before arrives,
 *  that same entry becomes its block index entry, so every block is held once, not once as a header and once as a block, and every
 *  pointer to the header (the header chain, a peer's best known block, the entries above it) is still the block's. */
CBlockIndex* HeadersTakeIndexFor(const uint256& hash);
// Puts back an entry that HeadersTakeIndexFor gave out, when the block could not be stored after all
void HeadersGiveBackIndex(CBlockIndex* pindex, const uint256& hash);
/** How many headers are held that are not (yet) blocks. */
size_t HeaderOnlyCount();
bool HaveHeaderFor(const uint256& hash);
bool ProcessHeadersMessage(CNode* pfrom, CDataStream& vRecv);
void HeadersFirstSendMessages(CNode* pto);
void HeadersFirstChainInvalidated();     // blocks were marked failed or invalidated (or reconsidered): mark the header entries built on them, pick the best header again
/** A block from pfrom has been through ProcessBlock: if we now hold it, nobody is waited on for it; if not, only pfrom's request is over. */
void HeadersFirstBlockArrived(CNode* pfrom, const uint256& hash);
bool IsOrphanBlock(const uint256& hash);
unsigned int GetNextWorkRequiredForHeader(const CBlockIndex* pindexLast, const CBlock* pblock);
void AddOrphanBlock(const std::shared_ptr<CBlock>& pblock);
unsigned int LimitOrphanBlocks(unsigned int nMaxBlocks, unsigned int nMaxBytes);
uint64 GetOrphanBlockBytes();
std::vector<std::shared_ptr<CBlock> > TakeOrphanBlocksByPrev(const uint256& hashPrev);
void UpdateFailedChainFlags();
bool InvalidateBlock(CBlockIndex* pindex, std::string& strError);
bool ReconsiderBlock(CBlockIndex* pindex, std::string& strError);
/** Finish an invalidateblock rollback interrupted by a shutdown (called after LoadBlockIndex). */
bool RecoverInvalidatedTip();
bool CheckDiskSpace(uint64 nAdditionalBytes=0);
FILE* OpenBlockFile(unsigned int nFile, unsigned int nBlockPos, const char* pszMode="rb");
FILE* AppendBlockFile(unsigned int& nFileRet);
bool LoadBlockIndex(bool fAllowNew=true);
void PrintBlockTree();
bool ProcessMessages(CNode* pfrom);
bool SendMessages(CNode* pto, bool fSendTrickle);
bool LoadExternalBlockFile(FILE* fileIn);
/** -persistmempool: reads mempool.dat into the pool at start, and writes it at shutdown (only once it has been read) */
void LoadMempool();
void DumpMempool();
void GenerateBitcoins(bool fGenerate, CWallet* pwallet);
extern std::atomic<bool> fGenerateBitcoins;     // the built-in miner is on (written by setgenerate, read by the miner threads)
CBlock* CreateNewBlock(CReserveKey& reservekey);
void IncrementExtraNonce(CBlock* pblock, CBlockIndex* pindexPrev, unsigned int& nExtraNonce);
void FormatHashBuffers(CBlock* pblock, char* pmidstate, char* pdata, char* phash1);
bool CheckWork(CBlock* pblock, CWallet& wallet, CReserveKey& reservekey);
bool CheckProofOfWork(uint256 hash, unsigned int nBits);
bool CheckAuxProofOfWork(const CBlock& block, unsigned int nBits);
unsigned int ComputeMinWork(unsigned int nBase, int64 nTime);

/** v4.3 hard fork: LWMA per-block difficulty retarget (doc/lwma-retarget-spec.md) */
static constexpr int LWMA_FORK_HEIGHT_MAINNET = 34000;
static constexpr int LWMA_FORK_HEIGHT_TESTNET = 100;
static constexpr int64 LWMA_WINDOW = 90;
static constexpr int64 LWMA_FUTURE_TIME_LIMIT = 5 * 60;
int GetLwmaForkHeight();
unsigned int CalculateNextWorkRequiredLWMA(const CBlockIndex* pindexLast);
int GetNumBlocksOfPeers();
bool IsInitialBlockDownload();
/** The block the chain will end on once the blocks that wait for their sync are connected (see CDeferBlockSync): pindexBest when
 *  none do. A block that extends the chain is built on this one. Needs cs_main. */
CBlockIndex* BestOrPendingTip();
/** Make the blocks that were indexed during the initial download durable, and connect them. Needs cs_main. False when that failed. */
bool FlushPendingBlocks();
/** Note that the block file has data that was flushed but not synced (FlushPendingBlocks syncs it). Needs cs_main. */
bool NoteBlockFileUnsynced(unsigned int nFile);
/** Connect the waiting blocks when a batch has gathered or has waited long enough. Needs cs_main. */
void FlushPendingBlocksIfDue();
/** At the start: the blocks above the best chain that the disk kept wait for the next batch. Needs cs_main. */
void RestorePendingBlocks();
/** While one of these exists, a block taken in during the initial download (from a peer, or -loadblock) may wait for its sync: the
 *  block file is flushed but not fsynced, and the block is indexed but not connected, until -blocksyncbatch blocks (500) or a few
 *  seconds have gathered; then the file is synced once and the blocks are connected. Needs cs_main. */
struct CDeferBlockSync
{
    CDeferBlockSync();
    ~CDeferBlockSync();
};
std::string GetWarnings(std::string strFor);
bool GetTransaction(const uint256 &hash, CTransaction &tx, uint256 &hashBlock);
bool GetWalletFile(CWallet* pwallet, std::string &strWalletFileOut);

/** Position on disk for a particular transaction. */
class CDiskTxPos
{
public:
    unsigned int nFile;
    unsigned int nBlockPos;
    unsigned int nTxPos;

    CDiskTxPos()
    {
        SetNull();
    }

    CDiskTxPos(unsigned int nFileIn, unsigned int nBlockPosIn, unsigned int nTxPosIn)
    {
        nFile = nFileIn;
        nBlockPos = nBlockPosIn;
        nTxPos = nTxPosIn;
    }

    IMPLEMENT_SERIALIZE( READWRITE(FLATDATA(*this)); )
    void SetNull() { nFile = (unsigned int) -1; nBlockPos = 0; nTxPos = 0; }
    bool IsNull() const { return (nFile == (unsigned int) -1); }

    friend bool operator==(const CDiskTxPos& a, const CDiskTxPos& b)
    {
        return (a.nFile     == b.nFile &&
                a.nBlockPos == b.nBlockPos &&
                a.nTxPos    == b.nTxPos);
    }

    friend bool operator!=(const CDiskTxPos& a, const CDiskTxPos& b)
    {
        return !(a == b);
    }

    std::string ToString() const
    {
        if (IsNull())
            return "null";
        else
            return strprintf("(nFile=%d, nBlockPos=%d, nTxPos=%d)", nFile, nBlockPos, nTxPos);
    }

    void print() const
    {
        LogPrintf("%s", ToString().c_str());
    }
};



/** An inpoint - a combination of a transaction and an index n into its vin */
class CInPoint
{
public:
    CTransaction* ptx;
    unsigned int n;

    CInPoint() { SetNull(); }
    CInPoint(CTransaction* ptxIn, unsigned int nIn) { ptx = ptxIn; n = nIn; }
    void SetNull() { ptx = nullptr; n = (unsigned int) -1; }
    bool IsNull() const { return (ptx == nullptr && n == (unsigned int) -1); }
};



/** An outpoint - a combination of a transaction hash and an index n into its vout */
class COutPoint
{
public:
    uint256 hash;
    unsigned int n;

    COutPoint() { SetNull(); }
    COutPoint(uint256 hashIn, unsigned int nIn) { hash = hashIn; n = nIn; }
    IMPLEMENT_SERIALIZE( READWRITE(FLATDATA(*this)); )
    void SetNull() { hash = 0; n = (unsigned int) -1; }
    bool IsNull() const { return (hash == 0 && n == (unsigned int) -1); }

    friend bool operator<(const COutPoint& a, const COutPoint& b)
    {
        return (a.hash < b.hash || (a.hash == b.hash && a.n < b.n));
    }

    friend bool operator==(const COutPoint& a, const COutPoint& b)
    {
        return (a.hash == b.hash && a.n == b.n);
    }

    friend bool operator!=(const COutPoint& a, const COutPoint& b)
    {
        return !(a == b);
    }

    std::string ToString() const
    {
        return strprintf("COutPoint(%s, %d)", hash.ToString().substr(0,10).c_str(), n);
    }

    void print() const
    {
        LogPrintf("%s\n", ToString().c_str());
    }
};




/** An input of a transaction.  It contains the location of the previous
 * transaction's output that it claims and a signature that matches the
 * output's public key.
 */
class CTxIn
{
public:
    COutPoint prevout;
    CScript scriptSig;
    unsigned int nSequence;

    CTxIn()
    {
        nSequence = std::numeric_limits<unsigned int>::max();
    }

    explicit CTxIn(COutPoint prevoutIn, CScript scriptSigIn=CScript(), unsigned int nSequenceIn=std::numeric_limits<unsigned int>::max())
    {
        prevout = prevoutIn;
        scriptSig = scriptSigIn;
        nSequence = nSequenceIn;
    }

    CTxIn(uint256 hashPrevTx, unsigned int nOut, CScript scriptSigIn=CScript(), unsigned int nSequenceIn=std::numeric_limits<unsigned int>::max())
    {
        prevout = COutPoint(hashPrevTx, nOut);
        scriptSig = scriptSigIn;
        nSequence = nSequenceIn;
    }

    IMPLEMENT_SERIALIZE
    (
        READWRITE(prevout);
        READWRITE(scriptSig);
        READWRITE(nSequence);
    )

    bool IsFinal() const
    {
        return (nSequence == std::numeric_limits<unsigned int>::max());
    }

    friend bool operator==(const CTxIn& a, const CTxIn& b)
    {
        return (a.prevout   == b.prevout &&
                a.scriptSig == b.scriptSig &&
                a.nSequence == b.nSequence);
    }

    friend bool operator!=(const CTxIn& a, const CTxIn& b)
    {
        return !(a == b);
    }

    std::string ToString() const
    {
        std::string str;
        str += "CTxIn(";
        str += prevout.ToString();
        if (prevout.IsNull())
            str += strprintf(", coinbase %s", HexStr(scriptSig).c_str());
        else
            str += strprintf(", scriptSig=%s", scriptSig.ToString().substr(0,24).c_str());
        if (nSequence != std::numeric_limits<unsigned int>::max())
            str += strprintf(", nSequence=%u", nSequence);
        str += ")";
        return str;
    }

    void print() const
    {
        LogPrintf("%s\n", ToString().c_str());
    }
};




/** An output of a transaction.  It contains the public key that the next input
 * must be able to sign with to claim it.
 */
class CTxOut
{
public:
    int64 nValue;
    CScript scriptPubKey;

    CTxOut()
    {
        SetNull();
    }

    CTxOut(int64 nValueIn, CScript scriptPubKeyIn)
    {
        nValue = nValueIn;
        scriptPubKey = scriptPubKeyIn;
    }

    IMPLEMENT_SERIALIZE
    (
        READWRITE(nValue);
        READWRITE(scriptPubKey);
    )

    void SetNull()
    {
        nValue = -1;
        scriptPubKey.clear();
    }

    bool IsNull()
    {
        return (nValue == -1);
    }

    uint256 GetHash() const
    {
        return SerializeHash(*this);
    }

    friend bool operator==(const CTxOut& a, const CTxOut& b)
    {
        return (a.nValue       == b.nValue &&
                a.scriptPubKey == b.scriptPubKey);
    }

    friend bool operator!=(const CTxOut& a, const CTxOut& b)
    {
        return !(a == b);
    }

    std::string ToString() const
    {
        if (scriptPubKey.size() < 6)
            return "CTxOut(error)";
        return strprintf("CTxOut(nValue=%" PRI64d ".%08" PRI64d ", scriptPubKey=%s)", nValue / COIN, nValue % COIN, scriptPubKey.ToString().substr(0,30).c_str());
    }

    void print() const
    {
        LogPrintf("%s\n", ToString().c_str());
    }
};




enum class GetMinFee_mode
{
    GMF_BLOCK,
    GMF_RELAY,
    GMF_SEND,
};

// Modern C++11 type alias for previous transaction map
using MapPrevTx = std::map<uint256, std::pair<CTxIndex, CTransaction>>;

/** The basic transaction that is broadcasted on the network and contained in
 * blocks.  A transaction can contain multiple inputs and outputs.
 */
class CTransaction
{
public:
    static constexpr int CURRENT_VERSION=1;
    int nVersion;
    std::vector<CTxIn> vin;
    std::vector<CTxOut> vout;
    unsigned int nLockTime;

    // Denial-of-service detection:
    mutable int nDoS;
    bool DoS(int nDoSIn, bool fIn) const { nDoS += nDoSIn; return fIn; }

    CTransaction()
    {
        SetNull();
    }

    IMPLEMENT_SERIALIZE
    (
        READWRITE(this->nVersion);
        nVersion = this->nVersion;
        READWRITE(vin);
        READWRITE(vout);
        READWRITE(nLockTime);
    )

    void SetNull()
    {
        nVersion = CTransaction::CURRENT_VERSION;
        vin.clear();
        vout.clear();
        nLockTime = 0;
        nDoS = 0;  // Denial-of-service prevention
    }

    bool IsNull() const
    {
        return (vin.empty() && vout.empty());
    }

    uint256 GetHash() const
    {
        return SerializeHash(*this);
    }

    bool IsFinal(int nBlockHeight=0, int64 nBlockTime=0) const
    {
        // Time based nLockTime implemented in 0.1.6
        if (nLockTime == 0)
            return true;
        if (nBlockHeight == 0)
            nBlockHeight = nBestHeight;
        if (nBlockTime == 0)
            nBlockTime = GetAdjustedTime();
        if ((int64)nLockTime < ((int64)nLockTime < LOCKTIME_THRESHOLD ? (int64)nBlockHeight : nBlockTime))
            return true;
        for (const CTxIn& txin : vin)
            if (!txin.IsFinal())
                return false;
        return true;
    }

    bool IsNewerThan(const CTransaction& old) const
    {
        if (vin.size() != old.vin.size())
            return false;
        for (unsigned int i = 0; i < vin.size(); i++)
            if (vin[i].prevout != old.vin[i].prevout)
                return false;

        bool fNewer = false;
        unsigned int nLowest = std::numeric_limits<unsigned int>::max();
        for (unsigned int i = 0; i < vin.size(); i++)
        {
            if (vin[i].nSequence != old.vin[i].nSequence)
            {
                if (vin[i].nSequence <= nLowest)
                {
                    fNewer = false;
                    nLowest = vin[i].nSequence;
                }
                if (old.vin[i].nSequence < nLowest)
                {
                    fNewer = true;
                    nLowest = old.vin[i].nSequence;
                }
            }
        }
        return fNewer;
    }

    bool IsCoinBase() const
    {
        return (vin.size() == 1 && vin[0].prevout.IsNull());
    }

    /** Check for standard transaction types
        @return True if all outputs (scriptPubKeys) use only standard transaction forms
    */
    bool IsStandard() const;

    /** Check for standard transaction types
        @param[in] mapInputs	Map of previous transactions that have outputs we're spending
        @return True if all inputs (scriptSigs) use only standard transaction forms
        @see CTransaction::FetchInputs
    */
    bool AreInputsStandard(const MapPrevTx& mapInputs) const;

    /** Count ECDSA signature operations the old-fashioned (pre-0.6) way
        @return number of sigops this transaction's outputs will produce when spent
        @see CTransaction::FetchInputs
    */
    unsigned int GetLegacySigOpCount() const;

    /** Count ECDSA signature operations in pay-to-script-hash inputs.

        @param[in] mapInputs	Map of previous transactions that have outputs we're spending
        @return maximum number of sigops required to validate this transaction's inputs
        @see CTransaction::FetchInputs
     */
    unsigned int GetP2SHSigOpCount(const MapPrevTx& mapInputs) const;

    /** Amount of bitcoins spent by this transaction.
        @return sum of all outputs (note: does not include fees)
     */
    int64 GetValueOut() const
    {
        int64 nValueOut = 0;
        for (const CTxOut& txout : vout)
        {
            nValueOut += txout.nValue;
            if (!MoneyRange(txout.nValue) || !MoneyRange(nValueOut))
                throw std::runtime_error("CTransaction::GetValueOut() : value out of range");
        }
        return nValueOut;
    }

    /** Amount of bitcoins coming in to this transaction
        Note that lightweight clients may not know anything besides the hash of previous transactions,
        so may not be able to calculate this.

        @param[in] mapInputs	Map of previous transactions that have outputs we're spending
        @return	Sum of value of all inputs (scriptSigs)
        @see CTransaction::FetchInputs
     */
    int64 GetValueIn(const MapPrevTx& mapInputs) const;

    static bool AllowFree(double dPriority)
    {
        // Large (in bytes) low-priority (new, small-coin) transactions
        // need a fee.
        return dPriority > 100 * COIN * 1440 / 250; // CorgiCoin: 1440 blocks found a day. Priority cutoff is 100 corgicoin day / 250 bytes.
    }

    int64 GetMinFee(unsigned int nBlockSize=1, bool fAllowFree=true, GetMinFee_mode mode=GetMinFee_mode::GMF_BLOCK) const
    {
        // Base fee is either MIN_TX_FEE or MIN_RELAY_TX_FEE
        int64 nBaseFee = (mode == GetMinFee_mode::GMF_RELAY) ? MIN_RELAY_TX_FEE : MIN_TX_FEE;

        unsigned int nBytes = ::GetSerializeSize(*this, SER_NETWORK, PROTOCOL_VERSION);
        unsigned int nNewBlockSize = nBlockSize + nBytes;
        int64 nMinFee = (1 + (int64)nBytes / 1000) * nBaseFee;

        if (fAllowFree)
        {
            if (nBlockSize == 1)
            {
                // Transactions under 10K are free
                // (about 4500bc if made of 50bc inputs)
                if (nBytes < 10000)
                    nMinFee = 0;
            }
            else
            {
                // Free transaction area
                if (nNewBlockSize < 27000)
                    nMinFee = 0;
            }
        }

        // To limit dust spam, add MIN_TX_FEE/MIN_RELAY_TX_FEE for any output that is less than 0.01
        for (const CTxOut& txout : vout)
            if (txout.nValue < COIN)
                nMinFee += nBaseFee;

        // Raise the price as the block approaches full
        if (nBlockSize != 1 && nNewBlockSize >= MAX_BLOCK_SIZE_GEN/2)
        {
            if (nNewBlockSize >= MAX_BLOCK_SIZE_GEN)
                return MAX_MONEY;
            nMinFee *= MAX_BLOCK_SIZE_GEN / (MAX_BLOCK_SIZE_GEN - nNewBlockSize);
        }

        if (!MoneyRange(nMinFee))
            nMinFee = MAX_MONEY;
        return nMinFee;
    }


    bool ReadFromDisk(CDiskTxPos pos, FILE** pfileRet=nullptr)
    {
        CAutoFile filein = CAutoFile(OpenBlockFile(pos.nFile, 0, pfileRet ? "rb+" : "rb"), SER_DISK, CLIENT_VERSION);
        if (!filein)
            return LogError("CTransaction::ReadFromDisk() : OpenBlockFile failed");

        // Read transaction
        if (fseek(filein, pos.nTxPos, SEEK_SET) != 0)
            return LogError("CTransaction::ReadFromDisk() : fseek failed");

        try {
            filein >> *this;
        }
        catch (std::exception &e) {
            return LogError("%s() : deserialize or I/O error", __PRETTY_FUNCTION__);
        }

        // Return file pointer
        if (pfileRet)
        {
            if (fseek(filein, pos.nTxPos, SEEK_SET) != 0)
                return LogError("CTransaction::ReadFromDisk() : second fseek failed");
            *pfileRet = filein.release();
        }
        return true;
    }

    friend bool operator==(const CTransaction& a, const CTransaction& b)
    {
        return (a.nVersion  == b.nVersion &&
                a.vin       == b.vin &&
                a.vout      == b.vout &&
                a.nLockTime == b.nLockTime);
    }

    friend bool operator!=(const CTransaction& a, const CTransaction& b)
    {
        return !(a == b);
    }


    std::string ToString() const
    {
        std::string str;
        str += strprintf("CTransaction(hash=%s, ver=%d, vin.size=%zu, vout.size=%zu, nLockTime=%d)\n",
            GetHash().ToString().substr(0,10).c_str(),
            nVersion,
            vin.size(),
            vout.size(),
            nLockTime);
        for (unsigned int i = 0; i < vin.size(); i++)
            str += "    " + vin[i].ToString() + "\n";
        for (unsigned int i = 0; i < vout.size(); i++)
            str += "    " + vout[i].ToString() + "\n";
        return str;
    }

    void print() const
    {
        LogPrintf("%s", ToString().c_str());
    }


    bool ReadFromDisk(CTxDB& txdb, COutPoint prevout, CTxIndex& txindexRet);
    bool ReadFromDisk(CTxDB& txdb, COutPoint prevout);
    bool ReadFromDisk(COutPoint prevout);
    bool DisconnectInputs(CTxIndexCache& view);

    /** Fetch from memory and/or disk. inputsRet keys are transaction hashes.

     @param[in] txdb	Transaction database
     @param[in] mapTestPool	List of pending changes to the transaction index database
     @param[in] fBlock	True if being called to add a new best-block to the chain
     @param[in] fMiner	True if being called by CreateNewBlock
     @param[out] inputsRet	Pointers to this transaction's inputs
     @param[out] fInvalid	returns true if transaction is invalid
     @return	Returns true if all inputs are in txdb or mapTestPool
     */
    bool FetchInputs(CTxDB& txdb, const std::map<uint256, CTxIndex>& mapTestPool,
                     bool fBlock, bool fMiner, MapPrevTx& inputsRet, bool& fInvalid);

    /** Sanity check previous transactions, then, if all checks succeed,
        mark them as spent by this transaction.

        @param[in] inputs	Previous transactions (from FetchInputs)
        @param[out] mapTestPool	Keeps track of inputs that need to be updated on disk
        @param[in] posThisTx	Position of this transaction on disk
        @param[in] pindexBlock
        @param[in] fBlock	true if called from ConnectBlock
        @param[in] fMiner	true if called from CreateNewBlock
        @param[in] fStrictPayToScriptHash	true if fully validating p2sh transactions
        @return Returns true if all checks succeed
     */
    bool ConnectInputs(MapPrevTx inputs,
                       std::map<uint256, CTxIndex>& mapTestPool, const CDiskTxPos& posThisTx,
                       const CBlockIndex* pindexBlock, bool fBlock, bool fMiner, bool fStrictPayToScriptHash=true);
    bool ClientConnectInputs();
    bool CheckTransaction() const;
    // fNoFeeChecks: skip the minimum relay fee and the free-transaction rate limit (only for the transactions of blocks a
    // reorganisation disconnects, which a miner already took: the input checks still apply)
    bool AcceptToMemoryPool(CTxDB& txdb, bool fCheckInputs=true, bool* pfMissingInputs=nullptr, CTxAcceptCheck* pcheck=nullptr,
                            bool fNoFeeChecks=false);

protected:
    const CTxOut& GetOutputFor(const CTxIn& input, const MapPrevTx& inputs) const;
};





/** A transaction with a merkle branch linking it to the block chain. */
class CMerkleTx : public CTransaction
{
public:
    uint256 hashBlock;
    std::vector<uint256> vMerkleBranch;
    int nIndex;

    // memory only
    mutable bool fMerkleVerified;


    CMerkleTx()
    {
        Init();
    }

    CMerkleTx(const CTransaction& txIn) : CTransaction(txIn)
    {
        Init();
    }

    void Init()
    {
        hashBlock = 0;
        nIndex = -1;
        fMerkleVerified = false;
    }


    IMPLEMENT_SERIALIZE
    (
        nSerSize += SerReadWrite(s, *const_cast<CTransaction*>(static_cast<const CTransaction*>(this)), nType, nVersion, ser_action);
        nVersion = this->nVersion;
        READWRITE(hashBlock);
        READWRITE(vMerkleBranch);
        READWRITE(nIndex);
    )


    int SetMerkleBranch(const CBlock* pblock=nullptr);
    int GetDepthInMainChain(CBlockIndex* &pindexRet) const;
    int GetDepthInMainChain() const { CBlockIndex *pindexRet; return GetDepthInMainChain(pindexRet); }
    bool IsInMainChain() const { return GetDepthInMainChain() > 0; }
    int GetBlocksToMaturity() const;
    bool AcceptToMemoryPool(CTxDB& txdb, bool fCheckInputs=true);
    bool AcceptToMemoryPool();
};


/** Merged-mining proof of work (doc/auxpow-spec.md).
 *
 *  Proves that an auxiliary (CorgiCoin) block hash was committed in the
 *  coinbase of a parent-chain block whose Scrypt header meets our target.
 *  Extends CMerkleTx: the base transaction is the parent coinbase, and the
 *  inherited vMerkleBranch/nIndex prove it under parentBlock.hashMerkleRoot.
 */
class CAuxPow : public CMerkleTx
{
public:
    // Merkle branch linking the aux block hash to the aux merkle root that is
    // committed in the parent coinbase.
    std::vector<uint256> vChainMerkleBranch;
    int nChainIndex;

    // Parent-chain block header — carries the actual proof of work.
    CPureBlockHeader parentBlock;

    CAuxPow() : CMerkleTx(), nChainIndex(0) {}
    explicit CAuxPow(const CTransaction& txIn) : CMerkleTx(txIn), nChainIndex(0) {}

    IMPLEMENT_SERIALIZE
    (
        nSerSize += SerReadWrite(s, *const_cast<CMerkleTx*>(static_cast<const CMerkleTx*>(this)), nType, nVersion, ser_action);
        nVersion = this->nVersion;
        READWRITE(vChainMerkleBranch);
        READWRITE(nChainIndex);
        READWRITE(parentBlock);
    )

    // Verify this proof commits hashAuxBlock for chain nChainId and that the
    // parent header's Scrypt PoW meets nBits. Does NOT check nBits range (the
    // caller's CheckProofOfWork does). See doc/auxpow-spec.md.
    bool Check(uint256 hashAuxBlock, int32_t nChainId) const;
};




/**  A txdb record that contains the disk location of a transaction and the
 * locations of transactions that spend its outputs.  vSpent is really only
 * used as a flag, but having the location is very helpful for debugging.
 */
class CTxIndex
{
public:
    CDiskTxPos pos;
    std::vector<CDiskTxPos> vSpent;

    CTxIndex()
    {
        SetNull();
    }

    CTxIndex(const CDiskTxPos& posIn, unsigned int nOutputs)
    {
        pos = posIn;
        vSpent.resize(nOutputs);
    }

    IMPLEMENT_SERIALIZE
    (
        if (!(nType & SER_GETHASH))
            READWRITE(nVersion);
        READWRITE(pos);
        READWRITE(vSpent);
    )

    void SetNull()
    {
        pos.SetNull();
        vSpent.clear();
    }

    bool IsNull()
    {
        return pos.IsNull();
    }

    friend bool operator==(const CTxIndex& a, const CTxIndex& b)
    {
        return (a.pos    == b.pos &&
                a.vSpent == b.vSpent);
    }

    friend bool operator!=(const CTxIndex& a, const CTxIndex& b)
    {
        return !(a == b);
    }
    int GetDepthInMainChain() const;
 
};





/** Nodes collect new transactions into a block, hash them into a hash tree,
 * and scan through nonce values to make the block's hash satisfy proof-of-work
 * requirements.  When they solve the proof-of-work, they broadcast the block
 * to everyone and the block is added to the block chain.  The first transaction
 * in the block is a special one that creates a new coin owned by the creator
 * of the block.
 *
 * Blocks are appended to blk0001.dat files on disk.  Their location on disk
 * is indexed by CBlockIndex objects in memory.
 */
class CBlock
{
public:
    // header
    static constexpr int CURRENT_VERSION=1;
    int nVersion;
    uint256 hashPrevBlock;
    uint256 hashMerkleRoot;
    unsigned int nTime;
    unsigned int nBits;
    unsigned int nNonce;

    // network and disk
    std::vector<CTransaction> vtx;

    // Optional merged-mining proof (present iff IsAuxPow(nVersion)); see
    // doc/auxpow-spec.md. Serialized after the header, before vtx.
    std::shared_ptr<CAuxPow> auxpow;

    // memory only
    mutable std::vector<uint256> vMerkleTree;
    /** Set by CheckBlock when the merged-mining proof is what failed. The block hash does not cover the proof, so another
     *  copy of the same block (same hash, a good proof) may exist: do not treat the hash as spoiled. */
    mutable bool fBadAuxProof = false;

    // Denial-of-service detection:
    mutable int nDoS;
    bool DoS(int nDoSIn, bool fIn) const { nDoS += nDoSIn; return fIn; }

    CBlock()
    {
        SetNull();
    }

    IMPLEMENT_SERIALIZE
    (
        READWRITE(this->nVersion);
        nVersion = this->nVersion;
        READWRITE(hashPrevBlock);
        READWRITE(hashMerkleRoot);
        READWRITE(nTime);
        READWRITE(nBits);
        READWRITE(nNonce);

        // Merged-mining proof: present iff the AuxPoW version bit is set.
        // Excluded under SER_GETHASH so the block hash stays header-only
        // (the committed aux hash is GetHash(), computed before any AuxPoW).
        if (!(nType & SER_GETHASH))
        {
            if (IsAuxPowVersion(this->nVersion))
            {
                if (fRead)
                    const_cast<CBlock*>(this)->auxpow = std::make_shared<CAuxPow>();
                else if (!auxpow)
                    // A header built from CBlockIndex (e.g. GetBlockHeader()) carries the
                    // AuxPoW version bit but no proof object. Serializing one would
                    // dereference this null pointer; throw instead so callers that forgot
                    // to attach the proof fail loudly (and ProcessMessages' catch keeps the
                    // node up) rather than crashing the process.
                    throw std::ios_base::failure("CBlock::SerializationOp() : AuxPoW version bit set but no proof attached");
                READWRITE(*auxpow);
            }
            else if (fRead)
                const_cast<CBlock*>(this)->auxpow.reset();
        }

        // ConnectBlock depends on vtx being last so it can calculate offset
        if (!(nType & (SER_GETHASH|SER_BLOCKHEADERONLY)))
            READWRITE(vtx);
        else if (fRead)
            const_cast<CBlock*>(this)->vtx.clear();
    )

    void SetNull()
    {
        nVersion = CBlock::CURRENT_VERSION;
        hashPrevBlock = 0;
        hashMerkleRoot = 0;
        nTime = 0;
        nBits = 0;
        nNonce = 0;
        vtx.clear();
        auxpow.reset();
        vMerkleTree.clear();
        fBadAuxProof = false;
        nDoS = 0;
    }

    int32_t GetChainId() const { return ::GetChainId(nVersion); }
    bool IsAuxPow() const      { return ::IsAuxPowVersion(nVersion); }

    bool IsNull() const
    {
        return (nBits == 0);
    }

    uint256 GetHash() const
    {
        return Hash(BEGIN(nVersion), END(nNonce));
    }

    uint256 GetPoWHash() const
    {
        uint256 thash;
        scrypt_1024_1_1_256(BEGIN(nVersion), BEGIN(thash));
        return thash;
    }

    int64 GetBlockTime() const
    {
        return (int64)nTime;
    }

    void UpdateTime(const CBlockIndex* pindexPrev);


    uint256 BuildMerkleTree() const
    {
        vMerkleTree.clear();
        for (const CTransaction& tx : vtx)
            vMerkleTree.push_back(tx.GetHash());
        int j = 0;
        for (int nSize = vtx.size(); nSize > 1; nSize = (nSize + 1) / 2)
        {
            for (int i = 0; i < nSize; i += 2)
            {
                int i2 = std::min(i+1, nSize-1);
                vMerkleTree.push_back(Hash(BEGIN(vMerkleTree[j+i]),  END(vMerkleTree[j+i]),
                                           BEGIN(vMerkleTree[j+i2]), END(vMerkleTree[j+i2])));
            }
            j += nSize;
        }
        return (vMerkleTree.empty() ? 0 : vMerkleTree.back());
    }

    std::vector<uint256> GetMerkleBranch(int nIndex) const
    {
        if (vMerkleTree.empty())
            BuildMerkleTree();
        std::vector<uint256> vMerkleBranch;
        int j = 0;
        for (int nSize = vtx.size(); nSize > 1; nSize = (nSize + 1) / 2)
        {
            int i = std::min(nIndex^1, nSize-1);
            vMerkleBranch.push_back(vMerkleTree[j+i]);
            nIndex >>= 1;
            j += nSize;
        }
        return vMerkleBranch;
    }

    static uint256 CheckMerkleBranch(uint256 hash, const std::vector<uint256>& vMerkleBranch, int nIndex)
    {
        if (nIndex == -1)
            return 0;
        for (const uint256& otherside : vMerkleBranch)
        {
            if (nIndex & 1)
                hash = Hash(BEGIN(otherside), END(otherside), BEGIN(hash), END(hash));
            else
                hash = Hash(BEGIN(hash), END(hash), BEGIN(otherside), END(otherside));
            nIndex >>= 1;
        }
        return hash;
    }


    bool WriteToDisk(unsigned int& nFileRet, unsigned int& nBlockPosRet, bool fMaySyncLater = false)
    {
        // Open history file to append
        CAutoFile fileout = CAutoFile(AppendBlockFile(nFileRet), SER_DISK, CLIENT_VERSION);
        if (!fileout)
            return LogError("CBlock::WriteToDisk() : AppendBlockFile failed");

        // Write index header
        unsigned int nSize = fileout.GetSerializeSize(*this);
        fileout << FLATDATA(pchMessageStart) << nSize;

        // Write block
        long fileOutPos = ftell(fileout);
        if (fileOutPos < 0)
            return LogError("CBlock::WriteToDisk() : ftell failed");
        nBlockPosRet = fileOutPos;
        fileout << *this;

        // Flush stdio buffers and commit to disk before returning, every block, also during the initial download: the caller
        // writes the block index entry next, and with DB_TXN_WRITE_NOSYNC a committed index change can reach the disk at any
        // time, so the block it points to has to be there first
        // (a full disk shows here, not in the writes above, which only fill the stdio buffer)
        if (fflush(fileout) != 0 || ferror(fileout))
            return LogError("CBlock::WriteToDisk() : the block could not be written to blk%04u.dat", nFileRet);
        // A block of the initial download may leave the sync to FlushPendingBlocks(), which does it before any of the blocks written
        // since is connected: the index entry may then reach the disk first, but the next start only keeps it if the block reads back
        if (fMaySyncLater)
        {
            if (!NoteBlockFileUnsynced(nFileRet))
                return LogError("CBlock::WriteToDisk() : the block file before blk%04u.dat could not be synced to disk", nFileRet);
        }
        else if (!FileCommit(fileout))
            return LogError("CBlock::WriteToDisk() : the block file blk%04u.dat could not be synced to disk", nFileRet);

        return true;
    }

    bool ReadFromDisk(unsigned int nFile, unsigned int nBlockPos, bool fReadTransactions=true, bool fCheckPoW=true)
    {
        SetNull();

        // Open history file to read
        CAutoFile filein = CAutoFile(OpenBlockFile(nFile, nBlockPos, "rb"), SER_DISK, CLIENT_VERSION);
        if (!filein)
            return LogError("CBlock::ReadFromDisk() : OpenBlockFile failed");
        if (!fReadTransactions)
            filein.nType |= SER_BLOCKHEADERONLY;

        // Read block
        try {
            filein >> *this;
        }
        catch (std::exception &e) {
            return LogError("%s() : deserialize or I/O error", __PRETTY_FUNCTION__);
        }

        // Check the header (AuxPoW-aware). A caller that is serving a block this node already accepted may skip it:
        // the check is a scrypt hash and, for merged mining, the AuxPoW proof, which a getdata for thousands of blocks paid each time
        if (fCheckPoW && !CheckAuxProofOfWork(*this, nBits))
            return LogError("CBlock::ReadFromDisk() : errors in block header");

        return true;
    }



    void print() const
    {
        LogPrintf("CBlock(hash=%s, PoW=%s, ver=%d, hashPrevBlock=%s, hashMerkleRoot=%s, nTime=%u, nBits=%08x, nNonce=%u, vtx=%zu)\n",
            GetHash().ToString().substr(0,20).c_str(),
            GetPoWHash().ToString().substr(0,20).c_str(),
            nVersion,
            hashPrevBlock.ToString().substr(0,20).c_str(),
            hashMerkleRoot.ToString().substr(0,10).c_str(),
            nTime, nBits, nNonce,
            vtx.size());
        for (unsigned int i = 0; i < vtx.size(); i++)
        {
            LogPrintf("  ");
            vtx[i].print();
        }
        LogPrintf("  vMerkleTree: ");
        for (unsigned int i = 0; i < vMerkleTree.size(); i++)
            LogPrintf("%s ", vMerkleTree[i].ToString().substr(0,10).c_str());
        LogPrintf("\n");
    }


    bool DisconnectBlock(CTxDB& txdb, CBlockIndex* pindex);
    bool ConnectBlock(CTxDB& txdb, CBlockIndex* pindex);
    void NotifyConnected() const;
    bool ReadFromDisk(const CBlockIndex* pindex, bool fReadTransactions=true, bool fCheckPoW=true);
    bool SetBestChain(CTxDB& txdb, CBlockIndex* pindexNew);
    bool AddToBlockIndex(unsigned int nFile, unsigned int nBlockPos, bool fMayConnectLater = false);
    bool CheckBlock() const;
    bool AcceptBlock();

private:
    bool SetBestChainInner(CTxDB& txdb, CBlockIndex *pindexNew);
};






/** The block chain is a tree shaped structure starting with the
 * genesis block at the root, with each block potentially having multiple
 * candidates to be the next block.  pprev and pnext link a path through the
 * main/longest chain.  A blockindex may have multiple pprev pointing back
 * to it, but pnext will only point forward to the longest branch, or will
 * be null if the block is not part of the longest chain.
 */
class CBlockIndex
{
public:
    const uint256* phashBlock;
    CBlockIndex* pprev;
    CBlockIndex* pnext;
    unsigned int nFile;
    unsigned int nBlockPos;
    int nHeight;
    CBigNum bnChainWork;

    // block header
    int nVersion;
    uint256 hashMerkleRoot;
    unsigned int nTime;
    unsigned int nBits;
    unsigned int nNonce;

    // Not serialized. True if this block, or an ancestor, was invalidated with the
    // invalidateblock RPC (see setInvalidatedBlocks); such a block never becomes best.
    bool fFailedChain;


    CBlockIndex()
    {
        fFailedChain = false;
        phashBlock = nullptr;
        pprev = nullptr;
        pnext = nullptr;
        nFile = 0;
        nBlockPos = 0;
        nHeight = 0;
        bnChainWork = 0;

        nVersion       = 0;
        hashMerkleRoot = 0;
        nTime          = 0;
        nBits          = 0;
        nNonce         = 0;
    }

    CBlockIndex(unsigned int nFileIn, unsigned int nBlockPosIn, CBlock& block)
    {
        fFailedChain = false;
        phashBlock = nullptr;
        pprev = nullptr;
        pnext = nullptr;
        nFile = nFileIn;
        nBlockPos = nBlockPosIn;
        nHeight = 0;
        bnChainWork = 0;

        nVersion       = block.nVersion;
        hashMerkleRoot = block.hashMerkleRoot;
        nTime          = block.nTime;
        nBits          = block.nBits;
        nNonce         = block.nNonce;
    }

    CBlock GetBlockHeader() const
    {
        CBlock block;
        block.nVersion       = nVersion;
        if (pprev)
            block.hashPrevBlock = pprev->GetBlockHash();
        block.hashMerkleRoot = hashMerkleRoot;
        block.nTime          = nTime;
        block.nBits          = nBits;
        block.nNonce         = nNonce;
        return block;
    }

    uint256 GetBlockHash() const
    {
        return *phashBlock;
    }

    int64 GetBlockTime() const
    {
        return (int64)nTime;
    }

    CBigNum GetBlockWork() const
    {
        CBigNum bnTarget;
        bnTarget.SetCompact(nBits);
        if (bnTarget <= 0)
            return 0;
        return (CBigNum(1)<<256) / (bnTarget+1);
    }

    bool IsInMainChain() const
    {
        return (pnext || this == pindexBest);
    }

    bool CheckIndex() const
    {
        return true; // CheckProofOfWork(GetBlockHash(), nBits);
    }

    enum { nMedianTimeSpan=11 };

    int64 GetMedianTimePast() const
    {
        int64 pmedian[nMedianTimeSpan];
        int64* pbegin = &pmedian[nMedianTimeSpan];
        int64* pend = &pmedian[nMedianTimeSpan];

        const CBlockIndex* pindex = this;
        for (int i = 0; i < nMedianTimeSpan && pindex; i++, pindex = pindex->pprev)
            *(--pbegin) = pindex->GetBlockTime();

        std::sort(pbegin, pend);
        return pbegin[(pend - pbegin)/2];
    }

    int64 GetMedianTime() const
    {
        const CBlockIndex* pindex = this;
        for (int i = 0; i < nMedianTimeSpan/2; i++)
        {
            if (!pindex->pnext)
                return GetBlockTime();
            pindex = pindex->pnext;
        }
        return pindex->GetMedianTimePast();
    }



    std::string ToString() const
    {
        return strprintf("CBlockIndex(nprev=%08x, pnext=%08x, nFile=%d, nBlockPos=%-6d nHeight=%d, merkle=%s, hashBlock=%s)",
            pprev, pnext, nFile, nBlockPos, nHeight,
            hashMerkleRoot.ToString().substr(0,10).c_str(),
            GetBlockHash().ToString().substr(0,20).c_str());
    }

    void print() const
    {
        LogPrintf("%s\n", ToString().c_str());
    }
};



/** Used to marshal pointers into hashes for db storage. */
class CDiskBlockIndex : public CBlockIndex
{
public:
    uint256 hashPrev;
    uint256 hashNext;

    CDiskBlockIndex()
    {
        hashPrev = 0;
        hashNext = 0;
    }

    explicit CDiskBlockIndex(CBlockIndex* pindex) : CBlockIndex(*pindex)
    {
        hashPrev = (pprev ? pprev->GetBlockHash() : 0);
        hashNext = (pnext ? pnext->GetBlockHash() : 0);
    }

    IMPLEMENT_SERIALIZE
    (
        if (!(nType & SER_GETHASH))
            READWRITE(nVersion);

        READWRITE(hashNext);
        READWRITE(nFile);
        READWRITE(nBlockPos);
        READWRITE(nHeight);

        // block header
        READWRITE(this->nVersion);
        READWRITE(hashPrev);
        READWRITE(hashMerkleRoot);
        READWRITE(nTime);
        READWRITE(nBits);
        READWRITE(nNonce);
    )

    uint256 GetBlockHash() const
    {
        CBlock block;
        block.nVersion        = nVersion;
        block.hashPrevBlock   = hashPrev;
        block.hashMerkleRoot  = hashMerkleRoot;
        block.nTime           = nTime;
        block.nBits           = nBits;
        block.nNonce          = nNonce;
        return block.GetHash();
    }


    std::string ToString() const
    {
        std::string str = "CDiskBlockIndex(";
        str += CBlockIndex::ToString();
        str += strprintf("\n                hashBlock=%s, hashPrev=%s, hashNext=%s)",
            GetBlockHash().ToString().c_str(),
            hashPrev.ToString().substr(0,20).c_str(),
            hashNext.ToString().substr(0,20).c_str());
        return str;
    }

    void print() const
    {
        LogPrintf("%s\n", ToString().c_str());
    }
};








/** Describes a place in the block chain to another node such that if the
 * other node doesn't have the same branch, it can find a recent common trunk.
 * The further back it is, the further before the fork it may be.
 */
class CBlockLocator
{
protected:
    std::vector<uint256> vHave;
public:

    CBlockLocator() = default;

    explicit CBlockLocator(const CBlockIndex* pindex)
    {
        Set(pindex);
    }

    explicit CBlockLocator(uint256 hashBlock)
    {
        auto mi = mapBlockIndex.find(hashBlock);
        if (mi != mapBlockIndex.end())
            Set((*mi).second);
    }

    CBlockLocator(const std::vector<uint256>& vHaveIn)
    {
        vHave = vHaveIn;
    }

    const std::vector<uint256>& GetHave() const { return vHave; }

    IMPLEMENT_SERIALIZE
    (
        if (!(nType & SER_GETHASH))
            READWRITE(nVersion);
        READWRITE(vHave);
    )

    void SetNull()
    {
        vHave.clear();
    }

    bool IsNull()
    {
        return vHave.empty();
    }

    size_t Size() const
    {
        return vHave.size();
    }

    void Set(const CBlockIndex* pindex)
    {
        vHave.clear();
        int nStep = 1;
        while (pindex)
        {
            vHave.push_back(pindex->GetBlockHash());

            // Exponentially larger steps back
            for (int i = 0; pindex && i < nStep; i++)
                pindex = pindex->pprev;
            if (vHave.size() > 10)
                nStep *= 2;
        }
        vHave.push_back(hashGenesisBlock);
    }

    int GetDistanceBack()
    {
        // Retrace how far back it was in the sender's branch
        int nDistance = 0;
        int nStep = 1;
        for (const uint256& hash : vHave)
        {
            auto mi = mapBlockIndex.find(hash);
            if (mi != mapBlockIndex.end())
            {
                CBlockIndex* pindex = (*mi).second;
                if (pindex->IsInMainChain())
                    return nDistance;
            }
            nDistance += nStep;
            if (nDistance > 10)
                nStep *= 2;
        }
        return nDistance;
    }

    CBlockIndex* GetBlockIndex()
    {
        // Find the first block the caller has in the main chain
        for (const uint256& hash : vHave)
        {
            auto mi = mapBlockIndex.find(hash);
            if (mi != mapBlockIndex.end())
            {
                CBlockIndex* pindex = (*mi).second;
                if (pindex->IsInMainChain())
                    return pindex;
            }
        }
        return pindexGenesisBlock;
    }

    uint256 GetBlockHash()
    {
        // Find the first block the caller has in the main chain
        for (const uint256& hash : vHave)
        {
            auto mi = mapBlockIndex.find(hash);
            if (mi != mapBlockIndex.end())
            {
                CBlockIndex* pindex = (*mi).second;
                if (pindex->IsInMainChain())
                    return hash;
            }
        }
        return hashGenesisBlock;
    }

    int GetHeight()
    {
        CBlockIndex* pindex = GetBlockIndex();
        if (!pindex)
            return 0;
        return pindex->nHeight;
    }
};









/** Alerts are for notifying old versions if they become too obsolete and
 * need to upgrade.  The message is displayed in the status bar.
 * Alert messages are broadcast as a vector of signed data.  Unserializing may
 * not read the entire buffer if the alert is for a newer version, but older
 * versions can still relay the original data.
 */
class CUnsignedAlert
{
public:
    int nVersion;
    int64 nRelayUntil;      // when newer nodes stop relaying to newer nodes
    int64 nExpiration;
    int nID;
    int nCancel;
    std::set<int> setCancel;
    int nMinVer;            // lowest version inclusive
    int nMaxVer;            // highest version inclusive
    std::set<std::string> setSubVer;  // empty matches all
    int nPriority;

    // Actions
    std::string strComment;
    std::string strStatusBar;
    std::string strReserved;

    IMPLEMENT_SERIALIZE
    (
        READWRITE(this->nVersion);
        nVersion = this->nVersion;
        READWRITE(nRelayUntil);
        READWRITE(nExpiration);
        READWRITE(nID);
        READWRITE(nCancel);
        READWRITE(setCancel);
        READWRITE(nMinVer);
        READWRITE(nMaxVer);
        READWRITE(setSubVer);
        READWRITE(nPriority);

        READWRITE(strComment);
        READWRITE(strStatusBar);
        READWRITE(strReserved);
    )

    void SetNull()
    {
        nVersion = 1;
        nRelayUntil = 0;
        nExpiration = 0;
        nID = 0;
        nCancel = 0;
        setCancel.clear();
        nMinVer = 0;
        nMaxVer = 0;
        setSubVer.clear();
        nPriority = 0;

        strComment.clear();
        strStatusBar.clear();
        strReserved.clear();
    }

    std::string ToString() const
    {
        std::string strSetCancel;
        for (int n : setCancel)
            strSetCancel += strprintf("%d ", n);
        std::string strSetSubVer;
        for (std::string str : setSubVer)
            strSetSubVer += "\"" + str + "\" ";
        return strprintf(
                "CAlert(\n"
                "    nVersion     = %d\n"
                "    nRelayUntil  = %" PRI64d "\n"
                "    nExpiration  = %" PRI64d "\n"
                "    nID          = %d\n"
                "    nCancel      = %d\n"
                "    setCancel    = %s\n"
                "    nMinVer      = %d\n"
                "    nMaxVer      = %d\n"
                "    setSubVer    = %s\n"
                "    nPriority    = %d\n"
                "    strComment   = \"%s\"\n"
                "    strStatusBar = \"%s\"\n"
                ")\n",
            nVersion,
            nRelayUntil,
            nExpiration,
            nID,
            nCancel,
            strSetCancel.c_str(),
            nMinVer,
            nMaxVer,
            strSetSubVer.c_str(),
            nPriority,
            strComment.c_str(),
            strStatusBar.c_str());
    }

    void print() const
    {
        LogPrintf("%s", ToString().c_str());
    }
};

/** An alert is a combination of a serialized CUnsignedAlert and a signature. */
class CAlert : public CUnsignedAlert
{
public:
    std::vector<unsigned char> vchMsg;
    std::vector<unsigned char> vchSig;

    CAlert()
    {
        SetNull();
    }

    IMPLEMENT_SERIALIZE
    (
        READWRITE(vchMsg);
        READWRITE(vchSig);
    )

    void SetNull()
    {
        CUnsignedAlert::SetNull();
        vchMsg.clear();
        vchSig.clear();
    }

    bool IsNull() const
    {
        return (nExpiration == 0);
    }

    uint256 GetHash() const
    {
        return SerializeHash(*this);
    }

    bool IsInEffect() const
    {
        return (GetAdjustedTime() < nExpiration);
    }

    bool Cancels(const CAlert& alert) const
    {
        if (!IsInEffect())
            return false; // this was a no-op before 31403
        return (alert.nID <= nCancel || setCancel.count(alert.nID));
    }

    bool AppliesTo(int nVersion, std::string strSubVerIn) const
    {
        // TODO: rework for client-version-embedded-in-strSubVer ?
        return (IsInEffect() &&
                nMinVer <= nVersion && nVersion <= nMaxVer &&
                (setSubVer.empty() || setSubVer.count(strSubVerIn)));
    }

    bool AppliesToMe() const
    {
        return AppliesTo(PROTOCOL_VERSION, FormatSubVersion(CLIENT_NAME, CLIENT_VERSION, std::vector<std::string>()));
    }

    bool RelayTo(CNode* pnode) const
    {
        if (!IsInEffect())
            return false;
        // returns true if wasn't already contained in the set
        if (pnode->setKnown.insert(GetHash()).second)
        {
            if (AppliesTo(pnode->nVersion, pnode->strSubVer) ||
                AppliesToMe() ||
                GetAdjustedTime() < nRelayUntil)
            {
                pnode->PushMessage("alert", *this);
                return true;
            }
        }
        return false;
    }

    bool CheckSignature()
    {
        CKey key;
        if (!key.SetPubKey(ParseHex("040184710fa689ad5023690c80f3a49c8f13f8d45b8c857fbcbc8bc4a8e4d3eb4b10f4d4604fa08dce601aaf0f470216fe1b51850b4acf21b179c45070ac7b03a9")))
            return LogError("CAlert::CheckSignature() : SetPubKey failed");
        if (!key.Verify(Hash(vchMsg.begin(), vchMsg.end()), vchSig))
            return LogError("CAlert::CheckSignature() : verify signature failed");

        // Now unserialize the data
        CDataStream sMsg(vchMsg, SER_NETWORK, PROTOCOL_VERSION);
        sMsg >> *static_cast<CUnsignedAlert*>(this);
        return true;
    }

    bool ProcessAlert();

    /*
     * Get copy of (active) alert object by hash. Returns a null alert if it is not found.
     */
    static CAlert getAlertByHash(const uint256 &hash);
};

/** Optional extras for CTxMemPool::accept: ask for a dry run, and learn why a transaction was refused. */
struct CTxAcceptCheck
{
    bool fTestOnly = false;     // in: run every check, but do not store the transaction or count it against rate limits
    std::string strReject;      // out: short reason when the transaction is refused
    int64 nFees = -1;           // out: fee paid, once the inputs were found (-1 until then)
};


/** Learns from the blocks this node sees how long a transaction waits for a given fee rate, and so what to pay to be in a block
 *  within N blocks. A transaction counts only if this node had it in its memory pool before the block arrived (so it knows when
 *  it was first seen). Estimates start from nothing after a restart: they are not saved. Everything is under cs_main. */
class CFeeEstimator
{
public:
    static const int MAX_TARGET = 25;       // blocks
    static const int NBUCKETS = 24;         // fee rates from the relay minimum, each 1.5 times the one before
    static constexpr double DECAY = 0.998;  // per block: older blocks count for less
    static constexpr double MIN_SUCCESS = 0.85;
    static constexpr double MIN_SAMPLES = 5.0;

    CFeeEstimator();
    /** A transaction paying nFeeRate (satoshi per kB) was in a block nBlocks after this node first saw it (1: the next block). */
    void Record(int nBlocks, double nFeeRate);
    /** Call once per block, before its transactions are recorded. */
    void Decay();
    /** The lowest fee rate (satoshi per kB) at which transactions confirmed within nTarget blocks at least MIN_SUCCESS of the time
     *  (with enough of them to say); -1 if that cannot be told yet. */
    double Estimate(int nTarget) const;
    void Clear();

private:
    double vBound[NBUCKETS];
    double mConfirmed[MAX_TARGET + 1][NBUCKETS];
    double vTotal[NBUCKETS];
    int Bucket(double nFeeRate) const;
};
extern CFeeEstimator feeEstimator;

class CTxMemPool
{
public:
    mutable CCriticalSection cs;
    std::map<uint256, CTransaction> mapTx;
    std::map<COutPoint, CInPoint> mapNextTx;
    /** Operator adjustments from prioritisetransaction: priority and fee deltas that only steer block assembly and
     *  relay admission. Kept by txid (so a transaction can be prioritised before it arrives), dropped when it leaves. */
    std::map<uint256, std::pair<double, int64> > mapDeltas;
    /** What the size limit and the expiry need to know about each entry: its fee (before any prioritisetransaction
     *  delta), size in bytes and the time it was accepted. */
    struct PoolEntry { int64 nFee; unsigned int nSize; int64 nTime; bool fFeeKnown; int nHeight; };    // nHeight: the best height when it arrived
    std::map<uint256, PoolEntry> mapEntry;
    size_t nPoolBytes = 0;
    /** The entries Trim() may drop, lowest fee per byte first: those with a known fee that nothing in the pool spends from.
     *  Kept up to date as entries come and go, so that a full pool is not sorted again for every transaction. */
    std::set<std::pair<double, uint256> > setEvictable;

    /** Record the fee, size and time of a transaction that addUnchecked() has just stored. Needs cs. */
    void SetEntry(const uint256& hash, const PoolEntry& entry);
    /** Put hash into setEvictable, or take it out, as the pool now stands. Needs cs. */
    void UpdateEvictable(const uint256& hash);
    void Clear();

    /** Drop entries older than -mempoolexpiry hours (default 72) with whatever spends them, then, while the pool holds more
     *  than -maxmempoolkb (default 100000), the leaf entry with the lowest fee per byte. Returns how many were dropped. */
    unsigned int Trim();
    /** Would a transaction of this size and fee be the first one dropped if it were added now? (No side effects: a dry
     *  run asks this, because the cap is only applied after a transaction is stored.) */
    bool WouldBeDropped(int64 nFee, unsigned int nSize, const std::set<uint256>* pEvicted = nullptr);
    /** Remove a transaction and every pool transaction that spends it. */
    void RemoveRecursive(const uint256& hash);
    void RemoveConflicts(const CTransaction& tx);       // the pool transactions that spend a coin tx (in a block) spends, and what is built on them

    bool accept(CTxDB& txdb, CTransaction &tx,
                bool fCheckInputs, bool* pfMissingInputs, CTxAcceptCheck* pcheck = nullptr, bool fNoFeeChecks = false);
    bool addUnchecked(const uint256& hash, CTransaction &tx);
    bool remove(CTransaction &tx);
    void queryHashes(std::vector<uint256>& vtxid);
    void PrioritiseTransaction(const uint256& hash, double dPriorityDelta, int64 nFeeDelta);
    void ApplyDeltas(const uint256& hash, double& dPriorityDelta, int64& nFeeDelta) const;

    unsigned long size()
    {
        LOCK(cs);
        return mapTx.size();
    }

    bool exists(uint256 hash)
    {
        return (mapTx.count(hash) != 0);
    }

    CTransaction& lookup(uint256 hash)
    {
        return mapTx[hash];
    }
};

extern CTxMemPool mempool;

// after CTxIndex, which it holds
#include "txindexcache.h"

#endif
