// Copyright (c) 2009-2010 Satoshi Nakamoto
// Copyright (c) 2009-2012 The Bitcoin developers
// Copyright (c) 2011-2012 Litecoin Developers
// Copyright (c) 2013 Dogecoin Developers
// Copyright (c) 2014-2026 Corgicoin Developers
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include "db.h"
#include "util.h"
#include "main.h"
#include "logging.h"
#include <cerrno>
#include <memory>
#include <boost/version.hpp>
#include <filesystem>

#ifndef WIN32
#include "sys/stat.h"
#endif

using namespace std;
using namespace boost;

std::atomic<unsigned int> nWalletDBUpdated(0);

//
// CDB
//

CDBEnv bitdb;

void CDBEnv::EnvShutdown()
{
    if (!fDbEnvInit)
        return;

    fDbEnvInit = false;
    try
    {
        dbenv.close(0);
    }
    catch (const DbException& e)
    {
        LogPrintf("EnvShutdown exception: %s (%d)\n", e.what(), e.get_errno());
    }
    DbEnv(u_int32_t(0)).remove(GetDataDir().string().c_str(), 0);
}

CDBEnv::CDBEnv() : dbenv(u_int32_t(0))
{
}

CDBEnv::~CDBEnv()
{
    EnvShutdown();
}

void CDBEnv::Close()
{
    EnvShutdown();
}

bool CDBEnv::Open(std::filesystem::path pathEnv_)
{
    if (fDbEnvInit)
        return true;

    if (fShutdown)
        return false;

    pathEnv = pathEnv_;
    std::filesystem::path pathDataDir = pathEnv;
    std::filesystem::path pathLogDir = pathDataDir / "database";
    std::filesystem::create_directory(pathLogDir);
    std::filesystem::path pathErrorFile = pathDataDir / "db.log";
    LogPrintf("dbenv.open LogDir=%s ErrorFile=%s\n", pathLogDir.string().c_str(), pathErrorFile.string().c_str());

    unsigned int nEnvFlags = 0;
    if (GetBoolArg("-privdb", true))
        nEnvFlags |= DB_PRIVATE;

    int nDbCache = GetArg("-dbcache", 25);
    dbenv.set_lg_dir(pathLogDir.string().c_str());
    dbenv.set_cachesize(nDbCache / 1024, (nDbCache % 1024)*1048576, 1);
    dbenv.set_lg_bsize(1048576);
    dbenv.set_lg_max(10485760);
    // Every txindex read and write inside a block or reorganisation holds a lock until it commits, and the table was
    // 10000: a big block, or a deep reorganisation or invalidateblock, could exhaust it on some nodes and not others
    // (the March 2013 Bitcoin fork). 537000 is what Bitcoin 0.8 and 0.7.3 moved to.
    const int nMaxLocks = static_cast<int>(std::min<int64>(std::max<int64>(GetArg("-dbmaxlocks", 537000), 10000), 100000000)); // never below the old 10000
    dbenv.set_lk_max_locks(nMaxLocks);
    dbenv.set_lk_max_objects(nMaxLocks);
    dbenv.set_errfile(fopen(pathErrorFile.string().c_str(), "a")); /// debug
    dbenv.set_flags(DB_AUTO_COMMIT, 1);
    dbenv.set_flags(DB_TXN_WRITE_NOSYNC, 1);
    dbenv.log_set_config(DB_LOG_AUTO_REMOVE, 1);
    int ret = dbenv.open(pathDataDir.string().c_str(),
                     DB_CREATE     |
                     DB_INIT_LOCK  |
                     DB_INIT_LOG   |
                     DB_INIT_MPOOL |
                     DB_INIT_TXN   |
                     DB_THREAD     |
                     DB_RECOVER    |
                     nEnvFlags,
                     S_IRUSR | S_IWUSR);
    if (ret > 0)
        return LogError("CDB() : error %d opening database environment", ret);

    fDbEnvInit = true;
    return true;
}

void CDBEnv::CheckpointLSN(std::string strFile)
{
    dbenv.txn_checkpoint(0, 0, 0);
    dbenv.lsn_reset(strFile.c_str(), 0);
}


CDB::CDB(const char *pszFile, const char* pszMode) :
    pdb(nullptr), activeTxn(nullptr)
{
    int ret;
    if (pszFile == nullptr)
        return;

    fReadOnly = (!strchr(pszMode, '+') && !strchr(pszMode, 'w'));
    bool fCreate = strchr(pszMode, 'c');
    unsigned int nFlags = DB_THREAD;
    if (fCreate)
        nFlags |= DB_CREATE;

    {
        LOCK(bitdb.cs_db);
        if (!bitdb.Open(GetDataDir()))
            throw runtime_error("env open failed");

        strFile = pszFile;
        ++bitdb.mapFileUseCount[strFile];
        auto& dbptr = bitdb.mapDb[strFile];
        if (!dbptr)
        {
            dbptr = std::make_shared<Db>(&bitdb.dbenv, 0);

            // Db::open throws when the environment has exceptions enabled; treat that like an error return so the
            // dead handle does not stay in mapDb (a later open would reuse it, and teardown would crash on it)
            try
            {
                ret = dbptr->open(nullptr,      // Txn pointer
                                pszFile,   // Filename
                                "main",    // Logical db name
                                DB_BTREE,  // Database type
                                nFlags,    // Flags
                                0);
            }
            catch (const DbException& e)
            {
                ret = e.get_errno() > 0 ? e.get_errno() : EIO;
            }

            if (ret > 0)
            {
                dbptr.reset();
                {
                     LOCK(bitdb.cs_db);
                    --bitdb.mapFileUseCount[strFile];
                }
                strFile = "";
                throw runtime_error(strprintf("CDB() : can't open database file %s, error %d", pszFile, ret));
            }

            if (fCreate && !Exists(string("version")))
            {
                bool fTmp = fReadOnly;
                fReadOnly = false;
                WriteVersion(CLIENT_VERSION);
                fReadOnly = fTmp;
            }
        }
        pdb = dbptr.get();
    }
}

