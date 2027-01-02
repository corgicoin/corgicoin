// Copyright (c) 2009-2010 Satoshi Nakamoto
// Copyright (c) 2009-2012 The Bitcoin developers
// Copyright (c) 2011-2012 Litecoin Developers
// Copyright (c) 2013 Dogecoin Developers
// Copyright (c) 2014-2026 Corgicoin Developers
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_NET_H
#define BITCOIN_NET_H

#include <deque>
#include <array>
#include <atomic>
#include <limits>
#include <openssl/rand.h>

#ifndef WIN32
#include <arpa/inet.h>
#endif

#include "mruset.h"
#include "netbase.h"
#include "protocol.h"
#include "addrman.h"
#include "logging.h"

#if defined(__SANITIZE_THREAD__)
#include <sanitizer/tsan_interface.h>
#endif

class CRequestTracker;
class CNode;
class CBlockIndex;
extern std::atomic<int> nBestHeight;



inline unsigned int ReceiveBufferSize() { return 1000*GetArg("-maxreceivebuffer", 5*1000); }
/** The most peers this node keeps (-maxconnections), less than select() can hold. */
int GetMaxConnections();
/** Most items a peer may have waiting to be asked for (50000 is the most one inv message can announce). */
static const size_t MAPASKFOR_MAX_SZ = 50000;
/** Most getdata items kept for one peer while earlier ones are being answered. */
static const size_t MAX_GETDATA_QUEUE = 100000;

inline unsigned int SendBufferSize() { return 1000*GetArg("-maxsendbuffer", 1*1000); }

void AddOneShot(std::string strDest);
bool RecvLine(SOCKET hSocket, std::string& strLine);
bool GetMyExternalIP(CNetAddr& ipRet);
void AddressCurrentlyConnected(const CService& addr);
CNode* FindNode(const CNetAddr& ip);
CNode* FindNode(const CService& ip);
CNode* FindNode(std::string addrName);
bool OpenNetworkConnection(const CAddress& addrConnect, CSemaphoreGrant *grantOutbound = nullptr, const char *strDest = nullptr, bool fOneShot = false);
CNode* ConnectNode(CAddress addrConnect, const char *strDest = nullptr, int64 nTimeout=0);
void MapPort();
unsigned short GetListenPort();
bool BindListenPort(const CService &bindAddr, std::string& strError=REF(std::string()));
void StartNode(void* parg);
// banlist.dat persistence: load at startup; dump writes only if bans changed
void LoadBanlist();
void DumpBanlist();
// anchors.dat: up to two outbound peers kept across a restart, tried before any other address (so a restart does not hand a
// connection slot to whoever an attacker put into the address table). Read, and the file removed, at start; written at stop.
void LoadAnchors();
bool StopNode();

enum class Local
{
    None,    // unknown
    If,      // address a local interface listens on
    Bind,    // address explicit bound to
    Upnp,    // address reported by UPnP
    Irc,     // deprecated, no longer used (kept for binary compatibility)
    Http,    // address reported by whatismyip.com and similars
    Manual,  // address explicitly specified (-externalip=)

    Max
};

void SetLimited(enum Network net, bool fLimited = true);
bool IsLimited(enum Network net);
bool IsLimited(const CNetAddr& addr);
bool AddLocal(const CService& addr, int nScore = static_cast<int>(Local::None));
bool AddLocal(const CNetAddr& addr, int nScore = static_cast<int>(Local::None));
bool SeenLocal(const CService& addr);
bool IsLocal(const CService& addr);
bool GetLocal(CService &addr, const CNetAddr *paddrPeer = nullptr);
bool IsReachable(const CNetAddr &addr);
void SetReachable(enum Network net, bool fFlag = true);
CAddress GetLocalAddress(const CNetAddr *paddrPeer = nullptr);


enum class MsgType : unsigned int
{
    Tx = 1,
    Block = 2
};

class CRequestTracker
{
public:
    void (*fn)(void*, CDataStream&);
    void* param1;

