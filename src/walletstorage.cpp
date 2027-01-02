// Copyright (c) 2014-2026 Corgicoin Developers
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include "walletstorage.h"

#include "db.h"
#include "fileperm.h"
#include "key.h"
#include "logging.h"
#include "util.h"

#include <openssl/crypto.h>

#include <algorithm>
#include <cctype>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <vector>
#ifndef WIN32
#include <fcntl.h>
#include <unistd.h>
#endif

namespace {

/** wallet.dat: the wallet's records in a Berkeley DB file, in the environment that the block index shares (bitdb). All the work is CDB's. */
class CBerkeleyWalletStorage : public CWalletStorage, private CDB
{
public:
    CBerkeleyWalletStorage(const std::string& strFile, const char* pszMode) : CDB(strFile.c_str(), pszMode) {}

    bool Read(CDataStream& ssKey, CDataStream& ssValue) override { return ReadRaw(ssKey, ssValue); }
    bool Write(CDataStream& ssKey, CDataStream& ssValue, bool fOverwrite) override { return WriteRaw(ssKey, ssValue, fOverwrite); }
    bool Erase(CDataStream& ssKey) override { return EraseRaw(ssKey); }
    bool Exists(CDataStream& ssKey) override { return ExistsRaw(ssKey); }

    bool TxnBegin() override { return CDB::TxnBegin(); }
    bool TxnCommit() override { return CDB::TxnCommit(); }
    bool TxnAbort() override { return CDB::TxnAbort(); }
    // the environment commits with DB_TXN_WRITE_NOSYNC, which a power cut can undo
    bool Sync() override { return bitdb.dbenv.log_flush(nullptr) == 0; }
    void Close() override { CDB::Close(); }

    class BerkeleyCursor : public Cursor
    {
    public:
        BerkeleyCursor(CBerkeleyWalletStorage& dbIn, Dbc* pcursorIn) : db(dbIn), pcursor(pcursorIn) {}
        // The environment throws DbException (DB_CXX_NO_EXCEPTIONS is not set): a throw from a destructor that runs while another
        // exception unwinds would call std::terminate
        ~BerkeleyCursor() override
        {
            if (!pcursor)
                return;
            try { pcursor->close(); }
            catch (...) { LogPrintf("wallet storage: closing a cursor failed\n"); }
        }

        Result Seek(CDataStream& ssKey, CDataStream& ssValue) override { return Get(ssKey, ssValue, DB_SET_RANGE); }
        Result Next(CDataStream& ssKey, CDataStream& ssValue) override { return Get(ssKey, ssValue, DB_NEXT); }

    private:
        Result Get(CDataStream& ssKey, CDataStream& ssValue, unsigned int fFlags)
        {
            int ret = db.ReadAtCursor(pcursor, ssKey, ssValue, fFlags);
            if (ret == 0)
                return OK;
            return ret == DB_NOTFOUND ? END : FAILED;
        }

        CBerkeleyWalletStorage& db;
        Dbc* pcursor;
    };

    std::unique_ptr<Cursor> OpenCursor() override
    {
        Dbc* pcursor = GetCursor();
        if (!pcursor)
            return nullptr;
        return std::make_unique<BerkeleyCursor>(*this, pcursor);
    }
};

} // namespace

