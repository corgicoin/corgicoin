// Copyright (c) 2009-2010 Satoshi Nakamoto
// Copyright (c) 2009-2012 The Bitcoin developers
// Copyright (c) 2011-2012 Litecoin Developers
// Copyright (c) 2013 Dogecoin Developers
// Copyright (c) 2014-2026 Corgicoin Developers
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include "checkpoints.h"
#include "coins.h"
#include "db.h"
#include "net.h"
#include "init.h"
#include "ui_interface.h"
#include "logging.h"
#include "base58.h"
#include "zmqnotify.h"
#include <boost/algorithm/string/replace.hpp>
#include <filesystem>
#include <random>
#include <memory>

#include <array>

using namespace std;
using namespace boost;

//
// Global state
//

CCriticalSection cs_setpwalletRegistered;
set<CWallet*> setpwalletRegistered;

CCriticalSection cs_main;

CTxMemPool mempool;
unsigned int nTransactionsUpdated = 0;

map<uint256, CBlockIndex*> mapBlockIndex;

uint256 hashGenesisBlock = hashGenesisBlockOfficial;
static CBigNum bnProofOfWorkLimit(~uint256(0) >> 20); // CorgiCoin: starting difficulty is 1 / 2^12
CBlockIndex* pindexGenesisBlock = nullptr;
std::atomic<int> nBestHeight(-1);
CBigNum bnBestChainWork = 0;
CBigNum bnBestInvalidWork = 0;
set<uint256> setInvalidatedBlocks;
uint256 hashBestChain = 0;
AtomicPtr<CBlockIndex> pindexBest;
int64 nTimeBestReceived = 0;

CMedianFilter<int> cPeerBlockCounts(5, 0); // Amount of blocks that other nodes claim to have

map<uint256, std::shared_ptr<CBlock>> mapOrphanBlocks;
multimap<uint256, std::shared_ptr<CBlock>> mapOrphanBlocksByPrev;
static uint64 nOrphanBlockBytes = 0;  // serialized size of everything in mapOrphanBlocks

map<uint256, std::shared_ptr<CDataStream>> mapOrphanTransactions;
map<uint256, map<uint256, std::shared_ptr<CDataStream>>> mapOrphanTransactionsByPrev;
static map<uint256, CService> mapOrphanSender;         // which connection sent each orphan, under cs_main like the two above

// Constant stuff for coinbase transactions we create:
CScript COINBASE_FLAGS;

const string strMessageMagic = "CorgiCoin Signed Message:\n";

double dHashesPerSec;
int64 nHPSTimerStart;

// Settings
int64 nTransactionFee = 0;
int64 nMaxTxFee = 10000 * COIN;
int64 nMinimumInputValue = CENT;



//////////////////////////////////////////////////////////////////////////////
//
// dispatching functions
//

// These functions dispatch to one or all registered wallets


void RegisterWallet(CWallet* pwalletIn)
{
    {
        LOCK(cs_setpwalletRegistered);
        setpwalletRegistered.insert(pwalletIn);
    }
}

void UnregisterWallet(CWallet* pwalletIn)
{
    {
        LOCK(cs_setpwalletRegistered);
        setpwalletRegistered.erase(pwalletIn);
    }
}

// check whether the passed transaction is from us
bool static IsFromMe(CTransaction& tx)
{
    for (CWallet* pwallet : setpwalletRegistered)
        if (pwallet->IsFromMe(tx))
            return true;
    return false;
}

// get the wallet transaction with the given hash (if it exists)
bool static GetTransaction(const uint256& hashTx, CWalletTx& wtx)
{
    for (CWallet* pwallet : setpwalletRegistered)
        if (pwallet->GetTransaction(hashTx,wtx))
            return true;
    return false;
}

// tell all wallets which transactions a replacement pushed out of the pool
void static ReplacedInWallets(const std::set<uint256>& setReplaced)
{
    for (CWallet* pwallet : setpwalletRegistered)
        pwallet->TransactionsReplaced(setReplaced);
}

// make sure all wallets know about the given transaction, in the given block
void SyncWithWallets(const CTransaction& tx, const CBlock* pblock, bool fUpdate)
{
    for (CWallet* pwallet : setpwalletRegistered)
        pwallet->AddToWalletIfInvolvingMe(tx, pblock, fUpdate);
}

// notify wallets about a new best chain
void static SetBestChain(const CBlockLocator& loc)
{
    for (CWallet* pwallet : setpwalletRegistered)
        pwallet->SetBestChain(loc);
}

// notify wallets about an updated transaction
void static UpdatedTransaction(const uint256& hashTx)
{
    for (CWallet* pwallet : setpwalletRegistered)
        pwallet->UpdatedTransaction(hashTx);
}

// dump all wallets
void static PrintWallets(const CBlock& block)
{
    for (CWallet* pwallet : setpwalletRegistered)
        pwallet->PrintWallet(block);
}

// notify wallets about an incoming inventory (for request counts)
void static Inventory(const uint256& hash)
{
    for (CWallet* pwallet : setpwalletRegistered)
        pwallet->Inventory(hash);
}

// ask wallets to resend their transactions
void static ResendWalletTransactions()
{
    for (CWallet* pwallet : setpwalletRegistered)
        pwallet->ResendWalletTransactions();
}







//////////////////////////////////////////////////////////////////////////////
//
// mapOrphanTransactions
//

bool AddOrphanTx(const CDataStream& vMsg)
{
    CTransaction tx;
    CDataStream(vMsg) >> tx;
    uint256 hash = tx.GetHash();
    if (mapOrphanTransactions.count(hash))
        return false;

    // the transaction as it serializes, not the message it came in: anything that followed it in the message is not kept
    auto pvMsg = std::make_shared<CDataStream>(SER_NETWORK, vMsg.nVersion);
    *pvMsg << tx;

    // Ignore big transactions, to avoid a
    // send-big-orphans memory exhaustion attack. If a peer has a legitimate
    // large transaction with a missing parent then we assume
    // it will rebroadcast it later, after the parent transaction(s)
    // have been mined or received.
    // 10,000 orphans, each of which is at most 5,000 bytes big is
    // at most 500 megabytes of orphans:
    if (pvMsg->size() > DEFAULT_MAX_MESSAGE_SIZE)
    {
        LogPrintf("ignoring large orphan tx (size: %u, hash: %s)\n", (unsigned)pvMsg->size(), hash.ToString().substr(0,10).c_str());
        return false;
    }

    mapOrphanTransactions[hash] = pvMsg;
    for (const CTxIn& txin : tx.vin)
        mapOrphanTransactionsByPrev[txin.prevout.hash].insert({hash, pvMsg});

    LogPrintf("stored orphan tx %s (mapsz %u)\n", hash.ToString().substr(0,10).c_str(),
        (unsigned)mapOrphanTransactions.size());
    return true;
}

void static EraseOrphanTx(uint256 hash)
{
    if (!mapOrphanTransactions.count(hash))
        return;
    const auto& pvMsg = mapOrphanTransactions[hash];
    CTransaction tx;
    CDataStream(*pvMsg) >> tx;
    for (const CTxIn& txin : tx.vin)
    {
        mapOrphanTransactionsByPrev[txin.prevout.hash].erase(hash);
        if (mapOrphanTransactionsByPrev[txin.prevout.hash].empty())
            mapOrphanTransactionsByPrev.erase(txin.prevout.hash);
    }
    mapOrphanTransactions.erase(hash);  // shared_ptr automatically deletes
    mapOrphanSender.erase(hash);
}

static unsigned int CountOrphansFrom(const CService& addr)
{
    unsigned int n = 0;
    for (const auto& item : mapOrphanSender)
        if (item.second == addr)
            n++;
    return n;
}

unsigned int LimitOrphanTxSize(unsigned int nMaxOrphans)
{
    unsigned int nEvicted = 0;
    while (mapOrphanTransactions.size() > nMaxOrphans)
    {
        // Evict a random orphan:
        uint256 randomhash = GetRandHash();
        auto it = mapOrphanTransactions.lower_bound(randomhash);
        if (it == mapOrphanTransactions.end())
            it = mapOrphanTransactions.begin();
        EraseOrphanTx(it->first);
        ++nEvicted;
    }
    return nEvicted;
}







//////////////////////////////////////////////////////////////////////////////
//
// CTransaction and CTxIndex
//

bool CTransaction::ReadFromDisk(CTxDB& txdb, COutPoint prevout, CTxIndex& txindexRet)
{
    SetNull();
    if (!txdb.ReadTxIndex(prevout.hash, txindexRet))
        return false;
    if (!ReadFromDisk(txindexRet.pos))
        return false;
    // what is read has to be what was asked for: a damaged file can still deserialise
    if (GetHash() != prevout.hash)
    {
        SetNull();
        return LogError("CTransaction::ReadFromDisk() : the transaction read for %s is another: the block file is damaged", prevout.hash.ToString().substr(0,20).c_str());
    }
    if (prevout.n >= vout.size())
    {
        SetNull();
        return false;
    }
    return true;
}

bool CTransaction::ReadFromDisk(CTxDB& txdb, COutPoint prevout)
{
    CTxIndex txindex;
    return ReadFromDisk(txdb, prevout, txindex);
}

bool CTransaction::ReadFromDisk(COutPoint prevout)
{
    CTxDB txdb("r");
    CTxIndex txindex;
    return ReadFromDisk(txdb, prevout, txindex);
}

bool CTransaction::IsStandard() const
{
    if (nVersion > CTransaction::CURRENT_VERSION)
        return false;

    // The relay limit is far under the 1 MB block limit: legacy signature hashing re-serialises the whole transaction
    // for every input, so verifying a transaction of thousands of inputs costs seconds of CPU (and a bad signature on
    // the last input makes all of it wasted)
    if (::GetSerializeSize(*this, SER_NETWORK, PROTOCOL_VERSION) >= MAX_STANDARD_TX_SIZE)
        return false;

    for (const CTxIn& txin : vin)
    {
        // Biggest 'standard' txin is a 3-signature 3-of-3 CHECKMULTISIG
        // pay-to-script-hash, which is 3 ~80-byte signatures, 3
        // ~65-byte public keys, plus a few script ops.
        if (txin.scriptSig.size() > 500)
            return false;
        if (!txin.scriptSig.IsPushOnly())
            return false;
    }
    unsigned int nDataOut = 0;
    for (const CTxOut& txout : vout)
    {
        if (!::IsStandard(txout.scriptPubKey))
            return false;
        // Only allow one OP_RETURN output per transaction
        if (txout.scriptPubKey.size() >= 1 && txout.scriptPubKey[0] == OP_RETURN)
            nDataOut++;
    }
    if (nDataOut > 1)
        return false;
    return true;
}

//
// Check transaction inputs, and make sure any
// pay-to-script-hash transactions are evaluating IsStandard scripts
//
// Why bother? To avoid denial-of-service attacks; an attacker
// can submit a standard HASH... OP_EQUAL transaction,
// which will get accepted into blocks. The redemption
// script can be anything; an attacker could use a very
// expensive-to-check-upon-redemption script like:
//   DUP CHECKSIG DROP ... repeated 100 times... OP_1
//
bool CTransaction::AreInputsStandard(const MapPrevTx& mapInputs) const
{
    if (IsCoinBase())
        return true; // Coinbases don't use vin normally

    for (unsigned int i = 0; i < vin.size(); i++)
    {
        const CTxOut& prev = GetOutputFor(vin[i], mapInputs);

        vector<vector<unsigned char> > vSolutions;
        txnouttype whichType;
        // get the scriptPubKey corresponding to this input:
        const CScript& prevScript = prev.scriptPubKey;
        if (!Solver(prevScript, whichType, vSolutions))
            return false;
        int nArgsExpected = ScriptSigArgsExpected(whichType, vSolutions);
        if (nArgsExpected < 0)
            return false;

        // Transactions with extra stuff in their scriptSigs are
        // non-standard. Note that this EvalScript() call will
        // be quick, because if there are any operations
        // beside "push data" in the scriptSig the
        // IsStandard() call returns false
        vector<vector<unsigned char> > stack;
        if (!EvalScript(stack, vin[i].scriptSig, *this, i, 0))
            return false;

        if (whichType == TX_SCRIPTHASH)
        {
            if (stack.empty())
                return false;
            CScript subscript(stack.back().begin(), stack.back().end());
            vector<vector<unsigned char> > vSolutions2;
            txnouttype whichType2;
            if (!Solver(subscript, whichType2, vSolutions2))
                return false;
            if (whichType2 == TX_SCRIPTHASH)
                return false;

            int tmpExpected;
            tmpExpected = ScriptSigArgsExpected(whichType2, vSolutions2);
            if (tmpExpected < 0)
                return false;
            nArgsExpected += tmpExpected;
        }

        if (stack.size() != static_cast<unsigned int>(nArgsExpected))
            return false;
    }

    return true;
}

unsigned int
CTransaction::GetLegacySigOpCount() const
{
    unsigned int nSigOps = 0;
    for (const CTxIn& txin : vin)
    {
        nSigOps += txin.scriptSig.GetSigOpCount(false);
    }
    for (const CTxOut& txout : vout)
    {
        nSigOps += txout.scriptPubKey.GetSigOpCount(false);
    }
    return nSigOps;
}


int CMerkleTx::SetMerkleBranch(const CBlock* pblock)
{
    if (fClient)
    {
        if (hashBlock == 0)
            return 0;
    }
    else
    {
        CBlock blockTmp;
        if (pblock == nullptr)
        {
            // Load the block this tx is in
            CTxIndex txindex;
            if (!CTxDB("r").ReadTxIndex(GetHash(), txindex))
                return 0;
            if (!blockTmp.ReadFromDisk(txindex.pos.nFile, txindex.pos.nBlockPos))
                return 0;
            pblock = &blockTmp;
        }

        // Update the tx's hashBlock
        hashBlock = pblock->GetHash();

        // Locate the transaction
        for (nIndex = 0; nIndex < static_cast<int>(pblock->vtx.size()); nIndex++)
            if (pblock->vtx[nIndex] == *(CTransaction*)this)
                break;
        if (nIndex == static_cast<int>(pblock->vtx.size()))
        {
            vMerkleBranch.clear();
            nIndex = -1;
            LogPrintf("ERROR: SetMerkleBranch() : couldn't find tx in block\n");
            return 0;
        }

        // Fill in merkle branch
        vMerkleBranch = pblock->GetMerkleBranch(nIndex);
    }

    // Is the tx in a block that's in the main chain
    auto mi = mapBlockIndex.find(hashBlock);
    if (mi == mapBlockIndex.end())
        return 0;
    CBlockIndex* pindex = (*mi).second;
    if (!pindex || !pindex->IsInMainChain())
        return 0;

    return pindexBest->nHeight - pindex->nHeight + 1;
}







bool CTransaction::CheckTransaction() const
{
    // Basic checks that don't depend on any context
    if (vin.empty())
        return DoS(10, LogError("CTransaction::CheckTransaction() : vin empty"));
    if (vout.empty())
        return DoS(10, LogError("CTransaction::CheckTransaction() : vout empty"));
    // Size limits
    if (::GetSerializeSize(*this, SER_NETWORK, PROTOCOL_VERSION) > MAX_BLOCK_SIZE)
        return DoS(100, LogError("CTransaction::CheckTransaction() : size limits failed"));

    // Check for negative or overflow output values
    int64 nValueOut = 0;
    for (const CTxOut& txout : vout)
    {
        if (txout.nValue < 0)
            return DoS(100, LogError("CTransaction::CheckTransaction() : txout.nValue negative"));
        if (txout.nValue > MAX_MONEY)
            return DoS(100, LogError("CTransaction::CheckTransaction() : txout.nValue too high"));
        nValueOut += txout.nValue;
        if (!MoneyRange(nValueOut))
            return DoS(100, LogError("CTransaction::CheckTransaction() : txout total out of range"));
    }

    // Check for duplicate inputs
    set<COutPoint> vInOutPoints;
    for (const CTxIn& txin : vin)
    {
        if (vInOutPoints.count(txin.prevout))
            return DoS(100, LogError("CTransaction::CheckTransaction() : duplicate inputs"));
        vInOutPoints.insert(txin.prevout);
    }

    if (IsCoinBase())
    {
        if (vin[0].scriptSig.size() < 2 || vin[0].scriptSig.size() > 100)
            return DoS(100, LogError("CTransaction::CheckTransaction() : coinbase script size"));
    }
    else
    {
        for (const CTxIn& txin : vin)
            if (txin.prevout.IsNull())
                return DoS(10, LogError("CTransaction::CheckTransaction() : prevout is null"));
    }

    return true;
}

// Record why a transaction was refused (when the caller asked) and pass the result through
static bool RejectTx(CTxAcceptCheck* pcheck, const char* strReason, bool fResult = false)
{
    if (pcheck && !fResult)
        pcheck->strReject = strReason;
    return fResult;
}

// the free-relay limiter (see accept): a free transaction is counted once its inputs and signatures have been checked, so that transactions
// that fail those checks (cheap to make, nothing paid) cannot use up the allowance of the ones that would pass
static CCriticalSection csFreeRelay;
static double dFreeRelayCount = 0;
static int64 nFreeRelayLast = 0;

// True if tx keeps within -limitancestorcount and -limitdescendantcount, both counted with the transaction itself. What a
// replacement evicts (setEvict) does not count. Both walks stop at their limit. The caller holds pool.cs.
static bool ChainWithinLimits(const CTxMemPool& pool, const CTransaction& tx, const std::set<uint256>& setEvict)
{
    const size_t nAncestorLimit = GetArg("-limitancestorcount", DEFAULT_ANCESTOR_LIMIT);
    const size_t nDescendantLimit = GetArg("-limitdescendantcount", DEFAULT_DESCENDANT_LIMIT);

    std::set<uint256> setAncestors;
    std::vector<const CTransaction*> vWork(1, &tx);
    while (!vWork.empty())
    {
        const CTransaction* ptx = vWork.back();
        vWork.pop_back();
        for (const CTxIn& txin : ptx->vin)
        {
            auto it = pool.mapTx.find(txin.prevout.hash);
            if (it == pool.mapTx.end() || !setAncestors.insert(it->first).second)
                continue;
            if (setAncestors.size() + 1 > nAncestorLimit)
                return false;
            vWork.push_back(&it->second);
        }
    }

    for (const uint256& hashAncestor : setAncestors)
    {
        std::set<uint256> setDescendants;
        std::vector<uint256> vNext(1, hashAncestor);
        while (!vNext.empty())
        {
            const uint256 h = vNext.back();
            vNext.pop_back();
            for (auto itSpend = pool.mapNextTx.lower_bound(COutPoint(h, 0)); itSpend != pool.mapNextTx.end() && itSpend->first.hash == h; ++itSpend)
            {
                const uint256 hashSpender = itSpend->second.ptx->GetHash();
                if (setEvict.count(hashSpender) || !setDescendants.insert(hashSpender).second)
                    continue;
                if (setDescendants.size() + 2 > nDescendantLimit)      // the ancestor itself, and tx
                    return false;
                vNext.push_back(hashSpender);
            }
        }
    }
    return true;
}

bool CTxMemPool::accept(CTxDB& txdb, CTransaction &tx, bool fCheckInputs,
                        bool* pfMissingInputs, CTxAcceptCheck* pcheck, bool fNoFeeChecks)
{
    if (pfMissingInputs)
        *pfMissingInputs = false;
    int64 nEntryFee = 0;

    if (!tx.CheckTransaction())
        return RejectTx(pcheck, "invalid-transaction", LogError("CTxMemPool::accept() : CheckTransaction failed"));

    // Coinbase is only valid in a block, not as a loose transaction
    if (tx.IsCoinBase())
        return RejectTx(pcheck, "coinbase", tx.DoS(100, LogError("CTxMemPool::accept() : coinbase as individual tx")));

    // To help v0.1.5 clients who would see it as a negative number
    if (static_cast<int64>(tx.nLockTime) > std::numeric_limits<int>::max())
        return RejectTx(pcheck, "locktime-too-far", LogError("CTxMemPool::accept() : not accepting nLockTime beyond 2038 yet"));

    // Rather not work on nonstandard transactions (unless -testnet; -acceptnonstdtxn=0 asks for the policy there too)
    const bool fRequireStandard = !GetBoolArg("-acceptnonstdtxn", fTestNet);
    if (fRequireStandard && !tx.IsStandard())
        return RejectTx(pcheck, "nonstandard", LogError("CTxMemPool::accept() : nonstandard transaction type"));

    // A transaction that cannot be in the next block yet (its lock time is ahead) would sit in the pool, and be
    // relayed, until it can
    if (fRequireStandard && !tx.IsFinal(nBestHeight + 1, GetAdjustedTime()))
        return RejectTx(pcheck, "non-final", LogError("CTxMemPool::accept() : non-final transaction"));

    // Do we already have it?
    uint256 hash = tx.GetHash();
    {
        LOCK(cs);
        if (mapTx.count(hash))
            return RejectTx(pcheck, "txn-already-in-mempool");
    }
    if (fCheckInputs)
        if (txdb.ContainsTx(hash))
            return RejectTx(pcheck, "txn-already-known");

    // Check for conflicts with in-memory transactions. A transaction that spends what another one in the pool spends is
    // refused, unless it is a replacement the rules below allow (BIP 125): the one in the pool said it can be replaced, and the
    // newcomer pays more and adds nothing unconfirmed.
    std::vector<uint256> vConflicts;
    std::set<uint256> setEvict;             // what a replacement would push out: the conflicts, and everything built on them
    std::set<COutPoint> setConflictInputs;  // what the conflicting transactions spend
    int64 nEvictedFees = 0;                 // what they paid, with any fee deltas (so it is compared with the newcomer's modified fee)
    {
        LOCK(cs);
        for (unsigned int i = 0; i < tx.vin.size(); i++)
        {
            auto itNext = mapNextTx.find(tx.vin[i].prevout);
            if (itNext == mapNextTx.end())
                continue;
            const uint256 hashConflict = itNext->second.ptx->GetHash();
            if (std::find(vConflicts.begin(), vConflicts.end(), hashConflict) == vConflicts.end())
                vConflicts.push_back(hashConflict);
        }
        if (!vConflicts.empty())
        {
            if (!GetBoolArg("-mempoolreplacement", false))   // off by default in this release: merchants first, then the network
                return RejectTx(pcheck, "txn-mempool-conflict");
            // The fee rules below need the inputs: without them (a transaction put back after a reorganisation, the wallet's own
            // resubmission, a client-mode node) a conflict is never a replacement, or the signalling transaction goes for nothing.
            if (!fCheckInputs)
                return RejectTx(pcheck, "txn-mempool-conflict");
            for (const uint256& hashConflict : vConflicts)
            {
                auto itTx = mapTx.find(hashConflict);
                auto itEntry = mapEntry.find(hashConflict);
                if (itTx == mapTx.end() || itEntry == mapEntry.end() || !itEntry->second.fFeeKnown)
                    return RejectTx(pcheck, "txn-mempool-conflict");    // its fee is not known, so what a replacement must pay is not either
                bool fSignals = false;
                for (const CTxIn& txin : itTx->second.vin)
                {
                    fSignals |= txin.nSequence < 0xfffffffe;
                    setConflictInputs.insert(txin.prevout);
                }
                if (!fSignals)
                    return RejectTx(pcheck, "txn-mempool-conflict");        // not replaceable: it did not ask to be
            }
            // What goes out if this comes in: the conflicting transactions and everything that spends them. The walk stops as
            // soon as it is past 100, since it runs before any signature is checked.
            std::vector<uint256> vWork(vConflicts.begin(), vConflicts.end());
            while (!vWork.empty())
            {
                const uint256 h = vWork.back();
                vWork.pop_back();
                if (!setEvict.insert(h).second)
                    continue;
                if (setEvict.size() > 100)
                    return RejectTx(pcheck, "too-many-replacements", LogError("CTxMemPool::accept() : a replacement would evict more than 100 transactions"));
                auto itTx = mapTx.find(h);
                auto itEntry = mapEntry.find(h);
                if (itTx == mapTx.end() || itEntry == mapEntry.end() || !itEntry->second.fFeeKnown)
                    return RejectTx(pcheck, "txn-mempool-conflict");
                double dUnusedPriority = 0;
                int64 nDelta = 0;
                ApplyDeltas(h, dUnusedPriority, nDelta);
                nEvictedFees += itEntry->second.nFee + nDelta;
                // its spenders: mapNextTx is ordered by (hash, n), so they sit together from (h, 0) on. One lookup, not one per
                // output, which a garbage conflict could otherwise make cost up to 100 times a transaction's output count
                for (auto itSpend = mapNextTx.lower_bound(COutPoint(h, 0)); itSpend != mapNextTx.end() && itSpend->first.hash == h; ++itSpend)
                    vWork.push_back(itSpend->second.ptx->GetHash());
            }
        }
    }

    if (fCheckInputs)
    {
        MapPrevTx mapInputs;
        map<uint256, CTxIndex> mapUnused;
        bool fInvalid = false;
        if (!tx.FetchInputs(txdb, mapUnused, false, false, mapInputs, fInvalid))
        {
            if (fInvalid)
                return RejectTx(pcheck, "bad-txns-inputs", LogError("CTxMemPool::accept() : FetchInputs found invalid tx %s", hash.ToString().substr(0,10).c_str()));
            if (pfMissingInputs)
                *pfMissingInputs = true;
            return RejectTx(pcheck, "missing-inputs");
        }

        // Check for non-standard pay-to-script-hash in inputs
        if (fRequireStandard && !tx.AreInputsStandard(mapInputs))
            return RejectTx(pcheck, "nonstandard-inputs", LogError("CTxMemPool::accept() : nonstandard transaction input"));

        // Signature operations: a block takes 20000 in all, so one transaction with more than a fifth of that is not
        // worth carrying. Each is a signature check, and a transaction made of them costs the node most when it is
        // refused at the end (the signature checks are the last thing done).
        if (fRequireStandard)
        {
            const unsigned int nSigOps = tx.GetLegacySigOpCount() + tx.GetP2SHSigOpCount(mapInputs);
            if (nSigOps > MAX_STANDARD_TX_SIGOPS)
                return RejectTx(pcheck, "too-many-sigops", LogError("CTxMemPool::accept() : too many signature operations (%u)", nSigOps));
        }

        // Note: if you modify this code to accept non-standard transactions, then
        // you should add code here to check that the transaction does a
        // reasonable number of ECDSA signature verifications.

        int64 nFees = tx.GetValueIn(mapInputs)-tx.GetValueOut();
        unsigned int nSize = ::GetSerializeSize(tx, SER_NETWORK, PROTOCOL_VERSION);
        nEntryFee = nFees;
        if (pcheck)
            pcheck->nFees = nFees;

        // A prioritisetransaction fee delta counts as extra fee here and when the block is assembled
        double dPriorityDelta = 0;
        int64 nFeeDelta = 0;
        ApplyDeltas(hash, dPriorityDelta, nFeeDelta);
        const int64 nModifiedFees = nFees + nFeeDelta;

        // Don't accept it if it can't get into a block (a transaction a reorganisation took out of a block already got into one)
        if (!fNoFeeChecks && nModifiedFees < tx.GetMinFee(1000, true, GetMinFee_mode::GMF_RELAY))
            return RejectTx(pcheck, "insufficient-fee", LogError("CTxMemPool::accept() : not enough fees"));

        if (!vConflicts.empty())
        {
            // it may not rest on what it replaces, nor on anything unconfirmed that the replaced did not already rest on
            {
                LOCK(cs);
                for (const CTxIn& txin : tx.vin)
                {
                    if (setEvict.count(txin.prevout.hash))
                        return RejectTx(pcheck, "replacement-spends-conflict");
                    if (mapTx.count(txin.prevout.hash) && !setConflictInputs.count(txin.prevout))
                        return RejectTx(pcheck, "replacement-adds-unconfirmed");
                }
            }
            // it pays more than all it throws out, and the relay fee for its own size on top, and at a higher rate than each of them
            if (nModifiedFees < nEvictedFees + MIN_RELAY_TX_FEE * (1 + (int64)nSize / 1000))
                return RejectTx(pcheck, "insufficient-fee-replacement", LogError("CTxMemPool::accept() : replacement pays %s, needs more than %s", FormatMoney(nModifiedFees).c_str(), FormatMoney(nEvictedFees).c_str()));
            {
                LOCK(cs);
                for (const uint256& hashConflict : vConflicts)
                {
                    auto itEntry = mapEntry.find(hashConflict);
                    if (itEntry == mapEntry.end())
                        continue;
                    double dUnusedPriority = 0;
                    int64 nDelta = 0;
                    ApplyDeltas(hashConflict, dUnusedPriority, nDelta);
                    if ((double)nModifiedFees * itEntry->second.nSize <= (double)(itEntry->second.nFee + nDelta) * nSize)
                        return RejectTx(pcheck, "replacement-feerate-too-low");
                }
            }
        }

        // With replacement on, how much may hang on one unconfirmed transaction is bounded, so that a replacement of it stays
        // possible: without this, enough cheap children push it past what a replacement may evict
        if (GetBoolArg("-mempoolreplacement", false))
        {
            LOCK(cs);
            if (!ChainWithinLimits(*this, tx, setEvict))
                return RejectTx(pcheck, "too-long-mempool-chain", LogError("CTxMemPool::accept() : %s makes too long a chain of unconfirmed transactions", hash.ToString().substr(0,10).c_str()));
        }

        // Continuously rate-limit free transactions
        // This mitigates 'penny-flooding' -- sending thousands of free transactions just to
        // be annoying or make other's transactions take longer to confirm.
        bool fChargeFree = false;       // charged below, once the transaction has passed the checks that cost CPU
        if (!fNoFeeChecks && nModifiedFees < MIN_RELAY_TX_FEE)
        {
            int64 nNow = GetTime();

            {
                LOCK(csFreeRelay);
                // Use an exponentially decaying ~10-minute window:
                dFreeRelayCount *= pow(1.0 - 1.0/600.0, static_cast<double>(nNow - nFreeRelayLast));
                nFreeRelayLast = nNow;
                // -limitfreerelay unit is thousand-bytes-per-minute
                // At default rate it would take over a month to fill 1GB
                if (dFreeRelayCount > GetArg("-limitfreerelay", 15)*10*1000 && !IsFromMe(tx))
                    return RejectTx(pcheck, "rate-limited", LogError("CTxMemPool::accept() : free transaction rejected by rate limiter"));
                LogDebug("Rate limit dFreeCount: %g => %g\n", dFreeRelayCount, dFreeRelayCount+nSize);
                fChargeFree = !(pcheck && pcheck->fTestOnly);
            }
        }

        // Check against previous transactions
        // This is done last to help prevent CPU exhaustion denial-of-service attacks.
        if (!tx.ConnectInputs(mapInputs, mapUnused, CDiskTxPos(1,1,1), pindexBest, false, false))
        {
            return RejectTx(pcheck, "bad-txns-inputs", LogError("CTxMemPool::accept() : ConnectInputs failed %s", hash.ToString().substr(0,10).c_str()));
        }

        // Relay policy, not consensus: only strict-DER, low-S signatures. Off by default for now: wallets before v4.9
        // emit a high S on about half of all inputs, so enforcing it before they have upgraded would strand their
        // payments (Bitcoin Core likewise shipped low-S signing well before it enforced low-S relay). A third party can otherwise re-encode a
        // valid signature and change the txid of a transaction in flight. (The checks above already verified the
        // signatures, so this pass mostly hits the signature cache.)
        // Always: no signature checked against the key 0x00, which anyone can sign for (see CheckPubKeyEncoding). Blocks still
        // accept it; this keeps such spends out of relay and out of the blocks this node mines.
        const bool fStandardSigs = GetBoolArg("-standardsigs", false);
        for (unsigned int i = 0; i < tx.vin.size(); i++)
        {
            const CTransaction& txPrev = mapInputs[tx.vin[i].prevout.hash].second;
            // (the consensus check above passed, so a failure here can only be the rule being checked)
            if (!VerifySignature(txPrev, tx, i, true, 0, SCRIPT_VERIFY_NO_INFINITY_KEY))
                return RejectTx(pcheck, "infinity-pubkey", LogError("CTxMemPool::accept() : %s checks a signature against the key 0x00", hash.ToString().substr(0,10).c_str()));
            if (fStandardSigs && !VerifySignature(txPrev, tx, i, true, 0, SCRIPT_VERIFY_DERSIG | SCRIPT_VERIFY_LOW_S))
                return RejectTx(pcheck, "non-canonical-signature", LogError("CTxMemPool::accept() : non-canonical signature (not strict DER or S too high) in %s", hash.ToString().substr(0,10).c_str()));
        }
        if (fChargeFree)
        {
            LOCK(csFreeRelay);
            dFreeRelayCount += nSize;
        }
    }

    // A dry run stops here: the transaction passed every check (and it would not be the one the size limit throws out)
    if (pcheck && pcheck->fTestOnly)
    {
        if (WouldBeDropped(nEntryFee, ::GetSerializeSize(tx, SER_NETWORK, PROTOCOL_VERSION), setEvict.empty() ? nullptr : &setEvict))
            return RejectTx(pcheck, "mempool-full", LogError("CTxMemPool::accept() : mempool full, %s would have the lowest fee rate", hash.ToString().substr(0,10).c_str()));
        return true;
    }

    // Store transaction in memory
    {
        LOCK(cs);
        // A replacement that the size limit would throw out at once must not take its conflicts with it: ask before removing them
        if (!setEvict.empty() && WouldBeDropped(nEntryFee, ::GetSerializeSize(tx, SER_NETWORK, PROTOCOL_VERSION), &setEvict))
            return RejectTx(pcheck, "mempool-full", LogError("CTxMemPool::accept() : mempool full, replacement %s would have the lowest fee rate", hash.ToString().substr(0,10).c_str()));
        for (const uint256& hashConflict : vConflicts)
        {
            LogPrintf("CTxMemPool::accept() : %s replaces %s (and what is built on it)\n", hash.ToString().substr(0,10).c_str(), hashConflict.ToString().substr(0,10).c_str());
            RemoveRecursive(hashConflict);
        }
        addUnchecked(hash, tx);
        PoolEntry entry = { nEntryFee, ::GetSerializeSize(tx, SER_NETWORK, PROTOCOL_VERSION), GetTime(), fCheckInputs, nBestHeight };
        SetEntry(hash, entry);
        Trim();
        if (!mapTx.count(hash))
            return RejectTx(pcheck, "mempool-full", LogError("CTxMemPool::accept() : mempool full, %s had the lowest fee rate", hash.ToString().substr(0,10).c_str()));
    }

    if (!setEvict.empty())
        ReplacedInWallets(setEvict);

    ///// are we sure this is ok when loading transactions or restoring block txes

    LogPrintf("CTxMemPool::accept() : accepted %s (poolsz %u)\n",
           hash.ToString().substr(0,10).c_str(),
           (unsigned)mapTx.size());
    ZMQNotifyTransaction(tx);
    return true;
}