    explicit CRequestTracker(void (*fnIn)(void*, CDataStream&)=nullptr, void* param1In=nullptr)
    {
        fn = fnIn;
        param1 = param1In;
    }

    bool IsNull()
    {
        return fn == nullptr;
    }
};


/** Thread types */
enum class ThreadId
{
    SocketHandler,
    OpenConnections,
    MessageHandler,
    Miner,
    RpcListener,
    Upnp,
    DnsSeed,
    AddedConnections,
    DumpAddress,
    RpcHandler,

    Max
};

extern bool fClient;
extern bool fDiscover;
extern bool fUseUPnP;
extern uint64 nLocalServices;
extern uint64 nLocalHostNonce;
extern std::array<std::atomic<int>, static_cast<int>(ThreadId::Max)> vnThreadsRunning;   // read by StopNode while the threads count themselves in and out
extern CAddrMan addrman;

/** The most addresses taken from one peer at once, and queued for one peer */
static const unsigned int MAX_ADDR_BURST = 1000;
extern std::vector<CNode*> vNodes;
extern CCriticalSection cs_vNodes;
extern std::map<CInv, CDataStream> mapRelay;
extern std::deque<std::pair<int64, CInv> > vRelayExpiration;
extern CCriticalSection cs_mapRelay;
/** The time of the last request for each item that a peer announced to us. A peer chooses what it announces, so this is bounded:
 *  the oldest entries are dropped when it is full. (It used to grow by every hash a peer ever announced and never delivered.) */
class CAskedForMap
{
public:
    static const size_t MAX_SIZE = 50000;
    int64& operator[](const CInv& inv)
    {
        auto it = map.find(inv);
        if (it != map.end())
            return it->second;
        order.push_back(inv);
        // also on the queue's own size: entries are normally erased from the map when the item arrives, which leaves
        // their names in the queue, and without this it would grow by one for every transaction ever received
        if (map.size() >= MAX_SIZE || order.size() > 2 * MAX_SIZE)
            Trim();
        return map[inv];
    }
    size_t erase(const CInv& inv) { return map.erase(inv); }
    size_t size() const { return map.size(); }
private:
    void Trim()
    {
        // drop the oldest until there is room; names in the queue that were erased since are skipped
        while (!order.empty() && (map.size() >= MAX_SIZE || order.size() > 2 * MAX_SIZE))
        {
            map.erase(order.front());
            order.pop_front();
        }
    }
    std::map<CInv, int64> map;
    std::deque<CInv> order;
};
extern CAskedForMap mapAlreadyAskedFor;

// Manually-added peers (-addnode at startup, plus the `addnode` RPC).
extern std::vector<std::string> vAddedNodes;
extern CCriticalSection cs_vAddedNodes;

// Network traffic totals (bytes), across all peers since startup.
uint64 GetTotalBytesRecv();
uint64 GetTotalBytesSent();
void RecordBytesRecv(uint64 nBytes);
void RecordBytesSent(uint64 nBytes);

/** -maxuploadtarget: a cap on what the node sends in a 24 hour cycle (0: none). Once most of it is gone the node stops serving
 *  old blocks (the load that a node that is syncing puts on it); once all of it is gone, it stops serving blocks. */
void SetMaxUploadTarget(uint64 nBytesPerCycle);
/** fHistorical: the question is about a block old enough that serving it is not part of keeping the network up to date. */
bool UploadTargetReached(bool fHistorical);
uint64 GetUploadTarget();
uint64 GetUploadBytesLeft();
int64 GetUploadTimeLeft();

// How often to send a latency-measuring ping to each peer (BIP31).
constexpr int64 PING_INTERVAL_SECONDS = 2 * 60;
// Disconnect a BIP31 peer whose ping goes unanswered this long (-pingtimeout).
constexpr int64 DEFAULT_PING_TIMEOUT_SECONDS = 20 * 60;