namespace {

/** What a wallet that could not be opened is: every call fails (as an unopened CDB always did), so that the caller's error handling is the one it has. */
class CUnavailableWalletStorage : public CWalletStorage
{
public:
    bool Read(CDataStream&, CDataStream&) override { return false; }
    bool Write(CDataStream&, CDataStream&, bool) override { return false; }
    bool Erase(CDataStream&) override { return false; }
    bool Exists(CDataStream&) override { return false; }
    std::unique_ptr<Cursor> OpenCursor() override { return nullptr; }
    bool TxnBegin() override { return false; }
    bool TxnCommit() override { return false; }
    bool TxnAbort() override { return false; }
    void Close() override {}
};

// Copies a file to a new name that is created here and only here: never opened if it exists (and never removed first: it is not ours), never through a symlink, readable by its
// owner alone (a wallet's keys are in it), and written out to disk before it is reported done.
static bool CopyToNewFile(const std::filesystem::path& pathSrc, const std::filesystem::path& pathDest)
{
#ifndef WIN32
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
    // Created here, and only if it is not there (CREATE_NEW), and made the owner's alone before a byte of the wallet is in it: a file made
    // in a shared folder takes the folder's permissions
    HANDLE hFile = CreateFileW(pathDest.wstring().c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hFile == INVALID_HANDLE_VALUE)
        return false;
    if (!RestrictToOwner(pathDest))
        LogPrintf("backupwallet: cannot limit %s to its owner; the folder's permissions apply\n", pathDest.string().c_str());
    bool fOk = true;
    std::ifstream in(pathSrc, std::ios::binary);
    char buf[65536];
    while (fOk && in.good())
    {
        in.read(buf, sizeof(buf));
        const std::streamsize nRead = in.gcount();
        for (std::streamsize nDone = 0; fOk && nDone < nRead; )
        {
            DWORD nWritten = 0;
            if (!WriteFile(hFile, buf + nDone, (DWORD)(nRead - nDone), &nWritten, nullptr) || nWritten == 0)
                fOk = false;
            else
                nDone += nWritten;
        }
    }
    if (!in.eof())
        fOk = false;
    if (fOk && !FlushFileBuffers(hFile))
        fOk = false;
    if (!CloseHandle(hFile))
        fOk = false;
    return fOk;
#endif
}

bool BackupBerkeleyWallet(const std::string& strFile, const std::string& strDest)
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

                // Copy wallet.dat
                std::filesystem::path pathSrc = GetDataDir() / strFile;
                std::filesystem::path pathDest(strDest);
                if (std::filesystem::is_directory(pathDest))
                    pathDest /= strFile;

                // Copy beside the destination and move it into place when complete and the same size as the
                // source: a failure part way (disk full, a network share) must not destroy the previous backup
                // A fresh name, so that a file of the user's called <backup>.tmp is not removed to make room (it used to be), and a
                // leftover of a failed backup is never reused or followed: the name is created here, and only if it is not there.
                const std::filesystem::path pathTmp = pathDest.string() + strprintf(".tmp%08x", (unsigned int)GetRand(0xffffffff));
                try {
                    if (!CopyToNewFile(pathSrc, pathTmp))
                        throw std::filesystem::filesystem_error("the copy could not be written", pathTmp, std::make_error_code(std::errc::io_error));
                    if (std::filesystem::file_size(pathTmp) != std::filesystem::file_size(pathSrc))
                        throw std::filesystem::filesystem_error("copy is not the size of the original",
                                                                pathTmp, std::make_error_code(std::errc::io_error));
                    std::filesystem::rename(pathTmp, pathDest);
                    LogPrintf("copied %s to %s\n", strFile.c_str(), pathDest.string().c_str());
                    return true;
                } catch(const std::filesystem::filesystem_error &e) {
                    std::error_code ecRemove;
                    std::filesystem::remove(pathTmp, ecRemove);
                    LogPrintf("error copying %s to %s - %s\n", strFile.c_str(), pathDest.string().c_str(), e.what());
                    return false;
                }
            }
        }
        Sleep(100);
    }
    return false;
}

} // namespace

bool IsSqliteWalletFile(const std::string& strFile)
{
    static const std::string strSuffix = ".sqlite";
    return strFile.size() > strSuffix.size() && strFile.compare(strFile.size() - strSuffix.size(), strSuffix.size(), strSuffix) == 0;
}

bool WalletStorageAvailable(const std::string& strFile)
{
    return !IsSqliteWalletFile(strFile) || SqliteWalletAvailable();
}