static bool IsChainFile(std::string strFile)
{
    if (strFile == "blkindex.dat")
        return true;

    return false;
}

void CDB::Close()
{
    if (!pdb)
        return;
    if (activeTxn)
        activeTxn->abort();
    activeTxn = nullptr;
    pdb = nullptr;

    // Flush database activity from memory pool to disk log
    unsigned int nMinutes = 0;
    if (fReadOnly)
        nMinutes = 1;
    if (IsChainFile(strFile))
        nMinutes = 2;
    if (IsChainFile(strFile) && IsInitialBlockDownload())
        nMinutes = 5;

    bitdb.dbenv.txn_checkpoint(nMinutes ? GetArg("-dblogsize", 100)*1024 : 0, nMinutes, 0);

    {
        LOCK(bitdb.cs_db);
        --bitdb.mapFileUseCount[strFile];
    }
}

void CDBEnv::CloseDb(const string& strFile)
{
    {
        LOCK(cs_db);
        auto it = mapDb.find(strFile);
        if (it != mapDb.end() && it->second)
        {
            // Close the database handle
            it->second->close(0);
            it->second.reset();
        }
    }
}

// After a rewrite the original (<file>.rewrite-orig) is deleted, but deleting only unlinks it: its blocks keep what the
// file held, and after encryption that is the unencrypted keys. Overwrite everything after the first page with zeros and
// flush it before the delete. The first page is the one Berkeley DB reads to remove the file, and holds no keys.
// Only called once the new file is in place and has been flushed, so a failure here costs nothing.
static bool ZeroFileAfterFirstPage(const std::filesystem::path& path)
{
    std::unique_ptr<FILE, int (*)(FILE*)> f(fopen(path.string().c_str(), "r+b"), fclose);
    if (!f)
        return false;
    unsigned char head[24];
    u_int32_t nPageSize = 0;
    if (fread(head, 1, sizeof(head), f.get()) != sizeof(head))
        return false;
    memcpy(&nPageSize, head + 20, 4);   // DBMETA: lsn(8) pgno(4) magic(4) version(4) pagesize(4)
    if (nPageSize < 512 || nPageSize > 65536)
        nPageSize = 4096;
    if (fseek(f.get(), 0, SEEK_END) != 0)
        return false;
    const long nSize = ftell(f.get());
    if (nSize < 0 || fseek(f.get(), (long)nPageSize, SEEK_SET) != 0)
        return false;
    std::vector<unsigned char> vchZero(65536, 0);
    for (long n = nPageSize; n < nSize; )
    {
        const size_t nChunk = (size_t)std::min<long>((long)vchZero.size(), nSize - n);
        if (fwrite(vchZero.data(), 1, nChunk, f.get()) != nChunk)
            return false;
        n += (long)nChunk;
    }
    return FileCommit(f.get());
}

// Berkeley DB takes a new page from whatever buffer it has free and writes only the parts it uses, so the unused parts of a
// freshly written file can hold what the cache held before: after encryption, the unencrypted keys the rewrite is there to
// remove. Zero everything no item occupies. The pages are changed through the cache, so the file and the cache agree.
// The layout is that of a btree without checksums or database encryption, in this machine's byte order.
static bool ZeroUnusedPageSpace(Db& db)
{
    constexpr size_t HEADER = 26;               // lsn, pgno, prev_pgno, next_pgno, entries, hf_offset, level, type
    // page types, from Berkeley DB's db_page.h, which is not installed
    constexpr unsigned char PAGE_FREE = 0, PAGE_INTERNAL = 3, PAGE_LEAF = 5, PAGE_OVERFLOW = 7, PAGE_META = 9, PAGE_DUPLICATE = 12;
    u_int32_t nPageSize = 0;
    DbMpoolFile* mpf = db.get_mpf();
    if (db.get_pagesize(&nPageSize) != 0 || nPageSize < 512 || !mpf)
        return false;

    db_pgno_t nLast = 0;
    void* pLast = nullptr;
    if (mpf->get(&nLast, nullptr, DB_MPOOL_LAST, &pLast) != 0 || mpf->put(pLast, DB_PRIORITY_UNCHANGED, 0) != 0)
        return false;

    for (db_pgno_t n = 0; n <= nLast; n++)
    {
        db_pgno_t pgno = n;
        void* pRaw = nullptr;
        if (mpf->get(&pgno, nullptr, DB_MPOOL_DIRTY, &pRaw) != 0)
            return false;
        unsigned char* p = static_cast<unsigned char*>(pRaw);
        uint16_t nEntries, nHfOffset;
        memcpy(&nEntries, p + 20, 2);
        memcpy(&nHfOffset, p + 22, 2);
        const unsigned char nType = p[25];

        bool fOk = true;
        std::vector<bool> vUsed(nPageSize, false);
        auto use = [&](size_t nBegin, size_t nLength) {
            if (nBegin + nLength > nPageSize)
                fOk = false;
            else
                std::fill(vUsed.begin() + nBegin, vUsed.begin() + nBegin + nLength, true);
        };

        if (nType == PAGE_META)
        {
            use(0, 92);                          // the fields in use
            use(460, 52);                        // crypto_magic, iv and checksum; what lies between is unused
        }
        else if (nType == PAGE_OVERFLOW)
            use(0, HEADER + nHfOffset);          // on these pages hf_offset is the length of the data
        else if (nType == PAGE_FREE)
            use(0, HEADER);                      // a free page
        else if (nType == PAGE_LEAF || nType == PAGE_DUPLICATE || nType == PAGE_INTERNAL)
        {
            use(0, HEADER + 2 * size_t(nEntries));
            for (size_t i = 0; fOk && i < nEntries; i++)
            {
                uint16_t nOffset, nLength;
                memcpy(&nOffset, p + HEADER + 2 * i, 2);
                if (size_t(nOffset) + 3 > nPageSize)
                {
                    fOk = false;
                    break;
                }
                memcpy(&nLength, p + nOffset, 2);
                if (nType == PAGE_INTERNAL)
                    use(nOffset, 12 + size_t(nLength));          // len, type, unused, pgno, nrecs, data
                else if ((p[nOffset + 2] & 0x7f) == 1)          // B_KEYDATA: len, type, data
                    use(nOffset, 3 + size_t(nLength));
                else
                    use(nOffset, 12);                            // a reference to overflow pages
            }
        }
        else
            fOk = false;

        if (fOk)
            for (size_t i = 0; i < nPageSize; i++)
                if (!vUsed[i])
                    p[i] = 0;
        if (mpf->put(pRaw, DB_PRIORITY_UNCHANGED, 0) != 0 || !fOk)
            return false;
    }
    return true;
}