class CNodeStats
{
public:
    uint64 nServices;
    int64 nLastSend;
    int64 nLastRecv;
    int64 nTimeConnected;
    std::string addrName;
    int nVersion;
    std::string strSubVer;
    bool fInbound;
    int64 nReleaseTime;
    int nStartingHeight;
    int nMisbehavior;
    uint64 nSendBytes;
    uint64 nRecvBytes;
    size_t nAddrKnown;  // addresses remembered for this peer (bounded)
    size_t nGetDataQueued;  // getdata items waiting for send-buffer room
    double dPingTime;   // seconds; 0 if never measured
    double dPingWait;   // seconds an outstanding ping has been waiting; 0 if none
    double dMinPing;    // seconds; 0 if never measured
    std::string addrLocal;
};





/** Information about a peer */
class CNode
{
public:
    // socket
    uint64 nServices;
    SOCKET hSocket;
    CDataStream vSend;
    CDataStream vRecv;
    CCriticalSection cs_vSend;
    CCriticalSection cs_subver;      // strSubVer: written by the version handler, copied by getpeerinfo (which holds only cs_vNodes)
    CCriticalSection cs_vRecv;
    std::atomic<int64> nLastSend;   // written by the socket thread, read by getpeerinfo and the handlers
    std::atomic<int64> nLastRecv;
    int64 nLastSendEmpty;
    int64 nTimeConnected;
    int nHeaderStart;
    unsigned int nMessageStart;
    CAddress addr;
    std::string addrName;
    CService addrLocal;
    int nVersion;
    std::string strSubVer;
    bool fOneShot;
    bool fClient;
    bool fInbound;
    std::atomic<bool> fNetworkNode;     // set by the connecting thread after the node is already visible to the others
    bool fSuccessfullyConnected;
    std::atomic<bool> fDisconnect;   // set from any thread (Misbehaving, the message handler, RPC); only the socket thread closes the socket
    CSemaphoreGrant grantOutbound;
protected:
    std::atomic<int> nRefCount;      // changed under cs_vNodes or, when a list of peers is given back, without it

    // Denial-of-service detection/prevention
    // Key is ip address, value is banned-until-time
    static std::map<CNetAddr, int64> setBanned;
    static CCriticalSection cs_setBanned;
    static bool fBanlistDirty;  // setBanned changed since the last banlist.dat write
    int nMisbehavior;

public:
    int64 nReleaseTime;
    double dGetHeadersTokens;     // getheaders answered for this peer: a bucket of MAX_GETHEADERS_BURST, refilled one a second (see ProcessMessage)
    int64 nGetHeadersTokensTime;
    double dGetBlocksTokens;      // the same bucket for getblocks (MAX_GETBLOCKS_BURST)
    int64 nGetBlocksTokensTime;
    bool fGetBlocksThrottleLogged;  // the first refusal is logged, not every one
    // The newest getblocks refused for want of a token (its locator and hashStop): answered by SendMessages once a token is
    // back, since the peer does not ask the same thing again and its sync would stall until the next block
    bool fGetBlocksPending;
    std::vector<uint256> vGetBlocksPendingHave;
    uint256 hashGetBlocksPendingStop;
    std::map<uint256, CRequestTracker> mapRequests;
    CCriticalSection cs_mapRequests;
    uint256 hashContinue;
    CBlockIndex* pindexLastGetBlocksBegin;
    uint256 hashLastGetBlocksEnd;
    int nStartingHeight;

    // flood relay
    std::vector<CAddress> vAddrToSend;
    // Addresses this peer already has or has told us. It is filled by what the peer sends, so it is bounded: each distinct
    // address cost about 100 bytes, an addr message of 1000 of them carried no penalty, and the set was cleared once a day.
    mruset<CAddress> setAddrKnown;
    bool fGetAddr;
    bool fSentAddr;             // our answer to its getaddr was made: once a connection
    double dAddrTokens;         // how many more of its addresses are taken now (see "addr" in main.cpp)
    int64 nAddrTokensLast;
    std::set<uint256> setKnown;

