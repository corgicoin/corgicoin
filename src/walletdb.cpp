// Copyright (c) 2009-2010 Satoshi Nakamoto
// Copyright (c) 2009-2012 The Bitcoin developers
// Copyright (c) 2011-2012 Litecoin Developers
// Copyright (c) 2013 Dogecoin Developers
// Copyright (c) 2014-2026 Corgicoin Developers
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include "walletdb.h"
#include "wallet.h"
#include "logging.h"
#include <filesystem>
#include <fstream>
#ifndef WIN32
#include <fcntl.h>
#include <unistd.h>
#endif

using namespace std;
using namespace boost;

static uint64 nAccountingEntryNumber = 0;

//
// CWalletDB
//

bool CWalletDB::WriteKeyMetadata(const CPubKey& vchPubKey, const CKeyMetadata& meta)
{
    nWalletDBUpdated++;
    return Write(std::make_pair(std::string("keymeta"), vchPubKey.Raw()), meta, true);
}

bool CWalletDB::WriteName(const string& strAddress, const string& strName)
{
    nWalletDBUpdated++;
    return Write(std::make_pair(string("name"), strAddress), strName);
}

bool CWalletDB::EraseName(const string& strAddress)
{
    // This should only be used for sending addresses, never for receiving addresses,
    // receiving addresses must always have an address book entry if they're not change return.
    nWalletDBUpdated++;
    return Erase(std::make_pair(string("name"), strAddress));
}

bool CWalletDB::ReadAccount(const string& strAccount, CAccount& account)
{
    account.SetNull();
    return Read(std::make_pair(string("acc"), strAccount), account);
}

bool CWalletDB::WriteAccount(const string& strAccount, const CAccount& account)
{
    return Write(std::make_pair(string("acc"), strAccount), account);
}

bool CWalletDB::WriteAccountingEntry(const CAccountingEntry& acentry)
{
    return Write(std::make_tuple(string("acentry"), acentry.strAccount, ++nAccountingEntryNumber), acentry);
}

int64 CWalletDB::GetAccountCreditDebit(const string& strAccount)
{
    list<CAccountingEntry> entries;
    ListAccountCreditDebit(strAccount, entries);

    int64 nCreditDebit = 0;
    for (const CAccountingEntry& entry : entries)
        nCreditDebit += entry.nCreditDebit;

    return nCreditDebit;
}

void CWalletDB::ListAccountCreditDebit(const string& strAccount, list<CAccountingEntry>& entries)
{
    bool fAllAccounts = (strAccount == "*");

    std::unique_ptr<CWalletStorage::Cursor> pcursor = storage->OpenCursor();
    if (!pcursor)
        throw runtime_error("CWalletDB::ListAccountCreditDebit() : cannot create DB cursor");
    bool fFirst = true;
    while(true)
    {
        // Read next record (the first: the first one at or after the start of the accounting entries asked for)
        CDataStream ssKey(SER_DISK, CLIENT_VERSION);
        if (fFirst)
            ssKey << std::make_tuple(string("acentry"), (fAllAccounts? string("") : strAccount), uint64(0));
        CDataStream ssValue(SER_DISK, CLIENT_VERSION);
        CWalletStorage::Cursor::Result ret = fFirst ? pcursor->Seek(ssKey, ssValue) : pcursor->Next(ssKey, ssValue);
        fFirst = false;
        if (ret == CWalletStorage::Cursor::END)
            break;
        else if (ret != CWalletStorage::Cursor::OK)
            throw runtime_error("CWalletDB::ListAccountCreditDebit() : error scanning DB");

        // Unserialize
        string strType;
        ssKey >> strType;
        if (strType != "acentry")
            break;
        CAccountingEntry acentry;
        ssKey >> acentry.strAccount;
        if (!fAllAccounts && acentry.strAccount != strAccount)
            break;

        ssValue >> acentry;
        entries.push_back(acentry);
    }
}