bool CTransaction::AcceptToMemoryPool(CTxDB& txdb, bool fCheckInputs, bool* pfMissingInputs, CTxAcceptCheck* pcheck, bool fNoFeeChecks)
{
    return mempool.accept(txdb, *this, fCheckInputs, pfMissingInputs, pcheck, fNoFeeChecks);
}

// The key of an entry in setEvictable
static std::pair<double, uint256> EvictionKey(const uint256& hash, const CTxMemPool::PoolEntry& entry)
{
    return std::make_pair((double)entry.nFee / std::max(1u, entry.nSize), hash);
}

bool CTxMemPool::addUnchecked(const uint256& hash, CTransaction &tx)
{
    // Add to memory pool without checking anything.  Don't call this directly,
    // call CTxMemPool::accept to properly check the transaction first.
    {
        mapTx[hash] = tx;
        for (unsigned int i = 0; i < tx.vin.size(); i++)
            mapNextTx[tx.vin[i].prevout] = CInPoint(&mapTx[hash], i);
        nTransactionsUpdated++;
    }
    return true;
}


bool CTxMemPool::remove(CTransaction &tx)
{
    // Remove transaction from memory pool
    {
        LOCK(cs);
        uint256 hash = tx.GetHash();
        if (mapTx.count(hash))
        {
            // the caller may hand in the pool's own copy, which goes with the erase below
            std::vector<uint256> vParents;
            for (const CTxIn& txin : tx.vin)
            {
                mapNextTx.erase(txin.prevout);
                vParents.push_back(txin.prevout.hash);
            }
            mapTx.erase(hash);
            mapDeltas.erase(hash);
            auto itEntry = mapEntry.find(hash);
            if (itEntry != mapEntry.end())
            {
                nPoolBytes -= std::min<size_t>(nPoolBytes, itEntry->second.nSize);
                setEvictable.erase(EvictionKey(hash, itEntry->second));
                mapEntry.erase(itEntry);
            }
            for (const uint256& hashParent : vParents)
                UpdateEvictable(hashParent);            // it may have no child left
            nTransactionsUpdated++;
        }
    }
    return true;
}

void CTxMemPool::RemoveRecursive(const uint256& hash)
{
    LOCK(cs);
    std::vector<uint256> vWork(1, hash);
    while (!vWork.empty())
    {
        const uint256 h = vWork.back();
        vWork.pop_back();
        auto it = mapTx.find(h);
        if (it == mapTx.end())
            continue;
        for (unsigned int n = 0; n < it->second.vout.size(); n++)
        {
            auto itSpend = mapNextTx.find(COutPoint(h, n));
            if (itSpend != mapNextTx.end())
                vWork.push_back(itSpend->second.ptx->GetHash());
        }
        CTransaction tx = it->second;
        remove(tx);
    }
}

// The pool transactions that spend a coin tx spends, other than tx itself: tx is in a block, so they can never confirm. They go, and what is built
// on them (it would never be mined either, and was announced to peers and counted against the pool until it expired).
void CTxMemPool::RemoveConflicts(const CTransaction& tx)
{
    LOCK(cs);
    const uint256 hashTx = tx.GetHash();
    for (const CTxIn& txin : tx.vin)
    {
        auto it = mapNextTx.find(txin.prevout);
        if (it == mapNextTx.end())
            continue;
        const uint256 hashConflict = it->second.ptx->GetHash();       // (a copy: the entry goes with the transaction)
        if (hashConflict != hashTx)
            RemoveRecursive(hashConflict);
    }
}

// -maxmempoolkb in bytes, clamped so that absurd values cannot overflow the multiplication
static size_t MaxMempoolBytes()
{
    return (size_t)std::min<int64>(std::max<int64>(1, GetArg("-maxmempoolkb", 100000)), 100000000) * 1000;
}

// Trim() may drop an entry that nothing in the pool spends from (taking a parent out would take its children, which may pay
// more), and whose fee is known (one put back after a reorganisation was not computed, and is not the cheapest just because
// it reads 0)
void CTxMemPool::UpdateEvictable(const uint256& hash)
{
    auto itEntry = mapEntry.find(hash);
    if (itEntry == mapEntry.end())
        return;
    auto itSpender = mapNextTx.lower_bound(COutPoint(hash, 0));
    const bool fHasChild = itSpender != mapNextTx.end() && itSpender->first.hash == hash;
    if (itEntry->second.fFeeKnown && !fHasChild && mapTx.count(hash))
        setEvictable.insert(EvictionKey(hash, itEntry->second));
    else
        setEvictable.erase(EvictionKey(hash, itEntry->second));
}

void CTxMemPool::SetEntry(const uint256& hash, const PoolEntry& entry)
{
    auto itOld = mapEntry.find(hash);
    if (itOld != mapEntry.end())
    {
        setEvictable.erase(EvictionKey(hash, itOld->second));
        nPoolBytes -= std::min<size_t>(nPoolBytes, itOld->second.nSize);
    }
    mapEntry[hash] = entry;
    nPoolBytes += entry.nSize;
    UpdateEvictable(hash);
    auto itTx = mapTx.find(hash);
    if (itTx != mapTx.end())
        for (const CTxIn& txin : itTx->second.vin)
            UpdateEvictable(txin.prevout.hash);        // a parent has a child now
}

void CTxMemPool::Clear()
{
    LOCK(cs);
    mapTx.clear();
    mapNextTx.clear();
    mapDeltas.clear();
    mapEntry.clear();
    setEvictable.clear();
    nPoolBytes = 0;
    nTransactionsUpdated++;
}

CFeeEstimator feeEstimator;

CFeeEstimator::CFeeEstimator()
{
    double bound = (double)MIN_RELAY_TX_FEE;
    for (int i = 0; i < NBUCKETS; i++, bound *= 1.5)
        vBound[i] = bound;
    Clear();
}

void CFeeEstimator::Clear()
{
    memset(mConfirmed, 0, sizeof(mConfirmed));
    memset(vTotal, 0, sizeof(vTotal));
}

int CFeeEstimator::Bucket(double nFeeRate) const
{
    int b = 0;
    while (b + 1 < NBUCKETS && nFeeRate >= vBound[b + 1])
        b++;
    return b;
}

void CFeeEstimator::Decay()
{
    for (int i = 0; i < NBUCKETS; i++)
    {
        vTotal[i] *= DECAY;
        for (int n = 0; n <= MAX_TARGET; n++)
            mConfirmed[n][i] *= DECAY;
    }
}

void CFeeEstimator::Record(int nBlocks, double nFeeRate)
{
    if (nBlocks < 1 || nFeeRate < (double)MIN_RELAY_TX_FEE)
        return;
    const int b = Bucket(nFeeRate);
    vTotal[b] += 1;
    for (int n = std::min(nBlocks, MAX_TARGET + 1); n <= MAX_TARGET; n++)
        mConfirmed[n][b] += 1;
}

double CFeeEstimator::Estimate(int nTarget) const
{
    if (nTarget < 1 || nTarget > MAX_TARGET)
        return -1;
    // From the highest fee rate down, take in one bucket at a time: all the transactions paying at least this much. The answer is
    // the lowest bound that still gives the success rate, found when going lower stops doing so.
    double dTotal = 0, dConfirmed = 0, dAnswer = -1;
    for (int b = NBUCKETS - 1; b >= 0; b--)
    {
        dTotal += vTotal[b];
        dConfirmed += mConfirmed[nTarget][b];
        if (dTotal < MIN_SAMPLES || vTotal[b] <= 0)       // too few to say, or nothing seen at this rate: the answer moves only where there is data
            continue;
        if (dConfirmed / dTotal >= MIN_SUCCESS)
            dAnswer = vBound[b];
        else
            break;
    }
    return dAnswer;
}

unsigned int CTxMemPool::Trim()
{
    LOCK(cs);
    unsigned int nDropped = 0;

    static int64 nLastExpiryCheck = 0;
    const int64 now = GetTime();
    const int64 nExpirySeconds = std::max<int64>(1, GetArg("-mempoolexpiry", 72)) * 60 * 60;
    if (now - nLastExpiryCheck >= 60)
    {
        nLastExpiryCheck = now;
        std::vector<uint256> vOld;
        for (const auto& item : mapEntry)
            if (now - item.second.nTime > nExpirySeconds)
                vOld.push_back(item.first);
        for (const uint256& hash : vOld)
        {
            LogPrintf("CTxMemPool::Trim() : %s expired\n", hash.ToString().substr(0,10).c_str());
            const size_t nBefore = mapTx.size();
            RemoveRecursive(hash);
            nDropped += (unsigned int)(nBefore - mapTx.size());
        }
    }

    // setEvictable is current after every removal, so a parent that has just lost its last child is in it
    const size_t nMaxBytes = MaxMempoolBytes();
    while (nPoolBytes > nMaxBytes && !setEvictable.empty())
    {
        const std::pair<double, uint256> candidate = *setEvictable.begin();
        LogPrintf("CTxMemPool::Trim() : pool is %u bytes, over the limit of %u: dropping %s (%.1f sat/byte)\n",
                  (unsigned int)nPoolBytes, (unsigned int)nMaxBytes, candidate.second.ToString().substr(0,10).c_str(), candidate.first);
        RemoveRecursive(candidate.second);
        nDropped++;
        // remove() takes every entry it drops out of setEvictable. If one were ever left behind (the pool's maps changed
        // without SetEntry), this loop would take it again forever, under cs_main: drop it from the set and go on.
        if (setEvictable.erase(candidate))
            LogPrintf("CTxMemPool::Trim() : %s was left in the eviction set\n", candidate.second.ToString().substr(0,10).c_str());
    }
    return nDropped;
}

bool CTxMemPool::WouldBeDropped(int64 nFee, unsigned int nSize, const std::set<uint256>* pEvicted)
{
    LOCK(cs);
    // a replacement frees the room of what it replaces, and those are not among the entries that could be dropped for it
    size_t nFreed = 0;
    if (pEvicted)
        for (const uint256& h : *pEvicted)
        {
            auto itEntry = mapEntry.find(h);
            if (itEntry != mapEntry.end())
                nFreed += std::min<size_t>(nPoolBytes, itEntry->second.nSize);
        }
    if (nPoolBytes - std::min(nPoolBytes, nFreed) + nSize <= MaxMempoolBytes() || mapEntry.empty())
        return false;
    const double dRate = (double)nFee / std::max(1u, nSize);
    if (!pEvicted)
    {
        // strictly lower than every candidate: it goes first
        return !setEvictable.empty() && dRate < setEvictable.begin()->first;
    }
    // A replacement: walk Trim's order (lowest fee rate first) and see whether enough room is made before it comes up itself.
    // Asking only whether it is the first to go missed a large replacement over a small conflict, which Trim dropped after one
    // cheaper entry, with its conflicts already gone. It is held to more than a newcomer, as it has already cost the pool what it
    // replaced: a tie counts as dropped (the real thing breaks ties by hash), and so does running out of candidates.
    int64 nNeed = (int64)(nPoolBytes - std::min(nPoolBytes, nFreed) + nSize) - (int64)MaxMempoolBytes();
    for (const auto& candidate : setEvictable)
    {
        if (pEvicted->count(candidate.second))
            continue;
        if (dRate <= candidate.first)
            return true;
        auto itEntry = mapEntry.find(candidate.second);
        if (itEntry != mapEntry.end())
            nNeed -= itEntry->second.nSize;
        if (nNeed <= 0)
            return false;
    }
    return true;
}

void CTxMemPool::PrioritiseTransaction(const uint256& hash, double dPriorityDelta, int64 nFeeDelta)
{
    LOCK(cs);
    std::pair<double, int64>& deltas = mapDeltas[hash];
    deltas.first += dPriorityDelta;
    deltas.second += nFeeDelta;
    if (deltas.first == 0 && deltas.second == 0)
        mapDeltas.erase(hash);
    nTransactionsUpdated++;     // a cached block template no longer reflects the order
    LogPrintf("PrioritiseTransaction: %s priority += %f, fee += %" PRI64d "\n", hash.ToString().c_str(), dPriorityDelta, nFeeDelta);
}

void CTxMemPool::ApplyDeltas(const uint256& hash, double& dPriorityDelta, int64& nFeeDelta) const
{
    LOCK(cs);
    auto it = mapDeltas.find(hash);
    if (it == mapDeltas.end())
        return;
    dPriorityDelta += it->second.first;
    nFeeDelta += it->second.second;
}

void CTxMemPool::queryHashes(std::vector<uint256>& vtxid)
{
    vtxid.clear();

    LOCK(cs);
    vtxid.reserve(mapTx.size());
    for (const auto& entry : mapTx)
        vtxid.push_back(entry.first);
}




int CMerkleTx::GetDepthInMainChain(CBlockIndex* &pindexRet) const
{
    if (hashBlock == 0 || nIndex == -1)
        return 0;

    // Find the block it claims to be in
    auto mi = mapBlockIndex.find(hashBlock);
    if (mi == mapBlockIndex.end())
        return 0;
    CBlockIndex* pindex = (*mi).second;
    if (!pindex || !pindex->IsInMainChain())
        return 0;

    // Make sure the merkle branch connects to this block
    if (!fMerkleVerified)
    {
        if (CBlock::CheckMerkleBranch(GetHash(), vMerkleBranch, nIndex) != pindex->hashMerkleRoot)
            return 0;
        fMerkleVerified = true;
    }

    pindexRet = pindex;
    return pindexBest->nHeight - pindex->nHeight + 1;
}


int CMerkleTx::GetBlocksToMaturity() const
{
    if (!IsCoinBase())
        return 0;
    return max(0, (COINBASE_MATURITY+20) - GetDepthInMainChain());
}


bool CMerkleTx::AcceptToMemoryPool(CTxDB& txdb, bool fCheckInputs)
{
    if (fClient)
    {
        if (!IsInMainChain() && !ClientConnectInputs())
            return false;
        return CTransaction::AcceptToMemoryPool(txdb, false);
    }
    else
    {
        return CTransaction::AcceptToMemoryPool(txdb, fCheckInputs);
    }
}

bool CMerkleTx::AcceptToMemoryPool()
{
    CTxDB txdb("r");
    return AcceptToMemoryPool(txdb);
}



bool CWalletTx::AcceptWalletTransaction(CTxDB& txdb, bool fCheckInputs)
{
    // Called with fCheckInputs false only (ReacceptWalletTransactions). With input checks a replacement could run here, and
    // ReplacedInWallets takes cs_wallet: that inside mempool.cs is the reverse of AbandonTransaction's order. Keep it false, or
    // drop this lock first.
    {
        LOCK(mempool.cs);
        // Add previous supporting transactions first
        for (CMerkleTx& tx : vtxPrev)
        {
            if (!tx.IsCoinBase())
            {
                uint256 hash = tx.GetHash();
                if (!mempool.exists(hash) && !txdb.ContainsTx(hash))
                    tx.AcceptToMemoryPool(txdb, fCheckInputs);
            }
        }
        return AcceptToMemoryPool(txdb, fCheckInputs);
    }
    return false;
}

bool CWalletTx::AcceptWalletTransaction()
{
    CTxDB txdb("r");
    return AcceptWalletTransaction(txdb);
}

int CTxIndex::GetDepthInMainChain() const
{
    // Read block header
    CBlock block;
    if (!block.ReadFromDisk(pos.nFile, pos.nBlockPos, false))
        return 0;
    // Find the block in the index
    auto mi = mapBlockIndex.find(block.GetHash());
    if (mi == mapBlockIndex.end())
        return 0;
    CBlockIndex* pindex = (*mi).second;
    if (!pindex || !pindex->IsInMainChain())
        return 0;
    return 1 + nBestHeight - pindex->nHeight;
}

// Return transaction in tx, and if it was found inside a block, its hash is placed in hashBlock
bool GetTransaction(const uint256 &hash, CTransaction &tx, uint256 &hashBlock)
{
    {
        LOCK(cs_main);
        {
            LOCK(mempool.cs);
            if (mempool.exists(hash))
            {
                tx = mempool.lookup(hash);
                return true;
            }
        }
        CTxDB txdb("r");
        CTxIndex txindex;
        if (tx.ReadFromDisk(txdb, COutPoint(hash, 0), txindex))
        {
            CBlock block;
            if (block.ReadFromDisk(txindex.pos.nFile, txindex.pos.nBlockPos, false))
                hashBlock = block.GetHash();
            return true;
        }
    }
    return false;
}








//////////////////////////////////////////////////////////////////////////////
//
// CBlock and CBlockIndex
//

bool CBlock::ReadFromDisk(const CBlockIndex* pindex, bool fReadTransactions, bool fCheckPoW)
{
    if (!fReadTransactions)
    {
        // pindex->GetBlockHeader() does not carry the AuxPoW proof (CBlockIndex
        // keeps only the on-disk file position, not the CAuxPow object), so for
        // a merged-mined block that shortcut would produce a header with the
        // AuxPoW version bit set and no proof attached -- undefined behaviour
        // once serialized (see CBlock::SerializationOp). Go to disk for those.
        if (IsAuxPowVersion(pindex->nVersion))
        {
            if (!ReadFromDisk(pindex->nFile, pindex->nBlockPos, false, fCheckPoW))
                return false;
            // one hash: with the proof-of-work check skipped (getheaders), this is what keeps a damaged block file from being served
            if (GetHash() != pindex->GetBlockHash())
                return LogError("CBlock::ReadFromDisk() : GetHash() doesn't match index");
            return true;
        }
        *this = pindex->GetBlockHeader();
        return true;
    }
    if (!ReadFromDisk(pindex->nFile, pindex->nBlockPos, fReadTransactions, fCheckPoW))
        return false;
    if (GetHash() != pindex->GetBlockHash())
        return LogError("CBlock::ReadFromDisk() : GetHash() doesn't match index");
    // the hash covers the header alone: the transactions are tied to it by the merkle root
    if (fReadTransactions && BuildMerkleTree() != hashMerkleRoot)
        return LogError("CBlock::ReadFromDisk() : the transactions of block %s do not match its merkle root: the block file is damaged", pindex->GetBlockHash().ToString().substr(0,20).c_str());
    return true;
}

uint256 static GetOrphanRoot(std::shared_ptr<const CBlock> pblock)
{
    // Work back to the first block in the orphan chain
    while (mapOrphanBlocks.count(pblock->hashPrevBlock))
        pblock = mapOrphanBlocks[pblock->hashPrevBlock];
    return pblock->GetHash();
}

static unsigned int OrphanBlockSize(const CBlock& block)
{
    return ::GetSerializeSize(block, SER_NETWORK, PROTOCOL_VERSION);
}

void AddOrphanBlock(const std::shared_ptr<CBlock>& pblock)
{
    if (!mapOrphanBlocks.insert({pblock->GetHash(), pblock}).second)
        return;
    mapOrphanBlocksByPrev.insert({pblock->hashPrevBlock, pblock});
    nOrphanBlockBytes += OrphanBlockSize(*pblock);
}

uint64 GetOrphanBlockBytes()
{
    return nOrphanBlockBytes;
}

// Remove and return every orphan that was waiting for hashPrev (its parent has now arrived).
std::vector<std::shared_ptr<CBlock> > TakeOrphanBlocksByPrev(const uint256& hashPrev)
{
    std::vector<std::shared_ptr<CBlock> > vTaken;
    auto range = mapOrphanBlocksByPrev.equal_range(hashPrev);
    for (auto mi = range.first; mi != range.second; ++mi)
    {
        if (mapOrphanBlocks.erase(mi->second->GetHash()))
            nOrphanBlockBytes -= OrphanBlockSize(*mi->second);
        vTaken.push_back(mi->second);
    }
    mapOrphanBlocksByPrev.erase(range.first, range.second);
    return vTaken;
}

// Keep the orphan-block pool bounded by evicting random orphans until both limits hold.
//
// An orphan arrives before its parent is known, so its proof of work can only be compared with the
// network minimum, not with the difficulty that is actually required at its height. ProcessBlock's
// extra check against the last checkpoint does not narrow that when the only checkpoint is the
// genesis block. Without a cap, a peer could therefore fill the node's memory with blocks that only
// meet the minimum difficulty.
unsigned int LimitOrphanBlocks(unsigned int nMaxBlocks, unsigned int nMaxBytes)
{
    unsigned int nEvicted = 0;
    while (!mapOrphanBlocks.empty() && (mapOrphanBlocks.size() > nMaxBlocks || nOrphanBlockBytes > nMaxBytes))
    {
        // Evict a random orphan
        auto it = mapOrphanBlocks.lower_bound(GetRandHash());
        if (it == mapOrphanBlocks.end())
            it = mapOrphanBlocks.begin();
        std::shared_ptr<CBlock> pblock = it->second;
        auto range = mapOrphanBlocksByPrev.equal_range(pblock->hashPrevBlock);
        for (auto mi = range.first; mi != range.second; ++mi)
        {
            if (mi->second == pblock)
            {
                mapOrphanBlocksByPrev.erase(mi);
                break;
            }
        }
        nOrphanBlockBytes -= OrphanBlockSize(*pblock);
        mapOrphanBlocks.erase(it);
        nEvicted++;
    }
    return nEvicted;
}


int static generateMTRandom(unsigned int s, int range)
{
    // Use mt19937 directly with modulo instead of uniform_int_distribution,
    // because uniform_int_distribution is NOT portable across stdlib implementations
    // (libstdc++ and libc++ produce different results for the same seed).
    std::mt19937 gen(s);
    return 1 + (gen() % range);
}


int64 GetBlockValue(int nHeight, int64 nFees, uint256 prevHash)
{
        int64 nSubsidy = FLAT_BLOCK_REWARD;
         
        std::string cseed_str = prevHash.ToString().substr(7,7);
        const char* cseed = cseed_str.c_str();
        long seed = hex2long(cseed);
        int rand = generateMTRandom(seed, 999999);
        int rand1 = 0;
        int rand2 = 0;
        int rand3 = 0;
        int rand4 = 0;
        int rand5 = 0;
       
        if(nHeight < 100000)    
        {
                nSubsidy = (1 + rand) * COIN;
        }
        else if(nHeight < 200000)      
        {
                cseed_str = prevHash.ToString().substr(7,7);
                cseed = cseed_str.c_str();
                seed = hex2long(cseed);
                rand1 = generateMTRandom(seed, 499999);
                nSubsidy = (1 + rand1) * COIN;
        }
        else if(nHeight < 300000)      
        {
                cseed_str = prevHash.ToString().substr(6,7);
                cseed = cseed_str.c_str();
                seed = hex2long(cseed);
                rand2 = generateMTRandom(seed, 249999);
                nSubsidy = (1 + rand2) * COIN;
        }
        else if(nHeight < 400000)      
        {
                cseed_str = prevHash.ToString().substr(7,7);
                cseed = cseed_str.c_str();
                seed = hex2long(cseed);
                rand3 = generateMTRandom(seed, 124999);
                nSubsidy = (1 + rand3) * COIN;
        }
        else if(nHeight < 500000)      
        {
                cseed_str = prevHash.ToString().substr(7,7);
                cseed = cseed_str.c_str();
                seed = hex2long(cseed);
                rand4 = generateMTRandom(seed, 62499);
                nSubsidy = (1 + rand4) * COIN;
        }
        else if(nHeight < 600000)      
        {
                cseed_str = prevHash.ToString().substr(6,7);
                cseed = cseed_str.c_str();
                seed = hex2long(cseed);
                rand5 = generateMTRandom(seed, 31249);
                nSubsidy = (1 + rand5) * COIN;
        }
 
    return nSubsidy + nFees;
}



static constexpr int64 nTargetTimespan = 4 * 60 * 60; // CorgiCoin: every 4 hours
static constexpr int64 nTargetSpacing = 60; // CorgiCoin: 1 minutes
static constexpr int64 nInterval = nTargetTimespan / nTargetSpacing;

int GetLwmaForkHeight()
{
    return fTestNet ? LWMA_FORK_HEIGHT_TESTNET : LWMA_FORK_HEIGHT_MAINNET;
}