    // inventory based relay
    mruset<CInv> setInventoryKnown;
    std::vector<CInv> vInventoryToSend;
    CCriticalSection cs_inventory;
    std::multimap<int64, CInv> mapAskFor;
    // getdata items still to be answered. A reply is only built while the send buffer has room; the rest waits here.
    std::deque<CInv> vRecvGetData;

    // traffic accounting
    std::atomic<uint64> nSendBytes;
    std::atomic<uint64> nRecvBytes;

    // BIP31 ping/pong latency measurement
    std::atomic<uint64> nPingNonceSent;     // nonce of the outstanding ping, 0 if none
    std::atomic<int64> nPingUsecStart;      // when the outstanding ping was sent (micros)
    int64 nPingUsecTime;       // last measured round trip (micros)
    std::atomic<int64> nMinPingUsecTime;    // best round trip seen (micros); INT64_MAX if none
    int64 nMinFeeFilter;       // feefilter: this peer wants no transaction announced that pays less than this (satoshi per kB); 0: none
    // headers-first (-headersfirst): what this peer has told us of its chain, and which blocks we are waiting for from it
    CBlockIndex* pindexBestKnown;                   // the most-work header it has sent us (a header index entry or a block index one)
    bool fSyncStarted;                              // we have asked it for headers
    bool fSyncing;                                  // and it has not yet said it has no more
    int nUnconnectingHeaders;                       // headers messages from it that did not connect
    int64 nSyncRequestTime;                         // when the getheaders it has not yet answered was sent
    int64 nHeadersRetryTime;                        // do not ask it for headers again before this (it sent a header that failed a time check)
    int64 nShortAnswerTime;                         // when it last answered for headers with none although it claims a longer chain (0: it has not)
    int nHeadersAskedFrom;                          // the height of the header the request it has not answered started from (an answer must get past it)
    bool fMinWorkHeld;                              // its best known header chain has less work than -minimumchainwork: no blocks are asked for (logged once)
    int64 nHeadersFallbackUntil;                    // until then this peer is synced the old way (getblocks), because a silent peer made us ask it
    std::map<uint256, int64> mapBlocksInFlight;     // block hash -> when we asked it for the block
    bool fPingQueued;          // `ping` RPC asked for an immediate ping

    CNode(SOCKET hSocketIn, CAddress addrIn, std::string addrNameIn = "", bool fInboundIn=false) : vSend(SER_NETWORK, MIN_PROTO_VERSION), vRecv(SER_NETWORK, MIN_PROTO_VERSION)
    {
        nServices = 0;
        hSocket = hSocketIn;
        nLastSend = 0;
        nLastRecv = 0;
        nLastSendEmpty = GetTime();
        nTimeConnected = GetTime();
        nHeaderStart = -1;
        nMessageStart = -1;
        addr = addrIn;
        addrName = addrNameIn == "" ? addr.ToStringIPPort() : addrNameIn;
        nVersion = 0;
        strSubVer = "";
        fOneShot = false;
        fClient = false; // set by version message
        fInbound = fInboundIn;
        fNetworkNode = false;
        fSuccessfullyConnected = false;
        fDisconnect = false;
        nRefCount = 0;
        nReleaseTime = 0;
        hashContinue = 0;
        pindexLastGetBlocksBegin = 0;
        hashLastGetBlocksEnd = 0;
        nStartingHeight = -1;
        fGetAddr = false;
        nMisbehavior = 0;
        dGetHeadersTokens = 100;
        nGetHeadersTokensTime = 0;
        dGetBlocksTokens = 100;     // MAX_GETBLOCKS_BURST
        nGetBlocksTokensTime = 0;
        fGetBlocksThrottleLogged = false;
        fGetBlocksPending = false;
        hashGetBlocksPendingStop = 0;
        nSendBytes = 0;
        nRecvBytes = 0;
        nPingNonceSent = 0;
        nPingUsecStart = 0;
        nPingUsecTime = 0;
        nMinPingUsecTime = std::numeric_limits<int64>::max();
        fPingQueued = false;
        nMinFeeFilter = 0;
        pindexBestKnown = nullptr;
        fSyncStarted = false;
        fSyncing = false;
        nUnconnectingHeaders = 0;
        nSyncRequestTime = 0;
        nHeadersRetryTime = 0;
        nShortAnswerTime = 0;
        nHeadersAskedFrom = 0;
        fMinWorkHeld = false;
        nHeadersFallbackUntil = 0;
        setInventoryKnown.max_size(SendBufferSize() / 1000);
        setAddrKnown.max_size(5000);
        fSentAddr = false;
        dAddrTokens = MAX_ADDR_BURST;
        nAddrTokensLast = GetTime();

        // Be shy and don't send version until we hear
        if (!fInbound)
            PushVersion();
    }