bool CDB::Rewrite(const string& strFile, const char* pszSkip)
{
    while (!fShutdown)
    {
        {
            LOCK(bitdb.cs_db);
            if (!bitdb.mapFileUseCount.count(strFile) || bitdb.mapFileUseCount[strFile] == 0)
            {
                // Flush log data to the dat file
                bitdb.CloseDb(strFile);
                bitdb.CheckpointLSN(strFile);
                bitdb.mapFileUseCount.erase(strFile);

                bool fSuccess = true;
                unsigned int nRecordsRead = 0, nRecordsWritten = 0;
                // Test hooks (regtest only): "cursor" makes the cursor fail to open, "swap" makes moving the copy into
                // place fail, the way database errors would
                const string strFault = fRegTest ? GetArg("-testrewritefault", "") : string();
                LogPrintf("Rewriting %s...\n", strFile.c_str());
                string strFileRes = strFile + ".rewrite";
                { // surround usage of db with extra {}
                    CDB db(strFile.c_str(), "r");
                    auto pdbCopy = std::make_unique<Db>(&bitdb.dbenv, 0);

                    int ret = pdbCopy->open(nullptr,                 // Txn pointer
                                            strFileRes.c_str(),   // Filename
                                            "main",    // Logical db name
                                            DB_BTREE,  // Database type
                                            DB_CREATE,    // Flags
                                            0);
                    if (ret > 0)
                    {
                        LogPrintf("Cannot create database file %s\n", strFileRes.c_str());
                        fSuccess = false;
                    }
    
                    // No cursor means nothing was read. That is a failure, not an empty wallet: carrying on used to
                    // copy nothing, report success, and replace the real file with the empty copy
                    Dbc* pcursor = strFault == "cursor" ? nullptr : db.GetCursor();
                    if (!pcursor)
                    {
                        LogPrintf("Rewrite: cannot open a cursor on %s\n", strFile.c_str());
                        fSuccess = false;
                    }
                    else
                        while (fSuccess)
                        {
                            CDataStream ssKey(SER_DISK, CLIENT_VERSION);
                            CDataStream ssValue(SER_DISK, CLIENT_VERSION);
                            int ret = db.ReadAtCursor(pcursor, ssKey, ssValue, DB_NEXT);
                            if (ret == DB_NOTFOUND)
                            {
                                pcursor->close();
                                break;
                            }
                            else if (ret != 0)
                            {
                                pcursor->close();
                                fSuccess = false;
                                break;
                            }
                            if (pszSkip &&
                                strncmp(&ssKey[0], pszSkip, std::min(ssKey.size(), strlen(pszSkip))) == 0)
                                continue;
                            nRecordsRead++;
                            if (strncmp(&ssKey[0], "\x07version", 8) == 0)
                            {
                                // Update version:
                                ssValue.clear();
                                ssValue << CLIENT_VERSION;
                            }
                            Dbt datKey(&ssKey[0], ssKey.size());
                            Dbt datValue(&ssValue[0], ssValue.size());
                            int ret2 = pdbCopy->put(nullptr, &datKey, &datValue, DB_NOOVERWRITE);
                            if (ret2 > 0)
                                fSuccess = false;
                            else
                                nRecordsWritten++;
                        }
                    // Every record that was read must be in the copy
                    if (fSuccess && nRecordsRead != nRecordsWritten)
                    {
                        LogPrintf("Rewrite: read %u records of %s but wrote %u\n", nRecordsRead, strFile.c_str(), nRecordsWritten);
                        fSuccess = false;
                    }
                    if (fSuccess && !ZeroUnusedPageSpace(*pdbCopy))
                    {
                        LogPrintf("Rewrite: could not clear the unused space of %s\n", strFileRes.c_str());
                        fSuccess = false;
                    }
                    if (fSuccess)
                    {
                        db.Close();
                        bitdb.CloseDb(strFile);
                        if (pdbCopy->close(0))
                            fSuccess = false;
                    }
                }
                if (fSuccess)
                {
                    // The original is kept under another name until the copy is in place, never removed first: a
                    // crash between a remove and a rename used to leave only <file>.rewrite, and the next start
                    // then created a fresh empty wallet.dat beside it. Now there is always a complete file under
                    // one of the two names, and startup refuses to run when only the original is there (init.cpp).
                    // Not <file>.bak: users keep their own backups under that name, and the rename refuses a target
                    // that exists, so every rewrite (the one after encryption included) would fail.
                    const string strBackup = strFile + ".rewrite-orig";
                    std::error_code ecExists;
                    Db dbA(&bitdb.dbenv, 0);
                    if (std::filesystem::exists(GetDataDir() / strBackup, ecExists))
                    {
                        LogPrintf("Rewrite: %s is left over from an earlier rewrite; remove it (it is the wallet as it was before that rewrite)\n", strBackup.c_str());
                        fSuccess = false;
                    }
                    else if (dbA.rename(strFile.c_str(), nullptr, strBackup.c_str(), 0))
                        fSuccess = false;
                    else
                    {
                        Db dbB(&bitdb.dbenv, 0);
                        if (strFault == "swap" || dbB.rename(strFileRes.c_str(), nullptr, strFile.c_str(), 0))
                        {
                            fSuccess = false;
                            Db dbRestore(&bitdb.dbenv, 0);
                            if (dbRestore.rename(strBackup.c_str(), nullptr, strFile.c_str(), 0))
                                LogPrintf("Rewrite: CANNOT PUT %s BACK; the original is %s\n", strFile.c_str(), strBackup.c_str());
                        }
                        else
                        {
                            // the original still holds whatever the rewrite was meant to remove (after encryption: plaintext key slack):
                            // overwrite it before it is deleted. First make sure the new file is on disk, because from here on the
                            // original is the one thing that is destroyed.
                            bitdb.dbenv.txn_checkpoint(0, 0, 0);
                            const std::filesystem::path pathBackup = GetDataDir() / strBackup;
                            if (!ZeroFileAfterFirstPage(pathBackup))
                                LogPrintf("Rewrite: could not overwrite %s before removing it; the keys it held may stay on disk\n", strBackup.c_str());
                            if (strFault != "keeporig")   // regtest only: leave the overwritten file for the test to read
                            {
                                Db dbRemove(&bitdb.dbenv, 0);
                                if (dbRemove.remove(strBackup.c_str(), nullptr, 0))
                                    LogPrintf("Rewrite: could not remove %s; delete it by hand\n", strBackup.c_str());
                            }
                        }
                    }
                }
                if (!fSuccess)
                {
                    LogPrintf("Rewriting of %s FAILED, %s is unchanged\n", strFileRes.c_str(), strFile.c_str());
                    // a half-made copy must not be mistaken for a recovery file later
                    Db dbDiscard(&bitdb.dbenv, 0);
                    dbDiscard.remove(strFileRes.c_str(), nullptr, 0);
                }
                return fSuccess;
            }
        }
        Sleep(100);
    }
    return false;
}


