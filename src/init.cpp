// Copyright (c) 2009-2010 Satoshi Nakamoto
// Copyright (c) 2009-2012 The Bitcoin developers
// Copyright (c) 2011-2012 Litecoin Developers
// Copyright (c) 2013 Dogecoin Developers
// Copyright (c) 2014-2026 Corgicoin Developers
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include "db.h"
#include "walletdb.h"
#include "corgicoinrpc.h"
#include "net.h"
#include "init.h"
#include "coins.h"
#include "util.h"
#include "main.h"
#include "ui_interface.h"
#include "compat_openssl.h"
#include "compat_boost.h"
#include "logging.h"
#include "zmqnotify.h"
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <boost/interprocess/sync/file_lock.hpp>

#ifndef WIN32
#include <signal.h>
#endif

using namespace std;
using namespace boost;

std::unique_ptr<CWallet> pwalletMain;
CClientUIInterface uiInterface;

//////////////////////////////////////////////////////////////////////////////
//
// Shutdown
//

// The status the process exits with. 0 unless a start-up error or a fatal error in a worker thread asked for another
// (StartShutdown(1), or the failed start in AppInit): the first non-zero request wins, and a later clean "stop" cannot clear it.
static std::atomic<int> nExitStatus(0);

static void RequestExitStatus(int nStatus)
{
    int nExpected = 0;
    if (nStatus != 0)
        nExitStatus.compare_exchange_strong(nExpected, nStatus);
}

void ExitTimeout(void* parg)
{
#ifdef WIN32
    Sleep(5000); // Wait 5s for graceful shutdown before forcing process exit
    ExitProcess(nExitStatus);
#endif
}

void StartShutdown(int nExitCode)
{
    RequestExitStatus(nExitCode);
#ifdef QT_GUI
    // ensure we leave the Qt main loop for a clean GUI exit (Shutdown() is called in bitcoin.cpp afterwards)
    uiInterface.QueueShutdown();
#else
    // Without UI, Shutdown() can simply be started in a new thread
    CreateThread(Shutdown, nullptr);
#endif
}

void Shutdown(void* parg)
{
    static CCriticalSection cs_Shutdown;
    static bool fTaken;

    // Make this thread recognisable as the shutdown thread
    RenameThread("corgicoin-shutoff");

    bool fFirstThread = false;
    {
        TRY_LOCK(cs_Shutdown, lockShutdown);
        if (lockShutdown)
        {
            fFirstThread = !fTaken;
            fTaken = true;
        }
    }
    static bool fExit;
    if (fFirstThread)
    {
        fShutdown = true;
        DeleteRPCCookie();
        nTransactionsUpdated++;
        {
            // blocks of the initial download that wait for their sync: made durable and connected, not left to the next start
            LOCK(cs_main);
            if (!FlushPendingBlocks())
                LogPrintf("Shutdown() : the blocks that were waiting could not be connected\n");
        }
        bitdb.Flush(false);
        StopNode();
        DumpMempool();
        ZMQShutdown();
        // the wallet threads that StopNode does not count (flush, key pool top-up, relock timer) must be gone before the
        // wallet is freed and exit() destroys the mutexes they lock
        while (nWalletThreadsRunning > 0)
            Sleep(20);
        CoinsShutdown();
        bitdb.Flush(true);
        std::filesystem::remove(GetPidFile());
        UnregisterWallet(pwalletMain.get());
        pwalletMain.reset();  // Explicit cleanup before exit
        CreateThread(ExitTimeout, nullptr);
        Sleep(50);
        LogPrintf("CorgiCoin exited\n\n");
        fExit = true;
#ifndef QT_GUI
        // ensure non UI client get's exited here, but let Bitcoin-Qt reach return 0; in bitcoin.cpp
        // _Exit, not exit: everything that has to reach the disk is flushed and closed above, and exit() would run the static
        // destructors while threads that StopNode does not count (the external IP lookup, a late log line) may still lock the
        // mutexes being destroyed: an intermittent abort at exit ("mutex lock failed", status -6)
        fflush(nullptr);
        std::_Exit(nExitStatus);
#endif
    }
    else
    {
        while (!fExit)
            Sleep(500);
        Sleep(100);
        ExitThread(0);
    }
}

void HandleSIGTERM(int)
{
    fRequestShutdown = true;
}

void HandleSIGHUP(int)
{
    fReopenDebugLog = true;
}


//////////////////////////////////////////////////////////////////////////////
//
// Start
//
#if !defined(QT_GUI)
bool AppInit(int argc, char* argv[])
{
    bool fRet = false;
    try
    {
        //
        // Parameters
        //
        // If Qt is used, parameters/corgicoin.conf are parsed in qt/bitcoin.cpp's main()
        ParseParameters(argc, argv);
        if (!std::filesystem::is_directory(GetDataDir(false)))
        {
            fprintf(stderr, "Error: Specified directory does not exist\n");
            RequestExitStatus(1);   // Shutdown does not return: the status has to be set first
            Shutdown(nullptr);
        }
        ReadConfigFile(mapArgs, mapMultiArgs);

        if (mapArgs.count("-?") || mapArgs.count("--help"))
        {
            // First part of help message is specific to corgicoind / RPC client
            std::string strUsage = _("CorgiCoin version") + " " + FormatFullVersion() + "\n\n" +
                _("Usage:") + "\n" +
                  "  corgicoind [options]                     " + "\n" +
                  "  corgicoind [options] <command> [params]  " + _("Send command to -server or corgicoind") + "\n" +
                  "  corgicoind [options] help                " + _("List commands") + "\n" +
                  "  corgicoind [options] help <command>      " + _("Get help for a command") + "\n";

            strUsage += "\n" + HelpMessage();

            fprintf(stderr, "%s", strUsage.c_str());
            return false;
        }

        // Command-line RPC
        for (int i = 1; i < argc; i++)
            if (!IsSwitchChar(argv[i][0]) && !IStartsWith(argv[i], "corgicoin:"))
                fCommandLine = true;

        if (fCommandLine)
        {
            int ret = CommandLineRPC(argc, argv);
            exit(ret);
        }

        fRet = AppInit2();
    }
    // (Continue: PrintException rethrows, and an exception that leaves main aborts the process instead of letting Shutdown flush
    // and close what init opened. A damaged blkindex.dat makes the database open throw.)
    catch (std::exception& e) {
        PrintExceptionContinue(&e, "AppInit()");
        fRet = false;
    } catch (...) {
        PrintExceptionContinue(nullptr, "AppInit()");
        fRet = false;
    }
    if (!fRet)
    {
        // A start that was refused or failed is an error to whatever started the daemon; a SIGTERM/SIGINT that arrived
        // during start-up is an ordinary stop (status 0), as it is once the node is running.
        if (!fRequestShutdown)
            RequestExitStatus(1);
        Shutdown(nullptr);
    }
    return fRet;
}

extern void noui_connect();
int main(int argc, char* argv[])
{
    bool fRet = false;

    // Connect corgicoind signal handlers
    noui_connect();

    fRet = AppInit(argc, argv);

    if (fRet && fDaemon)
        return 0;

    return 1;
}
#endif

bool static InitError(const std::string &str)
{
    uiInterface.ThreadSafeMessageBox(str, _("CorgiCoin"), CClientUIInterface::OK | CClientUIInterface::MODAL);
    return false;
}

bool static InitWarning(const std::string &str)
{
    uiInterface.ThreadSafeMessageBox(str, _("CorgiCoin"), CClientUIInterface::OK | CClientUIInterface::ICON_EXCLAMATION | CClientUIInterface::MODAL);
    return true;
}


bool static Bind(const CService &addr, bool fError = true) {
    if (IsLimited(addr))
        return false;
    std::string strError;
    if (!BindListenPort(addr, strError)) {
        if (fError)
            return InitError(strError);
        return false;
    }
    return true;
}