    ~CNode() noexcept
    {
        if (hSocket != INVALID_SOCKET)
        {
            closesocket(hSocket);
            hSocket = INVALID_SOCKET;
        }

#if defined(__SANITIZE_THREAD__)
        // The per-peer mutexes are plain std::recursive_mutex, which never tells ThreadSanitizer that it is gone; a later peer
        // allocated at the same address would inherit the lock order of this one and report an inversion that cannot happen
        __tsan_mutex_destroy(&cs_vSend, 0);
        __tsan_mutex_destroy(&cs_vRecv, 0);
        __tsan_mutex_destroy(&cs_subver, 0);
#endif
    }

private:
    CNode(const CNode&) = delete;
    void operator=(const CNode&) = delete;
public:


    int GetRefCount()
    {
        return std::max(nRefCount.load(), 0) + (GetTime() < nReleaseTime ? 1 : 0);
    }

    CNode* AddRef(int64 nTimeout=0)
    {
        if (nTimeout != 0)
            nReleaseTime = std::max(nReleaseTime, GetTime() + nTimeout);
        else
            nRefCount++;
        return this;
    }

    void Release()
    {
        nRefCount--;
    }



    void AddAddressKnown(const CAddress& addr)
    {
        setAddrKnown.insert(addr);
    }

    void PushAddress(const CAddress& addr)
    {
        // Known checking here is only to save space from duplicates.
        // SendMessages will filter it again for knowns that were added
        // after addresses were pushed.
        if (addr.IsValid() && !setAddrKnown.count(addr))
        {
            if (vAddrToSend.size() >= MAX_ADDR_BURST)
                vAddrToSend[GetRand(vAddrToSend.size())] = addr;     // full: not let grow without bound
            else
                vAddrToSend.push_back(addr);
        }
    }


    void AddInventoryKnown(const CInv& inv)
    {
        {
            LOCK(cs_inventory);
            setInventoryKnown.insert(inv);
        }
    }

    void PushInventory(const CInv& inv)
    {
        {
            LOCK(cs_inventory);
            // (a peer that does not read what it is sent must not make this list grow without bound)
            if (!setInventoryKnown.count(inv) && vInventoryToSend.size() < 50000)
                vInventoryToSend.push_back(inv);
        }
    }

    void AskFor(const CInv& inv)
    {
        // We're using mapAskFor as a priority queue,
        // the key is the earliest time the request can be sent
        // A peer can announce 50000 items per message and never deliver any of them: keep what is asked for per peer bounded
        if (mapAskFor.size() >= MAPASKFOR_MAX_SZ)
            return;
        int64& nRequestTime = mapAlreadyAskedFor[inv];
        LogPrint(LOG_NET, "askfor %s   %" PRI64d "\n", inv.ToString().c_str(), nRequestTime);

        // Make sure not to reuse time indexes to keep things in the same order
        int64 nNow = (GetTime() - 1) * 1000000;
        static int64 nLastTime;
        ++nLastTime;
        nNow = std::max(nNow, nLastTime);
        nLastTime = nNow;

        // Each retry is 2 minutes after the last
        nRequestTime = std::max(nRequestTime + 2 * 60 * 1000000, nNow);
        mapAskFor.insert({nRequestTime, inv});
    }



    // the size of the send buffer, read under its lock (the socket thread erases from it as it sends)
    size_t SendBufferBytes()
    {
        LOCK(cs_vSend);
        return vSend.size();
    }