void CDBEnv::Flush(bool fShutdown)
{
    int64 nStart = GetTimeMillis();
    // Flush log data to the actual data file
    //  on all files that are not in use
    LogPrintf("Flush(%s)%s\n", fShutdown ? "true" : "false", fDbEnvInit ? "" : " db not started");
    if (!fDbEnvInit)
        return;
    {
        LOCK(cs_db);
        auto mi = mapFileUseCount.begin();
        while (mi != mapFileUseCount.end())
        {
            string strFile = (*mi).first;
            int nRefCount = (*mi).second;
            LogPrintf("%s refcount=%d\n", strFile.c_str(), nRefCount);
            if (nRefCount == 0)
            {
                // Move log data to the dat file
                CloseDb(strFile);
                LogPrintf("%s checkpoint\n", strFile.c_str());
                dbenv.txn_checkpoint(0, 0, 0);
                if (!IsChainFile(strFile) || fDetachDB) {
                    LogPrintf("%s detach\n", strFile.c_str());
                    dbenv.lsn_reset(strFile.c_str(), 0);
                }
                LogPrintf("%s closed\n", strFile.c_str());
                mapFileUseCount.erase(mi++);
            }
            else
                mi++;
        }
        LogPrintf("DBFlush(%s)%s ended %15" PRI64d "ms\n", fShutdown ? "true" : "false", fDbEnvInit ? "" : " db not started", GetTimeMillis() - nStart);
        if (fShutdown)
        {
            char** listp;
            if (mapFileUseCount.empty())
            {
                dbenv.log_archive(&listp, DB_ARCH_REMOVE);
                Close();
            }
        }
    }
}






//
// CTxDB
//

bool CTxDB::ReadTxIndex(uint256 hash, CTxIndex& txindex)
{
    assert(!fClient);
    txindex.SetNull();
    return Read(std::make_pair(string("tx"), hash), txindex);
}

bool CTxDB::UpdateTxIndex(uint256 hash, const CTxIndex& txindex)
{
    assert(!fClient);
    return Write(std::make_pair(string("tx"), hash), txindex);
}

bool CTxDB::AddTxIndex(const CTransaction& tx, const CDiskTxPos& pos, int nHeight)
{
    assert(!fClient);

    // Add to tx index
    uint256 hash = tx.GetHash();
    CTxIndex txindex(pos, tx.vout.size());
    return Write(std::make_pair(string("tx"), hash), txindex);
}

bool CTxDB::EraseTxIndex(const CTransaction& tx)
{
    assert(!fClient);
    uint256 hash = tx.GetHash();

    return Erase(std::make_pair(string("tx"), hash));
}

bool CTxDB::EraseTxIndexByHash(const uint256& hash)
{
    assert(!fClient);
    return Erase(std::make_pair(string("tx"), hash));
}

bool CTxDB::ContainsTx(uint256 hash)
{
    assert(!fClient);
    return Exists(std::make_pair(string("tx"), hash));
}

bool CTxDB::ReadDiskTx(uint256 hash, CTransaction& tx, CTxIndex& txindex)
{
    assert(!fClient);
    tx.SetNull();
    if (!ReadTxIndex(hash, txindex))
        return false;
    return (tx.ReadFromDisk(txindex.pos));
}

