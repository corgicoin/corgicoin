// Copyright (c) 2014-2026 Corgicoin Developers
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

// corgicoin-wallet-migrate: write a SQLite wallet from a wallet.dat. A tool of its own, so that corgicoind is never the binary that needs a newer
// Berkeley DB to read an old wallet (build this one, in a build directory of its own, against the Berkeley DB that can read the wallet).
//
//   corgicoin-wallet-migrate [-datadir=<dir>] [-testnet|-regtest] [-wallet=<file>] [-migrateto=<file>]
//
// The wallet.dat is never opened where it is. Under the data directory's lock (a running node, or another run of this, is refused) and with the
// permissions of a private file (umask 077), it is copied into a new directory of its own inside the data directory (mode 0700, removed on every way
// out), and everything (the Berkeley DB environment, the new wallet) is made there. Only the finished, compared wallet is put in the data directory,
// and that atomically: written beside the destination, synced, renamed, and the directory synced. So nothing in the data directory changes but that
// one file, and it is there complete or not at all. A wallet.dat that a killed node left is copied with the log of its environment, which is
// replayed into the copy (DB_RECOVER), as the node's next start would. Interrupted (SIGINT, SIGTERM) or failing, the run removes its copy.

#include "db.h"
#include "init.h"
#include "main.h"
#include "ui_interface.h"
#include "util.h"
#include "wallet.h"
#include "walletstorage.h"

#include <boost/interprocess/sync/file_lock.hpp>

#include <cerrno>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

#ifndef WIN32
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#else
#include <windows.h>
#endif

// What init.cpp defines, which this tool does not link. Only called on a failure (a write that failed): thrown, not exit(), so that the
// scratch directory (a copy of the wallet, keys and all) is removed on the way out; main catches it and exits 1.
CClientUIInterface uiInterface;
std::unique_ptr<CWallet> pwalletMain;
void Shutdown(void* parg) { throw std::runtime_error("shutdown requested during the migration"); }
void StartShutdown(int) { throw std::runtime_error("a write failed during the migration"); }

namespace fs = std::filesystem;