// LWMA-1 (Zawy) per-block retarget: next target is the average target of
// the last N blocks scaled by the linearly-weighted average of their
// solvetimes. Consensus-critical from GetLwmaForkHeight() onward — the
// exact integer operation order below must not change.
// See doc/lwma-retarget-spec.md.
unsigned int CalculateNextWorkRequiredLWMA(const CBlockIndex* pindexLast)
{
    constexpr int64 N = LWMA_WINDOW;
    constexpr int64 T = nTargetSpacing;
    constexpr int64 k = N * (N + 1) / 2 * T;

    if (pindexLast == nullptr || pindexLast->nHeight < N)
        return bnProofOfWorkLimit.GetCompact();

    // Walk back to collect the window's N+1 headers, oldest first
    std::vector<const CBlockIndex*> window(N + 1);
    const CBlockIndex* pindex = pindexLast;
    for (int64 i = N; i >= 0; i--)
    {
        window[i] = pindex;
        pindex = pindex->pprev;
    }

    int64 nSumWeightedSolvetime = 0;
    CBigNum bnSumTarget = 0;
    int64 nPrevTime = window[0]->GetBlockTime();
    for (int64 i = 1; i <= N; i++)
    {
        // Monotonic view of timestamps, solvetime capped at 6*T, so a
        // single dishonest timestamp has bounded influence either way
        int64 nThisTime = std::max(window[i]->GetBlockTime(), nPrevTime + 1);
        int64 nSolvetime = std::min(nThisTime - nPrevTime, 6 * T);
        nPrevTime = nThisTime;

        nSumWeightedSolvetime += nSolvetime * i; // newest block gets weight N

        CBigNum bnTarget;
        bnTarget.SetCompact(window[i]->nBits);
        bnSumTarget += bnTarget;
    }

    // next = (sumTarget / N) * sumWeightedSolvetime / k, multiplied first:
    // CBigNum is arbitrary precision, so defer division to keep precision
    CBigNum bnNew = bnSumTarget;
    bnNew *= nSumWeightedSolvetime;
    bnNew /= (N * k);

    if (bnNew > bnProofOfWorkLimit)
        bnNew = bnProofOfWorkLimit;
    return bnNew.GetCompact();
}

//
// minimum amount of work that could possibly be required nTime after
// minimum work required was nBase
//
unsigned int ComputeMinWork(unsigned int nBase, int64 nTime)
{
    // Testnet has min-difficulty blocks
    // after nTargetSpacing*2 time between blocks:
    if (fTestNet && nTime > nTargetSpacing*2)
        return bnProofOfWorkLimit.GetCompact();

    CBigNum bnResult;
    bnResult.SetCompact(nBase);
    while (nTime > 0 && bnResult < bnProofOfWorkLimit)
    {
        // Maximum 400% adjustment...
        bnResult *= 4;
        // ... in best-case exactly 4-times-normal target time. That was written for the 4-hour retarget (4 times per 16
        // hours). LWMA eases every block, and the easing compounds: if blocks take s = W*T each, the target grows by a
        // factor e^x per window of N blocks where (1-e^-x)/x = 1/W (about 4.9 for W=2, 17 for W=3, 330 at the cap of
        // W=6). Per unit of time the fastest is around W=4 to 6, about 1.8e-4 per second: 4 times in 2 hours. A step of
        // 2 hours is a little above that. With the old 16 hours a node banned the honest peers relaying the honest chain
        // after a hashrate crash, because the real target had fallen faster than this allowed.
        nTime -= 2 * 60 * 60;
    }
    if (bnResult > bnProofOfWorkLimit)
        bnResult = bnProofOfWorkLimit;
    return bnResult.GetCompact();
}

unsigned int GetNextWorkRequiredForHeader(const CBlockIndex* pindexLast, const CBlock* pblock);
static bool fQuietRetarget = false;
unsigned int static GetNextWorkRequired(const CBlockIndex* pindexLast, const CBlock *pblock)
{
    unsigned int nProofOfWorkLimit = bnProofOfWorkLimit.GetCompact();

    // Genesis block
    if (pindexLast == nullptr)
        return nProofOfWorkLimit;

    // Regtest never retargets: every block is minimum difficulty, so tests
    // can mine on demand. (LWMA is covered by difficulty_tests instead.)
    if (fRegTest)
        return nProofOfWorkLimit;

    // v4.3 hard fork: per-block LWMA retarget. Takes precedence over the
    // testnet min-difficulty escape — post-fork difficulty decays on its
    // own (doc/lwma-retarget-spec.md)
    if (pindexLast->nHeight + 1 >= GetLwmaForkHeight())
        return CalculateNextWorkRequiredLWMA(pindexLast);

    // Only change once per interval
    if ((pindexLast->nHeight+1) % nInterval != 0)
    {
        // Special difficulty rule for testnet:
        if (fTestNet)
        {
            // If the new block's timestamp is more than 2*nTargetSpacing minutes
            // then allow mining of a min-difficulty block.
            if (pblock->nTime > pindexLast->nTime + nTargetSpacing*2)
                return nProofOfWorkLimit;
            else
            {
                // Return the last non-special-min-difficulty-rules-block
                const CBlockIndex* pindex = pindexLast;
                while (pindex->pprev && pindex->nHeight % nInterval != 0 && pindex->nBits == nProofOfWorkLimit)
                    pindex = pindex->pprev;
                return pindex->nBits;
            }
        }

        return pindexLast->nBits;
    }

    int blockstogoback = nInterval-1;
    if ((pindexLast->nHeight+1) != nInterval)
        blockstogoback = nInterval;

    // Go back by what we want to be 14 days worth of blocks
    const CBlockIndex* pindexFirst = pindexLast;
    for (int i = 0; pindexFirst && i < blockstogoback; i++)
        pindexFirst = pindexFirst->pprev;
    assert(pindexFirst);

    // Limit adjustment step
    int64 nActualTimespan = pindexLast->GetBlockTime() - pindexFirst->GetBlockTime();
    if (!fQuietRetarget) LogPrintf("  nActualTimespan = %" PRI64d "  before bounds\n", nActualTimespan);

	if(pindexLast->nHeight+1 > 10000)	
	{
		if (nActualTimespan < nTargetTimespan/4)
			nActualTimespan = nTargetTimespan/4;
		if (nActualTimespan > nTargetTimespan*4)
			nActualTimespan = nTargetTimespan*4;
	}
	else if(pindexLast->nHeight+1 > 5000)
	{
		if (nActualTimespan < nTargetTimespan/8)
			nActualTimespan = nTargetTimespan/8;
		if (nActualTimespan > nTargetTimespan*4)
			nActualTimespan = nTargetTimespan*4;
	}
	else 
	{
		if (nActualTimespan < nTargetTimespan/16)
			nActualTimespan = nTargetTimespan/16;
		if (nActualTimespan > nTargetTimespan*4)
			nActualTimespan = nTargetTimespan*4;
	}

    // Retarget
    CBigNum bnNew;
    bnNew.SetCompact(pindexLast->nBits);
    bnNew *= nActualTimespan;
    bnNew /= nTargetTimespan;

    if (bnNew > bnProofOfWorkLimit)
        bnNew = bnProofOfWorkLimit;

    /// debug print (not for a header being checked: headers-first sync checks thousands of them, and each would write four lines)
    if (!fQuietRetarget)
    {
        LogPrintf("GetNextWorkRequired RETARGET\n");
        LogPrintf("nTargetTimespan = %" PRI64d "    nActualTimespan = %" PRI64d "\n", nTargetTimespan, nActualTimespan);
        LogPrintf("Before: %08x  %s\n", pindexLast->nBits, CBigNum().SetCompact(pindexLast->nBits).getuint256().ToString().c_str());
        LogPrintf("After:  %08x  %s\n", bnNew.GetCompact(), bnNew.getuint256().ToString().c_str());
    }

    return bnNew.GetCompact();
}

unsigned int GetNextWorkRequiredForHeader(const CBlockIndex* pindexLast, const CBlock* pblock)
{
    fQuietRetarget = true;                // cs_main is held, so nothing else reads this meanwhile
    const unsigned int nBits = GetNextWorkRequired(pindexLast, pblock);
    fQuietRetarget = false;
    return nBits;
}

bool CheckProofOfWork(uint256 hash, unsigned int nBits)
{
    CBigNum bnTarget;
    bnTarget.SetCompact(nBits);

    // Check range
    if (bnTarget <= 0 || bnTarget > bnProofOfWorkLimit)
        return LogError("CheckProofOfWork() : nBits below minimum work");

    // Check proof of work matches claimed amount
    if (hash > bnTarget.getuint256())
        return LogError("CheckProofOfWork() : hash doesn't match nBits");

    return true;
}

int GetAuxPowForkHeight()
{
    return fTestNet ? AUXPOW_FORK_HEIGHT_TESTNET : AUXPOW_FORK_HEIGHT_MAINNET;
}

// Merged-mining coinbase commitment magic: "\xfa\xbe" "mm"
static const unsigned char MERGED_MINING_HEADER[4] = { 0xfa, 0xbe, 'm', 'm' };

// Deterministic slot an aux chain's hash must occupy in the merged-mining
// merkle tree, from the coinbase nonce and chain ID (Namecoin/Dogecoin).
static unsigned int GetExpectedAuxIndex(uint32_t nNonce, int32_t nChainId, unsigned int h)
{
    uint32_t rand = nNonce;
    rand = rand * 1103515245 + 12345;
    rand += nChainId;
    rand = rand * 1103515245 + 12345;
    return rand % (1u << h);
}

// See doc/auxpow-spec.md. hashAuxBlock is the aux block's GetHash().
bool CAuxPow::Check(uint256 hashAuxBlock, int32_t nChainId) const
{
    if (nIndex != 0)
        return LogError("AuxPow::Check() : parent coinbase is not the first tx");

    if (!IsCoinBase())
        return LogError("AuxPow::Check() : parent tx is not a coinbase");

    // The parent block must be from a different chain and not itself merged
    if (GetChainId(parentBlock.nVersion) == nChainId)
        return LogError("AuxPow::Check() : parent has the same chain ID");
    if (IsAuxPowVersion(parentBlock.nVersion))
        return LogError("AuxPow::Check() : parent block is itself AuxPoW");

    if (vChainMerkleBranch.size() > 30)
        return LogError("AuxPow::Check() : chain merkle branch too long");

    // The coinbase (this tx) must be committed under the parent merkle root
    if (CBlock::CheckMerkleBranch(CTransaction::GetHash(), vMerkleBranch, nIndex) != parentBlock.hashMerkleRoot)
        return LogError("AuxPow::Check() : coinbase not in parent block merkle tree");

    // The aux block hash must fold to the committed aux merkle root
    uint256 nRootHash = CBlock::CheckMerkleBranch(hashAuxBlock, vChainMerkleBranch, nChainIndex);
    std::vector<unsigned char> vchRootHash(nRootHash.begin(), nRootHash.end());
    std::reverse(vchRootHash.begin(), vchRootHash.end()); // stored byte-reversed

    const CScript& script = vin[0].scriptSig;
    CScript::const_iterator pcHead =
        std::search(script.begin(), script.end(), MERGED_MINING_HEADER, MERGED_MINING_HEADER + 4);
    CScript::const_iterator pc =
        std::search(script.begin(), script.end(), vchRootHash.begin(), vchRootHash.end());

    if (pc == script.end())
        return LogError("AuxPow::Check() : aux merkle root not found in parent coinbase");

    if (pcHead != script.end())
    {
        // Magic present: it must be unique and immediately precede the root
        if (std::search(pcHead + 1, script.end(), MERGED_MINING_HEADER, MERGED_MINING_HEADER + 4) != script.end())
            return LogError("AuxPow::Check() : multiple merged-mining headers");
        if (pcHead + sizeof(MERGED_MINING_HEADER) != pc)
            return LogError("AuxPow::Check() : merged-mining header not just before merkle root");
    }
    else
    {
        // No magic: anti-spoof requires the root within the first 20 bytes
        if (pc - script.begin() > 20)
            return LogError("AuxPow::Check() : aux merkle root too far into coinbase");
    }

    // Followed by merkle tree size (LE u32) and nonce (LE u32)
    pc += vchRootHash.size();
    if (script.end() - pc < 8)
        return LogError("AuxPow::Check() : missing merkle tree size and nonce");

    // little-endian on the wire whatever the host is (a memcpy was right only on little-endian machines)
    auto ReadLE32 = [](const unsigned char* p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); };
    uint32_t nSize = ReadLE32(&pc[0]);
    if (nSize != (1u << vChainMerkleBranch.size()))
        return LogError("AuxPow::Check() : merkle tree size does not match branch length");

    uint32_t nNonce = ReadLE32(&pc[4]);
    if ((unsigned int)nChainIndex != GetExpectedAuxIndex(nNonce, nChainId, vChainMerkleBranch.size()))
        return LogError("AuxPow::Check() : chain index does not match expected slot");

    return true;
}

// The scrypt hash of a header, remembered for the last few thousand headers. A block's header is checked more than once on its way in
// (when it is received, again when it is connected), and scrypt is about half the work of loading the chain. During the initial
// download the blocks of a batch (-blocksyncbatch, 500) are connected together, so the memory has to hold a batch. The hash depends
// on the 80 header bytes only, which GetHash() identifies, so a remembered one cannot be out of date.
template<typename Header> static uint256 RememberedPoWHash(const Header& header)
{
    static const size_t CAPACITY = 4096;
    static CCriticalSection cs;
    static std::map<uint256, uint256> mapRecent;     // header hash -> scrypt hash
    static std::deque<uint256> vOrder;               // oldest first

    const uint256 hashHeader = header.GetHash();
    {
        LOCK(cs);
        auto it = mapRecent.find(hashHeader);
        if (it != mapRecent.end())
            return it->second;
    }
    const uint256 hashPoW = header.GetPoWHash();       // outside the lock: it is the slow part
    LOCK(cs);
    if (mapRecent.insert({hashHeader, hashPoW}).second)
    {
        vOrder.push_back(hashHeader);
        while (vOrder.size() > CAPACITY)
        {
            mapRecent.erase(vOrder.front());
            vOrder.pop_front();
        }
    }
    return hashPoW;
}

// AuxPoW-aware proof-of-work check. Context-free: dispatches on the version
// AuxPoW bit. A merged block's work lives in its parent header.
bool CheckAuxProofOfWork(const CBlock& block, unsigned int nBits)
{
    if (!block.IsAuxPow())
        return CheckProofOfWork(RememberedPoWHash(block), nBits);

    if (!block.auxpow)
        return LogError("CheckAuxProofOfWork() : AuxPoW bit set but no AuxPoW present");
    if (!block.auxpow->Check(block.GetHash(), block.GetChainId()))
        return LogError("CheckAuxProofOfWork() : AuxPoW proof invalid");
    return CheckProofOfWork(RememberedPoWHash(block.auxpow->parentBlock), nBits);
}

// Return maximum amount of blocks that other nodes claim to have
int GetNumBlocksOfPeers()
{
    return std::max(cPeerBlockCounts.median(), Checkpoints::GetTotalBlocksEstimate());
}

CBigNum bnMinimumChainWork = 0;

bool IsInitialBlockDownload()
{
    // A node that has only been given a chain with less work than the floor has not caught up, however recent its last block
    // looks: a peer feeding it a short, cheap chain must not be able to make it think it is finished (and start mining on it,
    // serving templates, or taking payments).
    if (pindexBest == nullptr || nBestHeight < Checkpoints::GetTotalBlocksEstimate() || pindexBest->bnChainWork < bnMinimumChainWork)
        return true;
    static int64 nLastUpdate;
    static CBlockIndex* pindexLastBest;
    if (pindexBest != pindexLastBest)
    {
        pindexLastBest = pindexBest;
        nLastUpdate = GetTime();
    }
    return (GetTime() - nLastUpdate < 10 &&
            pindexBest->GetBlockTime() < GetTime() - 24 * 60 * 60);
}

// The block (on the branch that failed) whose ConnectBlock failed, so that InvalidChainFound can mark that block and not
// only the tip of the branch. Set by the code that saw it fail; null when the failure was not the block's fault.
static CBlockIndex* pindexConnectFailed = nullptr;
// Set while the blocks that waited for their sync are connected (FlushPendingBlocks): they were checked when they came in, a moment ago
static bool fConnectingPending = false;
// Set by ConnectBlock when it failed for a reason that may be this node's and not the block's: a database write that failed, or
// inputs it could not read (missing from the index, a read error, an exhausted lock table). Such a block is not marked failed:
// a transient error would otherwise make the node give up the honest chain until it restarts.
static bool fConnectFailureMaybeLocal = false;

// Mark pindexBad as failed, and every block already in the index that is built on it. A block built on a failed one is
// then not tried again (each try would be a whole reorganisation that ends at the same invalid block), and one that
// arrives later is marked as it is added (AddToBlockIndex copies the flag from its parent).
static void MarkFailedChain(CBlockIndex* pindexBad)
{
    pindexBad->fFailedChain = true;
    for (auto& item : mapBlockIndex)
    {
        CBlockIndex* p = item.second;
        if (p->fFailedChain || p->nHeight <= pindexBad->nHeight)
            continue;
        const CBlockIndex* q = p;
        while (q && q->nHeight > pindexBad->nHeight)
            q = q->pprev;
        if (q == pindexBad)
            p->fFailedChain = true;
    }
    HeadersFirstChainInvalidated();
}

void static InvalidChainFound(CBlockIndex* pindexNew)
{
    if (pindexConnectFailed)
    {
        LogPrintf("InvalidChainFound: marking %s (height %d) and what is built on it as failed\n",
                  pindexConnectFailed->GetBlockHash().ToString().substr(0,20).c_str(), pindexConnectFailed->nHeight);
        MarkFailedChain(pindexConnectFailed);
        pindexConnectFailed = nullptr;
    }
    if (pindexNew->bnChainWork > bnBestInvalidWork)
    {
        bnBestInvalidWork = pindexNew->bnChainWork;
        CTxDB().WriteBestInvalidWork(bnBestInvalidWork);
        uiInterface.NotifyBlocksChanged();
    }
    LogPrintf("InvalidChainFound: invalid block=%s  height=%d  work=%s  date=%s\n",
      pindexNew->GetBlockHash().ToString().substr(0,20).c_str(), pindexNew->nHeight,
      pindexNew->bnChainWork.ToString().c_str(), DateTimeStrFormat("%x %H:%M:%S",
      pindexNew->GetBlockTime()).c_str());
    LogPrintf("InvalidChainFound:  current best=%s  height=%d  work=%s  date=%s\n",
      hashBestChain.ToString().substr(0,20).c_str(), nBestHeight.load(), bnBestChainWork.ToString().c_str(),
      DateTimeStrFormat("%x %H:%M:%S", pindexBest->GetBlockTime()).c_str());
    if (pindexBest && bnBestInvalidWork > bnBestChainWork + pindexBest->GetBlockWork() * 6)
        LogPrintf("InvalidChainFound: WARNING: Displayed transactions may not be correct!  You may need to upgrade, or other nodes may need to upgrade.\n");
}

void CBlock::UpdateTime(const CBlockIndex* pindexPrev)
{
    nTime = max(pindexPrev->GetMedianTimePast()+1, GetAdjustedTime());

    // Updating time can change work required on testnet:
    if (fTestNet)
        nBits = GetNextWorkRequired(pindexPrev, this);
}











bool CTransaction::DisconnectInputs(CTxIndexCache& view)
{
    // Relinquish previous transactions' spent pointers
    if (!IsCoinBase())
    {
        for (const CTxIn& txin : vin)
        {
            COutPoint prevout = txin.prevout;

            // Get prev txindex from disk
            CTxIndex txindex;
            if (!view.Read(prevout.hash, txindex))
                return LogError("DisconnectInputs() : ReadTxIndex failed");

            if (prevout.n >= txindex.vSpent.size())
                return LogError("DisconnectInputs() : prevout.n out of range");

            // Mark outpoint as not spent
            txindex.vSpent[prevout.n].SetNull();

            // Write back
            view.Write(prevout.hash, txindex);
        }
    }

    // Remove transaction from index
    // This can fail if a duplicate of this transaction was in a chain that got
    // reorganized away. This is only possible if this transaction was completely
    // spent, so erasing it would be a no-op anway.
    view.Erase(GetHash());

    return true;
}


bool CTransaction::FetchInputs(CTxDB& txdb, const map<uint256, CTxIndex>& mapTestPool,
                               bool fBlock, bool fMiner, MapPrevTx& inputsRet, bool& fInvalid)
{
    // FetchInputs can return false either because we just haven't seen some inputs
    // (in which case the transaction should be stored as an orphan)
    // or because the transaction is malformed (in which case the transaction should
    // be dropped).  If tx is definitely invalid, fInvalid will be set to true.
    fInvalid = false;

    if (IsCoinBase())
        return true; // Coinbase transactions have no inputs to fetch.

    for (const auto& input : vin)
    {
        COutPoint prevout = input.prevout;
        if (inputsRet.count(prevout.hash))
            continue; // Got it already

        // Read txindex
        CTxIndex& txindex = inputsRet[prevout.hash].first;
        bool fFound = true;
        if ((fBlock || fMiner) && mapTestPool.count(prevout.hash))
        {
            // Get txindex from current proposed changes
            txindex = mapTestPool.find(prevout.hash)->second;
        }
        else
        {
            // Read txindex from txdb
            fFound = txdb.ReadTxIndex(prevout.hash, txindex);
        }
        if (!fFound && (fBlock || fMiner))
            return fMiner ? false : LogError("FetchInputs() : %s prev tx %s index entry not found", GetHash().ToString().substr(0,10).c_str(),  prevout.hash.ToString().substr(0,10).c_str());

        // Read txPrev
        CTransaction& txPrev = inputsRet[prevout.hash].second;
        if (!fFound || txindex.pos == CDiskTxPos(1,1,1))
        {
            // Get prev tx from single transactions in memory
            {
                LOCK(mempool.cs);
                if (!mempool.exists(prevout.hash))
                    return LogError("FetchInputs() : %s mempool Tx prev not found %s", GetHash().ToString().substr(0,10).c_str(),  prevout.hash.ToString().substr(0,10).c_str());
                txPrev = mempool.lookup(prevout.hash);
            }
            if (!fFound)
                txindex.vSpent.resize(txPrev.vout.size());
        }
        else
        {
            // Get prev tx from disk
            if (!txPrev.ReadFromDisk(txindex.pos))
                return LogError("FetchInputs() : %s ReadFromDisk prev tx %s failed", GetHash().ToString().substr(0,10).c_str(),  prevout.hash.ToString().substr(0,10).c_str());
            // not the sender's fault and not the block's (fInvalid stays false): nothing is scored or marked for it
            if (txPrev.GetHash() != prevout.hash)
                return LogError("FetchInputs() : %s prev tx %s on disk is damaged", GetHash().ToString().substr(0,10).c_str(),  prevout.hash.ToString().substr(0,10).c_str());
        }
    }

    // Make sure all prevout.n's are valid:
    for (const auto& input : vin)
    {
        const COutPoint prevout = input.prevout;
        assert(inputsRet.count(prevout.hash) != 0);
        const CTxIndex& txindex = inputsRet[prevout.hash].first;
        const CTransaction& txPrev = inputsRet[prevout.hash].second;
        if (prevout.n >= txPrev.vout.size() || prevout.n >= txindex.vSpent.size())
        {
            // Revisit this if/when transaction replacement is implemented and allows
            // adding inputs:
            fInvalid = true;
            return DoS(100, LogError("FetchInputs() : %s prevout.n out of range %d %d %d prev tx %s\n%s", GetHash().ToString().substr(0,10).c_str(), prevout.n, (int)txPrev.vout.size(), (int)txindex.vSpent.size(), prevout.hash.ToString().substr(0,10).c_str(), txPrev.ToString().c_str()));
        }
    }

    return true;
}

const CTxOut& CTransaction::GetOutputFor(const CTxIn& input, const MapPrevTx& inputs) const
{
    auto mi = inputs.find(input.prevout.hash);
    if (mi == inputs.end())
        throw std::runtime_error("CTransaction::GetOutputFor() : prevout.hash not found");

    const CTransaction& txPrev = (mi->second).second;
    if (input.prevout.n >= txPrev.vout.size())
        throw std::runtime_error("CTransaction::GetOutputFor() : prevout.n out of range");

    return txPrev.vout[input.prevout.n];
}

int64 CTransaction::GetValueIn(const MapPrevTx& inputs) const
{
    if (IsCoinBase())
        return 0;

    int64 nResult = 0;
    for (const auto& input : vin)
    {
        nResult += GetOutputFor(input, inputs).nValue;
    }
    return nResult;

}

unsigned int CTransaction::GetP2SHSigOpCount(const MapPrevTx& inputs) const
{
    if (IsCoinBase())
        return 0;

    unsigned int nSigOps = 0;
    for (const auto& input : vin)
    {
        const CTxOut& prevout = GetOutputFor(input, inputs);
        if (prevout.scriptPubKey.IsPayToScriptHash())
            nSigOps += prevout.scriptPubKey.GetSigOpCount(input.scriptSig);
    }
    return nSigOps;
}

bool CTransaction::ConnectInputs(MapPrevTx inputs,
                                 map<uint256, CTxIndex>& mapTestPool, const CDiskTxPos& posThisTx,
                                 const CBlockIndex* pindexBlock, bool fBlock, bool fMiner, bool fStrictPayToScriptHash)
{
    // Take over previous transactions' spent pointers
    // fBlock is true when this is called from AcceptBlock when a new best-block is added to the blockchain
    // fMiner is true when called from the internal corgicoin miner
    // ... both are false when called from CTransaction::AcceptToMemoryPool
    if (!IsCoinBase())
    {
        int64 nValueIn = 0;
        int64 nFees = 0;
        for (const auto& input : vin)
        {
            COutPoint prevout = input.prevout;
            assert(inputs.count(prevout.hash) > 0);
            CTxIndex& txindex = inputs[prevout.hash].first;
            CTransaction& txPrev = inputs[prevout.hash].second;

            if (prevout.n >= txPrev.vout.size() || prevout.n >= txindex.vSpent.size())
                return DoS(100, LogError("ConnectInputs() : %s prevout.n out of range %d %d %d prev tx %s\n%s", GetHash().ToString().substr(0,10).c_str(), prevout.n, (int)txPrev.vout.size(), (int)txindex.vSpent.size(), prevout.hash.ToString().substr(0,10).c_str(), txPrev.ToString().c_str()));

            // If prev is coinbase, check that it's matured
            if (txPrev.IsCoinBase())
                for (const CBlockIndex* pindex = pindexBlock; pindex && pindexBlock->nHeight - pindex->nHeight < COINBASE_MATURITY; pindex = pindex->pprev)
                    if (pindex->nBlockPos == txindex.pos.nBlockPos && pindex->nFile == txindex.pos.nFile)
                        return LogError("ConnectInputs() : tried to spend coinbase at depth %d", pindexBlock->nHeight - pindex->nHeight);

            // Check for negative or overflow input values
            nValueIn += txPrev.vout[prevout.n].nValue;
            if (!MoneyRange(txPrev.vout[prevout.n].nValue) || !MoneyRange(nValueIn))
                return DoS(100, LogError("ConnectInputs() : txin values out of range"));

        }
        // The first loop above does all the inexpensive checks.
        // Only if ALL inputs pass do we perform expensive ECDSA signature checks.
        // Helps prevent CPU exhaustion attacks.
        for (unsigned int i = 0; i < vin.size(); i++)
        {
            COutPoint prevout = vin[i].prevout;
            assert(inputs.count(prevout.hash) > 0);
            CTxIndex& txindex = inputs[prevout.hash].first;
            CTransaction& txPrev = inputs[prevout.hash].second;

            // Check for conflicts (double-spend)
            // This doesn't trigger the DoS code on purpose; if it did, it would make it easier
            // for an attacker to attempt to split the network.
            if (!txindex.vSpent[prevout.n].IsNull())
                return fMiner ? false : LogError("ConnectInputs() : %s prev tx already used at %s", GetHash().ToString().substr(0,10).c_str(), txindex.vSpent[prevout.n].ToString().c_str());

            // Skip ECDSA signature verification when connecting blocks (fBlock=true)
            // before the last blockchain checkpoint. This is safe because block merkle hashes are
            // still computed and checked, and any change will be caught at the next checkpoint.
            if (!(fBlock && (nBestHeight < Checkpoints::GetTotalBlocksEstimate())))
            {
                // Verify signature
                if (!VerifySignature(txPrev, *this, i, fStrictPayToScriptHash, 0))
                {
                    // only during transition phase for P2SH: do not invoke anti-DoS code for
                    // potentially old clients relaying bad P2SH transactions
                    if (fStrictPayToScriptHash && VerifySignature(txPrev, *this, i, false, 0))
                        return LogError("ConnectInputs() : %s P2SH VerifySignature failed", GetHash().ToString().substr(0,10).c_str());

                    return DoS(100,LogError("ConnectInputs() : %s VerifySignature failed", GetHash().ToString().substr(0,10).c_str()));
                }
            }

            // Mark outpoints as spent
            txindex.vSpent[prevout.n] = posThisTx;

            // Write back
            if (fBlock || fMiner)
            {
                mapTestPool[prevout.hash] = txindex;
            }
        }

        if (nValueIn < GetValueOut())
            return DoS(100, LogError("ConnectInputs() : %s value in < value out", GetHash().ToString().substr(0,10).c_str()));

        // Tally transaction fees
        int64 nTxFee = nValueIn - GetValueOut();
        if (nTxFee < 0)
            return DoS(100, LogError("ConnectInputs() : %s nTxFee < 0", GetHash().ToString().substr(0,10).c_str()));
        nFees += nTxFee;
        if (!MoneyRange(nFees))
            return DoS(100, LogError("ConnectInputs() : nFees out of range"));
    }

    return true;
}