// Written beside, synced and renamed into place: a half-written one would stop the node from starting
static bool WriteReindexPending(const std::filesystem::path& path, const std::string& strStage, const std::string& strFolder)
{
    const std::filesystem::path pathNew = path.string() + ".new";
    FILE* file = fopen(pathNew.string().c_str(), "wb");
    if (!file)
        return false;
    bool fOk = fprintf(file, "%s %s\n", strStage.c_str(), strFolder.c_str()) > 0 && fflush(file) == 0;
    FileCommit(file);
    fOk = fclose(file) == 0 && fOk;
    return fOk && RenameOver(pathNew, path);
}

// Core-specific options shared between UI and daemon
// peers.dat, banlist.dat and anchors.dat are written beside, under a name ending in four hex digits, and renamed into place.
// A node that died in between left that file, and nothing removed it. Called under the data directory lock.
static void RemoveLeftoverTempFiles()
{
    std::error_code ec;
    std::vector<std::filesystem::path> vLeft;
    for (std::filesystem::directory_iterator it(GetDataDir(), ec), end; !ec && it != end; it.increment(ec))
    {
        const std::string name = it->path().filename().string();
        for (const char* prefix : {"peers.dat.", "banlist.dat.", "anchors.dat."})
            if (name.size() == strlen(prefix) + 4 && name.compare(0, strlen(prefix), prefix) == 0 &&
                name.find_first_not_of("0123456789abcdef", strlen(prefix)) == std::string::npos)
                vLeft.push_back(it->path());
    }
    for (const std::filesystem::path& path : vLeft)
    {
        LogPrintf("Removing %s, left by a write that did not finish\n", path.filename().string().c_str());
        std::filesystem::remove(path, ec);
    }
}

// The file "version" in the data directory: the newest release that has run on it. Only reported: it changes nothing.
static void StampDataDirVersion()
{
    const std::filesystem::path path = GetDataDir() / "version";
    int nSeen = 0;
    {
        std::ifstream file(path);
        file >> nSeen;
    }
    if (nSeen > CLIENT_VERSION)
    {
        LogPrintf("Warning: this data directory has been used by a newer release (%d, this is %d)\n", nSeen, CLIENT_VERSION);
        return;
    }
    if (nSeen == CLIENT_VERSION)
        return;
    std::ofstream file(path, std::ios::trunc);
    file << CLIENT_VERSION << "\n";
}

