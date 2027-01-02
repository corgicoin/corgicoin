// Copyright (c) 2010 Satoshi Nakamoto
// Copyright (c) 2009-2012 The Bitcoin developers
// Copyright (c) 2011-2012 The Litecoin Developers
// Copyright (c) 2013 Dogecoin Developers
// Copyright (c) 2014-2026 Corgicoin Developers
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include "main.h"
#include "wallet.h"
#include "db.h"
#include "walletdb.h"
#include "walletdump.h"
#include "net.h"
#include "init.h"
#include "bip39.h"
#include "ui_interface.h"
#include "base58.h"
#include "burnpayload.h"
#include "corgicoinrpc.h"

#include "logging.h"

#include <openssl/hmac.h>
#include <openssl/evp.h>
#include <boost/asio.hpp>
#include <boost/asio/ip/v6_only.hpp>
#include <boost/bind.hpp>
#include <filesystem>
#include <boost/iostreams/concepts.hpp>
#include <boost/iostreams/stream.hpp>
#include <boost/asio/ssl.hpp>
#include <fstream>
#include <memory>
#include <list>
#include <set>
#include <sstream>
#include <chrono>
#include <functional>
#include <cerrno>
#include <fcntl.h>
#ifndef WIN32
#include <poll.h>
#include <unistd.h>
#else
#include <io.h>
#include <sys/stat.h>
#endif
#include "fileperm.h"     // (after the others: it brings windows.h)

using namespace std;
using namespace boost;
using namespace boost::asio;
using namespace json_spirit;

void ThreadRPCServer2(void* parg);

static std::string strRPCUserColonPass;
static bool fRPCStaticLogin = false;   // -rpcuser/-rpcpassword (or the cookie) is set: strRPCUserColonPass is a login
// -rpcauth=<user>:<salt>$<hash>: <hash> is the hex of HMAC-SHA256 with the key <salt> over the password, so the file holds no password
struct RPCAuthEntry { std::string user, salt, hash; };
static std::vector<RPCAuthEntry> vRPCAuth;

static std::string HexOfHMACSHA256(const std::string& strKey, const std::string& strMsg)
{
    unsigned char out[EVP_MAX_MD_SIZE];
    unsigned int len = 0;
    if (!HMAC(EVP_sha256(), strKey.data(), (int)strKey.size(), (const unsigned char*)strMsg.data(), strMsg.size(), out, &len) || len != 32)
        return "";
    static const char* hexd = "0123456789abcdef";
    std::string s;
    for (unsigned int i = 0; i < len; i++) { s += hexd[out[i] >> 4]; s += hexd[out[i] & 15]; }
    return s;
}

// "user:salt$hash" -> entry; false if it is not of that form (a salt may not be empty, the hash is 64 hex digits)
static bool ParseRPCAuth(const std::string& str, RPCAuthEntry& e)
{
    size_t c = str.find(':'), d = str.find('$');
    if (c == std::string::npos || d == std::string::npos || c == 0 || d <= c + 1 || d + 1 >= str.size())
        return false;
    e.user = str.substr(0, c);
    e.salt = str.substr(c + 1, d - c - 1);
    e.hash = str.substr(d + 1);
    if (e.salt.find('$') != std::string::npos || e.hash.size() != 64 || e.hash.find_first_not_of("0123456789abcdef") != std::string::npos)
        return false;
    return true;
}
bool AddRPCAuth(const std::string& str)
{
    RPCAuthEntry e;
    if (!ParseRPCAuth(str, e))
        return false;
    vRPCAuth.push_back(e);
    return true;
}
void ClearRPCAuth() { vRPCAuth.clear(); }

// -rpcwhitelist=<user>:<method>,<method>...: the only methods that user may call. A user that no line names may call them all.
// Read before the server takes connections, not changed after.
static std::map<std::string, std::set<std::string> > mapRPCWhitelist;

static bool AddRPCWhitelist(const std::string& str)
{
    const size_t nColon = str.find(':');
    if (nColon == std::string::npos || nColon == 0)
        return false;
    std::set<std::string>& setAllowed = mapRPCWhitelist[str.substr(0, nColon)];    // lines for one user add up
    std::stringstream ss(str.substr(nColon + 1));
    std::string strMethod;
    while (std::getline(ss, strMethod, ','))
        if (!TrimString(strMethod).empty())
            setAllowed.insert(TrimString(strMethod));
    return true;
}

// the user name of a request that HTTPAuthorized accepted
static std::string HTTPUser(map<string, string>& mapHeaders)
{
    const std::string strUserPass = DecodeBase64(TrimString(mapHeaders["authorization"].substr(6)));
    return strUserPass.substr(0, strUserPass.find(':'));
}

// -rpcratelimit=<n>: each login may make <n> calls a second, with bursts of twice that. 0 (the default): no limit.
static CCriticalSection cs_rpcRate;
static std::map<std::string, std::pair<double, std::chrono::steady_clock::time_point> > mapRPCRate; // login -> (calls left, counted at)

static void CheckRPCRate(const std::string& strUser, const std::string& strMethod)
{
    const int64_t nPerSecond = GetArg("-rpcratelimit", 0);
    if (nPerSecond <= 0 || strMethod == "stop")     // the operator can always stop the node
        return;
    const double dBurst = 2.0 * nPerSecond;
    const auto now = std::chrono::steady_clock::now();
    LOCK(cs_rpcRate);
    const auto ins = mapRPCRate.emplace(strUser, std::make_pair(dBurst, now));
    auto& bucket = ins.first->second;
    bucket.first = std::min(dBurst, bucket.first + std::chrono::duration<double>(now - bucket.second).count() * nPerSecond);
    bucket.second = now;
    if (bucket.first < 1)
        throw JSONRPCError(-32005, strprintf("Too many calls: this login is limited to %" PRI64d " a second", (int64)nPerSecond));
    bucket.first -= 1;
}

static void CheckRPCAllowed(const std::string& strUser, const std::string& strMethod)
{
    CheckRPCRate(strUser, strMethod);
    const auto it = mapRPCWhitelist.find(strUser);
    if (it != mapRPCWhitelist.end() && !it->second.count(strMethod))
    {
        LogPrintf("ThreadRPCServer: -rpcwhitelist refused %s a method it may not call\n", strUser.c_str());
        throw JSONRPCError(-32601, "Method not allowed for this user");
    }
}
static std::string strRPCCookieFile;   // set while the server authenticates with a cookie
static CCriticalSection cs_rpcCookie;   // guards strRPCCookieFile: the RPC thread sets it, the shutdown thread clears it
static std::string strRPCSocketFile;   // set once the server has made the -rpcunixsocket socket, so only its own is removed (same lock)

// Cookie authentication: with no -rpcuser and no -rpcpassword the server makes a random password, writes it to
// <datadir>/.cookie (readable by its owner only) and removes the file at shutdown. The command line client reads it.
static const char* COOKIE_USER = "__cookie__";
static std::filesystem::path GetCookiePath() { return std::filesystem::path(GetDataDir()) / ".cookie"; }