    void BeginMessage(const char* pszCommand)
    {
        ENTER_CRITICAL_SECTION(cs_vSend);
        if (nHeaderStart != -1)
            AbortMessage();
        nHeaderStart = vSend.size();
        vSend << CMessageHeader(pszCommand, 0);
        nMessageStart = vSend.size();
        LogDebug("sending: %s ", pszCommand);
    }

    void AbortMessage()
    {
        if (nHeaderStart < 0)
            return;
        vSend.resize(nHeaderStart);
        nHeaderStart = -1;
        nMessageStart = -1;
        LEAVE_CRITICAL_SECTION(cs_vSend);

        LogDebug("(aborted)\n");
    }

    void EndMessage()
    {
        if (fRegTest && mapArgs.count("-dropmessagestest") && GetRand(atoi(mapArgs["-dropmessagestest"])) == 0)   // test hook, regtest only (as on receive)
        {
            LogPrintf("dropmessages DROPPING SEND MESSAGE\n");
            AbortMessage();
            return;
        }

        if (nHeaderStart < 0)
            return;

        // Set the size
        unsigned int nSize = vSend.size() - nMessageStart;
        memcpy(reinterpret_cast<char*>(&vSend[nHeaderStart]) + CMessageHeader::MESSAGE_SIZE_OFFSET, &nSize, sizeof(nSize));

        // Set the checksum
        uint256 hash = Hash(vSend.begin() + nMessageStart, vSend.end());
        unsigned int nChecksum = 0;
        memcpy(&nChecksum, &hash, sizeof(nChecksum));
        assert(nMessageStart - nHeaderStart >= CMessageHeader::CHECKSUM_OFFSET + sizeof(nChecksum));
        memcpy(reinterpret_cast<char*>(&vSend[nHeaderStart]) + CMessageHeader::CHECKSUM_OFFSET, &nChecksum, sizeof(nChecksum));

        LogDebug("(%d bytes)\n", nSize);

        nHeaderStart = -1;
        nMessageStart = -1;
        LEAVE_CRITICAL_SECTION(cs_vSend);
    }

    void EndMessageAbortIfEmpty()
    {
        if (nHeaderStart < 0)
            return;
        int nSize = vSend.size() - nMessageStart;
        if (nSize > 0)
            EndMessage();
        else
            AbortMessage();
    }



    void PushVersion();


    void PushMessage(const char* pszCommand)
    {
        try
        {
            BeginMessage(pszCommand);
            EndMessage();
        }
        catch (...)
        {
            AbortMessage();
            throw;
        }
    }

    template<typename T1>
    void PushMessage(const char* pszCommand, const T1& a1)
    {
        try
        {
            BeginMessage(pszCommand);
            vSend << a1;
            EndMessage();
        }
        catch (...)
        {
            AbortMessage();
            throw;
        }
    }

    template<typename T1, typename T2>
    void PushMessage(const char* pszCommand, const T1& a1, const T2& a2)
    {
        try
        {
            BeginMessage(pszCommand);
            vSend << a1 << a2;
            EndMessage();
        }
        catch (...)
        {
            AbortMessage();
            throw;
        }
    }

    template<typename T1, typename T2, typename T3>
    void PushMessage(const char* pszCommand, const T1& a1, const T2& a2, const T3& a3)
    {
        try
        {
            BeginMessage(pszCommand);
            vSend << a1 << a2 << a3;
            EndMessage();
        }
        catch (...)
        {
            AbortMessage();
            throw;
        }
    }

    template<typename T1, typename T2, typename T3, typename T4>
    void PushMessage(const char* pszCommand, const T1& a1, const T2& a2, const T3& a3, const T4& a4)
    {
        try
        {
            BeginMessage(pszCommand);
            vSend << a1 << a2 << a3 << a4;
            EndMessage();
        }
        catch (...)
        {
            AbortMessage();
            throw;
        }
    }