bool RewriteWalletStorage(const std::string& strFile, const char* pszSkip)
{
    if (IsSqliteWalletFile(strFile))
        return RewriteSqliteWallet(strFile, pszSkip);
    return CDB::Rewrite(strFile, pszSkip);
}

// the type of a record: the string at the start of its key (checked readable before it is kept)
static std::string RecordType(const std::vector<unsigned char>& vchKey)
{
    std::string strType;
    CDataStream ssKey(vchKey, SER_DISK, CLIENT_VERSION);
    ssKey >> strType;
    return strType;
}

// whether a "key" record holds the private key of the public key it is filed under, as the wallet's load requires
static bool IsKeyPair(const std::vector<unsigned char>& vchKey, const std::vector<unsigned char>& vchValue)
{
    try {
        CDataStream ssKey(vchKey, SER_DISK, CLIENT_VERSION);
        CDataStream ssValue(vchValue, SER_DISK, CLIENT_VERSION);
        std::string strType;
        std::vector<unsigned char> vchPubKey;
        CPrivKey pkey;
        ssKey >> strType >> vchPubKey;
        ssValue >> pkey;
        CKey key;
        key.SetPubKey(vchPubKey);
        return key.SetPrivKey(pkey) && key.GetPubKey() == vchPubKey && key.IsValid();
    }
    catch (const std::exception&) {
        return false;
    }
}

static bool HasKey(const std::map<std::vector<unsigned char>, std::vector<unsigned char> >& mapRecords)
{
    for (const auto& record : mapRecords)
    {
        const std::string strType = RecordType(record.first);
        if (strType == "key" || strType == "wkey" || strType == "ckey")
            return true;
    }
    return false;
}

std::string SalvageTempFileName(const std::string& strFile)
{
    return strFile + ".salvage.tmp";
}

bool IsSalvageBackupFileName(const std::string& strFile, const std::string& strName)
{
    // <file>.<time>.bak or <file>.<time>.<n>.bak, as SalvageWalletStorage names them
    const std::string strPrefix = strFile + ".", strSuffix = ".bak";
    if (strName.size() <= strPrefix.size() + strSuffix.size() || strName.compare(0, strPrefix.size(), strPrefix) != 0 ||
        strName.compare(strName.size() - strSuffix.size(), strSuffix.size(), strSuffix) != 0)
        return false;
    const std::string strMiddle = strName.substr(strPrefix.size(), strName.size() - strPrefix.size() - strSuffix.size());
    bool fDigit = false;
    int nDots = 0;
    for (const char c : strMiddle)
    {
        if (c == '.')
        {
            if (!fDigit || ++nDots > 1)
                return false;
            fDigit = false;
        }
        else if (c >= '0' && c <= '9')
            fDigit = true;
        else
            return false;
    }
    return fDigit;
}