bool CTxDB::ReadDiskTx(uint256 hash, CTransaction& tx)
{
    CTxIndex txindex;
    return ReadDiskTx(hash, tx, txindex);
}

bool CTxDB::ReadDiskTx(COutPoint outpoint, CTransaction& tx, CTxIndex& txindex)
{
    return ReadDiskTx(outpoint.hash, tx, txindex);
}

bool CTxDB::ReadDiskTx(COutPoint outpoint, CTransaction& tx)
{
    CTxIndex txindex;
    return ReadDiskTx(outpoint.hash, tx, txindex);
}

bool CTxDB::WriteBlockIndex(const CDiskBlockIndex& blockindex)
{
    return Write(std::make_pair(string("blockindex"), blockindex.GetBlockHash()), blockindex);
}

bool CTxDB::EraseBlockIndex(const uint256& hash)
{
    return Erase(std::make_pair(string("blockindex"), hash));
}

bool CTxDB::ReadHashBestChain(uint256& hashBestChain)
{
    return Read(string("hashBestChain"), hashBestChain);
}

bool CTxDB::WriteHashBestChain(uint256 hashBestChain)
{
    if (!Write(string("hashBestChain"), hashBestChain))
        return false;
    CoinsSetBest(hashBestChain);
    return true;
}

bool CTxDB::TxnBegin()
{
    if (!CDB::TxnBegin())
        return false;
    CoinsTxnBegin();
    return true;
}

bool CTxDB::TxnCommit()
{
    if (!CDB::TxnCommit())
    {
        CoinsTxnAbort();
        return false;
    }
    CoinsTxnCommit();
    return true;
}

bool CTxDB::TxnAbort()
{
    CoinsTxnAbort();
    return CDB::TxnAbort();
}

bool CTxDB::ReadInvalidatedBlocks(std::vector<uint256>& vHashes)
{
    return Read(string("vInvalidatedBlocks"), vHashes);
}

bool CTxDB::WriteInvalidatedBlocks(const std::vector<uint256>& vHashes)
{
    return Write(string("vInvalidatedBlocks"), vHashes);
}

bool CTxDB::ReadBestInvalidWork(CBigNum& bnBestInvalidWork)
{
    return Read(string("bnBestInvalidWork"), bnBestInvalidWork);
}

bool CTxDB::WriteBestInvalidWork(CBigNum bnBestInvalidWork)
{
    return Write(string("bnBestInvalidWork"), bnBestInvalidWork);
}

CBlockIndex static * InsertBlockIndex(uint256 hash)
{
    if (hash == 0)
        return nullptr;

    // Return existing
    auto mi = mapBlockIndex.find(hash);
    if (mi != mapBlockIndex.end())
        return (*mi).second;

    // Create new
    CBlockIndex* pindexNew = new CBlockIndex();
    if (!pindexNew)
        throw runtime_error("LoadBlockIndex() : new CBlockIndex failed");
    mi = mapBlockIndex.insert({hash, pindexNew}).first;
    pindexNew->phashBlock = &((*mi).first);

    return pindexNew;
}