bool CTransaction::ClientConnectInputs()
{
    if (IsCoinBase())
        return false;

    // Take over previous transactions' spent pointers
    {
        LOCK(mempool.cs);
        int64 nValueIn = 0;
        for (unsigned int i = 0; i < vin.size(); i++)
        {
            // Get prev tx from single transactions in memory
            COutPoint prevout = vin[i].prevout;
            if (!mempool.exists(prevout.hash))
                return false;
            CTransaction& txPrev = mempool.lookup(prevout.hash);

            if (prevout.n >= txPrev.vout.size())
                return false;

            // Verify signature
            if (!VerifySignature(txPrev, *this, i, true, 0))
                return LogError("ConnectInputs() : VerifySignature failed");

            ///// this is redundant with the mempool.mapNextTx stuff,
            ///// not sure which I want to get rid of
            ///// this has to go away now that posNext is gone
            // // Check for conflicts
            nValueIn += txPrev.vout[prevout.n].nValue;

            if (!MoneyRange(txPrev.vout[prevout.n].nValue) || !MoneyRange(nValueIn))
                return LogError("ClientConnectInputs() : txin values out of range");
        }
        if (GetValueOut() > nValueIn)
            return false;
    }

    return true;
}




bool CBlock::DisconnectBlock(CTxDB& txdb, CBlockIndex* pindex)
{
    // Disconnect in reverse order, through a cache that reaches the database once, below
    CTxIndexCache view(txdb);
    for (int i = vtx.size()-1; i >= 0; i--)
        if (!vtx[i].DisconnectInputs(view))
            return false;
    if (!view.Flush())
        return LogError("DisconnectBlock() : UpdateTxIndex failed");

    // Update block index on disk without changing it in memory.
    // The memory index structure will be changed after the db commits.
    if (pindex->pprev)
    {
        CDiskBlockIndex blockindexPrev(pindex->pprev);
        blockindexPrev.hashNext = 0;
        if (!txdb.WriteBlockIndex(blockindexPrev))
            return LogError("DisconnectBlock() : WriteBlockIndex failed");
    }

    CoinsDisconnectBlock(*this, pindex);
    return true;
}

// The inputs of tx taken from the unspent set instead of from the transactions on disk (-coinsvalidate): the same checks as
// FetchInputs and ConnectInputs make, on the same facts (is the output there and unspent, its value and script, a coinbase's age),
// and the same marks in the index for what the wallet and the RPC read from it. Sets the block's fees and sigops. False if the tx
// is invalid; fSigOpsOverflow says it was the sigop limit (a fault of the block, not of the transaction).
static bool ConnectTxFromCoins(CTransaction& tx, const CDiskTxPos& posThisTx, const CBlockIndex* pindex, CTxIndexCache& view,
                               bool fStrictPayToScriptHash, unsigned int& nSigOps, int64& nFees, bool& fSigOpsOverflow)
{
    std::vector<CCoinInput> vIn;
    unsigned int nBad = 0;
    switch (CoinsFetchInputs(tx, vIn, nBad))
    {
    case COINS_FETCH_OK:
        break;
    case COINS_FETCH_RANGE:
        return tx.DoS(100, LogError("ConnectInputs() : %s prevout.n out of range (input %u)", tx.GetHash().ToString().substr(0,10).c_str(), nBad));
    case COINS_FETCH_SPENT:
        return LogError("ConnectInputs() : %s prev tx already used (input %u)", tx.GetHash().ToString().substr(0,10).c_str(), nBad);
    default:
        // the set does not hold what the chain spends: the block may well be valid and the set wrong, so the block is not marked failed
        fConnectFailureMaybeLocal = true;
        CoinsDistrust("an input is not in the set");
        return LogError("FetchInputs() : %s prev tx %s not in the unspent set", tx.GetHash().ToString().substr(0,10).c_str(), tx.vin[nBad].prevout.hash.ToString().substr(0,10).c_str());
    }

    // sigops of pay-to-script-hash inputs, counted before the expensive checks
    fSigOpsOverflow = false;
    if (fStrictPayToScriptHash)
    {
        for (unsigned int i = 0; i < tx.vin.size(); i++)
            if (vIn[i].txout.scriptPubKey.IsPayToScriptHash())
                nSigOps += vIn[i].txout.scriptPubKey.GetSigOpCount(tx.vin[i].scriptSig);
        if (nSigOps > MAX_BLOCK_SIGOPS)
        {
            fSigOpsOverflow = true;
            return false;
        }
    }

    int64 nValueIn = 0;
    for (unsigned int i = 0; i < tx.vin.size(); i++)
    {
        // a coinbase output is spendable once it is COINBASE_MATURITY blocks deep
        if (vIn[i].fCoinBase && pindex->nHeight - vIn[i].nHeight < COINBASE_MATURITY)
            return LogError("ConnectInputs() : tried to spend coinbase at depth %d", pindex->nHeight - vIn[i].nHeight);
        nValueIn += vIn[i].txout.nValue;
        if (!MoneyRange(vIn[i].txout.nValue) || !MoneyRange(nValueIn))
            return tx.DoS(100, LogError("ConnectInputs() : txin values out of range"));
    }
    nFees += nValueIn - tx.GetValueOut();

    // signatures, only if all the cheap checks passed; not before the last checkpoint, as ConnectInputs does
    if (!(nBestHeight < Checkpoints::GetTotalBlocksEstimate()))
    {
        for (unsigned int i = 0; i < tx.vin.size(); i++)
        {
            const CScript& scriptPubKey = vIn[i].txout.scriptPubKey;
            if (!VerifyScript(tx.vin[i].scriptSig, scriptPubKey, tx, i, fStrictPayToScriptHash, 0))
            {
                // only during transition phase for P2SH: do not invoke anti-DoS code for potentially old clients relaying bad P2SH transactions
                if (fStrictPayToScriptHash && VerifyScript(tx.vin[i].scriptSig, scriptPubKey, tx, i, false, 0))
                    return LogError("ConnectInputs() : %s P2SH VerifySignature failed", tx.GetHash().ToString().substr(0,10).c_str());
                return tx.DoS(100, LogError("ConnectInputs() : %s VerifySignature failed", tx.GetHash().ToString().substr(0,10).c_str()));
            }
        }
    }

    if (nValueIn < tx.GetValueOut())
        return tx.DoS(100, LogError("ConnectInputs() : %s value in < value out", tx.GetHash().ToString().substr(0,10).c_str()));
    if (!MoneyRange(nValueIn - tx.GetValueOut()))
        return tx.DoS(100, LogError("ConnectInputs() : nFees out of range"));

    // the index still records what spends what (the wallet and getrawtransaction read it)
    for (const CTxIn& txin : tx.vin)
    {
        CTxIndex txindex;
        if (!view.Read(txin.prevout.hash, txindex) || txin.prevout.n >= txindex.vSpent.size() || !txindex.vSpent[txin.prevout.n].IsNull())
        {
            fConnectFailureMaybeLocal = true;
            CoinsDistrust("the set and the index disagree");
            return LogError("ConnectInputs() : %s the index and the unspent set disagree about %s:%u", tx.GetHash().ToString().substr(0,10).c_str(),
                            txin.prevout.hash.ToString().substr(0,10).c_str(), txin.prevout.n);
        }
        txindex.vSpent[txin.prevout.n] = posThisTx;
        view.Write(txin.prevout.hash, txindex);
    }
    return true;
}

bool CBlock::ConnectBlock(CTxDB& txdb, CBlockIndex* pindex)
{
    fConnectFailureMaybeLocal = false;
    // Check it again in case a previous version let a bad block in
    if (!CheckBlock())
    {
        // a time in the future is this node's clock (moved back since the block was taken in) as much as the block's: not marked failed
        fConnectFailureMaybeLocal = GetBlockTime() > GetAdjustedTime() + 2 * 60 * 60;
        return false;
    }

    // Do not allow blocks that contain transactions which 'overwrite' older transactions,
    // unless those are already completely spent.
    // If such overwrites are allowed, coinbases and transactions depending upon those
    // can be duplicated to remove the ability to spend the first instance -- even after
    // being sent to another address.
    // See BIP30 and http://r6.ca/blog/20120206T005236Z.html for more information.
    // This logic is not necessary for memory pool transactions, as AcceptToMemoryPool
    // already refuses previously-known transaction id's entirely.
    // This rule applies to all blocks whose timestamp is after October 1, 2012, 0:00 UTC.
    int64 nBIP30SwitchTime = 1349049600;
    bool fEnforceBIP30 = (pindex->nTime > nBIP30SwitchTime);

    // BIP16 didn't become active until October 1 2012
    int64 nBIP16SwitchTime = 1349049600;
    bool fStrictPayToScriptHash = (pindex->nTime >= nBIP16SwitchTime);

    // Offset of the first transaction inside this block's disk record: everything serialized before vtx. For an
    // AuxPoW block that includes the AuxPoW proof between the header and vtx, so measure this block's own header.
    // Sizing an empty CBlock() (header only) indexed every transaction of a merged-mined block at the wrong
    // position, so getrawtransaction failed for them and any spend of their outputs could not read the previous tx.
    unsigned int nTxPos = pindex->nBlockPos + ::GetSerializeSize(*this, SER_DISK | SER_BLOCKHEADERONLY, CLIENT_VERSION) + GetSizeOfCompactSize(vtx.size());

    CTxIndexCache view(txdb);
    map<uint256, CTxIndex>& mapQueuedChanges = view.Dirty();
    CBlockUndo coinsUndo;       // what this block spends, for the unspent set beside the index
    int64 nFees = 0;
    unsigned int nSigOps = 0;

    // -coinsvalidate: this block's inputs are checked against the unspent set. Only on regtest in this release (the set is not yet shown to
    // be safe as the judge of a block), and only while the set is known to be the chain's.
    const bool fFromCoins = fRegTest && GetBoolArg("-coinsvalidate", false) && CoinsUsable();
    if (fFromCoins && fEnforceBIP30)
    {
        // BIP30 against the chain before this block: the set as it is now, before any transaction of this block is applied
        for (const CTransaction& tx : vtx)
            if (CoinsHaveUnspent(tx.GetHash()))
                return false;
    }

    for (CTransaction& tx : vtx)
    {
        uint256 hashTx = tx.GetHash();

        if (fEnforceBIP30 && !fFromCoins) {
            CTxIndex txindexOld;
            if (view.ReadDb(hashTx, txindexOld)) {      // the database: earlier blocks, not this one
                for (CDiskTxPos &pos : txindexOld.vSpent)
                    if (pos.IsNull())
                        return false;
            }
        }

        nSigOps += tx.GetLegacySigOpCount();
        if (nSigOps > MAX_BLOCK_SIGOPS)
            return DoS(100, LogError("ConnectBlock() : too many sigops"));

        CDiskTxPos posThisTx(pindex->nFile, pindex->nBlockPos, nTxPos);
        nTxPos += ::GetSerializeSize(tx, SER_DISK, CLIENT_VERSION);

        MapPrevTx mapInputs;
        if (!tx.IsCoinBase() && fFromCoins)
        {
            bool fSigOpsOverflow = false;
            if (!ConnectTxFromCoins(tx, posThisTx, pindex, view, fStrictPayToScriptHash, nSigOps, nFees, fSigOpsOverflow))
                return fSigOpsOverflow ? DoS(100, LogError("ConnectBlock() : too many sigops")) : false;
        }
        else if (!tx.IsCoinBase())
        {
            bool fInvalid;
            if (!tx.FetchInputs(txdb, mapQueuedChanges, true, false, mapInputs, fInvalid))
            {
                fConnectFailureMaybeLocal = !fInvalid;
                return false;
            }

            if (fStrictPayToScriptHash)
            {
                // Add in sigops done by pay-to-script-hash inputs;
                // this is to prevent a "rogue miner" from creating
                // an incredibly-expensive-to-validate block.
                nSigOps += tx.GetP2SHSigOpCount(mapInputs);
                if (nSigOps > MAX_BLOCK_SIGOPS)
                    return DoS(100, LogError("ConnectBlock() : too many sigops"));
            }

            nFees += tx.GetValueIn(mapInputs)-tx.GetValueOut();

            if (!tx.ConnectInputs(mapInputs, mapQueuedChanges, posThisTx, pindex, true, false, fStrictPayToScriptHash))
                return false;
            CoinsCheckInputs(tx, mapInputs, pindex);
        }

        mapQueuedChanges[hashTx] = CTxIndex(posThisTx, tx.vout.size());
        CoinsConnectTx(tx, pindex->nHeight, coinsUndo);
    }

    // Write the queued txindex changes, once (a failed write is the disk's, not the block's)
    if (!view.Flush())
    {
        fConnectFailureMaybeLocal = true;
        return LogError("ConnectBlock() : UpdateTxIndex failed");
    }

	uint256 prevHash = 0;
	if(pindex->pprev)
	{
		prevHash = pindex->pprev->GetBlockHash();
	}

    int64 nBlockReward = GetBlockValue(pindex->nHeight, nFees, prevHash);
    if (vtx[0].GetValueOut() > nBlockReward)
    {
        LogPrintf("ERROR: ConnectBlock() : coinbase pays too much (actual=%" PRI64d " vs limit=%" PRI64d " height=%d prevHash=%s)\n",
            vtx[0].GetValueOut(), nBlockReward, pindex->nHeight, prevHash.ToString().c_str());
        return false;
    }

    // Update block index on disk without changing it in memory.
    // The memory index structure will be changed after the db commits.
    if (pindex->pprev)
    {
        CDiskBlockIndex blockindexPrev(pindex->pprev);
        blockindexPrev.hashNext = pindex->GetBlockHash();
        if (!txdb.WriteBlockIndex(blockindexPrev))
        {
            fConnectFailureMaybeLocal = true;
            return LogError("ConnectBlock() : WriteBlockIndex failed");
        }
    }

    CoinsEndBlock(pindex, coinsUndo);
    if (fFromCoins)
        CoinsNoteBlockFromSet();

    // (The wallet and ZMQ are told after the database commit: see NotifyConnected.)
    return true;
}

// Tell the wallets and ZMQ about the transactions of a block that is now on the best chain. Done after the commit: from
// inside ConnectBlock the wallet took in transactions of blocks that a later failure (of the commit, or of a later block
// of the same reorganisation) then never connected. ZMQ is not told during the initial download: it would be a
// notification for every transaction of the whole chain.
void CBlock::NotifyConnected() const
{
    const bool fNotifyZMQ = !IsInitialBlockDownload();
    for (const CTransaction& tx : vtx)
    {
        SyncWithWallets(tx, this, true);
        if (fNotifyZMQ)
            ZMQNotifyTransaction(tx);
    }
}

bool static Reorganize(CTxDB& txdb, CBlockIndex* pindexNew)
{
    LogPrintf("REORGANIZE\n");

    // Find the fork
    CBlockIndex* pfork = pindexBest;
    CBlockIndex* plonger = pindexNew;
    while (pfork != plonger)
    {
        while (plonger->nHeight > pfork->nHeight)
            if (!(plonger = plonger->pprev))
                return LogError("Reorganize() : plonger->pprev is null");
        if (pfork == plonger)
            break;
        if (!(pfork = pfork->pprev))
            return LogError("Reorganize() : pfork->pprev is null");
    }

    // List of what to disconnect
    vector<CBlockIndex*> vDisconnect;
    for (CBlockIndex* pindex = pindexBest; pindex != pfork; pindex = pindex->pprev)
        vDisconnect.push_back(pindex);

    // List of what to connect
    vector<CBlockIndex*> vConnect;
    for (CBlockIndex* pindex = pindexNew; pindex != pfork; pindex = pindex->pprev)
        vConnect.push_back(pindex);
    reverse(vConnect.begin(), vConnect.end());

    LogPrintf("REORGANIZE: Disconnect %i blocks; %s..%s\n", (int)vDisconnect.size(), pfork->GetBlockHash().ToString().substr(0,20).c_str(), pindexBest->GetBlockHash().ToString().substr(0,20).c_str());
    LogPrintf("REORGANIZE: Connect %i blocks; %s..%s\n", (int)vConnect.size(), pfork->GetBlockHash().ToString().substr(0,20).c_str(), pindexNew->GetBlockHash().ToString().substr(0,20).c_str());

    // Disconnect shorter branch. The transactions to put back in the pool are kept one list per block: vDisconnect runs from
    // the tip down, and they are put back oldest block first, so a transaction finds the parent an earlier block held
    vector<vector<CTransaction>> vResurrect;
    for (CBlockIndex* pindex : vDisconnect)
    {
        CBlock block;
        if (!block.ReadFromDisk(pindex))
            return LogError("Reorganize() : DisconnectBlock %s failed: the block cannot be read", pindex->GetBlockHash().ToString().substr(0,20).c_str());
        if (!block.DisconnectBlock(txdb, pindex))
            return LogError("Reorganize() : DisconnectBlock %s failed", pindex->GetBlockHash().ToString().substr(0,20).c_str());

        // Queue memory transactions to resurrect (in block order)
        vResurrect.emplace_back();
        for (const CTransaction& tx : block.vtx)
            if (!tx.IsCoinBase())
                vResurrect.back().push_back(tx);
    }

    // Connect longer branch
    vector<CTransaction> vDelete;
    for (CBlockIndex* pindex : vConnect)
    {
        CBlock block;
        if (!block.ReadFromDisk(pindex))
            return LogError("Reorganize() : ReadFromDisk for connect failed");
        if (!block.ConnectBlock(txdb, pindex))
        {
            // Invalid block (unless the failure may be ours)
            if (!fConnectFailureMaybeLocal)
                pindexConnectFailed = pindex;
            return LogError("Reorganize() : ConnectBlock %s failed", pindex->GetBlockHash().ToString().substr(0,20).c_str());
        }

        // Queue memory transactions to delete
        for (const CTransaction& tx : block.vtx)
            vDelete.push_back(tx);
    }
    if (!txdb.WriteHashBestChain(pindexNew->GetBlockHash()))
        return LogError("Reorganize() : WriteHashBestChain failed");

    // Make sure it's successfully written to disk before changing memory structure
    if (!txdb.TxnCommit())
        return LogError("Reorganize() : TxnCommit failed");

    // Disconnect shorter branch
    for (CBlockIndex* pindex : vDisconnect)
        if (pindex->pprev)
            pindex->pprev->pnext = nullptr;

    // Connect longer branch
    for (CBlockIndex* pindex : vConnect)
        if (pindex->pprev)
            pindex->pprev->pnext = pindex;

    // The database has them: now the wallets can have them too
    for (CBlockIndex* pindex : vConnect)
    {
        CBlock block;
        if (block.ReadFromDisk(pindex))
            block.NotifyConnected();
    }

    // Resurrect memory transactions that were in the disconnected branch: oldest block first, each block in its own order.
    // Their inputs are checked, but not the relay fee nor the free-transaction rate limit: a miner already took them
    for (auto itBlock = vResurrect.rbegin(); itBlock != vResurrect.rend(); ++itBlock)
        for (CTransaction& tx : *itBlock)
            tx.AcceptToMemoryPool(txdb, true, nullptr, nullptr, true);

    // Delete redundant memory transactions that are in the connected branch
    for (CTransaction& tx : vDelete)
    {
        mempool.RemoveConflicts(tx);
        mempool.remove(tx);
    }

    LogPrintf("REORGANIZE: done\n");

    return true;
}


// Called from inside SetBestChain: attaches a block to the new best chain being built
bool CBlock::SetBestChainInner(CTxDB& txdb, CBlockIndex *pindexNew)
{
    uint256 hash = GetHash();

    // Adding to current best branch
    const bool fConnected = ConnectBlock(txdb, pindexNew);
    if (!fConnected && !fConnectFailureMaybeLocal)
        pindexConnectFailed = pindexNew;      // the block's fault, not the database's
    if (!fConnected || !txdb.WriteHashBestChain(hash))
    {
        txdb.TxnAbort();
        InvalidChainFound(pindexNew);
        return false;
    }
    if (!txdb.TxnCommit())
        return LogError("SetBestChain() : TxnCommit failed");

    // Add to current best branch
    pindexNew->pprev->pnext = pindexNew;
    NotifyConnected();

    // What this block teaches about fees: the transactions that were waiting in the pool, and how many blocks each waited
    {
        LOCK(mempool.cs);
        feeEstimator.Decay();
        for (const CTransaction& tx : vtx)
        {
            if (tx.IsCoinBase())
                continue;
            auto itEntry = mempool.mapEntry.find(tx.GetHash());
            if (itEntry == mempool.mapEntry.end())
                continue;
            feeEstimator.Record(std::max(1, pindexNew->nHeight - itEntry->second.nHeight),
                                (double)itEntry->second.nFee * 1000.0 / std::max<unsigned int>(1, itEntry->second.nSize));
        }
    }

    // Delete redundant memory transactions
    for (CTransaction& tx : vtx)
    {
        mempool.RemoveConflicts(tx);
        mempool.remove(tx);
    }

    return true;
}

bool CBlock::SetBestChain(CTxDB& txdb, CBlockIndex* pindexNew)
{
    uint256 hash = GetHash();
    // The block that is the tip when this is done. It is pindexNew unless a reorganisation connected only part of the
    // new branch (a later block of it failed to connect): the tip is then the last block that did connect
    CBlockIndex* pindexTip = pindexNew;

    if (!txdb.TxnBegin())
        return LogError("SetBestChain() : TxnBegin failed");

    if (pindexGenesisBlock == nullptr && hash == hashGenesisBlock)
    {
        txdb.WriteHashBestChain(hash);
        if (!txdb.TxnCommit())
            return LogError("SetBestChain() : TxnCommit failed");
        pindexGenesisBlock = pindexNew;
    }
    else if (hashPrevBlock == hashBestChain)
    {
        if (!SetBestChainInner(txdb, pindexNew))
            return LogError("SetBestChain() : SetBestChainInner failed");
    }
    else
    {
        // the first block in the new chain that will cause it to become the new best chain
        CBlockIndex *pindexIntermediate = pindexNew;

        // list of blocks that need to be connected afterwards
        std::vector<CBlockIndex*> vpindexSecondary;

        // Reorganize is costly in terms of db load, as it works in a single db transaction.
        // Try to limit how much needs to be done inside
        while (pindexIntermediate->pprev && pindexIntermediate->pprev->bnChainWork > pindexBest->bnChainWork)
        {
            vpindexSecondary.push_back(pindexIntermediate);
            pindexIntermediate = pindexIntermediate->pprev;
        }

        if (!vpindexSecondary.empty())
            LogPrintf("Postponing %i reconnects\n", (int)vpindexSecondary.size());

        // Switch to new best branch
        if (!Reorganize(txdb, pindexIntermediate))
        {
            txdb.TxnAbort();
            InvalidChainFound(pindexNew);
            return LogError("SetBestChain() : Reorganize failed");
        }
        pindexTip = pindexIntermediate;

        // Connect futher blocks
        for (auto it = vpindexSecondary.rbegin(); it != vpindexSecondary.rend(); ++it)
        {
            CBlockIndex *pindex = *it;
            CBlock block;
            if (!block.ReadFromDisk(pindex, true, !fConnectingPending))      // (PoW: a batch was checked as it came in)
            {
                LogPrintf("SetBestChain() : ReadFromDisk failed\n");
                break;
            }
            if (!txdb.TxnBegin()) {
                LogPrintf("SetBestChain() : TxnBegin 2 failed\n");
                break;
            }
            // errors now are not fatal, we still did a reorganisation to a new chain in a valid way
            if (!block.SetBestChainInner(txdb, pindex))
                break;
            pindexTip = pindex;
        }
    }

    // Update best block in wallet (so we can detect restored wallets)
    bool fIsInitialDownload = IsInitialBlockDownload();
    if (!fIsInitialDownload)
    {
        const CBlockLocator locator(pindexTip);
        ::SetBestChain(locator);
    }

    // New best block: the one the database ends on. Setting these from pindexNew when a later block of the branch
    // had failed to connect left memory on a tip the database never reached: block templates were built on it, a
    // heavier-looking chain that never connected kept honest blocks from becoming the best one, and the node came
    // back from a restart on a different tip.
    hashBestChain = pindexTip == pindexNew ? hash : pindexTip->GetBlockHash();
    pindexBest = pindexTip;
    nBestHeight = pindexBest->nHeight;
    bnBestChainWork = pindexTip->bnChainWork;
    nTimeBestReceived = GetTime();
    nTransactionsUpdated++;
    LogPrintf("SetBestChain: new best=%s  height=%d  work=%s  date=%s\n",
      hashBestChain.ToString().substr(0,20).c_str(), nBestHeight.load(), bnBestChainWork.ToString().c_str(),
      DateTimeStrFormat("%x %H:%M:%S", pindexBest->GetBlockTime()).c_str());

    // Check the version of the last 100 blocks to see if we need to upgrade:
    if (!fIsInitialDownload)
    {
        int nUpgraded = 0;
        const CBlockIndex* pindex = pindexBest;
        for (int i = 0; i < 100 && pindex != nullptr; i++)
        {
            if (GetBaseVersion(pindex->nVersion) > CBlock::CURRENT_VERSION)   // not the whole field: its chain id and AuxPoW bit made every merged-mined block look newer
                ++nUpgraded;
            pindex = pindex->pprev;
        }
        if (nUpgraded > 0)
            LogPrintf("SetBestChain: %d of last 100 blocks above version %d\n", nUpgraded, CBlock::CURRENT_VERSION);
	//        if (nUpgraded > 100/2)
            // strMiscWarning is read by GetWarnings(), called by Qt and the JSON-RPC code to warn the user:
	//            strMiscWarning = _("Warning: this version is obsolete, upgrade required");
    }

    // the new tip is the block being added, so it is at hand for rawblock
    if (!fIsInitialDownload && pindexTip == pindexNew)
        ZMQNotifyBlock(*this, hashBestChain);

    std::string strCmd = GetArg("-blocknotify", "");

    if (!fIsInitialDownload && !strCmd.empty())
    {
        boost::replace_all(strCmd, "%s", hashBestChain.GetHex());
        QueueNotifyCommand(strCmd);
    }

    return true;
}


// Blocks refused because they are built on a failed one. They are not in the index, so without this their children would be taken for
// orphans and the branch asked for again and again. Bounded; forgotten when the failed flags are worked out anew.
static set<uint256> setRefusedBlocks;

static void RememberRefusedBlock(const uint256& hash)
{
    if (setRefusedBlocks.size() >= 10000)
        setRefusedBlocks.clear();
    setRefusedBlocks.insert(hash);
}

// Whether the block is, or is built on, a block the operator invalidated
static bool OnInvalidatedChain(const CBlockIndex* pindex)
{
    if (setInvalidatedBlocks.empty())
        return false;
    for (; pindex; pindex = pindex->pprev)
        if (setInvalidatedBlocks.count(pindex->GetBlockHash()))
            return true;
    return false;
}

// Recompute fFailedChain for the whole block index: a block is failed if the operator
// invalidated it or its parent is failed. Walks in height order so parents come first.
void UpdateFailedChainFlags()
{
    setRefusedBlocks.clear();
    vector<pair<int, CBlockIndex*> > vSortedByHeight;
    vSortedByHeight.reserve(mapBlockIndex.size());
    for (const auto& item : mapBlockIndex)
        vSortedByHeight.emplace_back(item.second->nHeight, item.second);
    sort(vSortedByHeight.begin(), vSortedByHeight.end());
    for (const std::pair<int, CBlockIndex*>& item : vSortedByHeight)
    {
        CBlockIndex* pindex = item.second;
        pindex->fFailedChain = setInvalidatedBlocks.count(pindex->GetBlockHash()) ||
                               (pindex->pprev && pindex->pprev->fFailedChain);
    }
    HeadersFirstChainInvalidated();
}

static bool WriteInvalidatedSet()
{
    CTxDB txdb;
    if (!txdb.TxnBegin())
        return false;
    vector<uint256> vHashes(setInvalidatedBlocks.begin(), setInvalidatedBlocks.end());
    if (!txdb.WriteInvalidatedBlocks(vHashes))
    {
        txdb.TxnAbort();
        return false;
    }
    return txdb.TxnCommit();
}

// Make the most-work chain that contains no invalidated block the active one.
static bool ActivateBestValidChain(string& strError)
{
    CBlockIndex* pindexCandidate = pindexBest;
    for (const auto& item : mapBlockIndex)
    {
        CBlockIndex* pindex = item.second;
        if (!pindex->fFailedChain && pindex->bnChainWork > pindexCandidate->bnChainWork)
            pindexCandidate = pindex;
    }
    if (pindexCandidate == pindexBest)
        return true;

    CBlock block;
    if (!block.ReadFromDisk(pindexCandidate))
    {
        strError = "could not read the best valid block from disk";
        return false;
    }
    CTxDB txdb;
    if (!block.SetBestChain(txdb, pindexCandidate))
    {
        strError = "could not switch to the best valid chain (see debug.log)";
        return false;
    }
    return true;
}