int CWalletDB::LoadWallet(CWallet* pwallet)
{
    pwallet->vchDefaultKey = CPubKey();
    int nFileVersion = 0;
    vector<uint256> vWalletUpgrade;
    bool fIsEncrypted = false;

    //// todo: shouldn't we catch exceptions and try to recover and continue?
    {
        LOCK(pwallet->cs_wallet);
        int nMinVersion = 0;
        if (Read((string)"minversion", nMinVersion))
        {
            if (nMinVersion > CLIENT_VERSION)
                return DB_TOO_NEW;
            pwallet->LoadMinVersion(nMinVersion);
        }

        // Get cursor
        std::unique_ptr<CWalletStorage::Cursor> pcursor = storage->OpenCursor();
        if (!pcursor)
        {
            LogPrintf("Error getting wallet database cursor\n");
            return DB_CORRUPT;
        }

        while(true)
        {
            // Read next record
            CDataStream ssKey(SER_DISK, CLIENT_VERSION);
            CDataStream ssValue(SER_DISK, CLIENT_VERSION);
            CWalletStorage::Cursor::Result ret = pcursor->Next(ssKey, ssValue);
            if (ret == CWalletStorage::Cursor::END)
                break;
            else if (ret != CWalletStorage::Cursor::OK)
            {
                LogPrintf("Error reading next record from wallet database\n");
                return DB_CORRUPT;
            }

            // Unserialize
            // Taking advantage of the fact that pair serialization
            // is just the two items serialized one after the other
            string strType;
            ssKey >> strType;
            if (strType == "name")
            {
                string strAddress;
                ssKey >> strAddress;
                ssValue >> pwallet->mapAddressBook[CBitcoinAddress(strAddress).Get()];
            }
            else if (strType == "tx")
            {
                uint256 hash;
                ssKey >> hash;
                CWalletTx& wtx = pwallet->mapWallet[hash];
                ssValue >> wtx;
                wtx.BindWallet(pwallet);

                if (wtx.GetHash() != hash)
                    LogPrintf("Error in wallet.dat, hash mismatch\n");

                // Undo serialize changes in 31600
                if (31404 <= wtx.fTimeReceivedIsTxTime && wtx.fTimeReceivedIsTxTime <= 31703)
                {
                    if (!ssValue.empty())
                    {
                        char fTmp;
                        char fUnused;
                        ssValue >> fTmp >> fUnused >> wtx.strFromAccount;
                        LogPrintf("LoadWallet() upgrading tx ver=%d %d '%s' %s\n", wtx.fTimeReceivedIsTxTime, fTmp, wtx.strFromAccount.c_str(), hash.ToString().c_str());
                        wtx.fTimeReceivedIsTxTime = fTmp;
                    }
                    else
                    {
                        LogPrintf("LoadWallet() repairing tx ver=%d %s\n", wtx.fTimeReceivedIsTxTime, hash.ToString().c_str());
                        wtx.fTimeReceivedIsTxTime = 0;
                    }
                    vWalletUpgrade.push_back(hash);
                }

                //// debug print
                //LogPrintf("LoadWallet  %s\n", wtx.GetHash().ToString().c_str());
                //LogPrintf(" %12" PRI64d "  %s  %s  %s\n",
                //    wtx.vout[0].nValue,
                //    DateTimeStrFormat("%x %H:%M:%S", wtx.GetBlockTime()).c_str(),
                //    wtx.hashBlock.ToString().substr(0,20).c_str(),
                //    wtx.mapValue["message"].c_str());
            }
            else if (strType == "acentry")
            {
                string strAccount;
                ssKey >> strAccount;
                uint64 nNumber;
                ssKey >> nNumber;
                if (nNumber > nAccountingEntryNumber)
                    nAccountingEntryNumber = nNumber;
            }
            else if (strType == "keymeta")
            {
                vector<unsigned char> vchPubKey;
                ssKey >> vchPubKey;
                CKeyMetadata meta;
                ssValue >> meta;
                pwallet->LoadKeyMetadata(CPubKey(vchPubKey), meta);
            }
            else if (strType == "key" || strType == "wkey")
            {
                vector<unsigned char> vchPubKey;
                ssKey >> vchPubKey;
                CKey key;
                if (strType == "key")
                {
                    CPrivKey pkey;
                    ssValue >> pkey;
                    key.SetPubKey(vchPubKey);
                    key.SetPrivKey(pkey);
                    if (key.GetPubKey() != vchPubKey)
                    {
                        LogPrintf("Error reading wallet database: CPrivKey pubkey inconsistency\n");
                        return DB_CORRUPT;
                    }
                    if (!key.IsValid())
                    {
                        LogPrintf("Error reading wallet database: invalid CPrivKey\n");
                        return DB_CORRUPT;
                    }
                }
                else
                {
                    CWalletKey wkey;
                    ssValue >> wkey;
                    key.SetPubKey(vchPubKey);
                    key.SetPrivKey(wkey.vchPrivKey);
                    if (key.GetPubKey() != vchPubKey)
                    {
                        LogPrintf("Error reading wallet database: CWalletKey pubkey inconsistency\n");
                        return DB_CORRUPT;
                    }
                    if (!key.IsValid())
                    {
                        LogPrintf("Error reading wallet database: invalid CWalletKey\n");
                        return DB_CORRUPT;
                    }
                }
                if (!pwallet->LoadKey(key))
                {
                    LogPrintf("Error reading wallet database: LoadKey failed\n");
                    return DB_CORRUPT;
                }
            }
            else if (strType == "mkey")
            {
                unsigned int nID;
                ssKey >> nID;
                CMasterKey kMasterKey;
                ssValue >> kMasterKey;
                if(pwallet->mapMasterKeys.count(nID) != 0)
                {
                    LogPrintf("Error reading wallet database: duplicate CMasterKey id %u\n", nID);
                    return DB_CORRUPT;
                }
                pwallet->mapMasterKeys[nID] = kMasterKey;
                if (pwallet->nMasterKeyMaxID < nID)
                    pwallet->nMasterKeyMaxID = nID;
            }
            else if (strType == "ckey")
            {
                vector<unsigned char> vchPubKey;
                ssKey >> vchPubKey;
                vector<unsigned char> vchPrivKey;
                ssValue >> vchPrivKey;
                if (!pwallet->LoadCryptedKey(vchPubKey, vchPrivKey))
                {
                    LogPrintf("Error reading wallet database: LoadCryptedKey failed\n");
                    return DB_CORRUPT;
                }
                fIsEncrypted = true;
            }
            else if (strType == "defaultkey")
            {
                ssValue >> pwallet->vchDefaultKey;
            }
            else if (strType == "abandoned")
            {
                uint256 hash;
                ssKey >> hash;
                pwallet->setAbandoned.insert(hash);
            }
            else if (strType == "pool")
            {
                int64 nIndex;
                ssKey >> nIndex;
                pwallet->setKeyPool.insert(nIndex);
            }
            else if (strType == "hdmnemonic")
            {
                std::string mnemonic;
                ssValue >> mnemonic;
                if (!pwallet->LoadHDMnemonic(mnemonic))
                {
                    LogPrintf("Error: could not derive the HD seed from the wallet's recovery phrase\n");
                    return DB_CORRUPT;
                }
            }
            else if (strType == "chdmnemonic")
            {
                std::vector<unsigned char> vchCrypted;
                ssValue >> vchCrypted;
                pwallet->LoadCryptedHDMnemonic(vchCrypted);
            }
            else if (strType == "hdseedid")
            {
                CKeyID id;
                ssValue >> id;
                pwallet->LoadHDSeedId(id);
            }
            else if (strType == "hdchain")
            {
                uint32_t nExternalIndex;
                ssValue >> nExternalIndex;
                pwallet->LoadHDChain(nExternalIndex);
            }
            else if (strType == "version")
            {
                ssValue >> nFileVersion;
                if (nFileVersion == 10300)
                    nFileVersion = 300;
            }
            else if (strType == "watchs")
            {
                CScript script;
                ssKey >> script;
                char fYes;
                ssValue >> fYes;
                if (fYes == '\x01')
                    pwallet->LoadWatchOnly(script);
            }
            else if (strType == "cscript")
            {
                uint160 hash;
                ssKey >> hash;
                CScript script;
                ssValue >> script;
                if (!pwallet->LoadCScript(script))
                {
                    LogPrintf("Error reading wallet database: LoadCScript failed\n");
                    return DB_CORRUPT;
                }
            }
        }
    }

    for (uint256 hash : vWalletUpgrade)
        WriteTx(hash, pwallet->mapWallet[hash]);

    LogPrintf("nFileVersion = %d\n", nFileVersion);


    // Rewrite encrypted wallets of versions 0.4.0 and 0.5.0rc:
    if (fIsEncrypted && (nFileVersion == 40000 || nFileVersion == 50000))
        return DB_NEED_REWRITE;

    if (nFileVersion < CLIENT_VERSION) // Update
        WriteVersion(CLIENT_VERSION);

    return DB_LOAD_OK;
}