namespace {

/** Set by SIGINT/SIGTERM: the run stops at the next step, and returns through the scratch directory's destructor, which removes it. A second
 *  signal ends the process at once. */
volatile std::sig_atomic_t fInterrupted = 0;

extern "C" void HandleInterrupt(int nSignal)
{
    fInterrupted = 1;
    std::signal(nSignal, SIG_DFL);
}

bool Interrupted()
{
    if (fInterrupted)
        fprintf(stderr, "Error: interrupted; nothing was written, and the copy of the wallet is removed\n");
    return fInterrupted != 0;
}

/** Removes what earlier runs left: directories named as CScratchDir names them. */
void RemoveStaleScratchDirs(const fs::path& dirParent)
{
    std::vector<fs::path> vStale;
    std::error_code ec;
    for (fs::directory_iterator it(dirParent, ec), end; !ec && it != end; it.increment(ec))
        if (it->path().filename().string().rfind(".migrate-", 0) == 0 && it->symlink_status(ec).type() == fs::file_type::directory)
            vStale.push_back(it->path());
    for (const fs::path& dir : vStale)
    {
        fprintf(stdout, "Removing %s, left by a run that did not finish\n", dir.string().c_str());
        fs::remove_all(dir, ec);
        if (ec)
            fprintf(stderr, "Warning: cannot remove %s (it holds a copy of the wallet): %s\n", dir.string().c_str(), ec.message().c_str());
    }
}

/** The scratch directory, removed whichever way MigrateWallet is left. */
class CScratchDir
{
public:
    CScratchDir() {}
    ~CScratchDir()
    {
        if (!path.empty())
        {
            std::error_code ec;
            fs::remove_all(path, ec);
        }
    }
    /** A new directory under dirParent that did not exist (so nobody else's, and with the umask: 0700). */
    bool Create(const fs::path& dirParent)
    {
        for (int i = 0; i < 20; i++)
        {
            const fs::path p = dirParent / strprintf(".migrate-%" PRI64d "-%u", GetTime(), (unsigned int)GetRand(1000000000));
            std::error_code ec;
            if (fs::create_directory(p, ec) && !ec)
            {
                path = p;
#ifndef WIN32
                chmod(p.string().c_str(), 0700);
#endif
                return true;
            }
        }
        return false;
    }
    fs::path path;
};

/** Write the file's pages to the disk. */
bool SyncFile(const fs::path& path)
{
#ifndef WIN32
    int fd = open(path.string().c_str(), O_RDWR);
    if (fd < 0)
        return false;
    bool fOk = fsync(fd) == 0;
    close(fd);
    return fOk;
#else
    FILE* fp = fopen(path.string().c_str(), "rb+");
    if (!fp)
        return false;
    FileCommit(fp);
    fclose(fp);
    return true;
#endif
}

/** Write the directory's entries (a new name, a rename) to the disk. */
bool SyncDirectory(const fs::path& dir)
{
#ifndef WIN32
    int fd = open(dir.string().c_str(), O_RDONLY);
    if (fd < 0)
        return false;
    bool fOk = fsync(fd) == 0;
    close(fd);
    return fOk;
#else
    (void)dir;
    return true;
#endif
}

/** The newest log sequence number on any page of a Berkeley DB file. A clean close resets the LSN of every page (lsn_reset, at shutdown)
 *  to file 0, so a file number that is not zero, on any page, belongs to a node that was killed or crashed: what its log holds is not all in
 *  the file, and a copy of the file alone would silently lack the newest keys. (The first 8 bytes of every page are its LSN: a file number,
 *  then an offset, in the byte order of the machine that wrote the file, which the magic number of the meta page, at offset 12, tells; the
 *  page size is at offset 20.) False if the file cannot be read as one. */
bool ReadNewestPageLSN(const fs::path& pathWallet, uint32_t& nFile, uint32_t& nOffset)
{
    nFile = nOffset = 0;
    std::ifstream file(pathWallet, std::ios::binary);
    if (!file)
        return false;
    unsigned char meta[24];
    if (!file.read(reinterpret_cast<char*>(meta), sizeof(meta)))
        return false;
    auto Little = [](const unsigned char* p) { return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24; };
    auto Big = [](const unsigned char* p) { return uint32_t(p[3]) | uint32_t(p[2]) << 8 | uint32_t(p[1]) << 16 | uint32_t(p[0]) << 24; };
    static const uint32_t BTREE_MAGIC = 0x053162, HASH_MAGIC = 0x061561;
    bool fLittle;
    if (Little(meta + 12) == BTREE_MAGIC || Little(meta + 12) == HASH_MAGIC)
        fLittle = true;
    else if (Big(meta + 12) == BTREE_MAGIC || Big(meta + 12) == HASH_MAGIC)
        fLittle = false;
    else
        return false;
    auto U32 = [&](const unsigned char* p) { return fLittle ? Little(p) : Big(p); };
    const uint32_t nPageSize = U32(meta + 20);
    if (nPageSize < 512 || nPageSize > 65536 || (nPageSize & (nPageSize - 1)) != 0)
        return false;
    file.seekg(0);
    std::vector<unsigned char> page(nPageSize);
    while (true)
    {
        file.read(reinterpret_cast<char*>(page.data()), nPageSize);
        const std::streamsize n = file.gcount();
        if (n == 0)
            break;
        if (n != static_cast<std::streamsize>(nPageSize))
            return false;           // a partial page: not a whole Berkeley DB file
        const uint32_t nPageFile = U32(&page[0]), nPageOffset = U32(&page[4]);
        if (nPageFile > nFile || (nPageFile == nFile && nPageOffset > nOffset))
        {
            nFile = nPageFile;
            nOffset = nPageOffset;
        }
    }
    return file.eof();
}

/** The log files of the environment (database/log.NNNNNNNNNN) */
std::vector<fs::path> ListLogFiles(const fs::path& dirLog)
{
    std::vector<fs::path> vLogs;
    std::error_code ec;
    for (fs::directory_iterator it(dirLog, ec), end; !ec && it != end; it.increment(ec))
    {
        const std::string strName = it->path().filename().string();
        if (strName.size() == 14 && strName.compare(0, 4, "log.") == 0 && strName.find_first_not_of("0123456789", 4) == std::string::npos &&
            it->symlink_status(ec).type() == fs::file_type::regular)
            vLogs.push_back(it->path());
    }
    return vLogs;
}

/** Renames pathFrom to pathTo only if pathTo does not exist, in one step: never over a file that appeared meanwhile. */
bool RenameNoReplace(const fs::path& pathFrom, const fs::path& pathTo, std::string& strError)
{
#ifndef WIN32
    if (link(pathFrom.string().c_str(), pathTo.string().c_str()) == 0)
    {
        unlink(pathFrom.string().c_str());
        return true;
    }
    const int nErr = errno;
    if (nErr == EEXIST)
    {
        strError = pathTo.string() + " appeared meanwhile; it is never overwritten";
        return false;
    }
    if (nErr != EPERM && nErr != ENOTSUP && nErr != EOPNOTSUPP && nErr != EXDEV && nErr != EMLINK)
    {
        strError = "cannot move the new wallet to " + pathTo.string() + ": " + strerror(nErr);
        return false;
    }
    // A file system without hard links (FAT, some network shares): checked, then renamed. Under the data directory's lock no node and
    // no other run of this writes there.
    std::error_code ec;
    if (fs::exists(pathTo, ec))
    {
        strError = pathTo.string() + " appeared meanwhile; it is never overwritten";
        return false;
    }
    fs::rename(pathFrom, pathTo, ec);
    if (ec)
    {
        strError = "cannot move the new wallet to " + pathTo.string() + ": " + ec.message();
        return false;
    }
    return true;
#else
    // without MOVEFILE_REPLACE_EXISTING the move fails if the target exists
    if (MoveFileExW(pathFrom.wstring().c_str(), pathTo.wstring().c_str(), MOVEFILE_WRITE_THROUGH))
        return true;
    const DWORD nErr = GetLastError();
    if (nErr == ERROR_ALREADY_EXISTS || nErr == ERROR_FILE_EXISTS)
        strError = pathTo.string() + " appeared meanwhile; it is never overwritten";
    else
        strError = strprintf("cannot move the new wallet to %s (error %u)", pathTo.string().c_str(), (unsigned int)nErr);
    return false;
#endif
}

int MigrateWallet()
{
    const std::string strFrom = GetArg("-wallet", "wallet.dat");
    const std::string strTo = GetArg("-migrateto", "wallet.sqlite");
    if (!IsPlainFileName(strFrom) || !IsPlainFileName(strTo) || IsReservedWalletFileName(strFrom) || IsReservedWalletFileName(strTo))
    {
        fprintf(stderr, "Error: -wallet and -migrateto are names of files in the data directory (and not of its other files)\n");
        return 1;
    }
    if (IsSqliteWalletFile(strFrom) || !IsSqliteWalletFile(strTo))
    {
        fprintf(stderr, "Error: -wallet is the Berkeley DB wallet to read (wallet.dat) and -migrateto the new one, a name that ends in .sqlite\n");
        return 1;
    }
    if (!SqliteWalletAvailable())
    {
        fprintf(stderr, "Error: this build has no usable SQLite (build with -DUSE_SQLITE=ON; the library must be %s or newer)\n", SqliteMinimumVersionString());
        return 1;
    }

    // The data directory the node uses, worked out here: GetDataDir() remembers its answer, and has to be given the scratch directory
    fs::path dirReal = mapArgs.count("-datadir") ? fs::absolute(mapArgs["-datadir"]) : GetDefaultDataDir();
    if (GetBoolArg("-regtest", false))
        dirReal /= "regtest";
    else if (GetBoolArg("-testnet", false))
        dirReal /= "testnet3";
    std::error_code ec;
    if (!fs::is_directory(dirReal, ec))
    {
        fprintf(stderr, "Error: the data directory %s does not exist\n", dirReal.string().c_str());
        return 1;
    }
    const fs::path pathFrom = dirReal / strFrom;
    const fs::path pathTo = dirReal / strTo;
    if (!fs::is_regular_file(pathFrom, ec))
    {
        fprintf(stderr, "Error: %s does not exist\n", pathFrom.string().c_str());
        return 1;
    }
    if (fs::exists(pathTo, ec))
    {
        fprintf(stderr, "Error: %s exists already; it is never overwritten\n", pathTo.string().c_str());
        return 1;
    }

    // The lock a node takes (init.cpp): no node is running on this data directory, and none starts until this is done
    const fs::path pathLockFile = dirReal / ".lock";
    {
        FILE* file = fopen(pathLockFile.string().c_str(), "a");
        if (file)
            fclose(file);
    }
    boost::interprocess::file_lock lock(pathLockFile.string().c_str());
    if (!lock.try_lock())
    {
        fprintf(stderr, "Error: %s is in use: a node (or another run of this) has the data directory. Stop it first.\n", dirReal.string().c_str());
        return 1;
    }
    // A wallet that was not closed cleanly is copied with the log of the environment, and the environment of the scratch directory is opened
    // with DB_RECOVER, which replays what was committed and is not in the file yet: what a node does at its next start. Not closed cleanly:
    // a page still has a log sequence number, or the log was written after the wallet file was (a node that was killed may not have written
    // its newest pages to the file at all; a clean stop resets the wallet's LSNs last, after every write to the log). The log is not copied
    // otherwise: a tool built against a newer Berkeley DB cannot read an older one's log, and after a clean stop it holds nothing the file lacks.
    // A wallet whose pages refer to a log file that is not there is refused: what that log held is lost to the copy.
    uint32_t nLogFile = 0, nLogOffset = 0;
    if (!ReadNewestPageLSN(pathFrom, nLogFile, nLogOffset))
    {
        fprintf(stderr, "Error: %s cannot be read as a Berkeley DB file\n", pathFrom.string().c_str());
        return 1;
    }
    const fs::path dirLog = dirReal / "database";
    std::vector<fs::path> vLogs = ListLogFiles(dirLog);
    bool fLogNewer = false;
    {
        const fs::file_time_type timeWallet = fs::last_write_time(pathFrom, ec);
        for (const fs::path& pathLog : vLogs)
        {
            std::error_code ecLog;
            const fs::file_time_type timeLog = fs::last_write_time(pathLog, ecLog);
            if (!ec && !ecLog && timeLog > timeWallet)
                fLogNewer = true;
        }
        ec.clear();
    }
    if (nLogFile == 0 && !fLogNewer)
        vLogs.clear();
    else if (nLogFile != 0)
    {
        const fs::path pathNeeded = dirLog / strprintf("log.%010u", (unsigned int)nLogFile);
        const bool fHaveLog = fs::is_regular_file(pathNeeded, ec) && fs::file_size(pathNeeded, ec) > nLogOffset && !ec;
        if (!fHaveLog)
        {
            fprintf(stderr, "Error: %s has a log sequence number (log file %u): the node that used it did not stop cleanly, and %s, the log "
                            "that holds what is not in the file, is not there. Start the node (the version that used it) and stop it again, "
                            "normally, and then run this.\n",
                    pathFrom.string().c_str(), (unsigned int)nLogFile, pathNeeded.string().c_str());
            return 1;
        }
    }
    if (!vLogs.empty())
        printf("%s was not closed cleanly: what its log holds is recovered from %u log file(s), in the copy\n", pathFrom.string().c_str(),
               (unsigned int)vLogs.size());

    // A run that was killed could not remove its scratch directory, which holds a copy of the wallet, keys and all. Under the
    // lock no other run is using one.
    RemoveStaleScratchDirs(dirReal);

    if (Interrupted())
        return 1;
    CScratchDir scratch;
    if (!scratch.Create(dirReal))
    {
        fprintf(stderr, "Error: cannot make a directory in %s\n", dirReal.string().c_str());
        return 1;
    }
    fs::copy_file(pathFrom, scratch.path / strFrom, ec);
    if (ec)
    {
        fprintf(stderr, "Error: cannot copy %s to %s: %s\n", pathFrom.string().c_str(), scratch.path.string().c_str(), ec.message().c_str());
        return 1;
    }
    if (!vLogs.empty())
    {
        fs::create_directory(scratch.path / "database", ec);
        for (const fs::path& pathLog : vLogs)
        {
            if (!ec)
                fs::copy_file(pathLog, scratch.path / "database" / pathLog.filename(), ec);
        }
        if (ec)
        {
            fprintf(stderr, "Error: cannot copy the log of %s to %s: %s\n", dirLog.string().c_str(), scratch.path.string().c_str(), ec.message().c_str());
            return 1;
        }
    }
    if (Interrupted())
        return 1;

    // From here on the process works in the scratch directory alone
    mapArgs["-datadir"] = scratch.path.string();
    mapArgs.erase("-regtest");
    mapArgs.erase("-testnet");
    // GetDataDir remembers its first answer: had anything asked it before (a log line), the environment would be opened in the real data
    // directory, on the wallet itself
    if (!fs::equivalent(GetDataDir(), scratch.path, ec))
    {
        fprintf(stderr, "Error: the data directory was already fixed at %s, not the scratch directory %s; nothing was done\n",
                GetDataDir().string().c_str(), scratch.path.string().c_str());
        return 1;
    }
    std::string strError;
    bool fOk = MigrateWalletStorage(strFrom, strTo, strError);
    bitdb.Flush(true);
    if (fOk && Interrupted())
        return 1;

    if (fOk)
    {
        // Into place: written beside the destination, synced, renamed, and the directory synced
        const fs::path pathTmp = dirReal / (strTo + ".tmp");
        fs::remove(pathTmp, ec);
        fs::copy_file(scratch.path / strTo, pathTmp, fs::copy_options::none, ec);
        if (!ec)
            fs::permissions(pathTmp, fs::perms::owner_read | fs::perms::owner_write, fs::perm_options::replace, ec);
        if (ec || !SyncFile(pathTmp))
        {
            strError = "cannot write the new wallet beside " + pathTo.string() + (ec ? ": " + ec.message() : std::string());
            fOk = false;
        }
        else
        {
            if (!RenameNoReplace(pathTmp, pathTo, strError))
                fOk = false;
            else if (!SyncDirectory(dirReal))
            {
                strError = "cannot sync " + dirReal.string() + " after writing " + pathTo.string();
                fOk = false;
            }
        }
        if (!fOk)
            fs::remove(pathTmp, ec);
    }
    if (!fOk)
    {
        fprintf(stderr, "Error: %s\n", strError.c_str());
        if (!vLogs.empty())
            fprintf(stderr, "(The log of %s was replayed into the copy. If it was written by another Berkeley DB version, start the node that "
                            "used the wallet and stop it again, normally, and then run this.)\n", dirLog.string().c_str());
        return 1;
    }
    printf("Wrote %s from %s (%s was only read, from a copy, and is as it was). Start with -wallet=%s to use it.\n",
           pathTo.string().c_str(), strFrom.c_str(), strFrom.c_str(), strTo.c_str());
    return 0;
}

} // namespace