bool SalvageWalletStorage(const std::string& strFile, std::string& strError)
{
    if (!bitdb.Open(GetDataDir()))
    {
        strError = "cannot open the database environment. The wallet was left as it is";
        return false;
    }
    const std::string strTmp = SalvageTempFileName(strFile);

    // Berkeley DB reports by exception here: caught, so that the file system can be tried instead
    auto DbRename = [&](const std::string& strFrom, const std::string& strTo) {
        try {
            return bitdb.dbenv.dbrename(nullptr, strFrom.c_str(), nullptr, strTo.c_str(), DB_AUTO_COMMIT) == 0;
        }
        catch (const DbException&) {
            return false;
        }
    };
    auto Rename = [&](const std::string& strFrom, const std::string& strTo) {
        if (DbRename(strFrom, strTo))
            return true;
        std::error_code ec;
        std::filesystem::rename(GetDataDir() / strFrom, GetDataDir() / strTo, ec);    // too damaged for Berkeley DB to rename
        return !ec;
    };
    auto RemoveTmp = [&]() {
        std::error_code ec;
        try {
            if (std::filesystem::exists(GetDataDir() / strTmp, ec))
                bitdb.dbenv.dbremove(nullptr, strTmp.c_str(), nullptr, DB_AUTO_COMMIT);
        }
        catch (const DbException&) {
            // removed from the file system below
        }
        std::filesystem::remove(GetDataDir() / strTmp, ec);
    };
    // The wallet file stays where it is, and is only read, until the new one is complete beside it: a salvage that is stopped
    // part way leaves the wallet and at most a .salvage.tmp (which is not a wallet, and is made again)
    RemoveTmp();

    // A plain salvage returns the records the file holds now. An aggressive one also digs out what is on damaged or freed
    // pages: old copies of records, halves of them, and "UNKNOWN_KEY"/"UNKNOWN_DATA". So it runs only when the plain pass
    // finds damage or no key, and then adds nothing but keys, under names the plain pass did not return.
    static const std::set<std::string> setKeep = {"key", "wkey", "ckey", "mkey", "keymeta", "hdmnemonic", "chdmnemonic", "hdseedid", "hdchain",
                                                  "name", "cscript", "watchs", "defaultkey", "minversion"};
    static const std::string strLostKey = "UNKNOWN_KEY", strLostValue = "UNKNOWN_DATA";
    std::map<std::vector<unsigned char>, std::vector<unsigned char> > mapRecords;
    int ret = 0;
    bool fDamaged = false;      // the verify found damage (DB_VERIFY_BAD): what the plain pass returned may not be all there is
    bool fEncrypted = false;    // a record that only an encrypted wallet has was seen, kept or not
    {
        // A salvage-mode verify reads what it can and does not report a wiped or garbled page as damage, so damage is looked
        // for first with a full verify (as Bitcoin Core's salvage does): a page whose number, type or links are wrong makes it
        // DB_VERIFY_BAD, and then the aggressive pass runs and reads the old copies on freed pages.
        Db db(&bitdb.dbenv, 0);
        int retVerify = 0;
        try {
            retVerify = db.verify(strFile.c_str(), nullptr, nullptr, 0);
        }
        catch (const DbException& e) {
            retVerify = e.get_errno();
        }
        if (retVerify != 0)
            fDamaged = true;
    }
    for (const u_int32_t nFlags : {static_cast<u_int32_t>(DB_SALVAGE), static_cast<u_int32_t>(DB_SALVAGE | DB_AGGRESSIVE)})
    {
        const bool fAggressive = (nFlags & DB_AGGRESSIVE) != 0;
        if (fAggressive && ret == 0 && !fDamaged && HasKey(mapRecords))
            break;
        std::stringstream strDump;
        {
            Db db(&bitdb.dbenv, 0);
            int retPass = 0;
            try {
                retPass = db.verify(strFile.c_str(), nullptr, &strDump, nFlags);
            }
            catch (const DbException& e) {
                retPass = e.get_errno();
            }
            if (retPass == DB_VERIFY_BAD)
                fDamaged = true;
            else if (retPass != 0)
                ret = retPass;
        }

        // the dump: a header up to "HEADER=END", then a line of hex for each key and each value, up to "DATA=END"
        std::string strLine, strKey;
        bool fData = false, fHaveKey = false;
        while (std::getline(strDump, strLine))
        {
            if (strLine == "HEADER=END" || strLine == "DATA=END")
            {
                fData = strLine == "HEADER=END";
                fHaveKey = false;
                continue;
            }
            if (!fData)
                continue;
            if (!fHaveKey)
            {
                strKey = strLine;
                fHaveKey = true;
                continue;
            }
            fHaveKey = false;
            const std::vector<unsigned char> vchKey = ParseHex(strKey), vchValue = ParseHex(strLine);
            if (std::string(vchKey.begin(), vchKey.end()) == strLostKey || std::string(vchValue.begin(), vchValue.end()) == strLostValue)
                continue;
            std::string strType;
            try {
                CDataStream ssKey(vchKey, SER_DISK, CLIENT_VERSION);
                ssKey >> strType;
            }
            catch (const std::exception&) {
                continue;
            }
            if (strType == "mkey" || strType == "ckey" || strType == "chdmnemonic")
                fEncrypted = true;
            const bool fKeyRecord = strType == "key" || strType == "wkey" || strType == "ckey" || strType == "mkey";
            if (strType == "key" && !IsKeyPair(vchKey, vchValue))
                continue;                       // the load would call the whole wallet corrupt for it
            if (setKeep.count(strType) && (fKeyRecord || !fAggressive))
                mapRecords.insert(std::make_pair(vchKey, vchValue));     // an earlier record under the same key stays
        }
    }

    // In an encrypted wallet (an mkey, a ckey or an encrypted recovery phrase was seen: the mkey's own page may be the damaged one), a plain
    // key or a plain recovery phrase is a leftover from before the encryption: do not bring it back.
    unsigned int nKeys = 0;
    for (auto it = mapRecords.begin(); it != mapRecords.end(); )
    {
        const std::string strType = RecordType(it->first);
        if (fEncrypted && (strType == "key" || strType == "wkey" || strType == "hdmnemonic"))
        {
            if (!it->second.empty())
                OPENSSL_cleanse(it->second.data(), it->second.size());
            it = mapRecords.erase(it);
            continue;
        }
        if (strType == "key" || strType == "wkey" || strType == "ckey")
            nKeys++;
        ++it;
    }
    bool fMasterKey = false;
    for (const auto& record : mapRecords)
        fMasterKey = fMasterKey || RecordType(record.first) == "mkey";
    if (fEncrypted && !fMasterKey)
        LogPrintf("-salvagewallet: the wallet is encrypted and its master key (mkey) could not be read: the encrypted keys cannot be unlocked without it\n");
    if (nKeys == 0)
    {
        strError = (ret != 0 ? strprintf("Berkeley DB cannot read the file (error %d)", ret) : std::string("no key could be read from the file")) +
                   ". The wallet was left as it is";
        return false;
    }

    // The new wallet, written beside the old one
    bool fOk = false;
    try {
        Db db(&bitdb.dbenv, 0);
        fOk = db.open(nullptr, strTmp.c_str(), "main", DB_BTREE, DB_CREATE | DB_EXCL, 0) == 0;
        for (auto& record : mapRecords)
        {
            if (!fOk)
                break;
            Dbt datKey(const_cast<unsigned char*>(record.first.data()), record.first.size());       // Dbt has no const form
            Dbt datValue(record.second.data(), record.second.size());
            fOk = db.put(nullptr, &datKey, &datValue, 0) == 0;
        }
        fOk = db.close(0) == 0 && fOk;      // (close writes the file's pages out)
    }
    catch (const DbException&) {
        fOk = false;
    }
    for (auto& record : mapRecords)
        if (!record.second.empty())
            OPENSSL_cleanse(record.second.data(), record.second.size());
    if (!fOk)
    {
        RemoveTmp();
        strError = "cannot write the new wallet. The wallet was left as it is";
        return false;
    }

    // Then the old one is moved aside, under a name no earlier salvage has used (even one in the same second), and the new one into its place
    const int64 nNow = GetTime();
    std::string strBackup = strprintf("%s.%" PRI64d ".bak", strFile.c_str(), nNow);
    for (int i = 2; std::filesystem::exists(GetDataDir() / strBackup); i++)
        strBackup = strprintf("%s.%" PRI64d ".%d.bak", strFile.c_str(), nNow, i);
    if (!Rename(strFile, strBackup))
    {
        RemoveTmp();
        strError = "cannot rename " + strFile + " to " + strBackup + ". The wallet was left as it is";
        return false;
    }
    if (!Rename(strTmp, strFile))
    {
        if (Rename(strBackup, strFile))
        {
            RemoveTmp();
            strError = "cannot move the new wallet into place. The wallet was left as it is";
        }
        else
            strError = "cannot move the new wallet " + strTmp + " into place, nor the original back from " + strBackup +
                       ": copy one of them to " + strFile + " (" + strBackup + " is the original)";
        return false;
    }
    try {
        bitdb.CheckpointLSN(strFile);
    }
    catch (const DbException&) {
        LogPrintf("-salvagewallet: the checkpoint after the salvage failed\n");
    }
    LogPrintf("-salvagewallet: %u records (%u keys) recovered%s; the damaged file is %s\n", (unsigned)mapRecords.size(), nKeys,
              fDamaged ? " (damage was found)" : "", strBackup.c_str());
    return true;
}