static void FlushWalletDBLoop(const string& strFile);

void ThreadFlushWalletDB(void* parg)
{
    WalletThreadGuard guard;
    // Make this thread recognisable as the wallet flushing thread
    RenameThread("corgicoin-wallet");

    // an exception that leaves a thread function ends the whole process
    try
    {
        FlushWalletDBLoop(((const string*)parg)[0]);
    }
    catch (const std::exception& e)
    {
        LogPrintf("ThreadFlushWalletDB() : %s\n", e.what());
    }
    catch (...)
    {
        LogPrintf("ThreadFlushWalletDB() : unknown exception\n");
    }
}

static void FlushWalletDBLoop(const string& strFile)
{
    static bool fOneThread;
    if (fOneThread)
        return;
    fOneThread = true;
    if (!GetBoolArg("-flushwallet", true))
        return;

    unsigned int nLastSeen = nWalletDBUpdated;
    unsigned int nLastFlushed = nWalletDBUpdated;
    int64 nLastWalletUpdate = GetTime();
    while (!fShutdown)
    {
        Sleep(500);
        if (fShutdown)
            break;          // (the databases are being closed: do not touch bitdb now)

        if (nLastSeen != nWalletDBUpdated)
        {
            nLastSeen = nWalletDBUpdated;
            nLastWalletUpdate = GetTime();
        }

        if (nLastFlushed != nWalletDBUpdated && GetTime() - nLastWalletUpdate >= 2)
        {
            TRY_LOCK(bitdb.cs_db,lockDb);
            if (lockDb)
            {
                // Don't do this if any databases are in use
                int nRefCount = 0;
                auto mi = bitdb.mapFileUseCount.begin();
                while (mi != bitdb.mapFileUseCount.end())
                {
                    nRefCount += (*mi).second;
                    mi++;
                }

                if (nRefCount == 0 && !fShutdown)
                {
                    auto mi = bitdb.mapFileUseCount.find(strFile);
                    if (mi != bitdb.mapFileUseCount.end())
                    {
                        LogPrintf("Flushing wallet.dat\n");
                        nLastFlushed = nWalletDBUpdated;
                        int64 nStart = GetTimeMillis();

                        // Flush wallet.dat so it's self contained
                        bitdb.CloseDb(strFile);
                        bitdb.CheckpointLSN(strFile);

                        bitdb.mapFileUseCount.erase(mi++);
                        LogPrintf("Flushed wallet.dat %" PRI64d "ms\n", GetTimeMillis() - nStart);
                    }
                }
            }
        }
    }
}