bool InvalidateBlock(CBlockIndex* pindex, string& strError)
{
    if (!FlushPendingBlocks())          // blocks of the initial download that wait for their sync: the chain is judged as it will be
    {
        strError = "the blocks that were waiting for their sync could not be connected (see debug.log)";
        return false;
    }
    if (!pindex->pprev)
    {
        strError = "cannot invalidate the genesis block";
        return false;
    }

    // Persist the marker first: if we crash after the rollback below, a restart still
    // refuses the heavier chain. On failure the marker is taken back out.
    bool fWasInvalidated = setInvalidatedBlocks.count(pindex->GetBlockHash()) != 0;
    setInvalidatedBlocks.insert(pindex->GetBlockHash());
    UpdateFailedChainFlags();
    if (!WriteInvalidatedSet())
    {
        if (!fWasInvalidated)
            setInvalidatedBlocks.erase(pindex->GetBlockHash());
        UpdateFailedChainFlags();
        strError = "could not write the invalidated-block list to the block database";
        return false;
    }

    // If the active chain contains the block, roll back to its last valid ancestor
    if (pindexBest->fFailedChain)
    {
        CBlockIndex* pindexNew = pindexBest;
        while (pindexNew && pindexNew->fFailedChain)
            pindexNew = pindexNew->pprev;
        if (!pindexNew)
        {
            strError = "no valid ancestor found";
            return false;
        }

        CTxDB txdb;
        if (!txdb.TxnBegin())
        {
            strError = "TxnBegin failed";
            return false;
        }
        if (!Reorganize(txdb, pindexNew))
        {
            txdb.TxnAbort();
            strError = "rolling back the chain failed (see debug.log)";
            return false;
        }

        hashBestChain = pindexNew->GetBlockHash();
        pindexBest = pindexNew;
        nBestHeight = pindexBest->nHeight;
        bnBestChainWork = pindexNew->bnChainWork;
        nTimeBestReceived = GetTime();
        nTransactionsUpdated++;
        if (!IsInitialBlockDownload())
        {
            const CBlockLocator locator(pindexNew);
            ::SetBestChain(locator);
        }
        LogPrintf("InvalidateBlock: invalidated %s, new best=%s  height=%d\n",
          pindex->GetBlockHash().ToString().substr(0,20).c_str(),
          hashBestChain.ToString().substr(0,20).c_str(), nBestHeight.load());
        uiInterface.NotifyBlocksChanged();
    }

    // Another branch with more work than the new tip may already be known. If
    // switching to it fails (it may have failed validation before; this
    // codebase keeps no per-block invalid flag), the rollback above still
    // stands and the node stays on a valid tip, so report success.
    string strSwitchError;
    if (!ActivateBestValidChain(strSwitchError))
        LogPrintf("InvalidateBlock: staying on the rolled-back tip: %s\n", strSwitchError.c_str());
    return true;
}

bool RecoverInvalidatedTip()
{
    // InvalidateBlock persists its marker before rolling back. If the node
    // stopped in between, it restarts on a tip inside an invalidated chain:
    // finish the rollback from the lowest invalidated block on that chain.
    if (!pindexBest || !pindexBest->fFailedChain)
        return true;
    CBlockIndex* pindexInvalid = pindexBest;
    while (pindexInvalid->pprev && pindexInvalid->pprev->fFailedChain)
        pindexInvalid = pindexInvalid->pprev;
    LogPrintf("RecoverInvalidatedTip: best chain contains invalidated block %s, rolling back\n",
      pindexInvalid->GetBlockHash().ToString().substr(0,20).c_str());
    string strError;
    if (!InvalidateBlock(pindexInvalid, strError))
        return LogError("RecoverInvalidatedTip() : %s", strError.c_str());
    return true;
}

bool ReconsiderBlock(CBlockIndex* pindex, string& strError)
{
    if (!FlushPendingBlocks())
    {
        strError = "the blocks that were waiting for their sync could not be connected (see debug.log)";
        return false;
    }
    // Lift the invalidation from this block and from any invalidated ancestor
    for (CBlockIndex* p = pindex; p; p = p->pprev)
        setInvalidatedBlocks.erase(p->GetBlockHash());
    UpdateFailedChainFlags();
    if (!WriteInvalidatedSet())
    {
        strError = "could not write the invalidated-block list to the block database";
        return false;
    }
    LogPrintf("ReconsiderBlock: reconsidered %s\n", pindex->GetBlockHash().ToString().substr(0,20).c_str());
    return ActivateBestValidChain(strError);
}

// -maxreorgdepth=<n>: a chain with more work that would take more than n blocks off ours is not taken (0, the default: no limit).
// How far back the new chain forks off ours is counted from our tip; walking back from the new block stops as soon as the fork is
// known to be deeper than n, so a long branch costs no more than n steps past our tip's height.
static bool ReorganisationTooDeep(const CBlockIndex* pindexNew)
{
    const int64 nMax = GetArg("-maxreorgdepth", 0);
    if (nMax <= 0 || pindexBest == nullptr)
        return false;
    const CBlockIndex* p = pindexNew;
    while (p && !(p->pnext || p == pindexBest))                 // not on our chain (our tip has no pnext, the others do)
    {
        if ((int64)pindexBest->nHeight - (int64)p->nHeight >= nMax)
        {
            LogPrintf("AddToBlockIndex() : not reorganising to %s (height %d, more work than our tip %d): it forks more than -maxreorgdepth=%d blocks back\n",
                      pindexNew->GetBlockHash().ToString().substr(0,20).c_str(), pindexNew->nHeight, pindexBest->nHeight, (int)nMax);
            strMiscWarning = strprintf(_("Warning: a chain with more work that forks more than %d blocks back was not taken (-maxreorgdepth). Restart without it to follow that chain."), (int)nMax);
            return true;
        }
        p = p->pprev;
    }
    return false;
}

//
// Blocks of the initial download whose sync waits (-blocksyncbatch)
//
// A block taken in during the initial download is written to the block file and indexed at once, but the file is not synced and the
// block is not connected until a batch has gathered. Then the file is synced, and only then are the blocks connected (the same path as
// a reorganisation to a longer branch). The order is the point: a connected block has to be durable, since a restart that finds it
// damaged can only go back past it by disconnecting it, which reads its transactions; a block that is only indexed may be lost with
// nothing worse than fetching it again, which LoadBlockIndex does for an index entry whose block does not read back.
static CBlockIndex* pindexPending = nullptr;       // the newest indexed block that is not connected; the chain will end on it
static unsigned int nPending = 0;                  // how many blocks are waiting
static int64 nPendingSince = 0;
static std::set<unsigned int> setUnsyncedFiles;    // block files with data that was flushed and not synced
static int nDeferDepth = 0;

CDeferBlockSync::CDeferBlockSync() { nDeferDepth++; }
CDeferBlockSync::~CDeferBlockSync() { nDeferDepth--; }

static unsigned int BlockSyncBatch()
{
    return (unsigned int)std::min<int64>(std::max<int64>(1, GetArg("-blocksyncbatch", 500)), 100000);
}

static int64 PendingMaxSeconds()                   // a batch that is not full is connected after this long
{
    return std::min<int64>(std::max<int64>(1, GetArg("-blocksyncseconds", 5)), 86400);
}

CBlockIndex* BestOrPendingTip()
{
    return pindexPending ? pindexPending : (CBlockIndex*)pindexBest;
}

static bool SyncBlockFiles()
{
    bool fOk = true;
    for (unsigned int nFile : setUnsyncedFiles)
    {
        FILE* file = OpenBlockFile(nFile, 0, "ab");
        if (!file)
        {
            LogError("SyncBlockFiles() : blk%04u.dat could not be opened", nFile);
            fOk = false;
            continue;
        }
        if (!FileCommit(file))
        {
            LogError("SyncBlockFiles() : blk%04u.dat could not be synced to disk", nFile);
            fOk = false;
        }
        fclose(file);
    }
    if (fOk)
        setUnsyncedFiles.clear();
    return fOk;
}

bool NoteBlockFileUnsynced(unsigned int nFile)
{
    // a new block file: the one before it is finished with, and is made durable now
    if (!setUnsyncedFiles.empty() && !setUnsyncedFiles.count(nFile) && !SyncBlockFiles())
        return false;
    setUnsyncedFiles.insert(nFile);
    return true;
}

static bool PendingDue()
{
    return pindexPending && (nPending >= BlockSyncBatch() || GetTime() - nPendingSince >= PendingMaxSeconds());
}

static bool FlushPendingBlocks(CTxDB& txdb)
{
    // the files first: a block is connected only when it is on the disk
    if (!SyncBlockFiles())
        return LogError("FlushPendingBlocks() : the block files could not be synced");
    if (!pindexPending)
        return true;
    CBlockIndex* pindex = pindexPending;
    const unsigned int nBlocks = nPending;
    pindexPending = nullptr;
    nPending = 0;
    CBlock block;
    if (!block.ReadFromDisk(pindex))
        return LogError("FlushPendingBlocks() : block %s could not be read back", pindex->GetBlockHash().ToString().substr(0,20).c_str());
    if (nBlocks > 1)
        LogPrintf("FlushPendingBlocks() : %u blocks synced, connecting up to height %d\n", nBlocks, pindex->nHeight);
    fConnectingPending = true;
    const bool fOk = block.SetBestChain(txdb, pindex);
    fConnectingPending = false;
    return fOk;
}

bool FlushPendingBlocks()
{
    if (!pindexPending && setUnsyncedFiles.empty())
        return true;
    CTxDB txdb;
    return FlushPendingBlocks(txdb);
}

// Called often (with cs_main): a batch that has waited long enough is connected, so that a download that has gone quiet does not
// leave blocks unconnected
void FlushPendingBlocksIfDue()
{
    if (PendingDue())
        FlushPendingBlocks();
}

// At the start: blocks above the best chain that read back (the disk kept them) are connected with the next batch, once synced
void RestorePendingBlocks()
{
    if (!pindexBest)
        return;
    // Only blocks that extend the best chain: that is all a batch ever is. A branch that forks below the tip was not left waiting by
    // a batch, and FlushPendingBlocks() connects without the checks AddToBlockIndex makes on a reorganisation (-maxreorgdepth), so
    // a deep reorganisation the node refused must not be taken here after a restart.
    auto ExtendsBest = [](const CBlockIndex* p) {
        while (p && p->nHeight > nBestHeight)
            p = p->pprev;
        return p == pindexBest;
    };
    CBlockIndex* pindexTip = nullptr;
    for (const auto& item : mapBlockIndex)
    {
        CBlockIndex* p = item.second;
        if (p->nHeight > nBestHeight && !p->fFailedChain && p->bnChainWork > bnBestChainWork &&
            (!pindexTip || p->bnChainWork > pindexTip->bnChainWork) && ExtendsBest(p))
            pindexTip = p;
    }
    if (!pindexTip)
        return;
    nPending = 0;
    for (const CBlockIndex* p = pindexTip; p != pindexBest; p = p->pprev)
    {
        setUnsyncedFiles.insert(p->nFile);
        nPending++;
    }
    pindexPending = pindexTip;
    nPendingSince = GetTime();
    LogPrintf("LoadBlockIndex() : %u block(s) above the best chain were kept, to be connected once their files are synced\n", nPending);
}

bool CBlock::AddToBlockIndex(unsigned int nFile, unsigned int nBlockPos, bool fMayConnectLater)
{
    // Check for duplicate
    uint256 hash = GetHash();
    if (mapBlockIndex.count(hash))
        return LogError("AddToBlockIndex() : %s already exists", hash.ToString().substr(0,20).c_str());

    // Construct new block index object
    CBlockIndex* pindexNew = HeadersTakeIndexFor(hash);     // headers-first held its header: the same entry, now with its data
    const bool fFromHeaders = pindexNew != nullptr;
    if (pindexNew)
    {
        pindexNew->nFile = nFile;
        pindexNew->nBlockPos = nBlockPos;
    }
    else
        pindexNew = new CBlockIndex(nFile, nBlockPos, *this);
    if (!pindexNew)
        return LogError("AddToBlockIndex() : new CBlockIndex failed");
    auto mi = mapBlockIndex.insert({hash, pindexNew}).first;
    pindexNew->phashBlock = &((*mi).first);
    auto miPrev = mapBlockIndex.find(hashPrevBlock);
    if (miPrev != mapBlockIndex.end())
    {
        pindexNew->pprev = (*miPrev).second;
        pindexNew->nHeight = pindexNew->pprev->nHeight + 1;
    }
    pindexNew->bnChainWork = (pindexNew->pprev ? pindexNew->pprev->bnChainWork : 0) + pindexNew->GetBlockWork();
    pindexNew->fFailedChain = setInvalidatedBlocks.count(hash) || (pindexNew->pprev && pindexNew->pprev->fFailedChain);

    // When the index entry cannot be stored the block is not accepted, and the entry made above is taken out again so that
    // the block can be offered once more: its data is in the block file, but nothing points to it. (An entry that headers-first
    // held goes back to it; one made here is freed.)
    auto FailBlockIndex = [&](const char* pszWhy) {
        mapBlockIndex.erase(hash);
        if (fFromHeaders)
            HeadersGiveBackIndex(pindexNew, hash);
        else
            delete pindexNew;
        return LogError("AddToBlockIndex() : %s", pszWhy);
    };
    CTxDB txdb;
    if (!txdb.TxnBegin())
        return FailBlockIndex("TxnBegin failed");
    if (!txdb.WriteBlockIndex(CDiskBlockIndex(pindexNew)) ||
        (fRegTest && mapArgs.count("-testfailindexwrite") && pindexNew->nHeight == atoi(mapArgs["-testfailindexwrite"].c_str())))
    {
        txdb.TxnAbort();
        return FailBlockIndex("WriteBlockIndex failed");
    }
    if (!txdb.TxnCommit())
        return FailBlockIndex("TxnCommit failed");

    // New best (never on a chain the operator invalidated)
    if (fMayConnectLater && !pindexNew->fFailedChain && pindexNew->pprev && pindexNew->pprev == BestOrPendingTip() &&
        pindexNew->bnChainWork > (pindexPending ? pindexPending->bnChainWork : bnBestChainWork))
    {
        // the next block of the chain: indexed now, connected (and its file synced) with the rest of the batch
        if (!pindexPending)
            nPendingSince = GetTime();
        pindexPending = pindexNew;
        nPending++;
        if (PendingDue() && !FlushPendingBlocks(txdb))
            return false;
    }
    else
    {
        // anything else is judged against the tip, so what is waiting is connected first
        if ((pindexPending || !setUnsyncedFiles.empty()) && !FlushPendingBlocks(txdb))
            return false;
        if (pindexNew->bnChainWork > bnBestChainWork && !pindexNew->fFailedChain && !ReorganisationTooDeep(pindexNew))
            if (!SetBestChain(txdb, pindexNew))
                return false;
    }

    txdb.Close();

    if (pindexNew == pindexBest)
    {
        // Notify UI to display prev block's coinbase if it was ours
        static uint256 hashPrevBestCoinBase;
        UpdatedTransaction(hashPrevBestCoinBase);
        hashPrevBestCoinBase = vtx[0].GetHash();
    }

    uiInterface.NotifyBlocksChanged();
    return true;
}




bool CBlock::CheckBlock() const
{
    // These are checks that are independent of context
    // that can be verified before saving an orphan block.

    // Size limits
    if (vtx.empty() || vtx.size() > MAX_BLOCK_SIZE || ::GetSerializeSize(*this, SER_NETWORK, PROTOCOL_VERSION) > MAX_BLOCK_SIZE)
        return DoS(100, LogError("CheckBlock() : size limits failed"));

    // Check proof of work matches claimed amount (AuxPoW-aware: for a merged
    // block the parent header carries the work; see doc/auxpow-spec.md)
    if (!CheckAuxProofOfWork(*this, nBits))
    {
        fBadAuxProof = IsAuxPow();
        return DoS(50, LogError("CheckBlock() : proof of work failed"));
    }

    // Check timestamp
    if (GetBlockTime() > GetAdjustedTime() + 2 * 60 * 60)
        return LogError("CheckBlock() : block timestamp too far in the future");

    // First transaction must be coinbase, the rest must not be
    if (vtx.empty() || !vtx[0].IsCoinBase())
        return DoS(100, LogError("CheckBlock() : first tx is not coinbase"));
    for (unsigned int i = 1; i < vtx.size(); i++)
        if (vtx[i].IsCoinBase())
            return DoS(100, LogError("CheckBlock() : more than one coinbase"));

    // Check transactions
    for (const CTransaction& tx : vtx)
        if (!tx.CheckTransaction())
            return DoS(tx.nDoS, LogError("CheckBlock() : CheckTransaction failed"));

    // Check for duplicate txids. This is caught by ConnectInputs(),
    // but catching it earlier avoids a potential DoS attack:
    set<uint256> uniqueTx;
    for (const CTransaction& tx : vtx)
    {
        uniqueTx.insert(tx.GetHash());
    }
    if (uniqueTx.size() != vtx.size())
        return DoS(100, LogError("CheckBlock() : duplicate transaction"));

    unsigned int nSigOps = 0;
    for (const CTransaction& tx : vtx)
    {
        nSigOps += tx.GetLegacySigOpCount();
    }
    if (nSigOps > MAX_BLOCK_SIGOPS)
        return DoS(100, LogError("CheckBlock() : out-of-bounds SigOpCount"));

    // Check merkleroot
    if (hashMerkleRoot != BuildMerkleTree())
        return DoS(100, LogError("CheckBlock() : hashMerkleRoot mismatch"));

    return true;
}

bool CBlock::AcceptBlock()
{
    // Check for duplicate
    uint256 hash = GetHash();
    if (mapBlockIndex.count(hash))
        return LogError("AcceptBlock() : block already in mapBlockIndex");

    // Get prev block index
    auto mi = mapBlockIndex.find(hashPrevBlock);
    if (mi == mapBlockIndex.end())
        return DoS(10, LogError("AcceptBlock() : prev block not found"));
    CBlockIndex* pindexPrev = (*mi).second;
    int nHeight = pindexPrev->nHeight+1;

    // Check proof of work
    if (nBits != GetNextWorkRequired(pindexPrev, this))
        return DoS(100, LogError("AcceptBlock() : incorrect proof of work"));

    // Nothing built on a block that failed validation is written to disk: it can never be connected. (A chain the operator
    // invalidated is still stored, so that reconsiderblock can go back to it.) No DoS score: the peer may run older rules.
    if (pindexPrev->fFailedChain && !OnInvalidatedChain(pindexPrev))
    {
        RememberRefusedBlock(hash);
        return LogError("AcceptBlock() : the block is built on a block that failed validation");
    }

    // AuxPoW hard fork: enforce the chain-ID / merged-mining rules by height
    // (doc/auxpow-spec.md). The PoW itself is already verified in CheckBlock.
    if (nHeight >= GetAuxPowForkHeight())
    {
        // After the fork every block must carry our chain ID (solo or merged)
        if (GetChainId() != AUXPOW_CHAIN_ID)
            return DoS(100, LogError("AcceptBlock() : block does not have our chain ID"));
    }
    else
    {
        // Before the fork, merged mining is not yet allowed
        if (IsAuxPow())
            return DoS(100, LogError("AcceptBlock() : AuxPoW block before fork height"));
    }

    // Check timestamp against prev
    if (GetBlockTime() <= pindexPrev->GetMedianTimePast())
        return LogError("AcceptBlock() : block's timestamp is too early");

    // v4.3 hard fork: per-block retargeting needs a tight future time
    // limit — 5*T instead of CheckBlock()'s 2 hours (no DoS score: an
    // honest peer with a skewed clock can trip this)
    if (nHeight >= GetLwmaForkHeight() && GetBlockTime() > GetAdjustedTime() + LWMA_FUTURE_TIME_LIMIT)
        return LogError("AcceptBlock() : block timestamp too far in the future for LWMA");

    // Check that all transactions are finalized
    for (const CTransaction& tx : vtx)
        if (!tx.IsFinal(nHeight, GetBlockTime()))
            return DoS(10, LogError("AcceptBlock() : contains a non-final transaction"));

    // Check that the block chain matches the known block chain up to a checkpoint
    if (!Checkpoints::CheckBlock(nHeight, hash))
        return DoS(100, LogError("AcceptBlock() : rejected by checkpoint lockin at %d", nHeight));

    // A block below the last checkpoint that we have can only be on a fork from before it (all of the checkpoint's ancestors
    // are already in the index), and such a fork can never become the best chain: the checkpoint locks in its block. Storing
    // it would only fill the block files, and forks from the first ~36,000 blocks cost about 1 MH a block (#253).
    if (const CBlockIndex* pcheckpoint = Checkpoints::GetLastCheckpoint(mapBlockIndex))
        if (nHeight < pcheckpoint->nHeight)
            return DoS(100, LogError("AcceptBlock() : forked chain older than last checkpoint (height %d, checkpoint %d)", nHeight, pcheckpoint->nHeight));

    // Write block to history file
    if (!CheckDiskSpace(::GetSerializeSize(*this, SER_DISK, CLIENT_VERSION)))
        return LogError("AcceptBlock() : out of disk space");
    unsigned int nFile = -1;
    unsigned int nBlockPos = 0;
    // Initial download: the next block of the chain may wait for its sync (see CDeferBlockSync)
    const bool fMayWait = nDeferDepth > 0 && BlockSyncBatch() > 1 && pindexPrev == BestOrPendingTip() && !pindexPrev->fFailedChain &&
                          IsInitialBlockDownload();
    if (!WriteToDisk(nFile, nBlockPos, fMayWait))
        return LogError("AcceptBlock() : WriteToDisk failed");
    if (!AddToBlockIndex(nFile, nBlockPos, fMayWait))
        return LogError("AcceptBlock() : AddToBlockIndex failed");

    // Relay inventory, but don't relay old inventory during initial block download
    int nBlockEstimate = Checkpoints::GetTotalBlocksEstimate();
    if (hashBestChain == hash)
    {
        LOCK(cs_vNodes);
        for (CNode* pnode : vNodes)
            if (nBestHeight > (pnode->nStartingHeight != -1 ? pnode->nStartingHeight - 2000 : nBlockEstimate))
                pnode->PushInventory(CInv(static_cast<int>(MsgType::Block), hash));
    }

    return true;
}

bool IsOrphanBlock(const uint256& hash)
{
    return mapOrphanBlocks.count(hash) != 0;
}

bool ProcessBlock(CNode* pfrom, CBlock* pblock)
{
    // Check for duplicate
    uint256 hash = pblock->GetHash();
    {
        std::map<uint256, CBlockIndex*>::iterator miHave = mapBlockIndex.find(hash);
        if (miHave != mapBlockIndex.end())
            return LogError("ProcessBlock() : already have block %d %s", miHave->second->nHeight, hash.ToString().substr(0,20).c_str());
    }
    if (mapOrphanBlocks.count(hash))
        return LogError("ProcessBlock() : already have block (orphan) %s", hash.ToString().substr(0,20).c_str());

    // Preliminary checks
    if (!pblock->CheckBlock())
        return LogError("ProcessBlock() : CheckBlock FAILED");

    if (setRefusedBlocks.count(hash) || setRefusedBlocks.count(pblock->hashPrevBlock))
    {
        RememberRefusedBlock(hash);
        return LogError("ProcessBlock() : block %s is built on a block that failed validation", hash.ToString().substr(0,20).c_str());
    }

    CBlockIndex* pcheckpoint = Checkpoints::GetLastCheckpoint(mapBlockIndex);
    if (pcheckpoint && pblock->hashPrevBlock != (pindexPending ? pindexPending->GetBlockHash() : hashBestChain))
    {
        // Extra checks to prevent "fill up memory by spamming with bogus blocks"
        int64 deltaTime = pblock->GetBlockTime() - pcheckpoint->nTime;
        if (deltaTime < 0)
        {
            if (pfrom)
                pfrom->Misbehaving(100);
            return LogError("ProcessBlock() : block with timestamp before last checkpoint");
        }
        CBigNum bnNewBlock;
        bnNewBlock.SetCompact(pblock->nBits);
        CBigNum bnRequired;
        bnRequired.SetCompact(ComputeMinWork(pcheckpoint->nBits, deltaTime));
        if (bnNewBlock > bnRequired)
        {
            if (pfrom)
                pfrom->Misbehaving(100);
            return LogError("ProcessBlock() : block with too little proof-of-work");
        }
    }


    // If don't already have its previous block, shunt it off to holding area until we get it
    if (!mapBlockIndex.count(pblock->hashPrevBlock))
    {
        LogPrintf("ProcessBlock: ORPHAN BLOCK, prev=%s\n", pblock->hashPrevBlock.ToString().substr(0,20).c_str());
        auto pblock2 = std::make_shared<CBlock>(*pblock);
        AddOrphanBlock(pblock2);
        unsigned int nEvicted = LimitOrphanBlocks(MAX_ORPHAN_BLOCKS, MAX_ORPHAN_BLOCKS_BYTES);
        if (nEvicted)
            LogPrintf("ProcessBlock: evicted %u orphan block(s) to stay within the orphan limits\n", nEvicted);

        // Ask this guy to fill in what we're missing (headers-first knows what it is missing and fetches it itself)
        if (pfrom && !(HeadersFirstWith(pfrom) && HaveHeaderFor(pblock->hashPrevBlock)))
            pfrom->PushGetBlocks(pindexBest, GetOrphanRoot(pblock2));
        return true;
    }

    // Store to disk
    if (!pblock->AcceptBlock())
        return LogError("ProcessBlock() : AcceptBlock FAILED");

    // Recursively process any orphan blocks that depended on this one
    vector<uint256> vWorkQueue;
    vWorkQueue.push_back(hash);
    for (unsigned int i = 0; i < vWorkQueue.size(); i++)
    {
        uint256 hashPrev = vWorkQueue[i];
        // Take the orphans that were waiting for this block out of the pool first, so the pool's
        // size accounting lives in one place
        for (const auto& pblockOrphan : TakeOrphanBlocksByPrev(hashPrev))
        {
            if (pblockOrphan->AcceptBlock())
                vWorkQueue.push_back(pblockOrphan->GetHash());
        }
    }

    LogPrintf("ProcessBlock: ACCEPTED\n");
    return true;
}








bool CheckDiskSpace(uint64 nAdditionalBytes)
{
    uint64 nFreeBytesAvailable = std::filesystem::space(GetDataDir()).available;

    // Check for nMinDiskSpace bytes (currently 50MB)
    if (nFreeBytesAvailable < nMinDiskSpace + nAdditionalBytes)
    {
        fShutdown = true;
        string strMessage = _("Warning: Disk space is low");
        strMiscWarning = strMessage;
        LogPrintf("*** %s\n", strMessage.c_str());
        uiInterface.ThreadSafeMessageBox(strMessage, "CorgiCoin", CClientUIInterface::OK | CClientUIInterface::ICON_EXCLAMATION | CClientUIInterface::MODAL);
        StartShutdown();
        return false;
    }
    return true;
}

FILE* OpenBlockFile(unsigned int nFile, unsigned int nBlockPos, const char* pszMode)
{
    if ((nFile < 1) || (nFile == static_cast<unsigned int>(-1)))
        return nullptr;
    FILE* file = fopen((GetDataDir() / strprintf("blk%04d.dat", nFile)).string().c_str(), pszMode);
    if (!file)
        return nullptr;
    if (nBlockPos != 0 && !strchr(pszMode, 'a') && !strchr(pszMode, 'w'))
    {
        if (fseek(file, nBlockPos, SEEK_SET) != 0)
        {
            fclose(file);
            return nullptr;
        }
    }
    return file;
}

static unsigned int nCurrentBlockFile = 1;

FILE* AppendBlockFile(unsigned int& nFileRet)
{
    nFileRet = 0;
    while(true)
    {
        FILE* file = OpenBlockFile(nCurrentBlockFile, 0, "ab");
        if (!file)
            return nullptr;
        if (fseek(file, 0, SEEK_END) != 0)
            return nullptr;
        // FAT32 filesize max 4GB, fseek and ftell max 2GB, so we must stay under 2GB
        if (ftell(file) < 0x7F000000 - MAX_SIZE)
        {
            nFileRet = nCurrentBlockFile;
            return file;
        }
        fclose(file);
        nCurrentBlockFile++;
    }
}