bool CTxDB::LoadBlockIndex()
{
    if (!LoadBlockIndexGuts())
        return false;

    if (fRequestShutdown)
        return true;

    // Calculate bnChainWork
    vector<pair<int, CBlockIndex*> > vSortedByHeight;
    vSortedByHeight.reserve(mapBlockIndex.size());
    for (const auto& item : mapBlockIndex)
    {
        CBlockIndex* pindex = item.second;
        vSortedByHeight.emplace_back(pindex->nHeight, pindex);
    }
    sort(vSortedByHeight.begin(), vSortedByHeight.end());
    for (const std::pair<int, CBlockIndex*>& item : vSortedByHeight)
    {
        CBlockIndex* pindex = item.second;
        pindex->bnChainWork = (pindex->pprev ? pindex->pprev->bnChainWork : 0) + pindex->GetBlockWork();
    }

    // Load hashBestChain pointer to end of best chain
    if (!ReadHashBestChain(hashBestChain))
    {
        if (pindexGenesisBlock == nullptr)
            return true;
        return LogError("CTxDB::LoadBlockIndex() : hashBestChain not loaded");
    }
    if (!mapBlockIndex.count(hashBestChain))
        return LogError("CTxDB::LoadBlockIndex() : hashBestChain not found in the block index");
    pindexBest = mapBlockIndex[hashBestChain];
    nBestHeight = pindexBest->nHeight;
    bnBestChainWork = pindexBest->bnChainWork;
    LogPrintf("LoadBlockIndex(): hashBestChain=%s  height=%d  date=%s\n",
      hashBestChain.ToString().substr(0,20).c_str(), nBestHeight.load(),
      DateTimeStrFormat("%x %H:%M:%S", pindexBest->GetBlockTime()).c_str());

    // Load bnBestInvalidWork, OK if it doesn't exist
    ReadBestInvalidWork(bnBestInvalidWork);

    // Blocks the operator invalidated with the invalidateblock RPC, OK if none
    std::vector<uint256> vInvalidated;
    if (ReadInvalidatedBlocks(vInvalidated))
        for (const uint256& hash : vInvalidated)
            setInvalidatedBlocks.insert(hash);
    UpdateFailedChainFlags();
    if (!setInvalidatedBlocks.empty())
        LogPrintf("LoadBlockIndex(): %u block(s) invalidated by the operator\n", (unsigned)setInvalidatedBlocks.size());

    // Blocks above the best chain. The initial download indexes a block before its file is synced (-blocksyncbatch), so after a power cut
    // an entry may name a block that did not reach the disk: one that does not read back and pass its checks is forgotten, with what was
    // built on it, and is fetched again. (The best chain itself is never affected: a block is connected only after its file is synced.)
    {
        std::vector<CBlockIndex*> vAbove;
        for (const auto& item : mapBlockIndex)
            if (item.second->nHeight > nBestHeight)
                vAbove.push_back(item.second);
        std::sort(vAbove.begin(), vAbove.end(), [](const CBlockIndex* a, const CBlockIndex* b) { return a->nHeight < b->nHeight; });
        std::set<const CBlockIndex*> setGone;
        std::vector<CBlockIndex*> vGone;
        for (CBlockIndex* pindex : vAbove)
        {
            bool fGone = setGone.count(pindex->pprev) != 0;
            if (!fGone)
            {
                CBlock block;
                fGone = !block.ReadFromDisk(pindex) || !block.CheckBlock();
            }
            if (fGone)
            {
                setGone.insert(pindex);
                vGone.push_back(pindex);
            }
        }
        if (!vGone.empty())
        {
            // (this database is open read-only: the caller erases the entries from it, vForgotten, with one that is not)
            for (CBlockIndex* pindex : vGone)
            {
                vForgotten.push_back(pindex->GetBlockHash());
                mapBlockIndex.erase(pindex->GetBlockHash());
                delete pindex;
            }
            LogPrintf("LoadBlockIndex(): %u block(s) above the best chain did not reach the disk and were forgotten; they will be fetched again\n", (unsigned)vGone.size());
        }
    }

    // Verify blocks in the best chain
    int nCheckLevel = GetArg("-checklevel", 1);
    int nCheckDepth = GetArg( "-checkblocks", 2500);
    if (nCheckDepth == 0)
        nCheckDepth = 1000000000; // suffices until the year 19000
    if (nCheckDepth > nBestHeight)
        nCheckDepth = nBestHeight;
    LogPrintf("Verifying last %i blocks at level %i\n", nCheckDepth, nCheckLevel);
    CBlockIndex* pindexFork = nullptr;
    map<pair<unsigned int, unsigned int>, CBlockIndex*> mapBlockPos;
    for (CBlockIndex* pindex = pindexBest; pindex && pindex->pprev; pindex = pindex->pprev)
    {
        if (fRequestShutdown || pindex->nHeight < nBestHeight-nCheckDepth)
            break;
        CBlock block;
        // read without the merkle check that ReadFromDisk(pindex) makes: a damaged block is for the checks below to find, so that
        // the chain can be moved back past it
        if (!block.ReadFromDisk(pindex->nFile, pindex->nBlockPos) || block.GetHash() != pindex->GetBlockHash())
            return LogError("LoadBlockIndex() : block.ReadFromDisk failed");
        // check level 1: verify block validity
        if (nCheckLevel>0 && !block.CheckBlock())
        {
            LogPrintf("LoadBlockIndex() : *** found bad block at %d, hash=%s\n", pindex->nHeight, pindex->GetBlockHash().ToString().c_str());
            pindexFork = pindex->pprev;
        }
        // check level 2: verify transaction index validity
        if (nCheckLevel>1)
        {
            pair<unsigned int, unsigned int> pos = {pindex->nFile, pindex->nBlockPos};
            mapBlockPos[pos] = pindex;
            for (const CTransaction &tx : block.vtx)
            {
                uint256 hashTx = tx.GetHash();
                CTxIndex txindex;
                if (ReadTxIndex(hashTx, txindex))
                {
                    // check level 3: checker transaction hashes
                    if (nCheckLevel>2 || pindex->nFile != txindex.pos.nFile || pindex->nBlockPos != txindex.pos.nBlockPos)
                    {
                        // either an error or a duplicate transaction
                        CTransaction txFound;
                        if (!txFound.ReadFromDisk(txindex.pos))
                        {
                            LogPrintf("LoadBlockIndex() : *** cannot read mislocated transaction %s\n", hashTx.ToString().c_str());
                            pindexFork = pindex->pprev;
                        }
                        else
                            if (txFound.GetHash() != hashTx) // not a duplicate tx
                            {
                                LogPrintf("LoadBlockIndex(): *** invalid tx position for %s\n", hashTx.ToString().c_str());
                                pindexFork = pindex->pprev;
                            }
                    }
                    // check level 4: check whether spent txouts were spent within the main chain
                    unsigned int nOutput = 0;
                    if (nCheckLevel>3)
                    {
                        for (const CDiskTxPos &txpos : txindex.vSpent)
                        {
                            if (!txpos.IsNull())
                            {
                                pair<unsigned int, unsigned int> posFind = {txpos.nFile, txpos.nBlockPos};
                                if (!mapBlockPos.count(posFind))
                                {
                                    LogPrintf("LoadBlockIndex(): *** found bad spend at %d, hashBlock=%s, hashTx=%s\n", pindex->nHeight, pindex->GetBlockHash().ToString().c_str(), hashTx.ToString().c_str());
                                    pindexFork = pindex->pprev;
                                }
                                // check level 6: check whether spent txouts were spent by a valid transaction that consume them
                                if (nCheckLevel>5)
                                {
                                    CTransaction txSpend;
                                    if (!txSpend.ReadFromDisk(txpos))
                                    {
                                        LogPrintf("LoadBlockIndex(): *** cannot read spending transaction of %s:%i from disk\n", hashTx.ToString().c_str(), nOutput);
                                        pindexFork = pindex->pprev;
                                    }
                                    else if (!txSpend.CheckTransaction())
                                    {
                                        LogPrintf("LoadBlockIndex(): *** spending transaction of %s:%i is invalid\n", hashTx.ToString().c_str(), nOutput);
                                        pindexFork = pindex->pprev;
                                    }
                                    else
                                    {
                                        bool fFound = false;
                                        for (const CTxIn &txin : txSpend.vin)
                                            if (txin.prevout.hash == hashTx && txin.prevout.n == nOutput)
                                                fFound = true;
                                        if (!fFound)
                                        {
                                            LogPrintf("LoadBlockIndex(): *** spending transaction of %s:%i does not spend it\n", hashTx.ToString().c_str(), nOutput);
                                            pindexFork = pindex->pprev;
                                        }
                                    }
                                }
                            }
                            nOutput++;
                        }
                    }
                }
                // check level 5: check whether all prevouts are marked spent
                if (nCheckLevel>4)
                {
                     for (const CTxIn &txin : tx.vin)
                     {
                          CTxIndex txindex;
                          if (ReadTxIndex(txin.prevout.hash, txindex))
                              if (txindex.vSpent.size()-1 < txin.prevout.n || txindex.vSpent[txin.prevout.n].IsNull())
                              {
                                  LogPrintf("LoadBlockIndex(): *** found unspent prevout %s:%i in %s\n", txin.prevout.hash.ToString().c_str(), txin.prevout.n, hashTx.ToString().c_str());
                                  pindexFork = pindex->pprev;
                              }
                     }
                }
            }
        }
    }
    if (pindexFork && !fRequestShutdown)
    {
        // Reorg back to the fork
        LogPrintf("LoadBlockIndex() : *** moving best chain pointer back to block %d\n", pindexFork->nHeight);
        CBlock block;
        if (!block.ReadFromDisk(pindexFork))
            return LogError("LoadBlockIndex() : block.ReadFromDisk failed");
        CTxDB txdb;
        if (!block.SetBestChain(txdb, pindexFork))
            return LogError("LoadBlockIndex() : cannot move the best chain back to block %d: the block above it is damaged and cannot be undone. Start with -reindex to rebuild from the block files (the damaged block is left out and fetched again from peers), or restore the block files from a backup", pindexFork->nHeight);
    }

    return true;
}