// Copies a file to a new name that is created here and only here: never opened if it exists, never through a symlink, readable by its
// owner alone (a wallet's keys are in it), and written out to disk before it is reported done.
static bool CopyToNewFile(const std::filesystem::path& pathSrc, const std::filesystem::path& pathDest)
{
#ifndef WIN32
    std::error_code ec;
    std::filesystem::remove(pathDest, ec);      // a leftover of a failed backup (a symlink is removed, not followed)
    const int fd = open(pathDest.string().c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
    if (fd < 0)
        return false;
    bool fOk = true;
    std::ifstream in(pathSrc, std::ios::binary);
    char buf[65536];
    while (fOk && in.good())
    {
        in.read(buf, sizeof(buf));
        const std::streamsize nRead = in.gcount();
        for (std::streamsize nDone = 0; fOk && nDone < nRead; )
        {
            const ssize_t n = write(fd, buf + nDone, nRead - nDone);
            if (n <= 0)
                fOk = false;
            else
                nDone += n;
        }
    }
    if (!in.eof())
        fOk = false;
    if (fOk && fsync(fd) != 0)
        fOk = false;
    if (close(fd) != 0)
        fOk = false;
    return fOk;
#else
    std::filesystem::copy_file(pathSrc, pathDest, std::filesystem::copy_options::overwrite_existing);
    return true;
#endif
}

bool BackupWallet(const CWallet& wallet, const string& strDest)
{
    if (!wallet.fFileBacked)
        return false;
    while (!fShutdown)
    {
        {
            LOCK(bitdb.cs_db);
            if (!bitdb.mapFileUseCount.count(wallet.strWalletFile) || bitdb.mapFileUseCount[wallet.strWalletFile] == 0)
            {
                // Flush log data to the dat file
                bitdb.CloseDb(wallet.strWalletFile);
                bitdb.CheckpointLSN(wallet.strWalletFile);
                bitdb.mapFileUseCount.erase(wallet.strWalletFile);

                // Copy wallet.dat
                std::filesystem::path pathSrc = GetDataDir() / wallet.strWalletFile;
                std::filesystem::path pathDest(strDest);
                if (std::filesystem::is_directory(pathDest))
                    pathDest /= wallet.strWalletFile;

                // Copy beside the destination and move it into place when complete and the same size as the
                // source: a failure part way (disk full, a network share) must not destroy the previous backup
                const std::filesystem::path pathTmp = pathDest.string() + ".tmp";
                try {
                    if (!CopyToNewFile(pathSrc, pathTmp))
                        throw std::filesystem::filesystem_error("the copy could not be written", pathTmp, std::make_error_code(std::errc::io_error));
                    if (std::filesystem::file_size(pathTmp) != std::filesystem::file_size(pathSrc))
                        throw std::filesystem::filesystem_error("copy is not the size of the original",
                                                                pathTmp, std::make_error_code(std::errc::io_error));
                    std::filesystem::rename(pathTmp, pathDest);
                    LogPrintf("copied wallet.dat to %s\n", pathDest.string().c_str());
                    return true;
                } catch(const std::filesystem::filesystem_error &e) {
                    std::error_code ecRemove;
                    std::filesystem::remove(pathTmp, ecRemove);
                    LogPrintf("error copying wallet.dat to %s - %s\n", pathDest.string().c_str(), e.what());
                    return false;
                }
            }
        }
        Sleep(100);
    }
    return false;
}