static bool GenerateAuthCookie(std::string& strUserPassRet)
{
    unsigned char rand[32];
    if (!GetRandBytesChecked(rand, 32))
        return false;
    static const char* hex = "0123456789abcdef";
    std::string strPass;
    for (int i = 0; i < 32; i++) { strPass += hex[rand[i] >> 4]; strPass += hex[rand[i] & 15]; }
    OPENSSL_cleanse(rand, sizeof(rand));
    strUserPassRet = std::string(COOKIE_USER) + ":" + strPass;

    const std::filesystem::path path = GetCookiePath();
    std::error_code ec;
    std::filesystem::remove(path, ec);
#ifndef WIN32
    // create it closed to everyone else from the start (not written, then chmod)
    int fd = open(path.string().c_str(), O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (fd < 0)
        return false;
    ssize_t n = write(fd, strUserPassRet.data(), strUserPassRet.size());
    close(fd);
    if (n != (ssize_t)strUserPassRet.size())
        return false;
#else
    std::ofstream file(path.string().c_str(), std::ios::out | std::ios::trunc | std::ios::binary);
    if (file && !RestrictToOwner(path))
        LogPrintf("Cannot limit %s to its owner; the folder's permissions apply\n", path.string().c_str());
    file << strUserPassRet;
    file.close();
    if (!file)
        return false;
#endif
    {
        LOCK(cs_rpcCookie);
        strRPCCookieFile = path.string();
    }
    return true;
}

static void DeleteAuthCookie()
{
    LOCK(cs_rpcCookie);
    if (strRPCCookieFile.empty())
        return;
    std::error_code ec;
    std::filesystem::remove(strRPCCookieFile, ec);
    strRPCCookieFile.clear();
}

void DeleteRPCCookie()
{
    DeleteAuthCookie();
    // and the socket: removed by the shutdown thread like the cookie, as the listener thread may not get that far
    LOCK(cs_rpcCookie);
    if (!strRPCSocketFile.empty())
    {
        std::error_code ec;
        std::filesystem::remove(strRPCSocketFile, ec);
        strRPCSocketFile.clear();
    }
}

static bool ReadAuthCookie(std::string& strUserPassRet)
{
    std::ifstream file(GetCookiePath().string().c_str(), std::ios::in | std::ios::binary);
    if (!file)
        return false;
    std::getline(file, strUserPassRet);
    return strUserPassRet.compare(0, strlen(COOKIE_USER) + 1, std::string(COOKIE_USER) + ":") == 0;
}

// Failed logins per client address: after -rpcmaxauthfailures (default 20) in a minute the address is refused for the
// rest of that minute, even with the right password. (A sleep per failure would tie up a handler thread instead.)
static CCriticalSection cs_rpcAuthFailures;
static std::map<std::string, std::pair<int, int64>> mapRPCAuthFailures;   // address -> (failures, start of window)
static const int64 RPC_AUTH_WINDOW = 60;

// Loopback clients are never locked out: RPC listens on loopback only by default, and any local process (or a pool retrying a
// stale password) could otherwise lock the real pool and corgicoin-cli out, a minute at a time, for as long as it liked.
static bool RPCAuthExempt(const std::string& strAddr)
{
    boost::system::error_code ec;
    boost::asio::ip::address addr = boost::asio::ip::make_address(strAddr, ec);
    if (ec)
        return false;
    if (addr.is_v6() && addr.to_v6().is_v4_mapped())
        addr = boost::asio::ip::make_address_v4(boost::asio::ip::v4_mapped, addr.to_v6());
    return addr.is_loopback();
}

static bool RPCAuthLockedOut(const std::string& strAddr)
{
    if (RPCAuthExempt(strAddr))
        return false;
    LOCK(cs_rpcAuthFailures);
    auto it = mapRPCAuthFailures.find(strAddr);
    if (it == mapRPCAuthFailures.end())
        return false;
    if (GetTime() - it->second.second >= RPC_AUTH_WINDOW)
    {
        mapRPCAuthFailures.erase(it);
        return false;
    }
    return it->second.first >= std::max<int64>(1, GetArg("-rpcmaxauthfailures", 20));
}

static void RPCAuthFailed(const std::string& strAddr)
{
    if (RPCAuthExempt(strAddr))
        return;
    LOCK(cs_rpcAuthFailures);
    const int64 now = GetTime();
    if (mapRPCAuthFailures.size() > 1000)
        for (auto it = mapRPCAuthFailures.begin(); it != mapRPCAuthFailures.end();)
            it = (now - it->second.second >= RPC_AUTH_WINDOW) ? mapRPCAuthFailures.erase(it) : std::next(it);
    auto& e = mapRPCAuthFailures[strAddr];
    if (now - e.second >= RPC_AUTH_WINDOW || e.first == 0)
        e = std::make_pair(0, now);
    e.first++;
}

static std::atomic<int64> nWalletUnlockTime;
static CCriticalSection cs_nWalletUnlockTime;

// Default JSON-RPC port. Regtest gets its own so a regtest node can run next
// to a mainnet/testnet one; testnet keeps the historical mainnet default.
static int DefaultRPCPort()
{
    return GetBoolArg("-regtest", false) ? 64665 : 62555;
}

extern Value getconnectioncount(const Array& params, bool fHelp); // in rpcnet.cpp
extern Value getpeerinfo(const Array& params, bool fHelp);
extern Value ping(const Array& params, bool fHelp);
extern Value getmemoryinfo(const Array& params, bool fHelp);
Value exportblocks(const Array& params, bool fHelp);
Value estimatefee(const Array& params, bool fHelp);
Value getrpcinfo(const Array& params, bool fHelp);
Value logging(const Array& params, bool fHelp);

Value getmetrics(const Array& params, bool fHelp);
Value bumpfee(const Array& params, bool fHelp);
Value fundrawtransaction(const Array& params, bool fHelp);
Value verifywallet(const Array& params, bool fHelp);
Value importaddress(const Array& params, bool fHelp);
Value importpubkey(const Array& params, bool fHelp);
Value getwatchonlybalance(const Array& params, bool fHelp);
Value listwatchonlyunspent(const Array& params, bool fHelp);
extern Value getnettotals(const Array& params, bool fHelp);
extern Value setban(const Array& params, bool fHelp);
extern Value listbanned(const Array& params, bool fHelp);
extern Value clearbanned(const Array& params, bool fHelp);
extern Value addnode(const Array& params, bool fHelp);
extern Value getaddednodeinfo(const Array& params, bool fHelp);
extern Value getnodeaddresses(const Array& params, bool fHelp);
extern Value getmempoolentry(const Array& params, bool fHelp);
extern Value getmempoolinfo(const Array& params, bool fHelp);
extern Value verifychain(const Array& params, bool fHelp);
extern Value invalidateblock(const Array& params, bool fHelp);
extern Value reconsiderblock(const Array& params, bool fHelp);
extern Value disconnectnode(const Array& params, bool fHelp);
extern Value dumpprivkey(const Array& params, bool fHelp); // in rpcdump.cpp
extern Value importprivkey(const Array& params, bool fHelp);
extern Value getrawtransaction(const Array& params, bool fHelp); // in rcprawtransaction.cpp
extern Value gettxout(const Array& params, bool fHelp); // in rpcrawtransaction.cpp
extern Value gettxoutsetinfo(const Array& params, bool fHelp); // in utxoset.cpp
extern Value testmempoolaccept(const Array& params, bool fHelp); // in rpcrawtransaction.cpp
extern Value prioritisetransaction(const Array& params, bool fHelp); // in rpcrawtransaction.cpp
extern Value listunspent(const Array& params, bool fHelp);
extern Value lockunspent(const Array& params, bool fHelp);
extern Value abandontransaction(const Array& params, bool fHelp);
extern Value listlockunspent(const Array& params, bool fHelp);
extern Value dumpwallet(const Array& params, bool fHelp);
extern Value exportwalletencrypted(const Array& params, bool fHelp);
extern Value importwalletencrypted(const Array& params, bool fHelp);
extern Value importwallet(const Array& params, bool fHelp);
extern Value createrawtransaction(const Array& params, bool fHelp);
extern Value decoderawtransaction(const Array& params, bool fHelp);
extern Value signrawtransaction(const Array& params, bool fHelp);
extern Value sendrawtransaction(const Array& params, bool fHelp);

const Object emptyobj;

void ThreadRPCServer3(void* parg);

// Connections that exist from the moment they are accepted until their handler thread has destroyed them. A connection's
// socket is registered with the io_context of ThreadRPCServer2, which must not be destroyed before the last of them is.
static std::atomic<int> nRPCConnectionsOpen(0);

static void RPCAbortStalledConnections();

Object JSONRPCError(int code, const string& message)
{
    Object error;
    error.emplace_back("code", code);
    error.emplace_back("message", message);
    return error;
}
void RPCTypeCheck(const Array& params,
                  const list<Value_type>& typesExpected)
{
    unsigned int i = 0;
    for (Value_type t : typesExpected)
    {
        if (params.size() <= i)
            break;

       const Value& v = params[i];
        if (v.type() != t)
        {
            string err = strprintf("Expected type %s, got %s",
                                   Value_type_name[t], Value_type_name[v.type()]);
            throw JSONRPCError(-3, err);
        }
        i++;
    }
}
void RPCTypeCheck(const Object& o,
                  const map<string, Value_type>& typesExpected)
{
    for (const auto& t : typesExpected)
    {
        const Value& v = find_value(o, t.first);
        if (v.type() == null_type)
            throw JSONRPCError(-3, strprintf("Missing %s", t.first.c_str()));
        if (v.type() != t.second)
        {
            string err = strprintf("Expected type %s for %s, got %s",
                                   Value_type_name[t.second], t.first.c_str(), Value_type_name[v.type()]);
            throw JSONRPCError(-3, err);
        }
    }
}

double GetDifficulty(const CBlockIndex* blockindex = nullptr)
{
    // Floating point number that is a multiple of the minimum difficulty,
    // minimum difficulty = 1.0.
    if (blockindex == nullptr)
    {
        if (pindexBest == nullptr)
            return 1.0;
        else
            blockindex = pindexBest;
    }

    int nShift = (blockindex->nBits >> 24) & 0xff;

    double dDiff =
        static_cast<double>(0x0000ffff) / static_cast<double>(blockindex->nBits & 0x00ffffff);

    while (nShift < 29)
    {
        dDiff *= 256.0;
        nShift++;
    }
    while (nShift > 29)
    {
        dDiff /= 256.0;
        nShift--;
    }

    return dDiff;
}


int64 AmountFromValue(const Value& value)
{
    double dAmount = value.get_real();
    if (dAmount <= 0.0 || dAmount > 500000000.0)
        throw JSONRPCError(-3, "Invalid amount");
    const double dSatoshis = dAmount * COIN;
    const int64 nAmount = roundint64(dSatoshis);
    // An amount with more than 8 decimal places is not one that can be paid. It was rounded without a word (and one under half a
    // satoshi became 0). The margin is for the error of a double, which grows with the size of the amount.
    if (std::fabs(dSatoshis - static_cast<double>(nAmount)) > std::max(0.01, dSatoshis * 1e-15))
        throw JSONRPCError(-3, "Invalid amount: more than 8 decimal places");
    if (nAmount <= 0 || !MoneyRange(nAmount))
        throw JSONRPCError(-3, "Invalid amount");
    return nAmount;
}

Value ValueFromAmount(int64 amount)
{
    return static_cast<double>(amount) / static_cast<double>(COIN);
}

std::string
HexBits(unsigned int nBits)
{
    union {
        int32_t nBits;
        char cBits[4];
    } uBits;
    uBits.nBits = htonl((int32_t)nBits);
    return HexStr(BEGIN(uBits.cBits), END(uBits.cBits));
}

std::string
HelpRequiringPassphrase()
{
    return pwalletMain->IsCrypted()
        ? "\nrequires wallet passphrase to be set with walletpassphrase first"
        : "";
}

void
EnsureWalletIsUnlocked()
{
    if (pwalletMain->IsLocked())
        throw JSONRPCError(-13, "Error: Please enter the wallet passphrase with walletpassphrase first.");
}

// BIP 125: "yes" if the transaction, or an unconfirmed one it rests on, signals that it can be replaced; "no" if it is confirmed
// or nothing it rests on signals; "unknown" for an unconfirmed one this node's pool does not hold
static std::string Bip125Replaceable(const CWalletTx& wtx, int confirms)
{
    if (confirms > 0)
        return "no";
    LOCK(mempool.cs);
    if (!mempool.exists(wtx.GetHash()))
        return "unknown";
    std::set<uint256> setSeen;
    std::vector<const CTransaction*> vWork(1, static_cast<const CTransaction*>(&wtx));
    while (!vWork.empty())
    {
        const CTransaction* ptx = vWork.back();
        vWork.pop_back();
        for (const CTxIn& txin : ptx->vin)
        {
            if (txin.nSequence < 0xfffffffe)
                return "yes";
            auto itParent = mempool.mapTx.find(txin.prevout.hash);
            if (itParent != mempool.mapTx.end() && setSeen.insert(txin.prevout.hash).second)
                vWork.push_back(&itParent->second);
        }
    }
    return "no";
}

void WalletTxToJSON(const CWalletTx& wtx, Object& entry)
{
    int confirms = wtx.GetDepthInMainChain();
    entry.emplace_back("confirmations", confirms);
    entry.emplace_back("bip125-replaceable", Bip125Replaceable(wtx, confirms));
    if (confirms)
    {
        entry.emplace_back("blockhash", wtx.hashBlock.GetHex());
        entry.emplace_back("blockindex", wtx.nIndex);
    }
    entry.emplace_back("txid", wtx.GetHash().GetHex());
    entry.emplace_back("time", (int64_t)wtx.GetTxTime());
    for (const auto& item : wtx.mapValue)
        entry.emplace_back(item.first, item.second);
}

string AccountFromValue(const Value& value)
{
    string strAccount = value.get_str();
    if (strAccount == "*")
        throw JSONRPCError(-11, "Invalid account name");
    return strAccount;
}

Object blockToJSON(const CBlock& block, const CBlockIndex* blockindex)
{
    Object result;
    result.emplace_back("hash", block.GetHash().GetHex());
    CMerkleTx txGen(block.vtx[0]);
    txGen.SetMerkleBranch(&block);
    result.emplace_back("confirmations", static_cast<int>(txGen.GetDepthInMainChain()));
    result.emplace_back("size", static_cast<int>(::GetSerializeSize(block, SER_NETWORK, PROTOCOL_VERSION)));
    result.emplace_back("height", blockindex->nHeight);
    result.emplace_back("version", block.nVersion);
    result.emplace_back("merkleroot", block.hashMerkleRoot.GetHex());
    Array txs;
    for (const CTransaction&tx : block.vtx)
        txs.push_back(tx.GetHash().GetHex());
    result.emplace_back("tx", txs);
    result.emplace_back("time", (int64_t)block.GetBlockTime());
    result.emplace_back("nonce", (uint64_t)block.nNonce);
    result.emplace_back("bits", HexBits(block.nBits));
    result.emplace_back("difficulty", GetDifficulty(blockindex));

    if (blockindex->pprev)
        result.emplace_back("previousblockhash", blockindex->pprev->GetBlockHash().GetHex());
    if (blockindex->pnext)
        result.emplace_back("nextblockhash", blockindex->pnext->GetBlockHash().GetHex());
    return result;
}

/// Note: This interface may still be subject to change.

string CRPCTable::help(string strCommand) const
{
    string strRet;
    set<rpcfn_type> setDone;
    for (const auto& mi : mapCommands)
    {
        const CRPCCommand *pcmd = mi.second;
        string strMethod = mi.first;
        // We already filter duplicates, but these deprecated screw up the sort order
        if (strMethod.find("label") != string::npos)
            continue;
        if (strCommand != "" && strMethod != strCommand)
            continue;
        try
        {
            Array params;
            rpcfn_type pfn = pcmd->actor;
            if (setDone.insert(pfn).second)
                (*pfn)(params, true);
        }
        catch (std::exception& e)
        {
            // Help text is returned in an exception
            string strHelp = string(e.what());
            if (strCommand == "")
                if (strHelp.find('\n') != string::npos)
                    strHelp = strHelp.substr(0, strHelp.find('\n'));
            strRet += strHelp + "\n";
        }
    }
    if (strRet == "")
        strRet = strprintf("help: unknown command: %s\n", strCommand.c_str());
    strRet = strRet.substr(0,strRet.size()-1);
    return strRet;
}

Value help(const Array& params, bool fHelp)
{
    if (fHelp || params.size() > 1)
        throw runtime_error(
            "help [command]\n"
            "List commands, or get help for a command.");

    string strCommand;
    if (params.size() > 0)
        strCommand = params[0].get_str();

    return tableRPC.help(strCommand);
}


Value stop(const Array& params, bool fHelp)
{
    if (fHelp || params.size() != 0)
        throw runtime_error(
            "stop\n"
            "Stop CorgiCoin server.");
    // Shutdown will take long enough that the response should get back
    StartShutdown();
    return "CorgiCoin server has now stopped running!";
}


Value getblockcount(const Array& params, bool fHelp)
{
    if (fHelp || params.size() != 0)
        throw runtime_error(
            "getblockcount\n"
            "Returns the number of blocks in the longest block chain.");

    return nBestHeight.load();
}


Value getdifficulty(const Array& params, bool fHelp)
{
    if (fHelp || params.size() != 0)
        throw runtime_error(
            "getdifficulty\n"
            "Returns the proof-of-work difficulty as a multiple of the minimum difficulty.");

    return GetDifficulty();
}


// CorgiCoin: Return average network hashes per second based on last number of blocks.
Value GetNetworkHashPS(int lookup) {
    if (pindexBest == nullptr)
        return 0;

    // If lookup is -1, then use blocks since last difficulty change.
    if (lookup <= 0)
        lookup = pindexBest->nHeight % 2016 + 1;

    // If lookup is larger than chain, then set it to chain length.
    if (lookup > pindexBest->nHeight)
        lookup = pindexBest->nHeight;

    // No blocks to measure over (the genesis block alone)
    if (lookup <= 0)
        return 0;

    CBlockIndex* pindexPrev = pindexBest;
    for (int i = 0; i < lookup; i++)
        pindexPrev = pindexPrev->pprev;

    // Blocks that share a timestamp (regtest, or fast blocks) or run backwards give no usable time span: dividing
    // by it would give infinity or a negative rate, and converting that to an integer is undefined
    double timeDiff = pindexBest->GetBlockTime() - pindexPrev->GetBlockTime();
    if (timeDiff <= 0)
        return 0;
    double timePerBlock = timeDiff / lookup;

    double hashps = (static_cast<double>(GetDifficulty()) * pow(2.0, 32)) / timePerBlock;
    if (!(hashps >= 0) || hashps > 9.0e18)   // NaN, negative, or beyond int64
        return 0;
    return static_cast<int64_t>(hashps);
}

Value getnetworkhashps(const Array& params, bool fHelp)
{
    if (fHelp || params.size() > 1)
        throw runtime_error(
            "getnetworkhashps [blocks]\n"
            "Returns the estimated network hashes per second based on the last 120 blocks.\n"
            "Pass in [blocks] to override # of blocks, -1 specifies since last difficulty change.");

    return GetNetworkHashPS(params.size() > 0 ? params[0].get_int() : 120);
}


Value getgenerate(const Array& params, bool fHelp)
{
    if (fHelp || params.size() != 0)
        throw runtime_error(
            "getgenerate\n"
            "Returns true or false.");

    return GetBoolArg("-gen");
}


// Mine blocks synchronously on a regtest chain. Each coinbase commits to its
// height so blocks mined in the same second to the same address can never
// produce duplicate coinbase txids.
Value generate(const Array& params, bool fHelp)
{
    if (fHelp || params.size() < 1 || params.size() > 2)
        throw runtime_error(
            "generate <nblocks> [address]\n"
            "Mine <nblocks> blocks immediately (regtest only) and return their hashes.\n"
            "The coinbase pays [address] if given, else -mineraddress, else a wallet key.");

    if (!fRegTest)
        throw JSONRPCError(-32601, "generate is only available in regtest mode (-regtest)");

    int nBlocks = params[0].get_int();
    if (nBlocks < 0 || nBlocks > 10000)
        throw JSONRPCError(-8, "nblocks must be between 0 and 10000");

    CScript scriptPayTo;
    if (params.size() > 1) {
        CBitcoinAddress address(params[1].get_str());
        if (!address.IsValid())
            throw JSONRPCError(-5, "Invalid CorgiCoin address");
        scriptPayTo.SetDestination(address.Get());
    }

    CReserveKey reservekey(pwalletMain.get());
    Array blockHashes;
    unsigned int nExtraNonce = 0;
    while (nBlocks-- > 0)
    {
        if (fShutdown)
            break;
        int nHeight;
        {
            LOCK(cs_main);
            nHeight = nBestHeight + 1;
        }
        std::unique_ptr<CBlock> pblock(CreateNewBlock(reservekey));
        if (!pblock)
            throw JSONRPCError(-1, "Couldn't create new block");
        if (!scriptPayTo.empty())
            pblock->vtx[0].vout[0].scriptPubKey = scriptPayTo;

        uint256 hashTarget = CBigNum().SetCompact(pblock->nBits).getuint256();
        for (;;) {
            ++nExtraNonce;
            pblock->vtx[0].vin[0].scriptSig = (CScript() << nHeight << CBigNum(nExtraNonce)) + COINBASE_FLAGS;
            pblock->hashMerkleRoot = pblock->BuildMerkleTree();
            bool fFound = false;
            for (pblock->nNonce = 0; pblock->nNonce < 0x10000; pblock->nNonce++)
                if (pblock->GetPoWHash() <= hashTarget) { fFound = true; break; }
            if (fFound)
                break;
        }

        if (!CheckWork(pblock.get(), *pwalletMain, reservekey))
            throw JSONRPCError(-1, "generate: block not accepted (see debug.log)");
        blockHashes.push_back(pblock->GetHash().GetHex());
    }
    return blockHashes;
}

Value setgenerate(const Array& params, bool fHelp)
{
    if (fHelp || params.size() < 1 || params.size() > 2)
        throw runtime_error(
            "setgenerate <generate> [genproclimit]\n"
            "<generate> is true or false to turn generation on or off.\n"
            "Generation is limited to [genproclimit] processors, -1 is unlimited.");

    bool fGenerate = true;
    if (params.size() > 0)
        fGenerate = params[0].get_bool();

    if (params.size() > 1)
    {
        int nGenProcLimit = params[1].get_int();
        mapArgs["-genproclimit"] = itostr(nGenProcLimit);
        if (nGenProcLimit == 0)
            fGenerate = false;
    }
    mapArgs["-gen"] = (fGenerate ? "1" : "0");

    GenerateBitcoins(fGenerate, pwalletMain.get());
    return Value::null;
}


Value gethashespersec(const Array& params, bool fHelp)
{
    if (fHelp || params.size() != 0)
        throw runtime_error(
            "gethashespersec\n"
            "Returns a recent hashes per second performance measurement while generating.");

    if (GetTimeMillis() - nHPSTimerStart > 8000)
        return (int64_t)0;
    return (int64_t)dHashesPerSec;
}


Value getinfo(const Array& params, bool fHelp)
{
    if (fHelp || params.size() != 0)
        throw runtime_error(
            "getinfo\n"
            "Returns an object containing various state info.");

    CService addrProxy;
    GetProxy(NET_IPV4, addrProxy);

    Object obj;
    obj.emplace_back("version",       static_cast<int>(CLIENT_VERSION));
    obj.emplace_back("protocolversion",static_cast<int>(PROTOCOL_VERSION));
    obj.emplace_back("walletversion", pwalletMain->GetVersion());
    obj.emplace_back("balance",       ValueFromAmount(pwalletMain->GetBalance()));
    obj.emplace_back("blocks",        static_cast<int>(nBestHeight));
    obj.emplace_back("connections",   static_cast<int>(vNodes.size()));
    obj.emplace_back("proxy",         (addrProxy.IsValid() ? addrProxy.ToStringIPPort() : string()));
    obj.emplace_back("difficulty",    static_cast<double>(GetDifficulty()));
    obj.emplace_back("testnet",       fTestNet);
    obj.emplace_back("keypoololdest", (int64_t)pwalletMain->GetOldestKeyPoolTime());
    obj.emplace_back("keypoolsize",   pwalletMain->GetKeyPoolSize());
    obj.emplace_back("paytxfee",      ValueFromAmount(nTransactionFee));
    obj.emplace_back("mininput",      ValueFromAmount(nMinimumInputValue));
    if (pwalletMain->IsCrypted())
        obj.emplace_back("unlocked_until", (int64_t)nWalletUnlockTime / 1000);
    obj.emplace_back("errors",        GetWarnings("statusbar"));
    return obj;
}


// Merged-mining work since start-up, for getmininginfo (under cs_main, as the calls that change them are)
static uint64_t nAuxWorkBuilt = 0, nAuxWorkReused = 0, nAuxSubmitted = 0, nAuxAccepted = 0, nAuxStale = 0;

Value getmininginfo(const Array& params, bool fHelp)
{
    if (fHelp || params.size() != 0)
        throw runtime_error(
            "getmininginfo\n"
            "Returns an object containing mining-related information.");

    Object obj;
    obj.emplace_back("blocks",        static_cast<int>(nBestHeight));
    obj.emplace_back("currentblocksize",(uint64_t)nLastBlockSize);
    obj.emplace_back("currentblocktx",(uint64_t)nLastBlockTx);
    obj.emplace_back("difficulty",    static_cast<double>(GetDifficulty()));
    obj.emplace_back("errors",        GetWarnings("statusbar"));
    obj.emplace_back("generate",      fGenerateBitcoins.load());
    obj.emplace_back("genproclimit",  static_cast<int>(GetArg("-genproclimit", -1)));
    obj.emplace_back("hashespersec",  gethashespersec(params, false));
    obj.emplace_back("networkhashps", getnetworkhashps(params, false));
    obj.emplace_back("pooledtx",      (uint64_t)mempool.size());
    Object aux;
    aux.emplace_back("built", nAuxWorkBuilt);          // blocks made for createauxblock/getauxblock
    aux.emplace_back("reused", nAuxWorkReused);        // calls answered with work already made
    aux.emplace_back("submitted", nAuxSubmitted);
    aux.emplace_back("accepted", nAuxAccepted);
    aux.emplace_back("stale", nAuxStale);              // submissions for work no longer held
    obj.emplace_back("auxwork", aux);
    obj.emplace_back("testnet",       fTestNet);
    return obj;
}


Value getnewaddress(const Array& params, bool fHelp)
{
    if (fHelp || params.size() > 1)
        throw runtime_error(
            "getnewaddress [account]\n"
            "Returns a new CorgiCoin address for receiving payments.  "
            "If [account] is specified (recommended), it is added to the address book "
            "so payments received with the address will be credited to [account].");

    // Parse the account first so we don't generate a key if there's an error
    string strAccount;
    if (params.size() > 0)
        strAccount = AccountFromValue(params[0]);

    if (!pwalletMain->IsLocked())
        pwalletMain->TopUpKeyPool();

    // Generate a new key that is added to wallet
    CPubKey newKey;
    if (!pwalletMain->GetKeyFromPool(newKey, false))
        throw JSONRPCError(-12, "Error: Keypool ran out, please call keypoolrefill first");
    CKeyID keyID = newKey.GetID();

    pwalletMain->SetAddressBookName(keyID, strAccount);

    return CBitcoinAddress(keyID).ToString();
}


Value getrawchangeaddress(const Array& params, bool fHelp)
{
    if (fHelp || params.size() > 0)
        throw runtime_error(
            "getrawchangeaddress\n"
            "Returns a new CorgiCoin address for receiving change, for use with\n"
            "raw transactions. It is not added to the address book, so the\n"
            "wallet treats payments to it as change.");

    if (!pwalletMain->IsLocked())
        pwalletMain->TopUpKeyPool();

    CReserveKey reservekey(pwalletMain.get());
    CPubKey vchPubKey = reservekey.GetReservedKey();
    if (!vchPubKey.IsValid())
        throw JSONRPCError(-12, "Error: Keypool ran out, please call keypoolrefill first");
    reservekey.KeepKey();

    return CBitcoinAddress(vchPubKey.GetID()).ToString();
}

CBitcoinAddress GetAccountAddress(string strAccount, bool bForceNew=false)
{
    CWalletDB walletdb(pwalletMain->strWalletFile);

    CAccount account;
    walletdb.ReadAccount(strAccount, account);

    bool bKeyUsed = false;

    // Check if the current key has been used
    if (account.vchPubKey.IsValid())
    {
        CScript scriptPubKey;
        scriptPubKey.SetDestination(account.vchPubKey.GetID());
        for (const auto& walletItem : pwalletMain->mapWallet)
        {
            if (!account.vchPubKey.IsValid())
                break;
            const CWalletTx& wtx = walletItem.second;
            for (const CTxOut& txout : wtx.vout)
                if (txout.scriptPubKey == scriptPubKey)
                    bKeyUsed = true;
        }
    }

    // Generate a new key
    if (!account.vchPubKey.IsValid() || bForceNew || bKeyUsed)
    {
        if (!pwalletMain->GetKeyFromPool(account.vchPubKey, false))
            throw JSONRPCError(-12, "Error: Keypool ran out, please call keypoolrefill first");

        pwalletMain->SetAddressBookName(account.vchPubKey.GetID(), strAccount);
        walletdb.WriteAccount(strAccount, account);
    }

    return CBitcoinAddress(account.vchPubKey.GetID());
}

Value getaccountaddress(const Array& params, bool fHelp)
{
    if (fHelp || params.size() != 1)
        throw runtime_error(
            "getaccountaddress <account>\n"
            "Returns the current CorgiCoin address for receiving payments to this account.");

    // Parse the account first so we don't generate a key if there's an error
    string strAccount = AccountFromValue(params[0]);

    Value ret;

    ret = GetAccountAddress(strAccount).ToString();

    return ret;
}



Value setaccount(const Array& params, bool fHelp)
{
    if (fHelp || params.size() < 1 || params.size() > 2)
        throw runtime_error(
            "setaccount <corgicoinaddress> <account>\n"
            "Sets the account associated with the given address.");

    CBitcoinAddress address(params[0].get_str());
    if (!address.IsValid())
        throw JSONRPCError(-5, "Invalid CorgiCoin address");


    string strAccount;
    if (params.size() > 1)
        strAccount = AccountFromValue(params[1]);

    // Detect when changing the account of an address that is the 'unused current key' of another account:
    if (pwalletMain->mapAddressBook.count(address.Get()))
    {
        string strOldAccount = pwalletMain->mapAddressBook[address.Get()];
        if (address == GetAccountAddress(strOldAccount))
            GetAccountAddress(strOldAccount, true);
    }

    pwalletMain->SetAddressBookName(address.Get(), strAccount);

    return Value::null;
}


Value getaccount(const Array& params, bool fHelp)
{
    if (fHelp || params.size() != 1)
        throw runtime_error(
            "getaccount <corgicoinaddress>\n"
            "Returns the account associated with the given address.");

    CBitcoinAddress address(params[0].get_str());
    if (!address.IsValid())
        throw JSONRPCError(-5, "Invalid CorgiCoin address");

    string strAccount;
    auto mi = pwalletMain->mapAddressBook.find(address.Get());
    if (mi != pwalletMain->mapAddressBook.end() && !(*mi).second.empty())
        strAccount = (*mi).second;
    return strAccount;
}


Value getaddressesbyaccount(const Array& params, bool fHelp)
{
    if (fHelp || params.size() != 1)
        throw runtime_error(
            "getaddressesbyaccount <account>\n"
            "Returns the list of addresses for the given account.");

    string strAccount = AccountFromValue(params[0]);

    // Find all addresses that have the given account
    Array ret;
    for (const auto& item : pwalletMain->mapAddressBook)
    {
        const CBitcoinAddress& address = item.first;
        const string& strName = item.second;
        if (strName == strAccount)
            ret.push_back(address.ToString());
    }
    return ret;
}

Value settxfee(const Array& params, bool fHelp)
{
    if (fHelp || params.size() < 1 || params.size() > 1)
        throw runtime_error(
            "settxfee <amount>\n"
            "<amount> is a real and is rounded to the nearest 0.00000001");

    // Amount
    int64 nAmount = 0;
    if (params[0].get_real() != 0.0)
        nAmount = AmountFromValue(params[0]);        // rejects 0.0 amounts

    // every send would then fail on the -maxtxfee check: refuse it here, as -paytxfee is refused at startup
    if (nAmount > nMaxTxFee)
        throw JSONRPCError(-8, strprintf("The fee is more than -maxtxfee (%s)", FormatMoney(nMaxTxFee).c_str()));
    nTransactionFee = nAmount;
    return true;
}

Value setmininput(const Array& params, bool fHelp)
{
    if (fHelp || params.size() < 1 || params.size() > 1)
        throw runtime_error(
            "setmininput <amount>\n"
            "<amount> is a real and is rounded to the nearest 0.00000001");

    // Amount
    int64 nAmount = 0;
    if (params[0].get_real() != 0.0)
        nAmount = AmountFromValue(params[0]);        // rejects 0.0 amounts

    nMinimumInputValue = nAmount;
    return true;
}

Value sendtoaddress(const Array& params, bool fHelp)
{
    if (fHelp || params.size() < 2 || params.size() > 4)
        throw runtime_error(
            "sendtoaddress <corgicoinaddress> <amount> [comment] [comment-to]\n"
            "<amount> is a real and is rounded to the nearest 0.00000001"
            + HelpRequiringPassphrase());

    CBitcoinAddress address(params[0].get_str());
    if (!address.IsValid())
        throw JSONRPCError(-5, "Invalid CorgiCoin address");

    // Amount
    int64 nAmount = AmountFromValue(params[1]);

    // Wallet comments
    CWalletTx wtx;
    if (params.size() > 2 && params[2].type() != null_type && !params[2].get_str().empty())
        wtx.mapValue["comment"] = params[2].get_str();
    if (params.size() > 3 && params[3].type() != null_type && !params[3].get_str().empty())
        wtx.mapValue["to"]      = params[3].get_str();

    if (pwalletMain->IsLocked())
        throw JSONRPCError(-13, "Error: Please enter the wallet passphrase with walletpassphrase first.");

    string strError = pwalletMain->SendMoneyToDestination(address.Get(), nAmount, wtx);
    if (strError != "")
        throw JSONRPCError(-4, strError);

    return wtx.GetHash().GetHex();
}

Value burncoin(const Array& params, bool fHelp)
{
    if (fHelp || params.size() < 2 || params.size() > 2)
        throw runtime_error(
            "burncoin <amount> <data>\n"
            "Burn CORG by sending to a provably unspendable OP_RETURN output.\n"
            "<amount> is the amount of CORG to burn.\n"
            "<data> is a hex string (max 80 bytes) embedded in the burn transaction.\n"
            "Use this for cross-chain burn proofs (e.g., Solana wallet address + partner token ID).\n"
            "The burned coins are permanently destroyed and cannot be recovered.\n"
            "\nExample: burncoin 1000 \"<partner_id><solana_wallet_hex>\"");

    if (pwalletMain->IsLocked())
        throw JSONRPCError(-13, "Error: Please enter the wallet passphrase with walletpassphrase first.");

    // Amount to burn
    int64 nAmount = AmountFromValue(params[0]);
    if (nAmount < COIN)
        throw JSONRPCError(-3, "Burn amount must be at least 1 CORG");

    // Data to embed (hex string)
    string strData = params[1].get_str();
    if (!IsHex(strData))
        throw JSONRPCError(-8, "Data must be a hex string");
    vector<unsigned char> vData = ParseHex(strData);
    if (vData.empty() || vData.size() > 80)
        throw JSONRPCError(-3, "Data must be 1-80 bytes (as hex string, so 2-160 hex chars)");

    // Build the OP_RETURN script
    CScript scriptBurn;
    scriptBurn << OP_RETURN << vData;

    // Create the transaction
    CWalletTx wtx;
    CReserveKey keyChange(pwalletMain.get());
    int64 nFeeRequired;

    vector<pair<CScript, int64>> vecSend;
    vecSend.push_back({scriptBurn, nAmount});

    bool fCreated = pwalletMain->CreateTransaction(vecSend, wtx, keyChange, nFeeRequired);
    if (!fCreated)
    {
        if (nAmount + nFeeRequired > pwalletMain->GetBalance())
            throw JSONRPCError(-6, "Insufficient funds (amount + fee exceeds balance)");
        throw JSONRPCError(-4, "Transaction creation failed");
    }

    if (!pwalletMain->CommitTransaction(wtx, keyChange))
        throw JSONRPCError(-4, "Transaction commit failed");

    // Return burn details
    Object result;
    result.emplace_back("txid", wtx.GetHash().GetHex());
    result.emplace_back("amount", ValueFromAmount(nAmount));
    result.emplace_back("data", strData);
    result.emplace_back("status", "burned");
    return result;
}

Value burnforpartner(const Array& params, bool fHelp)
{
    if (fHelp || params.size() != 3)
        throw runtime_error(
            "burnforpartner <amount> <partner_tag> <solana_address>\n"
            "Burn CORG to a partner-addressed OP_RETURN output, per the\n"
            "bridge payload spec (doc/burn-payload-spec.md).\n"
            "<amount> is the amount of CORG to burn.\n"
            "<partner_tag> is a 4-character ASCII tag registered in the bridge\n"
            "  (e.g. \"CORG\"). Must match partners.json on the bridge side.\n"
            "<solana_address> is a base58-encoded 32-byte Solana public key.\n"
            "The burned coins are permanently destroyed and cannot be recovered.");

    if (pwalletMain->IsLocked())
        throw JSONRPCError(-13, "Error: Please enter the wallet passphrase with walletpassphrase first.");

    int64 nAmount = AmountFromValue(params[0]);
    if (nAmount < COIN)
        throw JSONRPCError(-3, "Burn amount must be at least 1 CORG");

    string strPartner = params[1].get_str();
    if (!burnpayload::IsValidPartnerTag(strPartner))
        throw JSONRPCError(-3, "partner_tag must be exactly 4 printable ASCII characters");

    string strSolAddr = params[2].get_str();
    vector<unsigned char> vSolDest;
    if (!DecodeBase58(strSolAddr.c_str(), vSolDest))
        throw JSONRPCError(-3, "solana_address is not valid base58");
    if (vSolDest.size() != burnpayload::SOL_DEST_LEN)
        throw JSONRPCError(-3, "solana_address must decode to exactly 32 bytes");

    vector<unsigned char> vPayload;
    try {
        vPayload = burnpayload::Encode(strPartner, vSolDest);
    } catch (const std::exception& e) {
        throw JSONRPCError(-3, e.what());
    }

    CScript scriptBurn;
    scriptBurn << OP_RETURN << vPayload;

    CWalletTx wtx;
    CReserveKey keyChange(pwalletMain.get());
    int64 nFeeRequired;

    vector<pair<CScript, int64>> vecSend;
    vecSend.push_back({scriptBurn, nAmount});

    bool fCreated = pwalletMain->CreateTransaction(vecSend, wtx, keyChange, nFeeRequired);
    if (!fCreated)
    {
        if (nAmount + nFeeRequired > pwalletMain->GetBalance())
            throw JSONRPCError(-6, "Insufficient funds (amount + fee exceeds balance)");
        throw JSONRPCError(-4, "Transaction creation failed");
    }

    if (!pwalletMain->CommitTransaction(wtx, keyChange))
        throw JSONRPCError(-4, "Transaction commit failed");

    Object result;
    result.emplace_back("txid", wtx.GetHash().GetHex());
    result.emplace_back("amount", ValueFromAmount(nAmount));
    result.emplace_back("partner", strPartner);
    result.emplace_back("sol_dest", strSolAddr);
    result.emplace_back("payload_hex", HexStr(vPayload));
    result.emplace_back("status", "burned");
    return result;
}

Value decodeburn(const Array& params, bool fHelp)
{
    if (fHelp || params.size() != 1)
        throw runtime_error(
            "decodeburn <scriptPubKey_hex>\n"
            "Parse a hex-encoded scriptPubKey and, if it matches the bridge\n"
            "burn payload spec (doc/burn-payload-spec.md), return the decoded\n"
            "partner tag and Solana destination.\n"
            "Returns an error if the script is not a valid bridge burn.");

    string strHex = params[0].get_str();
    if (!IsHex(strHex))
        throw JSONRPCError(-8, "The script must be a hex string");
    vector<unsigned char> vScript = ParseHex(strHex);
    CScript script(vScript.begin(), vScript.end());

    string partner;
    vector<unsigned char> solDest;
    if (!burnpayload::DecodeScript(script, partner, solDest))
        throw JSONRPCError(-3, "scriptPubKey is not a valid bridge burn payload");

    Object result;
    result.emplace_back("magic", string(burnpayload::MAGIC, burnpayload::MAGIC_LEN));
    result.emplace_back("partner", partner);
    result.emplace_back("sol_dest_hex", HexStr(solDest));
    result.emplace_back("sol_dest_base58", EncodeBase58(solDest));
    return result;
}

Value signmessage(const Array& params, bool fHelp)
{
    if (fHelp || params.size() != 2)
        throw runtime_error(
            "signmessage <corgicoinaddress> <message>\n"
            "Sign a message with the private key of an address");

    EnsureWalletIsUnlocked();

    string strAddress = params[0].get_str();
    string strMessage = params[1].get_str();

    CBitcoinAddress addr(strAddress);
    if (!addr.IsValid())
        throw JSONRPCError(-3, "Invalid address");

    CKeyID keyID;
    if (!addr.GetKeyID(keyID))
        throw JSONRPCError(-3, "Address does not refer to key");

    CKey key;
    if (!pwalletMain->GetKey(keyID, key))
        throw JSONRPCError(-4, "Private key not available");

    CDataStream ss(SER_GETHASH, 0);
    ss << strMessageMagic;
    ss << strMessage;

    vector<unsigned char> vchSig;
    if (!key.SignCompact(Hash(ss.begin(), ss.end()), vchSig))
        throw JSONRPCError(-5, "Sign failed");

    return EncodeBase64(&vchSig[0], vchSig.size());
}

Value verifymessage(const Array& params, bool fHelp)
{
    if (fHelp || params.size() != 3)
        throw runtime_error(
            "verifymessage <corgicoinaddress> <signature> <message>\n"
            "Verify a signed message");

    string strAddress  = params[0].get_str();
    string strSign     = params[1].get_str();
    string strMessage  = params[2].get_str();

    CBitcoinAddress addr(strAddress);
    if (!addr.IsValid())
        throw JSONRPCError(-3, "Invalid address");

    CKeyID keyID;
    if (!addr.GetKeyID(keyID))
        throw JSONRPCError(-3, "Address does not refer to key");

    bool fInvalid = false;
    vector<unsigned char> vchSig = DecodeBase64(strSign.c_str(), &fInvalid);

    if (fInvalid)
        throw JSONRPCError(-5, "Malformed base64 encoding");

    CDataStream ss(SER_GETHASH, 0);
    ss << strMessageMagic;
    ss << strMessage;

    CKey key;
    if (!key.SetCompactSignature(Hash(ss.begin(), ss.end()), vchSig))
        return false;

    return (key.GetPubKey().GetID() == keyID);
}


Value getreceivedbyaddress(const Array& params, bool fHelp)
{
    if (fHelp || params.size() < 1 || params.size() > 2)
        throw runtime_error(
            "getreceivedbyaddress <corgicoinaddress> [minconf=1]\n"
            "Returns the total amount received by <corgicoinaddress> in transactions with at least [minconf] confirmations.");

    // corgicoin address
    CBitcoinAddress address = CBitcoinAddress(params[0].get_str());
    CScript scriptPubKey;
    if (!address.IsValid())
        throw JSONRPCError(-5, "Invalid CorgiCoin address");
    scriptPubKey.SetDestination(address.Get());
    if (!IsMine(*pwalletMain,scriptPubKey))
        return static_cast<double>(0.0);

    // Minimum confirmations
    int nMinDepth = 1;
    if (params.size() > 1)
        nMinDepth = params[1].get_int();

    // Tally
    int64 nAmount = 0;
    for (const auto& entry : pwalletMain->mapWallet)
    {
        const CWalletTx& wtx = entry.second;
        if (wtx.IsCoinBase() || !wtx.IsFinal())
            continue;

        for (const CTxOut& txout : wtx.vout)
            if (txout.scriptPubKey == scriptPubKey)
                if (wtx.GetDepthInMainChain() >= nMinDepth)
                    nAmount += txout.nValue;
    }

    return  ValueFromAmount(nAmount);
}


void GetAccountAddresses(string strAccount, set<CTxDestination>& setAddress)
{
    for (const auto& item : pwalletMain->mapAddressBook)
    {
        const CTxDestination& address = item.first;
        const string& strName = item.second;
        if (strName == strAccount)
            setAddress.insert(address);
    }
}

Value getreceivedbyaccount(const Array& params, bool fHelp)
{
    if (fHelp || params.size() < 1 || params.size() > 2)
        throw runtime_error(
            "getreceivedbyaccount <account> [minconf=1]\n"
            "Returns the total amount received by addresses with <account> in transactions with at least [minconf] confirmations.");

    // Minimum confirmations
    int nMinDepth = 1;
    if (params.size() > 1)
        nMinDepth = params[1].get_int();

    // Get the set of pub keys assigned to account
    string strAccount = AccountFromValue(params[0]);
    set<CTxDestination> setAddress;
    GetAccountAddresses(strAccount, setAddress);

    // Tally
    int64 nAmount = 0;
    for (const auto& entry : pwalletMain->mapWallet)
    {
        const CWalletTx& wtx = entry.second;
        if (wtx.IsCoinBase() || !wtx.IsFinal())
            continue;

        for (const CTxOut& txout : wtx.vout)
        {
            CTxDestination address;
            if (ExtractDestination(txout.scriptPubKey, address) && IsMine(*pwalletMain, address) && setAddress.count(address))
                if (wtx.GetDepthInMainChain() >= nMinDepth)
                    nAmount += txout.nValue;
        }
    }

    return static_cast<double>(nAmount) / static_cast<double>(COIN);
}


int64 GetAccountBalance(CWalletDB& walletdb, const string& strAccount, int nMinDepth)
{
    int64 nBalance = 0;

    // Tally wallet transactions
    for (const auto& entry : pwalletMain->mapWallet)
    {
        const CWalletTx& wtx = entry.second;
        if (!wtx.IsFinal())
            continue;

        int64 nGenerated, nReceived, nSent, nFee;
        wtx.GetAccountAmounts(strAccount, nGenerated, nReceived, nSent, nFee);

        if (nReceived != 0 && wtx.GetDepthInMainChain() >= nMinDepth)
            nBalance += nReceived;
        nBalance += nGenerated - nSent - nFee;
    }

    // Tally internal accounting entries
    nBalance += walletdb.GetAccountCreditDebit(strAccount);

    return nBalance;
}

int64 GetAccountBalance(const string& strAccount, int nMinDepth)
{
    CWalletDB walletdb(pwalletMain->strWalletFile);
    return GetAccountBalance(walletdb, strAccount, nMinDepth);
}


Value getbalance(const Array& params, bool fHelp)
{
    if (fHelp || params.size() > 2)
        throw runtime_error(
            "getbalance [account] [minconf=1]\n"
            "If [account] is not specified, returns the server's total available balance.\n"
            "If [account] is specified, returns the balance in the account.");

    if (params.size() == 0)
        return  ValueFromAmount(pwalletMain->GetBalance());

    int nMinDepth = 1;
    if (params.size() > 1)
        nMinDepth = params[1].get_int();

    if (params[0].get_str() == "*") {
        // Calculate total balance a different way from GetBalance()
        // (GetBalance() sums up all unspent TxOuts)
        // getbalance and getbalance '*' should always return the same number.
        int64 nBalance = 0;
        for (const auto& item : pwalletMain->mapWallet)
        {
            const CWalletTx& wtx = item.second;
            if (!wtx.IsFinal())
                continue;

            int64 allGeneratedImmature, allGeneratedMature, allFee;
            allGeneratedImmature = allGeneratedMature = allFee = 0;
            string strSentAccount;
            list<pair<CTxDestination, int64> > listReceived;
            list<pair<CTxDestination, int64> > listSent;
            wtx.GetAmounts(allGeneratedImmature, allGeneratedMature, listReceived, listSent, allFee, strSentAccount);
            if (wtx.GetDepthInMainChain() >= nMinDepth)
            {
                for (const std::pair<CTxDestination,int64>& r : listReceived)
                    nBalance += r.second;
            }
            for (const std::pair<CTxDestination,int64>& r : listSent)
                nBalance -= r.second;
            nBalance -= allFee;
            nBalance += allGeneratedMature;
        }
        return  ValueFromAmount(nBalance);
    }

    string strAccount = AccountFromValue(params[0]);

    int64 nBalance = GetAccountBalance(strAccount, nMinDepth);

    return ValueFromAmount(nBalance);
}


Value movecmd(const Array& params, bool fHelp)
{
    if (fHelp || params.size() < 3 || params.size() > 5)
        throw runtime_error(
            "move <fromaccount> <toaccount> <amount> [minconf=1] [comment]\n"
            "Move from one account in your wallet to another.");

    string strFrom = AccountFromValue(params[0]);
    string strTo = AccountFromValue(params[1]);
    int64 nAmount = AmountFromValue(params[2]);
    if (params.size() > 3)
        // unused parameter, used to be nMinDepth, keep type-checking it though
        (void)params[3].get_int();
    string strComment;
    if (params.size() > 4)
        strComment = params[4].get_str();

    CWalletDB walletdb(pwalletMain->strWalletFile);
    if (!walletdb.TxnBegin())
        throw JSONRPCError(-20, "database error");

    int64 nNow = GetAdjustedTime();

    // Debit
    CAccountingEntry debit;
    debit.strAccount = strFrom;
    debit.nCreditDebit = -nAmount;
    debit.nTime = nNow;
    debit.strOtherAccount = strTo;
    debit.strComment = strComment;
    walletdb.WriteAccountingEntry(debit);

    // Credit
    CAccountingEntry credit;
    credit.strAccount = strTo;
    credit.nCreditDebit = nAmount;
    credit.nTime = nNow;
    credit.strOtherAccount = strFrom;
    credit.strComment = strComment;
    walletdb.WriteAccountingEntry(credit);

    if (!walletdb.TxnCommit())
        throw JSONRPCError(-20, "database error");

    return true;
}


Value sendfrom(const Array& params, bool fHelp)
{
    if (fHelp || params.size() < 3 || params.size() > 6)
        throw runtime_error(
            "sendfrom <fromaccount> <tocorgicoinaddress> <amount> [minconf=1] [comment] [comment-to]\n"
            "<amount> is a real and is rounded to the nearest 0.00000001"
            + HelpRequiringPassphrase());

    string strAccount = AccountFromValue(params[0]);
    CBitcoinAddress address(params[1].get_str());
    if (!address.IsValid())
        throw JSONRPCError(-5, "Invalid CorgiCoin address");
    int64 nAmount = AmountFromValue(params[2]);
    int nMinDepth = 1;
    if (params.size() > 3)
        nMinDepth = params[3].get_int();

    CWalletTx wtx;
    wtx.strFromAccount = strAccount;
    if (params.size() > 4 && params[4].type() != null_type && !params[4].get_str().empty())
        wtx.mapValue["comment"] = params[4].get_str();
    if (params.size() > 5 && params[5].type() != null_type && !params[5].get_str().empty())
        wtx.mapValue["to"]      = params[5].get_str();

    EnsureWalletIsUnlocked();

    // Check funds
    int64 nBalance = GetAccountBalance(strAccount, nMinDepth);
    if (nAmount > nBalance)
        throw JSONRPCError(-6, "Account has insufficient funds");

    // Send
    string strError = pwalletMain->SendMoneyToDestination(address.Get(), nAmount, wtx);
    if (strError != "")
        throw JSONRPCError(-4, strError);

    return wtx.GetHash().GetHex();
}


Value sendmany(const Array& params, bool fHelp)
{
    if (fHelp || params.size() < 2 || params.size() > 4)
        throw runtime_error(
            "sendmany <fromaccount> {address:amount,...} [minconf=1] [comment]\n"
            "amounts are double-precision floating point numbers"
            + HelpRequiringPassphrase());

    string strAccount = AccountFromValue(params[0]);
    Object sendTo = params[1].get_obj();
    int nMinDepth = 1;
    if (params.size() > 2)
        nMinDepth = params[2].get_int();

    CWalletTx wtx;
    wtx.strFromAccount = strAccount;
    if (params.size() > 3 && params[3].type() != null_type && !params[3].get_str().empty())
        wtx.mapValue["comment"] = params[3].get_str();

    set<CBitcoinAddress> setAddress;
    vector<pair<CScript, int64> > vecSend;

    int64 totalAmount = 0;
    for (const Pair& s : sendTo)
    {
        CBitcoinAddress address(s.name_);
        if (!address.IsValid())
            throw JSONRPCError(-5, string("Invalid CorgiCoin address:")+s.name_);

        if (setAddress.count(address))
            throw JSONRPCError(-8, string("Invalid parameter, duplicated address: ")+s.name_);
        setAddress.insert(address);

        CScript scriptPubKey;
        scriptPubKey.SetDestination(address.Get());
        int64 nAmount = AmountFromValue(s.value_);
        totalAmount += nAmount;
        if (!MoneyRange(totalAmount))
            throw JSONRPCError(-3, "Invalid amount: the total is more than there can be");

        vecSend.emplace_back(scriptPubKey, nAmount);
    }

    EnsureWalletIsUnlocked();

    // Check funds
    int64 nBalance = GetAccountBalance(strAccount, nMinDepth);
    if (totalAmount > nBalance)
        throw JSONRPCError(-6, "Account has insufficient funds");

    // Send
    CReserveKey keyChange(pwalletMain.get());
    int64 nFeeRequired = 0;
    bool fCreated = pwalletMain->CreateTransaction(vecSend, wtx, keyChange, nFeeRequired);
    if (!fCreated)
    {
        if (totalAmount + nFeeRequired > pwalletMain->GetBalance())
            throw JSONRPCError(-6, "Insufficient funds");
        throw JSONRPCError(-4, "Transaction creation failed");
    }
    if (!pwalletMain->CommitTransaction(wtx, keyChange))
        throw JSONRPCError(-4, "Transaction commit failed");

    return wtx.GetHash().GetHex();
}

Value addmultisigaddress(const Array& params, bool fHelp)
{
    if (fHelp || params.size() < 2 || params.size() > 3)
    {
        string msg = "addmultisigaddress <nrequired> <'[\"key\",\"key\"]'> [account]\n"
            "Add a nrequired-to-sign multisignature address to the wallet\"\n"
            "each key is a CorgiCoin address or hex-encoded public key\n"
            "If [account] is specified, assign address to [account].";
        throw runtime_error(msg);
    }

    int nRequired = params[0].get_int();
    const Array& keys = params[1].get_array();
    string strAccount;
    if (params.size() > 2)
        strAccount = AccountFromValue(params[2]);

    // Gather public keys
    if (nRequired < 1)
        throw runtime_error("a multisignature address must require at least one key to redeem");
    if (static_cast<int>(keys.size()) < nRequired)
        throw runtime_error(
            strprintf("not enough keys supplied "
                      "(got %d keys, but need at least %d to redeem)", keys.size(), nRequired));
    // OP_CHECKMULTISIG counts keys with OP_1..OP_16 (EncodeOP_N asserts above 16)
    if (keys.size() > 16)
        throw runtime_error(
            strprintf("a multisignature address can involve at most 16 keys (got %d)", keys.size()));
    std::vector<CKey> pubkeys;
    pubkeys.resize(keys.size());
    for (unsigned int i = 0; i < keys.size(); i++)
    {
        const std::string& ks = keys[i].get_str();

        // Case 1:Testecoin address and we have full public key:
        CBitcoinAddress address(ks);
        if (address.IsValid())
        {
            CKeyID keyID;
            if (!address.GetKeyID(keyID))
                throw runtime_error(
                    strprintf("%s does not refer to a key",ks.c_str()));
            CPubKey vchPubKey;
            if (!pwalletMain->GetPubKey(keyID, vchPubKey))
                throw runtime_error(
                    strprintf("no full public key for address %s",ks.c_str()));
            if (!vchPubKey.IsValid() || !pubkeys[i].SetPubKey(vchPubKey))
                throw runtime_error(" Invalid public key: "+ks);
        }

        // Case 2: hex public key
        else if (IsHex(ks))
        {
            CPubKey vchPubKey(ParseHex(ks));
            if (!vchPubKey.IsValid() || !pubkeys[i].SetPubKey(vchPubKey))
                throw runtime_error(" Invalid public key: "+ks);
        }
        else
        {
            throw runtime_error(" Invalid public key: "+ks);
        }
    }

    // Construct using pay-to-script-hash:
    CScript inner;
    inner.SetMultisig(nRequired, pubkeys);
    // The spender must push the redeem script in its scriptSig, and a push over 520 bytes fails script evaluation
    // (EvalScript), so funds sent to a larger script can never be spent: 15 compressed keys fit, 16 do not.
    static const size_t MAX_REDEEMSCRIPT_SIZE = 520;
    if (inner.size() > MAX_REDEEMSCRIPT_SIZE)
        throw runtime_error(
            strprintf("redeemScript exceeds size limit: %d > %d (use fewer or compressed keys)",
                      (int)inner.size(), (int)MAX_REDEEMSCRIPT_SIZE));
    CScriptID innerID = inner.GetID();
    pwalletMain->AddCScript(inner);

    pwalletMain->SetAddressBookName(innerID, strAccount);
    return CBitcoinAddress(innerID).ToString();
}


struct tallyitem
{
    int64 nAmount;
    int nConf;
    tallyitem()
    {
        nAmount = 0;
        nConf = std::numeric_limits<int>::max();
    }
};

Value ListReceived(const Array& params, bool fByAccounts)
{
    // Minimum confirmations
    int nMinDepth = 1;
    if (params.size() > 0)
        nMinDepth = params[0].get_int();

    // Whether to include empty accounts
    bool fIncludeEmpty = false;
    if (params.size() > 1)
        fIncludeEmpty = params[1].get_bool();

    // Tally
    map<CBitcoinAddress, tallyitem> mapTally;
    for (const auto& entry : pwalletMain->mapWallet)
    {
        const CWalletTx& wtx = entry.second;

        if (wtx.IsCoinBase() || !wtx.IsFinal())
            continue;

        int nDepth = wtx.GetDepthInMainChain();
        if (nDepth < nMinDepth)
            continue;

        for (const CTxOut& txout : wtx.vout)
        {
            CTxDestination address;
            if (!ExtractDestination(txout.scriptPubKey, address) || !IsMine(*pwalletMain, address))
                continue;

            tallyitem& item = mapTally[address];
            item.nAmount += txout.nValue;
            item.nConf = min(item.nConf, nDepth);
        }
    }

    // Reply
    Array ret;
    map<string, tallyitem> mapAccountTally;
    for (const auto& item : pwalletMain->mapAddressBook)
    {
        const CBitcoinAddress& address = item.first;
        const string& strAccount = item.second;
        auto it = mapTally.find(address);
        if (it == mapTally.end() && !fIncludeEmpty)
            continue;

        int64 nAmount = 0;
        int nConf = std::numeric_limits<int>::max();
        if (it != mapTally.end())
        {
            nAmount = (*it).second.nAmount;
            nConf = (*it).second.nConf;
        }

        if (fByAccounts)
        {
            tallyitem& item = mapAccountTally[strAccount];
            item.nAmount += nAmount;
            item.nConf = min(item.nConf, nConf);
        }
        else
        {
            Object obj;
            obj.emplace_back("address",       address.ToString());
            obj.emplace_back("account",       strAccount);
            obj.emplace_back("amount",        ValueFromAmount(nAmount));
            obj.emplace_back("confirmations", (nConf == std::numeric_limits<int>::max() ? 0 : nConf));
            ret.push_back(obj);
        }
    }

    if (fByAccounts)
    {
        for (const auto& item : mapAccountTally)
        {
            int64 nAmount = item.second.nAmount;
            int nConf = item.second.nConf;
            Object obj;
            obj.emplace_back("account",       item.first);
            obj.emplace_back("amount",        ValueFromAmount(nAmount));
            obj.emplace_back("confirmations", (nConf == std::numeric_limits<int>::max() ? 0 : nConf));
            ret.push_back(obj);
        }
    }

    return ret;
}

Value listreceivedbyaddress(const Array& params, bool fHelp)
{
    if (fHelp || params.size() > 2)
        throw runtime_error(
            "listreceivedbyaddress [minconf=1] [includeempty=false]\n"
            "[minconf] is the minimum number of confirmations before payments are included.\n"
            "[includeempty] whether to include addresses that haven't received any payments.\n"
            "Returns an array of objects containing:\n"
            "  \"address\" : receiving address\n"
            "  \"account\" : the account of the receiving address\n"
            "  \"amount\" : total amount received by the address\n"
            "  \"confirmations\" : number of confirmations of the most recent transaction included");

    return ListReceived(params, false);
}

Value listreceivedbyaccount(const Array& params, bool fHelp)
{
    if (fHelp || params.size() > 2)
        throw runtime_error(
            "listreceivedbyaccount [minconf=1] [includeempty=false]\n"
            "[minconf] is the minimum number of confirmations before payments are included.\n"
            "[includeempty] whether to include accounts that haven't received any payments.\n"
            "Returns an array of objects containing:\n"
            "  \"account\" : the account of the receiving addresses\n"
            "  \"amount\" : total amount received by addresses with this account\n"
            "  \"confirmations\" : number of confirmations of the most recent transaction included");

    return ListReceived(params, true);
}

void ListTransactions(const CWalletTx& wtx, const string& strAccount, int nMinDepth, bool fLong, Array& ret)
{
    int64 nGeneratedImmature, nGeneratedMature, nFee;
    string strSentAccount;
    list<pair<CTxDestination, int64> > listReceived;
    list<pair<CTxDestination, int64> > listSent;

    wtx.GetAmounts(nGeneratedImmature, nGeneratedMature, listReceived, listSent, nFee, strSentAccount);

    bool fAllAccounts = (strAccount == string("*"));

    // Generated blocks assigned to account ""
    if ((nGeneratedMature+nGeneratedImmature) != 0 && (fAllAccounts || strAccount == ""))
    {
        Object entry;
        entry.emplace_back("account", string(""));
        if (nGeneratedImmature)
        {
            entry.emplace_back("category", wtx.GetDepthInMainChain() ? "immature" : "orphan");
            entry.emplace_back("amount", ValueFromAmount(nGeneratedImmature));
        }
        else
        {
            entry.emplace_back("category", "generate");
            entry.emplace_back("amount", ValueFromAmount(nGeneratedMature));
        }
        if (fLong)
            WalletTxToJSON(wtx, entry);
        ret.push_back(entry);
    }

    // Sent
    if ((!listSent.empty() || nFee != 0) && (fAllAccounts || strAccount == strSentAccount))
    {
        for (const std::pair<CTxDestination, int64>& s : listSent)
        {
            Object entry;
            entry.emplace_back("account", strSentAccount);
            entry.emplace_back("address", CBitcoinAddress(s.first).ToString());
            entry.emplace_back("category", "send");
            entry.emplace_back("amount", ValueFromAmount(-s.second));
            entry.emplace_back("fee", ValueFromAmount(-nFee));
            if (fLong)
                WalletTxToJSON(wtx, entry);
            ret.push_back(entry);
        }
    }

    // Received
    if (listReceived.size() > 0 && wtx.GetDepthInMainChain() >= nMinDepth)
    {
        for (const std::pair<CTxDestination, int64>& r : listReceived)
        {
            string account;
            if (pwalletMain->mapAddressBook.count(r.first))
                account = pwalletMain->mapAddressBook[r.first];
            if (fAllAccounts || (account == strAccount))
            {
                Object entry;
                entry.emplace_back("account", account);
                entry.emplace_back("address", CBitcoinAddress(r.first).ToString());
                entry.emplace_back("category", "receive");
                entry.emplace_back("amount", ValueFromAmount(r.second));
                if (fLong)
                    WalletTxToJSON(wtx, entry);
                ret.push_back(entry);
            }
        }
    }
}

void AcentryToJSON(const CAccountingEntry& acentry, const string& strAccount, Array& ret)
{
    bool fAllAccounts = (strAccount == string("*"));

    if (fAllAccounts || acentry.strAccount == strAccount)
    {
        Object entry;
        entry.emplace_back("account", acentry.strAccount);
        entry.emplace_back("category", "move");
        entry.emplace_back("time", (int64_t)acentry.nTime);
        entry.emplace_back("amount", ValueFromAmount(acentry.nCreditDebit));
        entry.emplace_back("otheraccount", acentry.strOtherAccount);
        entry.emplace_back("comment", acentry.strComment);
        ret.push_back(entry);
    }
}

Value listtransactions(const Array& params, bool fHelp)
{
    if (fHelp || params.size() > 3)
        throw runtime_error(
            "listtransactions [account] [count=10] [from=0]\n"
            "Returns up to [count] most recent transactions skipping the first [from] transactions for account [account].");

    string strAccount = "*";
    if (params.size() > 0)
        strAccount = params[0].get_str();
    int nCount = 10;
    if (params.size() > 1)
        nCount = params[1].get_int();
    int nFrom = 0;
    if (params.size() > 2)
        nFrom = params[2].get_int();

    if (nCount < 0)
        throw JSONRPCError(-8, "Negative count");
    if (nFrom < 0)
        throw JSONRPCError(-8, "Negative from");

    Array ret;
    CWalletDB walletdb(pwalletMain->strWalletFile);

    // First: get all CWalletTx and CAccountingEntry into a sorted-by-time multimap.
    using TxPair = pair<CWalletTx*, CAccountingEntry*>;
    using TxItems = multimap<int64, TxPair >;
    TxItems txByTime;

    // Note: maintaining indices in the database of (account,time) --> txid and (account, time) --> acentry
    // would make this much faster for applications that do this a lot.
    for (auto& item : pwalletMain->mapWallet)
    {
        CWalletTx* wtx = &item.second;
        txByTime.insert({wtx->GetTxTime(), TxPair(wtx, static_cast<CAccountingEntry*>(nullptr))});
    }
    list<CAccountingEntry> acentries;
    walletdb.ListAccountCreditDebit(strAccount, acentries);
    for (CAccountingEntry& entry : acentries)
    {
        txByTime.insert({entry.nTime, TxPair(static_cast<CWalletTx*>(nullptr), &entry)});
    }

    // iterate backwards until we have nCount items to return:
    for (auto it = txByTime.rbegin(); it != txByTime.rend(); ++it)
    {
        CWalletTx *const pwtx = (*it).second.first;
        if (pwtx != 0)
            ListTransactions(*pwtx, strAccount, 0, true, ret);
        CAccountingEntry *const pacentry = (*it).second.second;
        if (pacentry != 0)
            AcentryToJSON(*pacentry, strAccount, ret);

        // count and from can each be as large as INT_MAX, so their sum is taken in 64 bits
        if (static_cast<int64_t>(ret.size()) >= static_cast<int64_t>(nCount) + nFrom) break;
    }
    // ret is newest to oldest

    if (nFrom > static_cast<int>(ret.size()))
        nFrom = ret.size();
    if (static_cast<int64_t>(nFrom) + nCount > static_cast<int64_t>(ret.size()))
        nCount = ret.size() - nFrom;
    auto first = ret.begin();
    std::advance(first, nFrom);
    auto last = ret.begin();
    std::advance(last, nFrom+nCount);

    if (last != ret.end()) ret.erase(last, ret.end());
    if (first != ret.begin()) ret.erase(ret.begin(), first);

    std::reverse(ret.begin(), ret.end()); // Return oldest to newest

    return ret;
}

Value listaccounts(const Array& params, bool fHelp)
{
    if (fHelp || params.size() > 1)
        throw runtime_error(
            "listaccounts [minconf=1]\n"
            "Returns Object that has account names as keys, account balances as values.");

    int nMinDepth = 1;
    if (params.size() > 0)
        nMinDepth = params[0].get_int();

    map<string, int64> mapAccountBalances;
    for (const auto& entry : pwalletMain->mapAddressBook) {
        if (IsMine(*pwalletMain, entry.first)) // This address belongs to me
            mapAccountBalances[entry.second] = 0;
    }

    for (const auto& entry : pwalletMain->mapWallet)
    {
        const CWalletTx& wtx = entry.second;
        int64 nGeneratedImmature, nGeneratedMature, nFee;
        string strSentAccount;
        list<pair<CTxDestination, int64> > listReceived;
        list<pair<CTxDestination, int64> > listSent;
        wtx.GetAmounts(nGeneratedImmature, nGeneratedMature, listReceived, listSent, nFee, strSentAccount);
        mapAccountBalances[strSentAccount] -= nFee;
        for (const std::pair<CTxDestination, int64>& s : listSent)
            mapAccountBalances[strSentAccount] -= s.second;
        if (wtx.GetDepthInMainChain() >= nMinDepth)
        {
            mapAccountBalances[""] += nGeneratedMature;
            for (const std::pair<CTxDestination, int64>& r : listReceived)
                if (pwalletMain->mapAddressBook.count(r.first))
                    mapAccountBalances[pwalletMain->mapAddressBook[r.first]] += r.second;
                else
                    mapAccountBalances[""] += r.second;
        }
    }

    list<CAccountingEntry> acentries;
    CWalletDB(pwalletMain->strWalletFile).ListAccountCreditDebit("*", acentries);
    for (const CAccountingEntry& entry : acentries)
        mapAccountBalances[entry.strAccount] += entry.nCreditDebit;

    Object ret;
    for (const auto& accountBalance : mapAccountBalances) {
        ret.emplace_back(accountBalance.first, ValueFromAmount(accountBalance.second));
    }
    return ret;
}

// A hash given to an RPC call is 64 hex characters. uint256::SetHex stops at the first character that is not hex and drops
// digits beyond 64 from the left, so 'xx' + a real hash read as 0, and 6 junk digits + a real hash read as the real one.
static uint256 HashFromParam(const Value& param, const char* strWhat)
{
    const std::string str = param.get_str();
    if (!IsHex(str) || str.size() != 64)
        throw JSONRPCError(-8, strprintf("%s must be 64 hex characters", strWhat));
    uint256 hash;
    hash.SetHex(str);
    return hash;
}

Value listsinceblock(const Array& params, bool fHelp)
{
    if (fHelp)
        throw runtime_error(
            "listsinceblock [blockhash] [target-confirmations]\n"
            "Get all transactions in blocks since block [blockhash], or all transactions if omitted");

    CBlockIndex *pindex = nullptr;
    int target_confirms = 1;

    if (params.size() > 0)
    {
        const uint256 blockId = HashFromParam(params[0], "blockhash");
        pindex = CBlockLocator(blockId).GetBlockIndex();
    }

    if (params.size() > 1)
    {
        target_confirms = params[1].get_int();

        if (target_confirms < 1)
            throw JSONRPCError(-8, "Invalid parameter");
    }

    int depth = pindex ? (1 + nBestHeight - pindex->nHeight) : -1;

    Array transactions;

    for (const auto& item : pwalletMain->mapWallet)
    {
        CWalletTx tx = item.second;

        if (depth == -1 || tx.GetDepthInMainChain() < depth)
            ListTransactions(tx, "*", 0, true, transactions);
    }

    uint256 lastblock;

    if (target_confirms == 1)
    {
        lastblock = hashBestChain;
    }
    else
    {
        int target_height = pindexBest->nHeight + 1 - target_confirms;

        CBlockIndex *block;
        for (block = pindexBest;
             block && block->nHeight > target_height;
             block = block->pprev)  { }

        lastblock = block ? block->GetBlockHash() : 0;
    }

    Object ret;
    ret.emplace_back("transactions", transactions);
    ret.emplace_back("lastblock", lastblock.GetHex());

    return ret;
}

Value gettransaction(const Array& params, bool fHelp)
{
    if (fHelp || params.size() != 1)
        throw runtime_error(
            "gettransaction <txid>\n"
            "Get detailed information about in-wallet transaction <txid>");

    const uint256 hash = HashFromParam(params[0], "txid");

    Object entry;
    if (!pwalletMain->mapWallet.count(hash))
        throw JSONRPCError(-5, "Invalid or non-wallet transaction id");
    const CWalletTx& wtx = pwalletMain->mapWallet[hash];

    int64 nCredit = wtx.GetCredit();
    int64 nDebit = wtx.GetDebit();
    int64 nNet = nCredit - nDebit;
    int64 nFee = (wtx.IsFromMe() ? wtx.GetValueOut() - nDebit : 0);

    entry.emplace_back("amount", ValueFromAmount(nNet - nFee));
    if (wtx.IsFromMe())
        entry.emplace_back("fee", ValueFromAmount(nFee));

    WalletTxToJSON(wtx, entry);

    // other wallet transactions that spend the same coins; "conflicted" when one of them is in the chain
    Array conflicts;
    for (const uint256& hashOther : pwalletMain->GetConflicts(wtx))
        conflicts.push_back(hashOther.GetHex());
    entry.emplace_back("walletconflicts", conflicts);
    entry.emplace_back("conflicted", pwalletMain->IsConflicted(wtx));

    Array details;
    ListTransactions(wtx, "*", 0, false, details);
    entry.emplace_back("details", details);

    return entry;
}


Value backupwallet(const Array& params, bool fHelp)
{
    if (fHelp || params.size() != 1)
        throw runtime_error(
            "backupwallet <destination>\n"
            "Safely copies the wallet file (wallet.dat, or the -wallet file) to destination, which can be a directory or a path with filename.");

    string strDest = params[0].get_str();
    // the result was ignored, so a backup that failed (no such directory, disk full) was reported as done
    if (!BackupWallet(*pwalletMain, strDest))
        throw JSONRPCError(-4, "Error: Wallet backup failed (see debug.log)");
    if (!RestrictBackupToOwner(strDest, pwalletMain->strWalletFile))
        LogPrintf("backupwallet: cannot limit the copy in %s to its owner; the folder's permissions apply\n", strDest.c_str());

    return Value::null;
}


Value keypoolrefill(const Array& params, bool fHelp)
{
    if (fHelp || params.size() > 0)
        throw runtime_error(
            "keypoolrefill\n"
            "Fills the keypool."
            + HelpRequiringPassphrase());

    EnsureWalletIsUnlocked();

    pwalletMain->TopUpKeyPool();

    if (pwalletMain->GetKeyPoolSize() < GetArg("-keypool", 100))
        throw JSONRPCError(-4, "Error refreshing keypool.");

    return Value::null;
}


void ThreadTopUpKeyPool(void* parg)
{
    WalletThreadGuard guard;
    // Make this thread recognisable as the key-topping-up thread
    RenameThread("corgicoin-key-top");

    // An exception that leaves a thread function ends the whole process, so nothing is allowed to escape
    try
    {
        pwalletMain->TopUpKeyPool();
    }
    catch (const std::exception& e)
    {
        LogPrintf("ThreadTopUpKeyPool() : %s\n", e.what());
    }
    catch (...)
    {
        LogPrintf("ThreadTopUpKeyPool() : unknown exception\n");
    }
}

void ThreadCleanWalletPassphrase(void* parg)
{
    WalletThreadGuard guard;
    // Make this thread recognisable as the wallet relocking thread
    RenameThread("corgicoin-lock-wa");

    // The unlock time is set by walletpassphrase itself, under cs_wallet; this thread only waits for it to pass
    for (;;)
    {
        int64 nToSleep;
        {
            LOCK(cs_nWalletUnlockTime);
            if (nWalletUnlockTime == 0)
                return;                 // walletlock was called
            nToSleep = nWalletUnlockTime - GetTimeMillis();
        }
        if (fShutdown)
            return;                     // the wallet is about to be freed: nothing to lock
        if (nToSleep > 0)
        {
            // in short steps, so that a shutdown is not held up for the rest of the unlock time
            Sleep(std::min<int64>(nToSleep, 250));
            continue;
        }

        // The time is up. Take cs_wallet first (the order the RPC dispatcher takes them in: Lock() waits for it too) and
        // look at the time again under it: a walletpassphrase that ran since has extended it, and must not be locked at once
        LOCK2(pwalletMain->cs_wallet, cs_nWalletUnlockTime);
        if (nWalletUnlockTime == 0 || nWalletUnlockTime > GetTimeMillis())
            continue;
        nWalletUnlockTime = 0;
        try
        {
            pwalletMain->Lock();
        }
        catch (const std::exception& e)
        {
            LogPrintf("ThreadCleanWalletPassphrase() : %s\n", e.what());
        }
        return;
    }
}

Value walletpassphrase(const Array& params, bool fHelp)
{
    if (pwalletMain->IsCrypted() && (fHelp || params.size() != 2))
        throw runtime_error(
            "walletpassphrase <passphrase> <timeout>\n"
            "Stores the wallet decryption key in memory for <timeout> seconds.\n"
            "A call on an unlocked wallet extends the time and never shortens it; walletlock locks at once.");
    if (fHelp)
        return true;
    if (!pwalletMain->IsCrypted())
        throw JSONRPCError(-15, "Error: running with an unencrypted wallet, but walletpassphrase was called.");

    // Called again on a wallet that is already unlocked, it checks the passphrase and extends the timeout (it used
    // to refuse with -17, so overlapping payout runs that each unlock the wallet failed against each other)

    // The timeout is in seconds and is multiplied by 1000 for the relock thread: a negative value would relock at
    // once and a huge one would overflow, so refuse the first and cap the second (2^30 seconds is 34 years)
    const int64 nTimeout = params[1].get_int64();
    if (nTimeout < 0)
        throw JSONRPCError(-8, "Error: the timeout cannot be negative.");
    const int64 nSleepSeconds = std::min<int64>(nTimeout, 1LL << 30);

    // Note that the walletpassphrase is stored in params[0] which is not mlock()ed
    SecureString strWalletPass;
    strWalletPass.reserve(100);
    // TODO: get rid of this .c_str() by implementing SecureString::operator=(std::string)
    // Alternately, find a way to make params[0] mlock()'d to begin with.
    strWalletPass = params[0].get_str().c_str();

    // The unlock and the new end time are set together under cs_wallet, which the relock thread takes before it looks at the
    // time: a relock that was just due cannot slip in between and lock the wallet that this call has unlocked
    bool fStartWaiter = false;
    if (strWalletPass.length() > 0)
    {
        LOCK2(pwalletMain->cs_wallet, cs_nWalletUnlockTime);
        if (!pwalletMain->Unlock(strWalletPass))
            throw JSONRPCError(-14, "Error: The wallet passphrase entered was incorrect.");
        const int64 nWakeTime = GetTimeMillis() + nSleepSeconds * 1000;
        if (nWalletUnlockTime == 0)
        {
            nWalletUnlockTime = nWakeTime;
            fStartWaiter = true;
        }
        else if (nWalletUnlockTime < nWakeTime)
            nWalletUnlockTime = nWakeTime;      // a later call only ever extends the unlock; walletlock ends it
    }
    else
        throw runtime_error(
            "walletpassphrase <passphrase> <timeout>\n"
            "Stores the wallet decryption key in memory for <timeout> seconds.");

    nWalletThreadsRunning++;
    if (!CreateThread(ThreadTopUpKeyPool, nullptr))
        nWalletThreadsRunning--;
    if (fStartWaiter)
    {
        nWalletThreadsRunning++;
        if (!CreateThread(ThreadCleanWalletPassphrase, nullptr))
        {
            // nothing would ever relock it
            nWalletThreadsRunning--;
            LOCK2(pwalletMain->cs_wallet, cs_nWalletUnlockTime);
            nWalletUnlockTime = 0;
            pwalletMain->Lock();
            throw JSONRPCError(-4, "Error: could not start the thread that relocks the wallet; the wallet was locked again");
        }
    }

    return Value::null;
}


Value walletpassphrasechange(const Array& params, bool fHelp)
{
    if (pwalletMain->IsCrypted() && (fHelp || params.size() != 2))
        throw runtime_error(
            "walletpassphrasechange <oldpassphrase> <newpassphrase>\n"
            "Changes the wallet passphrase from <oldpassphrase> to <newpassphrase>.");
    if (fHelp)
        return true;
    if (!pwalletMain->IsCrypted())
        throw JSONRPCError(-15, "Error: running with an unencrypted wallet, but walletpassphrasechange was called.");

    // TODO: get rid of these .c_str() calls by implementing SecureString::operator=(std::string)
    // Alternately, find a way to make params[0] mlock()'d to begin with.
    SecureString strOldWalletPass;
    strOldWalletPass.reserve(100);
    strOldWalletPass = params[0].get_str().c_str();

    SecureString strNewWalletPass;
    strNewWalletPass.reserve(100);
    strNewWalletPass = params[1].get_str().c_str();

    if (strOldWalletPass.length() < 1 || strNewWalletPass.length() < 1)
        throw runtime_error(
            "walletpassphrasechange <oldpassphrase> <newpassphrase>\n"
            "Changes the wallet passphrase from <oldpassphrase> to <newpassphrase>.");

    if (!pwalletMain->ChangeWalletPassphrase(strOldWalletPass, strNewWalletPass))
        throw JSONRPCError(-14, "Error: The wallet passphrase entered was incorrect.");

    AutoBackupWallet(*pwalletMain, "passphrase");
    return Value::null;
}


Value walletlock(const Array& params, bool fHelp)
{
    if (pwalletMain->IsCrypted() && (fHelp || params.size() != 0))
        throw runtime_error(
            "walletlock\n"
            "Removes the wallet encryption key from memory, locking the wallet.\n"
            "After calling this method, you will need to call walletpassphrase again\n"
            "before being able to call any methods which require the wallet to be unlocked.");
    if (fHelp)
        return true;
    if (!pwalletMain->IsCrypted())
        throw JSONRPCError(-15, "Error: running with an unencrypted wallet, but walletlock was called.");

    {
        LOCK(cs_nWalletUnlockTime);
        pwalletMain->Lock();
        nWalletUnlockTime = 0;
    }

    return Value::null;
}


Value encryptwallet(const Array& params, bool fHelp)
{
    if (!pwalletMain->IsCrypted() && (fHelp || params.size() != 1))
        throw runtime_error(
            "encryptwallet <passphrase>\n"
            "Encrypts the wallet with <passphrase>.");
    if (fHelp)
        return true;
    if (pwalletMain->IsCrypted())
        throw JSONRPCError(-15, "Error: running with an encrypted wallet, but encryptwallet was called.");

    // TODO: get rid of this .c_str() by implementing SecureString::operator=(std::string)
    // Alternately, find a way to make params[0] mlock()'d to begin with.
    SecureString strWalletPass;
    strWalletPass.reserve(100);
    strWalletPass = params[0].get_str().c_str();

    if (strWalletPass.length() < 1)
        throw runtime_error(
            "encryptwallet <passphrase>\n"
            "Encrypts the wallet with <passphrase>.");

    bool fRewritten = true;
    if (!pwalletMain->EncryptWallet(strWalletPass, &fRewritten))
        throw JSONRPCError(-16, "Error: Failed to encrypt the wallet.");

    // BDB seems to have a bad habit of writing old data into
    // slack space in .dat files; that is bad if the old data is
    // unencrypted private keys.  So the file is rewritten, and a -walletbackupdir copy is made only when that worked: a
    // copy of a file that was not rewritten could carry the old unencrypted keys in its free space.
    if (fRewritten)
        AutoBackupWallet(*pwalletMain, "encrypted");
    else
        LogPrintf("encryptwallet: no -walletbackupdir copy, the wallet file could not be rewritten\n");
    StartShutdown();
    if (!fRewritten)
        return "wallet encrypted; CorgiCoin server stopping, restart to run with encrypted wallet. WARNING: the wallet file could not be "
               "rewritten after encryption (see debug.log), so it may still hold your old unencrypted keys in free space, and so may "
               "any copy of wallet.dat made before. After restarting, send your coins to a new address, and destroy the old copies.";
    return "wallet encrypted; CorgiCoin server stopping, restart to run with encrypted wallet";
}

class DescribeAddressVisitor
{
public:
    Object operator()(const CNoDestination &dest) const { return Object(); }

    Object operator()(const CKeyID &keyID) const {
        Object obj;
        CPubKey vchPubKey;
        pwalletMain->GetPubKey(keyID, vchPubKey);
        obj.emplace_back("isscript", false);
        obj.emplace_back("pubkey", HexStr(vchPubKey.Raw()));
        obj.emplace_back("iscompressed", vchPubKey.IsCompressed());
        return obj;
    }

    Object operator()(const CScriptID &scriptID) const {
        Object obj;
        obj.emplace_back("isscript", true);
        CScript subscript;
        pwalletMain->GetCScript(scriptID, subscript);
        std::vector<CTxDestination> addresses;
        txnouttype whichType;
        int nRequired;
        ExtractDestinations(subscript, whichType, addresses, nRequired);
        obj.emplace_back("script", GetTxnOutputType(whichType));
        Array a;
        for (const CTxDestination& addr : addresses)
            a.push_back(CBitcoinAddress(addr).ToString());
        obj.emplace_back("addresses", a);
        if (whichType == TX_MULTISIG)
            obj.emplace_back("sigsrequired", nRequired);
        return obj;
    }
};

Value validateaddress(const Array& params, bool fHelp)
{
    if (fHelp || params.size() != 1)
        throw runtime_error(
            "validateaddress <corgicoinaddress>\n"
            "Return information about <corgicoinaddress>.");

    CBitcoinAddress address(params[0].get_str());
    bool isValid = address.IsValid();

    Object ret;
    ret.emplace_back("isvalid", isValid);
    if (isValid)
    {
        CTxDestination dest = address.Get();
        string currentAddress = address.ToString();
        ret.emplace_back("address", currentAddress);
        ret.emplace_back("bech32", address.ToBech32());
        bool fMine = IsMine(*pwalletMain, dest);
        ret.emplace_back("ismine", fMine);
        {
            CScript scriptWatch;
            scriptWatch.SetDestination(dest);
            ret.emplace_back("iswatchonly", !fMine && pwalletMain->setWatchOnly.count(scriptWatch) != 0);
        }
        if (fMine) {
            Object detail = std::visit(DescribeAddressVisitor(), dest);
            ret.insert(ret.end(), detail.begin(), detail.end());
            // when the key was made and, for an HD key, where it sits (not known for keys from before this was recorded)
            if (const CKeyID* pkeyid = std::get_if<CKeyID>(&dest))
            {
                auto itMeta = pwalletMain->mapKeyMetadata.find(*pkeyid);
                if (itMeta != pwalletMain->mapKeyMetadata.end())
                {
                    if (itMeta->second.nCreateTime > 0)
                        ret.emplace_back("timestamp", (int64_t)itMeta->second.nCreateTime);
                    if (!itMeta->second.strHDKeypath.empty())
                        ret.emplace_back("hdkeypath", itMeta->second.strHDKeypath);
                }
            }
        }
        if (pwalletMain->mapAddressBook.count(dest))
            ret.emplace_back("account", pwalletMain->mapAddressBook[dest]);
    }
    return ret;
}

// Entries kept for the work handed out by getwork and getworkex: one for every call until the tip moves, so they are bounded
static const size_t MAX_WORK_ENTRIES = 100000;

Value getworkex(const Array& params, bool fHelp)
{
	LogPrintf(">>> In getworkex ....\n");

    if (fHelp || params.size() > 2)
        throw runtime_error(
            "getworkex [data, coinbase]\n"
            "If [data, coinbase] is not specified, returns extended work data.\n"
        );

    // regtest mines without peers, like generate, createauxblock and getblocktemplate
    if (vNodes.empty() && !fRegTest)
        throw JSONRPCError(-9, "CorgiCoin is not connected!!!");

    if (IsInitialBlockDownload() && !fRegTest)
        throw JSONRPCError(-10, "CorgiCoin is downloading blocks...");

    using mapNewBlock_t = map<uint256, pair<CBlock*, CScript> >;
    static mapNewBlock_t mapNewBlock;
    static vector<CBlock*> vNewBlock;
    static CReserveKey reservekey(pwalletMain.get());

    if (params.size() == 0)
    {
        // Update block
        static unsigned int nTransactionsUpdatedLast;
        static CBlockIndex* pindexPrev;
        static int64 nStart;
        static CBlock* pblock;
        if (pindexPrev != pindexBest ||
            (nTransactionsUpdated != nTransactionsUpdatedLast && GetTime() - nStart > 60))
        {
            // Create the new block first: when that fails the statics below still describe the old block, which is still there.
            // (They used to be moved on and the old blocks deleted before this, so a failure left a dangling pointer for the next call.)
            CBlock* pnew = CreateNewBlock(reservekey);
            if (!pnew)
                throw JSONRPCError(-7, "Out of memory");
            if (pindexPrev != pindexBest)
            {
                // Deallocate old blocks since they're obsolete now
                mapNewBlock.clear();
                for (CBlock* pold : vNewBlock)
                    delete pold;
                vNewBlock.clear();
            }
            nTransactionsUpdatedLast = nTransactionsUpdated;
            pindexPrev = pindexBest;
            nStart = GetTime();
            pblock = pnew;
            vNewBlock.push_back(pblock);
        }

        // Update nTime
        pblock->nTime = max(pindexPrev->GetMedianTimePast()+1, GetAdjustedTime());
        pblock->nNonce = 0;

        // Update nExtraNonce
        static unsigned int nExtraNonce = 0;
        IncrementExtraNonce(pblock, pindexPrev, nExtraNonce);

        // Save
        if (mapNewBlock.size() >= MAX_WORK_ENTRIES)
            mapNewBlock.clear();            // work given out so long ago is stale anyway; the blocks themselves are kept in vNewBlock
        mapNewBlock[pblock->hashMerkleRoot] = {pblock, pblock->vtx[0].vin[0].scriptSig};

        // Prebuild hash buffers
        char pmidstate[32];
        char pdata[128];
        char phash1[64];
        FormatHashBuffers(pblock, pmidstate, pdata, phash1);

        uint256 hashTarget = CBigNum().SetCompact(pblock->nBits).getuint256();

        CTransaction coinbaseTx = pblock->vtx[0];
        std::vector<uint256> merkle = pblock->GetMerkleBranch(0);

        Object result;
        result.emplace_back("data",     HexStr(BEGIN(pdata), END(pdata)));
        result.emplace_back("target",   HexStr(BEGIN(hashTarget), END(hashTarget)));

        CDataStream ssTx(SER_NETWORK, PROTOCOL_VERSION);
        ssTx << coinbaseTx;
        result.emplace_back("coinbase", HexStr(ssTx.begin(), ssTx.end()));

        Array merkle_arr;
        LogPrintf("DEBUG: merkle size %i\n", (int)merkle.size());

        for (uint256 merkleh : merkle) {
            LogPrintf("%s\n", merkleh.ToString().c_str());
            merkle_arr.push_back(HexStr(BEGIN(merkleh), END(merkleh)));
        }

        result.emplace_back("merkle", merkle_arr);


        return result;
    }
    else
    {
        // Parse parameters. An empty coinbase is allowed: it means the stored one (IsHex("") is false)
        if (!IsHex(params[0].get_str()) || (params.size() == 2 && !params[1].get_str().empty() && !IsHex(params[1].get_str())))
            throw JSONRPCError(-8, "Invalid parameter: hex strings expected");
        vector<unsigned char> vchData = ParseHex(params[0].get_str());
        vector<unsigned char> coinbase;

        if(params.size() == 2)
            coinbase = ParseHex(params[1].get_str());

        if (vchData.size() != 128)
            throw JSONRPCError(-8, "Invalid parameter");

        CBlock* pdata = reinterpret_cast<CBlock*>(&vchData[0]);

        // Byte reverse
        for (int i = 0; i < 128/4; i++)
            reinterpret_cast<unsigned int*>(pdata)[i] = ByteReverse(reinterpret_cast<unsigned int*>(pdata)[i]);

        // Get saved block
        if (!mapNewBlock.count(pdata->hashMerkleRoot))
            return false;
        CBlock* pstored = mapNewBlock[pdata->hashMerkleRoot].first;

        // The submission is tried on a copy: a stored template is shared by every caller of getworkex until the tip moves, and what one
        // caller sends must not change it (a coinbase with no inputs here used to be written into it, and the next getworkex wrote through
        // its empty input list).
        CBlock block = *pstored;
        block.nTime = pdata->nTime;
        block.nNonce = pdata->nNonce;

        if(coinbase.size() == 0)
            block.vtx[0].vin[0].scriptSig = mapNewBlock[pdata->hashMerkleRoot].second;
        else
        {
            // Deserialize the coinbase transaction from the submitted data: it must be one (a single null input) and pay something
            CTransaction txCoinbase;
            try
            {
                CDataStream ssCoinbase(coinbase, SER_NETWORK, PROTOCOL_VERSION);
                ssCoinbase >> txCoinbase;
            }
            catch (const std::exception&)
            {
                throw JSONRPCError(-22, "coinbase decode failed");
            }
            if (!txCoinbase.IsCoinBase() || txCoinbase.vout.empty())
                throw JSONRPCError(-8, "Invalid parameter: coinbase is not a coinbase transaction with an output");
            block.vtx[0] = txCoinbase;
        }

        block.hashMerkleRoot = block.BuildMerkleTree();

        return CheckWork(&block, *pwalletMain, reservekey);
    }
}

Value getwork(const Array& params, bool fHelp)
{
    if (fHelp || params.size() > 1)
        throw runtime_error(
            "getwork [data]\n"
            "If [data] is not specified, returns formatted hash data to work on:\n"
            "  \"midstate\" : precomputed hash state after hashing the first half of the data (DEPRECATED)\n" // deprecated
            "  \"data\" : block data\n"
            "  \"hash1\" : formatted hash buffer for second hash (DEPRECATED)\n" // deprecated
            "  \"target\" : little endian hash target\n"
            "If [data] is specified, tries to solve the block and returns true if it was successful.");

    // regtest mines without peers, like generate, createauxblock and getblocktemplate
    if (vNodes.empty() && !fRegTest)
        throw JSONRPCError(-9, "CorgiCoin is not connected!");

    if (IsInitialBlockDownload() && !fRegTest)
        throw JSONRPCError(-10, "CorgiCoin is downloading blocks...");

    using mapNewBlock_t = map<uint256, pair<CBlock*, CScript> >;
    static CCriticalSection cs_getwork;
    static mapNewBlock_t mapNewBlock;
    static vector<CBlock*> vNewBlock;
    static CReserveKey reservekey(pwalletMain.get());

    LOCK(cs_getwork);

    if (params.size() == 0)
    {
        // Update block
        static unsigned int nTransactionsUpdatedLast;
        static CBlockIndex* pindexPrev;
        static int64 nStart;
        static CBlock* pblock;
        if (pindexPrev != pindexBest ||
            (nTransactionsUpdated != nTransactionsUpdatedLast && GetTime() - nStart > 60))
        {
            // Create the new block first: when that fails the statics below still describe the old block, which is still there.
            // (They used to be moved on and the old blocks deleted before this, so a failure left a dangling pointer for the next call.)
            CBlock* pnew = CreateNewBlock(reservekey);
            if (!pnew)
                throw JSONRPCError(-7, "Out of memory");
            if (pindexPrev != pindexBest)
            {
                // Deallocate old blocks since they're obsolete now
                mapNewBlock.clear();
                for (CBlock* pold : vNewBlock)
                    delete pold;
                vNewBlock.clear();
            }
            nTransactionsUpdatedLast = nTransactionsUpdated;
            pindexPrev = pindexBest;
            nStart = GetTime();
            pblock = pnew;
            vNewBlock.push_back(pblock);
        }

        // Update nTime
        pblock->UpdateTime(pindexPrev);
        pblock->nNonce = 0;

        // Update nExtraNonce
        static unsigned int nExtraNonce = 0;
        IncrementExtraNonce(pblock, pindexPrev, nExtraNonce);

        // Save
        if (mapNewBlock.size() >= MAX_WORK_ENTRIES)
            mapNewBlock.clear();            // work given out so long ago is stale anyway; the blocks themselves are kept in vNewBlock
        mapNewBlock[pblock->hashMerkleRoot] = {pblock, pblock->vtx[0].vin[0].scriptSig};

        // Prebuild hash buffers
        char pmidstate[32];
        char pdata[128];
        char phash1[64];
        FormatHashBuffers(pblock, pmidstate, pdata, phash1);

        uint256 hashTarget = CBigNum().SetCompact(pblock->nBits).getuint256();

        Object result;
        result.emplace_back("midstate", HexStr(BEGIN(pmidstate), END(pmidstate))); // deprecated
        result.emplace_back("data",     HexStr(BEGIN(pdata), END(pdata)));
        result.emplace_back("hash1",    HexStr(BEGIN(phash1), END(phash1))); // deprecated
        result.emplace_back("target",   HexStr(BEGIN(hashTarget), END(hashTarget)));
        result.emplace_back("algorithm", "scrypt:1024,1,1");  // CorgiCoin: specify that we should use the scrypt algorithm
        return result;
    }
    else
    {
        // Parse parameters
        if (!IsHex(params[0].get_str()))
            throw JSONRPCError(-8, "Invalid parameter: a hex string expected");
        vector<unsigned char> vchData = ParseHex(params[0].get_str());
        if (vchData.size() != 128)
            throw JSONRPCError(-8, "Invalid parameter");
        CBlock* pdata = reinterpret_cast<CBlock*>(&vchData[0]);

        // Byte reverse
        for (int i = 0; i < 128/4; i++)
            reinterpret_cast<unsigned int*>(pdata)[i] = ByteReverse(reinterpret_cast<unsigned int*>(pdata)[i]);

        // Get saved block
        if (!mapNewBlock.count(pdata->hashMerkleRoot))
            return false;
        CBlock* pblock = mapNewBlock[pdata->hashMerkleRoot].first;

        pblock->nTime = pdata->nTime;
        pblock->nNonce = pdata->nNonce;
        pblock->vtx[0].vin[0].scriptSig = mapNewBlock[pdata->hashMerkleRoot].second;
        pblock->hashMerkleRoot = pblock->BuildMerkleTree();

        return CheckWork(pblock, *pwalletMain, reservekey);
    }
}


// Why ProcessBlock refused a block, in BIP 22's words. It only says yes or no, so the common faults are looked for again;
// anything else is "rejected".
static std::string BlockRejectReason(CBlock& block)
{
    if (!CheckAuxProofOfWork(block, block.nBits))
        return "high-hash";
    if (block.vtx.empty() || !block.vtx[0].IsCoinBase())
        return "bad-cb-missing";
    if (block.hashMerkleRoot != block.BuildMerkleTree())
        return "bad-txnmrklroot";
    auto mi = mapBlockIndex.find(block.hashPrevBlock);
    if (mi != mapBlockIndex.end())
    {
        const CBlockIndex* pindexPrev = mi->second;
        if (block.nBits != GetNextWorkRequiredForHeader(pindexPrev, &block))
            return "bad-diffbits";
        if (block.GetBlockTime() <= pindexPrev->GetMedianTimePast())
            return "time-too-old";
    }
    if (block.GetBlockTime() > GetAdjustedTime() + 2 * 60 * 60)
        return "time-too-new";
    return "rejected";
}

Value getblocktemplate(const Array& params, bool fHelp)
{
    if (fHelp || params.size() > 1)
        throw runtime_error(
            "getblocktemplate [params]\n"
            "[params] is optional: with none, the template is returned.\n"
            "If [params] does not contain a \"data\" key, returns data needed to construct a block to work on:\n"
            "  \"version\" : block version\n"
            "  \"previousblockhash\" : hash of current highest block\n"
            "  \"transactions\" : contents of non-coinbase transactions that should be included in the next block\n"
            "  \"coinbaseaux\" : data that should be included in coinbase\n"
            "  \"coinbasevalue\" : maximum allowable input to coinbase transaction, including the generation award and transaction fees\n"
            "  \"target\" : hash target\n"
            "  \"mintime\" : minimum timestamp appropriate for next block\n"
            "  \"curtime\" : current timestamp\n"
            "  \"mutable\" : list of ways the block template may be changed\n"
            "  \"noncerange\" : range of valid nonces\n"
            "  \"sigoplimit\" : limit of sigops in blocks\n"
            "  \"sizelimit\" : limit of block size\n"
            "  \"bits\" : compressed target of next block\n"
            "  \"height\" : height of the next block\n"
            "If [params] does contain a \"data\" key, tries to solve the block and returns null if it was successful (and why not otherwise)\n"
            "Long poll (BIP 22): with {\"longpollid\": <the one of the last template>} the call returns once there is a new best block,\n"
            "or after a minute when the memory pool has changed, or after ten minutes.\n"
            "See https://en.bitcoin.it/wiki/BIP_0022 for full specification.");

    Object oparam;
    if (params.size() == 1)
    {
        if (params[0].type() != obj_type)
            throw JSONRPCError(-8, "getblocktemplate takes an object (or nothing)");
        oparam = params[0].get_obj();
    }
    std::string strMode;
    {
        const Value& modeval = find_value(oparam, "mode");
        if (modeval.type() == str_type)
            strMode = modeval.get_str();
        else
        if (find_value(oparam, "data").type() == null_type)
            strMode = "template";
        else
            strMode = "submit";
    }

    if (strMode == "template")
    {
        // Regtest mines without peers, like generate and createauxblock
        if (vNodes.empty() && !fRegTest)
            throw JSONRPCError(-9, "CorgiCoin is not connected!");

        if (IsInitialBlockDownload() && !fRegTest)
            throw JSONRPCError(-10, "CorgiCoin is downloading blocks...");

        static CReserveKey reservekey(pwalletMain.get());

        // Update block
        static unsigned int nTransactionsUpdatedLast;
        static CBlockIndex* pindexPrev;
        static int64 nStart;
        static CBlock* pblock;
        if (pindexPrev != pindexBest ||
            (nTransactionsUpdated != nTransactionsUpdatedLast && GetTime() - nStart > 5))
        {
            // Create the new block first: a failure used to leave the old one deleted and the pointer null, so the next call
            // (which finds the tip unchanged and keeps the block) dereferenced it
            CBlock* pnew = CreateNewBlock(reservekey);
            if (!pnew)
                throw JSONRPCError(-7, "Out of memory");
            delete pblock;
            pblock = pnew;
            nTransactionsUpdatedLast = nTransactionsUpdated;
            pindexPrev = pindexBest;
            nStart = GetTime();
        }

        // Update nTime
        pblock->UpdateTime(pindexPrev);
        pblock->nNonce = 0;

        Array transactions;
        map<uint256, int64_t> setTxIndex;
        int i = 0;
        // The earliest time a miner may stamp the block with. A transaction with a time-based nLockTime and a non-final input is
        // in the template because it is final at the template's time; a miner that moves the time back (it is mutable) to below
        // its locktime would make the block invalid, so mintime may not be lower than the locktime plus one.
        int64_t nMinTime = (int64_t)pindexPrev->GetMedianTimePast() + 1;
        CTxDB txdb("r");
        for (CTransaction& tx : pblock->vtx)
        {
            uint256 txHash = tx.GetHash();
            setTxIndex[txHash] = i++;

            if (tx.IsCoinBase())
                continue;

            if (tx.nLockTime >= (unsigned int)LOCKTIME_THRESHOLD)
            {
                bool fAllFinal = true;
                for (const CTxIn& txin : tx.vin)
                    if (!txin.IsFinal())
                        fAllFinal = false;
                if (!fAllFinal)
                    nMinTime = std::max<int64_t>(nMinTime, (int64_t)tx.nLockTime + 1);
            }

            Object entry;

            CDataStream ssTx(SER_NETWORK, PROTOCOL_VERSION);
            ssTx << tx;
            entry.emplace_back("data", HexStr(ssTx.begin(), ssTx.end()));

            entry.emplace_back("hash", txHash.GetHex());

            MapPrevTx mapInputs;
            map<uint256, CTxIndex> mapUnused;
            bool fInvalid = false;
            if (tx.FetchInputs(txdb, mapUnused, false, false, mapInputs, fInvalid))
            {
                entry.emplace_back("fee", (int64_t)(tx.GetValueIn(mapInputs) - tx.GetValueOut()));

                Array deps;
                for (MapPrevTx::value_type& inp : mapInputs)
                {
                    if (setTxIndex.count(inp.first))
                        deps.push_back(setTxIndex[inp.first]);
                }
                entry.emplace_back("depends", deps);

                int64_t nSigOps = tx.GetLegacySigOpCount();
                nSigOps += tx.GetP2SHSigOpCount(mapInputs);
                entry.emplace_back("sigops", nSigOps);
            }

            transactions.push_back(entry);
        }

        Object aux;
        aux.emplace_back("flags", HexStr(COINBASE_FLAGS.begin(), COINBASE_FLAGS.end()));

        uint256 hashTarget = CBigNum().SetCompact(pblock->nBits).getuint256();

        static Array aMutable;
        if (aMutable.empty())
        {
            aMutable.push_back("time");
            aMutable.push_back("transactions");
            aMutable.push_back("prevblock");
        }

        Object result;
        result.emplace_back("version", pblock->nVersion);
        result.emplace_back("previousblockhash", pblock->hashPrevBlock.GetHex());
        result.emplace_back("transactions", transactions);
        result.emplace_back("coinbaseaux", aux);
        result.emplace_back("coinbasevalue", (int64_t)pblock->vtx[0].vout[0].nValue);
        result.emplace_back("target", hashTarget.GetHex());
        result.emplace_back("mintime", nMinTime);
        result.emplace_back("mutable", aMutable);
        result.emplace_back("noncerange", "00000000ffffffff");
        result.emplace_back("sigoplimit", (int64_t)MAX_BLOCK_SIGOPS);
        result.emplace_back("sizelimit", (int64_t)MAX_BLOCK_SIZE);
        result.emplace_back("curtime", (int64_t)pblock->nTime);
        result.emplace_back("bits", HexBits(pblock->nBits));
        result.emplace_back("height", (int64_t)(pindexPrev->nHeight+1));
        result.emplace_back("longpollid", pindexPrev->GetBlockHash().GetHex() + strprintf("%u", nTransactionsUpdatedLast));

        return result;
    }
    else
    if (strMode == "submit")
    {
        // Parse parameters
        const Value& valData = find_value(oparam, "data");
        if (valData.type() != str_type || !IsHex(valData.get_str()))
            throw JSONRPCError(-22, "Block decode failed");
        CDataStream ssBlock(ParseHex(valData.get_str()), SER_NETWORK, PROTOCOL_VERSION);
        CBlock pblock;
        try {
            ssBlock >> pblock;
        } catch (const std::exception&) {
            throw JSONRPCError(-22, "Block decode failed");
        }
        if (!ssBlock.empty())
            throw JSONRPCError(-22, "Block decode failed: trailing data");

        // BIP 22 reasons: a block we already hold is "duplicate"
        if (mapBlockIndex.count(pblock.GetHash()))
            return "duplicate";

        if (ProcessBlock(nullptr, &pblock))
            return Value::null;
        return BlockRejectReason(pblock);
    }

    throw JSONRPCError(-8, "Invalid mode");
}

Value submitblock(const Array& params, bool fHelp)
{
    if (fHelp || params.size() < 1 || params.size() > 2)
        throw runtime_error(
            "submitblock <hexdata> [optional-params-obj]\n"
            "Attempts to submit a new block to the network. <hexdata> is the serialized block, hex-encoded\n"
            "(with its AuxPoW proof after the header, for a merged-mined block). The second argument is\n"
            "accepted and ignored, for compatibility with BIP 22 callers.\n"
            "Returns null if the block was accepted, \"duplicate\" if it is already known, or why it was not (BIP 22:\n"
            "\"high-hash\", \"bad-txnmrklroot\", \"bad-diffbits\", \"time-too-old\", \"time-too-new\", ... or \"rejected\").");

    RPCTypeCheck(params, {str_type, obj_type});

    const std::string strHex = params[0].get_str();
    if (!IsHex(strHex))
        throw JSONRPCError(-22, "Block decode failed");
    CDataStream ssBlock(ParseHex(strHex), SER_NETWORK, PROTOCOL_VERSION);
    CBlock block;
    try {
        ssBlock >> block;
    } catch (const std::exception&) {
        throw JSONRPCError(-22, "Block decode failed");
    }
    if (!ssBlock.empty())
        throw JSONRPCError(-22, "Block decode failed: trailing data");

    // ProcessBlock only says yes or no; tell a block we already hold apart from a bad one
    if (mapBlockIndex.count(block.GetHash()))
        return "duplicate";

    if (ProcessBlock(nullptr, &block))
        return Value::null;
    return BlockRejectReason(block);
}

// Pending aux blocks handed out by createauxblock/getauxblock, keyed by block
// hash. Cleared whenever the chain tip moves. See doc/auxpow-spec.md.
// (The RPC dispatcher holds cs_main and cs_wallet around every call.)
static std::map<uint256, CBlock*> mapAuxBlocks;
static std::vector<CBlock*> vAuxBlocks;
static CBlockIndex* pindexPrevAux = nullptr;

// Work already handed out, per payout script. A pool asks for work every few seconds on each parent pool it is merged into,
// and every call built a whole block (the memory pool is walked under cs_main and cs_wallet) and kept it until the tip
// moved: on a chain that is stuck or slow, memory grew with every call. The same work is handed out again while the tip
// and the memory pool are as they were and it is less than a minute old (Namecoin and Dogecoin do the same).
struct CAuxTemplate
{
    uint256 hash;                       // key into mapAuxBlocks
    unsigned int nTransactionsUpdated;
    int64 nTime;
};
static std::map<CScript, CAuxTemplate> mapAuxTemplates;
static const size_t MAX_AUX_BLOCKS = 1000;          // work kept for submission at one time
static const int64 AUX_TEMPLATE_SECONDS = 60;

// Build a merged-mining block paying scriptPubKey and return its work.
static Object AuxWorkObject(const CBlock* pblock);

static Object AuxMiningCreateBlock(const CScript& scriptPubKey)
{
    // Regtest mines without peers, like generate
    if (vNodes.empty() && !fRegTest)
        throw JSONRPCError(-9, "CorgiCoin is not connected!");
    if (IsInitialBlockDownload() && !fRegTest)
        throw JSONRPCError(-10, "CorgiCoin is downloading blocks...");
    if (pindexBest->nHeight + 1 < GetAuxPowForkHeight())
        throw JSONRPCError(-1, strprintf("Merged mining is not active until block %d", GetAuxPowForkHeight()));

    static CReserveKey reservekey(pwalletMain.get());

    // Flush pending blocks when the tip advances
    if (pindexPrevAux != pindexBest)
    {
        mapAuxBlocks.clear();
        mapAuxTemplates.clear();
        for (CBlock* p : vAuxBlocks)
            delete p;
        vAuxBlocks.clear();
        pindexPrevAux = pindexBest;
    }

    // The same work again, if nothing it was built from has changed
    auto itCached = mapAuxTemplates.find(scriptPubKey);
    if (itCached != mapAuxTemplates.end())
    {
        const CAuxTemplate& cached = itCached->second;
        auto itBlock = mapAuxBlocks.find(cached.hash);
        if (itBlock != mapAuxBlocks.end() && cached.nTransactionsUpdated == nTransactionsUpdated &&
            GetTime() - cached.nTime < AUX_TEMPLATE_SECONDS)
        {
            ++nAuxWorkReused;
            return AuxWorkObject(itBlock->second);
        }
        mapAuxTemplates.erase(itCached);
    }

    // Bound what is kept: past the limit the oldest work is dropped (a pool does not submit work that old)
    while (vAuxBlocks.size() >= MAX_AUX_BLOCKS)
    {
        CBlock* pOld = vAuxBlocks.front();
        vAuxBlocks.erase(vAuxBlocks.begin());
        mapAuxBlocks.erase(pOld->GetHash());
        for (auto it = mapAuxTemplates.begin(); it != mapAuxTemplates.end(); )
            it = (it->second.hash == pOld->GetHash()) ? mapAuxTemplates.erase(it) : std::next(it);
        delete pOld;
    }

    CBlock* pblock = CreateNewBlock(reservekey);
    if (!pblock)
        throw JSONRPCError(-7, "Out of memory");
    vAuxBlocks.push_back(pblock);

    // CreateNewBlock() leaves the coinbase scriptSig empty; only IncrementExtraNonce() fills it in (the getwork,
    // getblocktemplate and built-in miner paths call it, this RPC did not). An empty script fails the consensus
    // check in CheckTransaction() ("coinbase script size", 2..100 bytes), so every block created here was rejected
    // whatever proof was submitted. The extra nonce also keeps blocks created in the same second distinct.
    static unsigned int nExtraNonceAux = 0;
    IncrementExtraNonce(pblock, pindexBest, nExtraNonceAux);

    // Pay the coinbase to the requested script and flag the block for AuxPoW
    // (chain ID + AuxPoW bit) so the committed hash matches the final block.
    pblock->vtx[0].vout[0].scriptPubKey = scriptPubKey;
    pblock->nVersion = MakeVersion(CBlock::CURRENT_VERSION, AUXPOW_CHAIN_ID, true);
    pblock->hashMerkleRoot = pblock->BuildMerkleTree();

    uint256 hash = pblock->GetHash();
    mapAuxBlocks[hash] = pblock;
    mapAuxTemplates[scriptPubKey] = CAuxTemplate{hash, nTransactionsUpdated, GetTime()};
    ++nAuxWorkBuilt;

    return AuxWorkObject(pblock);
}

// The reply for a block of aux work, new or handed out again
static Object AuxWorkObject(const CBlock* pblock)
{
    uint256 hash = pblock->GetHash();
    uint256 hashTarget = CBigNum().SetCompact(pblock->nBits).getuint256();

    Object result;
    result.emplace_back("hash", hash.GetHex());
    result.emplace_back("chainid", (int)AUXPOW_CHAIN_ID);
    result.emplace_back("previousblockhash", pblock->hashPrevBlock.GetHex());
    // Cast to int64_t exactly (the json Value ctor type): the codebase's
    // int64 is long long, but int64_t is long on LP64 Linux, so passing a
    // bare int64 is an ambiguous overload on GCC.
    result.emplace_back("coinbasevalue", (int64_t)pblock->vtx[0].vout[0].nValue);
    result.emplace_back("bits", strprintf("%08x", pblock->nBits));
    result.emplace_back("height", (int)(pindexBest->nHeight + 1));
    // Pools read either: "target" in display (big-endian) order as newer
    // Namecoin returns it, "_target" little-endian as Dogecoin/older Namecoin do
    result.emplace_back("target", hashTarget.GetHex());
    result.emplace_back("_target", HexStr(BEGIN(hashTarget), END(hashTarget)));
    return result;
}

// Attach a solved AuxPoW to a pending block and submit it. reservekey is kept
// (removed from the keypool) if the block is accepted.
static bool AuxMiningSubmitBlock(const string& strHash, const string& strAuxPow, CReserveKey& reservekey)
{
    if (!IsHex(strHash) || strHash.size() != 64)
        throw JSONRPCError(-8, "block hash must be 64 hex characters");
    uint256 hash;
    hash.SetHex(strHash);

    ++nAuxSubmitted;
    auto it = mapAuxBlocks.find(hash);
    if (it == mapAuxBlocks.end())
    {
        // Counted, then refused as before: pool software tells stale work apart from a rejected proof by this error
        ++nAuxStale;
        LogPrintf("submitauxblock : %s unknown (expired or never created)\n", hash.ToString().substr(0,20).c_str());
        throw JSONRPCError(-8, "block hash unknown (expired or never created)");
    }
    CBlock* pblock = it->second;

    if (!IsHex(strAuxPow))
        throw JSONRPCError(-22, "AuxPoW decode failed");
    std::vector<unsigned char> vchAuxPow = ParseHex(strAuxPow);
    CDataStream ss(vchAuxPow, SER_NETWORK, PROTOCOL_VERSION);
    auto auxpow = std::make_shared<CAuxPow>();
    try {
        ss >> *auxpow;
    } catch (std::exception& e) {
        throw JSONRPCError(-22, "AuxPoW decode failed");
    }
    if (!ss.empty())
        throw JSONRPCError(-22, "AuxPoW decode failed: trailing data");
    pblock->auxpow = auxpow;

    bool fAccepted = CheckWork(pblock, *pwalletMain, reservekey);
    if (fAccepted)
    {
        ++nAuxAccepted;
        // Block was consumed by the chain; drop it from the pending set
        mapAuxBlocks.erase(it);
        vAuxBlocks.erase(std::remove(vAuxBlocks.begin(), vAuxBlocks.end(), pblock), vAuxBlocks.end());
        delete pblock;
    }
    else
        pblock->auxpow.reset();  // a later, valid proof for the same block can still be submitted
    return fAccepted;
}

Value createauxblock(const Array& params, bool fHelp)
{
    if (fHelp || params.size() != 1)
        throw runtime_error(
            "createauxblock <paytoaddress>\n"
            "Create a new block for merged mining and return its target.\n"
            "The caller commits the returned 'hash' in its parent-chain\n"
            "coinbase, then returns the proof via submitauxblock.");

    CBitcoinAddress address(params[0].get_str());
    if (!address.IsValid())
        throw JSONRPCError(-5, "Invalid CorgiCoin address");

    CScript scriptPubKey;
    scriptPubKey.SetDestination(address.Get());
    return AuxMiningCreateBlock(scriptPubKey);
}

Value submitauxblock(const Array& params, bool fHelp)
{
    if (fHelp || params.size() != 2)
        throw runtime_error(
            "submitauxblock <hash> <auxpow>\n"
            "Submit a solved AuxPoW for a block from createauxblock.\n"
            "<hash> is the block hash returned by createauxblock; <auxpow>\n"
            "is the serialized CAuxPow proof as a hex string.\n"
            "Returns true if the block was accepted.");

    // The coinbase pays the address given to createauxblock, so no wallet
    // key is consumed here
    static CReserveKey reservekey(pwalletMain.get());
    return AuxMiningSubmitBlock(params[0].get_str(), params[1].get_str(), reservekey);
}

// Namecoin/Dogecoin-compatible single-call interface used by many pool stacks.
// With no arguments it returns work paying a key from this wallet's keypool;
// with <hash> <auxpow> it submits a solution, like submitauxblock.
Value getauxblock(const Array& params, bool fHelp)
{
    if (fHelp || (params.size() != 0 && params.size() != 2))
        throw runtime_error(
            "getauxblock [<hash> <auxpow>]\n"
            "Without arguments: create a merged-mining block paying to a new\n"
            "wallet key and return its work (same fields as createauxblock).\n"
            "With <hash> and <auxpow>: submit the solved AuxPoW for that block;\n"
            "returns true if it was accepted.");

    // One keypool key is reserved for getauxblock work at a time and only
    // removed from the pool when a block paying it is accepted.
    static CReserveKey reservekey(pwalletMain.get());

    if (params.size() == 0)
    {
        CScript scriptPubKey;
        const CPubKey pubkeyAux = reservekey.GetReservedKey();
        if (!pubkeyAux.IsValid())
            throw JSONRPCError(-12, "Error: Keypool ran out, please call keypoolrefill first");
        scriptPubKey.SetDestination(pubkeyAux.GetID());
        return AuxMiningCreateBlock(scriptPubKey);
    }
    return AuxMiningSubmitBlock(params[0].get_str(), params[1].get_str(), reservekey);
}

Value abandontransaction(const Array& params, bool fHelp)
{
    if (fHelp || params.size() != 1)
        throw runtime_error(
            "abandontransaction <txid>\n"
            "Gives up on a wallet transaction that is not in a block, together with the wallet transactions that\n"
            "spend from it: they are removed from this node's memory pool, the coins they spent become available\n"
            "again, and the wallet stops tracking them (the record is kept so a copy relayed later is ignored).\n"
            "Use it for a transaction that will never confirm. It cannot undo a broadcast: peers that still hold\n"
            "the transaction can relay it back into the pool, and if it is mined after all the wallet picks it up\n"
            "again.");

    RPCTypeCheck(params, {str_type});
    const std::string strHash = params[0].get_str();
    if (!IsHex(strHash) || strHash.size() != 64)
        throw JSONRPCError(-8, "txid must be 64 hex characters");
    uint256 hash;
    hash.SetHex(strHash);

    std::string strError;
    if (!pwalletMain->AbandonTransaction(hash, strError))
        throw JSONRPCError(-5, strError);
    return Value::null;
}

Value getrawmempool(const Array& params, bool fHelp)
{
    if (fHelp || params.size() != 0)
        throw runtime_error(
            "getrawmempool\n"
            "Returns all transaction ids in memory pool.");

    vector<uint256> vtxid;
    mempool.queryHashes(vtxid);

    Array a;
    for (const uint256& hash : vtxid)
        a.push_back(hash.ToString());

    return a;
}

Value getmempoolentry(const Array& params, bool fHelp)
{
    if (fHelp || params.size() != 1)
        throw runtime_error(
            "getmempoolentry <txid>\n"
            "Returns what the memory pool holds about one of its transactions: size, fee, modifiedfee (with\n"
            "prioritisetransaction), time, height when it arrived, and the pool transactions it spends (depends)\n"
            "and that spend it (spentby).");

    RPCTypeCheck(params, {str_type});
    const std::string strHash = params[0].get_str();
    if (!IsHex(strHash) || strHash.size() != 64)
        throw JSONRPCError(-8, "txid must be 64 hex characters");
    uint256 hash;
    hash.SetHex(strHash);

    LOCK(mempool.cs);
    auto itTx = mempool.mapTx.find(hash);
    auto itEntry = mempool.mapEntry.find(hash);
    if (itTx == mempool.mapTx.end() || itEntry == mempool.mapEntry.end())
        throw JSONRPCError(-5, "Transaction not in the memory pool");

    Object obj;
    obj.emplace_back("size", (uint64_t)itEntry->second.nSize);
    if (itEntry->second.fFeeKnown)
    {
        double dPriorityDelta = 0;
        int64 nFeeDelta = 0;
        mempool.ApplyDeltas(hash, dPriorityDelta, nFeeDelta);
        obj.emplace_back("fee", ValueFromAmount(itEntry->second.nFee));
        obj.emplace_back("modifiedfee", ValueFromAmount(itEntry->second.nFee + nFeeDelta));
    }
    obj.emplace_back("time", (int64_t)itEntry->second.nTime);
    obj.emplace_back("height", (int64_t)itEntry->second.nHeight);

    std::set<uint256> setDepends, setSpentBy;
    for (const CTxIn& txin : itTx->second.vin)
        if (mempool.mapTx.count(txin.prevout.hash))
            setDepends.insert(txin.prevout.hash);
    for (auto it = mempool.mapNextTx.lower_bound(COutPoint(hash, 0)); it != mempool.mapNextTx.end() && it->first.hash == hash; ++it)
        setSpentBy.insert(it->second.ptx->GetHash());
    Array depends, spentby;
    for (const uint256& h : setDepends)
        depends.push_back(h.GetHex());
    for (const uint256& h : setSpentBy)
        spentby.push_back(h.GetHex());
    obj.emplace_back("depends", depends);
    obj.emplace_back("spentby", spentby);
    return obj;
}

Value getmempoolinfo(const Array& params, bool fHelp)
{
    if (fHelp || params.size() != 0)
        throw runtime_error(
            "getmempoolinfo\n"
            "Returns details on the transaction memory pool: size (transaction count),\n"
            "bytes (their total serialized size) and minrelaytxfee (the minimum fee per\n"
            "started kB that a transaction needs to be relayed, in coins).");

    int64_t nTxs = 0;
    int64_t nBytes = 0;
    {
        LOCK(mempool.cs);
        nTxs = (int64_t)mempool.mapTx.size();
        for (const auto& item : mempool.mapTx)
            nBytes += (int64_t)::GetSerializeSize(item.second, SER_NETWORK, PROTOCOL_VERSION);
    }

    Object obj;
    obj.emplace_back("size", nTxs);
    obj.emplace_back("bytes", nBytes);
    obj.emplace_back("maxmempoolbytes", (int64_t)std::min<int64>(std::max<int64>(1, GetArg("-maxmempoolkb", 100000)), 100000000) * 1000); // as CTxMemPool::Trim clamps it
    obj.emplace_back("minrelaytxfee", ValueFromAmount(MIN_RELAY_TX_FEE));
    return obj;
}

Value verifychain(const Array& params, bool fHelp)
{
    if (fHelp || params.size() > 2)
        throw runtime_error(
            "verifychain [checklevel] [numblocks]\n"
            "Re-runs, on the live node and without a restart, the block checks done at startup.\n"
            "checklevel 1 (default, or -checklevel): each block reads from disk and passes\n"
            "CheckBlock. Level 2 also checks that each transaction's index entry points at it.\n"
            "numblocks (default -checkblocks, 2500): how many blocks back from the tip; 0 = all.\n"
            "Returns true if everything checked out. Read-only: it never changes the chain.\n"
            "Failures are named in debug.log.");

    int nCheckLevel = params.size() > 0 ? params[0].get_int() : (int)GetArg("-checklevel", 1);
    int nCheckDepth = params.size() > 1 ? params[1].get_int() : (int)GetArg("-checkblocks", 2500);
    if (nCheckLevel < 1 || nCheckLevel > 2)
        throw JSONRPCError(-8, "checklevel must be 1 or 2");
    if (nCheckDepth < 0)
        throw JSONRPCError(-8, "numblocks must be 0 (all) or a positive number");

    LOCK(cs_main);
    if (nCheckDepth == 0 || nCheckDepth > nBestHeight)
        nCheckDepth = nBestHeight;

    CTxDB txdb("r");
    bool fOk = true;
    for (CBlockIndex* pindex = pindexBest; pindex && pindex->pprev; pindex = pindex->pprev)
    {
        if (pindex->nHeight <= nBestHeight - nCheckDepth)
            break;
        CBlock block;
        if (!block.ReadFromDisk(pindex))
        {
            LogPrintf("verifychain: *** block %d (%s) cannot be read from disk\n", pindex->nHeight, pindex->GetBlockHash().ToString().c_str());
            fOk = false;
            continue;
        }
        if (!block.CheckBlock())
        {
            LogPrintf("verifychain: *** block %d (%s) failed CheckBlock\n", pindex->nHeight, pindex->GetBlockHash().ToString().c_str());
            fOk = false;
        }
        if (nCheckLevel < 2)
            continue;
        for (const CTransaction& tx : block.vtx)
        {
            uint256 hashTx = tx.GetHash();
            CTxIndex txindex;
            if (!txdb.ReadTxIndex(hashTx, txindex))
                continue;
            // A different position is legitimate only for a duplicate transaction
            if (pindex->nFile != txindex.pos.nFile || pindex->nBlockPos != txindex.pos.nBlockPos)
            {
                CTransaction txFound;
                if (!txFound.ReadFromDisk(txindex.pos))
                {
                    LogPrintf("verifychain: *** cannot read the indexed copy of transaction %s (block %d)\n", hashTx.ToString().c_str(), pindex->nHeight);
                    fOk = false;
                }
                else if (txFound.GetHash() != hashTx)
                {
                    LogPrintf("verifychain: *** invalid tx index position for %s (block %d)\n", hashTx.ToString().c_str(), pindex->nHeight);
                    fOk = false;
                }
            }
        }
    }
    return fOk;
}

Value getblockhash(const Array& params, bool fHelp)
{
    if (fHelp || params.size() != 1)
        throw runtime_error(
            "getblockhash <index>\n"
            "Returns hash of block in best-block-chain at <index>.");

    int nHeight = params[0].get_int();
    if (nHeight < 0 || nHeight > nBestHeight)
        throw runtime_error("Block number out of range.");

    // Start from the nearest of three places: the tip, the first block, and where the last call ended (what asks for one height
    // after another, an indexer say, then takes a step each, not a walk over the chain). The dispatcher holds cs_main, which
    // guards the remembered block. It is used only while it is on the best chain: pnext is set for those alone.
    static CBlockIndex* pindexLast = nullptr;
    CBlockIndex* pblockindex = pindexBest;
    int nSteps = nBestHeight - nHeight;
    if (pindexGenesisBlock && nHeight < nSteps)
    {
        pblockindex = pindexGenesisBlock;
        nSteps = nHeight;
    }
    if (pindexLast && (pindexLast == pindexBest || pindexLast->pnext) && abs(pindexLast->nHeight - nHeight) < nSteps)
        pblockindex = pindexLast;
    while (pblockindex->nHeight > nHeight)
        pblockindex = pblockindex->pprev;
    while (pblockindex->nHeight < nHeight)
        pblockindex = pblockindex->pnext;
    pindexLast = pblockindex;
    return pblockindex->phashBlock->GetHex();
}

Value getblock(const Array& params, bool fHelp)
{
    if (fHelp || params.size() < 1 || params.size() > 2)
        throw runtime_error(
            "getblock <hash> [verbose=true]\n"
            "If verbose is true (or 1, or 2), returns an object with details of the block.\n"
            "If verbose is false (or 0), returns the block as one serialized hex string,\n"
            "exactly as sent over the network: header, the AuxPoW proof of a merged-mined\n"
            "block, then the transactions.");

    const uint256 hash = HashFromParam(params[0], "block hash");

    // Accept a boolean, or an integer verbosity as bitcoind does (0 = hex, 1 and up = JSON).
    bool fVerbose = true;
    if (params.size() > 1)
    {
        if (params[1].type() == bool_type)
            fVerbose = params[1].get_bool();
        else if (params[1].type() == int_type)
        {
            int64_t nVerbosity = params[1].get_int64();
            if (nVerbosity < 0 || nVerbosity > 2)
                throw JSONRPCError(-8, "verbose must be 0, 1 or 2");
            fVerbose = nVerbosity != 0;
        }
        else
            throw JSONRPCError(-8, "verbose must be a boolean or an integer");
    }

    if (mapBlockIndex.count(hash) == 0)
        throw JSONRPCError(-5, "Block not found");

    CBlock block;
    CBlockIndex* pblockindex = mapBlockIndex[hash];
    // The result was ignored: a block whose data cannot be read (a damaged or missing blk file) left an empty block, and
    // blockToJSON then read vtx[0] of it
    if (!block.ReadFromDisk(pblockindex, true))
        throw JSONRPCError(-1, "Block not found on disk");

    if (!fVerbose)
    {
        CDataStream ssBlock(SER_NETWORK, PROTOCOL_VERSION);
        ssBlock << block;
        return HexStr(ssBlock.begin(), ssBlock.end());
    }

    return blockToJSON(block, pblockindex);
}

// Node start time (unix seconds); set by init's AppInit2. Defined here so it
// links into both the daemon and the test binary (which excludes init.cpp).
int64 nNodeStartTime = 0;

Value getblockheader(const Array& params, bool fHelp)
{
    if (fHelp || params.size() < 1 || params.size() > 2)
        throw runtime_error(
            "getblockheader <hash> [verbose=true]\n"
            "If verbose is true, returns an object with the block header;\n"
            "if false, returns the serialized header as a hex string.");

    const uint256 hash = HashFromParam(params[0], "block hash");
    if (mapBlockIndex.count(hash) == 0)
        throw JSONRPCError(-5, "Block not found");
    CBlockIndex* pblockindex = mapBlockIndex[hash];

    bool fVerbose = true;
    if (params.size() > 1)
        fVerbose = params[1].get_bool();

    if (!fVerbose)
    {
        // The bare 80-byte header (CPureBlockHeader serializes exactly it)
        CPureBlockHeader header;
        header.nVersion = pblockindex->nVersion;
        header.hashPrevBlock = pblockindex->pprev ? pblockindex->pprev->GetBlockHash() : uint256(0);
        header.hashMerkleRoot = pblockindex->hashMerkleRoot;
        header.nTime = pblockindex->nTime;
        header.nBits = pblockindex->nBits;
        header.nNonce = pblockindex->nNonce;
        CDataStream ss(SER_NETWORK, PROTOCOL_VERSION);
        ss << header;
        return HexStr(ss.begin(), ss.end());
    }

    Object result;
    result.emplace_back("hash", pblockindex->GetBlockHash().GetHex());
    int confirmations = -1;
    if (pblockindex->IsInMainChain())
        confirmations = nBestHeight - pblockindex->nHeight + 1;
    result.emplace_back("confirmations", confirmations);
    result.emplace_back("height", pblockindex->nHeight);
    result.emplace_back("version", pblockindex->nVersion);
    result.emplace_back("merkleroot", pblockindex->hashMerkleRoot.GetHex());
    result.emplace_back("time", (int64_t)pblockindex->nTime);
    result.emplace_back("mediantime", (int64_t)pblockindex->GetMedianTimePast());
    result.emplace_back("nonce", (uint64_t)pblockindex->nNonce);
    result.emplace_back("bits", HexBits(pblockindex->nBits));
    result.emplace_back("difficulty", GetDifficulty(pblockindex));
    result.emplace_back("chainwork", pblockindex->bnChainWork.GetHex());
    if (pblockindex->pprev)
        result.emplace_back("previousblockhash", pblockindex->pprev->GetBlockHash().GetHex());
    if (pblockindex->pnext)
        result.emplace_back("nextblockhash", pblockindex->pnext->GetBlockHash().GetHex());
    return result;
}

static Object SoftForkStatus(int nForkHeight)
{
    Object o;
    o.emplace_back("type", string("buried"));
    o.emplace_back("active", (nBestHeight + 1) >= nForkHeight);
    o.emplace_back("height", nForkHeight);
    return o;
}

Value getbestblockhash(const Array& params, bool fHelp)
{
    if (fHelp || params.size() != 0)
        throw runtime_error(
            "getbestblockhash\n"
            "Returns the hash of the best (tip) block in the longest block chain.");

    LOCK(cs_main);
    return hashBestChain.GetHex();
}

Value getblockchaininfo(const Array& params, bool fHelp)
{
    if (fHelp || params.size() != 0)
        throw runtime_error(
            "getblockchaininfo\n"
            "Returns an object with state info about blockchain processing.");

    Object obj;
    obj.emplace_back("chain", string(fRegTest ? "regtest" : fTestNet ? "test" : "main"));
    obj.emplace_back("blocks", (int)nBestHeight);
    obj.emplace_back("headers", (int)nBestHeight);
    obj.emplace_back("bestblockhash", hashBestChain.GetHex());
    obj.emplace_back("difficulty", (double)GetDifficulty());
    if (pindexBest)
    {
        obj.emplace_back("mediantime", (int64_t)pindexBest->GetMedianTimePast());
        obj.emplace_back("chainwork", pindexBest->bnChainWork.GetHex());
    }
    obj.emplace_back("initialblockdownload", IsInitialBlockDownload());
    obj.emplace_back("minimumchainwork", bnMinimumChainWork.GetHex());
    obj.emplace_back("header_only_entries", (int64_t)HeaderOnlyCount());   // headers held that are not blocks yet (headers-first)

    Object softforks;
    softforks.emplace_back("lwma", SoftForkStatus(GetLwmaForkHeight()));
    softforks.emplace_back("auxpow", SoftForkStatus(GetAuxPowForkHeight()));
    obj.emplace_back("softforks", softforks);
    return obj;
}

Value getnetworkinfo(const Array& params, bool fHelp)
{
    if (fHelp || params.size() != 0)
        throw runtime_error(
            "getnetworkinfo\n"
            "Returns an object with state info about P2P networking.");

    Object obj;
    obj.emplace_back("version", (int)CLIENT_VERSION);
    obj.emplace_back("subversion",
        FormatSubVersion(CLIENT_NAME, CLIENT_VERSION, std::vector<string>()));
    obj.emplace_back("protocolversion", (int)PROTOCOL_VERSION);
    obj.emplace_back("connections", (int)vNodes.size());
    CService addrProxy;
    GetProxy(NET_IPV4, addrProxy);
    obj.emplace_back("proxy", addrProxy.IsValid() ? addrProxy.ToStringIPPort() : string());
    obj.emplace_back("relayfee", ValueFromAmount(MIN_RELAY_TX_FEE));   // what a transaction must pay per kB to be relayed (this used to report the minimum input value)
    obj.emplace_back("testnet", fTestNet);
    return obj;
}

Value getwalletinfo(const Array& params, bool fHelp)
{
    if (fHelp || params.size() != 0)
        throw runtime_error(
            "getwalletinfo\n"
            "Returns an object with state info about the wallet.");

    Object obj;
    obj.emplace_back("walletversion", pwalletMain->GetVersion());
    obj.emplace_back("balance", ValueFromAmount(pwalletMain->GetBalance()));
    obj.emplace_back("txcount", (int)pwalletMain->mapWallet.size());
    obj.emplace_back("keypoololdest", (int64_t)pwalletMain->GetOldestKeyPoolTime());
    obj.emplace_back("keypoolsize", (int)pwalletMain->GetKeyPoolSize());
    if (pwalletMain->IsCrypted())
        obj.emplace_back("unlocked_until", (int64_t)nWalletUnlockTime / 1000);
    obj.emplace_back("paytxfee", ValueFromAmount(nTransactionFee));
    obj.emplace_back("hdenabled", pwalletMain->IsHDEnabled());
    if (pwalletMain->IsHDEnabled())
    {
        obj.emplace_back("hdseedid", pwalletMain->GetHDSeedId().GetHex());
        // false while an encrypted wallet is locked (the phrase is wiped from memory), or if it did not decrypt
        obj.emplace_back("hdseed_available", pwalletMain->IsHDSeedAvailable());
    }
    return obj;
}

Value sethdseed(const Array& params, bool fHelp)
{
    if (fHelp || params.size() > 2)
        throw runtime_error(
            "sethdseed [mnemonic] [rescan=true]\n"
            "Set the wallet's HD (BIP39) seed from a recovery phrase, or\n"
            "generate a fresh 12-word phrase if none is given. Future\n"
            "addresses are derived from this seed; WRITE THE PHRASE DOWN.\n"
            "Restoring a phrase also derives keys ahead (-hdrestoregap, default 1000), rescans the block chain for\n"
            "what they received (this can take a long time on a long chain), and carries on after the last address that was\n"
            "used. Pass false to skip that; run sethdseed with the same phrase again to do it later (-rescan alone only\n"
            "finds the keys already in the key pool).\n"
            "A wallet that has a seed already loses it: gethdseed shows the new phrase only, and the addresses made from the\n"
            "old one stay in the wallet but cannot be restored from the new phrase. The result then names the old seed in\n"
            "replaced_hdseedid, and with -walletbackupdir a copy of the wallet as it was is written first.\n"
            "An encrypted wallet has to be unlocked."
            + HelpRequiringPassphrase());

    if (params.size() >= 2)
        RPCTypeCheck(params, {str_type, bool_type});
    const bool fRescan = params.size() >= 2 ? params[1].get_bool() : true;

    std::string mnemonic = (params.size() >= 1)
        ? params[0].get_str()
        : bip39::GenerateMnemonic(128);
    if (params.size() == 0 && mnemonic.empty())
        throw JSONRPCError(-4, "Could not generate a recovery phrase: the random number generator failed");

    // A phrase that was given is a restore: look for what the chain holds for its keys, and carry on after the last used one.
    // (A fresh phrase has nothing on the chain.)
    // A phrase other than the wallet's own takes the place of its seed: keep a copy of the wallet as it is first (the old phrase
    // is shown nowhere after this, and is in that copy), and say in the result which seed went.
    const bool fReplaces = pwalletMain->IsHDEnabled() && !pwalletMain->IsLocked() && pwalletMain->GetHDMnemonic() != bip39::NormaliseMnemonic(mnemonic);
    const CKeyID idReplaced = pwalletMain->GetHDSeedId();
    if (fReplaces)
        AutoBackupWallet(*pwalletMain, "replaced");

    std::string strError;
    int nUsed = 0;
    if (!pwalletMain->UseHDSeed(mnemonic, params.size() >= 1 && fRescan, nUsed, strError))
        throw JSONRPCError(-4, strError);

    Object r;
    if (fReplaces)
        r.emplace_back("replaced_hdseedid", idReplaced.GetHex());
    if (params.size() >= 1 && fRescan)
        r.emplace_back("keys_in_use", nUsed);      // keys up to and including the last one the chain shows paid
    r.emplace_back("mnemonic", bip39::NormaliseMnemonic(mnemonic)); // the phrase as stored, not as typed
    r.emplace_back("hdseedid", pwalletMain->GetHDSeedId().GetHex());
    r.emplace_back("warning", "Write this recovery phrase down and keep it safe — it backs up all HD keys.");
    AutoBackupWallet(*pwalletMain, "seed");
    return r;
}

Value gethdseed(const Array& params, bool fHelp)
{
    if (fHelp || params.size() != 1)
        throw runtime_error(
            "gethdseed true\n"
            "Return the wallet's HD recovery phrase. The wallet must be unlocked.\n"
            "The argument must be true: it confirms you want the phrase shown.\n"
            "Anyone who sees the phrase can spend every HD key in this wallet.");

    if (params[0].type() != bool_type || !params[0].get_bool())
        throw JSONRPCError(-8, "Pass true to confirm that you want the recovery phrase shown");
    if (!pwalletMain->IsHDEnabled())
        throw JSONRPCError(-4, "This wallet has no HD seed");
    if (pwalletMain->IsLocked())
        throw JSONRPCError(-13, "Error: Please enter the wallet passphrase with walletpassphrase first.");
    std::string mnemonic = pwalletMain->GetHDMnemonic();
    if (mnemonic.empty())
        throw JSONRPCError(-4, "The recovery phrase is not available in memory");

    Object r;
    r.emplace_back("mnemonic", mnemonic);
    r.emplace_back("hdseedid", pwalletMain->GetHDSeedId().GetHex());
    return r;
}

Value getchaintips(const Array& params, bool fHelp)
{
    if (fHelp || params.size() != 0)
        throw runtime_error(
            "getchaintips\n"
            "Return information about all known tips in the block tree,\n"
            "including the main chain and any orphaned branches.");

    // A tip is any block index that is not the predecessor of another.
    std::set<const CBlockIndex*> setPrev;
    for (const auto& item : mapBlockIndex)
        if (item.second->pprev)
            setPrev.insert(item.second->pprev);

    Array res;
    for (const auto& item : mapBlockIndex)
    {
        const CBlockIndex* idx = item.second;
        if (setPrev.count(idx))
            continue; // not a tip
        Object o;
        o.emplace_back("height", idx->nHeight);
        o.emplace_back("hash", idx->GetBlockHash().GetHex());
        o.emplace_back("status", string(idx->fFailedChain ? "invalid" : idx == pindexBest ? "active" : "valid-headers"));
        res.push_back(o);
    }
    return res;
}

// Look up a block by its full hash only: unlike BlockIndexFromParam, a height is not accepted,
// because invalidating the wrong block is expensive to undo.
static CBlockIndex* BlockIndexFromHashParam(const Value& p)
{
    if (p.type() != str_type || !IsHex(p.get_str()) || p.get_str().size() != 64)
        throw JSONRPCError(-8, "Expected a 64-character block hash");
    auto it = mapBlockIndex.find(uint256(p.get_str()));
    if (it == mapBlockIndex.end())
        throw JSONRPCError(-5, "Block not found");
    return it->second;
}

Value invalidateblock(const Array& params, bool fHelp)
{
    if (fHelp || params.size() != 1)
        throw runtime_error(
            "invalidateblock <hash>\n"
            "Permanently marks a block, and every block built on it, as invalid. If the block is\n"
            "in the active chain the node rolls back to its parent and will not follow a longer\n"
            "chain through it, even after a restart. Undo with reconsiderblock.");

    LOCK(cs_main);
    CBlockIndex* pindex = BlockIndexFromHashParam(params[0]);
    string strError;
    if (!InvalidateBlock(pindex, strError))
        throw JSONRPCError(-1, "invalidateblock failed: " + strError);
    return Value::null;
}

Value reconsiderblock(const Array& params, bool fHelp)
{
    if (fHelp || params.size() != 1)
        throw runtime_error(
            "reconsiderblock <hash>\n"
            "Removes the invalid mark set by invalidateblock from a block and its ancestors, so\n"
            "blocks built on it are valid again unless separately invalidated, then switches to\n"
            "the most-work valid chain.");

    LOCK(cs_main);
    CBlockIndex* pindex = BlockIndexFromHashParam(params[0]);
    string strError;
    if (!ReconsiderBlock(pindex, strError))
        throw JSONRPCError(-1, "reconsiderblock failed: " + strError);
    return Value::null;
}

Value uptime(const Array& params, bool fHelp)
{
    if (fHelp || params.size() != 0)
        throw runtime_error(
            "uptime\n"
            "Returns the total uptime of the server in seconds.");
    return (int64_t)(GetTime() - nNodeStartTime);
}

extern int64 GetBlockValue(int nHeight, int64 nFees, uint256 prevHash);

// Resolve a block index from a param that is either a height or a block hash.
static CBlockIndex* BlockIndexFromParam(const Value& p)
{
    if (p.type() == str_type && p.get_str().size() == 64)
    {
        uint256 h(p.get_str());
        auto it = mapBlockIndex.find(h);
        if (it == mapBlockIndex.end())
            throw JSONRPCError(-5, "Block not found");
        return it->second;
    }
    int nHeight = (p.type() == int_type) ? p.get_int() : atoi(p.get_str().c_str());
    if (nHeight < 0 || nHeight > nBestHeight)
        throw JSONRPCError(-8, "Block height out of range");
    CBlockIndex* idx = mapBlockIndex[hashBestChain];
    while (idx->nHeight > nHeight)
        idx = idx->pprev;
    return idx;
}

Value getblockstats(const Array& params, bool fHelp)
{
    if (fHelp || params.size() != 1)
        throw runtime_error(
            "getblockstats <hash_or_height>\n"
            "Returns per-block statistics for the given block.\n"
            "totalfee is derived from the coinbase output above the subsidy.");

    CBlockIndex* pindex = BlockIndexFromParam(params[0]);
    CBlock block;
    if (!block.ReadFromDisk(pindex, true))
        throw JSONRPCError(-5, "Block not readable from disk");

    int64 total_out = 0, total_size = 0, mintx = -1, maxtx = 0;
    int nins = 0, nouts = 0;
    for (const CTransaction& tx : block.vtx)
    {
        int64 sz = ::GetSerializeSize(tx, SER_NETWORK, PROTOCOL_VERSION);
        total_size += sz;
        if (mintx < 0 || sz < mintx) mintx = sz;
        if (sz > maxtx) maxtx = sz;
        total_out += tx.GetValueOut();
        if (!tx.IsCoinBase()) nins += (int)tx.vin.size();
        nouts += (int)tx.vout.size();
    }
    uint256 prevHash = pindex->pprev ? pindex->pprev->GetBlockHash() : uint256(0);
    int64 subsidy = GetBlockValue(pindex->nHeight, 0, prevHash);
    int64 totalfee = block.vtx[0].GetValueOut() - subsidy;
    if (totalfee < 0) totalfee = 0;

    Object o;
    o.emplace_back("height", pindex->nHeight);
    o.emplace_back("blockhash", pindex->GetBlockHash().GetHex());
    o.emplace_back("time", (int64_t)pindex->nTime);
    o.emplace_back("mediantime", (int64_t)pindex->GetMedianTimePast());
    o.emplace_back("txs", (int)block.vtx.size());
    o.emplace_back("ins", nins);
    o.emplace_back("outs", nouts);
    o.emplace_back("total_out", ValueFromAmount(total_out));
    o.emplace_back("total_size", (int64_t)total_size);
    o.emplace_back("subsidy", ValueFromAmount(subsidy));
    o.emplace_back("totalfee", ValueFromAmount(totalfee));
    o.emplace_back("avgtxsize", (int64_t)(block.vtx.empty() ? 0 : total_size / (int64)block.vtx.size()));
    o.emplace_back("mintxsize", (int64_t)(mintx < 0 ? 0 : mintx));
    o.emplace_back("maxtxsize", (int64_t)maxtx);
    return o;
}

Value getchaintxstats(const Array& params, bool fHelp)
{
    if (fHelp || params.size() > 2)
        throw runtime_error(
            "getchaintxstats [nblocks] [blockhash]\n"
            "Transaction-count statistics over a window ending at the chain\n"
            "tip (or at blockhash). nblocks is capped at 10080 (~a week).");

    CBlockIndex* pindex = pindexBest;
    if (params.size() > 1)
    {
        uint256 h(params[1].get_str());
        auto it = mapBlockIndex.find(h);
        if (it == mapBlockIndex.end())
            throw JSONRPCError(-5, "Block not found");
        pindex = it->second;
    }
    if (!pindex)
        throw JSONRPCError(-8, "No blocks");

    int window = (params.size() > 0) ? params[0].get_int() : std::min(pindex->nHeight, 1440);
    if (window < 1) window = 1;
    if (window > pindex->nHeight) window = pindex->nHeight;
    if (window > 10080) window = 10080;

    CBlockIndex* pstart = pindex;
    for (int i = 0; i < window && pstart->pprev; i++)
        pstart = pstart->pprev;

    int64 windowTx = 0;
    CBlockIndex* p = pindex;
    for (int i = 0; i < window && p && p != pstart; i++)
    {
        CBlock b;
        if (b.ReadFromDisk(p, true))
            windowTx += (int64)b.vtx.size();
        p = p->pprev;
    }
    int64 interval = pindex->GetBlockTime() - pstart->GetBlockTime();

    Object o;
    o.emplace_back("time", (int64_t)pindex->GetBlockTime());
    o.emplace_back("window_final_block_height", pindex->nHeight);
    o.emplace_back("window_block_count", window);
    o.emplace_back("window_tx_count", (int64_t)windowTx);
    o.emplace_back("window_interval", (int64_t)interval);
    o.emplace_back("txrate", interval > 0 ? (double)windowTx / (double)interval : 0.0);
    return o;
}







//
// Call Table
//


// the answer of both: the tip as it is now
static Object TipObject()
{
    Object r;
    r.emplace_back("hash", pindexBest ? pindexBest->GetBlockHash().GetHex() : std::string());
    r.emplace_back("height", nBestHeight);
    return r;
}

Value waitfornewblock(const Array& params, bool fHelp)
{
    if (fHelp || params.size() > 1)
        throw runtime_error(
            "waitfornewblock [timeout]\n"
            "Waits until the tip of the best chain changes, or [timeout] milliseconds have passed (0, the default: no limit of its own).\n"
            "The node waits ten minutes at most, whatever the timeout; call again to keep waiting.\n"
            "Returns {hash, height} of the tip at that moment.");
    return TipObject();
}

Value waitforblockheight(const Array& params, bool fHelp)
{
    if (fHelp || params.size() < 1 || params.size() > 2)
        throw runtime_error(
            "waitforblockheight <height> [timeout]\n"
            "Waits until the best chain is <height> blocks high or higher, or [timeout] milliseconds have passed (0, the\n"
            "default: no limit of its own). The node waits ten minutes at most, whatever the timeout; call again to keep waiting.\n"
            "Returns {hash, height} of the tip at that moment.");
    return TipObject();
}

static const CRPCCommand vRPCCommands[] =
{ //  name                      function                 safe mode?
  //  ------------------------  -----------------------  ----------
    { "help",                   &help,                   true },
    { "stop",                   &stop,                   true },
    { "getblockcount",          &getblockcount,          true },
    { "getbestblockhash",       &getbestblockhash,       true },
    { "waitfornewblock",        &waitfornewblock,        true },
    { "waitforblockheight",     &waitforblockheight,     true },
    { "getconnectioncount",     &getconnectioncount,     true },
    { "getpeerinfo",            &getpeerinfo,            true },
    { "ping",                   &ping,                   true },
    { "getmemoryinfo",          &getmemoryinfo,          true },
    { "getnettotals",           &getnettotals,           true },
    { "setban",                 &setban,                 true },
    { "listbanned",             &listbanned,             true },
    { "clearbanned",            &clearbanned,            true },
    { "addnode",                &addnode,                true },
    { "getaddednodeinfo",       &getaddednodeinfo,       true },
    { "getnodeaddresses",       &getnodeaddresses,       true },
    { "getmempoolentry",        &getmempoolentry,        true },
    { "getmempoolinfo",         &getmempoolinfo,         true },
    { "verifychain",            &verifychain,            true },
    { "invalidateblock",        &invalidateblock,        true },
    { "reconsiderblock",        &reconsiderblock,        true },
    { "disconnectnode",         &disconnectnode,         true },
    { "getdifficulty",          &getdifficulty,          true },
    { "getnetworkhashps",       &getnetworkhashps,       true },
    { "getgenerate",            &getgenerate,            true },
    { "setgenerate",            &setgenerate,            true },
    { "generate",               &generate,               true },
    { "gethashespersec",        &gethashespersec,        true },
    { "getinfo",                &getinfo,                true },
    { "getmininginfo",          &getmininginfo,          true },
    { "getnewaddress",          &getnewaddress,          true },
    { "getaccountaddress",      &getaccountaddress,      true },
    { "setaccount",             &setaccount,             true },
    { "getaccount",             &getaccount,             false },
    { "getaddressesbyaccount",  &getaddressesbyaccount,  true },
    { "sendtoaddress",          &sendtoaddress,          false },
    { "burncoin",               &burncoin,               false },
    { "burnforpartner",         &burnforpartner,         false },
    { "decodeburn",             &decodeburn,             true  },
    { "getreceivedbyaddress",   &getreceivedbyaddress,   false },
    { "getreceivedbyaccount",   &getreceivedbyaccount,   false },
    { "listreceivedbyaddress",  &listreceivedbyaddress,  false },
    { "listreceivedbyaccount",  &listreceivedbyaccount,  false },
    { "backupwallet",           &backupwallet,           true },
    { "keypoolrefill",          &keypoolrefill,          true },
    { "walletpassphrase",       &walletpassphrase,       true },
    { "walletpassphrasechange", &walletpassphrasechange, false },
    { "walletlock",             &walletlock,             true },
    { "encryptwallet",          &encryptwallet,          false },
    { "validateaddress",        &validateaddress,        true },
    { "getbalance",             &getbalance,             false },
    { "move",                   &movecmd,                false },
    { "sendfrom",               &sendfrom,               false },
    { "sendmany",               &sendmany,               false },
    { "addmultisigaddress",     &addmultisigaddress,     false },
    { "getrawmempool",          &getrawmempool,          true },
    { "getblock",               &getblock,               false },
    { "getblockhash",           &getblockhash,           false },
    { "gettransaction",         &gettransaction,         false },
    { "listtransactions",       &listtransactions,       false },
    { "signmessage",            &signmessage,            false },
    { "verifymessage",          &verifymessage,          false },
    { "getwork",                &getwork,                true },
    { "getworkex",              &getworkex,              true },
    { "listaccounts",           &listaccounts,           false },
    { "settxfee",               &settxfee,               false },
    { "setmininput",            &setmininput,            false },
    { "submitblock",            &submitblock,            true },
    { "getblocktemplate",       &getblocktemplate,       true },
    { "getblockheader",         &getblockheader,         false },
    { "getblockchaininfo",      &getblockchaininfo,      true },
    { "getnetworkinfo",         &getnetworkinfo,         true },
    { "getwalletinfo",          &getwalletinfo,          false },
    { "sethdseed",              &sethdseed,              false },
    { "gethdseed",              &gethdseed,              false },
    { "getchaintips",           &getchaintips,           true },
    { "getblockstats",          &getblockstats,          true },
    { "getchaintxstats",        &getchaintxstats,        true },
    { "uptime",                 &uptime,                 true },
    { "exportblocks",           &exportblocks,           true },
    { "estimatefee",            &estimatefee,            true },
    { "getrpcinfo",             &getrpcinfo,             true },
    { "logging",                &logging,                true },

    { "getmetrics",             &getmetrics,             true },
    { "bumpfee",                &bumpfee,                false },
    { "fundrawtransaction",     &fundrawtransaction,     false },
    { "verifywallet",           &verifywallet,           false },
    { "importaddress",          &importaddress,          false },
    { "importpubkey",           &importpubkey,           false },
    { "getwatchonlybalance",    &getwatchonlybalance,    false },
    { "listwatchonlyunspent",   &listwatchonlyunspent,   false },
    { "createauxblock",         &createauxblock,         true },
    { "submitauxblock",         &submitauxblock,         true },
    { "getauxblock",            &getauxblock,            true },
    { "listsinceblock",         &listsinceblock,         false },
    { "dumpprivkey",            &dumpprivkey,            false },
    { "importprivkey",          &importprivkey,          false },
    { "listunspent",            &listunspent,            false },
    { "abandontransaction",     &abandontransaction,     false },
    { "lockunspent",            &lockunspent,            false },
    { "listlockunspent",        &listlockunspent,        false },
    { "dumpwallet",             &dumpwallet,             true },
    { "exportwalletencrypted",  &exportwalletencrypted,  false },
    { "importwalletencrypted",  &importwalletencrypted,  false },
    { "importwallet",           &importwallet,           false },
    { "getrawchangeaddress",    &getrawchangeaddress,    true },
    { "getrawtransaction",      &getrawtransaction,      false },
    { "gettxout",               &gettxout,               false },
    { "gettxoutsetinfo",        &gettxoutsetinfo,        true },
    { "createrawtransaction",   &createrawtransaction,   false },
    { "decoderawtransaction",   &decoderawtransaction,   false },
    { "signrawtransaction",     &signrawtransaction,     false },
    { "sendrawtransaction",     &sendrawtransaction,     false },
    { "testmempoolaccept",      &testmempoolaccept,      false },
    { "prioritisetransaction",  &prioritisetransaction,  false },
};

CRPCTable::CRPCTable()
{
    unsigned int vcidx;
    for (vcidx = 0; vcidx < (sizeof(vRPCCommands) / sizeof(vRPCCommands[0])); vcidx++)
    {
        const CRPCCommand *pcmd;

        pcmd = &vRPCCommands[vcidx];
        mapCommands[pcmd->name] = pcmd;
    }
}

const CRPCCommand *CRPCTable::operator[](string name) const
{
    auto it = mapCommands.find(name);
    if (it == mapCommands.end())
        return nullptr;
    return (*it).second;
}

//
// HTTP protocol
//
// This ain't Apache.  We're just using HTTP header for the length field
// and to be compatible with other JSON-RPC implementations.
//

string HTTPPost(const string& strMsg, const map<string,string>& mapRequestHeaders)
{
    ostringstream s;
    s << "POST / HTTP/1.1\r\n"
      << "User-Agent: corgicoin-json-rpc/" << FormatFullVersion() << "\r\n"
      << "Host: 127.0.0.1\r\n"
      << "Content-Type: application/json\r\n"
      << "Content-Length: " << strMsg.size() << "\r\n"
      << "Connection: close\r\n"
      << "Accept: application/json\r\n";
    for (const auto& item : mapRequestHeaders)
        s << item.first << ": " << item.second << "\r\n";
    s << "\r\n" << strMsg;

    return s.str();
}

string rfc1123Time()
{
    char buffer[64];
    time_t now;
    time(&now);
    struct tm tmNow;
#ifdef WIN32
    gmtime_s(&tmNow, &now);
#else
    gmtime_r(&now, &tmNow);
#endif
    struct tm* now_gmt = &tmNow;
    string locale(setlocale(LC_TIME, nullptr));
    setlocale(LC_TIME, "C"); // we want posix (aka "C") weekday/month strings
    strftime(buffer, sizeof(buffer), "%a, %d %b %Y %H:%M:%S +0000", now_gmt);
    setlocale(LC_TIME, locale.c_str());
    return string(buffer);
}

static string HTTPReply(int nStatus, const string& strMsg, bool keepalive)
{
    if (nStatus == 401)
        return strprintf("HTTP/1.0 401 Authorization Required\r\n"
            "Date: %s\r\n"
            "Server: corgicoin-json-rpc/%s\r\n"
            "WWW-Authenticate: Basic realm=\"jsonrpc\"\r\n"
            "Content-Type: text/html\r\n"
            "Content-Length: 296\r\n"
            "\r\n"
            "<!DOCTYPE HTML PUBLIC \"-//W3C//DTD HTML 4.01 Transitional//EN\"\r\n"
            "\"http://www.w3.org/TR/1999/REC-html401-19991224/loose.dtd\">\r\n"
            "<HTML>\r\n"
            "<HEAD>\r\n"
            "<TITLE>Error</TITLE>\r\n"
            "<META HTTP-EQUIV='Content-Type' CONTENT='text/html; charset=ISO-8859-1'>\r\n"
            "</HEAD>\r\n"
            "<BODY><H1>401 Unauthorized.</H1></BODY>\r\n"
            "</HTML>\r\n", rfc1123Time().c_str(), FormatFullVersion().c_str());
    const char *cStatus;
         if (nStatus == 200) cStatus = "OK";
    else if (nStatus == 400) cStatus = "Bad Request";
    else if (nStatus == 403) cStatus = "Forbidden";
    else if (nStatus == 404) cStatus = "Not Found";
    else if (nStatus == 413) cStatus = "Request Entity Too Large";
    else if (nStatus == 431) cStatus = "Request Header Fields Too Large";
    else if (nStatus == 503) cStatus = "Service Unavailable";
    else if (nStatus == 500) cStatus = "Internal Server Error";
    else cStatus = "";
    return strprintf(
            "HTTP/1.1 %d %s\r\n"
            "Date: %s\r\n"
            "Connection: %s\r\n"
            "Content-Length: %d\r\n"
            "Content-Type: application/json\r\n"
            "Server: corgicoin-json-rpc/%s\r\n"
            "\r\n"
            "%s",
        nStatus,
        cStatus,
        rfc1123Time().c_str(),
        keepalive ? "keep-alive" : "close",
        strMsg.size(),
        FormatFullVersion().c_str(),
        strMsg.c_str());
}

int ReadHTTPStatus(std::basic_istream<char>& stream, int &proto)
{
    string str;
    getline(stream, str);
    vector<string> vWords;
    ParseString(str, ' ', vWords);
    if (vWords.size() < 2)
        return 500;
    proto = 0;
    const char *ver = strstr(str.c_str(), "HTTP/1.");
    if (ver != nullptr)
        proto = atoi(ver+7);
    return atoi(vWords[1].c_str());
}

int ReadHTTPHeader(std::basic_istream<char>& stream, map<string, string>& mapHeadersRet)
{
    int nLen = 0;
    while(true)
    {
        string str;
        std::getline(stream, str);
        if (str.empty() || str == "\r")
            break;
        string::size_type nColon = str.find(":");
        if (nColon != string::npos)
        {
            string strHeader = ToLower(TrimString(str.substr(0, nColon)));
            string strValue = TrimString(str.substr(nColon+1));
            mapHeadersRet[strHeader] = strValue;
            if (strHeader == "content-length")
                nLen = atoi(strValue.c_str());
        }
    }
    return nLen;
}

int ReadHTTP(std::basic_istream<char>& stream, map<string, string>& mapHeadersRet, string& strMessageRet)
{
    mapHeadersRet.clear();
    strMessageRet = "";

    // Read status
    int nProto = 0;
    int nStatus = ReadHTTPStatus(stream, nProto);

    // Read header
    int nLen = ReadHTTPHeader(stream, mapHeadersRet);
    if (nLen < 0 || nLen > static_cast<int>(MAX_SIZE))
        return 500;

    // Read message
    if (nLen > 0)
    {
        vector<char> vch(nLen);
        stream.read(&vch[0], nLen);
        strMessageRet = string(vch.begin(), vch.end());
    }

    string sConHdr = mapHeadersRet["connection"];

    if ((sConHdr != "close") && (sConHdr != "keep-alive"))
    {
        if (nProto >= 1)
            mapHeadersRet["connection"] = "keep-alive";
        else
            mapHeadersRet["connection"] = "close";
    }

    return nStatus;
}

// ---- Reading a request on the server side -----------------------------------------------------------------
// A request is read before the caller has proved who it is, so every part of it is bounded: the length of a line,
// the number of header lines, the size of the body (checked only after the login, and only then allocated) and,
// with the socket timeout set in ThreadRPCServer3, the time any of it may take.
static const size_t MAX_HTTP_LINE = 8192;
static const int MAX_HTTP_HEADERS = 100;

// Next line without its newline (and a trailing carriage return). false: end of stream, or longer than nMax
// (str.size() == nMax then).
static bool GetLineLimited(std::istream& stream, string& str, size_t nMax)
{
    str.clear();
    char c;
    while (stream.get(c))
    {
        if (c == '\n')
        {
            if (!str.empty() && str.back() == '\r')
                str.pop_back();
            return true;
        }
        if (str.size() >= nMax)
            return false;
        str += c;
    }
    return false;
}

// Reads the request line and the headers. Returns 200 when they were read, 400 for something that is not a request,
// 431 for lines or a header count over the limit, 0 when the peer went away (nothing to answer).
// nLenRet is the Content-Length, 0 if none; a value that is not a plain non-negative number is a 400.
static int ReadHTTPRequestHead(std::istream& stream, map<string, string>& mapHeadersRet, int& nProtoRet, int64_t& nLenRet)
{
    mapHeadersRet.clear();
    nProtoRet = 0;
    nLenRet = 0;

    string strRequestLine;
    if (!GetLineLimited(stream, strRequestLine, MAX_HTTP_LINE))
        return strRequestLine.size() >= MAX_HTTP_LINE ? 431 : 0;
    vector<string> vWords;
    ParseString(strRequestLine, ' ', vWords);
    if (vWords.size() < 2)
        return 400;
    const char* ver = strstr(strRequestLine.c_str(), "HTTP/1.");
    if (ver != nullptr)
        nProtoRet = atoi(ver + 7);

    for (int nHeaders = 0;; nHeaders++)
    {
        string str;
        if (!GetLineLimited(stream, str, MAX_HTTP_LINE))
            return str.size() >= MAX_HTTP_LINE ? 431 : 0;
        if (str.empty())
            return 200;
        if (nHeaders >= MAX_HTTP_HEADERS)
            return 431;
        string::size_type nColon = str.find(":");
        if (nColon == string::npos)
            continue;
        string strHeader = ToLower(TrimString(str.substr(0, nColon)));
        string strValue = TrimString(str.substr(nColon + 1));
        mapHeadersRet[strHeader] = strValue;
        if (strHeader == "content-length")
        {
            if (strValue.empty() || strValue.size() > 18 || strValue.find_first_not_of("0123456789") != string::npos)
                return 400;
            nLenRet = strtoll(strValue.c_str(), nullptr, 10);
        }
    }
}

bool HTTPAuthorized(map<string, string>& mapHeaders)
{
    string strAuth = mapHeaders["authorization"];
    if (strAuth.substr(0,6) != "Basic ")
        return false;
    string strUserPass64 = TrimString(strAuth.substr(6));
    string strUserPass = DecodeBase64(strUserPass64);
    bool fOk = fRPCStaticLogin && TimingResistantEqual(strUserPass, strRPCUserColonPass);
    size_t nColon = strUserPass.find(':');
    if (nColon != std::string::npos)
    {
        const std::string strUser = strUserPass.substr(0, nColon), strPass = strUserPass.substr(nColon + 1);
        for (const RPCAuthEntry& e : vRPCAuth)   // every entry is tried, so the time does not say which user names exist
        {
            bool fUser = TimingResistantEqual(strUser, e.user);
            bool fHash = TimingResistantEqual(HexOfHMACSHA256(e.salt, strPass), e.hash);
            fOk |= (fUser && fHash);
        }
    }
    return fOk;
}

//
// JSON-RPC protocol.  CorgiCoin speaks version 1.0 for maximum compatibility,
// but uses JSON-RPC 1.1/2.0 standards for parts of the 1.0 standard that were
// unspecified (HTTP errors and contents of 'error').
//
// 1.0 spec: http://json-rpc.org/wiki/specification
// 1.2 spec: http://groups.google.com/group/json-rpc/web/json-rpc-over-http
// http://www.codeproject.com/KB/recipes/JSON_Spirit.aspx
//

string JSONRPCRequest(const string& strMethod, const Array& params, const Value& id)
{
    Object request;
    request.emplace_back("method", strMethod);
    request.emplace_back("params", params);
    request.emplace_back("id", id);
    return write_string(Value(request), false) + "\n";
}

Object JSONRPCReplyObj(const Value& result, const Value& error, const Value& id)
{
    Object reply;
    if (error.type() != null_type)
        reply.emplace_back("result", Value::null);
    else
        reply.emplace_back("result", result);
    reply.emplace_back("error", error);
    reply.emplace_back("id", id);
    return reply;
}

string JSONRPCReply(const Value& result, const Value& error, const Value& id)
{
    Object reply = JSONRPCReplyObj(result, error, id);
    return write_string(Value(reply), false) + "\n";
}

void ErrorReply(std::ostream& stream, const Object& objError, const Value& id)
{
    // Send error reply from json-rpc error object
    int nStatus = 500;
    int code = find_value(objError, "code").get_int();
    if (code == -32600) nStatus = 400;
    else if (code == -32601) nStatus = 404;
    string strReply = JSONRPCReply(Value::null, objError, id);
    stream << HTTPReply(nStatus, strReply, false) << std::flush;
}

// "10.0.0.0/8" or "fd00::/8": is the address inside the subnet? A prefix that does not parse, or is longer than the
// address, matches nothing.
bool AddressInSubnet(const boost::asio::ip::address& address, const string& strSubnet)
{
    const string::size_type nSlash = strSubnet.find('/');
    boost::system::error_code ec;
    const boost::asio::ip::address net = boost::asio::ip::make_address(strSubnet.substr(0, nSlash), ec);
    if (ec || net.is_v4() != address.is_v4())
        return false;
    const string strBits = strSubnet.substr(nSlash + 1);
    if (strBits.empty() || strBits.size() > 3 || strBits.find_first_not_of("0123456789") != string::npos)
        return false;
    const unsigned int nBits = static_cast<unsigned int>(atoi(strBits.c_str()));
    std::vector<unsigned char> a, b;
    if (address.is_v4())
    {
        auto x = address.to_v4().to_bytes(), y = net.to_v4().to_bytes();
        a.assign(x.begin(), x.end());
        b.assign(y.begin(), y.end());
    }
    else
    {
        auto x = address.to_v6().to_bytes(), y = net.to_v6().to_bytes();
        a.assign(x.begin(), x.end());
        b.assign(y.begin(), y.end());
    }
    if (nBits > a.size() * 8)
        return false;
    for (unsigned int i = 0; i < nBits; i++)
        if (((a[i / 8] ^ b[i / 8]) >> (7 - i % 8)) & 1)
            return false;
    return true;
}

bool ClientAllowed(const boost::asio::ip::address& address)
{
    // Make sure that IPv4-compatible and IPv4-mapped IPv6 addresses are treated as IPv4 addresses
    if (address.is_v6()
     && address.to_v6().is_v4_mapped())
        return ClientAllowed(boost::asio::ip::make_address_v4(boost::asio::ip::v4_mapped, address.to_v6()));

    if (address == asio::ip::address_v4::loopback()
     || address == asio::ip::address_v6::loopback()
     || (address.is_v4()
         // Check whether IPv4 addresses match 127.0.0.0/8 (loopback subnet)
      && (address.to_v4().to_uint() & 0xff000000) == 0x7f000000))
        return true;

    const string strAddress = address.to_string();
    const vector<string>& vAllow = GetMultiArgs("-rpcallowip");
    for (string strAllow : vAllow)
        if (strAllow.find('/') != string::npos ? AddressInSubnet(address, strAllow) : WildcardMatch(strAddress, strAllow))
            return true;
    return false;
}

//
// IOStream device that speaks SSL but can also speak non-SSL
//
// A time in milliseconds that the thread reading a connection sets and the one looking for stalled connections reads. (The stream keeps a
// copy of its device, so it has to be copyable: the copy is made before either thread uses it.)
struct AtomicMillis {
    std::atomic<int64> n{0};
    AtomicMillis() {}
    AtomicMillis(const AtomicMillis& o) : n(o.n.load()) {}
    AtomicMillis& operator=(const AtomicMillis& o) { n.store(o.n.load()); return *this; }
    int64 get() const { return n.load(); }
    void set(int64 v) { n.store(v); }
};

template <typename Protocol>
class SSLIOStreamDevice : public iostreams::device<iostreams::bidirectional> {
public:
    SSLIOStreamDevice(asio::ssl::stream<typename Protocol::socket> &streamIn, bool fUseSSLIn) : stream(streamIn)
    {
        fUseSSL = fUseSSLIn;
        fNeedHandshake = fUseSSLIn;
    }

    void handshake(ssl::stream_base::handshake_type role)
    {
        if (!fNeedHandshake) return;
        fNeedHandshake = false;
        stream.handshake(role);
    }
    // Give up on a read that gets nothing for this long (0: wait for ever). SO_RCVTIMEO does not do it: asio turns a
    // synchronous read that would block into poll() with no time limit, so the wait is made here, before the read.
    void set_timeout(int nSecondsIn) { nTimeoutSeconds.set(nSecondsIn); }
    // A request has this long, from its first byte to its last, in all: three times the no-progress timeout. Without it a
    // client sending one byte every few seconds was never idle for long enough to be cut off, and kept a connection slot.
    void begin_request() { nRequestDeadline.set(0); }

    // With TLS the wait cannot be cut short by the poll() below (decrypted bytes may be waiting inside the TLS layer, and so may
    // a whole record that is not decrypted yet), so a read of that kind is timed from outside: a thread that finds connections
    // blocked for too long shuts them down (RPCAbortStalledConnections). That covers a client that connects and says nothing
    // (the handshake waits for it as a read does), one that stops half way through a record, and one that sends a byte at a time.
    bool stalled(int64 nNow) const
    {
        const int64 nSince = nBlockedSince.get();
        const int64 nSeconds = nTimeoutSeconds.get();
        if (nSince == 0 || nSeconds <= 0)
            return false;
        const int64 nRequest = nRequestDeadline.get();
        return nNow - nSince > nSeconds * 1000 || (nRequest != 0 && nNow > nRequest);
    }

    std::streamsize read(char* s, std::streamsize n)
    {
        // (cleared on every way out, an exception included)
        struct Blocked {
            AtomicMillis& since;
            Blocked(AtomicMillis& sinceIn, bool fOn) : since(sinceIn) { if (fOn) since.set(GetTimeMillis()); }
            ~Blocked() { since.set(0); }
        } blocked(nBlockedSince, fUseSSL);
        handshake(ssl::stream_base::server); // HTTPS servers read first
        const int nTimeout = static_cast<int>(nTimeoutSeconds.get());
        if (nTimeout > 0 && !fUseSSL)
        {
            // (With TLS the decrypted bytes may already be waiting inside the TLS layer, where poll() cannot see them.)
            // The wait is cut into short slices that look at fShutdown: on Windows, shutdown() from another thread
            // (RPCAbortConnections) does not wake a select() on the socket, so an idle keep-alive client held the node
            // for the whole timeout at exit.
            int64 nDeadline = GetTimeMillis() + (int64)nTimeout * 1000;
            if (nRequestDeadline.get() != 0)
                nDeadline = std::min(nDeadline, nRequestDeadline.get());
            int nReady = 0;
            while (nReady == 0)
            {
                if (fShutdown)
                    return -1;
                const int64 nLeft = nDeadline - GetTimeMillis();
                if (nLeft <= 0)
                    return -1;       // end of stream: the caller treats the connection as finished
                const int nSliceMs = (int)std::min<int64>(nLeft, 250);
#ifdef WIN32
                // (select, not WSAPoll: WSAPoll needs Windows Vista, and this is built for XP: _WIN32_WINNT in compat.h. One socket
                // in the set is far below the limit of a set, whatever the number of connections.)
                fd_set fdsRead;
                FD_ZERO(&fdsRead);
                FD_SET(stream.next_layer().native_handle(), &fdsRead);
                struct timeval tv = { 0, nSliceMs * 1000 };
                nReady = select(0, &fdsRead, nullptr, nullptr, &tv);
#else
                struct pollfd pfd = { stream.next_layer().native_handle(), POLLIN, 0 };
                nReady = poll(&pfd, 1, nSliceMs);
#endif
            }
        }
        const std::streamsize nRead = fUseSSL ? stream.read_some(asio::buffer(s, n)) : stream.next_layer().read_some(asio::buffer(s, n));
        if (nRead > 0 && nRequestDeadline.get() == 0 && nTimeout > 0)
            nRequestDeadline.set(GetTimeMillis() + (int64)nTimeout * 3000);
        return nRead;
    }
    std::streamsize write(const char* s, std::streamsize n)
    {
        handshake(ssl::stream_base::client); // HTTPS clients write first
        if (fUseSSL) return asio::write(stream, asio::buffer(s, n));
        return asio::write(stream.next_layer(), asio::buffer(s, n));
    }
    bool connect(const std::string& server, const std::string& port)
    {
        asio::io_context ioc;
        ip::tcp::resolver resolver(ioc);
        auto endpoint_iterator = resolver.resolve(server.c_str(), port.c_str());
        decltype(endpoint_iterator) end;
        boost::system::error_code error = asio::error::host_not_found;
        for (const auto& ep : endpoint_iterator)
        {
            stream.lowest_layer().close();
            stream.lowest_layer().connect(ep, error);
            if (!error)
                break;
        }
        if (error)
            return false;
        return true;
    }

private:
    bool fNeedHandshake;
    bool fUseSSL;
    AtomicMillis nTimeoutSeconds;
    AtomicMillis nRequestDeadline;   // 0: no request has started
    AtomicMillis nBlockedSince;      // TLS only: when the read now waiting began; 0 when none is
    asio::ssl::stream<typename Protocol::socket>& stream;
};

// -rpcunixsocket: not on Windows
#if defined(BOOST_ASIO_HAS_LOCAL_SOCKETS) && !defined(WIN32)
#define RPC_UNIX_SOCKET 1
#endif

static std::string PeerName(const ip::tcp::endpoint& peer) { return peer.address().to_string(); }
#ifdef RPC_UNIX_SOCKET
static std::string PeerName(const asio::local::stream_protocol::endpoint&) { return "unix socket"; }
#endif

// the path -rpcunixsocket names, a relative one inside the data directory; empty without the option
static std::string RPCSocketPath()
{
    const std::string str = GetArg("-rpcunixsocket", "");
    if (str.empty())
        return str;
    const std::filesystem::path path(str);
    return path.is_absolute() ? str : (std::filesystem::path(GetDataDir()) / path).string();
}

class AcceptedConnection
{
public:
    virtual ~AcceptedConnection() = default;

    virtual std::iostream& stream() = 0;
    virtual std::string peer_address_to_string() const = 0;
    virtual void close() = 0;
    /** Give up on a read or write that makes no progress for this many seconds (0: wait forever). */
    virtual void set_timeout(int nSeconds) = 0;
    /** The next bytes start a new request: its overall time limit starts with the first of them. */
    virtual void begin_request() = 0;
    /** Make a read blocked on this connection in another thread return. Safe to call from any thread. */
    virtual void abort() = 0;
    /** A read that has waited longer than the timeout allows (see SSLIOStreamDevice::stalled). Safe to call from any thread. */
    virtual bool stalled(int64 nNow) = 0;
};

template <typename Protocol>
class AcceptedConnectionImpl : public AcceptedConnection
{
public:
    AcceptedConnectionImpl(
            boost::asio::any_io_executor executor,
            ssl::context &context,
            bool fUseSSL) :
        sslStream(executor, context),
        _d(sslStream, fUseSSL),
        _stream(_d)
    {
    }

    virtual std::iostream& stream() override
    {
        return _stream;
    }

    virtual std::string peer_address_to_string() const override
    {
        return PeerName(peer);
    }

    virtual void close() override
    {
        _stream.close();
    }

    virtual void set_timeout(int nSeconds) override
    {
        // the stream holds its own copy of the device: set it there
        _stream->set_timeout(nSeconds);
    }

    virtual void begin_request() override
    {
        _stream->begin_request();
    }

    virtual bool stalled(int64 nNow) override
    {
        return _stream->stalled(nNow);
    }

    virtual void abort() override
    {
        // shutdown(2) on the descriptor wakes a blocked read_some with end-of-stream; the socket object itself
        // is not touched, so the handler thread that owns it can go on using it
        boost::system::error_code ec;
        sslStream.lowest_layer().shutdown(asio::socket_base::shutdown_both, ec);
    }

    typename Protocol::endpoint peer;
    asio::ssl::stream<typename Protocol::socket> sslStream;

private:
    SSLIOStreamDevice<Protocol> _d;
    iostreams::stream< SSLIOStreamDevice<Protocol> > _stream;
};

void ThreadRPCServer(void* parg)
{
    IMPLEMENT_RANDOMIZE_STACK(ThreadRPCServer(parg));

    // Make this thread recognisable as the RPC listener
    RenameThread("corgicoin-rpclist");

    try
    {
        vnThreadsRunning[static_cast<int>(ThreadId::RpcListener)]++;
        ThreadRPCServer2(parg);
        vnThreadsRunning[static_cast<int>(ThreadId::RpcListener)]--;
    }
    catch (std::exception& e) {
        vnThreadsRunning[static_cast<int>(ThreadId::RpcListener)]--;
        PrintException(&e, "ThreadRPCServer()");
    } catch (...) {
        vnThreadsRunning[static_cast<int>(ThreadId::RpcListener)]--;
        PrintException(nullptr, "ThreadRPCServer()");
    }
    LogPrintf("ThreadRPCServer exited\n");
}

// Forward declaration required for RPCListen
template <typename Protocol>
static void RPCAcceptHandler(std::shared_ptr< basic_socket_acceptor<Protocol> > acceptor,
                             ssl::context& context,
                             bool fUseSSL,
                             AcceptedConnection* conn,
                             const boost::system::error_code& error);

/**
 * Sets up I/O resources to accept and handle a new connection.
 */
template <typename Protocol>
static void RPCListen(std::shared_ptr< basic_socket_acceptor<Protocol> > acceptor,
                   ssl::context& context,
                   const bool fUseSSL)
{
    // Accept connection
    AcceptedConnectionImpl<Protocol>* conn = new AcceptedConnectionImpl<Protocol>(acceptor->get_executor(), context, fUseSSL);

    acceptor->async_accept(
            conn->sslStream.lowest_layer(),
            conn->peer,
            [acceptor, &context, fUseSSL, conn](const boost::system::error_code& error) {
                RPCAcceptHandler<Protocol>(acceptor, context, fUseSSL, conn, error);
            });
}

/**
 * Accept and handle incoming connection.
 */
template <typename Protocol>
static void RPCAcceptHandler(std::shared_ptr< basic_socket_acceptor<Protocol> > acceptor,
                             ssl::context& context,
                             const bool fUseSSL,
                             AcceptedConnection* conn,
                             const boost::system::error_code& error)
{
    vnThreadsRunning[static_cast<int>(ThreadId::RpcListener)]++;

    // A failed accept is logged (at most every 10 seconds, with how many failed since). When the process or the system is
    // out of file descriptors or memory, accepting again at once only fails again at once: wait a little first, so the
    // listener does not spin a core while the descriptors are in use.
    if (error && error != asio::error::operation_aborted)
    {
        static int64 nLastLog = 0;
        static int nSinceLog = 0;
        nSinceLog++;
        if (GetTime() - nLastLog >= 10)
        {
            LogPrintf("RPC accept failed: %s (%d since the last message)\n", error.message().c_str(), nSinceLog);
            nLastLog = GetTime();
            nSinceLog = 0;
        }
        if (error == asio::error::no_descriptors || error == asio::error::no_buffer_space || error == asio::error::no_memory
         || error == boost::system::errc::too_many_files_open_in_system)
            Sleep(100);
    }

    // Start accepting new connections again, except when we're canceled or our socket is closed.
    if (error != asio::error::operation_aborted
     && acceptor->is_open())
        RPCListen(acceptor, context, fUseSSL);

    AcceptedConnectionImpl<ip::tcp>* tcp_conn = dynamic_cast< AcceptedConnectionImpl<ip::tcp>* >(conn);

    if (error)
    {
        delete conn;
    }

    // Restrict callers by IP.  It is important to
    // do this before starting client thread, to filter out
    // certain DoS and misbehaving clients.
    else if (tcp_conn
          && !ClientAllowed(tcp_conn->peer.address()))
    {
        // Only send a 403 if we're not using SSL to prevent a DoS during the SSL handshake.
        if (!fUseSSL)
            conn->stream() << HTTPReply(403, "", false) << std::flush;
        delete conn;
    }

    // Each connection has a thread of its own, so the number of them is limited: past it the caller is told to come
    // back later instead of the process running out of threads and memory
    // (counted when accepted, not when the handler thread starts, so a burst of connections cannot get past it)
    else if (nRPCConnectionsOpen >= GetArg("-rpcmaxconnections", 64))
    {
        if (!fUseSSL)
            conn->stream() << HTTPReply(503, "", false) << std::flush;
        delete conn;
    }

    // start HTTP client thread
    else
    {
        nRPCConnectionsOpen++;
        if (!CreateThread(ThreadRPCServer3, conn)) {
            LogPrintf("Failed to create RPC server client thread\n");
            delete conn;
            nRPCConnectionsOpen--;
        }
    }

    vnThreadsRunning[static_cast<int>(ThreadId::RpcListener)]--;
}

void ThreadRPCServer2(void* parg)
{
    LogPrintf("ThreadRPCServer started\n");

    strRPCUserColonPass = mapArgs["-rpcuser"] + ":" + mapArgs["-rpcpassword"];
    vRPCAuth.clear();
    if (mapMultiArgs.count("-rpcauth"))
        for (const std::string& strAuth : GetMultiArgs("-rpcauth"))
        {
            if (!AddRPCAuth(strAuth))
            {
                uiInterface.ThreadSafeMessageBox(_("-rpcauth is <user>:<salt>$<hash>, the hash being 64 hex digits (contrib/rpcauth.py makes one)"),
                    _("Error"), CClientUIInterface::OK | CClientUIInterface::MODAL);
                StartShutdown(1);
                return;
            }
        }
    mapRPCWhitelist.clear();
    if (mapMultiArgs.count("-rpcwhitelist"))
        for (const std::string& strList : mapMultiArgs["-rpcwhitelist"])
        {
            if (!AddRPCWhitelist(strList))
            {
                uiInterface.ThreadSafeMessageBox(_("-rpcwhitelist is <user>:<method>,<method>..."),
                    _("Error"), CClientUIInterface::OK | CClientUIInterface::MODAL);
                StartShutdown(1);
                return;
            }
        }
    fRPCStaticLogin = mapArgs["-rpcpassword"] != "";
    if (mapArgs["-rpcpassword"] == "" && mapArgs["-rpcuser"] == "" && vRPCAuth.empty() && GetBoolArg("-rpccookie", true)) // -norpccookie is -rpccookie=0
    {
        if (!GenerateAuthCookie(strRPCUserColonPass))
        {
            uiInterface.ThreadSafeMessageBox(strprintf(_("Could not write the RPC cookie file %s"), GetCookiePath().string().c_str()),
                _("Error"), CClientUIInterface::OK | CClientUIInterface::MODAL);
            StartShutdown(1);
            return;
        }
        LogPrintf("ThreadRPCServer: no rpcuser or rpcpassword set, authenticating with the cookie in %s\n", GetCookiePath().string().c_str());
        fRPCStaticLogin = true;
    }
    else if (mapArgs["-rpcpassword"] == "" && vRPCAuth.empty())
    {
        unsigned char rand_pwd[32];
        GetRandBytes(rand_pwd, 32);
        string strWhatAmI = "To use corgicoind";
        if (mapArgs.count("-server"))
            strWhatAmI = strprintf(_("To use the %s option"), "\"-server\"");
        else if (mapArgs.count("-daemon"))
            strWhatAmI = strprintf(_("To use the %s option"), "\"-daemon\"");
        uiInterface.ThreadSafeMessageBox(strprintf(
            _("%s, you must set a rpcpassword in the configuration file:\n %s\n"
              "It is recommended you use the following random password:\n"
              "rpcuser=corgicoinrpc\n"
              "rpcpassword=%s\n"
              "(you do not need to remember this password)\n"
              "If the file does not exist, create it with owner-readable-only file permissions.\n"),
                strWhatAmI.c_str(),
                GetConfigFile().string().c_str(),
                EncodeBase58(&rand_pwd[0],&rand_pwd[0]+32).c_str()),
            _("Error"), CClientUIInterface::OK | CClientUIInterface::MODAL);
        StartShutdown(1);
        return;
    }

    // The password that ships in contrib/corgicoin.conf.example is public: serving with it is serving with none
    if (mapArgs["-rpcpassword"] == "CHANGE_THIS_PASSWORD")
    {
        uiInterface.ThreadSafeMessageBox(strprintf(
            _("The rpcpassword in %s is the example value from corgicoin.conf.example. Anyone who has read the documentation "
              "can log in with it. Set your own (a long random one), and restart."), GetConfigFile().string().c_str()),
            _("Error"), CClientUIInterface::OK | CClientUIInterface::MODAL);
        StartShutdown(1);
        return;
    }
    if (mapArgs["-rpcpassword"].size() < 16)
        LogPrintf("ThreadRPCServer WARNING: the rpcpassword is shorter than 16 characters\n");

    // A -rpcwhitelist line for a user that cannot log in restricts nobody: most likely a typo in the name, leaving the
    // user it was meant for able to call everything
    {
        std::set<std::string> setLogins;
        setLogins.insert(mapArgs["-rpcuser"]);
        setLogins.insert(COOKIE_USER);
        for (const RPCAuthEntry& e : vRPCAuth)
            setLogins.insert(e.user);
        for (const auto& entry : mapRPCWhitelist)
            if (!setLogins.count(entry.first))
                LogPrintf("ThreadRPCServer WARNING: -rpcwhitelist names the user %s, which has no login (not the rpcuser, nor any -rpcauth user)\n",
                          entry.first.c_str());
    }

    // '#' starts a comment anywhere on a line of the config file, so "rpcpassword=ab#cd" is the password "ab" and
    // nothing says so. Refuse to run on a password that was cut short without the operator knowing.
    {
        std::ifstream streamConfig(GetConfigFile().string());
        string strLine;
        while (std::getline(streamConfig, strLine))
        {
            string::size_type nStart = strLine.find_first_not_of(" \t");
            if (nStart == string::npos || strLine.compare(nStart, 11, "rpcpassword") != 0)
                continue;
            string::size_type nEq = strLine.find_first_not_of(" \t", nStart + 11);
            if (nEq != string::npos && strLine[nEq] == '=' && strLine.find('#', nEq) != string::npos)
            {
                uiInterface.ThreadSafeMessageBox(strprintf(
                    _("The rpcpassword line in %s contains '#', which starts a comment: the password is cut off at it, so "
                      "the node would use a shorter one than you wrote. Use a password without '#'."),
                    GetConfigFile().string().c_str()),
                    _("Error"), CClientUIInterface::OK | CClientUIInterface::MODAL);
                StartShutdown(1);
                return;
            }
        }
    }

    const bool fUseSSL = GetBoolArg("-rpcssl");

    asio::io_context io_service;

    ssl::context context(ssl::context::sslv23);
    if (fUseSSL)
    {
        // TLS 1.2 and later only: SSLv3, TLS 1.0 and 1.1 are broken or deprecated
        context.set_options(ssl::context::no_sslv2 | ssl::context::no_sslv3 | ssl::context::no_tlsv1 | ssl::context::no_tlsv1_1);

        std::filesystem::path pathCertFile(GetArg("-rpcsslcertificatechainfile", "server.cert"));
        if (!pathCertFile.is_absolute()) pathCertFile = std::filesystem::path(GetDataDir()) / pathCertFile;
        if (std::filesystem::exists(pathCertFile)) context.use_certificate_chain_file(pathCertFile.string());
        else LogPrintf("ThreadRPCServer ERROR: missing server certificate file %s\n", pathCertFile.string().c_str());

        std::filesystem::path pathPKFile(GetArg("-rpcsslprivatekeyfile", "server.pem"));
        if (!pathPKFile.is_absolute()) pathPKFile = std::filesystem::path(GetDataDir()) / pathPKFile;
        if (std::filesystem::exists(pathPKFile)) context.use_private_key_file(pathPKFile.string(), ssl::context::pem);
        else LogPrintf("ThreadRPCServer ERROR: missing server private key file %s\n", pathPKFile.string().c_str());

        string strCiphers = GetArg("-rpcsslciphers", "TLSv1+HIGH:!SSLv2:!aNULL:!eNULL:!AH:!3DES:@STRENGTH");
        SSL_CTX_set_cipher_list(context.native_handle(), strCiphers.c_str());
    }

    // Where to listen. With -rpcbind (repeatable) exactly those addresses; without it, the addresses of a
    // dual IPv6/IPv4 socket: loopback only, unless -rpcallowip is given, which has always meant every interface
    vector<asio::ip::address> vBind;
    for (const string& strBind : GetMultiArgs("-rpcbind"))
    {
        boost::system::error_code ecBind;
        asio::ip::address addr = asio::ip::make_address(strBind, ecBind);
        if (ecBind)
        {
            uiInterface.ThreadSafeMessageBox(strprintf(_("Invalid -rpcbind address: %s (it must be an IP address, not a name)"), strBind.c_str()),
                                 _("Error"), CClientUIInterface::OK | CClientUIInterface::MODAL);
            StartShutdown(1);
            return;
        }
        vBind.push_back(addr);
    }
    const bool loopback = vBind.empty() && !mapArgs.count("-rpcallowip");
    if (vBind.empty() && !loopback)
        LogPrintf("ThreadRPCServer WARNING: -rpcallowip is set and -rpcbind is not, so the RPC port is open on every network interface "
                  "(only the -rpcallowip addresses are served, but the port is reachable). Add -rpcbind=<address> to listen on one.\n");
    asio::ip::address bindAddress = loopback ? asio::ip::address_v6::loopback() : asio::ip::address_v6::any();
    ip::tcp::endpoint endpoint(bindAddress, GetArg("-rpcport", DefaultRPCPort()));

    boost::signals2::signal<void ()> StopRequests;

    try
    {
        auto ListenOn = [&](const asio::ip::address& addr, bool fV6Only, boost::system::error_code& v6OnlyError) {
            endpoint.address(addr);
            std::shared_ptr<ip::tcp::acceptor> acceptor = std::make_shared<ip::tcp::acceptor>(io_service);
            acceptor->open(endpoint.protocol());
#ifndef WIN32
            // Rebind at once after a restart, while old connections are in TIME_WAIT. On Windows SO_REUSEADDR would let
            // another process bind a port that is in use, so no reuse option is set there, as for the P2P listener
            // (SO_EXCLUSIVEADDRUSE could refuse to rebind on a quick restart while connections were in TIME_WAIT).
            acceptor->set_option(boost::asio::ip::tcp::acceptor::reuse_address(true));
#endif
            // Try making the socket dual IPv6/IPv4 (if listening on the "any" address)
            if (addr.is_v6())
                acceptor->set_option(boost::asio::ip::v6_only(fV6Only), v6OnlyError);
            acceptor->bind(endpoint);
            acceptor->listen(boost::asio::socket_base::max_listen_connections);

            RPCListen(acceptor, context, fUseSSL);
            // Cancel outstanding listen-requests for this acceptor when shutting down
            std::weak_ptr<ip::tcp::acceptor> weak_acceptor(acceptor);
            StopRequests.connect([weak_acceptor]() {
                if (auto a = weak_acceptor.lock()) a->close();
            });
        };

        boost::system::error_code v6_only_error;
        if (!vBind.empty())
        {
            for (const asio::ip::address& addr : vBind)
                ListenOn(addr, true, v6_only_error);
        }
        else
        {
            ListenOn(bindAddress, loopback, v6_only_error);
            // If dual IPv6/IPv4 failed (or we're opening loopback interfaces only), open IPv4 separately
            if (loopback || v6_only_error)
            {
                boost::system::error_code ignored;
                ListenOn(loopback ? asio::ip::address(asio::ip::address_v4::loopback()) : asio::ip::address(asio::ip::address_v4::any()), false, ignored);
            }
        }

        const std::string strSocket = RPCSocketPath();
        if (!strSocket.empty())
        {
            std::string strError;
#ifdef RPC_UNIX_SOCKET
            typedef asio::local::stream_protocol Local;
            std::error_code ecStatus;
            const std::filesystem::file_status status = std::filesystem::symlink_status(strSocket, ecStatus);
            if (strSocket.size() >= 100)
                strError = _("the path is too long for a socket");
            else if (std::filesystem::exists(status) && !std::filesystem::is_socket(status))
                strError = _("there is a file of that name that is not a socket");
            else
            {
                if (std::filesystem::is_socket(status))
                {
                    // left by a node that was killed, unless something still answers on it
                    Local::socket probe(io_service);
                    boost::system::error_code ecProbe;
                    probe.connect(Local::endpoint(strSocket), ecProbe);
                    if (!ecProbe)
                        strError = _("another program is listening on it");
                    else
                        std::filesystem::remove(strSocket, ecStatus);
                }
                if (strError.empty())
                {
                    std::shared_ptr<basic_socket_acceptor<Local> > acceptor = std::make_shared<basic_socket_acceptor<Local> >(io_service);
                    boost::system::error_code ec;
                    acceptor->open(Local(), ec);
                    if (!ec)
                        acceptor->bind(Local::endpoint(strSocket), ec);
                    if (!ec)
                    {
                        // before listen(): nothing can connect until only the owner may
                        std::filesystem::permissions(strSocket, std::filesystem::perms::owner_read | std::filesystem::perms::owner_write, ecStatus);
                        if (ecStatus)
                            ec = boost::system::error_code(ecStatus.value(), boost::system::system_category());
                    }
                    if (!ec)
                        acceptor->listen(asio::socket_base::max_listen_connections, ec);
                    if (ec)
                        strError = ec.message();
                    else
                    {
                        {
                            LOCK(cs_rpcCookie);
                            strRPCSocketFile = strSocket;
                        }
                        RPCListen(acceptor, context, false);      // no TLS: nothing leaves the machine
                        std::weak_ptr<basic_socket_acceptor<Local> > weak_acceptor(acceptor);
                        StopRequests.connect([weak_acceptor]() {
                            if (auto a = weak_acceptor.lock()) a->close();
                        });
                    }
                }
            }
#else
            strError = _("Unix sockets are not supported on this system");
#endif
            if (!strError.empty())
            {
                uiInterface.ThreadSafeMessageBox(strprintf(_("-rpcunixsocket %s: %s"), strSocket.c_str(), strError.c_str()),
                                     _("Error"), CClientUIInterface::OK | CClientUIInterface::MODAL);
                StartShutdown(1);
                return;
            }
        }
    }
    catch(boost::system::system_error &e)
    {
        uiInterface.ThreadSafeMessageBox(strprintf(_("An error occured while setting up the RPC port %i for listening: %s"), endpoint.port(), e.what()),
                             _("Error"), CClientUIInterface::OK | CClientUIInterface::MODAL);
        StartShutdown(1);
        return;
    }

    // Once a second, with TLS, connections whose read has waited too long are shut down (see SSLIOStreamDevice::stalled)
    asio::steady_timer reaper(io_service);
    std::function<void(const boost::system::error_code&)> reap = [&](const boost::system::error_code& ec) {
        if (ec || fShutdown)
            return;
        RPCAbortStalledConnections();
        reaper.expires_after(std::chrono::seconds(1));
        reaper.async_wait(reap);
    };
    if (fUseSSL)
    {
        reaper.expires_after(std::chrono::seconds(1));
        reaper.async_wait(reap);
    }

    vnThreadsRunning[static_cast<int>(ThreadId::RpcListener)]--;
    while (!fShutdown)
        io_service.run_one();
    vnThreadsRunning[static_cast<int>(ThreadId::RpcListener)]++;
    reaper.cancel();
    StopRequests();

    // io_service goes out of scope when this returns, and every open connection has a socket registered with it. A handler
    // that destroys its connection after that touches freed memory (a crash at shutdown, a double free or a segfault, about one
    // run in three with idle clients connected now that shutdown wakes them all at once). Wake them and wait for the last,
    // however long it takes: a handler can be in a long command, and returning early is the same use-after-free.
    const int64 nWaitStart = GetTime();
    bool fLoggedWait = false;
    while (nRPCConnectionsOpen > 0)
    {
        RPCAbortConnections();
        if (!fLoggedWait && GetTime() - nWaitStart > 30)
        {
            LogPrintf("ThreadRPCServer: %d RPC connection(s) still open after 30 seconds; waiting for them\n", nRPCConnectionsOpen.load());
            fLoggedWait = true;
        }
        Sleep(10);
    }
}

class JSONRequest
{
public:
    Value id;
    string strMethod;
    Array params;

    JSONRequest() { id = Value::null; }
    void parse(const Value& valRequest);
};

void JSONRequest::parse(const Value& valRequest)
{
    // Parse request
    if (valRequest.type() != obj_type)
        throw JSONRPCError(-32600, "Invalid Request object");
    const Object& request = valRequest.get_obj();

    // Parse id now so errors from here on will have the id
    id = find_value(request, "id");

    // Parse method
    Value valMethod = find_value(request, "method");
    if (valMethod.type() == null_type)
        throw JSONRPCError(-32600, "Missing method");
    if (valMethod.type() != str_type)
        throw JSONRPCError(-32600, "Method must be a string");
    strMethod = valMethod.get_str();
    // Pools call a handful of methods several times a second, so this is a debug category (-debug=rpc), not a line per
    // call in debug.log. The name comes from the caller: only printable characters are logged, so a name with a newline
    // cannot forge a log line.
    {
        string strSafe;
        for (unsigned char c : strMethod.substr(0, 64))
            strSafe += (c >= 0x20 && c <= 0x7e) ? static_cast<char>(c) : '?';
        LogPrint(LOG_RPC, "ThreadRPCServer method=%s\n", strSafe.c_str());
    }

    // Parse params
    Value valParams = find_value(request, "params");
    if (valParams.type() == array_type)
        params = valParams.get_array();
    else if (valParams.type() == null_type)
        params = Array();
    else
        throw JSONRPCError(-32600, "Params must be an array");
}

static Object JSONRPCExecOne(const Value& req, const std::string& strUser)
{
    Object rpc_result;

    JSONRequest jreq;
    try {
        jreq.parse(req);

        CheckRPCAllowed(strUser, jreq.strMethod);
        Value result = tableRPC.execute(jreq.strMethod, jreq.params);
        rpc_result = JSONRPCReplyObj(result, Value::null, jreq.id);
    }
    catch (Object& objError)
    {
        rpc_result = JSONRPCReplyObj(Value::null, objError, jreq.id);
    }
    catch (std::exception& e)
    {
        rpc_result = JSONRPCReplyObj(Value::null,
                                     JSONRPCError(-32700, e.what()), jreq.id);
    }

    return rpc_result;
}

// A batch is bounded: at most -rpcmaxbatch requests (default 1000), and once the replies written so far pass
// -rpcmaxreply bytes (default 64 MB) the requests still waiting are answered with an error instead of being run. A
// node shutting down stops running them too. Before, 100,000 getblock calls in a 5 MB body built every reply in memory.
static string JSONRPCExecBatch(const Array& vReq, const std::string& strUser)
{
    const int64_t nMaxBatch = std::max<int64_t>(1, GetArg("-rpcmaxbatch", 1000));
    const int64_t nMaxReply = std::max<int64_t>(1, GetArg("-rpcmaxreply", 64 * 1024 * 1024));
    if ((int64_t)vReq.size() > nMaxBatch)
        return write_string(Value(JSONRPCReplyObj(Value::null,
                   JSONRPCError(-32600, strprintf("Batch too large: %u requests, the limit is %d (-rpcmaxbatch)", (unsigned)vReq.size(), (int)nMaxBatch)),
                   Value::null)), false) + "\n";

    string strReply = "[";
    int64_t nWritten = 0;
    bool fStopped = false;
    for (size_t i = 0; i < vReq.size(); i++)
    {
        if (!fStopped && (fShutdown || nWritten > nMaxReply))
            fStopped = true;
        Object one;
        if (fStopped)
        {
            // Echo the request's id so the client can tell which call was not run.
            Value id = Value::null;
            if (vReq[i].type() == obj_type)
                id = find_value(vReq[i].get_obj(), "id");
            one = JSONRPCReplyObj(Value::null,
                      JSONRPCError(-32603, fShutdown ? "Not run: the node is shutting down" : "Not run: the replies already passed -rpcmaxreply"),
                      id);
        }
        else
            one = JSONRPCExecOne(vReq[i], strUser);
        const string strOne = write_string(Value(one), false);
        nWritten += strOne.size();
        if (i != 0)
            strReply += ",";
        strReply += strOne;
    }
    return strReply + "]\n";
}

static CCriticalSection cs_THREAD_RPCHANDLER;

// Live RPC connections. A pool's HTTP client keeps its connection open between calls, and the handler thread for
// it sits in a blocking read, so without this a "stop" waits for the client to hang up.
static CCriticalSection cs_rpcConnections;
static std::set<AcceptedConnection*> setRPCConnections;

void RPCAbortConnections()
{
    LOCK(cs_rpcConnections);
    for (AcceptedConnection* conn : setRPCConnections)
        conn->abort();
}

static void RPCAbortStalledConnections()
{
    const int64 nNow = GetTimeMillis();
    LOCK(cs_rpcConnections);
    for (AcceptedConnection* conn : setRPCConnections)
        if (conn->stalled(nNow))
            conn->abort();
}

static void ForgetRPCConnection(AcceptedConnection* conn)
{
    LOCK(cs_rpcConnections);
    setRPCConnections.erase(conn);
}

void ThreadRPCServer3(void* parg)
{
    IMPLEMENT_RANDOMIZE_STACK(ThreadRPCServer3(parg));

    // Make this thread recognisable as the RPC handler
    RenameThread("corgicoin-rpchand");

    {
        LOCK(cs_THREAD_RPCHANDLER);
        vnThreadsRunning[static_cast<int>(ThreadId::RpcHandler)]++;
    }
    AcceptedConnection *conn = static_cast<AcceptedConnection*>(parg);
    {
        // fShutdown is set before RPCAbortConnections() runs, and it is checked below after this registration,
        // so a connection that arrives during shutdown is either aborted there or sees the flag here
        LOCK(cs_rpcConnections);
        setRPCConnections.insert(conn);
    }

    // A read or write that makes no progress for this long ends the connection. This covers a client that sends
    // half a request and stops, and one that holds an idle keep-alive connection for ever. (A pool's HTTP client
    // reconnects when the server closes an idle connection, as it must for any server.)
    conn->set_timeout(static_cast<int>(GetArg("-rpcservertimeout", 30)));
    const int64_t nMaxBody = GetArg("-rpcmaxbody", 8 * 1024 * 1024);

    bool fRun = true;
    while(true) {
        if (fShutdown || !fRun)
        {
            ForgetRPCConnection(conn);
            conn->close();
            delete conn;
            {
                LOCK(cs_THREAD_RPCHANDLER);
                --vnThreadsRunning[static_cast<int>(ThreadId::RpcHandler)];
            }
            nRPCConnectionsOpen--;
            return;
        }
        map<string, string> mapHeaders;
        string strRequest;
        conn->begin_request();

        // The head first, bounded; the body only after the caller has logged in
        int nProto = 0;
        int64_t nLen = 0;
        const int nHeadStatus = ReadHTTPRequestHead(conn->stream(), mapHeaders, nProto, nLen);
        if (nHeadStatus != 200)
        {
            if (nHeadStatus != 0)
                conn->stream() << HTTPReply(nHeadStatus, "", false) << std::flush;
            break;
        }
        {
            const string& sConHdr = mapHeaders["connection"];
            if (sConHdr != "close" && sConHdr != "keep-alive")
                mapHeaders["connection"] = nProto >= 1 ? "keep-alive" : "close";
        }

        // A refusal sent before the body was read, and the socket then closed, leaves unread data behind: closing such a socket resets the
        // connection, and on Windows the reset discards the reply the client has not read yet (a wrong password showed as "connection reset",
        // not as 401). So the reply goes first, then a body of a sane size is read and dropped (under the same read timeout as the rest).
        auto Refuse = [&](int nStatus) {
            conn->stream() << HTTPReply(nStatus, "", false) << std::flush;
            if (nLen > 0 && nLen <= 65536)
            {
                vector<char> vDrop(static_cast<size_t>(nLen));
                conn->stream().read(&vDrop[0], nLen);
            }
        };

        // Check authorization
        if (mapHeaders.count("authorization") == 0)
        {
            Refuse(401);
            break;
        }
        if (RPCAuthLockedOut(conn->peer_address_to_string()))
        {
            LogPrintf("ThreadRPCServer too many failed logins from %s, refused\n", conn->peer_address_to_string().c_str());
            Refuse(401);
            break;
        }
        if (!HTTPAuthorized(mapHeaders))
        {
            RPCAuthFailed(conn->peer_address_to_string());
            LogPrintf("ThreadRPCServer incorrect password attempt from %s\n", conn->peer_address_to_string().c_str());
            /* Deter brute-forcing short passwords.
               If this results in a DOS the user really
               shouldn't have their RPC port exposed.*/
            if (mapArgs["-rpcpassword"].size() < 20)
                Sleep(250);

            Refuse(401);
            break;
        }
        if (mapHeaders["connection"] == "close")
            fRun = false;

        // Logged in: now the body, if it is not too big to take
        if (nLen > nMaxBody)
        {
            conn->stream() << HTTPReply(413, "", false) << std::flush;
            break;
        }
        if (nLen > 0)
        {
            vector<char> vch(static_cast<size_t>(nLen));
            conn->stream().read(&vch[0], nLen);
            if (conn->stream().gcount() != nLen)
                break;      // the client went away or stopped sending before the body was complete
            strRequest = string(vch.begin(), vch.end());
        }

        JSONRequest jreq;
        try
        {
            // Parse request
            Value valRequest;
            if (!read_string(strRequest, valRequest))
                throw JSONRPCError(-32700, "Parse error");

            string strReply;

            // singleton request
            if (valRequest.type() == obj_type) {
                jreq.parse(valRequest);

                CheckRPCAllowed(HTTPUser(mapHeaders), jreq.strMethod);
                Value result = tableRPC.execute(jreq.strMethod, jreq.params);

                // Send reply
                strReply = JSONRPCReply(result, Value::null, jreq.id);

            // array of requests
            } else if (valRequest.type() == array_type)
                strReply = JSONRPCExecBatch(valRequest.get_array(), HTTPUser(mapHeaders));
            else
                throw JSONRPCError(-32700, "Top-level object parse error");
                
            conn->stream() << HTTPReply(200, strReply, fRun) << std::flush;
        }
        catch (Object& objError)
        {
            ErrorReply(conn->stream(), objError, jreq.id);
            break;
        }
        catch (std::exception& e)
        {
            ErrorReply(conn->stream(), JSONRPCError(-32700, e.what()), jreq.id);
            break;
        }
    }

    ForgetRPCConnection(conn);
    delete conn;
    {
        LOCK(cs_THREAD_RPCHANDLER);
        vnThreadsRunning[static_cast<int>(ThreadId::RpcHandler)]--;
    }
    nRPCConnectionsOpen--;
}

Value exportblocks(const Array& params, bool fHelp)
{
    if (fHelp || params.size() < 1 || params.size() > 3)
        throw runtime_error(
            "exportblocks <file> [start=0] [end=tip]\n"
            "Writes the blocks of the best chain from height start to end to a new file in the format -loadblock reads\n"
            "(each block as the network magic, its size and its bytes), so a new node can be started from it:\n"
            "  corgicoind -loadblock=<file>\n"
            "The file must not exist; a relative name is in the data directory. The node is busy while this runs (the whole call holds the node lock): export a long chain\n"
            "in several ranges. Returns {file, blocks, bytes}.");
    RPCTypeCheck(params, {str_type, int_type, int_type});

    std::string strFile = params[0].get_str();
    const int nStart = params.size() > 1 ? params[1].get_int() : 0;
    const int nEnd = params.size() > 2 ? params[2].get_int() : nBestHeight.load();
    if (nStart < 0 || nEnd > nBestHeight || nStart > nEnd)
        throw JSONRPCError(-8, strprintf("Block range out of bounds: the chain is %d blocks long", nBestHeight.load()));
    if (strFile.empty())
        throw JSONRPCError(-8, "No file name");
    // a relative name is in the data directory (the daemon's working directory is wherever it was started), as for dumpwallet
    {
        std::filesystem::path path(strFile);
        if (path.is_relative())
            path = GetDataDir() / path;
        strFile = path.string();
    }

    // walk to the first block of the range from the tip's side (the chain is a linked list of index entries)
    CBlockIndex* pindex = pindexBest;
    while (pindex && pindex->nHeight > nEnd)
        pindex = pindex->pprev;
    std::vector<CBlockIndex*> vChain;
    for (; pindex && pindex->nHeight >= nStart; pindex = pindex->pprev)
        vChain.push_back(pindex);
    std::reverse(vChain.begin(), vChain.end());

    // Created here and only here, never opened if it exists and never through a symlink: the name can be any path the node's
    // user can write, and block data holds bytes anyone could put in a transaction. (A check before an fopen let a file the node
    // cannot read, or a dangling symlink, through, and raced with the open.)
#ifndef WIN32
    const int fd = open(strFile.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0644);
    FILE* file = fd >= 0 ? fdopen(fd, "wb") : nullptr;
#else
    const int fd = _open(strFile.c_str(), _O_WRONLY | _O_CREAT | _O_EXCL | _O_BINARY, _S_IREAD | _S_IWRITE);
    FILE* file = fd >= 0 ? _fdopen(fd, "wb") : nullptr;
#endif
    if (!file)
    {
#ifndef WIN32
        const bool fExists = errno == EEXIST || errno == ELOOP;   // ELOOP: the name is a symlink (O_NOFOLLOW)
#else
        const bool fExists = errno == EEXIST;
#endif
        if (fd >= 0)
#ifndef WIN32
            close(fd);
#else
            _close(fd);
#endif
        if (fExists)
            throw JSONRPCError(-8, "The file exists already: name a new one");
        throw JSONRPCError(-4, "Cannot create the file");
    }
    CAutoFile out(file, SER_DISK, CLIENT_VERSION);
    int64_t nBytes = 0;
    try
    {
        for (CBlockIndex* p : vChain)
        {
            CBlock block;
            if (!block.ReadFromDisk(p))
                throw std::runtime_error(strprintf("Block %d could not be read from disk", p->nHeight));
            const unsigned int nSize = ::GetSerializeSize(block, SER_DISK, CLIENT_VERSION);
            out << FLATDATA(pchMessageStart) << nSize << block;
            nBytes += 4 + 4 + nSize;
        }
        // a write that failed (a full disk) shows at the flush or the close: the file is then not reported as written
        FILE* fRaw = out.release();
        const bool fWritten = fflush(fRaw) == 0 && !ferror(fRaw);
        if (::fclose(fRaw) != 0 || !fWritten)
            throw std::runtime_error("The file could not be written in full (is the disk full?)");
    }
    catch (const std::exception& e)
    {
        out.fclose();
        remove(strFile.c_str());        // the file this call created: not one anyone should load half of
        throw JSONRPCError(-1, e.what());
    }
    out.fclose();

    Object r;
    r.emplace_back("file", strFile);
    r.emplace_back("blocks", (int)vChain.size());
    r.emplace_back("bytes", nBytes);
    return r;
}

Value estimatefee(const Array& params, bool fHelp)
{
    if (fHelp || params.size() != 1)
        throw runtime_error(
            "estimatefee <nblocks>\n"
            "Estimates the fee per kB (in coins) a transaction needs to be in a block within <nblocks> blocks (1 to 25): the lowest\n"
            "fee rate at which this node has seen at least 85% of the transactions that paid it or more confirm that fast.\n"
            "Returns -1 when the node has not seen enough yet. The node learns only from blocks it has seen since it started,\n"
            "so after a restart it says -1 for a while.");
    RPCTypeCheck(params, {int_type});
    const int nBlocks = params[0].get_int();
    if (nBlocks < 1 || nBlocks > CFeeEstimator::MAX_TARGET)
        throw JSONRPCError(-8, strprintf("nblocks must be 1 to %d", (int)CFeeEstimator::MAX_TARGET));
    const double dRate = feeEstimator.Estimate(nBlocks);
    if (dRate < 0)
        return -1;
    return ValueFromAmount((int64)dRate);
}

// The calls being served (running, or waiting for the node lock), for getrpcinfo
static CCriticalSection cs_activeRPC;
static std::list<std::pair<std::string, int64> > listActiveRPC;
namespace {
struct ActiveRPC
{
    std::list<std::pair<std::string, int64> >::iterator it;
    explicit ActiveRPC(const std::string& strMethod)
    {
        LOCK(cs_activeRPC);
        listActiveRPC.emplace_back(strMethod, GetTimeMillis());
        it = std::prev(listActiveRPC.end());
    }
    ~ActiveRPC()
    {
        LOCK(cs_activeRPC);
        listActiveRPC.erase(it);
    }
};
}

Value getrpcinfo(const Array& params, bool fHelp)
{
    if (fHelp || params.size() != 0)
        throw runtime_error(
            "getrpcinfo\n"
            "Returns details of the RPC server: the calls being served now (running, or waiting for the node lock)\n"
            "with how long each has been at it in milliseconds, and where the log is.");
    Array calls;
    {
        LOCK(cs_activeRPC);
        const int64 nNow = GetTimeMillis();
        for (const auto& item : listActiveRPC)
        {
            Object o;
            o.emplace_back("method", item.first);
            o.emplace_back("duration", (int64_t)(nNow - item.second));
            calls.push_back(o);
        }
    }
    Object r;
    r.emplace_back("active_commands", calls);
    r.emplace_back("logpath", (GetDataDir() / "debug.log").string());
    return r;
}

Value logging(const Array& params, bool fHelp)
{
    if (fHelp || params.size() > 2)
        throw runtime_error(
            "logging [include] [exclude]\n"
            "Gets or sets which debug log categories are on, without a restart.\n"
            "include and exclude are arrays of category names; the result lists every category and whether it is on.\n"
            "Categories: net, mempool, rpc, db, wallet, mining, addrman, selectcoins.");
    for (unsigned int i = 0; i < params.size(); i++)
    {
        if (params[i].type() != array_type)
            throw JSONRPCError(-8, "include and exclude must be arrays of category names");
        for (const Value& v : params[i].get_array())
        {
            if (v.type() != str_type || !SetLogCategory(v.get_str(), i == 0))
                throw JSONRPCError(-8, "unknown logging category");
        }
    }
    Object r;
    for (const auto& c : GetLogCategories())
        r.emplace_back(c.first, c.second);
    return r;
}

Value getmetrics(const Array& params, bool fHelp)
{
    if (fHelp || params.size() != 0)
        throw runtime_error(
            "getmetrics\n"
            "Returns node metrics as text in the Prometheus exposition format (one gauge or counter per line), for a scraper.\n"
            "Blocks and difficulty of the best chain, peers (in and out), memory pool size, traffic, uptime and RPC calls in flight.\n"
            "It is an RPC like any other (authenticated): a Prometheus scrape needs an exporter that calls it.");
    int nIn = 0, nOut = 0;
    {
        LOCK(cs_vNodes);
        for (const CNode* pnode : vNodes)
            (pnode->fInbound ? nIn : nOut)++;
    }
    int64 nMempoolTxs = 0, nMempoolBytes = 0;
    {
        LOCK(mempool.cs);
        nMempoolTxs = (int64)mempool.mapTx.size();
        for (const auto& item : mempool.mapTx)
            nMempoolBytes += (int64)::GetSerializeSize(item.second, SER_NETWORK, PROTOCOL_VERSION);
    }
    int64 nActive = 0;
    {
        LOCK(cs_activeRPC);
        nActive = (int64)listActiveRPC.size();
    }
    std::string s;
    auto metric = [&](const char* pszName, const char* pszType, const char* pszHelp, const std::string& strValue, const char* pszLabels = "") {
        s += strprintf("# HELP %s %s\n# TYPE %s %s\n%s%s %s\n", pszName, pszHelp, pszName, pszType, pszName, pszLabels, strValue.c_str());
    };
    metric("corgicoin_blocks", "gauge", "Height of the best chain", strprintf("%d", nBestHeight.load()));
    metric("corgicoin_difficulty", "gauge", "Difficulty of the best block", strprintf("%.8g", GetDifficulty()));
    metric("corgicoin_initial_block_download", "gauge", "1 while the node is still catching up", IsInitialBlockDownload() ? "1" : "0");
    // one metric, two samples: a second HELP or TYPE line for the same name is an error to a scraper
    s += strprintf("# HELP corgicoin_peers Connected peers\n# TYPE corgicoin_peers gauge\ncorgicoin_peers{direction=\"in\"} %d\ncorgicoin_peers{direction=\"out\"} %d\n", nIn, nOut);
    metric("corgicoin_mempool_transactions", "gauge", "Transactions in the memory pool", strprintf("%" PRI64d, nMempoolTxs));
    metric("corgicoin_mempool_bytes", "gauge", "Serialized size of the memory pool", strprintf("%" PRI64d, nMempoolBytes));
    metric("corgicoin_network_received_bytes_total", "counter", "Bytes received from peers", strprintf("%" PRI64d, (int64)GetTotalBytesRecv()));
    metric("corgicoin_network_sent_bytes_total", "counter", "Bytes sent to peers", strprintf("%" PRI64d, (int64)GetTotalBytesSent()));
    metric("corgicoin_uptime_seconds", "gauge", "Seconds since the node started", strprintf("%" PRI64d, (int64)(GetTime() - nNodeStartTime)));
    metric("corgicoin_rpc_active", "gauge", "RPC calls being served or waiting", strprintf("%" PRI64d, nActive));
    return s;
}

Value bumpfee(const Array& params, bool fHelp)
{
    if (fHelp || params.size() < 1 || params.size() > 2)
        throw runtime_error(
            "bumpfee <txid> [fee]\n"
            "Replaces an unconfirmed wallet transaction with one that pays a higher fee and spends the same coins, taking the extra\n"
            "from its change output (it never adds inputs, so there must be change enough). The transaction must have been sent\n"
            "replaceable (-walletrbf, which sets a sequence number below 0xfffffffe on its inputs), be in this node's pool, and\n"
            "have nothing of the wallet's built on it. fee, if given, is the new total fee in coins; by default it is the old one\n"
            "plus what the pool requires of a replacement (the relay fee for its size, and a tenth more). The old transaction is\n"
            "abandoned. This node must accept replacements itself (-mempoolreplacement, off by default), or the pool refuses the\n"
            "replacement. Returns {txid, origfee, fee}.");
    RPCTypeCheck(params, {str_type});
    EnsureWalletIsUnlocked();

    const uint256 hash = HashFromParam(params[0], "txid");
    LOCK2(cs_main, pwalletMain->cs_wallet);
    auto mi = pwalletMain->mapWallet.find(hash);
    if (mi == pwalletMain->mapWallet.end())
        throw JSONRPCError(-5, "Invalid or non-wallet transaction id");
    const CWalletTx& wtx = mi->second;
    if (wtx.GetDepthInMainChain() > 0)
        throw JSONRPCError(-8, "Transaction has been mined, cannot bump its fee");
    {
        LOCK(mempool.cs);
        if (!mempool.exists(hash))
            throw JSONRPCError(-8, "Transaction is not in this node's memory pool");
        for (unsigned int n = 0; n < wtx.vout.size(); n++)
            if (mempool.mapNextTx.count(COutPoint(hash, n)))
                throw JSONRPCError(-8, "Transaction has descendants in the memory pool: bump or abandon those first");
    }
    bool fSignals = false;
    for (const CTxIn& txin : wtx.vin)
        fSignals |= txin.nSequence < 0xfffffffe;
    if (!fSignals)
        throw JSONRPCError(-8, "Transaction does not signal that it can be replaced (it was not sent with -walletrbf)");

    // what it paid, and every input must be one this wallet can sign for
    int64 nValueIn = 0;
    for (const CTxIn& txin : wtx.vin)
    {
        auto mp = pwalletMain->mapWallet.find(txin.prevout.hash);
        if (mp == pwalletMain->mapWallet.end() || txin.prevout.n >= mp->second.vout.size() || !pwalletMain->IsMine(mp->second.vout[txin.prevout.n]))
            throw JSONRPCError(-8, "An input of the transaction is not spendable by this wallet");
        nValueIn += mp->second.vout[txin.prevout.n].nValue;
    }
    const int64 nOldFee = nValueIn - wtx.GetValueOut();

    // the one change output that gives the extra
    int nChange = -1;
    for (unsigned int n = 0; n < wtx.vout.size(); n++)
        if (pwalletMain->IsChange(wtx.vout[n]))
        {
            if (nChange != -1)
                throw JSONRPCError(-8, "More than one change output: cannot tell which one pays for the bump");
            nChange = (int)n;
        }
    if (nChange < 0)
        throw JSONRPCError(-8, "Transaction has no change output to take the extra fee from");

    const unsigned int nSize = ::GetSerializeSize(*static_cast<const CTransaction*>(&wtx), SER_NETWORK, PROTOCOL_VERSION);
    int64 nNewFee;
    if (params.size() > 1)
    {
        nNewFee = AmountFromValue(params[1]);
        if (nNewFee <= nOldFee)
            throw JSONRPCError(-8, "The new fee must be more than the old one");
    }
    else
        nNewFee = nOldFee + std::max<int64>(MIN_RELAY_TX_FEE * (1 + (int64)nSize / 1000), nOldFee / 10 + 1);
    if (nNewFee > nMaxTxFee)
        throw JSONRPCError(-4, "The new fee is over -maxtxfee");
    const int64 nExtra = nNewFee - nOldFee;
    if (wtx.vout[nChange].nValue - nExtra < CENT)
        throw JSONRPCError(-6, "The change output is too small to pay for the bump (inputs are not added)");

    CWalletTx wtxNew;
    wtxNew.nVersion = wtx.nVersion;
    wtxNew.nLockTime = wtx.nLockTime;
    wtxNew.vout = wtx.vout;
    wtxNew.vout[nChange].nValue -= nExtra;
    for (const CTxIn& txin : wtx.vin)
        wtxNew.vin.push_back(CTxIn(txin.prevout, CScript(), std::min<unsigned int>(txin.nSequence, 0xfffffffd)));
    unsigned int nIn = 0;
    for (const CTxIn& txin : wtx.vin)
    {
        const CWalletTx& prev = pwalletMain->mapWallet[txin.prevout.hash];
        if (!SignSignature(*pwalletMain, prev, wtxNew, nIn++))
            throw JSONRPCError(-4, "Could not sign the replacement");
    }
    wtxNew.fTimeReceivedIsTxTime = true;
    wtxNew.fFromMe = true;
    wtxNew.BindWallet(pwalletMain.get());

    // Ask the pool first, as a dry run: if it would refuse the replacement, the wallet is left as it was
    {
        CTxDB txdb("r");
        wtxNew.AddSupportingTransactions(txdb);        // as CreateTransaction does: the wallet needs them to see the change as confirmed
        CTxAcceptCheck check;
        check.fTestOnly = true;
        bool fMissing = false;
        if (!wtxNew.CTransaction::AcceptToMemoryPool(txdb, true, &fMissing, &check))
            throw JSONRPCError(-26, "The pool would refuse the replacement: " + check.strReject);
    }
    CReserveKey reservekey(pwalletMain.get());
    if (!pwalletMain->CommitTransaction(wtxNew, reservekey))
        throw JSONRPCError(-4, "The replacement could not be committed");
    // the pool told the wallet when the replacement took the old one out: abandon it here only if that did not happen
    std::string strError;
    if (pwalletMain->mapWallet.count(hash) && !pwalletMain->AbandonTransaction(hash, strError))
        throw JSONRPCError(-4, "The replacement was sent but the old transaction could not be abandoned: " + strError);

    Object result;
    result.emplace_back("txid", wtxNew.GetHash().GetHex());
    result.emplace_back("origfee", ValueFromAmount(nOldFee));
    result.emplace_back("fee", ValueFromAmount(nNewFee));
    return result;
}

// A script to watch, from an address or from the hex of the script itself
static CScript WatchScriptFromParam(const std::string& str)
{
    CBitcoinAddress address(str);
    CScript script;
    if (address.IsValid())
    {
        script.SetDestination(address.Get());
        return script;
    }
    if (IsHex(str) && !str.empty())
    {
        std::vector<unsigned char> v = ParseHex(str);
        return CScript(v.begin(), v.end());
    }
    throw JSONRPCError(-5, "Invalid address or script");
}

static Value ImportWatchOnly(const CScript& script, bool fRescan)
{
    // the chain is walked by the rescan (pnext, the block files) while the net thread may connect or reorganise blocks: both locks
    LOCK2(cs_main, pwalletMain->cs_wallet);
    if (!pwalletMain->AddWatchOnly(script))
        throw JSONRPCError(-4, "This script is already spendable by the wallet, or could not be saved");
    if (fRescan)
    {
        pwalletMain->ScanForWalletTransactions(pindexGenesisBlock, true);
        pwalletMain->ReacceptWalletTransactions();
    }
    return Value::null;
}

Value importaddress(const Array& params, bool fHelp)
{
    if (fHelp || params.size() < 1 || params.size() > 2)
        throw runtime_error(
            "importaddress <address or script hex> [rescan=true]\n"
            "Follows an address (or a script, given as hex) without holding its key: what is paid to it and what is\n"
            "spent from it is tracked, and counted by getwatchonlybalance. It is never spent by this wallet.\n"
            "With rescan the block chain is searched for the history, which can take a while.");
    RPCTypeCheck(params, {str_type, bool_type});
    return ImportWatchOnly(WatchScriptFromParam(params[0].get_str()), params.size() > 1 ? params[1].get_bool() : true);
}

Value importpubkey(const Array& params, bool fHelp)
{
    if (fHelp || params.size() < 1 || params.size() > 2)
        throw runtime_error(
            "importpubkey <public key hex> [rescan=true]\n"
            "Follows the pay-to-public-key script and the address of a public key, without its private key (see importaddress).");
    RPCTypeCheck(params, {str_type, bool_type});
    if (!IsHex(params[0].get_str()))
        throw JSONRPCError(-5, "Public key is not hex");
    CPubKey pubkey(ParseHex(params[0].get_str()));
    if (!pubkey.IsValid())
        throw JSONRPCError(-5, "Invalid public key");
    // both forms an output to this key takes: the key itself, and its address
    CScript scriptKey;
    scriptKey << pubkey << OP_CHECKSIG;
    CScript scriptAddress;
    scriptAddress.SetDestination(pubkey.GetID());
    LOCK2(cs_main, pwalletMain->cs_wallet);         // as in ImportWatchOnly: the rescan walks the chain
    if (!pwalletMain->AddWatchOnlyScripts({scriptKey, scriptAddress}))
        throw JSONRPCError(-4, "This key is already spendable by the wallet, or could not be saved");
    if (params.size() < 2 || params[1].get_bool())
    {
        pwalletMain->ScanForWalletTransactions(pindexGenesisBlock, true);
        pwalletMain->ReacceptWalletTransactions();
    }
    return Value::null;
}

Value getwatchonlybalance(const Array& params, bool fHelp)
{
    if (fHelp || params.size() > 1)
        throw runtime_error(
            "getwatchonlybalance [minconf=1]\n"
            "The total of the unspent outputs paid to the addresses and scripts imported with importaddress and importpubkey.");
    RPCTypeCheck(params, {int_type});
    return ValueFromAmount(pwalletMain->GetWatchOnlyBalance(params.size() > 0 ? params[0].get_int() : 1));
}

Value listwatchonlyunspent(const Array& params, bool fHelp)
{
    if (fHelp || params.size() > 1)
        throw runtime_error(
            "listwatchonlyunspent [minconf=1]\n"
            "The unspent outputs paid to imported addresses and scripts: txid, vout, address, amount, confirmations.");
    RPCTypeCheck(params, {int_type});
    const int nMinDepth = params.size() > 0 ? params[0].get_int() : 1;
    Array results;
    LOCK2(cs_main, pwalletMain->cs_wallet);
    for (const auto& item : pwalletMain->mapWallet)
    {
        const CWalletTx& wtx = item.second;
        if (!wtx.IsFinal() || wtx.GetBlocksToMaturity() > 0 || wtx.GetDepthInMainChain() < nMinDepth)
            continue;
        for (unsigned int i = 0; i < wtx.vout.size(); i++)
        {
            if (!pwalletMain->IsWatchOnly(wtx.vout[i]) || wtx.IsSpent(i))
                continue;
            Object entry;
            entry.emplace_back("txid", item.first.GetHex());
            entry.emplace_back("vout", (int)i);
            CTxDestination dest;
            if (ExtractDestination(wtx.vout[i].scriptPubKey, dest))
                entry.emplace_back("address", CBitcoinAddress(dest).ToString());
            entry.emplace_back("scriptPubKey", HexStr(wtx.vout[i].scriptPubKey.begin(), wtx.vout[i].scriptPubKey.end()));
            entry.emplace_back("amount", ValueFromAmount(wtx.vout[i].nValue));
            entry.emplace_back("confirmations", wtx.GetDepthInMainChain());
            results.push_back(entry);
        }
    }
    return results;
}

Value verifywallet(const Array& params, bool fHelp)
{
    if (fHelp || params.size() != 0)
        throw runtime_error(
            "verifywallet\n"
            "Checks the keys in the wallet and changes nothing: every private key must give the public key it is filed under,\n"
            "and for an HD wallet every key derived from the seed so far must be in the wallet.\n"
            "An encrypted wallet has to be unlocked. Returns {ok, keys_checked, hd_keys_checked, problems}.");
    int nKeys = 0, nHD = 0;
    std::vector<std::string> vProblems;
    if (!pwalletMain->VerifyKeys(nKeys, nHD, vProblems))
        throw JSONRPCError(-13, "Error: the wallet is locked: unlock it with walletpassphrase to check its keys");
    Array problems;
    for (const std::string& str : vProblems)
        problems.push_back(str);
    Object r;
    r.emplace_back("ok", vProblems.empty());
    r.emplace_back("keys_checked", nKeys);
    r.emplace_back("hd_keys_checked", nHD);
    r.emplace_back("problems", problems);
    return r;
}

Value fundrawtransaction(const Array& params, bool fHelp)
{
    if (fHelp || params.size() < 1 || params.size() > 2)
        throw runtime_error(
            "fundrawtransaction <hex> [options]\n"
            "Adds inputs, and a change output if there is change, to a raw transaction that has outputs and no inputs, so that it\n"
            "pays for itself. It does not sign: sign it where the keys are (signrawtransaction) and broadcast it with\n"
            "sendrawtransaction. Returns {hex, fee, changepos}.\n"
            "options: {\"changeAddress\": <address>, \"includeWatching\": <bool>}\n"
            "  changeAddress    where the change goes (default: a new address of this wallet; required with includeWatching)\n"
            "  includeWatching  take the inputs from the watch-only coins (importaddress) instead of the spendable ones, for a\n"
            "                   wallet that follows an address whose key is kept offline");
    RPCTypeCheck(params, {str_type, obj_type});
    if (!IsHex(params[0].get_str()))
        throw JSONRPCError(-22, "TX decode failed");
    CTransaction tx;
    {
        CDataStream ssData(ParseHex(params[0].get_str()), SER_NETWORK, PROTOCOL_VERSION);
        try {
            ssData >> tx;
        } catch (const std::exception&) {
            throw JSONRPCError(-22, "TX decode failed");
        }
        if (!ssData.empty())
            throw JSONRPCError(-22, "TX decode failed: trailing data");
    }
    if (!tx.vin.empty())
        throw JSONRPCError(-8, "The transaction already has inputs: this adds them to one that has none");
    if (tx.vout.empty())
        throw JSONRPCError(-8, "The transaction has no outputs to pay for");

    bool fWatching = false;
    std::string strChange;
    if (params.size() > 1)
    {
        const Object& options = params[1].get_obj();
        const Value& vWatch = find_value(options, "includeWatching");
        if (vWatch.type() == bool_type)
            fWatching = vWatch.get_bool();
        else if (vWatch.type() != null_type)
            throw JSONRPCError(-8, "includeWatching must be true or false");
        const Value& vChange = find_value(options, "changeAddress");
        if (vChange.type() == str_type)
            strChange = vChange.get_str();
        else if (vChange.type() != null_type)
            throw JSONRPCError(-8, "changeAddress must be an address");
    }
    if (fWatching && strChange.empty())
        throw JSONRPCError(-8, "With includeWatching the change has to go to an address you name (changeAddress): this wallet cannot make one that the keys elsewhere control");

    int64 nValueOut = 0;
    for (const CTxOut& out : tx.vout)
    {
        if (out.nValue < 0 || !MoneyRange(out.nValue))
            throw JSONRPCError(-8, "An output has an amount out of range");
        nValueOut += out.nValue;
        if (!MoneyRange(nValueOut))
            throw JSONRPCError(-8, "The outputs add up to more than there can be");
    }

    CScript scriptChange;
    if (!strChange.empty())
    {
        CBitcoinAddress addr(strChange);
        if (!addr.IsValid())
            throw JSONRPCError(-5, "Invalid change address");
        scriptChange.SetDestination(addr.Get());
    }

    LOCK2(cs_main, pwalletMain->cs_wallet);

    // the coins that could pay, largest first
    struct FundCoin { int64 nValue; COutPoint out; unsigned int nInputBytes; };
    std::vector<FundCoin> vCoins;
    // What the input that spends this output will weigh once signed: the outpoint and sequence (41 bytes), the script's length,
    // and the signature script, which depends on the kind of output.
    auto InputBytes = [&](const CScript& scriptPubKey) -> unsigned int {
        txnouttype type;
        std::vector<std::vector<unsigned char> > vSolutions;
        if (!Solver(scriptPubKey, type, vSolutions))
            return 41 + 3 + 148;                     // unknown: a generous guess
        switch (type)
        {
        case TX_PUBKEY:
            return 41 + 1 + 74;                      // <signature>
        case TX_PUBKEYHASH:
            return 41 + 1 + 74 + 34;                 // <signature> <public key>, up to 33 bytes (65 if the key is not compressed: the fee then falls short by 32 bytes, which the rate's 1000-byte steps absorb)
        case TX_MULTISIG:
            return 41 + 3 + 1 + 74 * (unsigned int)std::max(1, ScriptSigArgsExpected(type, vSolutions) - 1);
        case TX_SCRIPTHASH:
        {
            CScript redeem;
            if (pwalletMain->GetCScript(CScriptID(uint160(vSolutions[0])), redeem))
            {
                txnouttype typeInner;
                std::vector<std::vector<unsigned char> > vInner;
                unsigned int nSigs = 1;
                if (Solver(redeem, typeInner, vInner) && typeInner == TX_MULTISIG)
                    nSigs = (unsigned int)std::max(1, ScriptSigArgsExpected(typeInner, vInner) - 1);
                return 41 + 3 + 1 + 74 * nSigs + 3 + (unsigned int)redeem.size();
            }
            return 41 + 3 + 400;                     // a redeem script this wallet does not have (watch-only): about a 3-of-5
        }
        default:
            return 41 + 3 + 148;
        }
    };
    for (const auto& item : pwalletMain->mapWallet)
    {
        const CWalletTx& wtx = item.second;
        if (!wtx.IsFinal() || wtx.GetBlocksToMaturity() > 0 || wtx.GetDepthInMainChain() < 1)
            continue;
        for (unsigned int i = 0; i < wtx.vout.size(); i++)
        {
            if (wtx.IsSpent(i) || wtx.vout[i].nValue <= 0 || pwalletMain->IsLockedCoin(item.first, i))
                continue;
            const bool fOk = fWatching ? pwalletMain->IsWatchOnly(wtx.vout[i]) : pwalletMain->IsMine(wtx.vout[i]);
            if (fOk)
                vCoins.push_back({wtx.vout[i].nValue, COutPoint(item.first, i), InputBytes(wtx.vout[i].scriptPubKey)});
        }
    }
    std::sort(vCoins.begin(), vCoins.end(), [](const FundCoin& a, const FundCoin& b) { return a.nValue > b.nValue; });

    // The fee is for the size the signed transaction will have (each input by what spends it: see InputBytes; the change output
    // is 34 bytes), at the same rate the wallet's own sends pay, and like them it adds one rate for every output under 1 coin
    // (the dust rule of GetMinFee).
    const unsigned int nBaseBytes = ::GetSerializeSize(tx, SER_NETWORK, PROTOCOL_VERSION);
    const int64 nRate = std::max<int64>(nTransactionFee, MIN_TX_FEE);
    int64 nDustOutputs = 0;
    for (const CTxOut& out : tx.vout)
        if (out.nValue < COIN)
            nDustOutputs++;
    auto FeeFor = [&](unsigned int nInputBytes, bool fChange) {
        const unsigned int nBytes = nBaseBytes + nInputBytes + (fChange ? 34 : 0);
        return nRate * (1 + (int64)nBytes / 1000) + nRate * nDustOutputs;
    };

    int64 nValueIn = 0;
    unsigned int nInputBytes = 0;
    size_t nUsed = 0;
    while (nUsed < vCoins.size() && nValueIn < nValueOut + FeeFor(nInputBytes, true))
    {
        nValueIn += vCoins[nUsed].nValue;
        nInputBytes += vCoins[nUsed].nInputBytes;
        nUsed++;
    }
    if (nValueIn < nValueOut + FeeFor(nInputBytes, false))
        throw JSONRPCError(-4, "Insufficient funds");

    int64 nFee = FeeFor(nInputBytes, true);
    int64 nChange = nValueIn - nValueOut - nFee;
    int nChangePos = -1;
    if (nChange < COIN)
    {
        // an output under 1 coin would cost another rate in fee under the dust rule, and is worth no more than that: it goes to the miner
        nFee = nValueIn - nValueOut;
        nChange = 0;
    }
    if (nFee > nMaxTxFee)
        throw JSONRPCError(-8, strprintf("The fee, %s, is more than -maxtxfee (%s). Pay less in one transaction, or raise -maxtxfee.",
                                         FormatMoney(nFee).c_str(), FormatMoney(nMaxTxFee).c_str()));

    for (size_t i = 0; i < nUsed; i++)
        tx.vin.push_back(CTxIn(vCoins[i].out));
    if (nChange > 0)
    {
        if (scriptChange.empty())
        {
            CReserveKey reservekey(pwalletMain.get());
            CPubKey vchPubKey = reservekey.GetReservedKey();
            if (!vchPubKey.IsValid())
                throw JSONRPCError(-12, "Error: Keypool ran out, please call keypoolrefill first");
            reservekey.KeepKey();
            scriptChange.SetDestination(vchPubKey.GetID());
        }
        nChangePos = (int)tx.vout.size();
        tx.vout.push_back(CTxOut(nChange, scriptChange));
    }

    CDataStream ssTx(SER_NETWORK, PROTOCOL_VERSION);
    ssTx << tx;
    Object r;
    r.emplace_back("hex", HexStr(ssTx.begin(), ssTx.end()));
    r.emplace_back("fee", ValueFromAmount(nFee));
    r.emplace_back("changepos", nChangePos);
    return r;
}

// getblocktemplate with a longpollid: waits, holding no lock between looks, until the template it names is out of date
static void WaitForNewWork(const json_spirit::Array& params)
{
    if (params.size() != 1 || params[0].type() != obj_type)
        return;
    const Object oparam = params[0].get_obj();       // a copy: a reference into what get_obj() returns may not live on
    const Value val = find_value(oparam, "longpollid");
    if (val.type() == null_type)
        return;
    if (val.type() != str_type || val.get_str().size() <= 64)
        throw JSONRPCError(-8, "longpollid must be the one of an earlier template");
    const std::string strPrev = val.get_str().substr(0, 64);
    const unsigned int nUpdated = strtoul(val.get_str().c_str() + 64, nullptr, 10);
    const int64 nStart = GetTime();
    while (!fShutdown)
    {
        {
            LOCK(cs_main);
            if (!pindexBest || pindexBest->GetBlockHash().GetHex() != strPrev)
                return;
            const int64 nWaited = GetTime() - nStart;
            if (nWaited >= 600 || (nWaited >= 60 && nTransactionsUpdated != nUpdated))
                return;
        }
        Sleep(100);
    }
    throw JSONRPCError(-1, "Shutting down");
}

// waitfornewblock / waitforblockheight: waits holding no lock between looks, like long polling; the command itself then
// reports the tip. The node waits ten minutes at most, as for a long poll, whatever the timeout (0 included): on a chain
// with hours between blocks, waits whose clients had gone could otherwise take every -rpcmaxconnections slot.
static const int64 MAX_BLOCK_WAIT_MILLIS = 10 * 60 * 1000;
static void WaitForBlock(const std::string& strMethod, const json_spirit::Array& params)
{
    const bool fHeight = strMethod == "waitforblockheight";
    const unsigned int nArgs = fHeight ? 1 : 0;
    if (params.size() < nArgs || params.size() > nArgs + 1)
        return;                         // the command says how it is used
    const int64 nHeight = fHeight ? params[0].get_int64() : 0;
    const int64 nTimeout = params.size() > nArgs ? params[nArgs].get_int64() : 0;
    if (nTimeout < 0)
        throw JSONRPCError(-8, "The timeout may not be negative");

    uint256 hashStart;
    {
        LOCK(cs_main);
        if (pindexBest)
            hashStart = pindexBest->GetBlockHash();
    }
    const int64 nWait = (nTimeout == 0 || nTimeout > MAX_BLOCK_WAIT_MILLIS) ? MAX_BLOCK_WAIT_MILLIS : nTimeout;
    const int64 nStart = GetTimeMillis();
    while (!fShutdown && GetTimeMillis() - nStart < nWait)
    {
        {
            LOCK(cs_main);
            if (pindexBest && (fHeight ? pindexBest->nHeight >= nHeight : pindexBest->GetBlockHash() != hashStart))
                return;
        }
        Sleep(100);
    }
    if (fShutdown)
        throw JSONRPCError(-1, "Shutting down");
}

json_spirit::Value CRPCTable::execute(const std::string &strMethod, const json_spirit::Array &params) const
{
    ActiveRPC active(strMethod);

    // Find method
    const CRPCCommand *pcmd = tableRPC[strMethod];
    if (!pcmd)
        throw JSONRPCError(-32601, "Method not found");

    // Observe safe mode
    string strWarning = GetWarnings("rpc");
    if (strWarning != "" && !GetBoolArg("-disablesafemode") &&
        !pcmd->okSafeMode)
        throw JSONRPCError(-2, string("Safe mode: ") + strWarning);

    try
    {
        if (strMethod == "getblocktemplate")
            WaitForNewWork(params);
        if (strMethod == "waitfornewblock" || strMethod == "waitforblockheight")
            WaitForBlock(strMethod, params);

        // Execute
        Value result;
        {
            LOCK2(cs_main, pwalletMain->cs_wallet);
            result = pcmd->actor(params, false);
        }
        return result;
    }
    catch (std::exception& e)
    {
        throw JSONRPCError(-1, e.what());
    }
}


Object CallRPC(const string& strMethod, const Array& params)
{
    std::string strCookie;
    const bool fCookie = mapArgs["-rpcuser"] == "" && mapArgs["-rpcpassword"] == "" && ReadAuthCookie(strCookie);
    if (mapArgs["-rpcuser"] == "" && mapArgs["-rpcpassword"] == "" && !fCookie)
        throw runtime_error(strprintf(
            _("You must set rpcpassword=<password> in the configuration file:\n%s\n"
              "If the file does not exist, create it with owner-readable-only file permissions."),
                GetConfigFile().string().c_str()));

    // Connect to localhost
    bool fUseSSL = GetBoolArg("-rpcssl");
    asio::io_context io_service;
    ssl::context context(ssl::context::sslv23);
    context.set_options(ssl::context::no_sslv2 | ssl::context::no_sslv3 | ssl::context::no_tlsv1 | ssl::context::no_tlsv1_1);
    asio::ssl::stream<asio::ip::tcp::socket> sslStream(io_service, context);
    SSLIOStreamDevice<asio::ip::tcp> d(sslStream, fUseSSL);
    iostreams::stream< SSLIOStreamDevice<asio::ip::tcp> > tcpStream(d);
    std::iostream* pStream = &tcpStream;
    const std::string strSocket = RPCSocketPath();
#ifdef RPC_UNIX_SOCKET
    asio::local::stream_protocol::iostream localStream;
    if (!strSocket.empty())
    {
        localStream.connect(asio::local::stream_protocol::endpoint(strSocket));
        if (!localStream)
            throw runtime_error("couldn't connect to server");
        pStream = &localStream;
    }
    else
#else
    if (!strSocket.empty())
        throw runtime_error("-rpcunixsocket: Unix sockets are not supported on this system");
#endif
    if (!d.connect(GetArg("-rpcconnect", "127.0.0.1"), GetArg("-rpcport", itostr(DefaultRPCPort()))))
        throw runtime_error("couldn't connect to server");
    std::iostream& stream = *pStream;

    // HTTP basic authentication
    string strUserPass64 = EncodeBase64(fCookie ? strCookie : mapArgs["-rpcuser"] + ":" + mapArgs["-rpcpassword"]);
    map<string, string> mapRequestHeaders;
    mapRequestHeaders["Authorization"] = string("Basic ") + strUserPass64;

    // Send request
    string strRequest = JSONRPCRequest(strMethod, params, 1);
    string strPost = HTTPPost(strRequest, mapRequestHeaders);
    stream << strPost << std::flush;

    // Receive reply
    map<string, string> mapHeaders;
    string strReply;
    int nStatus = ReadHTTP(stream, mapHeaders, strReply);
    if (nStatus == 401)
        throw runtime_error("incorrect rpcuser or rpcpassword (authorization failed)");
    else if (nStatus >= 400 && nStatus != 400 && nStatus != 404 && nStatus != 500)
        throw runtime_error(strprintf("server returned HTTP error %d", nStatus));
    else if (strReply.empty())
        throw runtime_error("no response from server");

    // Parse reply
    Value valReply;
    if (!read_string(strReply, valReply))
        throw runtime_error("couldn't parse reply from server");
    const Object& reply = valReply.get_obj();
    if (reply.empty())
        throw runtime_error("expected reply to have result, error and id properties");

    return reply;
}




template<typename T>
void ConvertTo(Value& value)
{
    if (value.type() == str_type)
    {
        // reinterpret string as unquoted json value
        Value value2;
        string strJSON = value.get_str();
        if (!read_string(strJSON, value2))
            throw runtime_error(string("Error parsing JSON:")+strJSON);
        value = value2.get_value<T>();
    }
    else
    {
        value = value.get_value<T>();
    }
}

// Convert strings to command-specific RPC representation
Array RPCConvertValues(const std::string &strMethod, const std::vector<std::string> &strParams)
{
    Array params;
    for (const std::string &param : strParams)
        params.push_back(param);

    int n = params.size();

    //
    // Special case non-string parameter types
    //
    if (strMethod == "setgenerate"            && n > 0) ConvertTo<bool>(params[0]);
    if (strMethod == "gethdseed"              && n > 0) ConvertTo<bool>(params[0]);
    if (strMethod == "exportblocks"           && n > 1) ConvertTo<int64_t>(params[1]);
    if (strMethod == "exportblocks"           && n > 2) ConvertTo<int64_t>(params[2]);
    if (strMethod == "estimatefee"            && n > 0) ConvertTo<int64_t>(params[0]);
    if (strMethod == "logging"                && n > 0) ConvertTo<Array>(params[0]);
    if (strMethod == "logging"                && n > 1) ConvertTo<Array>(params[1]);
    if (strMethod == "fundrawtransaction"     && n > 1) ConvertTo<Object>(params[1]);
    if (strMethod == "importaddress"          && n > 1) ConvertTo<bool>(params[1]);
    if (strMethod == "importpubkey"           && n > 1) ConvertTo<bool>(params[1]);
    if (strMethod == "importprivkey"          && n > 2) ConvertTo<int64_t>(params[2]);
    if (strMethod == "importwalletencrypted"  && n > 2) ConvertTo<bool>(params[2]);
    if (strMethod == "getwatchonlybalance"    && n > 0) ConvertTo<int64_t>(params[0]);
    if (strMethod == "listwatchonlyunspent"   && n > 0) ConvertTo<int64_t>(params[0]);
    if (strMethod == "generate"               && n > 0) ConvertTo<int64_t>(params[0]);
    if (strMethod == "getnodeaddresses"       && n > 0) ConvertTo<int64_t>(params[0]);
    if (strMethod == "setban"                 && n > 2) ConvertTo<int64_t>(params[2]);
    if (strMethod == "setban"                 && n > 3) ConvertTo<bool>(params[3]);
    if (strMethod == "setgenerate"            && n > 1) ConvertTo<int64_t>(params[1]);
    if (strMethod == "sendtoaddress"          && n > 1) ConvertTo<double>(params[1]);
    if (strMethod == "burncoin"              && n > 0) ConvertTo<double>(params[0]);
    if (strMethod == "burnforpartner"         && n > 0) ConvertTo<double>(params[0]);
    if (strMethod == "settxfee"               && n > 0) ConvertTo<double>(params[0]);
    if (strMethod == "bumpfee"                && n > 1) ConvertTo<double>(params[1]);
    if (strMethod == "setmininput"            && n > 0) ConvertTo<double>(params[0]);
    if (strMethod == "getreceivedbyaddress"   && n > 1) ConvertTo<int64_t>(params[1]);
    if (strMethod == "getreceivedbyaccount"   && n > 1) ConvertTo<int64_t>(params[1]);
    if (strMethod == "listreceivedbyaddress"  && n > 0) ConvertTo<int64_t>(params[0]);
    if (strMethod == "listreceivedbyaddress"  && n > 1) ConvertTo<bool>(params[1]);
    if (strMethod == "listreceivedbyaccount"  && n > 0) ConvertTo<int64_t>(params[0]);
    if (strMethod == "listreceivedbyaccount"  && n > 1) ConvertTo<bool>(params[1]);
    if (strMethod == "getbalance"             && n > 1) ConvertTo<int64_t>(params[1]);
    if (strMethod == "getblockhash"           && n > 0) ConvertTo<int64_t>(params[0]);
    if (strMethod == "waitfornewblock"        && n > 0) ConvertTo<int64_t>(params[0]);
    if (strMethod == "waitforblockheight"     && n > 0) ConvertTo<int64_t>(params[0]);
    if (strMethod == "waitforblockheight"     && n > 1) ConvertTo<int64_t>(params[1]);
    if (strMethod == "move"                   && n > 2) ConvertTo<double>(params[2]);
    if (strMethod == "move"                   && n > 3) ConvertTo<int64_t>(params[3]);
    if (strMethod == "sendfrom"               && n > 2) ConvertTo<double>(params[2]);
    if (strMethod == "sendfrom"               && n > 3) ConvertTo<int64_t>(params[3]);
    if (strMethod == "listtransactions"       && n > 1) ConvertTo<int64_t>(params[1]);
    if (strMethod == "listtransactions"       && n > 2) ConvertTo<int64_t>(params[2]);
    if (strMethod == "listaccounts"           && n > 0) ConvertTo<int64_t>(params[0]);
    if (strMethod == "walletpassphrase"       && n > 1) ConvertTo<int64_t>(params[1]);
    if (strMethod == "sethdseed"              && n > 1) ConvertTo<bool>(params[1]);
    if (strMethod == "getblocktemplate"       && n > 0) ConvertTo<Object>(params[0]);
    if (strMethod == "submitblock"            && n > 1) ConvertTo<Object>(params[1]);
    if (strMethod == "getblockheader"         && n > 1) ConvertTo<bool>(params[1]);
    if (strMethod == "getblock"               && n > 1)
    {
        // true/false or an integer verbosity: keep whichever JSON type was given
        Value v;
        if (!read_string(params[1].get_str(), v))
            throw runtime_error("Error parsing JSON:" + params[1].get_str());
        params[1] = v;
    }
    if (strMethod == "getchaintxstats"        && n > 0) ConvertTo<int>(params[0]);
    if (strMethod == "listsinceblock"         && n > 1) ConvertTo<int64_t>(params[1]);
    if (strMethod == "sendmany"               && n > 1) ConvertTo<Object>(params[1]);
    if (strMethod == "sendmany"               && n > 2) ConvertTo<int64_t>(params[2]);
    if (strMethod == "addmultisigaddress"     && n > 0) ConvertTo<int64_t>(params[0]);
    if (strMethod == "addmultisigaddress"     && n > 1) ConvertTo<Array>(params[1]);
    if (strMethod == "listunspent"            && n > 0) ConvertTo<int64_t>(params[0]);
    if (strMethod == "listunspent"            && n > 1) ConvertTo<int64_t>(params[1]);
    if (strMethod == "lockunspent"            && n > 0) ConvertTo<bool>(params[0]);
    if (strMethod == "lockunspent"            && n > 1) ConvertTo<Array>(params[1]);
    if (strMethod == "getrawtransaction"      && n > 1) ConvertTo<int64_t>(params[1]);
    if (strMethod == "gettxout"               && n > 1) ConvertTo<int64_t>(params[1]);
    if (strMethod == "gettxout"               && n > 2) ConvertTo<bool>(params[2]);
    if (strMethod == "testmempoolaccept"      && n > 0) ConvertTo<Array>(params[0]);
    if (strMethod == "prioritisetransaction"  && n > 1) ConvertTo<double>(params[1]);
    if (strMethod == "prioritisetransaction"  && n > 2) ConvertTo<int64_t>(params[2]);
    if (strMethod == "createrawtransaction"   && n > 0) ConvertTo<Array>(params[0]);
    if (strMethod == "createrawtransaction"   && n > 1) ConvertTo<Object>(params[1]);
    if (strMethod == "signrawtransaction"     && n > 1) ConvertTo<Array>(params[1]);
    if (strMethod == "signrawtransaction"     && n > 2) ConvertTo<Array>(params[2]);

    return params;
}

int CommandLineRPC(int argc, char *argv[])
{
    string strPrint;
    int nRet = 0;
    try
    {
        // Skip switches
        while (argc > 1 && IsSwitchChar(argv[1][0]))
        {
            argc--;
            argv++;
        }

        // Method
        if (argc < 2)
            throw runtime_error("too few parameters");
        string strMethod = argv[1];

        // Parameters default to strings
        std::vector<std::string> strParams(&argv[2], &argv[argc]);
        Array params = RPCConvertValues(strMethod, strParams);

        // Execute
        Object reply = CallRPC(strMethod, params);

        // Parse reply
        const Value& result = find_value(reply, "result");
        const Value& error  = find_value(reply, "error");

        if (error.type() != null_type)
        {
            // Error
            strPrint = "error: " + write_string(error, false);
            int code = find_value(error.get_obj(), "code").get_int();
            nRet = abs(code);
        }
        else
        {
            // Result
            if (result.type() == null_type)
                strPrint = "";
            else if (result.type() == str_type)
                strPrint = result.get_str();
            else
                strPrint = write_string(result, true);
        }
    }
    catch (std::exception& e)
    {
        strPrint = string("error: ") + e.what();
        nRet = 87;
    }
    catch (...)
    {
        PrintException(nullptr, "CommandLineRPC()");
    }

    if (strPrint != "")
    {
        fprintf((nRet == 0 ? stdout : stderr), "%s\n", strPrint.c_str());
    }
    return nRet;
}




#ifdef TEST
int main(int argc, char *argv[])
{
#ifdef _MSC_VER
    // Turn off microsoft heap dump noise
    _CrtSetReportMode(_CRT_WARN, _CRTDBG_MODE_FILE);
    _CrtSetReportFile(_CRT_WARN, CreateFile("NUL", GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, 0));
#endif
    setbuf(stdin, nullptr);
    setbuf(stdout, nullptr);
    setbuf(stderr, nullptr);

    try
    {
        if (argc >= 2 && string(argv[1]) == "-server")
        {
            LogPrintf("server ready\n");
            ThreadRPCServer(nullptr);
        }
        else
        {
            return CommandLineRPC(argc, argv);
        }
    }
    catch (std::exception& e) {
        PrintException(&e, "main()");
    } catch (...) {
        PrintException(nullptr, "main()");
    }
    return 0;
}
#endif

const CRPCTable tableRPC;