bool CTxDB::LoadBlockIndexGuts()
{
    // Get database cursor
    Dbc* pcursor = GetCursor();
    if (!pcursor)
        return false;

    // Load mapBlockIndex
    unsigned int fFlags = DB_SET_RANGE;
    while(true)
    {
        // Read next record
        CDataStream ssKey(SER_DISK, CLIENT_VERSION);
        if (fFlags == DB_SET_RANGE)
            ssKey << std::make_pair(string("blockindex"), uint256(0));
        CDataStream ssValue(SER_DISK, CLIENT_VERSION);
        int ret = ReadAtCursor(pcursor, ssKey, ssValue, fFlags);
        fFlags = DB_NEXT;
        if (ret == DB_NOTFOUND)
            break;
        else if (ret != 0)
            return false;

        // Unserialize

        try {
        string strType;
        ssKey >> strType;
        if (strType == "blockindex" && !fRequestShutdown)
        {
            CDiskBlockIndex diskindex;
            ssValue >> diskindex;

            // Construct block index object
            CBlockIndex* pindexNew = InsertBlockIndex(diskindex.GetBlockHash());
            pindexNew->pprev          = InsertBlockIndex(diskindex.hashPrev);
            pindexNew->pnext          = InsertBlockIndex(diskindex.hashNext);
            pindexNew->nFile          = diskindex.nFile;
            pindexNew->nBlockPos      = diskindex.nBlockPos;
            pindexNew->nHeight        = diskindex.nHeight;
            pindexNew->nVersion       = diskindex.nVersion;
            pindexNew->hashMerkleRoot = diskindex.hashMerkleRoot;
            pindexNew->nTime          = diskindex.nTime;
            pindexNew->nBits          = diskindex.nBits;
            pindexNew->nNonce         = diskindex.nNonce;

            // Watch for genesis block
            if (pindexGenesisBlock == nullptr && diskindex.GetBlockHash() == hashGenesisBlock)
                pindexGenesisBlock = pindexNew;

            if (!pindexNew->CheckIndex())
                return LogError("LoadBlockIndex() : CheckIndex failed at %d", pindexNew->nHeight);
        }
        else
        {
            break; // if shutdown requested or finished loading block index
        }
        }    // try
        catch (std::exception &e) {
            return LogError("%s() : deserialize error", __PRETTY_FUNCTION__);
        }
    }
    pcursor->close();

    return true;
}





bool CTxDB::ForEachTxIndex(const std::function<bool(const uint256&, const CTxIndex&)>& fn)
{
    Dbc* pcursor = GetCursor();
    if (!pcursor)
        return false;
    bool fOk = true;
    unsigned int fFlags = DB_SET_RANGE;
    while (true)
    {
        CDataStream ssKey(SER_DISK, CLIENT_VERSION);
        if (fFlags == DB_SET_RANGE)
            ssKey << std::make_pair(string("tx"), uint256(0));
        CDataStream ssValue(SER_DISK, CLIENT_VERSION);
        int ret = ReadAtCursor(pcursor, ssKey, ssValue, fFlags);
        fFlags = DB_NEXT;
        if (ret == DB_NOTFOUND)
            break;
        if (ret != 0)
        {
            fOk = false;
            break;
        }
        try {
            string strType;
            ssKey >> strType;
            if (strType != "tx")
                break;                  // past the transaction records
            uint256 hash;
            ssKey >> hash;
            CTxIndex txindex;
            ssValue >> txindex;
            if (!fn(hash, txindex))
            {
                fOk = false;
                break;
            }
        } catch (std::exception& e) {
            fOk = false;
            break;
        }
    }
    pcursor->close();
    return fOk;
}


//
// CAddrDB
//