int main(int argc, char* argv[])
{
#ifndef WIN32
    umask(077);     // before anything is created: the scratch directory, the new wallet
#endif
    ParseParameters(argc, argv);
    std::signal(SIGINT, HandleInterrupt);
    std::signal(SIGTERM, HandleInterrupt);
    if (mapArgs.count("-?") || mapArgs.count("--help") || mapArgs.count("-help"))
    {
        printf("corgicoin-wallet-migrate: write a SQLite wallet from a wallet.dat.\n\n"
               "  corgicoin-wallet-migrate [-datadir=<dir>] [-testnet|-regtest] [-wallet=<file>] [-migrateto=<file>]\n\n"
               "  -wallet=<file>     The Berkeley DB wallet in the data directory (default: wallet.dat). It is only read, from a copy.\n"
               "  -migrateto=<file>  The new SQLite wallet (default: wallet.sqlite; the name ends in .sqlite). It is never overwritten.\n\n"
               "Stop the node first. Then start it with -wallet=<the new file>.\n"
               "To read a wallet.dat of an old Berkeley DB version, build this tool against the newest Berkeley DB.\n");
        return 0;
    }
    try
    {
        // The configuration file of the data directory, as the node reads it (the command line still wins)
        if (std::filesystem::is_directory(GetDataDir(false)))
            ReadConfigFile(mapArgs, mapMultiArgs);
        return MigrateWallet();
    }
    catch (std::exception& e)
    {
        fprintf(stderr, "Error: %s\n", e.what());
    }
    catch (...)
    {
        fprintf(stderr, "Error: unknown\n");
    }
    return 1;
}