bool LoadBlockIndex(bool fAllowNew)
{
    if (fTestNet)
    {
        pchMessageStart[0] = 0xfc;
        pchMessageStart[1] = 0xc1;
        pchMessageStart[2] = 0xb7;
        pchMessageStart[3] = 0xdc;
        // Testnet genesis nBits is 0x1f00ffff; the mainnet pow limit (>>20)
        // is stricter, so without relaxing it here CheckProofOfWork rejects
        // any testnet block whose difficulty falls back to genesis bits
        // (which the pre-fork min-difficulty rule does for every block
        // solved within 2*nTargetSpacing of the previous one)
        bnProofOfWorkLimit = CBigNum(~uint256(0) >> 16);
        hashGenesisBlock = uint256("0xd2a9b071e7c7e37ad65898bb1abafa96934fd4df330d65857992201118c0ba8b");
    }
    if (fRegTest)
    {
        // Distinct magic so a regtest node can never talk to testnet.
        pchMessageStart[0] = 0xfa;
        pchMessageStart[1] = 0xc0;
        pchMessageStart[2] = 0xb6;
        pchMessageStart[3] = 0xda;
        // Target 0x207fffff: about one scrypt hash in two meets it.
        bnProofOfWorkLimit = CBigNum(~uint256(0) >> 1);
        hashGenesisBlock = uint256("0x0807d4f55142e96daa02bf6a1a7e438a4007409b7ae8df8c6e17f794501f819e");
    }

    //
    // Load block index
    //
    CTxDB txdb("cr");
    if (!txdb.LoadBlockIndex())
        return false;
    txdb.Close();
    if (!txdb.vForgotten.empty())
    {
        CTxDB txdbWrite;
        bool fOk = txdbWrite.TxnBegin();
        for (const uint256& hash : txdb.vForgotten)
            fOk = fOk && txdbWrite.EraseBlockIndex(hash);
        if (!fOk || !txdbWrite.TxnCommit())
        {
            txdbWrite.TxnAbort();
            return LogError("LoadBlockIndex() : the entries of blocks that did not reach the disk could not be erased");
        }
    }
    RestorePendingBlocks();

    //
    // Init with genesis block
    //
    if (mapBlockIndex.empty())
    {
        if (!fAllowNew)
            return false;

        // Genesis Block — CorgiCoin v4.0.0.0 (2026 Relaunch)
        // hash (SHA256d) = 9c470b340cab2862451303837e1d3ddfeea9ed2eba2c04d206551654cab0b82d
        // PoW (scrypt)   = 00000ba0883f91d15d5dad3501ac6fec96e35f707df9de04e7941f15685c1a6f
        // merkleRoot     = e1e5bb16b8b4368a267ee1f84a984a8360cca255897a9e1a854a57ce383070a0
        // nTime          = 1774996800 (2026-03-31 22:40:00 UTC)
        // nBits          = 0x1e0ffff0
        // nNonce         = 2580018

        // Genesis block — CorgiCoin 2.0 Relaunch (2026)
        const char* pszTimestamp = "CorgiCoin Relaunch 2026 - The Return of the Short Chain";
        CTransaction txNew;
        txNew.vin.resize(1);
        txNew.vout.resize(1);
        txNew.vin[0].scriptSig = CScript() << 486604799 << CBigNum(4) << vector<unsigned char>((const unsigned char*)pszTimestamp, (const unsigned char*)pszTimestamp + strlen(pszTimestamp));
        txNew.vout[0].nValue = 88 * COIN;
        txNew.vout[0].scriptPubKey = CScript() << ParseHex("040184710fa689ad5023690c80f3a49c8f13f8d45b8c857fbcbc8bc4a8e4d3eb4b10f4d4604fa08dce601aaf0f470216fe1b51850b4acf21b179c45070ac7b03a9") << OP_CHECKSIG;
        CBlock block;
        block.vtx.push_back(std::move(txNew));
        block.hashPrevBlock = 0;
        block.hashMerkleRoot = block.BuildMerkleTree();
        block.nVersion = 1;
        block.nTime    = 1774996800;  // 2026-03-31 22:40:00 UTC
        block.nBits    = 0x1e0ffff0;
        block.nNonce   = 2580018;

        if (fTestNet)
        {
            block.nTime    = 1774996801;  // Testnet: 1 second after mainnet
            block.nBits    = 0x1f00ffff;  // Testnet: easier difficulty
            block.nNonce   = 150043;
        }
        if (fRegTest)
        {
            block.nTime    = 1774996802;  // Regtest: 2 seconds after mainnet
            block.nBits    = 0x207fffff;  // Regtest: minimum difficulty
            block.nNonce   = 0;
        }

        assert(block.GetHash() == hashGenesisBlock);

        // Start new block file
        unsigned int nFile;
        unsigned int nBlockPos;
        if (!block.WriteToDisk(nFile, nBlockPos))
            return LogError("LoadBlockIndex() : writing genesis block to disk failed");
        if (!block.AddToBlockIndex(nFile, nBlockPos))
            return LogError("LoadBlockIndex() : genesis block not accepted");
    }

    // the unspent-output set: opened, and rebuilt from the blocks if it is not the one for this chain (the node runs without it if it cannot be)
    CoinsInit();

    return true;
}



void PrintBlockTree()
{
    // precompute tree structure
    map<CBlockIndex*, vector<CBlockIndex*> > mapNext;
    for (const auto& entry : mapBlockIndex)
    {
        CBlockIndex* pindex = entry.second;
        mapNext[pindex->pprev].push_back(pindex);
        // test
        //while (rand() % 3 == 0)
        //    mapNext[pindex->pprev].push_back(pindex);
    }

    vector<pair<int, CBlockIndex*> > vStack;
    vStack.emplace_back(0, pindexGenesisBlock);

    int nPrevCol = 0;
    while (!vStack.empty())
    {
        int nCol = vStack.back().first;
        CBlockIndex* pindex = vStack.back().second;
        vStack.pop_back();

        // print split or gap
        if (nCol > nPrevCol)
        {
            for (int i = 0; i < nCol-1; i++)
                LogPrintf("| ");
            LogPrintf("|\\\n");
        }
        else if (nCol < nPrevCol)
        {
            for (int i = 0; i < nCol; i++)
                LogPrintf("| ");
            LogPrintf("|\n");
       }
        nPrevCol = nCol;

        // print columns
        for (int i = 0; i < nCol; i++)
            LogPrintf("| ");

        // print item
        CBlock block;
        block.ReadFromDisk(pindex);
        LogPrintf("%d (%u,%u) %s  %s  tx %d",
            pindex->nHeight,
            pindex->nFile,
            pindex->nBlockPos,
            block.GetHash().ToString().substr(0,20).c_str(),
            DateTimeStrFormat("%x %H:%M:%S", block.GetBlockTime()).c_str(),
            (int)block.vtx.size());

        PrintWallets(block);

        // put the main timechain first
        vector<CBlockIndex*>& vNext = mapNext[pindex];
        for (unsigned int i = 0; i < vNext.size(); i++)
        {
            if (vNext[i]->pnext)
            {
                swap(vNext[0], vNext[i]);
                break;
            }
        }

        // iterate children
        for (unsigned int i = 0; i < vNext.size(); i++)
            vStack.emplace_back(nCol+i, vNext[i]);
    }
}

static bool fMempoolLoaded = false;     // a shutdown before the pool was read must not write an empty one over the file

void LoadMempool()
{
    if (!GetBoolArg("-persistmempool", false))
        return;
    CMempoolDB::Contents contents;
    if (std::filesystem::exists(GetDataDir() / "mempool.dat") && !CMempoolDB().Read(contents))
        LogPrintf("mempool.dat is damaged or of another network: starting with an empty pool\n");
    else
    {
        LOCK(cs_main);
        for (const auto& delta : contents.second)
            mempool.PrioritiseTransaction(delta.first, delta.second.first, delta.second.second);

        const int64 nExpired = GetTime() - GetArg("-mempoolexpiry", 72) * 60 * 60;
        std::vector<std::pair<CTransaction, int64> > vWaiting = contents.first;
        // oldest accepted first: a child was accepted no earlier than its parent, so one pass takes nearly everything (without
        // this a long chain stored children first took a pass per link, under cs_main at start-up)
        std::stable_sort(vWaiting.begin(), vWaiting.end(),
                         [](const std::pair<CTransaction, int64>& a, const std::pair<CTransaction, int64>& b) { return a.second < b.second; });
        unsigned int nLoaded = 0;
        CTxDB txdb("r");
        // the file is in no order (and accept times tie within a second): go round until a pass takes nothing, so that a child
        // follows its parent
        for (bool fProgress = true; fProgress && !fRequestShutdown; )
        {
            fProgress = false;
            std::vector<std::pair<CTransaction, int64> > vLater;
            for (auto& item : vWaiting)
            {
                bool fMissingInputs = false;
                if (item.second < nExpired)
                    continue;
                if (item.first.AcceptToMemoryPool(txdb, true, &fMissingInputs))
                {
                    {
                        LOCK(mempool.cs);
                        auto it = mempool.mapEntry.find(item.first.GetHash());
                        if (it != mempool.mapEntry.end())
                            it->second.nTime = item.second;
                    }
                    SyncWithWallets(item.first, nullptr, true);
                    nLoaded++;
                    fProgress = true;
                }
                else if (fMissingInputs)
                    vLater.push_back(item);
            }
            vWaiting.swap(vLater);
        }
        LogPrintf("Loaded %u of %u transactions from mempool.dat\n", nLoaded, (unsigned)contents.first.size());
    }
    fMempoolLoaded = !fRequestShutdown;
}

void DumpMempool()
{
    if (!fMempoolLoaded)
        return;
    CMempoolDB::Contents contents;
    {
        LOCK2(cs_main, mempool.cs);
        for (const auto& item : mempool.mapTx)
        {
            auto it = mempool.mapEntry.find(item.first);
            contents.first.push_back(std::make_pair(item.second, it == mempool.mapEntry.end() ? GetTime() : it->second.nTime));
        }
        contents.second = mempool.mapDeltas;
    }
    if (CMempoolDB().Write(contents))
        LogPrintf("Wrote %u transactions to mempool.dat\n", (unsigned)contents.first.size());
}

bool LoadExternalBlockFile(FILE* fileIn)
{
    int nLoaded = 0;
    {
        LOCK(cs_main);
        CDeferBlockSync defer;      // the blocks of an import wait for the sync of their file, in batches
        try {
            CAutoFile blkdat(fileIn, SER_DISK, CLIENT_VERSION);
            unsigned int nPos = 0;
            while (nPos != static_cast<unsigned int>(-1) && blkdat.good() && !fRequestShutdown)
            {
                unsigned char pchData[65536];
                do {
                    fseek(blkdat, nPos, SEEK_SET);
                    int nRead = fread(pchData, 1, sizeof(pchData), blkdat);
                    if (nRead <= 8)
                    {
                        nPos = static_cast<unsigned int>(-1);
                        break;
                    }
                    void* nFind = memchr(pchData, pchMessageStart[0], nRead+1-sizeof(pchMessageStart));
                    if (nFind)
                    {
                        if (memcmp(nFind, pchMessageStart, sizeof(pchMessageStart))==0)
                        {
                            nPos += (reinterpret_cast<unsigned char*>(nFind) - pchData) + sizeof(pchMessageStart);
                            break;
                        }
                        nPos += (reinterpret_cast<unsigned char*>(nFind) - pchData) + 1;
                    }
                    else
                        nPos += sizeof(pchData) - sizeof(pchMessageStart) + 1;
                } while(!fRequestShutdown);
                if (nPos == static_cast<unsigned int>(-1))
                    break;
                fseek(blkdat, nPos, SEEK_SET);
                try {
                    unsigned int nSize;
                    blkdat >> nSize;
                    if (nSize > 0 && nSize <= MAX_BLOCK_SIZE)
                    {
                        CBlock block;
                        blkdat >> block;
                        if (ProcessBlock(nullptr,&block))
                        {
                            nLoaded++;
                            nPos += 4 + nSize;
                        }
                    }
                }
                catch (const std::exception&) {
                    // One record that cannot be read does not end the import: the search for the next one goes on from here.
                    // (The end of the file does end it: nothing is left to find.)
                    if (feof(blkdat))
                        break;
                    LogPrintf("%s() : a damaged record at offset %u was skipped\n", __PRETTY_FUNCTION__, nPos);
                    blkdat.clear();
                }
            }
        }
        catch (std::exception &e) {
            LogPrintf("%s() : Deserialize or I/O error caught during load\n",
                   __PRETTY_FUNCTION__);
        }
    }
    {
        LOCK(cs_main);
        if (!FlushPendingBlocks())
            LogPrintf("%s() : the last blocks of the file could not be connected\n", __PRETTY_FUNCTION__);
    }
    LogPrintf("Loaded %i blocks from external file\n", nLoaded);
    return nLoaded > 0;
}









//////////////////////////////////////////////////////////////////////////////
//
// CAlert
//

map<uint256, CAlert> mapAlerts;
CCriticalSection cs_mapAlerts;

string GetWarnings(string strFor)
{
    int nPriority = 0;
    string strStatusBar;
    string strRPC;
    if (GetBoolArg("-testsafemode"))
        strRPC = "test";

    // Misc warnings like out of disk space and clock is wrong
    const std::string strMisc = strMiscWarning.get();     // (written by other threads: read once)
    if (!strMisc.empty())
    {
        nPriority = 1000;
        strStatusBar = strMisc;
    }

    // The unspent-output database disagreed with the block index (it decides nothing in this release: the index does)
    if (nPriority < 900 && CoinsCheckFailures() > 0)
    {
        nPriority = 900;
        strStatusBar = strRPC = "Warning: the unspent-output database (chainstate) disagreed with the block index, see COINS CHECK in debug.log. It will be rebuilt at the next start; nothing depends on it in this release.";
    }

    // Longer invalid proof-of-work chain
    if (pindexBest && bnBestInvalidWork > bnBestChainWork + pindexBest->GetBlockWork() * 6)
    {
        nPriority = 2000;
        strStatusBar = strRPC = "WARNING: Displayed transactions may not be correct!  You may need to upgrade, or other nodes may need to upgrade.";
    }

    // Alerts
    {
        LOCK(cs_mapAlerts);
        for (std::pair<const uint256, CAlert>& item : mapAlerts)
        {
            const CAlert& alert = item.second;
            if (alert.AppliesToMe() && alert.nPriority > nPriority)
            {
                nPriority = alert.nPriority;
                strStatusBar = alert.strStatusBar;
            }
        }
    }

    if (strFor == "statusbar")
        return strStatusBar;
    else if (strFor == "rpc")
        return strRPC;
    assert(!"GetWarnings() : invalid parameter");
    return "error";
}

CAlert CAlert::getAlertByHash(const uint256 &hash)
{
    CAlert retval;
    {
        LOCK(cs_mapAlerts);
        auto mi = mapAlerts.find(hash);
        if(mi != mapAlerts.end())
            retval = mi->second;
    }
    return retval;
}

bool CAlert::ProcessAlert()
{
    if (!CheckSignature())
        return false;
    if (!IsInEffect())
        return false;

    {
        LOCK(cs_mapAlerts);
        // Cancel previous alerts
        for (auto mi = mapAlerts.begin(); mi != mapAlerts.end();)
        {
            const CAlert& alert = (*mi).second;
            if (Cancels(alert))
            {
                LogPrintf("cancelling alert %d\n", alert.nID);
                uiInterface.NotifyAlertChanged((*mi).first, ChangeType::CT_DELETED);
                mapAlerts.erase(mi++);
            }
            else if (!alert.IsInEffect())
            {
                LogPrintf("expiring alert %d\n", alert.nID);
                uiInterface.NotifyAlertChanged((*mi).first, ChangeType::CT_DELETED);
                mapAlerts.erase(mi++);
            }
            else
                mi++;
        }

        // Check if this alert has been cancelled
        for (std::pair<const uint256, CAlert>& item : mapAlerts)
        {
            const CAlert& alert = item.second;
            if (alert.Cancels(*this))
            {
                LogPrintf("alert already cancelled by %d\n", alert.nID);
                return false;
            }
        }

        // Add to mapAlerts
        mapAlerts.insert({GetHash(), *this});
        // Notify UI if it applies to me
        if(AppliesToMe())
            uiInterface.NotifyAlertChanged(GetHash(), ChangeType::CT_NEW);
    }

    LogPrintf("accepted alert %d, AppliesToMe()=%d\n", nID, AppliesToMe());
    return true;
}








//////////////////////////////////////////////////////////////////////////////
//
// Messages
//


bool static AlreadyHave(CTxDB& txdb, const CInv& inv)
{
    switch (inv.type)
    {
    case static_cast<int>(MsgType::Tx):
        {
        bool txInMap = false;
            {
            LOCK(mempool.cs);
            txInMap = (mempool.exists(inv.hash));
            }
        return txInMap ||
               mapOrphanTransactions.count(inv.hash) ||
               txdb.ContainsTx(inv.hash);
        }

    case static_cast<int>(MsgType::Block):
        return mapBlockIndex.count(inv.hash) ||
               setRefusedBlocks.count(inv.hash) ||
               mapOrphanBlocks.count(inv.hash);
    }
    // Don't know what it is, just say we already got one
    return true;
}




// The message start string is designed to be unlikely to occur in normal data.
// The characters are rarely used upper ascii, not valid as UTF-8, and produce
// a large 4-byte int at any alignment.
unsigned char pchMessageStart[4] = { 0xc0, 0xc0, 0xc0, 0xc0 }; 


// Answer the queued getdata items while the send buffer has room for the replies.
static void ProcessGetData(CNode* pfrom)
{
    LOCK(cs_main);
    while (!pfrom->vRecvGetData.empty())
    {
        // Don't bother if send buffer is too full to respond anyway
        if (pfrom->SendBufferBytes() >= SendBufferSize())
            break;
        if (fShutdown)
            return;

        const CInv inv = pfrom->vRecvGetData.front();
        pfrom->vRecvGetData.pop_front();
        LogPrint(LOG_NET, "received getdata for: %s\n", inv.ToString().c_str());

        if (inv.type == static_cast<int>(MsgType::Block))
        {
            // Send block from disk
            auto mi = mapBlockIndex.find(inv.hash);
            if (mi != mapBlockIndex.end())
            {
                // -maxuploadtarget: once the target is nearly spent, a peer that asks for old blocks is let go (it can fetch them from
                // someone with bandwidth). New blocks are always sent, whatever the target: a miner's or pool's own block that
                // nobody is given is orphaned. "Old" is measured from the tip's time, not the clock, so the tip of a chain that has
                // not moved for a week is still new.
                int64 nOldSeconds = 7 * 24 * 60 * 60;
                if (fRegTest && mapArgs.count("-testhistoricalblockage"))
                    nOldSeconds = std::max<int64>(1, GetArg("-testhistoricalblockage", nOldSeconds));    // test hook, regtest only
                const bool fHistorical = pindexBest && (*mi).second->GetBlockTime() < pindexBest->GetBlockTime() - nOldSeconds;
                if (fHistorical && UploadTargetReached(true))
                {
                    LogPrintf("upload target reached: not sending an old block to %s, disconnecting\n", pfrom->addr.ToString().c_str());
                    pfrom->fDisconnect = true;
                    return;
                }
                CBlock block;
                // already accepted, so its proof of work was checked: do not pay for it again on every read
                if (!block.ReadFromDisk((*mi).second, true, false))
                {
                    // (a corrupt or missing block file: an empty block is not what the peer asked for)
                    LogPrintf("getdata: ReadFromDisk failed for block %s, not sent\n", inv.hash.ToString().substr(0,20).c_str());
                    continue;
                }
                pfrom->PushMessage("block", block);

                // Trigger them to send a getblocks request for the next batch of inventory
                if (inv.hash == pfrom->hashContinue)
                {
                    // Bypass PushInventory, this must send even if redundant,
                    // and we want it right after the last block so they don't
                    // wait for other stuff first.
                    vector<CInv> vInv;
                    vInv.emplace_back(static_cast<int>(MsgType::Block), hashBestChain);
                    pfrom->PushMessage("inv", vInv);
                    pfrom->hashContinue = 0;
                }
            }
        }
        else if (inv.IsKnownType())
        {
            // Send stream from relay memory
            // pushed outside cs_mapRelay: a push takes the peer's cs_vSend, and cs_mapRelay is taken (relaying a wallet transaction) under cs_wallet,
            // which the message handler takes while it holds a peer's cs_vSend
            CDataStream ssRelay(SER_NETWORK, PROTOCOL_VERSION);
            bool fRelay = false;
            {
                LOCK(cs_mapRelay);
                auto mi = mapRelay.find(inv);
                if (mi != mapRelay.end())
                {
                    ssRelay = (*mi).second;
                    fRelay = true;
                }
            }
            if (fRelay)
                pfrom->PushMessage(inv.GetCommand(), ssRelay);
        }

        // Track requests for our stuff
        Inventory(inv.hash);
    }
}

// The longest user agent (in bytes) a version message may carry before the peer is turned away; what is kept is cut to 256 by SanitizeString.
static const unsigned int MAX_SUBVER_READ = 4096;

// getblocks: each answer walks up to 500 blocks and queues their announcements. A peer gets a burst of MAX_GETBLOCKS_BURST
// and one more a second; the newest request beyond that is kept on the peer and answered when a token is back (an honest
// node does not repeat an identical getblocks, so a dropped one would stall its sync). Not scored, like getheaders. Before,
// 6,000 of them in one write kept the message thread busy for seconds. Called with cs_main held.
static bool TakeGetBlocksToken(CNode* pfrom)
{
    const int64 nNowBlocks = GetTime();
    if (pfrom->nGetBlocksTokensTime == 0)
        pfrom->nGetBlocksTokensTime = nNowBlocks;
    pfrom->dGetBlocksTokens = std::min<double>(MAX_GETBLOCKS_BURST, pfrom->dGetBlocksTokens + (double)(nNowBlocks - pfrom->nGetBlocksTokensTime));
    pfrom->nGetBlocksTokensTime = nNowBlocks;
    if (pfrom->dGetBlocksTokens < 1)
        return false;
    pfrom->dGetBlocksTokens -= 1;
    return true;
}

static void AnswerGetBlocks(CNode* pfrom, CBlockLocator locator, const uint256& hashStop)   // (a copy: GetBlockIndex is not const)
{
    // Find the last block the caller has in the main chain
    CBlockIndex* pindex = locator.GetBlockIndex();

    // Send the rest of the chain
    if (pindex)
        pindex = pindex->pnext;
    int nLimit = 500;
    if (fDebug) LogPrintf("getblocks %d to %s limit %d\n", (pindex ? pindex->nHeight : -1), hashStop.ToString().substr(0,20).c_str(), nLimit);
    for (; pindex; pindex = pindex->pnext)
    {
        if (pindex->GetBlockHash() == hashStop)
        {
            if (fDebug) LogPrintf("  getblocks stopping at %d %s\n", pindex->nHeight, pindex->GetBlockHash().ToString().substr(0,20).c_str());
            break;
        }
        pfrom->PushInventory(CInv(static_cast<int>(MsgType::Block), pindex->GetBlockHash()));
        if (--nLimit <= 0)
        {
            // When this block is requested, we'll send an inv that'll make them
            // getblocks the next batch of inventory.
            if (fDebug) LogPrintf("  getblocks stopping at limit %d %s\n", pindex->nHeight, pindex->GetBlockHash().ToString().substr(0,20).c_str());
            pfrom->hashContinue = pindex->GetBlockHash();
            break;
        }
    }
}