bool IsPlainFileName(const std::string& str)
{
    return !str.empty() && str != "." && str != ".." && str.find_first_of("/\\:") == std::string::npos;
}

bool IsReservedWalletFileName(const std::string& str)
{
    std::string s(str);
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return (char)std::tolower(c); });
    // (what else lives in the data directory, and what SQLite and Berkeley DB make beside a wallet)
    static const char* const vReserved[] = {"blkindex.dat", "peers.dat", "debug.log", ".lock", "corgicoin.conf", "corgicoind.pid", "addr.dat"};
    for (const char* p : vReserved)
        if (s == p)
            return true;
    for (const char* suffix : {"-wal", "-shm", "-journal", ".tmp", ".rewrite", ".rewrite-orig"})
    {
        const size_t n = strlen(suffix);
        if (s.size() > n && s.compare(s.size() - n, n, suffix) == 0)
            return true;
    }
    return s.compare(0, 3, "blk") == 0 && s.size() > 4 && s.compare(s.size() - 4, 4, ".dat") == 0;
}

bool BackupWalletStorage(const std::string& strFile, const std::string& strDest)
{
    // A backup onto the wallet itself (the data directory as the destination, or its file) would copy the file onto its own pages
    {
        std::filesystem::path pathDest(strDest);
        std::error_code ec;
        if (std::filesystem::is_directory(pathDest, ec))
            pathDest /= strFile;
        const std::filesystem::path pathWallet = GetDataDir() / strFile;
        if (std::filesystem::exists(pathDest, ec) && std::filesystem::equivalent(pathDest, pathWallet, ec))
        {
            LogPrintf("backupwallet: %s is the wallet itself, not a backup of it\n", pathDest.string().c_str());
            return false;
        }
    }
    if (IsSqliteWalletFile(strFile))
        return BackupSqliteWallet(strFile, strDest);
    return BackupBerkeleyWallet(strFile, strDest);
}

