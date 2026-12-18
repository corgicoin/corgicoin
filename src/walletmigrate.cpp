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
// one file, and it is there complete or not at all.

#include "db.h"
#include "init.h"
#include "main.h"
#include "ui_interface.h"
#include "util.h"
#include "wallet.h"
#include "walletstorage.h"

#include <boost/interprocess/sync/file_lock.hpp>

#include <cstdio>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

#ifndef WIN32
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

// What init.cpp defines, which this tool does not link
CClientUIInterface uiInterface;
std::unique_ptr<CWallet> pwalletMain;
void Shutdown(void* parg) { exit(0); }
void StartShutdown(int) { exit(1); }    // only called on a failure (a write that failed): not a migration that succeeded

namespace fs = std::filesystem;

namespace {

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

/** True if the wallet file still has a log sequence number: a clean close of a Berkeley DB file resets it (lsn_reset, at shutdown) to file 0, offset 1,
 *  so a file number that is not zero belongs to a node that was killed or crashed, or is still running. What its log holds is not in the file, and a copy of the file alone
 *  would silently lack the newest keys. (The first 8 bytes of the first page of a Berkeley DB file are its LSN: a file number, then an offset.) */
bool HasLogSequenceNumber(const fs::path& pathWallet, bool& fReadable)
{
    fReadable = false;
    FILE* fp = fopen(pathWallet.string().c_str(), "rb");
    if (!fp)
        return false;
    unsigned char buf[8] = {0};
    fReadable = fread(buf, 1, sizeof(buf), fp) == sizeof(buf);
    fclose(fp);
    // (the file number is the first four bytes, in either byte order: all zero is zero)
    return buf[0] || buf[1] || buf[2] || buf[3];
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
    bool fReadable = false;
    if (HasLogSequenceNumber(pathFrom, fReadable) || !fReadable)
    {
        fprintf(stderr, "Error: %s %s: the node that used it did not stop cleanly, and what is in its log is not in the file. "
                        "Start the node (the version that used it) and stop it again, normally, and then run this.\n",
                pathFrom.string().c_str(), fReadable ? "has a log sequence number" : "cannot be read");
        return 1;
    }

    // A run that was killed could not remove its scratch directory, which holds a copy of the wallet, keys and all. Under the
    // lock no other run is using one.
    RemoveStaleScratchDirs(dirReal);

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

    // From here on the process works in the scratch directory alone
    mapArgs["-datadir"] = scratch.path.string();
    mapArgs.erase("-regtest");
    mapArgs.erase("-testnet");
    std::string strError;
    bool fOk = MigrateWalletStorage(strFrom, strTo, strError);
    bitdb.Flush(true);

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
        else if (fs::exists(pathTo, ec))
        {
            strError = pathTo.string() + " appeared meanwhile; it is never overwritten";
            fOk = false;
        }
        else
        {
            fs::rename(pathTmp, pathTo, ec);
            if (ec)
            {
                strError = "cannot move the new wallet to " + pathTo.string() + ": " + ec.message();
                fOk = false;
            }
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