bool static ProcessMessage(CNode* pfrom, string strCommand, CDataStream& vRecv)
{
    static map<CService, CPubKey> mapReuseKey;
    RandAddSeedPerfmon();
    LogDebug("received: %s (%d bytes)\n", strCommand.c_str(), (int)vRecv.size());
    if (fRegTest && mapArgs.count("-dropmessagestest") && GetRand(atoi(mapArgs["-dropmessagestest"])) == 0)
    {
        LogPrintf("dropmessagestest DROPPING RECV MESSAGE\n");
        return true;
    }





    if (strCommand == "version")
    {
        // Each connection can only send one version message
        if (pfrom->nVersion != 0)
        {
            pfrom->Misbehaving(1);
            return false;
        }

        int64 nTime;
        CAddress addrMe;
        CAddress addrFrom;
        uint64 nNonce = 1;
        // A version message that is cut short throws part-way, with nVersion already set: the peer would then pass the "version first" check
        // below (and skip the check on the version number) without having been through any of this. It is turned away instead.
        try
        {
        vRecv >> pfrom->nVersion >> pfrom->nServices >> nTime >> addrMe;
        if (pfrom->nVersion < MIN_PROTO_VERSION)
        {
            // Since February 20, 2012, the protocol is initiated at version 209,
            // and earlier versions are no longer supported
            LogPrintf("partner %s using obsolete version %i; disconnecting\n", pfrom->addr.ToString().c_str(), pfrom->nVersion);
            pfrom->fDisconnect = true;
            return false;
        }

        if (pfrom->nVersion == 10300)
            pfrom->nVersion = 300;
        if (!vRecv.empty())
            vRecv >> addrFrom >> nNonce;
        if (!vRecv.empty())
        {
            // The length is checked before anything is allocated or read: any length the stream could carry (up to 32 MB) used to be
            // allocated and filled first, and then cut to 256 characters below. A real user agent is a few dozen bytes.
            const uint64 nSubVerLen = ReadCompactSize(vRecv);
            if (nSubVerLen > MAX_SUBVER_READ)
                throw std::ios_base::failure("user agent too long");
            std::string strSubVerRead;
            strSubVerRead.resize(nSubVerLen);
            if (nSubVerLen != 0)
                vRecv.read(&strSubVerRead[0], nSubVerLen);
            // from an unauthenticated peer: it goes into getpeerinfo and the log, and a byte that is not valid
            // UTF-8 used to make every getpeerinfo fail for as long as the peer stayed connected.
            // Built aside and stored once: getpeerinfo copies the member while holding only cs_vNodes.
            strSubVerRead = SanitizeString(strSubVerRead);
            LOCK(pfrom->cs_subver);
            pfrom->strSubVer = strSubVerRead;
        }
        if (!vRecv.empty())
            vRecv >> pfrom->nStartingHeight;
        }
        catch (const std::exception&)
        {
            LogPrintf("partner %s sent a version message that is cut short or has an oversize user agent; disconnecting\n", pfrom->addr.ToString().c_str());
            pfrom->nVersion = 0;
            pfrom->fDisconnect = true;
            return false;
        }

        // Dogecoin nodes use the same magic bytes as this chain, so they connect, take a slot, and can never agree on a block.
        // Turn them away by what they call themselves (a different chain's node that hides its name is not caught here).
        if (pfrom->strSubVer.find("Shibetoshi") != std::string::npos || pfrom->strSubVer.find("Dogecoin") != std::string::npos ||
            pfrom->strSubVer.find("dogecoin") != std::string::npos)
        {
            LogPrintf("partner %s is a node of another chain (%s); disconnecting\n", pfrom->addr.ToString().c_str(), pfrom->strSubVer.c_str());
            pfrom->fDisconnect = true;
            return false;
        }

        if (pfrom->fInbound && addrMe.IsRoutable())
        {
            pfrom->addrLocal = addrMe;
            SeenLocal(addrMe);
        }

        // Disconnect if we connected to ourself
        if (nNonce == nLocalHostNonce && nNonce > 1)
        {
            LogPrintf("connected to self at %s, disconnecting\n", pfrom->addr.ToString().c_str());
            pfrom->fDisconnect = true;
            return true;
        }

        // Be shy and don't send version until we hear
        if (pfrom->fInbound)
            pfrom->PushVersion();

        pfrom->fClient = !(pfrom->nServices & NODE_NETWORK);

        // Outbound peers only: the ones we chose. Anyone can connect inbound, and with a handful of them could outvote
        // the few honest outbound peers on what the time is.
        if (!pfrom->fInbound)
            AddTimeData(pfrom->addr, nTime);

        // Change version
        pfrom->PushMessage("verack");
        // tell a peer that understands it what fee rate we want announced (BIP 133), if we want any: -feefilter, in satoshi per kB.
        // Not the relay minimum by default: this node also takes in free transactions of high priority, and a peer must not hide those.
        if (pfrom->nVersion >= FEEFILTER_VERSION && GetArg("-feefilter", 0) > 0)
            pfrom->PushMessage("feefilter", (int64)GetArg("-feefilter", 0));
        pfrom->vSend.SetVersion(min(pfrom->nVersion, PROTOCOL_VERSION));

        if (!pfrom->fInbound)
        {
            // Advertise our address
            if (!fNoListen && !IsInitialBlockDownload())
            {
                CAddress addr = GetLocalAddress(&pfrom->addr);
                if (addr.IsRoutable())
                    pfrom->PushAddress(addr);
            }

            // Get recent addresses
            if (pfrom->fOneShot || pfrom->nVersion >= CADDR_TIME_VERSION || addrman.size() < 1000)
            {
                pfrom->PushMessage("getaddr");
                pfrom->fGetAddr = true;
                pfrom->dAddrTokens += MAX_ADDR_BURST;
            }
            addrman.Good(pfrom->addr);
        } else {
            if (((CNetAddr)pfrom->addr) == (CNetAddr)addrFrom)
            {
                addrman.Add(addrFrom, addrFrom);
                // Only into the "new" table: an inbound peer has told us who it says it is and nothing more. It moves to
                // "tried" when we connect to it ourselves and the handshake completes (the outbound branch above).
                // Marking it tried here let one host with many addresses fill the tried table with unchecked peers.
            }
        }

        // Ask the first connected node for block updates, and also any peer
        // that advertises a taller chain than ours. Without the latter, a
        // node that reconnects to a longer fork (e.g. after a network split)
        // never requests it and stays on the shorter chain until someone
        // mines a new block on top -- which on an idle chain can be hours.
        // nStartingHeight is self-reported, but the worst a lying peer gets
        // is one getblocks round trip; all blocks are still fully validated.
        static int nAskedForBlocks = 0;
        size_t nPeers;
        {
            LOCK(cs_vNodes);        // the socket thread erases from vNodes under it
            nPeers = vNodes.size();
        }
        if (!pfrom->fClient && !pfrom->fOneShot &&
            (pfrom->nVersion < NOBLKS_VERSION_START ||
             pfrom->nVersion >= NOBLKS_VERSION_END) &&
             (nAskedForBlocks < 1 || nPeers <= 1 || pfrom->nStartingHeight > nBestHeight) &&
             !HeadersFirstWith(pfrom))    // headers-first asks for headers instead, from SendMessages (of a peer that speaks it)
        {
            nAskedForBlocks++;
            pfrom->PushGetBlocks(pindexBest, uint256(0));
        }

        pfrom->fSuccessfullyConnected = true;

        LogPrintf("receive version message: version %d, blocks=%d, us=%s, them=%s, peer=%s\n", pfrom->nVersion, pfrom->nStartingHeight, addrMe.ToString().c_str(), addrFrom.ToString().c_str(), pfrom->addr.ToString().c_str());

        cPeerBlockCounts.input(pfrom->nStartingHeight);
    }


    else if (pfrom->nVersion == 0)
    {
        // Must have a version message before anything else
        pfrom->Misbehaving(1);
        return false;
    }


    else if (strCommand == "feefilter")
    {
        int64 nFilter = 0;
        vRecv >> nFilter;
        // only from a peer that said it speaks it, and only a sane number
        if (pfrom->nVersion >= FEEFILTER_VERSION && nFilter >= 0 && nFilter <= MAX_MONEY)
            pfrom->nMinFeeFilter = nFilter;
    }

    else if (strCommand == "verack")
    {
        pfrom->vRecv.SetVersion(min(pfrom->nVersion, PROTOCOL_VERSION));
    }


    else if (strCommand == "addr")
    {
        vector<CAddress> vAddr;
        vRecv >> vAddr;

        // Don't want addr from older versions unless seeding
        if (pfrom->nVersion < CADDR_TIME_VERSION && addrman.size() > 1000)
            return true;
        if (vAddr.size() > 1000)
        {
            pfrom->Misbehaving(20);
            return LogError("message addr size() = %d", (int)vAddr.size());
        }

        // Addresses are taken at a limited rate: a burst of MAX_ADDR_BURST, then one every ten seconds (and a burst more for the
        // answer to our getaddr). The rest are ignored: a peer cannot make this node relay or store them as fast as it can send.
        const int64 nTimeNow = GetTime();
        if (pfrom->dAddrTokens < MAX_ADDR_BURST)
            pfrom->dAddrTokens = std::min<double>(MAX_ADDR_BURST, pfrom->dAddrTokens + std::max<int64>(0, nTimeNow - pfrom->nAddrTokensLast) * 0.1);
        pfrom->nAddrTokensLast = nTimeNow;

        // Store the new addresses
        vector<CAddress> vAddrOk;
        int64 nNow = GetAdjustedTime();
        int64 nSince = nNow - 10 * 60;
        for (CAddress& addr : vAddr)
        {
            if (fShutdown)
                return true;
            if (pfrom->dAddrTokens < 1.0)
                break;
            pfrom->dAddrTokens -= 1.0;
            if (addr.nTime <= 100000000 || addr.nTime > nNow + 10 * 60)
                addr.nTime = nNow - 5 * 24 * 60 * 60;
            pfrom->AddAddressKnown(addr);
            bool fReachable = IsReachable(addr);
            if (addr.nTime > nSince && !pfrom->fGetAddr && vAddr.size() <= 10 && addr.IsRoutable())
            {
                // Relay to a limited number of other nodes
                {
                    LOCK(cs_vNodes);
                    // Use deterministic randomness to send to the same nodes for 24 hours
                    // at a time so the setAddrKnowns of the chosen nodes prevent repeats
                    static uint256 hashSalt;
                    if (hashSalt == 0)
                        hashSalt = GetRandHash();
                    uint64 hashAddr = addr.GetHash();
                    uint256 hashRand = hashSalt ^ (hashAddr<<32) ^ ((GetTime()+hashAddr)/(24*60*60));
                    hashRand = Hash(BEGIN(hashRand), END(hashRand));
                    multimap<uint256, CNode*> mapMix;
                    for (CNode* pnode : vNodes)
                    {
                        if (pnode->nVersion < CADDR_TIME_VERSION)
                            continue;
                        unsigned int nPointer;
                        memcpy(&nPointer, &pnode, sizeof(nPointer));
                        uint256 hashKey = hashRand ^ nPointer;
                        hashKey = Hash(BEGIN(hashKey), END(hashKey));
                        mapMix.insert({hashKey, pnode});
                    }
                    int nRelayNodes = fReachable ? 2 : 1; // limited relaying of addresses outside our network(s)
                    for (auto mi = mapMix.begin(); mi != mapMix.end() && nRelayNodes-- > 0; ++mi)
                        ((*mi).second)->PushAddress(addr);
                }
            }
            // Do not store addresses outside our network
            if (fReachable)
                vAddrOk.push_back(addr);
        }
        addrman.Add(vAddrOk, pfrom->addr, 2 * 60 * 60);
        if (vAddr.size() < 1000)
            pfrom->fGetAddr = false;
        if (pfrom->fOneShot)
            pfrom->fDisconnect = true;
    }


    else if (strCommand == "inv")
    {
        vector<CInv> vInv;
        vRecv >> vInv;
        if (vInv.size() > 50000)
        {
            pfrom->Misbehaving(20);
            return LogError("message inv size() = %d", (int)vInv.size());
        }

        // find last block in inv vector
        unsigned int nLastBlock = static_cast<unsigned int>(-1);
        for (unsigned int nInv = 0; nInv < vInv.size(); nInv++) {
            if (vInv[vInv.size() - 1 - nInv].type == static_cast<int>(MsgType::Block)) {
                nLastBlock = vInv.size() - 1 - nInv;
                break;
            }
        }
        CTxDB txdb("r");
        for (unsigned int nInv = 0; nInv < vInv.size(); nInv++)
        {
            const CInv &inv = vInv[nInv];

            if (fShutdown)
                return true;
            pfrom->AddInventoryKnown(inv);

            bool fAlreadyHave = AlreadyHave(txdb, inv);
            LogDebug("  got inventory: %s  %s\n", inv.ToString().c_str(), fAlreadyHave ? "have" : "new");

            if (!fAlreadyHave)
                pfrom->AskFor(inv);
            else if (inv.type == static_cast<int>(MsgType::Block) && mapOrphanBlocks.count(inv.hash)) {
                pfrom->PushGetBlocks(pindexBest, GetOrphanRoot(mapOrphanBlocks[inv.hash]));
            } else if (nInv == nLastBlock) {
                // In case we are on a very long side-chain, it is possible that we already have
                // the last block in an inv bundle sent in response to getblocks. Try to detect
                // this situation and push another getblocks to continue.
                // (find(), not operator[]: AlreadyHave is also true for a block that was refused and is in no index, and operator[] would
                // put a null entry in the index for it, which the next ProcessBlock of that block reads)
                std::map<uint256, CBlockIndex*>::iterator miLast = mapBlockIndex.find(inv.hash);
                if (miLast != mapBlockIndex.end())
                {
                    pfrom->PushGetBlocks(miLast->second, uint256(0));
                    LogDebug("force request: %s\n", inv.ToString().c_str());
                }
            }

            // Track requests for our stuff
            Inventory(inv.hash);
        }
    }


    else if (strCommand == "getdata")
    {
        vector<CInv> vInv;
        vRecv >> vInv;
        if (vInv.size() > 50000)
        {
            pfrom->Misbehaving(20);
            return LogError("message getdata size() = %d", (int)vInv.size());
        }

        LogPrint(LOG_NET, "received getdata (%d invsz)\n", (int)vInv.size());

        // Queue the request and answer as much as the send buffer takes. The rest is answered as it drains
        // (ProcessMessages), and nothing newer from this peer is read until then, so replies stay in order. One message
        // of 50000 items used to be answered to the end at once: every block read from disk and queued in memory, under
        // cs_main, however slowly the peer read.
        if (pfrom->vRecvGetData.size() + vInv.size() > MAX_GETDATA_QUEUE)
        {
            pfrom->Misbehaving(20);
            return LogError("getdata queue of %u items is full", (unsigned int)pfrom->vRecvGetData.size());
        }
        pfrom->vRecvGetData.insert(pfrom->vRecvGetData.end(), vInv.begin(), vInv.end());
        ProcessGetData(pfrom);
    }


    else if (strCommand == "getblocks")
    {
        CBlockLocator locator;
        uint256 hashStop;
        vRecv >> locator >> hashStop;
        if (locator.Size() > MAX_LOCATOR_SZ)
        {
            pfrom->Misbehaving(20);
            return LogError("getblocks locator size = %u", (unsigned)locator.Size());
        }

        if (!TakeGetBlocksToken(pfrom))
        {
            // kept, not dropped: the newest refused request is answered when a token is back (see SendMessages)
            pfrom->fGetBlocksPending = true;
            pfrom->vGetBlocksPendingHave = locator.GetHave();
            pfrom->hashGetBlocksPendingStop = hashStop;
            if (!pfrom->fGetBlocksThrottleLogged)
                LogPrintf("getblocks from %s not answered yet: too many too fast (further ones are not logged)\n", pfrom->addr.ToString().c_str());
            pfrom->fGetBlocksThrottleLogged = true;
            return true;
        }
        // an answered request is newer than one still waiting: that one is moot
        pfrom->fGetBlocksPending = false;
        pfrom->vGetBlocksPendingHave.clear();
        AnswerGetBlocks(pfrom, locator, hashStop);
    }


    else if (strCommand == "getheaders")
    {
        CBlockLocator locator;
        uint256 hashStop;
        vRecv >> locator >> hashStop;
        if (locator.Size() > MAX_LOCATOR_SZ)
        {
            pfrom->Misbehaving(20);
            return LogError("getheaders locator size = %u", (unsigned)locator.Size());
        }
        {
            // Each answer reads up to 2000 headers (from disk for the merged-mined ones). A peer gets a burst of 100 and one more a second:
            // an honest node that is syncing asks about once a second at the most (it waits for each answer), and a long chain is still
            // fetched at 2000 headers a second. Beyond that the request is not answered, and not scored (a slow link is not a fault).
            const int64 nNowHeaders = GetTime();
            if (pfrom->nGetHeadersTokensTime == 0)
                pfrom->nGetHeadersTokensTime = nNowHeaders;
            pfrom->dGetHeadersTokens = std::min<double>(MAX_GETHEADERS_BURST, pfrom->dGetHeadersTokens + (double)(nNowHeaders - pfrom->nGetHeadersTokensTime));
            pfrom->nGetHeadersTokensTime = nNowHeaders;
            if (pfrom->dGetHeadersTokens < 1)
            {
                LogPrintf("getheaders from %s not answered: too many too fast\n", pfrom->addr.ToString().c_str());
                return true;
            }
            pfrom->dGetHeadersTokens -= 1;
        }

        CBlockIndex* pindex = nullptr;
        if (locator.IsNull())
        {
            // If locator is null, return the hashStop block
            auto mi = mapBlockIndex.find(hashStop);
            if (mi == mapBlockIndex.end())
                return true;
            pindex = (*mi).second;
        }
        else
        {
            // Find the last block the caller has in the main chain
            pindex = locator.GetBlockIndex();
            if (pindex)
                pindex = pindex->pnext;
        }

        vector<CBlock> vHeaders;
        int nLimit = 2000;
        LogPrintf("getheaders %d to %s\n", (pindex ? pindex->nHeight : -1), hashStop.ToString().substr(0,20).c_str());
        for (; pindex; pindex = pindex->pnext)
        {
            if (IsAuxPowVersion(pindex->nVersion))
            {
                // GetBlockHeader() does not carry the AuxPoW proof (CBlockIndex keeps
                // only the on-disk position, not the CAuxPow object), and serializing
                // an AuxPoW-versioned header with none attached is now a hard error
                // (see CBlock::SerializationOp). CBlock::ReadFromDisk(pindex, false)
                // knows to go to disk for this case; use it instead of the shortcut.
                CBlock block;
                if (!block.ReadFromDisk(pindex, false, false))
                {
                    LogPrintf("getheaders : ReadFromDisk failed for %s, stopping\n", pindex->GetBlockHash().ToString().substr(0,20).c_str());
                    break;
                }
                vHeaders.push_back(block);
            }
            else
                vHeaders.push_back(pindex->GetBlockHeader());
            if (--nLimit <= 0 || pindex->GetBlockHash() == hashStop)
                break;
        }
        pfrom->PushMessage("headers", vHeaders);
    }


    else if (strCommand == "headers")
    {
        ProcessHeadersMessage(pfrom, vRecv);
    }


    else if (strCommand == "tx")
    {
        vector<uint256> vWorkQueue;
        vector<uint256> vEraseQueue;
        CDataStream vMsg(vRecv);
        CTxDB txdb("r");
        CTransaction tx;
        vRecv >> tx;

        CInv inv(static_cast<int>(MsgType::Tx), tx.GetHash());
        pfrom->AddInventoryKnown(inv);

        bool fMissingInputs = false;
        if (tx.AcceptToMemoryPool(txdb, true, &fMissingInputs))
        {
            SyncWithWallets(tx, nullptr, true);
            // relayed as the transaction serializes, not as the message came in: padding after a valid transaction was stored in the
            // relay map and sent to every peer that asked, and by each of them on
            RelayMessage(inv, tx);
            mapAlreadyAskedFor.erase(inv);
            vWorkQueue.push_back(inv.hash);
            vEraseQueue.push_back(inv.hash);

            std::set<CService> setBadSenders;       // sent an orphan that proved invalid: the rest of theirs is not checked
            // Recursively process any orphan transactions that depended on this one
            for (unsigned int i = 0; i < vWorkQueue.size(); i++)
            {
                uint256 hashPrev = vWorkQueue[i];
                // find(), not operator[]: that added an empty entry to the map for the hash of every accepted transaction,
                // for ever
                auto itByPrev = mapOrphanTransactionsByPrev.find(hashPrev);
                if (itByPrev == mapOrphanTransactionsByPrev.end())
                    continue;
                unsigned int nChecked = 0;
                for (const auto& orphanItem : itByPrev->second)
                {
                    const CDataStream& vMsg = *orphanItem.second;
                    CTransaction tx;
                    CDataStream(vMsg) >> tx;
                    CInv inv(static_cast<int>(MsgType::Tx), tx.GetHash());
                    const auto itSender = mapOrphanSender.find(inv.hash);
                    const CService addrSender = itSender == mapOrphanSender.end() ? CService() : itSender->second;
                    // each check can cost a signature verification per input: not as many of them as a sender cares to queue up
                    if (++nChecked > MAX_ORPHAN_CHILDREN_CHECKED || setBadSenders.count(addrSender))
                    {
                        vEraseQueue.push_back(inv.hash);
                        continue;
                    }
                    bool fMissingInputs2 = false;

                    if (tx.AcceptToMemoryPool(txdb, true, &fMissingInputs2))
                    {
                        LogPrintf("   accepted orphan tx %s\n", inv.hash.ToString().substr(0,10).c_str());
                        SyncWithWallets(tx, nullptr, true);
                        RelayMessage(inv, tx);
                        mapAlreadyAskedFor.erase(inv);
                        vWorkQueue.push_back(inv.hash);
                        vEraseQueue.push_back(inv.hash);
                    }
                    else if (!fMissingInputs2)
                    {
                        // invalid orphan
                        vEraseQueue.push_back(inv.hash);
                        LogPrintf("   removed invalid orphan tx %s\n", inv.hash.ToString().substr(0,10).c_str());
                        if (tx.nDoS > 0 && itSender != mapOrphanSender.end())
                        {
                            setBadSenders.insert(addrSender);
                            LOCK(cs_vNodes);
                            for (CNode* pnode : vNodes)
                                if ((CService)pnode->addr == addrSender)
                                    pnode->Misbehaving(tx.nDoS);
                        }
                    }
                }
            }

            for (uint256 hash : vEraseQueue)
                EraseOrphanTx(hash);
        }
        else if (fMissingInputs)
        {
            if (CountOrphansFrom(pfrom->addr) < MAX_ORPHANS_PER_PEER && AddOrphanTx(vMsg))
                mapOrphanSender[inv.hash] = pfrom->addr;

            // DoS prevention: do not allow mapOrphanTransactions to grow unbounded
            unsigned int nEvicted = LimitOrphanTxSize(MAX_ORPHAN_TRANSACTIONS);
            if (nEvicted > 0)
                LogPrintf("mapOrphan overflow, removed %u tx\n", nEvicted);
        }
        if (tx.nDoS) pfrom->Misbehaving(tx.nDoS);
    }


    else if (strCommand == "block")
    {
        CBlock block;
        vRecv >> block;

        LogPrintf("received block %s\n", block.GetHash().ToString().substr(0,20).c_str());

        CInv inv(static_cast<int>(MsgType::Block), block.GetHash());
        pfrom->AddInventoryKnown(inv);

        bool fProcessed;
        {
            CDeferBlockSync defer;      // during the initial download the block may wait for the sync of its file
            fProcessed = ProcessBlock(pfrom, &block);
        }
        HeadersFirstBlockArrived(pfrom, inv.hash);      // after validation: a bad copy must not cancel another peer's request for the good one
        if (fProcessed)
            mapAlreadyAskedFor.erase(inv);
        else if (block.fBadAuxProof)
        {
            // The merged-mining proof was bad, but the hash does not cover the proof: a copy of this block with a good one may
            // exist. Do not sit out the two-minute retry delay for a block this peer spoiled: ask the next peer that told us of it.
            mapAlreadyAskedFor.erase(inv);
            LOCK(cs_vNodes);
            for (CNode* pnode : vNodes)
            {
                if (pnode == pfrom)
                    continue;
                bool fQueued = false;
                for (auto it = pnode->mapAskFor.begin(); it != pnode->mapAskFor.end(); )
                {
                    if (!(it->second < inv) && !(inv < it->second))   // CInv has only operator<
                    {
                        it = pnode->mapAskFor.erase(it);
                        fQueued = true;
                    }
                    else
                        ++it;
                }
                if (fQueued)
                    pnode->AskFor(inv);
            }
        }
        if (block.nDoS) pfrom->Misbehaving(block.nDoS);
    }


    else if (strCommand == "getaddr")
    {
        if (pfrom->fSentAddr)
            return true;        // answered once a connection: each answer draws on the whole address table
        pfrom->fSentAddr = true;
        pfrom->vAddrToSend.clear();
        vector<CAddress> vAddr = addrman.GetAddr();
        for (const CAddress &addr : vAddr)
            pfrom->PushAddress(addr);
    }


    else if (strCommand == "checkorder")
    {
        uint256 hashReply;
        vRecv >> hashReply;

        if (!GetBoolArg("-allowreceivebyip"))
        {
            pfrom->PushMessage("reply", hashReply, static_cast<int>(2), string(""));
            return true;
        }

        CWalletTx order;
        vRecv >> order;

        /// we have a chance to check the order here

        // Keep giving the same key to the same ip until they use it
        if (!mapReuseKey.count(pfrom->addr))
            pwalletMain->GetKeyFromPool(mapReuseKey[pfrom->addr], true);

        // Send back approval of order and pubkey to use
        CScript scriptPubKey;
        scriptPubKey << mapReuseKey[pfrom->addr] << OP_CHECKSIG;
        pfrom->PushMessage("reply", hashReply, static_cast<int>(0), scriptPubKey);
    }


    else if (strCommand == "reply")
    {
        uint256 hashReply;
        vRecv >> hashReply;

        CRequestTracker tracker;
        {
            LOCK(pfrom->cs_mapRequests);
            auto mi = pfrom->mapRequests.find(hashReply);
            if (mi != pfrom->mapRequests.end())
            {
                tracker = (*mi).second;
                pfrom->mapRequests.erase(mi);
            }
        }
        if (!tracker.IsNull())
            tracker.fn(tracker.param1, vRecv);
    }


    else if (strCommand == "ping")
    {
        if (pfrom->nVersion > BIP0031_VERSION)
        {
            uint64 nonce = 0;
            vRecv >> nonce;
            // Echo the message back with the nonce. This allows for two useful features:
            //
            // 1) A remote node can quickly check if the connection is operational
            // 2) Remote nodes can measure the latency of the network thread. If this node
            //    is overloaded it won't respond to pings quickly and the remote node can
            //    avoid sending us more work, like chain download requests.
            //
            // The nonce stops the remote getting confused between different pings: without
            // it, if the remote node sends a ping once per second and this node takes 5
            // seconds to respond to each, the 5th ping the remote sends would appear to
            // return very quickly.
            pfrom->PushMessage("pong", nonce);
        }
    }


    else if (strCommand == "pong")
    {
        // BIP31: match the echoed nonce against our outstanding ping and
        // record the round-trip time. Mismatches are ignored, not punished:
        // a peer may legitimately answer a ping we've since superseded.
        int64 nTimeReceived = GetTimeMicros();
        uint64 nonce = 0;
        if (vRecv.size() >= sizeof(nonce))
        {
            vRecv >> nonce;
            if (pfrom->nPingNonceSent != 0 && nonce == pfrom->nPingNonceSent)
            {
                int64 nRtt = nTimeReceived - pfrom->nPingUsecStart;
                if (nRtt >= 0)
                {
                    pfrom->nPingUsecTime = nRtt;
                    pfrom->nMinPingUsecTime = std::min<int64>(pfrom->nMinPingUsecTime.load(), nRtt);
                }
                pfrom->nPingNonceSent = 0;
            }
            else if (pfrom->nPingNonceSent != 0)
                LogPrint(LOG_NET, "pong nonce mismatch from %s\n", pfrom->addr.ToString().c_str());
        }
    }


    else if (strCommand == "alert")
    {
        // Retired. Alerts were signed with a key that is not secret, every one cost a signature check, and they could put
        // any text in the status bar of every node. The message is read and dropped: not parsed, not checked, not relayed.
        LogPrint(LOG_NET, "ignoring an alert from %s (alerts are retired)\n", pfrom->addr.ToString().c_str());
    }


    else
    {
        // Ignore unknown commands for extensibility
    }


    // Update the last seen time for this node's address
    if (pfrom->fNetworkNode)
        if (strCommand == "version" || strCommand == "addr" || strCommand == "inv" || strCommand == "getdata" || strCommand == "ping")
            AddressCurrentlyConnected(pfrom->addr);


    return true;
}

bool ProcessMessages(CNode* pfrom)
{
    CDataStream& vRecv = pfrom->vRecv;

    // Answers owed from an earlier getdata come first, and until they are done nothing newer from this peer is read
    if (!pfrom->vRecvGetData.empty())
        ProcessGetData(pfrom);
    if (!pfrom->vRecvGetData.empty())
        return true;

    if (vRecv.empty())
        return true;

    //
    // Message format
    //  (4) message start
    //  (12) command
    //  (4) size
    //  (4) checksum
    //  (x) data
    //

    while(true)
    {
        // A peer that is being disconnected (it was banned, say) is not read any further
        if (pfrom->fDisconnect)
            break;
        // Don't bother if send buffer is too full to respond anyway
        if (pfrom->SendBufferBytes() >= SendBufferSize())
            break;
        // this maintains the order of responses
        if (!pfrom->vRecvGetData.empty())
            break;

        // Scan for message start
        auto pstart = search(vRecv.begin(), vRecv.end(), BEGIN(pchMessageStart), END(pchMessageStart));
        int nHeaderSize = vRecv.GetSerializeSize(CMessageHeader());
        if (vRecv.end() - pstart < nHeaderSize)
        {
            if (static_cast<int>(vRecv.size()) > nHeaderSize)
            {
                LogPrintf("\n\nPROCESSMESSAGE MESSAGESTART NOT FOUND\n\n");
                vRecv.erase(vRecv.begin(), vRecv.end() - nHeaderSize);
            }
            break;
        }
        if (pstart - vRecv.begin() > 0)
            LogPrintf("\n\nPROCESSMESSAGE SKIPPED %d BYTES\n\n", (int)(pstart - vRecv.begin()));
        vRecv.erase(vRecv.begin(), pstart);

        // Read header
        vector<char> vHeaderSave(vRecv.begin(), vRecv.begin() + nHeaderSize);
        CMessageHeader hdr;
        vRecv >> hdr;
        if (!hdr.IsValid())
        {
            LogPrintf("\n\nPROCESSMESSAGE: ERRORS IN HEADER %s\n\n\n", SanitizeString(hdr.GetCommand(), 12).c_str());      // what a peer sent: no control characters into the log
            continue;
        }
        string strCommand = hdr.GetCommand();

        // Message size
        unsigned int nMessageSize = hdr.nMessageSize;
        if (nMessageSize > MAX_SIZE)
        {
            LogPrintf("ProcessMessages(%s, %u bytes) : nMessageSize > MAX_SIZE\n", strCommand.c_str(), nMessageSize);
            continue;
        }
        if (nMessageSize > vRecv.size())
        {
            // Rewind and wait for rest of message
            vRecv.insert(vRecv.begin(), vHeaderSave.begin(), vHeaderSave.end());
            break;
        }

        // Checksum
        uint256 hash = Hash(vRecv.begin(), vRecv.begin() + nMessageSize);
        unsigned int nChecksum = 0;
        memcpy(&nChecksum, &hash, sizeof(nChecksum));
        if (nChecksum != hdr.nChecksum)
        {
            LogPrintf("ProcessMessages(%s, %u bytes) : CHECKSUM ERROR nChecksum=%08x hdr.nChecksum=%08x\n",
               strCommand.c_str(), nMessageSize, nChecksum, hdr.nChecksum);
            continue;
        }

        // Copy message to its own buffer
        CDataStream vMsg(vRecv.begin(), vRecv.begin() + nMessageSize, vRecv.nType, vRecv.nVersion);
        vRecv.ignore(nMessageSize);

        // Process message
        bool fRet = false;
        try
        {
            {
                LOCK(cs_main);
                fRet = ProcessMessage(pfrom, strCommand, vMsg);
            }
            if (fShutdown)
                return true;
        }
        catch (std::ios_base::failure& e)
        {
            if (strstr(e.what(), "end of data"))
            {
                // Allow exceptions from underlength message on vRecv
                LogPrintf("ProcessMessages(%s, %u bytes) : Exception '%s' caught, normally caused by a message being shorter than its stated length\n", strCommand.c_str(), nMessageSize, e.what());
                pfrom->Misbehaving(1);       // small: an honest peer of another version must not reach the ban score by it
            }
            else if (strstr(e.what(), "size too large"))
            {
                // Allow exceptions from overlong size
                LogPrintf("ProcessMessages(%s, %u bytes) : Exception '%s' caught\n", strCommand.c_str(), nMessageSize, e.what());
                pfrom->Misbehaving(10);
            }
            else
            {
                PrintExceptionContinue(&e, "ProcessMessages()");
            }
        }
        catch (std::exception& e) {
            PrintExceptionContinue(&e, "ProcessMessages()");
        } catch (...) {
            PrintExceptionContinue(nullptr, "ProcessMessages()");
        }

        if (!fRet)
            LogPrintf("ProcessMessage(%s, %u bytes) FAILED\n", strCommand.c_str(), nMessageSize);
    }

    vRecv.Compact();
    return true;
}


bool SendMessages(CNode* pto, bool fSendTrickle)
{
    TRY_LOCK(cs_main, lockMain);
    if (lockMain) {
        // Don't send anything until we get their version message
        if (pto->nVersion == 0)
            return true;

        HeadersFirstSendMessages(pto);

        // A getblocks that was refused for want of a token is answered once one is back
        if (pto->fGetBlocksPending && TakeGetBlocksToken(pto))
        {
            pto->fGetBlocksPending = false;
            CBlockLocator locator(pto->vGetBlocksPendingHave);
            pto->vGetBlocksPendingHave.clear();
            AnswerGetBlocks(pto, locator, pto->hashGetBlocksPendingStop);
        }

        // Ping: BIP31-capable peers get a nonce'd ping every
        // PING_INTERVAL_SECONDS (or on demand via the `ping` RPC) so we can
        // measure latency. Only one ping is outstanding at a time. Pre-BIP31
        // peers keep the old idle keep-alive.
        int64 nNowMicros = GetTimeMicros();
        if (pto->nVersion > BIP0031_VERSION)
        {
            bool fPingDue = pto->fPingQueued ||
                (pto->nPingNonceSent == 0 && pto->nPingUsecStart + PING_INTERVAL_SECONDS * 1000000 < nNowMicros);
            if (fPingDue)
            {
                uint64 nonce = 0;
                while (nonce == 0)
                    GetRandBytes(reinterpret_cast<unsigned char*>(&nonce), sizeof(nonce));
                pto->fPingQueued = false;
                pto->nPingNonceSent = nonce;
                pto->nPingUsecStart = nNowMicros;
                pto->PushMessage("ping", nonce);
            }
        }
        else if (pto->nLastSend && GetTime() - pto->nLastSend > 30 * 60 && pto->SendBufferBytes() == 0)
        {
            pto->PushMessage("ping");
        }

        // Resend wallet transactions that haven't gotten in a block yet
        ResendWalletTransactions();

        // Address refresh broadcast
        static int64 nLastRebroadcast;
        if (!IsInitialBlockDownload() && (GetTime() - nLastRebroadcast > 24 * 60 * 60))
        {
            // Outside cs_vNodes, which is only tried (this thread holds pto's cs_vSend; see TryCopyNodesAddRef): when it is busy the
            // refresh is made on the next pass
            std::vector<CNode*> vNodesCopy;
            if (TryCopyNodesAddRef(vNodesCopy))
            {
                for (CNode* pnode : vNodesCopy)
                {
                    // Periodically clear setAddrKnown to allow refresh broadcasts
                    if (nLastRebroadcast)
                        pnode->setAddrKnown.clear();

                    // Rebroadcast our address
                    if (!fNoListen)
                    {
                        CAddress addr = GetLocalAddress(&pnode->addr);
                        if (addr.IsRoutable())
                            pnode->PushAddress(addr);
                    }
                }
                ReleaseNodes(vNodesCopy);
                nLastRebroadcast = GetTime();
            }
        }

        //
        // Message: addr
        //
        if (fSendTrickle)
        {
            vector<CAddress> vAddr;
            vAddr.reserve(pto->vAddrToSend.size());
            for (const CAddress& addr : pto->vAddrToSend)
            {
                // returns true if wasn't already contained in the set
                if (pto->setAddrKnown.insert(addr).second)
                {
                    vAddr.push_back(addr);
                    // receiver rejects addr messages larger than 1000
                    if (vAddr.size() >= 1000)
                    {
                        pto->PushMessage("addr", vAddr);
                        vAddr.clear();
                    }
                }
            }
            pto->vAddrToSend.clear();
            if (!vAddr.empty())
                pto->PushMessage("addr", vAddr);
        }


        //
        // Message: inventory
        //
        vector<CInv> vInv;
        vector<CInv> vInvWait;
        // 1/4 of tx invs blast to all immediately, except our own, which always trickle. The wallet is asked before cs_inventory is taken:
        // it is held by callers that relay (cs_wallet, then a peer's cs_inventory). One queued after this look waits for the next pass.
        static uint256 hashSalt;
        if (hashSalt == 0)
            hashSalt = GetRandHash();
        const auto fBlast = [](const uint256& hash) {
            uint256 hashRand = hash ^ hashSalt;
            hashRand = Hash(BEGIN(hashRand), END(hashRand));
            return (hashRand & 3) == 0;
        };
        std::set<uint256> setOtherBlast;        // to be announced at once: they blast, and are not ours
        if (!fSendTrickle)
        {
            std::vector<uint256> vAsk;
            {
                LOCK(pto->cs_inventory);
                for (const CInv& inv : pto->vInventoryToSend)
                    if (inv.type == static_cast<int>(MsgType::Tx) && !pto->setInventoryKnown.count(inv) && fBlast(inv.hash))
                        vAsk.push_back(inv.hash);
            }
            for (const uint256& hash : vAsk)
            {
                CWalletTx wtx;
                if (!GetTransaction(hash, wtx) || !wtx.fFromMe)
                    setOtherBlast.insert(hash);
            }
        }
        {
            LOCK(pto->cs_inventory);
            vInv.reserve(pto->vInventoryToSend.size());
            vInvWait.reserve(pto->vInventoryToSend.size());
            for (const CInv& inv : pto->vInventoryToSend)
            {
                if (pto->setInventoryKnown.count(inv))
                    continue;

                // trickle out tx inv to protect privacy
                if (inv.type == static_cast<int>(MsgType::Tx) && !fSendTrickle)
                {
                    if (!setOtherBlast.count(inv.hash))
                    {
                        vInvWait.push_back(inv);
                        continue;
                    }
                }

                // a transaction that pays less per kB than this peer asked for is not announced to it
                if (inv.type == static_cast<int>(MsgType::Tx) && pto->nMinFeeFilter > 0)
                {
                    LOCK(mempool.cs);
                    auto itEntry = mempool.mapEntry.find(inv.hash);
                    // (an entry put back after a reorganisation has no fee worked out: it reads 0, and is announced as before)
                    if (itEntry != mempool.mapEntry.end() && itEntry->second.fFeeKnown &&
                        (double)itEntry->second.nFee * 1000.0 / std::max<unsigned int>(1, itEntry->second.nSize) < (double)pto->nMinFeeFilter)
                        continue;
                }

                // returns true if wasn't already contained in the set
                if (pto->setInventoryKnown.insert(inv).second)
                {
                    vInv.push_back(inv);
                    if (vInv.size() >= 1000)
                    {
                        pto->PushMessage("inv", vInv);
                        vInv.clear();
                    }
                }
            }
            pto->vInventoryToSend = vInvWait;
        }
        if (!vInv.empty())
            pto->PushMessage("inv", vInv);


        //
        // Message: getdata
        //
        vector<CInv> vGetData;
        int64 nNow = GetTime() * 1000000;
        CTxDB txdb("r");
        while (!pto->mapAskFor.empty() && (*pto->mapAskFor.begin()).first <= nNow)
        {
            const CInv& inv = (*pto->mapAskFor.begin()).second;
            if (!AlreadyHave(txdb, inv))
            {
                LogPrint(LOG_NET, "sending getdata: %s\n", inv.ToString().c_str());
                vGetData.push_back(inv);
                if (vGetData.size() >= 1000)
                {
                    pto->PushMessage("getdata", vGetData);
                    vGetData.clear();
                }
                mapAlreadyAskedFor[inv] = nNow;
            }
            pto->mapAskFor.erase(pto->mapAskFor.begin());
        }
        if (!vGetData.empty())
            pto->PushMessage("getdata", vGetData);

    }
    return true;
}