std::string HelpMessage()
{
    string strUsage = _("Options:") + "\n" +
        "  -conf=<file>           " + _("Specify configuration file (default: corgicoin.conf)") + "\n" +
        "  -pid=<file>            " + _("Specify pid file (default: corgicoind.pid)") + "\n" +
        "  -gen                   " + _("Generate coins") + "\n" +
        "  -gen=0                 " + _("Don't generate coins") + "\n" +
        "  -datadir=<dir>         " + _("Specify data directory") + "\n" +
        "  -reindex               " + _("Rebuild the block index and chain state from the block files (the old files are kept in a reindex-<time> folder)") + "\n" +
        "  -dbcache=<n>           " + _("Set database cache size in megabytes (default: 25)") + "\n" +
        "  -dbmaxlocks=<n>        " + _("Set the Berkeley DB lock table size, which bounds how big a block or reorganisation can be (default: 537000)") + "\n" +
        "  -dblogsize=<n>         " + _("Set database disk log size in megabytes (default: 100)") + "\n" +
        "  -timeout=<n>           " + _("Specify connection timeout (in milliseconds)") + "\n" +
        "  -proxy=<ip:port>       " + _("Connect through socks proxy") + "\n" +
        "  -socks=<n>             " + _("Select the version of socks proxy to use (4-5, default: 5)") + "\n" +
        "  -tor=<ip:port>         " + _("Use proxy to reach tor hidden services (default: same as -proxy)") + "\n"
        "  -dns                   " + _("Allow DNS lookups for -addnode, -seednode and -connect") + "\n" +
        "  -port=<port>           " + _("Listen for connections on <port> (default: 62556 or testnet: 64556)") + "\n" +
        "  -maxconnections=<n>    " + _("Maintain at most <n> connections to peers (default: 125; at most about 870 where select() is used)") + "\n" +
        "  -addnode=<ip>          " + _("Add a node to connect to and attempt to keep the connection open") + "\n" +
        "  -connect=<ip>          " + _("Connect only to the specified node(s)") + "\n" +
        "  -seednode=<ip>         " + _("Connect to a node to retrieve peer addresses, and disconnect") + "\n" +
        "  -externalip=<ip>       " + _("Specify your own public address") + "\n" +
        "  -onlynet=<net>         " + _("Only connect to nodes in network <net> (IPv4, IPv6 or Tor)") + "\n" +
        "  -discover              " + _("Discover own IP address (default: 1 when listening and no -externalip)") + "\n" +
        "  -listen                " + _("Accept connections from outside (default: 1 if no -proxy or -connect)") + "\n" +
        "  -bind=<addr>           " + _("Bind to given address. Use [host]:port notation for IPv6") + "\n" +
        "  -dnsseed               " + _("Find peers using DNS lookup (default: 1 unless -connect)") + "\n" +
        "  -banscore=<n>          " + _("Threshold for disconnecting misbehaving peers (default: 100)") + "\n" +
        "  -bantime=<n>           " + _("Number of seconds to keep misbehaving peers from reconnecting (default: 86400)") + "\n" +
        "  -pingtimeout=<n>       " + _("Disconnect peers that leave a ping unanswered for <n> seconds (default: 1200)") + "\n" +
        "  -maxreceivebuffer=<n>  " + _("Maximum per-connection receive buffer, <n>*1000 bytes (default: 5000)") + "\n" +
        "  -maxsendbuffer=<n>     " + _("Maximum per-connection send buffer, <n>*1000 bytes (default: 1000)") + "\n" +
#ifdef USE_UPNP
#if USE_UPNP
        "  -upnp                  " + _("Use UPnP to map the listening port (default: 1 when listening)") + "\n" +
#else
        "  -upnp                  " + _("Use UPnP to map the listening port (default: 0)") + "\n" +
#endif
#endif
        "  -detachdb              " + _("Detach block and address databases. Increases shutdown time (default: 0)") + "\n" +
        "  -paytxfee=<amt>        " + _("Fee per KB to add to transactions you send") + "\n" +
        "  -mininput=<amt>        " + _("When creating transactions, ignore inputs with value less than this (default: 0.0001)") + "\n" +
#ifdef QT_GUI
        "  -server                " + _("Accept command line and JSON-RPC commands") + "\n" +
#endif
#if !defined(WIN32) && !defined(QT_GUI)
        "  -daemon                " + _("Run in the background as a daemon and accept commands") + "\n" +
#endif
        "  -testnet               " + _("Use the test network") + "\n" +
        "  -regtest               " + _("Use a private regression-test chain: instant blocks via the generate RPC (P2P port 64666, RPC port 64665)") + "\n" +
        "  -debug                 " + _("Output extra debugging information. Implies all other -debug* options") + "\n" +
        "  -debugnet              " + _("Output extra network debugging information") + "\n" +
        "  -logtimestamps         " + _("Prepend debug output with timestamp") + "\n" +
        "  -logformat=<fmt>       " + _("debug.log line format: text (default) or json (one object per line, with time and msg)") + "\n" +
        "  -logips=<0|1>          " + _("Write peers' public IPv4 addresses to the log; 0 replaces them by [ip], keeping private and loopback ones. IPv6 and onion addresses are always written (default: 1)") + "\n" +
        "  -printtoconsole        " + _("Send trace/debug info to console instead of debug.log file") + "\n" +
        "  -debuglogmaxkb=<n>     " + _("While running, move debug.log to debug.log.old when it passes <n> thousand bytes (default: 0, never)") + "\n" +
#ifdef WIN32
        "  -printtodebugger       " + _("Send trace/debug info to debugger") + "\n" +
#endif
        "  -anchors=<0|1>         " + _("Keep up to two outbound peers across a restart (anchors.dat) and connect to them first (default: 1, 0 on regtest)") + "\n" +
        "  -persistmempool        " + _("Keep the memory pool across a restart (mempool.dat) (default: 0)") + "\n" +
        "  -rpcuser=<user>        " + _("Username for JSON-RPC connections") + "\n" +
        "  -rpcpassword=<pw>      " + _("Password for JSON-RPC connections") + "\n" +
        "  -rpcauth=<u>:<salt>$<hash> " + _("A login for JSON-RPC that holds no password: <hash> is the hex of HMAC-SHA256 of the password with <salt> as key (contrib/rpcauth.py makes the line). May be given more than once") + "\n" +
        "  -rpcwhitelist=<u>:<m>,... " + _("The only JSON-RPC methods the user <u> may call; users no line names may call all of them. May be given more than once") + "\n" +
        "  -rpcratelimit=<n>      " + _("Allow each RPC login <n> calls a second, with bursts of twice that (default: 0, no limit)") + "\n" +
        "  -rpcunixsocket=<path>  " + _("Also serve RPC on a Unix socket only its owner may use; a relative path is inside the data directory, and the client given the same option connects through it (not on Windows)") + "\n" +
        "  -norpccookie           " + _("Without -rpcuser and -rpcpassword, refuse to serve RPC instead of making a cookie file (<datadir>/.cookie) the client reads") + "\n" +
        "  -rpcmaxauthfailures=<n> " + _("Refuse a client address for a minute after <n> failed logins (default: 20)") + "\n" +
        "  -rpcport=<port>        " + _("Listen for JSON-RPC connections on <port> (default: 62555)") + "\n" +
        "  -rpcallowip=<ip>       " + _("Allow JSON-RPC connections from specified IP address") + "\n" +
        "  -rpcservertimeout=<n>  " + _("Close a JSON-RPC connection that makes no progress for <n> seconds (default: 30)") + "\n" +
        "  -rpcmaxbody=<n>        " + _("Largest JSON-RPC request body accepted, in bytes (default: 8388608)") + "\n" +
        "  -rpcmaxconnections=<n> " + _("Most JSON-RPC connections served at once; more get HTTP 503 (default: 64)") + "\n" +
        "  -rpcmaxbatch=<n>       " + _("Most requests in one JSON-RPC batch (default: 1000)") + "\n" +
        "  -rpcmaxreply=<n>       " + _("Stop running the requests of a batch once its replies pass <n> bytes (default: 67108864)") + "\n" +
        "  -rpcbind=<ip>          " + _("Listen for JSON-RPC connections on this address only (repeatable; default: loopback, or every interface if -rpcallowip is set)") + "\n" +
        "  -rpcconnect=<ip>       " + _("Send commands to node running on <ip> (default: 127.0.0.1)") + "\n" +
        "  -walletbackupdir=<dir> " + _("Write a copy of an encrypted wallet into <dir> after its passphrase or keys change (earlier copies stay, and open with the passphrase of their time)") + "\n" +
        "  -walletnotify=<cmd>    " + _("Execute command when a wallet transaction is new or changes (%s in cmd is replaced by the transaction id)") + "\n" +
        "  -blockmaxsize=<n>      " + _("Largest block, in bytes, this node makes (default: the most it may, 500000)") + "\n" +
        "  -blockprioritysize=<n> " + _("Bytes of each block it fills with the highest-priority (old, large-valued) transactions before it goes by fee per byte (default: 27000)") + "\n" +
        "  -maxinboundpergroup=<n> " + _("Accept at most n inbound connections from one network group (the /16 of an IPv4 address); 0: no limit (default: 0)") + "\n" +
        "  -minimumchainwork=<hex> " + _("A chain with less total work than this (as chainwork in getblockchaininfo) is never taken for a finished sync (default: the work of mainnet block 80000; none on testnet and regtest; 0 turns it off, see doc/minimum-chain-work.md)") + "\n" +
        "  -maxreorgdepth=<n>     " + _("Never take a chain with more work that would remove more than <n> blocks from this node's chain (default: 0, no limit). A node that sets it stays on its own chain when a longer one forks further back, which protects against a deep reorganisation by someone with rented hash power but splits it from the network if that chain is the honest one; see doc/reorg-depth.md") + "\n" +
        "  -maxuploadtarget=<MiB> " + _("Try to keep what the node sends in 24 hours under this many MiB: past 90% it stops serving blocks a week older than the tip (and lets the peers that ask go); new blocks are always sent (default: 0, no limit)") + "\n" +
        "  -feefilter=<n>         " + _("Ask peers (protocol 70013) not to announce transactions that pay less than n satoshi per kB; 0 asks nothing (default: 0)") + "\n" +
        "  -coinsvalidate         " + _("Check the inputs of a block against the unspent-output database (chainstate) instead of reading the transactions they spend from the block files (regtest only in this release, default: 0; the database is checked against the index either way, see gettxoutsetinfo)") + "\n" +
        "  -mempoolreplacement    " + _("Let a transaction that pays more replace one in the pool that signalled it can be replaced (BIP 125, see doc/replace-by-fee.md; wallets report bip125-replaceable; default: 0 in this release)") + "\n" +
        "  -limitancestorcount=<n>   " + _("With -mempoolreplacement, the longest chain of unconfirmed transactions accepted, the new one included (default: 25)") + "\n" +
        "  -limitdescendantcount=<n> " + _("With -mempoolreplacement, the most unconfirmed transactions that may hang on one, itself included (default: 25)") + "\n" +
        "  -walletrbf             " + _("Send the wallet's transactions as replaceable, so that bumpfee can raise their fee (default: 0)") + "\n" +
        "  -headersfirst          " + _("Download the block headers first, check them, then fetch the blocks from several peers at once (default: 0, the old one-peer getblocks sync)") + "\n" +
        "  -headersynctimeout=<n> " + _("Seconds a peer may take to answer a request for headers before it is dropped and the others are synced with getblocks for a while (headers-first sync; default: 120)") + "\n" +
        "  -blocktimeout=<n>      " + _("Seconds a peer may hold a requested block before it is dropped (headers-first sync; default: 120; below 1 means the default)") + "\n" +
        "  -blocknotify=<cmd>     " + _("Execute command when the best block changes (%s in cmd is replaced by block hash)") + "\n" +
        "  -standardsigs=<0|1>    " + _("Relay only transactions whose signatures are strict DER with a low S value (default: 0)") + "\n" +
        "  -acceptnonstdtxn=<0|1> " + _("Relay and mine non-standard transactions (default: 0 on mainnet, 1 on testnet and regtest)") + "\n" +
        "  -zmqpubhashblock=<address> " + _("Publish the hash of each new best block on a ZeroMQ socket, e.g. tcp://127.0.0.1:28332") + "\n" +
        "  -zmqpubrawblock=<address>  " + _("Publish each new best block, serialized") + "\n" +
        "  -zmqpubhashtx=<address>    " + _("Publish the txid of each transaction entering the memory pool or a block") + "\n" +
        "  -zmqpubrawtx=<address>     " + _("Publish each such transaction, serialized") + "\n" +
        "  -wallet=<file>         " + _("Wallet file in the data directory (default: wallet.dat; a name that ends in .sqlite is a SQLite wallet, in a build with SQLite; corgicoin-wallet-migrate writes one from a wallet.dat)") + "\n" +
        "  -upgradewallet         " + _("Upgrade wallet to latest format") + "\n" +
        "  -keypool=<n>           " + _("Set key pool size to <n> (default: 100)") + "\n" +
        "  -hdrestoregap=<n>      " + _("How many keys past the last used one sethdseed derives and looks for when restoring a phrase (default: 1000)") + "\n" +
        "  -maxmempoolkb=<n>      " + _("Keep the transaction memory pool under <n> kB, dropping the lowest fee rate first (default: 100000)") + "\n" +
        "  -mempoolexpiry=<n>     " + _("Drop transactions that have waited <n> hours in the memory pool (default: 72)") + "\n" +
        "  -walletcompat          " + _("Record the old low minimum version in HD wallets so releases from before HD wallets can open them (they ignore the HD seed: use only on purpose)") + "\n" +
        "  -walletkdf=scrypt      " + _("Derive the wallet passphrase key with scrypt (memory hard) when encrypting or changing the passphrase. Releases before 4.11 cannot open such a wallet; a wallet that has it keeps it (default: the older iterated hash)") + "\n" +
        "  -maxtxfee=<amt>        " + _("Refuse to make a transaction that pays more than <amt> in fees (default: 10000)") + "\n" +
        "  -rescan                " + _("Rescan the block chain for missing wallet transactions") + "\n" +
        "  -salvagewallet         " + _("Recover the keys of a damaged wallet.dat into a new file (the old one is kept as a .bak) and rescan") + "\n" +
        "  -checkblocks=<n>       " + _("How many blocks to check at startup (default: 2500, 0 = all)") + "\n" +
        "  -blocksyncbatch=<n>    " + _("During the initial download, sync the block files and connect the blocks once per this many blocks (default: 500; 1 = every block)") + "\n" +
        "  -blocksyncseconds=<n>  " + _("... or after this many seconds, if fewer have come (default: 5)") + "\n" +
        "  -checklevel=<n>        " + _("How thorough the block verification is (0-6, default: 1)") + "\n" +
        "  -checkwallet           " + _("Check the wallet's keys at start-up, as verifywallet does, and warn of problems (default: 0)") + "\n" +
        "  -loadblock=<file>      " + _("Imports blocks from external blk000?.dat file") + "\n" +
        "  -?                     " + _("This help message") + "\n";

    strUsage += string() +
        _("\nSSL options: (see the Bitcoin Wiki for SSL setup instructions)") + "\n" +
        "  -rpcssl                                  " + _("Use OpenSSL (https) for JSON-RPC connections") + "\n" +
        "  -rpcsslcertificatechainfile=<file.cert>  " + _("Server certificate file (default: server.cert)") + "\n" +
        "  -rpcsslprivatekeyfile=<file.pem>         " + _("Server private key (default: server.pem)") + "\n" +
        "  -rpcsslciphers=<ciphers>                 " + _("Acceptable ciphers (default: TLSv1+HIGH:!SSLv2:!aNULL:!eNULL:!AH:!3DES:@STRENGTH)") + "\n";

    return strUsage;
}