    template<typename T1, typename T2, typename T3, typename T4, typename T5>
    void PushMessage(const char* pszCommand, const T1& a1, const T2& a2, const T3& a3, const T4& a4, const T5& a5)
    {
        try
        {
            BeginMessage(pszCommand);
            vSend << a1 << a2 << a3 << a4 << a5;
            EndMessage();
        }
        catch (...)
        {
            AbortMessage();
            throw;
        }
    }

    template<typename T1, typename T2, typename T3, typename T4, typename T5, typename T6>
    void PushMessage(const char* pszCommand, const T1& a1, const T2& a2, const T3& a3, const T4& a4, const T5& a5, const T6& a6)
    {
        try
        {
            BeginMessage(pszCommand);
            vSend << a1 << a2 << a3 << a4 << a5 << a6;
            EndMessage();
        }
        catch (...)
        {
            AbortMessage();
            throw;
        }
    }

    template<typename T1, typename T2, typename T3, typename T4, typename T5, typename T6, typename T7>
    void PushMessage(const char* pszCommand, const T1& a1, const T2& a2, const T3& a3, const T4& a4, const T5& a5, const T6& a6, const T7& a7)
    {
        try
        {
            BeginMessage(pszCommand);
            vSend << a1 << a2 << a3 << a4 << a5 << a6 << a7;
            EndMessage();
        }
        catch (...)
        {
            AbortMessage();
            throw;
        }
    }

    template<typename T1, typename T2, typename T3, typename T4, typename T5, typename T6, typename T7, typename T8>
    void PushMessage(const char* pszCommand, const T1& a1, const T2& a2, const T3& a3, const T4& a4, const T5& a5, const T6& a6, const T7& a7, const T8& a8)
    {
        try
        {
            BeginMessage(pszCommand);
            vSend << a1 << a2 << a3 << a4 << a5 << a6 << a7 << a8;
            EndMessage();
        }
        catch (...)
        {
            AbortMessage();
            throw;
        }
    }

    template<typename T1, typename T2, typename T3, typename T4, typename T5, typename T6, typename T7, typename T8, typename T9>
    void PushMessage(const char* pszCommand, const T1& a1, const T2& a2, const T3& a3, const T4& a4, const T5& a5, const T6& a6, const T7& a7, const T8& a8, const T9& a9)
    {
        try
        {
            BeginMessage(pszCommand);
            vSend << a1 << a2 << a3 << a4 << a5 << a6 << a7 << a8 << a9;
            EndMessage();
        }
        catch (...)
        {
            AbortMessage();
            throw;
        }
    }


    void PushRequest(const char* pszCommand,
                     void (*fn)(void*, CDataStream&), void* param1)
    {
        uint256 hashReply;
        GetRandBytes((unsigned char*)&hashReply, sizeof(hashReply));

        {
            LOCK(cs_mapRequests);
            mapRequests[hashReply] = CRequestTracker(fn, param1);
        }

        PushMessage(pszCommand, hashReply);
    }

    template<typename T1>
    void PushRequest(const char* pszCommand, const T1& a1,
                     void (*fn)(void*, CDataStream&), void* param1)
    {
        uint256 hashReply;
        GetRandBytes((unsigned char*)&hashReply, sizeof(hashReply));

        {
            LOCK(cs_mapRequests);
            mapRequests[hashReply] = CRequestTracker(fn, param1);
        }

        PushMessage(pszCommand, hashReply, a1);
    }

    template<typename T1, typename T2>
    void PushRequest(const char* pszCommand, const T1& a1, const T2& a2,
                     void (*fn)(void*, CDataStream&), void* param1)
    {
        uint256 hashReply;
        GetRandBytes((unsigned char*)&hashReply, sizeof(hashReply));

        {
            LOCK(cs_mapRequests);
            mapRequests[hashReply] = CRequestTracker(fn, param1);
        }

        PushMessage(pszCommand, hashReply, a1, a2);
    }