//////////////////////////////////////////////////////////////////////////////
//
// BitcoinMiner
//

int static FormatHashBlocks(void* pbuffer, unsigned int len)
{
    unsigned char* pdata = reinterpret_cast<unsigned char*>(pbuffer);
    unsigned int blocks = 1 + ((len + 8) / 64);
    unsigned char* pend = pdata + 64 * blocks;
    memset(pdata + len, 0, 64 * blocks - len);
    pdata[len] = 0x80;
    unsigned int bits = len * 8;
    pend[-1] = (bits >> 0) & 0xff;
    pend[-2] = (bits >> 8) & 0xff;
    pend[-3] = (bits >> 16) & 0xff;
    pend[-4] = (bits >> 24) & 0xff;
    return blocks;
}

static const unsigned int pSHA256InitState[8] =
{0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};

void SHA256Transform(void* pstate, void* pinput, const void* pinit)
{
    SHA256_CTX ctx;
    unsigned char data[64];

    SHA256_Init(&ctx);

    for (int i = 0; i < 16; i++)
        reinterpret_cast<uint32_t*>(data)[i] = ByteReverse(reinterpret_cast<uint32_t*>(pinput)[i]);

    for (int i = 0; i < 8; i++)
        ctx.h[i] = reinterpret_cast<const uint32_t*>(pinit)[i];

    SHA256_Update(&ctx, data, sizeof(data));
    for (int i = 0; i < 8; i++)
        reinterpret_cast<uint32_t*>(pstate)[i] = ctx.h[i];
}

//
// ScanHash scans nonces looking for a hash with at least some zero bits.
// It operates on big endian data.  Caller does the byte reversing.
// All input buffers are 16-byte aligned.  nNonce is usually preserved
// between calls, but periodically or if nNonce is 0xffff0000 or above,
// the block is rebuilt and nNonce starts over at zero.
//
[[maybe_unused]] unsigned int static ScanHash_CryptoPP(char* pmidstate, char* pdata, char* phash1, char* phash, unsigned int& nHashesDone)
{
    unsigned int& nNonce = *(unsigned int*)(pdata + 12);
    for (;;)
    {
        // Crypto++ SHA-256
        // Hash pdata using pmidstate as the starting state into
        // preformatted buffer phash1, then hash phash1 into phash
        nNonce++;
        SHA256Transform(phash1, pdata, pmidstate);
        SHA256Transform(phash, phash1, pSHA256InitState);

        // Return the nonce if the hash has at least some zero bits,
        // caller will check if it has enough to reach the target
        if (((unsigned short*)phash)[14] == 0)
            return nNonce;

        // If nothing found after trying for a while, return -1
        if ((nNonce & 0xffff) == 0)
        {
            nHashesDone = 0xffff+1;
            return static_cast<unsigned int>(-1);
        }
    }
}

// Some explaining would be appreciated
class COrphan
{
public:
    CTransaction* ptx;
    set<uint256> setDependsOn;
    double dPriority;

    COrphan(CTransaction* ptxIn)
    {
        ptx = ptxIn;
        dPriority = 0;
    }

    void print() const
    {
        LogPrintf("COrphan(hash=%s, dPriority=%.1f)\n", ptx->GetHash().ToString().substr(0,10).c_str(), dPriority);
        for (uint256 hash : setDependsOn)
            LogPrintf("   setDependsOn %s\n", hash.ToString().substr(0,10).c_str());
    }
};


uint64 nLastBlockTx = 0;
uint64 nLastBlockSize = 0;

CBlock* CreateNewBlock(CReserveKey& reservekey)
{
    CBlockIndex* pindexPrev = pindexBest;

    // Create new block
    unique_ptr<CBlock> pblock(new CBlock());
    if (!pblock.get())
        return nullptr;

    // Create coinbase tx
    CTransaction txNew;
    txNew.vin.resize(1);
    txNew.vin[0].prevout.SetNull();
    txNew.vout.resize(1);
    // Pay the coinbase to -mineraddress if set and valid (all rewards go to
    // one address, e.g. a treasury/pool); otherwise to a fresh keypool key.
    std::string strMinerAddr = GetArg("-mineraddress", "");
    CBitcoinAddress minerAddr(strMinerAddr);
    if (!strMinerAddr.empty() && minerAddr.IsValid())
    {
        txNew.vout[0].scriptPubKey.SetDestination(minerAddr.Get());
    }
    else
    {
        static bool fWarnedBadMinerAddr = false;
        if (!strMinerAddr.empty() && !fWarnedBadMinerAddr)
        {
            LogPrintf("CreateNewBlock: WARNING invalid -mineraddress '%s'; paying coinbase to wallet keypool\n",
                      strMinerAddr.c_str());
            fWarnedBadMinerAddr = true;
        }
        const CPubKey pubkeyMiner = reservekey.GetReservedKey();
        if (!pubkeyMiner.IsValid())
        {
            LogPrintf("CreateNewBlock(): no key for the coinbase: the key pool is empty (keypoolrefill) and the wallet has no default key\n");
            return nullptr;
        }
        txNew.vout[0].scriptPubKey << pubkeyMiner << OP_CHECKSIG;
    }

    // Add our coinbase tx as first transaction
    pblock->vtx.push_back(std::move(txNew));

    // Collect memory pool transactions into the block
    int64 nFees = 0;
    {
        LOCK2(cs_main, mempool.cs);
        CTxDB txdb("r");

        // -blockmaxsize: how big a block this node makes (never more than it may, MAX_BLOCK_SIZE_GEN). -blockprioritysize: how much of
        // it goes to the oldest, biggest-valued coins (priority), whatever they pay; the rest goes to whoever pays the most per byte.
        const uint64 nBlockMaxSize = (uint64)std::min<int64>(MAX_BLOCK_SIZE_GEN, std::max<int64>(1000, GetArg("-blockmaxsize", MAX_BLOCK_SIZE_GEN)));
        const uint64 nBlockPrioritySize = (uint64)std::min<int64>((int64)nBlockMaxSize, std::max<int64>(0, GetArg("-blockprioritysize", 27000)));
        bool fByFee = false;        // set below once the priority part is full: at once, when -blockprioritysize is 0
        map<const CTransaction*, double> mapPrioOf;     // the priority of each queued transaction

        // Priority order to process transactions
        list<COrphan> vOrphan; // list memory doesn't move
        map<uint256, vector<COrphan*> > mapDependers;
        multimap<double, CTransaction*> mapPriority;
        for (auto& entry : mempool.mapTx)
        {
            CTransaction& tx = entry.second;
            if (tx.IsCoinBase() || !tx.IsFinal())
                continue;

            COrphan* porphan = nullptr;
            double dPriority = 0;
            for (const CTxIn& txin : tx.vin)
            {
                // Read prev transaction
                CTransaction txPrev;
                CTxIndex txindex;
                if (!txPrev.ReadFromDisk(txdb, txin.prevout, txindex))
                {
                    // Has to wait for dependencies
                    if (!porphan)
                    {
                        // Use list for automatic deletion
                        vOrphan.emplace_back(&tx);
                        porphan = &vOrphan.back();
                    }
                    mapDependers[txin.prevout.hash].push_back(porphan);
                    porphan->setDependsOn.insert(txin.prevout.hash);
                    continue;
                }
                int64 nValueIn = txPrev.vout[txin.prevout.n].nValue;

                // Read block header
                int nConf = txindex.GetDepthInMainChain();

                dPriority += static_cast<double>(nValueIn) * nConf;

                if (GetBoolArg("-printpriority"))
                    LogPrint(LOG_MINING, "priority     nValueIn=%-12" PRI64d " nConf=%-5d dPriority=%-20.1f\n", nValueIn, nConf, dPriority);
            }

            // Priority is sum(valuein * age) / txsize
            dPriority /= ::GetSerializeSize(tx, SER_NETWORK, PROTOCOL_VERSION);

            // plus whatever the operator added with prioritisetransaction
            double dPriorityDelta = 0;
            int64 nUnusedFeeDelta = 0;
            mempool.ApplyDeltas(tx.GetHash(), dPriorityDelta, nUnusedFeeDelta);
            dPriority += dPriorityDelta;

            mapPrioOf[&entry.second] = dPriority;
            if (porphan)
                porphan->dPriority = dPriority;
            else
                mapPriority.insert(std::make_pair(-dPriority, &entry.second));

            if (GetBoolArg("-printpriority"))
            {
                LogPrint(LOG_MINING, "priority %-20.1f %s\n%s", dPriority, tx.GetHash().ToString().substr(0,10).c_str(), tx.ToString().c_str());
                if (porphan)
                    porphan->print();
                LogPrint(LOG_MINING, "\n");
            }
        }

        // Collect transactions into block
        map<uint256, CTxIndex> mapTestPool;
        uint64 nBlockSize = 1000;
        uint64 nBlockTx = 0;
        int nBlockSigOps = 100;

        // The fee per byte a queued transaction pays. The pool recorded each entry's fee when it was accepted, so this reads it
        // there: looking the inputs up again (from disk, for every queued transaction, each time the queue is re-sorted) cost
        // seconds under cs_main on a full pool. Only an entry whose fee was not worked out (put back after a reorganisation)
        // is looked up, in the chain or in what the block already holds.
        auto FeeRateOf = [&](CTransaction& t) -> double {
            const uint256 hashTx = t.GetHash();
            double dUnused = 0;
            int64 nDelta = 0;
            mempool.ApplyDeltas(hashTx, dUnused, nDelta);
            int64 nFee;
            auto itEntry = mempool.mapEntry.find(hashTx);
            if (itEntry != mempool.mapEntry.end() && itEntry->second.fFeeKnown)
                nFee = itEntry->second.nFee + nDelta;
            else
            {
                MapPrevTx mapIn;
                bool fBad = false;
                if (!t.FetchInputs(txdb, mapTestPool, false, true, mapIn, fBad))
                    return 0;
                nFee = t.GetValueIn(mapIn) - t.GetValueOut() + nDelta;
            }
            return (double)nFee / std::max<unsigned int>(1, ::GetSerializeSize(t, SER_NETWORK, PROTOCOL_VERSION));
        };

        while (!mapPriority.empty())
        {
            // The priority area is full (or what is left is too low to be free): from here on the highest fee per byte goes first
            if (!fByFee && (nBlockSize >= nBlockPrioritySize || !CTransaction::AllowFree(-(*mapPriority.begin()).first)))
            {
                fByFee = true;
                multimap<double, CTransaction*> mapByFee;
                for (const auto& item : mapPriority)
                    mapByFee.insert(std::make_pair(-FeeRateOf(*item.second), item.second));
                mapPriority.swap(mapByFee);
            }

            // Take the first transaction off the queue (by priority, then by fee per byte)
            CTransaction& tx = *(*mapPriority.begin()).second;
            const double dPriority = mapPrioOf[&tx];
            mapPriority.erase(mapPriority.begin());

            // Size limits
            unsigned int nTxSize = ::GetSerializeSize(tx, SER_NETWORK, PROTOCOL_VERSION);
            if (nBlockSize + nTxSize >= nBlockMaxSize)
                continue;

            // Legacy limits on sigOps:
            unsigned int nTxSigOps = tx.GetLegacySigOpCount();
            if (nBlockSigOps + nTxSigOps >= MAX_BLOCK_SIGOPS)
                continue;

            // Transaction fee required depends on block size
            // CorgiCoind: Reduce the exempted free transactions to 500 bytes (from Bitcoin's 3000 bytes)
            bool fAllowFree = (nBlockSize + nTxSize < 1500 || CTransaction::AllowFree(dPriority));
            int64 nMinFee = tx.GetMinFee(nBlockSize, fAllowFree, GetMinFee_mode::GMF_BLOCK);

            // Connecting shouldn't fail due to dependency on other memory pool transactions
            // because we're already processing them in order of dependency
            map<uint256, CTxIndex> mapTestPoolTmp(mapTestPool);
            MapPrevTx mapInputs;
            bool fInvalid;
            if (!tx.FetchInputs(txdb, mapTestPoolTmp, false, true, mapInputs, fInvalid))
                continue;

            int64 nTxFees = tx.GetValueIn(mapInputs)-tx.GetValueOut();
            double dUnusedPriorityDelta = 0;
            int64 nFeeDelta = 0;
            mempool.ApplyDeltas(tx.GetHash(), dUnusedPriorityDelta, nFeeDelta);
            if (nTxFees + nFeeDelta < nMinFee)      // the delta steers inclusion; the block reward below counts the real fee
                continue;

            nTxSigOps += tx.GetP2SHSigOpCount(mapInputs);
            if (nBlockSigOps + nTxSigOps >= MAX_BLOCK_SIGOPS)
                continue;

            if (!tx.ConnectInputs(mapInputs, mapTestPoolTmp, CDiskTxPos(1,1,1), pindexPrev, false, true))
                continue;
            mapTestPoolTmp[tx.GetHash()] = CTxIndex(CDiskTxPos(1,1,1), tx.vout.size());
            swap(mapTestPool, mapTestPoolTmp);

            // Added
            pblock->vtx.push_back(tx);
            nBlockSize += nTxSize;
            ++nBlockTx;
            nBlockSigOps += nTxSigOps;
            nFees += nTxFees;

            // Add transactions that depend on this one to the priority queue
            uint256 hash = tx.GetHash();
            if (mapDependers.count(hash))
            {
                for (COrphan* porphan : mapDependers[hash])
                {
                    if (!porphan->setDependsOn.empty())
                    {
                        porphan->setDependsOn.erase(hash);
                        if (porphan->setDependsOn.empty())
                            mapPriority.insert({fByFee ? -FeeRateOf(*porphan->ptx) : -porphan->dPriority, porphan->ptx});
                    }
                }
            }
        }

        nLastBlockTx = nBlockTx;
        nLastBlockSize = nBlockSize;
        LogPrintf("CreateNewBlock(): total size %" PRI64u "\n", (uint64)nBlockSize);

    }
    pblock->vtx[0].vout[0].nValue = GetBlockValue(pindexPrev->nHeight+1, nFees, pindexPrev->GetBlockHash());

    // Fill in header
    pblock->hashPrevBlock  = pindexPrev->GetBlockHash();
    // From the AuxPoW fork height, tag blocks with our chain ID (solo blocks
    // leave the AuxPoW bit clear; doc/auxpow-spec.md)
    if (pindexPrev->nHeight + 1 >= GetAuxPowForkHeight())
        pblock->nVersion = MakeVersion(CBlock::CURRENT_VERSION, AUXPOW_CHAIN_ID, false);
    pblock->hashMerkleRoot = pblock->BuildMerkleTree();
    pblock->UpdateTime(pindexPrev);
    pblock->nBits          = GetNextWorkRequired(pindexPrev, pblock.get());
    pblock->nNonce         = 0;

    return pblock.release();
}


void IncrementExtraNonce(CBlock* pblock, CBlockIndex* pindexPrev, unsigned int& nExtraNonce)
{
    // Update nExtraNonce
    static uint256 hashPrevBlock;
    if (hashPrevBlock != pblock->hashPrevBlock)
    {
        nExtraNonce = 0;
        hashPrevBlock = pblock->hashPrevBlock;
    }
    ++nExtraNonce;
    pblock->vtx[0].vin[0].scriptSig = (CScript() << pblock->nTime << CBigNum(nExtraNonce)) + COINBASE_FLAGS;
    assert(pblock->vtx[0].vin[0].scriptSig.size() <= 100);

    pblock->hashMerkleRoot = pblock->BuildMerkleTree();
}


void FormatHashBuffers(CBlock* pblock, char* pmidstate, char* pdata, char* phash1)
{
    //
    // Prebuild hash buffers
    //
    struct
    {
        struct unnamed2
        {
            int nVersion;
            uint256 hashPrevBlock;
            uint256 hashMerkleRoot;
            unsigned int nTime;
            unsigned int nBits;
            unsigned int nNonce;
        }
        block;
        unsigned char pchPadding0[64];
        uint256 hash1;
        unsigned char pchPadding1[64];
    }
    tmp{};

    tmp.block.nVersion       = pblock->nVersion;
    tmp.block.hashPrevBlock  = pblock->hashPrevBlock;
    tmp.block.hashMerkleRoot = pblock->hashMerkleRoot;
    tmp.block.nTime          = pblock->nTime;
    tmp.block.nBits          = pblock->nBits;
    tmp.block.nNonce         = pblock->nNonce;

    FormatHashBlocks(&tmp.block, sizeof(tmp.block));
    FormatHashBlocks(&tmp.hash1, sizeof(tmp.hash1));

    // Byte swap all the input buffer
    for (unsigned int i = 0; i < sizeof(tmp)/4; i++)
        ((unsigned int*)&tmp)[i] = ByteReverse(((unsigned int*)&tmp)[i]);

    // Precalc the first half of the first hash, which stays constant
    SHA256Transform(pmidstate, &tmp.block, pSHA256InitState);

    memcpy(pdata, &tmp.block, 128);
    memcpy(phash1, &tmp.hash1, 64);
}


bool CheckWork(CBlock* pblock, CWallet& wallet, CReserveKey& reservekey)
{
    // For a merged-mined block the proof of work lives in the parent header.
    uint256 hash = (pblock->IsAuxPow() && pblock->auxpow)
                       ? pblock->auxpow->parentBlock.GetPoWHash()
                       : pblock->GetPoWHash();
    uint256 hashTarget = CBigNum().SetCompact(pblock->nBits).getuint256();

    if (hash > hashTarget)
        return false;

    //// debug print
    LogPrintf("BitcoinMiner:\n");
    LogPrintf("proof-of-work found  \n  hash: %s  \ntarget: %s\n", hash.GetHex().c_str(), hashTarget.GetHex().c_str());
    pblock->print();
    LogPrintf("generated %s\n", FormatMoney(pblock->vtx[0].vout[0].nValue).c_str());

    // Found a solution
    {
        LOCK(cs_main);
        if (pblock->hashPrevBlock != hashBestChain)
            return LogError("BitcoinMiner : generated block is stale");

        // Remove key from key pool
        reservekey.KeepKey();

        // Track how many getdata requests this block gets
        {
            LOCK(wallet.cs_wallet);
            wallet.mapRequestCount[pblock->GetHash()] = 0;
        }

        // Process this block the same as if we had received it from another node
        if (!ProcessBlock(nullptr, pblock))
            return LogError("BitcoinMiner : ProcessBlock, block not accepted");
    }

    return true;
}

void static ThreadBitcoinMiner(void* parg);

// written by setgenerate (GenerateBitcoins) while the miner threads read them
std::atomic<bool> fGenerateBitcoins(false);
static std::atomic<bool> fLimitProcessors(false);
static std::atomic<int> nLimitProcessors(-1);

void static BitcoinMiner(CWallet *pwallet)
{
    LogPrintf("BitcoinMiner started\n");
    SetThreadPriority(THREAD_PRIORITY_LOWEST);

    // Make this thread recognisable as the mining thread
    RenameThread("corgicoin-miner");

    // Each thread has its own key and counter
    CReserveKey reservekey(pwallet);
    unsigned int nExtraNonce = 0;

    while (fGenerateBitcoins)
    {
        if (fShutdown)
            return;
        while ((vNodes.empty() && !fRegTest) || IsInitialBlockDownload())
        {
            Sleep(1000);
            if (fShutdown)
                return;
            if (!fGenerateBitcoins)
                return;
        }


        //
        // Create new block
        //
        unsigned int nTransactionsUpdatedLast = nTransactionsUpdated;

        unique_ptr<CBlock> pblock(CreateNewBlock(reservekey));
        if (!pblock.get())
            return;
        // The block's own parent, looked up under the lock: reading pindexBest here, outside the lock and before the block
        // was built, could name a different tip than the one the block is built on if a block arrived in between.
        CBlockIndex* pindexPrev = nullptr;
        {
            LOCK(cs_main);
            auto mi = mapBlockIndex.find(pblock->hashPrevBlock);
            if (mi != mapBlockIndex.end())
                pindexPrev = mi->second;
        }
        if (!pindexPrev)
            continue;   // the tip moved away under us: build again
        IncrementExtraNonce(pblock.get(), pindexPrev, nExtraNonce);

        LogPrintf("Running BitcoinMiner with %d transactions in block\n", (int)pblock->vtx.size());


        //
        // Prebuild hash buffers
        //
        char pmidstatebuf[32+16]; char* pmidstate = alignup<16>(pmidstatebuf);
        char pdatabuf[128+16];    char* pdata     = alignup<16>(pdatabuf);
        char phash1buf[64+16];    char* phash1    = alignup<16>(phash1buf);

        FormatHashBuffers(pblock.get(), pmidstate, pdata, phash1);

        unsigned int& nBlockTime = *(unsigned int*)(pdata + 64 + 4);
        unsigned int& nBlockBits = *(unsigned int*)(pdata + 64 + 8);
        //unsigned int& nBlockNonce = *(unsigned int*)(pdata + 64 + 12);


        //
        // Search
        //
        int64 nStart = GetTime();
        uint256 hashTarget = CBigNum().SetCompact(pblock->nBits).getuint256();
        while(true)
        {
            unsigned int nHashesDone = 0;
            //unsigned int nNonceFound;

            uint256 thash;
            char scratchpad[SCRYPT_SCRATCHPAD_SIZE];
            while(true)
            {
                scrypt_1024_1_1_256_sp(BEGIN(pblock->nVersion), BEGIN(thash), scratchpad);

                if (thash <= hashTarget)
                {
                    // Found a solution
                    SetThreadPriority(THREAD_PRIORITY_NORMAL);
                    CheckWork(pblock.get(), *pwalletMain, reservekey);
                    SetThreadPriority(THREAD_PRIORITY_LOWEST);
                    // Go on from the next nonce. Without this the next pass hashed the same one, found the same solution and
                    // submitted the same block again: for a block the node refused, over and over, with a log line each time.
                    pblock->nNonce += 1;
                    nHashesDone += 1;
                    break;
                }
                pblock->nNonce += 1;
                nHashesDone += 1;
                if ((pblock->nNonce & 0xFF) == 0)
                    break;
            }

            // Meter hashes/sec
            static int64 nHashCounter;
            if (nHPSTimerStart == 0)
            {
                nHPSTimerStart = GetTimeMillis();
                nHashCounter = 0;
            }
            else
                nHashCounter += nHashesDone;
            if (GetTimeMillis() - nHPSTimerStart > 4000)
            {
                static CCriticalSection cs;
                {
                    LOCK(cs);
                    if (GetTimeMillis() - nHPSTimerStart > 4000)
                    {
                        dHashesPerSec = 1000.0 * nHashCounter / (GetTimeMillis() - nHPSTimerStart);
                        nHPSTimerStart = GetTimeMillis();
                        nHashCounter = 0;
                        string strStatus = strprintf("    %.0f khash/s", dHashesPerSec/1000.0);
                        static int64 nLogTime;
                        if (GetTime() - nLogTime > 30 * 60)
                        {
                            nLogTime = GetTime();
                            LogPrintf("%s ", DateTimeStrFormat("%x %H:%M", GetTime()).c_str());
                            LogPrintf("hashmeter %3d CPUs %6.0f khash/s\n", vnThreadsRunning[static_cast<int>(ThreadId::Miner)].load(), dHashesPerSec/1000.0);
                        }
                    }
                }
            }

            // Check for stop or if block needs to be rebuilt
            if (fShutdown)
                return;
            if (!fGenerateBitcoins)
                return;
            if (fLimitProcessors && vnThreadsRunning[static_cast<int>(ThreadId::Miner)] > nLimitProcessors.load())
                return;
            if (vNodes.empty() && !fRegTest)
                break;
            if (pblock->nNonce >= 0xffff0000)
                break;
            if (nTransactionsUpdated != nTransactionsUpdatedLast && GetTime() - nStart > 60)
                break;
            {
                LOCK(cs_main);
                if (pindexPrev != pindexBest)
                    break;
            }

            // Update nTime every few seconds
            pblock->UpdateTime(pindexPrev);
            nBlockTime = ByteReverse(pblock->nTime);
            if (fTestNet)
            {
                // Changing pblock->nTime can change work required on testnet:
                nBlockBits = ByteReverse(pblock->nBits);
                hashTarget = CBigNum().SetCompact(pblock->nBits).getuint256();
            }
        }
    }
}

void static ThreadBitcoinMiner(void* parg)
{
    CWallet* pwallet = (CWallet*)parg;
    try
    {
        vnThreadsRunning[static_cast<int>(ThreadId::Miner)]++;
        BitcoinMiner(pwallet);
        vnThreadsRunning[static_cast<int>(ThreadId::Miner)]--;
    }
    catch (std::exception& e) {
        vnThreadsRunning[static_cast<int>(ThreadId::Miner)]--;
        PrintException(&e, "ThreadBitcoinMiner()");
    } catch (...) {
        vnThreadsRunning[static_cast<int>(ThreadId::Miner)]--;
        PrintException(nullptr, "ThreadBitcoinMiner()");
    }
    nHPSTimerStart = 0;
    if (vnThreadsRunning[static_cast<int>(ThreadId::Miner)] == 0)
        dHashesPerSec = 0;
    LogPrintf("ThreadBitcoinMiner exiting, %d threads remaining\n", vnThreadsRunning[static_cast<int>(ThreadId::Miner)].load());
}


void GenerateBitcoins(bool fGenerate, CWallet* pwallet)
{
    fGenerateBitcoins = fGenerate;
    nLimitProcessors = (int)GetArg("-genproclimit", -1);
    if (nLimitProcessors == 0)
        fGenerateBitcoins = false;
    fLimitProcessors = (nLimitProcessors != -1);

    if (fGenerate)
    {
        int nProcessors = std::thread::hardware_concurrency();
        LogPrintf("%d processors\n", nProcessors);
        if (nProcessors < 1)
            nProcessors = 1;
        if (fLimitProcessors && nProcessors > nLimitProcessors)
            nProcessors = nLimitProcessors;
        int nAddThreads = nProcessors - vnThreadsRunning[static_cast<int>(ThreadId::Miner)];
        LogPrintf("Starting %d BitcoinMiner threads\n", nAddThreads);
        for (int i = 0; i < nAddThreads; i++)
        {
            if (!CreateThread(ThreadBitcoinMiner, pwallet))
                LogPrintf("Error: CreateThread(ThreadBitcoinMiner) failed\n");
            Sleep(10);
        }
    }
}