/** Initialize corgicoin.
 *  @pre Parameters should be parsed and config file should be read.
 */
// Node start time (unix seconds), for the uptime RPC (defined in corgicoinrpc.cpp).
extern int64 nNodeStartTime;

bool AppInit2()
{
    nNodeStartTime = GetTime();
    // ********************************************************* Step 1: setup
#ifdef _MSC_VER
    // Turn off microsoft heap dump noise
    _CrtSetReportMode(_CRT_WARN, _CRTDBG_MODE_FILE);
    _CrtSetReportFile(_CRT_WARN, CreateFileA("NUL", GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, 0));
#endif
#if _MSC_VER >= 1400
    // Disable confusing "helpful" text message on abort, ctrl-c
    _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
#endif
#ifndef WIN32
    umask(077);
#endif
#ifndef WIN32
    // Clean shutdown on SIGTERM
    struct sigaction sa;
    sa.sa_handler = HandleSIGTERM;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    sigaction(SIGTERM, &sa, nullptr);
    sigaction(SIGINT, &sa, nullptr);

    // Reopen debug.log on SIGHUP
    struct sigaction sa_hup;
    sa_hup.sa_handler = HandleSIGHUP;
    sigemptyset(&sa_hup.sa_mask);
    sa_hup.sa_flags = 0;
    sigaction(SIGHUP, &sa_hup, nullptr);
#endif

    // ********************************************************* Step 2: parameter interactions

    // Regression-test mode: a private chain with its own genesis, magic,
    // ports and datadir, minimum-difficulty blocks and the `generate` RPC.
    // It reuses testnet address formats and relaxed standardness rules.
    fRegTest = GetBoolArg("-regtest");
    fTestNet = GetBoolArg("-testnet") || fRegTest;
    if (fRegTest) {
        // Never reach out to the public network from a regtest node.
        SoftSetBoolArg("-dnsseed", false);
        SoftSetBoolArg("-discover", false);
        SoftSetBoolArg("-upnp", false);
    }

    if (mapArgs.count("-bind")) {
        // when specifying an explicit binding address, you want to listen on it
        // even when -connect or -proxy is specified
        SoftSetBoolArg("-listen", true);
    }

    if (mapArgs.count("-connect")) {
        // when only connecting to trusted nodes, do not seed via DNS, or listen by default
        SoftSetBoolArg("-dnsseed", false);
        SoftSetBoolArg("-listen", false);
    }

    if (mapArgs.count("-proxy")) {
        // to protect privacy, do not listen by default if a proxy server is specified
        SoftSetBoolArg("-listen", false);
    }

    if (!GetBoolArg("-listen", true)) {
        // do not map ports or try to retrieve public IP when not listening (pointless)
        SoftSetBoolArg("-upnp", false);
        SoftSetBoolArg("-discover", false);
    }

    if (mapArgs.count("-externalip")) {
        // if an explicit public IP is specified, do not try to find others
        SoftSetBoolArg("-discover", false);
    }

    // ********************************************************* Step 3: parameter-to-internal-flags

    // Initialize logging subsystem
    // a bare -debug is stored as "", which InitLogging reads as no categories: it means all of them
    InitLogging(mapArgs.count("-debug") && mapArgs["-debug"].empty() ? std::string("1") : GetArg("-debug", ""),
                GetBoolArg("-printtoconsole"), GetBoolArg("-logtimestamps"));

    // InitLogging has set fDebug and fDebugNet from the -debug categories ("-debug=net" is a list of categories, not a
    // boolean: reading it as one switched everything off again). A plain -debug (or -debug=1) turns on all of it, and
    // -debugnet adds the network output.
    const bool fDebugAll = GetBoolArg("-debug");
    fDebug = fDebug || fDebugAll;
    if (fDebugAll || GetBoolArg("-debugnet"))
        fDebugNet = true;

    if (GetArg("-maxconnections", 125) > GetMaxConnections())
        LogPrintf("-maxconnections reduced from %d to %d: select() cannot wait on more descriptors than that%s",
                  static_cast<int>(GetArg("-maxconnections", 125)), GetMaxConnections(), "\n");

    bitdb.SetDetach(GetBoolArg("-detachdb", false));

#if !defined(WIN32) && !defined(QT_GUI)
    fDaemon = GetBoolArg("-daemon");
#else
    fDaemon = false;
#endif

    if (fDaemon)
        fServer = true;
    else
        fServer = GetBoolArg("-server");

    /* force fServer when running without GUI */
#if !defined(QT_GUI)
    fServer = true;
#endif
    fPrintToConsole = GetBoolArg("-printtoconsole");
    fPrintToDebugger = GetBoolArg("-printtodebugger");
    fLogTimestamps = GetBoolArg("-logtimestamps");
    fLogIPs = GetBoolArg("-logips", true);
    if (GetArg("-logformat", "text") == "json")
        fLogJson = true;
    else if (GetArg("-logformat", "text") != "text")
        return InitError(_("-logformat must be text or json"));

    if (mapArgs.count("-timeout"))
    {
        int nNewTimeout = GetArg("-timeout", DEFAULT_CONNECT_TIMEOUT_MS);
        if (nNewTimeout > 0 && nNewTimeout < 600000)
            nConnectTimeout = nNewTimeout;
    }

    // Continue to put "/P2SH/" in the coinbase to monitor
    // BIP16 support.
    // This can be removed eventually...
    const char* pszP2SH = "/P2SH/";
    COINBASE_FLAGS << std::vector<unsigned char>(pszP2SH, pszP2SH+strlen(pszP2SH));


    if (mapArgs.count("-paytxfee"))
    {
        if (!ParseMoney(mapArgs["-paytxfee"], nTransactionFee))
            return InitError(strprintf(_("Invalid amount for -paytxfee=<amount>: '%s'"), mapArgs["-paytxfee"].c_str()));
        if (nTransactionFee > 25.0 * COIN)
            InitWarning(_("Warning: -paytxfee is set very high. This is the transaction fee you will pay if you send a transaction."));
    }

    if (mapArgs.count("-maxtxfee"))
    {
        int64 nMax = 0;
        if (!ParseMoney(mapArgs["-maxtxfee"], nMax) || nMax <= 0)
            return InitError(strprintf(_("Invalid amount for -maxtxfee=<amount>: '%s'"), mapArgs["-maxtxfee"].c_str()));
        nMaxTxFee = nMax;
        if (nTransactionFee > nMaxTxFee)
            return InitError(_("-paytxfee is more than -maxtxfee. Lower one of them."));
    }

    if (mapArgs.count("-minimumchainwork"))
    {
        const std::string strWork = mapArgs["-minimumchainwork"];
        if (strWork.empty() || strWork.size() > 64 || strWork.find_first_not_of("0123456789abcdefABCDEF") != std::string::npos)
            return InitError(strprintf(_("Invalid -minimumchainwork=<hex>: '%s'"), strWork.c_str()));
        bnMinimumChainWork.SetHex(strWork);
    }
    else if (!fTestNet && !fRegTest)
    {
        // Mainnet: a floor a few days behind the tip when it was set (block 80000, b9d09330ebf52c48015511933586fa4a01e50e401f6c5219bd9cf404f67e6674).
        // A node whose best chain has less work than this never counts itself synced, so a chain someone makes up cheaply cannot make a new
        // node think it has caught up. -minimumchainwork=0 turns it off. See doc/minimum-chain-work.md for how it is set and renewed.
        bnMinimumChainWork.SetHex(MAINNET_MINIMUM_CHAIN_WORK);
    }

    if (mapArgs.count("-rpcport"))
    {
        // the port is an unsigned 16-bit number further down: 65537 would quietly become 1
        const int64 nPort = GetArg("-rpcport", 0);
        if (nPort < 1 || nPort > 65535)
            return InitError(strprintf(_("-rpcport must be a port number between 1 and 65535, not '%s'"), mapArgs["-rpcport"].c_str()));
    }

    // A number that is not one reads as 0 (GetArg is atoi64), and for these three 0 or less is not "off": -rpcmaxconnections=abc made
    // every call answer 503, stop included, and -rpcmaxbody=-1 made every request too large. Say so at start instead.
    for (const char* pszOpt : {"-rpcmaxconnections", "-rpcservertimeout", "-rpcmaxbody"})
        if (mapArgs.count(pszOpt))
        {
            const std::string& str = mapArgs[pszOpt];
            bool fDigits = !str.empty() && str.size() <= 10;
            for (char c : str)
                fDigits = fDigits && c >= '0' && c <= '9';
            const int64 nValue = fDigits ? GetArg(pszOpt, 0) : 0;
            if (!fDigits || nValue < 1 || nValue > 2147483647)
                return InitError(strprintf(_("%s must be a whole number from 1 to 2147483647, not '%s'"), pszOpt, str.c_str()));
        }

    if (mapArgs.count("-maxuploadtarget"))
    {
        const int64 nMiB = GetArg("-maxuploadtarget", 0);
        if (nMiB < 0 || nMiB > 1000000)
            return InitError(_("-maxuploadtarget must be a number of MiB per day, 0 for no limit"));
        SetMaxUploadTarget((uint64)nMiB * 1024 * 1024);
    }

    if (mapArgs.count("-mininput"))
    {
        if (!ParseMoney(mapArgs["-mininput"], nMinimumInputValue))
            return InitError(strprintf(_("Invalid amount for -mininput=<amount>: '%s'"), mapArgs["-mininput"].c_str()));
    }

    // ********************************************************* Step 4: application initialization: dir lock, daemonize, pidfile, debug log

    // Make sure only a single CorgiCoin process is using the data directory.
    std::filesystem::path pathLockFile = GetDataDir() / ".lock";
    FILE* file = fopen(pathLockFile.string().c_str(), "a"); // empty lock file; created if it doesn't exist.
    if (file) fclose(file);
    static boost::interprocess::file_lock lock(pathLockFile.string().c_str());
    if (!lock.try_lock())
        return InitError(strprintf(_("Cannot obtain a lock on data directory %s.  CorgiCoin is probably already running."), GetDataDir().string().c_str()));

#if !defined(WIN32) && !defined(QT_GUI)
    if (fDaemon)
    {
        // Daemonize. (The lock is let go for the fork and taken again by the child below; it was taken first only to refuse a second
        // node at once, with the message in the terminal.)
        lock.unlock();
        pid_t pid = fork();
        if (pid < 0)
        {
            fprintf(stderr, "Error: fork() returned %d errno %d\n", pid, errno);
            return false;
        }
        if (pid > 0)
        {
            CreatePidFile(GetPidFile(), pid);
            return true;
        }

        pid_t sid = setsid();
        if (sid < 0)
            fprintf(stderr, "Error: setsid() returned %d errno %d\n", sid, errno);

        // The lock is held by the process that runs on. A record lock (fcntl) belongs to the process that took it, not to the child of a
        // fork, so the lock taken above went away when the parent exited, and a second node could open the same data directory.
        if (!lock.try_lock())
            return InitError(strprintf(_("Cannot obtain a lock on data directory %s.  CorgiCoin is probably already running."), GetDataDir().string().c_str()));
    }
#endif

    // With -debug the log is kept for looking through, so it is cut only when it is huge
    ShrinkDebugFile(fDebug ? 1000ULL * 1000000 : 10 * 1000000);
    nDebugLogMaxBytes = static_cast<uint64_t>(std::max<int64>(0, GetArg("-debuglogmaxkb", 0))) * 1000;
    RemoveLeftoverTempFiles();
    StampDataDirVersion();
    LogPrintf("\n\n\n\n\n\n\n\n\n\n\n\n\n\n\n\n\n\n\n\n");
    LogPrintf("CorgiCoin version %s (%s)\n", FormatFullVersion().c_str(), CLIENT_DATE.c_str());

    // Print dependency versions and security warnings
    PrintBoostVersion();
    PrintOpenSSLVersion();
    PrintBerkeleyDBVersion();

#ifdef OPENSSL_1_0_LEGACY
    LogPrintf("\n");
    LogPrintf("*********************************************************************\n");
    LogPrintf("*** CRITICAL SECURITY WARNING: OpenSSL 1.0.x DETECTED            ***\n");
    LogPrintf("*** This version is INSECURE and should NOT be used in production ***\n");
    LogPrintf("*** Please upgrade to OpenSSL 3.0+ immediately                    ***\n");
    LogPrintf("*********************************************************************\n");
    LogPrintf("\n");
#endif
    LogPrintf("Startup time: %s\n", DateTimeStrFormat("%x %H:%M:%S", GetTime()).c_str());
    LogPrintf("Default data directory %s\n", GetDefaultDataDir().string().c_str());
    LogPrintf("Used data directory %s\n", GetDataDir().string().c_str());
    {
        // corgicoin-wallet-migrate works in a .migrate-<time>-<n> directory of the data directory and removes it; one that was killed (SIGKILL,
        // a power cut) leaves it, with a copy of the wallet in it, keys and all
        std::error_code ecMigrate;
        for (std::filesystem::directory_iterator it(GetDataDir(), ecMigrate), end; !ecMigrate && it != end; it.increment(ecMigrate))
        {
            std::error_code ecType;
            if (it->path().filename().string().rfind(".migrate-", 0) == 0 && it->symlink_status(ecType).type() == std::filesystem::file_type::directory)
            {
                LogPrintf("Warning: %s was left by corgicoin-wallet-migrate. It may hold a copy of the wallet, keys and all, and can be deleted\n",
                          it->path().string().c_str());
                InitWarning(strprintf(_("%s was left by a run of corgicoin-wallet-migrate that did not finish. It may contain a copy of your wallet "
                                        "with its keys; it is not used, and can be deleted (the next run of the tool also removes it)."),
                                      it->path().string().c_str()));
            }
        }
    }
    std::ostringstream strErrors;

    if (fDaemon)
        fprintf(stdout, "CorgiCoin server starting\n");

    int64 nStart;

    // ********************************************************* Step 5: network initialization

    int nSocksVersion = GetArg("-socks", 5);

    if (nSocksVersion != 4 && nSocksVersion != 5)
        return InitError(strprintf(_("Unknown -socks proxy version requested: %i"), nSocksVersion));

    if (mapArgs.count("-onlynet")) {
        std::set<enum Network> nets;
        for (std::string snet : GetMultiArgs("-onlynet")) {
            enum Network net = ParseNetwork(snet);
            if (net == NET_UNROUTABLE)
                return InitError(strprintf(_("Unknown network specified in -onlynet: '%s'"), snet.c_str()));
            nets.insert(net);
        }
        for (int n = 0; n < NET_MAX; n++) {
            enum Network net = (enum Network)n;
            if (!nets.count(net))
                SetLimited(net);
        }
    }

    CService addrProxy;
    bool fProxy = false;
    if (mapArgs.count("-proxy")) {
        addrProxy = CService(mapArgs["-proxy"], 9050);
        if (!addrProxy.IsValid())
            return InitError(strprintf(_("Invalid -proxy address: '%s'"), mapArgs["-proxy"].c_str()));

        if (!IsLimited(NET_IPV4))
            SetProxy(NET_IPV4, addrProxy, nSocksVersion);
        if (nSocksVersion > 4) {
#ifdef USE_IPV6
            if (!IsLimited(NET_IPV6))
                SetProxy(NET_IPV6, addrProxy, nSocksVersion);
#endif
            SetNameProxy(addrProxy, nSocksVersion);
        }
        fProxy = true;
    }

    // -tor can override normal proxy, -notor disables tor entirely
    if (!(mapArgs.count("-tor") && mapArgs["-tor"] == "0") && (fProxy || mapArgs.count("-tor"))) {
        CService addrOnion;
        if (!mapArgs.count("-tor"))
            addrOnion = addrProxy;
        else
            addrOnion = CService(mapArgs["-tor"], 9050);
        if (!addrOnion.IsValid())
            return InitError(strprintf(_("Invalid -tor address: '%s'"), mapArgs["-tor"].c_str()));
        SetProxy(NET_TOR, addrOnion, 5);
        SetReachable(NET_TOR);
    }

    // IPv4 can be reached unless -onlynet left it out. Until a routable address of our own was learnt it was not marked so, and
    // a node without one (behind a NAT, with no -externalip) threw away every address its peers sent.
    if (!IsLimited(NET_IPV4))
        SetReachable(NET_IPV4);

    // see Step 2: parameter interactions for more information about these
    fNoListen = !GetBoolArg("-listen", true);
    fDiscover = GetBoolArg("-discover", true);
    fNameLookup = GetBoolArg("-dns", true);
#ifdef USE_UPNP
    fUseUPnP = GetBoolArg("-upnp", USE_UPNP);
#endif

    bool fBound = false;
    if (!fNoListen)
    {
        std::string strError;
        if (mapArgs.count("-bind")) {
            for (std::string strBind : GetMultiArgs("-bind")) {
                CService addrBind;
                if (!Lookup(strBind.c_str(), addrBind, GetListenPort(), false))
                    return InitError(strprintf(_("Cannot resolve -bind address: '%s'"), strBind.c_str()));
                fBound |= Bind(addrBind);
            }
        } else {
            struct in_addr inaddr_any;
            inaddr_any.s_addr = INADDR_ANY;
#ifdef USE_IPV6
            if (!IsLimited(NET_IPV6))
                fBound |= Bind(CService(in6addr_any, GetListenPort()), false);
#endif
            if (!IsLimited(NET_IPV4))
                fBound |= Bind(CService(inaddr_any, GetListenPort()), !fBound);
        }
        if (!fBound)
            return InitError(_("Failed to listen on any port. Use -listen=0 if you want this."));
    }

    if (mapArgs.count("-externalip"))
    {
        for (string strAddr : GetMultiArgs("-externalip")) {
            CService addrLocal(strAddr, GetListenPort(), fNameLookup);
            if (!addrLocal.IsValid())
                return InitError(strprintf(_("Cannot resolve -externalip address: '%s'"), strAddr.c_str()));
            AddLocal(CService(strAddr, GetListenPort(), fNameLookup), static_cast<int>(Local::Manual));
        }
    }

    for (string strDest : GetMultiArgs("-seednode"))
        AddOneShot(strDest);

    // ********************************************************* Step 6: load blockchain

    if (GetBoolArg("-loadblockindextest"))
    {
        CTxDB txdb("r");
        txdb.LoadBlockIndex();
        PrintBlockTree();
        return false;
    }

    // -reindex rebuilds from the block files. They are moved into a folder of their own and read from there, so nothing is ever
    // appended to a file that is being read. reindex.pending names that folder until the rebuild has finished, so that one that
    // was stopped carries on at the next start, with or without -reindex.
    std::vector<std::filesystem::path> vReindexFiles;
    const std::filesystem::path pathPending = GetDataDir() / "reindex.pending";
    std::string strStage, strFolder;
    {
        std::ifstream filePending(pathPending);
        filePending >> strStage >> strFolder;
    }
    if (std::filesystem::exists(pathPending) && ((strStage != "moving" && strStage != "replaying") || strFolder.rfind("reindex-", 0) != 0))
        return InitError(strprintf(_("%s is damaged. Remove it, then start with -reindex"), pathPending.string().c_str()));
    if (strStage.empty() && GetBoolArg("-reindex"))
    {
        if (!std::filesystem::exists(GetDataDir() / "blk0001.dat"))
            return InitError(_("-reindex: there are no block files (blk0001.dat) in the data directory"));
        strStage = "moving";
        strFolder = strprintf("reindex-%" PRI64d, GetTime());
        if (!WriteReindexPending(pathPending, strStage, strFolder))
            return InitError(strprintf(_("-reindex: cannot write %s"), pathPending.string().c_str()));
    }
    if (!strStage.empty())
    {
        const std::filesystem::path pathOld = GetDataDir() / strFolder;
        std::error_code ec;
        std::filesystem::create_directory(pathOld, ec);
        if (ec)
            return InitError(strprintf(_("Cannot create %s for -reindex: %s"), pathOld.string().c_str(), ec.message().c_str()));
        for (unsigned int n = 1; n < 100000; n++)
        {
            const std::string strName = strprintf("blk%04d.dat", n);
            const std::filesystem::path from = GetDataDir() / strName;
            const std::filesystem::path to = pathOld / strName;
            if (strStage == "moving" && !std::filesystem::exists(to) && std::filesystem::exists(from))
            {
                std::filesystem::rename(from, to, ec);
                if (ec)
                    return InitError(strprintf(_("Cannot move %s for -reindex: %s"), from.string().c_str(), ec.message().c_str()));
            }
            if (!std::filesystem::exists(to))
                break;
            vReindexFiles.push_back(to);
        }
        if (vReindexFiles.empty())
            return InitError(strprintf(_("-reindex: there are no block files in %s. Remove %s to start without it"), pathOld.string().c_str(), pathPending.string().c_str()));
        if (strStage == "moving")
        {
            if (!bitdb.Open(GetDataDir()))
                return InitError(_("-reindex: cannot open the database environment"));
            // keep a copy of the old index beside the old block files, then drop it so that it is built again
            {
                LOCK(bitdb.cs_db);
                bitdb.CloseDb("blkindex.dat");
                bitdb.mapFileUseCount.erase("blkindex.dat");
            }
            bitdb.Flush(false);
            // a start stopped between this removal and the new marker comes through here again with nothing left to copy or remove, and
            // dbremove throws for a missing file rather than returning ENOENT
            if (std::filesystem::exists(GetDataDir() / "blkindex.dat"))
            {
                // the copy is the only one kept: if it could not be made, the index is not removed
                std::filesystem::copy_file(GetDataDir() / "blkindex.dat", pathOld / "blkindex.dat", std::filesystem::copy_options::overwrite_existing, ec);
                if (ec)
                {
                    LogPrintf("-reindex: cannot copy blkindex.dat to %s: %s\n", pathOld.string().c_str(), ec.message().c_str());
                    return InitError(strprintf(_("-reindex: cannot copy the old block index to %s: %s. It was not removed."), pathOld.string().c_str(), ec.message().c_str()));
                }
                int ret = bitdb.dbenv.dbremove(nullptr, "blkindex.dat", nullptr, DB_AUTO_COMMIT);
                if (ret != 0)
                    return InitError(strprintf(_("-reindex: cannot remove the old block index (database error %d)"), ret));
            }
            if (!WriteReindexPending(pathPending, "replaying", strFolder))
                return InitError(strprintf(_("-reindex: cannot write %s"), pathPending.string().c_str()));
            LogPrintf("-reindex: %u block file(s) moved to %s, block index removed\n", (unsigned)vReindexFiles.size(), pathOld.string().c_str());
        }
        else
            LogPrintf("-reindex: carrying on with the rebuild from %s\n", pathOld.string().c_str());
    }

    uiInterface.InitMessage(_("Loading block index..."));
    LogPrintf("Loading block index...\n");
    nStart = GetTimeMillis();
    if (!LoadBlockIndex())
        strErrors << _("Error loading blkindex.dat. Start with -reindex to rebuild it from the block files") << "\n";
    else
    {
        LOCK(cs_main);
        if (!RecoverInvalidatedTip())
            strErrors << _("Error rolling back an invalidated block (see debug.log)") << "\n";
    }

    // a block index that did not load is fatal: stop here, before the wallet, the network and RPC are started on top of it
    if (!strErrors.str().empty())
        return InitError(strErrors.str());

    // as LoadBlockIndex can take several minutes, it's possible the user
    // requested to kill corgicoin-qt during the last operation. If so, exit.
    // As the program has not fully started yet, Shutdown() is possibly overkill.
    if (fRequestShutdown)
    {
        LogPrintf("Shutdown requested. Exiting.\n");
        return false;
    }
    LogPrintf(" block index %15" PRI64d "ms\n", GetTimeMillis() - nStart);

    if (GetBoolArg("-printblockindex") || GetBoolArg("-printblocktree"))
    {
        PrintBlockTree();
        return false;
    }

    if (mapArgs.count("-printblock"))
    {
        string strMatch = mapArgs["-printblock"];
        int nFound = 0;
        for (const auto& entry : mapBlockIndex)
        {
            uint256 hash = entry.first;
            if (strncmp(hash.ToString().c_str(), strMatch.c_str(), strMatch.size()) == 0)
            {
                CBlockIndex* pindex = entry.second;
                CBlock block;
                block.ReadFromDisk(pindex);
                block.BuildMerkleTree();
                block.print();
                LogPrintf("\n");
                nFound++;
            }
        }
        if (nFound == 0)
            LogPrintf("No blocks matching %s were found\n", strMatch.c_str());
        return false;
    }

    // ********************************************************* Step 7: load wallet

    uiInterface.InitMessage(_("Loading wallet..."));
    LogPrintf("Loading wallet...\n");
    nStart = GetTimeMillis();
    bool fFirstRun;
    const std::string strWalletFile = GetArg("-wallet", "wallet.dat");
    if (!IsPlainFileName(strWalletFile))
        return InitError(strprintf(_("Invalid -wallet=<file>: '%s' is not a file name in the data directory"), strWalletFile.c_str()));
    if (IsReservedWalletFileName(strWalletFile))
        return InitError(strprintf(_("Invalid -wallet=<file>: '%s' is a file of the data directory that is not a wallet"), strWalletFile.c_str()));
    if (!WalletStorageAvailable(strWalletFile))
        return InitError(strprintf(_("-wallet=%s is a SQLite wallet, and this build has no usable SQLite (build with -DUSE_SQLITE=ON; the library must be %s or newer)"),
                                   strWalletFile.c_str(), SqliteMinimumVersionString()));
    {
        // A wallet.sqlite beside a wallet.dat that is opened by default: the wallet was migrated, and wallet.dat is now stale (a release that does not
        // know SQLite wallets would open it without a word, and the new keys and payments are not in it). Say so, and do not start.
        std::error_code ecSqlite;
        if (!mapArgs.count("-wallet") && std::filesystem::exists(GetDataDir() / "wallet.sqlite", ecSqlite))
            return InitError(_("wallet.sqlite exists in the data directory, and no -wallet is given, so wallet.dat would be opened: that is the old wallet. "
                               "Start with -wallet=wallet.sqlite, or move wallet.sqlite away if wallet.dat is the wallet to use."));
    }
    {
        // A wallet rewrite keeps the original as wallet.dat.rewrite-orig until the new file is in place (and builds the new one
        // as wallet.dat.rewrite). If the wallet file is missing but one of those is there, the process stopped in the
        // middle of a rewrite: starting now would create a new, empty wallet.dat next to the real one, and the
        // user would see an empty wallet. Stop and say where the wallet is.
        const std::filesystem::path pathWallet = GetDataDir() / strWalletFile;
        std::error_code ec;
        if (!std::filesystem::exists(pathWallet, ec))
            for (const char* pszSuffix : {".rewrite-orig", ".rewrite"})
            {
                const std::filesystem::path pathOther = pathWallet.string() + pszSuffix;
                if (std::filesystem::exists(pathOther, ec))
                    return InitError(strprintf(_("%s is missing, but %s exists: CorgiCoin stopped in the middle of rewriting the wallet. "
                                                 "Your keys are in that file. Stop CorgiCoin, copy it to %s, and start again. "
                                                 "(Not starting, so that a new empty wallet does not hide it.)"), strWalletFile.c_str(), pathOther.string().c_str(), strWalletFile.c_str()));
            }
        // -salvagewallet builds the new file as <wallet>.salvage.tmp, then renames the original to <wallet>.<time>.bak and the new file
        // into place. Stopped between the two renames, the wallet file is missing: say where the keys are rather than make an empty wallet.
        if (!std::filesystem::exists(pathWallet, ec))
        {
            const std::filesystem::path pathSalvageTmp = GetDataDir() / SalvageTempFileName(strWalletFile);
            std::string strBackups;
            for (std::filesystem::directory_iterator it(GetDataDir(), ec), end; !ec && it != end; it.increment(ec))
                if (IsSalvageBackupFileName(strWalletFile, it->path().filename().string()))
                    strBackups += (strBackups.empty() ? "" : ", ") + it->path().string();
            std::error_code ecTmp;
            const bool fSalvageTmp = std::filesystem::exists(pathSalvageTmp, ecTmp);
            if (fSalvageTmp || !strBackups.empty())
                return InitError(strprintf(_("%s is missing, but %s exists: CorgiCoin stopped in the middle of -salvagewallet, or the wallet was moved away by one. "
                                             "Your keys are in that file. Stop CorgiCoin, copy the newest .bak (the original wallet)%s to %s, and start again. "
                                             "(Not starting, so that a new empty wallet does not hide it.)"),
                                           strWalletFile.c_str(),
                                           fSalvageTmp ? (pathSalvageTmp.string() + (strBackups.empty() ? "" : ", " + strBackups)).c_str() : strBackups.c_str(),
                                           fSalvageTmp ? _(" or the salvaged wallet (.salvage.tmp)").c_str() : "",
                                           strWalletFile.c_str()));
        }
    }
    if (GetBoolArg("-salvagewallet"))
    {
        if (IsSqliteWalletFile(strWalletFile))
            return InitError(_("-salvagewallet is for Berkeley DB wallets; a damaged SQLite wallet is recovered with sqlite3's .recover"));
        std::string strError;
        if (!SalvageWalletStorage(strWalletFile, strError))
            return InitError(strprintf(_("-salvagewallet failed: %s."), strError.c_str()));
        mapArgs["-rescan"] = "1";       // the transactions were not copied: they are found again
    }
    pwalletMain = std::make_unique<CWallet>(strWalletFile);
    int nLoadWalletRet = pwalletMain->LoadWallet(fFirstRun);
    if (nLoadWalletRet != DB_LOAD_OK)
    {
        if (nLoadWalletRet == DB_CORRUPT)
            strErrors << strprintf(_("Error loading %s: Wallet corrupted"), strWalletFile.c_str()) << "\n";
        else if (nLoadWalletRet == DB_TOO_NEW)
            strErrors << strprintf(_("Error loading %s: Wallet requires newer version of CorgiCoin"), strWalletFile.c_str()) << "\n";
        else if (nLoadWalletRet == DB_NEED_REWRITE)
        {
            strErrors << _("Wallet needed to be rewritten: restart CorgiCoin to complete") << "\n";
            LogPrintf("%s", strErrors.str().c_str());
            return InitError(strErrors.str());
        }
        else
            strErrors << strprintf(_("Error loading %s"), strWalletFile.c_str()) << "\n";
    }

    // -checkwallet: the check of the verifywallet RPC, at every start. It reports and does not stop the node: a damaged
    // wallet is better open, so that what can be spent or dumped still can.
    if (GetBoolArg("-checkwallet", false) && nLoadWalletRet == DB_LOAD_OK && pwalletMain->IsCrypted() && pwalletMain->IsLocked())
    {
        // an encrypted wallet starts locked, and its private keys cannot be checked until it is unlocked: not a problem with it
        LogPrintf("-checkwallet: wallet is encrypted: run verifywallet after walletpassphrase\n");
    }
    else if (GetBoolArg("-checkwallet", false) && nLoadWalletRet == DB_LOAD_OK)
    {
        int nKeys = 0, nHDKeys = 0;
        std::vector<std::string> vProblems;
        if (!pwalletMain->VerifyKeys(nKeys, nHDKeys, vProblems))
            vProblems.push_back("the check could not be run");
        for (const std::string& strProblem : vProblems)
            LogPrintf("-checkwallet: %s\n", strProblem.c_str());
        LogPrintf("-checkwallet: %d keys and %d HD keys checked, %u problems\n", nKeys, nHDKeys, (unsigned)vProblems.size());
        if (!vProblems.empty())
            InitWarning(_("The wallet check found problems: see debug.log, and back up wallet.dat before doing anything else"));
    }

    if (GetBoolArg("-upgradewallet", fFirstRun))
    {
        int nMaxVersion = GetArg("-upgradewallet", 0);
        if (nMaxVersion == 0) // the -upgradewallet without argument case
        {
            LogPrintf("Performing wallet upgrade to %i\n", static_cast<int>(LatestWalletFeature()));
            nMaxVersion = CLIENT_VERSION;
            pwalletMain->SetMinVersion(LatestWalletFeature()); // permanently upgrade the wallet immediately
        }
        else
            LogPrintf("Allowing wallet upgrade up to %i\n", nMaxVersion);
        if (nMaxVersion < pwalletMain->GetVersion())
            strErrors << _("Cannot downgrade wallet") << "\n";
        pwalletMain->SetMaxVersion(nMaxVersion);
    }

    if (fFirstRun)
    {
        // Create new keyUser and set as default key
        RandAddSeedPerfmon();

        CPubKey newDefaultKey;
        if (!pwalletMain->GetKeyFromPool(newDefaultKey, false))
            strErrors << _("Cannot initialize keypool") << "\n";
        pwalletMain->SetDefaultKey(newDefaultKey);
        if (!pwalletMain->SetAddressBookName(pwalletMain->vchDefaultKey.GetID(), ""))
            strErrors << _("Cannot write default address") << "\n";
    }

    LogPrintf("%s", strErrors.str().c_str());
    LogPrintf(" wallet      %15" PRI64d "ms\n", GetTimeMillis() - nStart);
    // likewise a wallet that did not load properly: do not go on to start the node and RPC server with it
    if (!strErrors.str().empty())
        return InitError(strErrors.str());

    RegisterWallet(pwalletMain.get());

    CBlockIndex *pindexRescan = pindexBest;
    if (!vReindexFiles.empty())
        ;   // the chain is being rebuilt: the wallet is scanned once it has been
    else if (GetBoolArg("-rescan"))
        pindexRescan = pindexGenesisBlock;
    else
    {
        CWalletDB walletdb(pwalletMain->strWalletFile);
        CBlockLocator locator;
        if (walletdb.ReadBestBlock(locator))
            pindexRescan = locator.GetBlockIndex();
    }
    if (pindexBest != pindexRescan)
    {
        uiInterface.InitMessage(_("Rescanning..."));
        LogPrintf("Rescanning last %i blocks (from block %i)...\n", pindexBest->nHeight - pindexRescan->nHeight, pindexRescan->nHeight);
        nStart = GetTimeMillis();
        LOCK(cs_main);      // the network threads are not running yet, but the lock order and the chain walk are the same as everywhere else
        pwalletMain->ScanForWalletTransactions(pindexRescan, true);
        LogPrintf(" rescan      %15" PRI64d "ms\n", GetTimeMillis() - nStart);
    }

    // ********************************************************* Step 8: import blocks

    if (!vReindexFiles.empty())
    {
        for (const std::filesystem::path& p : vReindexFiles)
        {
            FILE *file = fopen(p.string().c_str(), "rb");
            if (!file)
                return InitError(strprintf(_("-reindex: cannot open %s"), p.string().c_str()));
            LoadExternalBlockFile(file);
            if (fRequestShutdown)
                break;
        }
        if (!fRequestShutdown && pindexGenesisBlock)
        {
            uiInterface.InitMessage(_("Rescanning..."));
            LogPrintf("-reindex: rebuilt to block %d, rescanning the wallet\n", pindexBest->nHeight);
            {
                LOCK(cs_main);      // as the rescan above: the same lock order and chain walk as everywhere else
                pwalletMain->ScanForWalletTransactions(pindexGenesisBlock, true);
            }
            std::error_code ec;
            std::filesystem::remove(GetDataDir() / "reindex.pending", ec);
            if (ec)
                LogPrintf("-reindex: cannot remove reindex.pending: %s\n", ec.message().c_str());
        }
    }

    if (mapArgs.count("-loadblock"))
    {
        for (string strFile : GetMultiArgs("-loadblock"))
        {
            FILE *file = fopen(strFile.c_str(), "rb");
            if (file)
                LoadExternalBlockFile(file);
            else
            {
                // It used to be skipped without a word, so a mistyped path looked like an import that found nothing to do
                LogPrintf("-loadblock: cannot open %s\n", strFile.c_str());
                InitWarning(strprintf(_("Cannot open the -loadblock file %s"), strFile.c_str()));
            }
        }
    }

    // ********************************************************* Step 9: load peers

    uiInterface.InitMessage(_("Loading addresses..."));
    LogPrintf("Loading addresses...\n");
    nStart = GetTimeMillis();

    {
        CAddrDB adb;
        if (!adb.Read(addrman))
        {
            addrman.Clear();   // a read that failed part way leaves counts that do not match the tables
            LogPrintf("Invalid or missing peers.dat; recreating\n");
        }
    }

    LogPrintf("Loaded %i addresses from peers.dat  %" PRI64d "ms\n",
           addrman.size(), GetTimeMillis() - nStart);

    LoadBanlist();
    LoadAnchors();
    LoadMempool();

    // ********************************************************* Step 10: start node

    if (!CheckDiskSpace())
        return false;

    RandAddSeedPerfmon();

    //// debug print
    LogPrintf("mapBlockIndex.size() = %d\n",   (int)mapBlockIndex.size());
    LogPrintf("nBestHeight = %d\n",            nBestHeight.load());
    LogPrintf("setKeyPool.size() = %d\n",      (int)pwalletMain->setKeyPool.size());
    LogPrintf("mapWallet.size() = %d\n",       (int)pwalletMain->mapWallet.size());
    LogPrintf("mapAddressBook.size() = %d\n",  (int)pwalletMain->mapAddressBook.size());

    {
        std::string strZMQError;
        if (!ZMQInit(strZMQError))
            return InitError(strZMQError);
    }

    if (!CreateThread(StartNode, nullptr))
        InitError(_("Error: could not start node"));

    if (fServer)
        CreateThread(ThreadRPCServer, nullptr);

    // ********************************************************* Step 11: finished

    uiInterface.InitMessage(_("Done loading"));
    LogPrintf("Done loading\n");

    // Add wallet transactions that aren't already in a block to mapTransactions
    {
        LOCK(cs_main);      // the node threads are running by now: this reads the chain and the pool
        pwalletMain->ReacceptWalletTransactions();
    }

#if !defined(QT_GUI)
    // Loop until process is exit()ed from shutdown() function,
    // called from ThreadRPCServer thread when a "stop" command is received.
    while (1)
        Sleep(5000); // Idle loop: wait for shutdown signal from RPC "stop" command
#endif

    return true;
}