std::unique_ptr<CWalletStorage> OpenWalletStorage(const std::string& strFile, const char* pszMode)
{
    if (IsSqliteWalletFile(strFile))
    {
        std::unique_ptr<CWalletStorage> storage = OpenSqliteWalletStorage(strFile, pszMode);
        if (!storage)
            storage = std::make_unique<CUnavailableWalletStorage>();
        return storage;
    }
    return std::make_unique<CBerkeleyWalletStorage>(strFile, pszMode);
}

namespace {

void RemoveSqliteFiles(const std::filesystem::path& path)
{
    std::error_code ec;
    for (const char* suffix : {"", "-wal", "-shm", "-journal"})
        std::filesystem::remove(path.string() + suffix, ec);
}

/** The records of a wallet in key order, whole: [(key, value)], bytes as stored. */
bool ReadAllRecords(CWalletStorage& storage, std::vector<std::pair<std::vector<char>, std::vector<char>>>& vRecords)
{
    std::unique_ptr<CWalletStorage::Cursor> pcursor = storage.OpenCursor();
    if (!pcursor)
        return false;
    while (true)
    {
        CDataStream ssKey(SER_DISK, CLIENT_VERSION);
        CDataStream ssValue(SER_DISK, CLIENT_VERSION);
        CWalletStorage::Cursor::Result ret = pcursor->Next(ssKey, ssValue);
        if (ret == CWalletStorage::Cursor::END)
            return true;
        if (ret != CWalletStorage::Cursor::OK)
            return false;
        vRecords.emplace_back(std::vector<char>(ssKey.begin(), ssKey.end()), std::vector<char>(ssValue.begin(), ssValue.end()));
    }
}

void Wipe(std::vector<std::pair<std::vector<char>, std::vector<char>>>& vRecords)
{
    for (auto& r : vRecords)
    {
        OPENSSL_cleanse(r.first.data(), r.first.size());
        OPENSSL_cleanse(r.second.data(), r.second.size());
    }
}

} // namespace