// peers.dat and banlist.dat share one on-disk format: network magic, the
// serialized payload, then a double-SHA256 of both. Written to a temp file and
// renamed into place so a crash never leaves a half-written file.
template <typename T>
static bool WriteChecksummedFile(const std::filesystem::path& path, const char* name, const T& data)
{
    // Generate random temporary filename
    unsigned short randv = 0;
    GetRandBytes(reinterpret_cast<unsigned char*>(&randv), sizeof(randv));
    std::string tmpfn = strprintf("%s.%04x", name, randv);

    // serialize data, checksum data up to that point, then append csum
    CDataStream ss(SER_DISK, CLIENT_VERSION);
    ss << FLATDATA(pchMessageStart);
    ss << data;
    uint256 hash = Hash(ss.begin(), ss.end());
    ss << hash;

    // open temp output file, and associate with CAutoFile
    std::filesystem::path pathTmp = GetDataDir() / tmpfn;
    FILE *file = fopen(pathTmp.string().c_str(), "wb");
    CAutoFile fileout = CAutoFile(file, SER_DISK, CLIENT_VERSION);
    if (!fileout)
        return LogError("Write %s : open failed", name);

    // Write and commit header, data. A file that did not reach the disk (a full one, a failing one) must not take the place of
    // the good one: it used to be renamed over it all the same, and the node then started with an empty address book.
    bool fWritten = true;
    try {
        fileout << ss;
    }
    catch (std::exception &e) {
        fWritten = false;
    }
    if (fWritten)
        fWritten = FileCommit(fileout);
    FILE* fileClose = fileout.release();
    if (fileClose != nullptr && fclose(fileClose) != 0)
        fWritten = false;
    if (fRegTest && GetBoolArg("-testfailaddrdbwrite", false))      // as a full disk would
        fWritten = false;
    if (!fWritten)
    {
        std::error_code ec;
        std::filesystem::remove(pathTmp, ec);
        return LogError("Write %s : I/O error, the file was left as it was", name);
    }

    // replace existing file, if any, with the new temp file
    if (!RenameOver(pathTmp, path))
        return LogError("Write %s : rename-into-place failed", name);

    return true;
}

template <typename T>
static bool ReadChecksummedFile(const std::filesystem::path& path, const char* name, T& data)
{
    // open input file, and associate with CAutoFile
    FILE *file = fopen(path.string().c_str(), "rb");
    CAutoFile filein = CAutoFile(file, SER_DISK, CLIENT_VERSION);
    if (!filein)
        return LogError("Read %s : open failed", name);

    // use file size to size memory buffer
    int fileSize = GetFilesize(filein);
    int dataSize = fileSize - sizeof(uint256);
    if (dataSize < 0)
        return LogError("Read %s : file too short", name);
    vector<unsigned char> vchData;
    vchData.resize(dataSize);
    uint256 hashIn;

    // read data and checksum from file
    try {
        filein.read(reinterpret_cast<char*>(vchData.data()), dataSize);
        filein >> hashIn;
    }
    catch (std::exception &e) {
        return LogError("Read %s : I/O error or stream data corrupted", name);
    }
    filein.fclose();

    CDataStream ss(vchData, SER_DISK, CLIENT_VERSION);

    // verify stored checksum matches input data
    uint256 hashTmp = Hash(ss.begin(), ss.end());
    if (hashIn != hashTmp)
        return LogError("Read %s : checksum mismatch; data corrupted", name);

    // de-serialize data
    unsigned char pchMsgTmp[4];
    try {
        ss >> FLATDATA(pchMsgTmp);
        ss >> data;
    }
    catch (std::exception &e) {
        return LogError("Read %s : I/O error or stream data corrupted", name);
    }

    // finally, verify the network matches ours
    if (memcmp(pchMsgTmp, pchMessageStart, sizeof(pchMsgTmp)))
        return LogError("Read %s : invalid network magic number", name);

    return true;
}

CAddrDB::CAddrDB()
{
    pathAddr = GetDataDir() / "peers.dat";
}

bool CAddrDB::Write(const CAddrMan& addr)
{
    return WriteChecksummedFile(pathAddr, "peers.dat", addr);
}

bool CAddrDB::Read(CAddrMan& addr)
{
    return ReadChecksummedFile(pathAddr, "peers.dat", addr);
}

//
// CBanDB
//

CBanDB::CBanDB()
{
    pathBanlist = GetDataDir() / "banlist.dat";
}

bool CBanDB::Write(const std::map<CNetAddr, int64>& banMap)
{
    return WriteChecksummedFile(pathBanlist, "banlist.dat", banMap);
}

bool CBanDB::Read(std::map<CNetAddr, int64>& banMap)
{
    return ReadChecksummedFile(pathBanlist, "banlist.dat", banMap);
}

//
// CMempoolDB
//

CMempoolDB::CMempoolDB()
{
    pathMempool = GetDataDir() / "mempool.dat";
}

bool CMempoolDB::Write(const Contents& contents)
{
    return WriteChecksummedFile(pathMempool, "mempool.dat", contents);
}

bool CMempoolDB::Read(Contents& contents)
{
    return ReadChecksummedFile(pathMempool, "mempool.dat", contents);
}

//
// CAnchorDB
//

CAnchorDB::CAnchorDB()
{
    pathAnchors = GetDataDir() / "anchors.dat";
}

bool CAnchorDB::Write(const std::vector<CAddress>& vAnchors)
{
    return WriteChecksummedFile(pathAnchors, "anchors.dat", vAnchors);
}

bool CAnchorDB::Read(std::vector<CAddress>& vAnchors)
{
    return ReadChecksummedFile(pathAnchors, "anchors.dat", vAnchors);
}

void CAnchorDB::Remove()
{
    std::error_code ec;
    std::filesystem::remove(pathAnchors, ec);
}