    void PushGetBlocks(CBlockIndex* pindexBegin, uint256 hashEnd);
    bool IsSubscribed(unsigned int nChannel);
    void Subscribe(unsigned int nChannel, unsigned int nHops=0);
    void CancelSubscribe(unsigned int nChannel);
    void CloseSocketDisconnect();
    void Cleanup();
    // Gives back what a node queued while it was connected (see the definition). Called on a node that has left vNodes.
    // True once done; false when no thread is finished with it yet or one of its locks was busy: try again later.
    bool FreeBuffers();


    // Denial-of-service detection/prevention
    // The idea is to detect peers that are behaving
    // badly and disconnect/ban them, but do it in a
    // one-coding-mistake-won't-shatter-the-entire-network
    // way.
    // IMPORTANT:  There should be nothing I can give a
    // node that it will forward on that will make that
    // node's peers drop it. If there is, an attacker
    // can isolate a node and/or try to split the network.
    // Dropping a node for sending stuff that is invalid
    // now but might be valid in a later version is also
    // dangerous, because it can cause a network split
    // between nodes running old code and nodes running
    // new code.
    static void ClearBanned(); // needed for unit testing
    static const unsigned int MAX_BANNED = 10000;     // entries of the ban list: past it the one that ends soonest makes room
    static bool IsBanned(CNetAddr ip);
    // Ban an address until nBanUntil (unix time). Keeps the later of an
    // existing and the new expiry unless fOverwrite.
    static void Ban(const CNetAddr& ip, int64 nBanUntil, bool fOverwrite = false);
    static bool Unban(const CNetAddr& ip);
    // Snapshot of active (unexpired) bans; expired entries are swept.
    static void GetBanned(std::map<CNetAddr, int64>& banMap);
    // Replace the whole ban list (used when loading banlist.dat)
    static void SetBanned(const std::map<CNetAddr, int64>& banMap);
    static bool BanlistDirty();
    static void SetBanlistDirty(bool fDirty);
    bool Misbehaving(int howmuch); // 1 == a little, 100 == a lot
    void copyStats(CNodeStats &stats);
};










/** The peers, each with a reference taken, copied under cs_vNodes, for work that is done outside it (a push takes the peer's cs_vSend).
 *  Lock order: code holding cs_vNodes only tries a peer's cs_vSend (the socket thread), because the message handler, holding a peer's
 *  cs_vSend in SendMessages, does take cs_vNodes blocking (ResendWalletTransactions -> RelayInventory). The handler's own peer loops still
 *  only try cs_vNodes here, so as not to wait on it with cs_vSend held: false means it was busy, do it on the next pass.
 *  Give the list back with ReleaseNodes. */
inline bool TryCopyNodesAddRef(std::vector<CNode*>& vCopy)
{
    TRY_LOCK(cs_vNodes, lockNodes);
    if (!lockNodes)
        return false;
    vCopy = vNodes;
    for (CNode* pnode : vCopy)
        pnode->AddRef();
    return true;
}

inline void ReleaseNodes(const std::vector<CNode*>& vCopy)
{
    for (CNode* pnode : vCopy)
        pnode->Release();
}

inline void RelayInventory(const CInv& inv)
{
    // Put on lists to offer to the other nodes
    {
        LOCK(cs_vNodes);
        for (CNode* pnode : vNodes)
            pnode->PushInventory(inv);
    }
}

template<typename T>
void RelayMessage(const CInv& inv, const T& a)
{
    CDataStream ss(SER_NETWORK, PROTOCOL_VERSION);
    ss.reserve(10000);
    ss << a;
    RelayMessage(inv, ss);
}

template<>
inline void RelayMessage<>(const CInv& inv, const CDataStream& ss)
{
    {
        LOCK(cs_mapRelay);
        // Expire old relay messages
        while (!vRelayExpiration.empty() && vRelayExpiration.front().first < GetTime())
        {
            mapRelay.erase(vRelayExpiration.front().second);
            vRelayExpiration.pop_front();
        }

        // Save original serialized message so newer versions are preserved
        mapRelay.insert({inv, ss});
        vRelayExpiration.push_back({GetTime() + 15 * 60, inv});
    }

    RelayInventory(inv);
}


#endif