bool MigrateWalletStorage(const std::string& strFrom, const std::string& strTo, std::string& strError)
{
    if (IsSqliteWalletFile(strFrom) || !IsSqliteWalletFile(strTo))
    {
        strError = "the wallet to read must be a Berkeley DB file (wallet.dat) and the new one a name that ends in .sqlite";
        return false;
    }
    if (!SqliteWalletAvailable())
    {
        strError = "this build has no SQLite support (build with -DUSE_SQLITE=ON)";
        return false;
    }
    const std::filesystem::path pathTo = GetDataDir() / strTo;
    if (std::filesystem::exists(pathTo))
    {
        strError = pathTo.string() + " exists already; it is never overwritten";
        return false;
    }

    typedef std::vector<std::pair<std::vector<char>, std::vector<char>>> Records;
    Records vFrom, vBack;
    bool fOk = false;
    {
        std::unique_ptr<CWalletStorage> from = OpenWalletStorage(strFrom, "r+");
        if (!ReadAllRecords(*from, vFrom))
            strError = "could not read " + strFrom;
        else if (vFrom.empty())
            strError = strFrom + " has no records";
        else
        {
            std::unique_ptr<CWalletStorage> to = OpenWalletStorage(strTo, "cr+");
            // everything in one transaction: the new file has all the records or it is removed
            if (!to->TxnBegin())
                strError = "could not start a transaction in " + strTo;
            else
            {
                fOk = true;
                for (auto& r : vFrom)
                {
                    CDataStream ssKey(r.first.data(), r.first.data() + r.first.size(), SER_DISK, CLIENT_VERSION);
                    CDataStream ssValue(r.second.data(), r.second.data() + r.second.size(), SER_DISK, CLIENT_VERSION);
                    if (!to->Write(ssKey, ssValue, false))
                    {
                        strError = "could not write a record to " + strTo;
                        fOk = false;
                        break;
                    }
                }
                if (fOk && !to->TxnCommit())
                {
                    strError = "could not commit " + strTo;
                    fOk = false;
                }
                if (!fOk)
                    to->TxnAbort();
            }
            to->Close();
        }
    }
    if (fOk && !CheckpointSqliteWallet(strTo))
    {
        // (the log holds pages of the wallet that are not in its file yet, and that the copy of the file alone would not have)
        strError = "could not move the log of " + strTo + " into the file";
        fOk = false;
    }
    if (fOk)
    {
        // Read the new file back, as a node would, and compare it with what was read from the old one
        std::unique_ptr<CWalletStorage> back = OpenWalletStorage(strTo, "r");
        fOk = ReadAllRecords(*back, vBack) && vBack == vFrom;
        if (!fOk)
            strError = "the new wallet read back is not the old one";
    }
    if (fOk)
    {
        // One file: nothing of the wallet is left in a log beside it
        std::error_code ecLog;
        const std::filesystem::path pathWal = pathTo.string() + "-wal";
        if (std::filesystem::exists(pathWal, ecLog) && std::filesystem::file_size(pathWal, ecLog) != 0)
        {
            strError = pathWal.string() + " still holds data";
            fOk = false;
        }
    }
    Wipe(vFrom);
    Wipe(vBack);
    if (!fOk)
        RemoveSqliteFiles(pathTo);
    return fOk;
}
