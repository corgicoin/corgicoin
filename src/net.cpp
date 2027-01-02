// Copyright (c) 2009-2010 Satoshi Nakamoto
// Copyright (c) 2009-2012 The Bitcoin developers
// Copyright (c) 2011-2012 Litecoin Developers
// Copyright (c) 2013 Dogecoin Developers
// Copyright (c) 2014-2026 Corgicoin Developers
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include "db.h"
#include "net.h"
#include "init.h"
#include "strlcpy.h"
#include "addrman.h"
#include "ui_interface.h"
#include "logging.h"
#include "corgicoinrpc.h"

#include <memory>

#ifdef WIN32
#include <string.h>
#endif

#ifdef USE_UPNP
#include <miniupnpc/miniwget.h>
#include <miniupnpc/miniupnpc.h>
#include <miniupnpc/upnpcommands.h>
#include <miniupnpc/upnperrors.h>
#endif

using namespace std;
using namespace boost;

static constexpr int MAX_OUTBOUND_CONNECTIONS = 8;

// select() holds descriptor numbers below FD_SETSIZE (1024 on Linux and macOS): FD_SET with a larger one writes past the
// fd_set on the stack. Leave room for the descriptors that are not peers (listening sockets, RPC connections, database and
// log files, blk files) and cap the number of peers accordingly.
int GetMaxConnections()
{
    static const int nCeiling = FD_SETSIZE - 1 - 150;
    return static_cast<int>(std::min<int64>(GetArg("-maxconnections", 125), nCeiling));
}

void ThreadMessageHandler2(void* parg);
void ThreadSocketHandler2(void* parg);
void ThreadOpenConnections2(void* parg);
void ThreadOpenAddedConnections2(void* parg);
#ifdef USE_UPNP
void ThreadMapPort2(void* parg);
#endif
void ThreadDNSAddressSeed2(void* parg);

struct LocalServiceInfo {
    int nScore;
    int nPort;
};

//
// Global state variables
//
bool fClient = false;
bool fDiscover = true;
bool fUseUPnP = false;
uint64 nLocalServices = (fClient ? 0 : NODE_NETWORK);
static CCriticalSection cs_mapLocalHost;
static map<CNetAddr, LocalServiceInfo> mapLocalHost;
static bool vfReachable[NET_MAX] = {};
static bool vfLimited[NET_MAX] = {};
static std::unique_ptr<CNode> pnodeLocalHost;
uint64 nLocalHostNonce = 0;
std::array<std::atomic<int>, static_cast<int>(ThreadId::Max)> vnThreadsRunning;
static std::vector<SOCKET> vhListenSocket;
CAddrMan addrman;

vector<CNode*> vNodes;
CCriticalSection cs_vNodes;
map<CInv, CDataStream> mapRelay;
deque<pair<int64, CInv> > vRelayExpiration;
CCriticalSection cs_mapRelay;
CAskedForMap mapAlreadyAskedFor;

static deque<string> vOneShots;
CCriticalSection cs_vOneShots;

set<CNetAddr> setservAddNodeAddresses;
CCriticalSection cs_setservAddNodeAddresses;

vector<string> vAddedNodes;
CCriticalSection cs_vAddedNodes;

static std::atomic<uint64> nTotalBytesRecv{0};
static std::atomic<uint64> nTotalBytesSent{0};

uint64 GetTotalBytesRecv() { return nTotalBytesRecv.load(); }
uint64 GetTotalBytesSent() { return nTotalBytesSent.load(); }
void RecordBytesRecv(uint64 nBytes) { nTotalBytesRecv += nBytes; }

static std::atomic<uint64> nUploadTarget{0};           // bytes per cycle; 0 means no limit
static std::atomic<uint64> nUploadInCycle{0};
static std::atomic<int64> nUploadCycleStart{0};
static const int64 UPLOAD_CYCLE_SECONDS = 24 * 60 * 60;

static void RollUploadCycle()
{
    const int64 now = GetTime();
    if (nUploadCycleStart.load() == 0 || now - nUploadCycleStart.load() >= UPLOAD_CYCLE_SECONDS)
    {
        nUploadCycleStart = now;
        nUploadInCycle = 0;
    }
}

void RecordBytesSent(uint64 nBytes)
{
    nTotalBytesSent += nBytes;
    if (nUploadTarget.load() != 0)
    {
        RollUploadCycle();
        nUploadInCycle += nBytes;
    }
}

void SetMaxUploadTarget(uint64 nBytesPerCycle) { nUploadTarget = nBytesPerCycle; }
uint64 GetUploadTarget() { return nUploadTarget.load(); }

bool UploadTargetReached(bool fHistorical)
{
    const uint64 nTarget = nUploadTarget.load();
    if (nTarget == 0)
        return false;
    RollUploadCycle();
    // Old blocks stop a tenth of the target early: what is left is kept for the blocks that are new, which the rest of the
    // network needs from this node more than a node syncing from scratch needs the old ones.
    const uint64 nBuffer = fHistorical ? nTarget / 10 : 0;
    return nUploadInCycle.load() + nBuffer >= nTarget;
}

uint64 GetUploadBytesLeft()
{
    const uint64 nTarget = nUploadTarget.load();
    if (nTarget == 0)
        return 0;
    RollUploadCycle();
    return nUploadInCycle.load() >= nTarget ? 0 : nTarget - nUploadInCycle.load();
}

int64 GetUploadTimeLeft()
{
    if (nUploadTarget.load() == 0)
        return 0;
    RollUploadCycle();
    return std::max<int64>(0, UPLOAD_CYCLE_SECONDS - (GetTime() - nUploadCycleStart.load()));
}

static std::unique_ptr<CSemaphore> semOutbound;

void AddOneShot(string strDest)
{
    LOCK(cs_vOneShots);
    vOneShots.push_back(strDest);
}

unsigned short GetListenPort()
{
    return (unsigned short)(GetArg("-port", GetDefaultPort()));
}

void CNode::PushGetBlocks(CBlockIndex* pindexBegin, uint256 hashEnd)
{
    // Filter out duplicate requests
    if (pindexBegin == pindexLastGetBlocksBegin && hashEnd == hashLastGetBlocksEnd)
        return;
    pindexLastGetBlocksBegin = pindexBegin;
    hashLastGetBlocksEnd = hashEnd;

    PushMessage("getblocks", CBlockLocator(pindexBegin), hashEnd);
}

// find 'best' local address for a particular peer
bool GetLocal(CService& addr, const CNetAddr *paddrPeer)
{
    if (fNoListen)
        return false;

    int nBestScore = -1;
    int nBestReachability = -1;
    {
        LOCK(cs_mapLocalHost);
        for (const auto& item : mapLocalHost)
        {
            int nScore = item.second.nScore;
            int nReachability = item.first.GetReachabilityFrom(paddrPeer);
            if (nReachability > nBestReachability || (nReachability == nBestReachability && nScore > nBestScore))
            {
                addr = CService(item.first, item.second.nPort);
                nBestReachability = nReachability;
                nBestScore = nScore;
            }
        }
    }
    return nBestScore >= 0;
}

// get best local address for a particular peer as a CAddress
CAddress GetLocalAddress(const CNetAddr *paddrPeer)
{
    CAddress ret(CService("0.0.0.0",0),0);
    CService addr;
    if (GetLocal(addr, paddrPeer))
    {
        ret = CAddress(addr);
        ret.nServices = nLocalServices;
        ret.nTime = GetAdjustedTime();
    }
    return ret;
}

bool RecvLine(SOCKET hSocket, string& strLine)
{
    strLine = "";
    while(true)
    {
        char c;
        int nBytes = recv(hSocket, &c, 1, 0);
        if (nBytes > 0)
        {
            if (c == '\n')
                continue;
            if (c == '\r')
                return true;
            strLine += c;
            if (strLine.size() >= 9000)
                return true;
        }
        else if (nBytes <= 0)
        {
            if (fShutdown)
                return false;
            if (nBytes < 0)
            {
                int nErr = WSAGetLastError();
                if (nErr == WSAEMSGSIZE)
                    continue;
                if (nErr == WSAEWOULDBLOCK || nErr == WSAEINTR || nErr == WSAEINPROGRESS)
                {
                    Sleep(10);
                    continue;
                }
            }
            if (!strLine.empty())
                return true;
            if (nBytes == 0)
            {
                // socket closed
                LogPrintf("socket closed\n");
                return false;
            }
            else
            {
                // socket error
                int nErr = WSAGetLastError();
                LogPrintf("recv failed: %d\n", nErr);
                return false;
            }
        }
    }
}

// used when scores of local addresses may have changed
// pushes better local address to peers
void static AdvertizeLocal()
{
    LOCK(cs_vNodes);
    for (CNode* pnode : vNodes)
    {
        if (pnode->fSuccessfullyConnected)
        {
            CAddress addrLocal = GetLocalAddress(&pnode->addr);
            if (addrLocal.IsRoutable() && (CService)addrLocal != (CService)pnode->addrLocal)
            {
                pnode->PushAddress(addrLocal);
                pnode->addrLocal = addrLocal;
            }
        }
    }
}

void SetReachable(enum Network net, bool fFlag)
{
    LOCK(cs_mapLocalHost);
    vfReachable[net] = fFlag;
    if (net == NET_IPV6 && fFlag)
        vfReachable[NET_IPV4] = true;
}

// learn a new local address
bool AddLocal(const CService& addr, int nScore)
{
    if (!addr.IsRoutable())
        return false;

    if (!fDiscover && nScore < static_cast<int>(Local::Manual))
        return false;

    if (IsLimited(addr))
        return false;

    LogPrintf("AddLocal(%s,%i)\n", addr.ToString().c_str(), nScore);

    {
        LOCK(cs_mapLocalHost);
        bool fAlready = mapLocalHost.count(addr) > 0;
        LocalServiceInfo &info = mapLocalHost[addr];
        if (!fAlready || nScore >= info.nScore) {
            // an address added again scores one more (as Bitcoin does); its port is the one it came with
            info.nScore = nScore + (fAlready ? 1 : 0);
            info.nPort = addr.GetPort();
        }
        SetReachable(addr.GetNetwork());
    }

    AdvertizeLocal();

    return true;
}

bool AddLocal(const CNetAddr &addr, int nScore)
{
    return AddLocal(CService(addr, GetListenPort()), nScore);
}

/** Make a particular network entirely off-limits (no automatic connects to it) */
void SetLimited(enum Network net, bool fLimited)
{
    if (net == NET_UNROUTABLE)
        return;
    LOCK(cs_mapLocalHost);
    vfLimited[net] = fLimited;
}

bool IsLimited(enum Network net)
{
    LOCK(cs_mapLocalHost);
    return vfLimited[net];
}

bool IsLimited(const CNetAddr &addr)
{
    return IsLimited(addr.GetNetwork());
}

/** vote for a local address */
bool SeenLocal(const CService& addr)
{
    {
        LOCK(cs_mapLocalHost);
        if (mapLocalHost.count(addr) == 0)
            return false;
        mapLocalHost[addr].nScore++;
    }

    AdvertizeLocal();

    return true;
}

/** check whether a given address is potentially local */
bool IsLocal(const CService& addr)
{
    LOCK(cs_mapLocalHost);
    return mapLocalHost.count(addr) > 0;
}

/** check whether a given address is in a network we can probably connect to */
bool IsReachable(const CNetAddr& addr)
{
    LOCK(cs_mapLocalHost);
    enum Network net = addr.GetNetwork();
    return vfReachable[net] && !vfLimited[net];
}

bool GetMyExternalIP2(const CService& addrConnect, const char* pszGet, const char* pszKeyword, CNetAddr& ipRet)
{
    SOCKET hSocket;
    if (!ConnectSocket(addrConnect, hSocket))
        return LogError("GetMyExternalIP() : connection to %s failed", addrConnect.ToString().c_str());

    send(hSocket, pszGet, strlen(pszGet), MSG_NOSIGNAL);

    string strLine;
    while (RecvLine(hSocket, strLine))
    {
        if (strLine.empty()) // HTTP response is separated from headers by blank line
        {
            while(true)
            {
                if (!RecvLine(hSocket, strLine))
                {
                    closesocket(hSocket);
                    return false;
                }
                if (pszKeyword == nullptr)
                    break;
                if (strLine.find(pszKeyword) != string::npos)
                {
                    strLine = strLine.substr(strLine.find(pszKeyword) + strlen(pszKeyword));
                    break;
                }
            }
            closesocket(hSocket);
            if (strLine.find("<") != string::npos)
                strLine = strLine.substr(0, strLine.find("<"));
            strLine = strLine.substr(strspn(strLine.c_str(), " \t\n\r"));
            while (strLine.size() > 0 && isspace(strLine[strLine.size()-1]))
                strLine.resize(strLine.size()-1);
            CService addr(strLine,0,true);
            LogPrintf("GetMyExternalIP() received [%s] %s\n", strLine.c_str(), addr.ToString().c_str());
            if (!addr.IsValid() || !addr.IsRoutable())
                return false;
            ipRet.SetIP(addr);
            return true;
        }
    }
    closesocket(hSocket);
    return LogError("GetMyExternalIP() : connection closed");
}

// Get our external IP via HTTP services
bool GetMyExternalIP(CNetAddr& ipRet)
{
    CService addrConnect;
    const char* pszGet;
    const char* pszKeyword;

    for (int nLookup = 0; nLookup <= 1; nLookup++)
    for (int nHost = 1; nHost <= 2; nHost++)
    {
        // We should be phasing out our use of sites like these.  If we need
        // replacements, we should ask for volunteers to put this simple
        // php file on their webserver that prints the client IP:
        //  <?php echo $_SERVER["REMOTE_ADDR"]; ?>
        if (nHost == 1)
        {
            addrConnect = CService("91.198.22.70",80); // checkip.dyndns.org

            if (nLookup == 1)
            {
                CService addrIP("checkip.dyndns.org", 80, true);
                if (addrIP.IsValid())
                    addrConnect = addrIP;
            }

            pszGet = "GET / HTTP/1.1\r\n"
                     "Host: checkip.dyndns.org\r\n"
                     "User-Agent: Mozilla/4.0 (compatible; MSIE 7.0; Windows NT 5.1)\r\n"
                     "Connection: close\r\n"
                     "\r\n";

            pszKeyword = "Address:";
        }
        else if (nHost == 2)
        {
            addrConnect = CService("74.208.43.192", 80); // www.showmyip.com

            if (nLookup == 1)
            {
                CService addrIP("www.showmyip.com", 80, true);
                if (addrIP.IsValid())
                    addrConnect = addrIP;
            }

            pszGet = "GET /simple/ HTTP/1.1\r\n"
                     "Host: www.showmyip.com\r\n"
                     "User-Agent: Mozilla/4.0 (compatible; MSIE 7.0; Windows NT 5.1)\r\n"
                     "Connection: close\r\n"
                     "\r\n";

            pszKeyword = nullptr; // Returns just IP address
        }

        if (GetMyExternalIP2(addrConnect, pszGet, pszKeyword, ipRet))
            return true;
    }

    return false;
}

void ThreadGetMyExternalIP(void* parg)
{
    // Make this thread recognisable as the external IP detection thread
    RenameThread("corgicoin-ext-ip");

    CNetAddr addrLocalHost;
    if (GetMyExternalIP(addrLocalHost))
    {
        LogPrintf("GetMyExternalIP() returned %s\n", addrLocalHost.ToStringIP().c_str());
        AddLocal(addrLocalHost, static_cast<int>(Local::Http));
    }
}





void AddressCurrentlyConnected(const CService& addr)
{
    addrman.Connected(addr);
}







CNode* FindNode(const CNetAddr& ip)
{
    {
        LOCK(cs_vNodes);
        for (CNode* pnode : vNodes)
            if ((CNetAddr)pnode->addr == ip)
                return (pnode);
    }
    return nullptr;
}

CNode* FindNode(std::string addrName)
{
    LOCK(cs_vNodes);
    for (CNode* pnode : vNodes)
        if (pnode->addrName == addrName)
            return (pnode);
    return nullptr;
}

CNode* FindNode(const CService& addr)
{
    {
        LOCK(cs_vNodes);
        for (CNode* pnode : vNodes)
            if ((CService)pnode->addr == addr)
                return (pnode);
    }
    return nullptr;
}

CNode* ConnectNode(CAddress addrConnect, const char *pszDest, int64 nTimeout)
{
    if (pszDest == nullptr) {
        if (IsLocal(addrConnect))
            return nullptr;

        // Look for an existing connection
        CNode* pnode = FindNode((CService)addrConnect);
        if (pnode)
        {
            if (nTimeout != 0)
                pnode->AddRef(nTimeout);
            else
                pnode->AddRef();
            return pnode;
        }
    }


    /// debug print
    LogPrintf("trying connection %s lastseen=%.1fhrs\n",
        pszDest ? pszDest : addrConnect.ToString().c_str(),
        pszDest ? 0 : (double)(GetAdjustedTime() - addrConnect.nTime)/3600.0);

    // Connect
    SOCKET hSocket;
    if (pszDest ? ConnectSocketByName(addrConnect, hSocket, pszDest, GetDefaultPort()) : ConnectSocket(addrConnect, hSocket))
    {
        addrman.Attempt(addrConnect);

        /// debug print
        LogPrintf("connected %s\n", pszDest ? pszDest : addrConnect.ToString().c_str());

        // Set to nonblocking
#ifdef WIN32
        u_long nOne = 1;
        if (ioctlsocket(hSocket, FIONBIO, &nOne) == SOCKET_ERROR)
            LogPrintf("ConnectSocket() : ioctlsocket nonblocking setting failed, error %d\n", WSAGetLastError());
#else
        if (fcntl(hSocket, F_SETFL, O_NONBLOCK) == SOCKET_ERROR)
            LogPrintf("ConnectSocket() : fcntl nonblocking setting failed, error %d\n", errno);
#endif

        // Add node
        CNode* pnode = new CNode(hSocket, addrConnect, pszDest ? pszDest : "", false);
        if (nTimeout != 0)
            pnode->AddRef(nTimeout);
        else
            pnode->AddRef();

        pnode->nTimeConnected = GetTime();      // before the node is visible to the other threads
        {
            LOCK(cs_vNodes);
            vNodes.push_back(pnode);
        }

        return pnode;
    }
    else
    {
        return nullptr;
    }
}

void CNode::CloseSocketDisconnect()
{
    fDisconnect = true;
    if (hSocket != INVALID_SOCKET)
    {
        LogPrintf("disconnecting node %s\n", addrName.c_str());
        closesocket(hSocket);
        hSocket = INVALID_SOCKET;
        // (the message handler may be reading vRecv: if it is, the buffer is left, and goes with the node)
        TRY_LOCK(cs_vRecv, lockRecv);
        if (lockRecv)
            vRecv.clear();
    }
}

void CNode::Cleanup()
{
}

// A node that has left vNodes is kept for 15 minutes (nReleaseTime) in case something still points at it. What it queued is
// not needed any more: a peer that announced 50000 transactions and left cost this node about 4 MB for those 15 minutes, so
// one that reconnects once a second held several GB. Nothing is freed while a thread holds the node (nRefCount); the
// release time is not counted, as it is only the hold on the node's memory.
bool CNode::FreeBuffers()
{
    if (nRefCount.load() > 0)
        return false;
    TRY_LOCK(cs_vSend, lockSend);
    if (!lockSend)
        return false;
    TRY_LOCK(cs_vRecv, lockRecv);
    if (!lockRecv)
        return false;
    TRY_LOCK(cs_inventory, lockInv);
    if (!lockInv)
        return false;
    // clear() keeps a vector's capacity, which is the 1.8 MB of a getdata or an inv: a new stream gives it back
    vSend = CDataStream(SER_NETWORK, MIN_PROTO_VERSION);
    vRecv = CDataStream(SER_NETWORK, MIN_PROTO_VERSION);
    mapAskFor.clear();
    vInventoryToSend.clear();
    setInventoryKnown.clear();
    vRecvGetData.clear();
    vAddrToSend.clear();
    setAddrKnown.clear();
    setKnown.clear();
    return true;
}


void CNode::PushVersion()
{
    /// when NTP implemented, change to just nTime = GetAdjustedTime()
    int64 nTime = (fInbound ? GetAdjustedTime() : GetTime());
    CAddress addrYou = (addr.IsRoutable() && !IsProxy(addr) ? addr : CAddress(CService("0.0.0.0",0)));
    CAddress addrMe = GetLocalAddress(&addr);
    GetRandBytes(reinterpret_cast<unsigned char*>(&nLocalHostNonce), sizeof(nLocalHostNonce));
    LogPrintf("send version message: version %d, blocks=%d, us=%s, them=%s, peer=%s\n", PROTOCOL_VERSION, nBestHeight.load(), addrMe.ToString().c_str(), addrYou.ToString().c_str(), addr.ToString().c_str());
    PushMessage("version", PROTOCOL_VERSION, nLocalServices, nTime, addrYou, addrMe,
                nLocalHostNonce, FormatSubVersion(CLIENT_NAME, CLIENT_VERSION, std::vector<string>()), nBestHeight.load());
}





std::map<CNetAddr, int64> CNode::setBanned;
CCriticalSection CNode::cs_setBanned;
bool CNode::fBanlistDirty = false;

void CNode::ClearBanned()
{
    LOCK(cs_setBanned);
    setBanned.clear();
    fBanlistDirty = true;
}

void CNode::Ban(const CNetAddr& ip, int64 nBanUntil, bool fOverwrite)
{
    LOCK(cs_setBanned);
    if (setBanned.size() >= MAX_BANNED && !setBanned.count(ip))
    {
        auto itSoonest = setBanned.begin();
        for (auto it = setBanned.begin(); it != setBanned.end(); ++it)
            if (it->second < itSoonest->second)
                itSoonest = it;
        setBanned.erase(itSoonest);
    }
    int64& t = setBanned[ip];
    if (fOverwrite || t < nBanUntil)
        t = nBanUntil;
    fBanlistDirty = true;
}

bool CNode::Unban(const CNetAddr& ip)
{
    LOCK(cs_setBanned);
    if (setBanned.erase(ip) == 0)
        return false;
    fBanlistDirty = true;
    return true;
}

void CNode::GetBanned(std::map<CNetAddr, int64>& banMap)
{
    LOCK(cs_setBanned);
    int64 nNow = GetTime();
    for (auto it = setBanned.begin(); it != setBanned.end(); ) {
        if (it->second <= nNow) {
            it = setBanned.erase(it);
            fBanlistDirty = true;
        } else
            ++it;
    }
    banMap = setBanned;
}

void CNode::SetBanned(const std::map<CNetAddr, int64>& banMap)
{
    LOCK(cs_setBanned);
    setBanned = banMap;
    fBanlistDirty = false;
}

bool CNode::BanlistDirty()
{
    LOCK(cs_setBanned);
    return fBanlistDirty;
}

void CNode::SetBanlistDirty(bool fDirty)
{
    LOCK(cs_setBanned);
    fBanlistDirty = fDirty;
}

bool CNode::IsBanned(CNetAddr ip)
{
    bool fResult = false;
    {
        LOCK(cs_setBanned);
        // the address itself (setban), or the prefix a misbehaving peer of it was banned by
        for (const CNetAddr& key : {ip, ip.BanPrefix()})
        {
            auto i = setBanned.find(key);
            if (i != setBanned.end() && GetTime() < i->second)
                fResult = true;
        }
    }
    return fResult;
}

bool CNode::Misbehaving(int howmuch)
{
    if (addr.IsLocal())
    {
        LogPrintf("Warning: local node %s misbehaving\n", addrName.c_str());
        return false;
    }

    nMisbehavior += howmuch;
    if (nMisbehavior >= GetArg("-banscore", 100))
    {
        int64 banTime = GetTime()+GetArg("-bantime", 60*60*24);  // Default 24-hour ban
        Ban(addr.BanPrefix(), banTime);
        // Not CloseSocketDisconnect() here: this runs on the message-handler thread, and closing the descriptor and clearing vRecv under
        // the socket thread's select() and recv() let a recv() read from a descriptor another connection had already been given. The
        // flag is enough: the socket thread closes it on its next pass, and the message handler stops reading from the peer at once.
        fDisconnect = true;
        LogPrintf("Disconnected %s for misbehavior (score=%d)\n", addrName.c_str(), nMisbehavior);
        return true;
    }
    return false;
}

#undef X
#define X(name) stats.name = name
void CNode::copyStats(CNodeStats &stats)
{
    X(nServices);
    X(nLastSend);
    X(nLastRecv);
    X(nTimeConnected);
    X(addrName);
    X(nVersion);
    {
        LOCK(cs_subver);
        stats.strSubVer = strSubVer;
    }
    X(fInbound);
    X(nReleaseTime);
    X(nStartingHeight);
    X(nMisbehavior);
    X(nSendBytes);
    X(nRecvBytes);
    stats.nAddrKnown = setAddrKnown.size();
    stats.nGetDataQueued = vRecvGetData.size();

    // Ping times are written by the message-handler thread; a torn read here
    // only affects a diagnostic RPC, matching upstream Bitcoin's tolerance.
    stats.dPingTime = nPingUsecTime / 1e6;
    stats.dMinPing = nMinPingUsecTime == std::numeric_limits<int64>::max() ? 0.0 : nMinPingUsecTime / 1e6;
    int64 nStart = nPingUsecStart;
    stats.dPingWait = (nPingNonceSent != 0 && nStart != 0) ? (GetTimeMicros() - nStart) / 1e6 : 0.0;
    stats.addrLocal = addrLocal.IsValid() ? addrLocal.ToStringIPPort() : "";
}
#undef X










void ThreadSocketHandler(void* parg)
{
    IMPLEMENT_RANDOMIZE_STACK(ThreadSocketHandler(parg));

    // Make this thread recognisable as the networking thread
    RenameThread("corgicoin-net");

    try
    {
        vnThreadsRunning[static_cast<int>(ThreadId::SocketHandler)]++;
        ThreadSocketHandler2(parg);
        vnThreadsRunning[static_cast<int>(ThreadId::SocketHandler)]--;
    }
    catch (std::exception& e) {
        vnThreadsRunning[static_cast<int>(ThreadId::SocketHandler)]--;
        PrintException(&e, "ThreadSocketHandler()");
    } catch (...) {
        vnThreadsRunning[static_cast<int>(ThreadId::SocketHandler)]--;
        throw; // support pthread_cancel()
    }
    LogPrintf("ThreadSocketHandler exited\n");
}

void ThreadSocketHandler2(void* parg)
{
    LogPrintf("ThreadSocketHandler started\n");
    list<CNode*> vNodesDisconnected;
    unsigned int nPrevNodeCount = 0;
    const int64 nPingTimeout = std::max<int64>(1, GetArg("-pingtimeout", DEFAULT_PING_TIMEOUT_SECONDS));

    while(true)
    {
        //
        // Disconnect nodes
        //
        {
            LOCK(cs_vNodes);
            // Disconnect unused nodes
            vector<CNode*> vNodesCopy = vNodes;
            for (CNode* pnode : vNodesCopy)
            {
                // A peer's cs_vSend is only tried under cs_vNodes: the message handler holds it in SendMessages and can take
                // cs_vNodes there (ResendWalletTransactions -> RelayInventory). Busy counts as not empty: tried on the next pass
                bool fSendEmpty = false;
                if (!pnode->fDisconnect && pnode->GetRefCount() <= 0 && pnode->vRecv.empty())
                {
                    TRY_LOCK(pnode->cs_vSend, lockSendEmpty);
                    fSendEmpty = lockSendEmpty && pnode->vSend.empty();
                }
                if (pnode->fDisconnect || fSendEmpty)
                {
                    // remove from vNodes
                    vNodes.erase(remove(vNodes.begin(), vNodes.end(), pnode), vNodes.end());

                    // release outbound grant (if any)
                    pnode->grantOutbound.Release();

                    // close socket and cleanup
                    pnode->CloseSocketDisconnect();
                    pnode->Cleanup();

                    // hold in disconnected pool until all refs are released
                    pnode->nReleaseTime = max(pnode->nReleaseTime, GetTime() + 15 * 60);
                    if (pnode->fNetworkNode || pnode->fInbound)
                        pnode->Release();
                    vNodesDisconnected.push_back(pnode);
                }
            }

            // Delete disconnected nodes
            list<CNode*> vNodesDisconnectedCopy = vNodesDisconnected;
            static std::set<CNode*> setBuffersFreed;   // this thread only; a node is taken off when it is deleted
            for (CNode* pnode : vNodesDisconnectedCopy)
            {
                // free what it queued as soon as no thread is using it, not when it is deleted a quarter of an hour later
                if (!setBuffersFreed.count(pnode) && pnode->FreeBuffers())
                    setBuffersFreed.insert(pnode);
                // wait until threads are done using it
                if (pnode->GetRefCount() <= 0)
                {
                    bool fDelete = false;
                    {
                        TRY_LOCK(pnode->cs_vSend, lockSend);
                        if (lockSend)
                        {
                            TRY_LOCK(pnode->cs_vRecv, lockRecv);
                            if (lockRecv)
                            {
                                TRY_LOCK(pnode->cs_mapRequests, lockReq);
                                if (lockReq)
                                {
                                    TRY_LOCK(pnode->cs_inventory, lockInv);
                                    if (lockInv)
                                        fDelete = true;
                                }
                            }
                        }
                    }
                    if (fDelete)
                    {
                        setBuffersFreed.erase(pnode);
                        vNodesDisconnected.remove(pnode);
                        delete pnode;
                    }
                }
            }
        }
        if (vNodes.size() != nPrevNodeCount)
        {
            nPrevNodeCount = vNodes.size();
            uiInterface.NotifyNumConnectionsChanged(vNodes.size());
        }


        //
        // Find which sockets have data to receive
        //
        struct timeval timeout;
        timeout.tv_sec  = 0;
        timeout.tv_usec = 50000; // frequency to poll pnode->vSend

        fd_set fdsetRecv;
        fd_set fdsetSend;
        fd_set fdsetError;
        FD_ZERO(&fdsetRecv);
        FD_ZERO(&fdsetSend);
        FD_ZERO(&fdsetError);
        SOCKET hSocketMax = 0;

        for (SOCKET hListenSocket : vhListenSocket) {
            FD_SET(hListenSocket, &fdsetRecv);
            hSocketMax = max(hSocketMax, hListenSocket);
        }
        {
            LOCK(cs_vNodes);
            for (CNode* pnode : vNodes)
            {
                if (pnode->hSocket == INVALID_SOCKET)
                    continue;
                FD_SET(pnode->hSocket, &fdsetRecv);
                FD_SET(pnode->hSocket, &fdsetError);
                hSocketMax = max(hSocketMax, pnode->hSocket);
                {
                    TRY_LOCK(pnode->cs_vSend, lockSend);
                    if (lockSend && !pnode->vSend.empty())
                        FD_SET(pnode->hSocket, &fdsetSend);
                }
            }
        }

        vnThreadsRunning[static_cast<int>(ThreadId::SocketHandler)]--;
        int nSelect = select(hSocketMax + 1, &fdsetRecv, &fdsetSend, &fdsetError, &timeout);
        vnThreadsRunning[static_cast<int>(ThreadId::SocketHandler)]++;
        if (fShutdown)
            return;
        if (nSelect == SOCKET_ERROR)
        {
            int nErr = WSAGetLastError();
            if (hSocketMax != INVALID_SOCKET)
            {
                LogPrintf("socket select error %d\n", nErr);
                for (unsigned int i = 0; i <= hSocketMax; i++)
                    FD_SET(i, &fdsetRecv);
            }
            FD_ZERO(&fdsetSend);
            FD_ZERO(&fdsetError);
            Sleep(timeout.tv_usec/1000);
        }


        //
        // Accept new connections
        //
        for (SOCKET hListenSocket : vhListenSocket)
        if (hListenSocket != INVALID_SOCKET && FD_ISSET(hListenSocket, &fdsetRecv))
        {
#ifdef USE_IPV6
            struct sockaddr_storage sockaddr;
#else
            struct sockaddr sockaddr;
#endif
            socklen_t len = sizeof(sockaddr);
            SOCKET hSocket = accept(hListenSocket, (struct sockaddr*)&sockaddr, &len);
#ifndef WIN32
            if (hSocket != INVALID_SOCKET && hSocket >= FD_SETSIZE)
            {
                // the socket handler could not wait on it without writing outside its fd_set
                LogPrintf("socket error: connection refused, descriptor %d is beyond what select() can hold\n", static_cast<int>(hSocket));
                closesocket(hSocket);
                hSocket = INVALID_SOCKET;
                Sleep(10);
                continue;
            }
#endif
            CAddress addr;
            int nInbound = 0;

            if (hSocket != INVALID_SOCKET)
                if (!addr.SetSockAddr((const struct sockaddr*)&sockaddr))
                    LogPrintf("warning: unknown socket family\n");

            int nInGroup = 0;       // inbound peers already connected from this address's network group
            {
                LOCK(cs_vNodes);
                const std::vector<unsigned char> vchGroup = addr.GetGroup();
                for (CNode* pnode : vNodes)
                    if (pnode->fInbound)
                    {
                        nInbound++;
                        if (!pnode->fDisconnect && pnode->addr.GetGroup() == vchGroup)
                            nInGroup++;
                    }
            }
            // -maxinboundpergroup: one address range may not hold more than this many of the inbound slots (0: no limit). A peer on
            // this machine is not counted, except under the regtest hook that lets a test see the rule at work.
            const int nMaxPerGroup = (int)GetArg("-maxinboundpergroup", 0);
            const bool fGroupFull = nMaxPerGroup > 0 && nInGroup >= nMaxPerGroup && (!addr.IsLocal() || (fRegTest && GetBoolArg("-testgrouplocal", false)));

            if (hSocket == INVALID_SOCKET)
            {
                if (WSAGetLastError() != WSAEWOULDBLOCK)
                    LogPrintf("socket error accept failed: %d\n", WSAGetLastError());
            }
            else if (fGroupFull)
            {
                LogPrintf("connection from %s dropped (already %d inbound from its network group)\n", addr.ToString().c_str(), nInGroup);
                closesocket(hSocket);
            }
            else if (nInbound >= GetMaxConnections() - MAX_OUTBOUND_CONNECTIONS)
            {
                // inbound is full: this connection is not kept, an -addnode address included (no CNode is made for it below, so the socket
                // was only leaked, one descriptor each time, until the process ran out)
                closesocket(hSocket);
            }
            else if (CNode::IsBanned(addr))
            {
                LogPrintf("connection from %s dropped (banned)\n", addr.ToString().c_str());
                closesocket(hSocket);
            }
            else
            {
                LogPrintf("accepted connection %s\n", addr.ToString().c_str());
                CNode* pnode = new CNode(hSocket, addr, "", true);
                pnode->AddRef();
                {
                    LOCK(cs_vNodes);
                    vNodes.push_back(pnode);
                }
            }
        }


        //
        // Service each socket
        //
        vector<CNode*> vNodesCopy;
        {
            LOCK(cs_vNodes);
            vNodesCopy = vNodes;
            for (CNode* pnode : vNodesCopy)
                pnode->AddRef();
        }
        for (CNode* pnode : vNodesCopy)
        {
            if (fShutdown)
                return;

            //
            // Receive
            //
            if (pnode->hSocket == INVALID_SOCKET)
                continue;
            if (FD_ISSET(pnode->hSocket, &fdsetRecv) || FD_ISSET(pnode->hSocket, &fdsetError))
            {
                TRY_LOCK(pnode->cs_vRecv, lockRecv);
                if (lockRecv)
                {
                    CDataStream& vRecv = pnode->vRecv;
                    unsigned int nPos = vRecv.size();

                    if (nPos > ReceiveBufferSize()) {
                        if (!pnode->fDisconnect)
                            LogPrintf("socket recv flood control disconnect (%d bytes)\n", (int)vRecv.size());
                        pnode->CloseSocketDisconnect();
                    }
                    else {
                        // typical socket buffer is 8K-64K
                        char pchBuf[0x10000];
                        int nBytes = recv(pnode->hSocket, pchBuf, sizeof(pchBuf), MSG_DONTWAIT);
                        if (nBytes > 0)
                        {
                            vRecv.resize(nPos + nBytes);
                            memcpy(&vRecv[nPos], pchBuf, nBytes);
                            pnode->nLastRecv = GetTime();
                            pnode->nRecvBytes += nBytes;
                            RecordBytesRecv(nBytes);
                        }
                        else if (nBytes == 0)
                        {
                            // socket closed gracefully
                            if (!pnode->fDisconnect)
                                LogPrintf("socket closed\n");
                            pnode->CloseSocketDisconnect();
                        }
                        else if (nBytes < 0)
                        {
                            // error
                            int nErr = WSAGetLastError();
                            if (nErr != WSAEWOULDBLOCK && nErr != WSAEMSGSIZE && nErr != WSAEINTR && nErr != WSAEINPROGRESS)
                            {
                                if (!pnode->fDisconnect)
                                    LogPrintf("socket recv error %d\n", nErr);
                                pnode->CloseSocketDisconnect();
                            }
                        }
                    }
                }
            }

            //
            // Send
            //
            if (pnode->hSocket == INVALID_SOCKET)
                continue;
            if (FD_ISSET(pnode->hSocket, &fdsetSend))
            {
                TRY_LOCK(pnode->cs_vSend, lockSend);
                if (lockSend)
                {
                    CDataStream& vSend = pnode->vSend;
                    if (!vSend.empty())
                    {
                        int nBytes = send(pnode->hSocket, &vSend[0], vSend.size(), MSG_NOSIGNAL | MSG_DONTWAIT);
                        if (nBytes > 0)
                        {
                            vSend.erase(vSend.begin(), vSend.begin() + nBytes);
                            pnode->nLastSend = GetTime();
                            pnode->nSendBytes += nBytes;
                            RecordBytesSent(nBytes);
                        }
                        else if (nBytes < 0)
                        {
                            // error
                            int nErr = WSAGetLastError();
                            if (nErr != WSAEWOULDBLOCK && nErr != WSAEMSGSIZE && nErr != WSAEINTR && nErr != WSAEINPROGRESS)
                            {
                                LogPrintf("socket send error %d\n", nErr);
                                pnode->CloseSocketDisconnect();
                            }
                        }
                    }
                }
            }

            //
            // Inactivity checking
            //
            {
                // vSend is filled by the message thread under cs_vSend; if it is busy the buffer is not idle anyway
                TRY_LOCK(pnode->cs_vSend, lockSendIdle);
                if (lockSendIdle && pnode->vSend.empty())
                    pnode->nLastSendEmpty = GetTime();
            }
            if (GetTime() - pnode->nTimeConnected > 60)
            {
                if (pnode->nLastRecv == 0 || pnode->nLastSend == 0)
                {
                    LogPrintf("socket no message in first 60 seconds, %d %d\n", pnode->nLastRecv != 0, pnode->nLastSend != 0);
                    pnode->fDisconnect = true;
                }
                else if (GetTime() - pnode->nLastSend > 90*60 && GetTime() - pnode->nLastSendEmpty > 90*60)
                {
                    LogPrintf("socket not sending\n");
                    pnode->fDisconnect = true;
                }
                else if (GetTime() - pnode->nLastRecv > 90*60)
                {
                    LogPrintf("socket inactivity timeout\n");
                    pnode->fDisconnect = true;
                }
            }
            // A peer that keeps the socket alive but never answers our pings
            // is wedged or hostile; free its connection slot. (A ping is only
            // outstanding after the version handshake, so no startup grace.)
            if (!pnode->fDisconnect && pnode->nPingNonceSent != 0 &&
                pnode->nPingUsecStart + nPingTimeout * 1000000 < GetTimeMicros())
            {
                LogPrintf("ping timeout: %.0fs, disconnecting %s\n",
                          (GetTimeMicros() - pnode->nPingUsecStart) / 1e6, pnode->addrName.c_str());
                pnode->fDisconnect = true;
            }
        }
        {
            LOCK(cs_vNodes);
            for (CNode* pnode : vNodesCopy)
                pnode->Release();
        }

        Sleep(10);
    }
}









#ifdef USE_UPNP
void ThreadMapPort(void* parg)
{
    IMPLEMENT_RANDOMIZE_STACK(ThreadMapPort(parg));

    // Make this thread recognisable as the UPnP thread
    RenameThread("corgicoin-UPnP");

    try
    {
        vnThreadsRunning[static_cast<int>(ThreadId::Upnp)]++;
        ThreadMapPort2(parg);
        vnThreadsRunning[static_cast<int>(ThreadId::Upnp)]--;
    }
    catch (std::exception& e) {
        vnThreadsRunning[static_cast<int>(ThreadId::Upnp)]--;
        PrintException(&e, "ThreadMapPort()");
    } catch (...) {
        vnThreadsRunning[static_cast<int>(ThreadId::Upnp)]--;
        PrintException(nullptr, "ThreadMapPort()");
    }
    LogPrintf("ThreadMapPort exited\n");
}

void ThreadMapPort2(void* parg)
{
    LogPrintf("ThreadMapPort started\n");

    char port[6];
    sprintf(port, "%d", GetListenPort());

    const char * multicastif = 0;
    const char * minissdpdpath = 0;
    struct UPNPDev * devlist = 0;
    char lanaddr[64];

#ifndef UPNPDISCOVER_SUCCESS
    /* miniupnpc 1.5 */
    devlist = upnpDiscover(2000, multicastif, minissdpdpath, 0);
#elif MINIUPNPC_API_VERSION < 14
    /* miniupnpc 1.6 - 2.0 */
    int error = 0;
    devlist = upnpDiscover(2000, multicastif, minissdpdpath, 0, 0, &error);
#else
    /* miniupnpc 2.1+ */
    int error = 0;
    devlist = upnpDiscover(2000, multicastif, minissdpdpath, 0, 0, 2, &error);
#endif

    struct UPNPUrls urls;
    struct IGDdatas data;
    int r;

#if MINIUPNPC_API_VERSION >= 18
    /* miniupnpc 2.2.4+ added wanaddr parameter */
    char wanaddr[64];
    r = UPNP_GetValidIGD(devlist, &urls, &data, lanaddr, sizeof(lanaddr), wanaddr, sizeof(wanaddr));
#else
    r = UPNP_GetValidIGD(devlist, &urls, &data, lanaddr, sizeof(lanaddr));
#endif
    if (r == 1)
    {
        if (fDiscover) {
            char externalIPAddress[40];
            r = UPNP_GetExternalIPAddress(urls.controlURL, data.first.servicetype, externalIPAddress);
            if(r != UPNPCOMMAND_SUCCESS)
                LogPrintf("UPnP: GetExternalIPAddress() returned %d\n", r);
            else
            {
                if(externalIPAddress[0])
                {
                    LogPrintf("UPnP: ExternalIPAddress = %s\n", externalIPAddress);
                    AddLocal(CNetAddr(externalIPAddress), static_cast<int>(Local::Upnp));
                }
                else
                    LogPrintf("UPnP: GetExternalIPAddress failed.\n");
            }
        }

        string strDesc = "CorgiCoin " + FormatFullVersion();
#ifndef UPNPDISCOVER_SUCCESS
        /* miniupnpc 1.5 */
        r = UPNP_AddPortMapping(urls.controlURL, data.first.servicetype,
                            port, port, lanaddr, strDesc.c_str(), "TCP", 0);
#else
        /* miniupnpc 1.6 */
        r = UPNP_AddPortMapping(urls.controlURL, data.first.servicetype,
                            port, port, lanaddr, strDesc.c_str(), "TCP", 0, "0");
#endif

        if(r!=UPNPCOMMAND_SUCCESS)
            LogPrintf("AddPortMapping(%s, %s, %s) failed with code %d (%s)\n",
                port, port, lanaddr, r, strupnperror(r));
        else
            LogPrintf("UPnP Port Mapping successful.\n");
        int i = 1;
        while(true) {
            if (fShutdown || !fUseUPnP)
            {
                r = UPNP_DeletePortMapping(urls.controlURL, data.first.servicetype, port, "TCP", 0);
                LogPrintf("UPNP_DeletePortMapping() returned : %d\n", r);
                freeUPNPDevlist(devlist); devlist = 0;
                FreeUPNPUrls(&urls);
                return;
            }
            if (i % 600 == 0) // Refresh every 20 minutes
            {
#ifndef UPNPDISCOVER_SUCCESS
                /* miniupnpc 1.5 */
                r = UPNP_AddPortMapping(urls.controlURL, data.first.servicetype,
                                    port, port, lanaddr, strDesc.c_str(), "TCP", 0);
#else
                /* miniupnpc 1.6 */
                r = UPNP_AddPortMapping(urls.controlURL, data.first.servicetype,
                                    port, port, lanaddr, strDesc.c_str(), "TCP", 0, "0");
#endif

                if(r!=UPNPCOMMAND_SUCCESS)
                    LogPrintf("AddPortMapping(%s, %s, %s) failed with code %d (%s)\n",
                        port, port, lanaddr, r, strupnperror(r));
                else
                    LogPrintf("UPnP Port Mapping successful.\n");;
            }
            Sleep(2000);
            i++;
        }
    } else {
        LogPrintf("No valid UPnP IGDs found\n");
        freeUPNPDevlist(devlist); devlist = 0;
        if (r != 0)
            FreeUPNPUrls(&urls);
        while(true) {
            if (fShutdown || !fUseUPnP)
                return;
            Sleep(2000);
        }
    }
}

void MapPort()
{
    if (fUseUPnP && vnThreadsRunning[static_cast<int>(ThreadId::Upnp)] < 1)
    {
        if (!CreateThread(ThreadMapPort, nullptr))
            LogPrintf("Error: ThreadMapPort(ThreadMapPort) failed\n");
    }
}
#else
void MapPort()
{
    // Intentionally left blank.
}
#endif


// DNS seeds
// Each pair gives a source name and a seed name.
// The first name is used as information source for addrman.
// The second name should resolve to a list of seed addresses.
static const char *strDNSSeed[][2] = {
       {"seed1.corgicoin.co", "seed1.corgicoin.co"},
       {"seed2.corgicoin.co", "seed2.corgicoin.co"},
};

void ThreadDNSAddressSeed(void* parg)
{
    IMPLEMENT_RANDOMIZE_STACK(ThreadDNSAddressSeed(parg));

    // Make this thread recognisable as the DNS seeding thread
    RenameThread("corgicoin-dnsseed");

    try
    {
        vnThreadsRunning[static_cast<int>(ThreadId::DnsSeed)]++;
        ThreadDNSAddressSeed2(parg);
        vnThreadsRunning[static_cast<int>(ThreadId::DnsSeed)]--;
    }
    catch (std::exception& e) {
        vnThreadsRunning[static_cast<int>(ThreadId::DnsSeed)]--;
        PrintException(&e, "ThreadDNSAddressSeed()");
    } catch (...) {
        vnThreadsRunning[static_cast<int>(ThreadId::DnsSeed)]--;
        throw; // support pthread_cancel()
    }
    LogPrintf("ThreadDNSAddressSeed exited\n");
}

void ThreadDNSAddressSeed2(void* parg)
{
    LogPrintf("ThreadDNSAddressSeed started\n");
    int found = 0;

    if (!fTestNet)
    {
        LogPrintf("Loading addresses from DNS seeds (could take a while)\n");

        for (unsigned int seed_idx = 0; seed_idx < ARRAYLEN(strDNSSeed); seed_idx++) {
            if (GetNameProxy()) {
                AddOneShot(strDNSSeed[seed_idx][1]);
            } else {
                vector<CNetAddr> vaddr;
                vector<CAddress> vAdd;
                if (LookupHost(strDNSSeed[seed_idx][1], vaddr))
                {
                    for (CNetAddr& ip : vaddr)
                    {
                        int nOneDay = 24*3600;
                        CAddress addr = CAddress(CService(ip, GetDefaultPort()));
                        addr.nTime = GetTime() - 3*nOneDay - GetRand(4*nOneDay); // use a random age between 3 and 7 days old
                        vAdd.push_back(addr);
                        found++;
                    }
                }
                addrman.Add(vAdd, CNetAddr(strDNSSeed[seed_idx][0], true));
            }
        }
    }

    LogPrintf("%d addresses found from DNS seeds\n", found);
}












// Seed node IPs in network byte order
unsigned int pnSeed[] =
{
    0x135a8368,  // 104.131.90.19  (seed1.corgicoin.co)
    0x2fa1419f,  // 159.65.161.47  (seed2.corgicoin.co)
};

void DumpAddresses()
{
    int64 nStart = GetTimeMillis();

    CAddrDB adb;
    adb.Write(addrman);

    LogPrintf("Flushed %d addresses to peers.dat  %" PRI64d "ms\n",
           addrman.size(), GetTimeMillis() - nStart);

    DumpBanlist();
}

void DumpBanlist()
{
    if (!CNode::BanlistDirty())
        return;

    std::map<CNetAddr, int64> banMap;
    CNode::GetBanned(banMap); // also drops expired entries
    CNode::SetBanlistDirty(false);

    CBanDB bandb;
    if (!bandb.Write(banMap)) {
        CNode::SetBanlistDirty(true); // retry on the next dump
        return;
    }
    LogPrintf("Flushed %d banned addresses to banlist.dat\n", (int)banMap.size());
}

void LoadBanlist()
{
    std::map<CNetAddr, int64> banMap;
    CBanDB bandb;
    if (!bandb.Read(banMap)) {
        LogPrintf("Invalid or missing banlist.dat; starting with no bans\n");
        return;
    }
    CNode::SetBanned(banMap);
    // GetBanned sweeps entries that expired while we were down; that marks the
    // list dirty so the next dump rewrites the file without them.
    CNode::GetBanned(banMap);
    LogPrintf("Loaded %d banned addresses from banlist.dat\n", (int)banMap.size());
}

static constexpr size_t MAX_ANCHORS = 2;
static std::vector<CAddress> vAnchors;   // read at start (before the connection thread runs); the connection thread takes from it
static std::vector<CAddress> vAnchorsAtStop;

// The outbound peers worth keeping: handshake done, not going away, not a one-shot or banned, and the longest connected first
static std::vector<CAddress> ChooseAnchors()
{
    std::vector<std::pair<int64, CAddress> > vCandidates;
    if (!GetBoolArg("-anchors", !fRegTest))
        return std::vector<CAddress>();
    {
        LOCK(cs_vNodes);
        for (CNode* pnode : vNodes)
        {
            if (pnode->fInbound || pnode->fOneShot || pnode->fDisconnect || pnode->nVersion == 0 || !pnode->fSuccessfullyConnected)
                continue;
            if (!pnode->addr.IsValid() || !(pnode->addr.IsRoutable() || fRegTest) || CNode::IsBanned(pnode->addr))
                continue;
            vCandidates.push_back(std::make_pair(pnode->nTimeConnected, pnode->addr));
        }
    }
    std::sort(vCandidates.begin(), vCandidates.end(),
              [](const std::pair<int64, CAddress>& a, const std::pair<int64, CAddress>& b) { return a.first < b.first; });
    std::vector<CAddress> v;
    for (size_t i = 0; i < vCandidates.size() && v.size() < MAX_ANCHORS; i++)
        v.push_back(vCandidates[i].second);
    return v;
}

void LoadAnchors()
{
    vAnchors.clear();
    CAnchorDB db;
    std::vector<CAddress> v;
    if (GetBoolArg("-anchors", !fRegTest) && db.Read(v))
    {
        for (const CAddress& a : v)
            if (a.IsValid() && vAnchors.size() < MAX_ANCHORS)
                vAnchors.push_back(a);
        LogPrintf("Loaded %d anchor peers from anchors.dat\n", (int)vAnchors.size());
    }
    // Gone once read: a node that is stopped hard, or whose anchors turned out bad, starts the next time without them
    db.Remove();
}

static void DumpAnchors()
{
    if (vAnchorsAtStop.empty())
        return;
    CAnchorDB db;
    if (db.Write(vAnchorsAtStop))
        LogPrintf("Flushed %d anchor peers to anchors.dat\n", (int)vAnchorsAtStop.size());
}

void ThreadDumpAddress2(void* parg)
{
    vnThreadsRunning[static_cast<int>(ThreadId::DumpAddress)]++;
    while (!fShutdown)
    {
        DumpAddresses();
        vnThreadsRunning[static_cast<int>(ThreadId::DumpAddress)]--;
        Sleep(100000);
        vnThreadsRunning[static_cast<int>(ThreadId::DumpAddress)]++;
    }
    vnThreadsRunning[static_cast<int>(ThreadId::DumpAddress)]--;
}

void ThreadDumpAddress(void* parg)
{
    IMPLEMENT_RANDOMIZE_STACK(ThreadDumpAddress(parg));

    // Make this thread recognisable as the address dumping thread
    RenameThread("corgicoin-adrdump");

    try
    {
        ThreadDumpAddress2(parg);
    }
    catch (std::exception& e) {
        PrintException(&e, "ThreadDumpAddress()");
    }
    LogPrintf("ThreadDumpAddress exited\n");
}

void ThreadOpenConnections(void* parg)
{
    IMPLEMENT_RANDOMIZE_STACK(ThreadOpenConnections(parg));

    // Make this thread recognisable as the connection opening thread
    RenameThread("corgicoin-opencon");

    try
    {
        vnThreadsRunning[static_cast<int>(ThreadId::OpenConnections)]++;
        ThreadOpenConnections2(parg);
        vnThreadsRunning[static_cast<int>(ThreadId::OpenConnections)]--;
    }
    catch (std::exception& e) {
        vnThreadsRunning[static_cast<int>(ThreadId::OpenConnections)]--;
        PrintException(&e, "ThreadOpenConnections()");
    } catch (...) {
        vnThreadsRunning[static_cast<int>(ThreadId::OpenConnections)]--;
        PrintException(nullptr, "ThreadOpenConnections()");
    }
    LogPrintf("ThreadOpenConnections exited\n");
}

void static ProcessOneShot()
{
    string strDest;
    {
        LOCK(cs_vOneShots);
        if (vOneShots.empty())
            return;
        strDest = vOneShots.front();
        vOneShots.pop_front();
    }
    CAddress addr;
    CSemaphoreGrant grant(*semOutbound, true);
    if (grant) {
        if (!OpenNetworkConnection(addr, &grant, strDest.c_str(), true))
            AddOneShot(strDest);
    }
}

void ThreadOpenConnections2(void* parg)
{
    LogPrintf("ThreadOpenConnections started\n");

    // Connect to specific addresses
    if (mapArgs.count("-connect"))
    {
        for (int64 nLoop = 0;; nLoop++)
        {
            ProcessOneShot();
            for (string strAddr : GetMultiArgs("-connect"))
            {
                CAddress addr;
                OpenNetworkConnection(addr, nullptr, strAddr.c_str());
                for (int i = 0; i < 10 && i < nLoop; i++)
                {
                    Sleep(500);
                    if (fShutdown)
                        return;
                }
            }
        }
    }

    // Initiate network connections
    int64 nStart = GetTime();
    while(true)
    {
        ProcessOneShot();

        vnThreadsRunning[static_cast<int>(ThreadId::OpenConnections)]--;
        Sleep(500);
        vnThreadsRunning[static_cast<int>(ThreadId::OpenConnections)]++;
        if (fShutdown)
            return;


        vnThreadsRunning[static_cast<int>(ThreadId::OpenConnections)]--;
        CSemaphoreGrant grant(*semOutbound);
        vnThreadsRunning[static_cast<int>(ThreadId::OpenConnections)]++;
        if (fShutdown)
            return;

        // The peers this node had when it was last stopped come first
        if (!vAnchors.empty())
        {
            const CAddress addrAnchor = vAnchors.back();
            vAnchors.pop_back();
            // (on regtest every node is 127.0.0.1: a peer is told apart by its port, as addnode does)
            const std::string strAnchor = addrAnchor.ToStringIPPort();
            const bool fHave = fRegTest ? FindNode(strAnchor.c_str()) != nullptr : FindNode((CNetAddr)addrAnchor) != nullptr;
            // an anchor is held to what -onlynet allows, like any other outbound address: one saved while the node ran on another
            // network is dropped, not dialled
            if (!CNode::IsBanned(addrAnchor) && !fHave && !IsLimited(addrAnchor))
            {
                LogPrintf("Connecting to anchor peer %s\n", strAnchor.c_str());
                OpenNetworkConnection(addrAnchor, &grant, fRegTest ? strAnchor.c_str() : nullptr);
            }
            continue;
        }

        // Add seed nodes if no addresses are known yet
        if (addrman.size()==0 && (GetTime() - nStart > 60) && !fTestNet)
        {
            std::vector<CAddress> vAdd;
            for (unsigned int i = 0; i < ARRAYLEN(pnSeed); i++)
            {
                // It'll only connect to one or two seed nodes because once it connects,
                // it'll get a pile of addresses with newer timestamps.
                // Seed nodes are given a random 'last seen time' of between one and two
                // weeks ago.
                const int64 nOneWeek = 7*24*60*60;
                struct in_addr ip;
                memcpy(&ip, &pnSeed[i], sizeof(ip));
                CAddress addr(CService(ip, GetDefaultPort()));
                addr.nTime = GetTime()-GetRand(nOneWeek)-nOneWeek;
                vAdd.push_back(addr);
            }
            addrman.Add(vAdd, CNetAddr("127.0.0.1"));
        }

        //
        // Choose an address to connect to based on most recently seen
        //
        CAddress addrConnect;

        // Only connect out to one peer per network group (/16 for IPv4).
        // Do this here so we don't have to critsect vNodes inside mapAddresses critsect.
        int nOutbound = 0;
        set<vector<unsigned char> > setConnected;
        {
            LOCK(cs_vNodes);
            for (CNode* pnode : vNodes) {
                if (!pnode->fInbound) {
                    setConnected.insert(pnode->addr.GetGroup());
                    nOutbound++;
                }
            }
        }

        int64 nANow = GetAdjustedTime();

        int nTries = 0;
        while(true)
        {
            // use an nUnkBias between 10 (no outgoing connections) and 90 (8 outgoing connections)
            CAddress addr = addrman.Select(10 + min(nOutbound,8)*10);

            // if we selected an invalid address, restart
            if (!addr.IsValid() || setConnected.count(addr.GetGroup()) || IsLocal(addr))
                break;

            nTries++;

            if (IsLimited(addr))
                continue;

            // only consider very recently tried nodes after 30 failed attempts
            if (nANow - addr.nLastTry < 600 && nTries < 30)
                continue;

            // do not allow non-default ports, unless after 50 invalid addresses selected already
            if (addr.GetPort() != GetDefaultPort() && nTries < 50)
                continue;

            addrConnect = addr;
            break;
        }

        if (addrConnect.IsValid())
            OpenNetworkConnection(addrConnect, &grant);
    }
}

void ThreadOpenAddedConnections(void* parg)
{
    IMPLEMENT_RANDOMIZE_STACK(ThreadOpenAddedConnections(parg));

    // Make this thread recognisable as the connection opening thread
    RenameThread("corgicoin-opencon");

    try
    {
        vnThreadsRunning[static_cast<int>(ThreadId::AddedConnections)]++;
        ThreadOpenAddedConnections2(parg);
        vnThreadsRunning[static_cast<int>(ThreadId::AddedConnections)]--;
    }
    catch (std::exception& e) {
        vnThreadsRunning[static_cast<int>(ThreadId::AddedConnections)]--;
        PrintException(&e, "ThreadOpenAddedConnections()");
    } catch (...) {
        vnThreadsRunning[static_cast<int>(ThreadId::AddedConnections)]--;
        PrintException(nullptr, "ThreadOpenAddedConnections()");
    }
    LogPrintf("ThreadOpenAddedConnections exited\n");
}

void ThreadOpenAddedConnections2(void* parg)
{
    LogPrintf("ThreadOpenAddedConnections started\n");

    // The list is mutable at runtime via the `addnode` RPC, so it is re-read
    // (and re-resolved) on every pass rather than captured once at startup.
    while (!fShutdown)
    {
        vector<string> vNodesToAdd;
        {
            LOCK(cs_vAddedNodes);
            vNodesToAdd = vAddedNodes;
        }

        for (const string& strAddNode : vNodesToAdd)
        {
            if (fShutdown)
                return;

            if (GetNameProxy()) {
                // Can't resolve locally; let the proxy connect by name.
                if (FindNode(strAddNode))
                    continue;
                CSemaphoreGrant grant(*semOutbound);
                OpenNetworkConnection(CAddress(), &grant, strAddNode.c_str());
                Sleep(500);
                continue;
            }

            vector<CService> vserv;
            if (!Lookup(strAddNode.c_str(), vserv, GetDefaultPort(), fNameLookup, 0) || vserv.empty())
                continue;
            {
                LOCK(cs_setservAddNodeAddresses);
                for (const CService& serv : vserv)
                    setservAddNodeAddresses.insert(serv);
            }

            // An addnode entry may resolve to several IPs; one live
            // connection to any of them satisfies it.
            bool fConnected = false;
            {
                LOCK(cs_vNodes);
                for (CNode* pnode : vNodes)
                    for (const CService& serv : vserv)
                        if (pnode->addr == serv)
                            fConnected = true;
            }
            if (fConnected)
                continue;

            CSemaphoreGrant grant(*semOutbound);
            OpenNetworkConnection(CAddress(vserv.front()), &grant);
            Sleep(500);
        }

        // Retry every 2 minutes, waking early (in 1s steps) for shutdown or
        // for a newly-added node.
        size_t nKnown = vNodesToAdd.size();
        vnThreadsRunning[static_cast<int>(ThreadId::AddedConnections)]--;
        for (int i = 0; i < 120 && !fShutdown; i++) {
            Sleep(1000);
            LOCK(cs_vAddedNodes);
            if (vAddedNodes.size() > nKnown)
                break;
        }
        vnThreadsRunning[static_cast<int>(ThreadId::AddedConnections)]++;
    }
}

// if succesful, this moves the passed grant to the constructed node
bool OpenNetworkConnection(const CAddress& addrConnect, CSemaphoreGrant *grantOutbound, const char *strDest, bool fOneShot)
{
    //
    // Initiate outbound network connection
    //
    if (fShutdown)
        return false;
    if (!strDest)
        if (IsLocal(addrConnect) ||
            FindNode((CNetAddr)addrConnect) || CNode::IsBanned(addrConnect) ||
            FindNode(addrConnect.ToStringIPPort().c_str()))
            return false;
    if (strDest && FindNode(strDest))
        return false;

    vnThreadsRunning[static_cast<int>(ThreadId::OpenConnections)]--;
    CNode* pnode = ConnectNode(addrConnect, strDest);
    vnThreadsRunning[static_cast<int>(ThreadId::OpenConnections)]++;
    if (fShutdown)
        return false;
    if (!pnode)
        return false;
    if (grantOutbound)
        grantOutbound->MoveTo(pnode->grantOutbound);
    pnode->fNetworkNode = true;
    if (fOneShot)
        pnode->fOneShot = true;

    return true;
}








void ThreadMessageHandler(void* parg)
{
    IMPLEMENT_RANDOMIZE_STACK(ThreadMessageHandler(parg));

    // Make this thread recognisable as the message handling thread
    RenameThread("corgicoin-msghand");

    try
    {
        vnThreadsRunning[static_cast<int>(ThreadId::MessageHandler)]++;
        ThreadMessageHandler2(parg);
        vnThreadsRunning[static_cast<int>(ThreadId::MessageHandler)]--;
    }
    catch (std::exception& e) {
        vnThreadsRunning[static_cast<int>(ThreadId::MessageHandler)]--;
        PrintException(&e, "ThreadMessageHandler()");
    } catch (...) {
        vnThreadsRunning[static_cast<int>(ThreadId::MessageHandler)]--;
        PrintException(nullptr, "ThreadMessageHandler()");
    }
    LogPrintf("ThreadMessageHandler exited\n");
}

void ThreadMessageHandler2(void* parg)
{
    LogPrintf("ThreadMessageHandler started\n");
    SetThreadPriority(THREAD_PRIORITY_BELOW_NORMAL);
    while (!fShutdown)
    {
        vector<CNode*> vNodesCopy;
        {
            LOCK(cs_vNodes);
            vNodesCopy = vNodes;
            for (CNode* pnode : vNodesCopy)
                pnode->AddRef();
        }

        // Poll the connected nodes for messages
        CNode* pnodeTrickle = nullptr;
        if (!vNodesCopy.empty())
            pnodeTrickle = vNodesCopy[GetRand(vNodesCopy.size())];
        for (CNode* pnode : vNodesCopy)
        {
            // Receive messages
            {
                TRY_LOCK(pnode->cs_vRecv, lockRecv);
                if (lockRecv)
                    ProcessMessages(pnode);
            }
            if (fShutdown)
                return;

            // Send messages
            {
                TRY_LOCK(pnode->cs_vSend, lockSend);
                if (lockSend)
                    SendMessages(pnode, pnode == pnodeTrickle);
            }
            if (fShutdown)
                return;
        }

        {
            LOCK(cs_vNodes);
            for (CNode* pnode : vNodesCopy)
                pnode->Release();
        }

        // Blocks of the initial download that wait for their sync are connected when the batch is full or has waited long enough
        // (also with no peer: the blocks a restart kept are connected this way)
        {
            TRY_LOCK(cs_main, lockMain);
            if (lockMain)
                FlushPendingBlocksIfDue();
        }

        // Wait and allow messages to bunch up.
        // Reduce vnThreadsRunning so StopNode has permission to exit while
        // we're sleeping, but we must always check fShutdown after doing this.
        vnThreadsRunning[static_cast<int>(ThreadId::MessageHandler)]--;
        Sleep(100);
        // fRequestShutdown is only set by the SIGTERM/SIGINT handler: an ordinary stop, which exits 0 (a fatal error asks for
        // its own non-zero status through StartShutdown(1), and the first non-zero request wins)
        if (fRequestShutdown)
            StartShutdown();
        vnThreadsRunning[static_cast<int>(ThreadId::MessageHandler)]++;
        if (fShutdown)
            return;
    }
}






bool BindListenPort(const CService &addrBind, string& strError)
{
    strError = "";
    int nOne = 1;

#ifdef WIN32
    // Initialize Windows Sockets
    WSADATA wsadata;
    int ret = WSAStartup(MAKEWORD(2,2), &wsadata);
    if (ret != NO_ERROR)
    {
        strError = strprintf("Error: TCP/IP socket library failed to start (WSAStartup returned error %d)", ret);
        LogPrintf("%s\n", strError.c_str());
        return false;
    }
#endif

    // Create socket for listening for incoming connections
#ifdef USE_IPV6
    struct sockaddr_storage sockaddr;
#else
    struct sockaddr sockaddr;
#endif
    socklen_t len = sizeof(sockaddr);
    if (!addrBind.GetSockAddr((struct sockaddr*)&sockaddr, &len))
    {
        strError = strprintf("Error: bind address family for %s not supported", addrBind.ToString().c_str());
        LogPrintf("%s\n", strError.c_str());
        return false;
    }

    SOCKET hListenSocket = socket(((struct sockaddr*)&sockaddr)->sa_family, SOCK_STREAM, IPPROTO_TCP);
    if (hListenSocket == INVALID_SOCKET)
    {
        strError = strprintf("Error: Couldn't open socket for incoming connections (socket returned error %d)", WSAGetLastError());
        LogPrintf("%s\n", strError.c_str());
        return false;
    }

#ifdef SO_NOSIGPIPE
    // Different way of disabling SIGPIPE on BSD
    setsockopt(hListenSocket, SOL_SOCKET, SO_NOSIGPIPE, reinterpret_cast<void*>(&nOne), sizeof(int));
#endif

#ifndef WIN32
    // Allow binding if the port is still in TIME_WAIT state after
    // the program was closed and restarted.  Not an issue on windows.
    setsockopt(hListenSocket, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<void*>(&nOne), sizeof(int));
#endif


#ifdef WIN32
    // Set to nonblocking, incoming connections will also inherit this
    if (ioctlsocket(hListenSocket, FIONBIO, reinterpret_cast<u_long*>(&nOne)) == SOCKET_ERROR)
#else
    if (fcntl(hListenSocket, F_SETFL, O_NONBLOCK) == SOCKET_ERROR)
#endif
    {
        strError = strprintf("Error: Couldn't set properties on socket for incoming connections (error %d)", WSAGetLastError());
        LogPrintf("%s\n", strError.c_str());
        return false;
    }

#ifdef USE_IPV6
    // some systems don't have IPV6_V6ONLY but are always v6only; others do have the option
    // and enable it by default or not. Try to enable it, if possible.
    if (addrBind.IsIPv6()) {
#ifdef IPV6_V6ONLY
        setsockopt(hListenSocket, IPPROTO_IPV6, IPV6_V6ONLY, reinterpret_cast<const char*>(&nOne), sizeof(int));
#endif
#ifdef WIN32
        int nProtLevel = 10 /* PROTECTION_LEVEL_UNRESTRICTED */;
        int nParameterId = 23 /* IPV6_PROTECTION_LEVEl */;
        // this call is allowed to fail
        setsockopt(hListenSocket, IPPROTO_IPV6, nParameterId, reinterpret_cast<const char*>(&nProtLevel), sizeof(int));
#endif
    }
#endif

    if (::bind(hListenSocket, (struct sockaddr*)&sockaddr, len) == SOCKET_ERROR)
    {
        int nErr = WSAGetLastError();
        if (nErr == WSAEADDRINUSE)
            strError = strprintf(_("Unable to bind to %s on this computer. CorgiCoin is probably already running."), addrBind.ToString().c_str());
        else
            strError = strprintf(_("Unable to bind to %s on this computer (bind returned error %d, %s)"), addrBind.ToString().c_str(), nErr, strerror(nErr));
        LogPrintf("%s\n", strError.c_str());
        return false;
    }
    LogPrintf("Bound to %s\n", addrBind.ToString().c_str());

    // Listen for incoming connections
    if (listen(hListenSocket, SOMAXCONN) == SOCKET_ERROR)
    {
        strError = strprintf("Error: Listening for incoming connections failed (listen returned error %d)", WSAGetLastError());
        LogPrintf("%s\n", strError.c_str());
        return false;
    }

    vhListenSocket.push_back(hListenSocket);

    if (addrBind.IsRoutable() && fDiscover)
        AddLocal(addrBind, static_cast<int>(Local::Bind));

    return true;
}

void static Discover()
{
    if (!fDiscover)
        return;

#ifdef WIN32
    // Get local host ip
    char pszHostName[1000] = "";
    if (gethostname(pszHostName, sizeof(pszHostName)) != SOCKET_ERROR)
    {
        vector<CNetAddr> vaddr;
        if (LookupHost(pszHostName, vaddr))
        {
            for (const CNetAddr &addr : vaddr)
            {
                AddLocal(addr, static_cast<int>(Local::If));
            }
        }
    }
#else
    // Get local host ip
    struct ifaddrs* myaddrs;
    if (getifaddrs(&myaddrs) == 0)
    {
        for (struct ifaddrs* ifa = myaddrs; ifa != nullptr; ifa = ifa->ifa_next)
        {
            if (ifa->ifa_addr == nullptr) continue;
            if ((ifa->ifa_flags & IFF_UP) == 0) continue;
            if (strcmp(ifa->ifa_name, "lo") == 0) continue;
            if (strcmp(ifa->ifa_name, "lo0") == 0) continue;
            if (ifa->ifa_addr->sa_family == AF_INET)
            {
                struct sockaddr_in* s4 = (struct sockaddr_in*)(ifa->ifa_addr);
                CNetAddr addr(s4->sin_addr);
                if (AddLocal(addr, static_cast<int>(Local::If)))
                    LogPrintf("IPv4 %s: %s\n", ifa->ifa_name, addr.ToString().c_str());
            }
#ifdef USE_IPV6
            else if (ifa->ifa_addr->sa_family == AF_INET6)
            {
                struct sockaddr_in6* s6 = (struct sockaddr_in6*)(ifa->ifa_addr);
                CNetAddr addr(s6->sin6_addr);
                if (AddLocal(addr, static_cast<int>(Local::If)))
                    LogPrintf("IPv6 %s: %s\n", ifa->ifa_name, addr.ToString().c_str());
            }
#endif
        }
        freeifaddrs(myaddrs);
    }
#endif

    CreateThread(ThreadGetMyExternalIP, nullptr);
}

void StartNode(void* parg)
{
    // Make this thread recognisable as the startup thread
    RenameThread("corgicoin-start");

    if (!semOutbound) {
        // initialize semaphore
        int nMaxOutbound = min(MAX_OUTBOUND_CONNECTIONS, GetMaxConnections());
        semOutbound = std::make_unique<CSemaphore>(nMaxOutbound);
    }

    if (!pnodeLocalHost)
        pnodeLocalHost = std::make_unique<CNode>(INVALID_SOCKET, CAddress(CService("127.0.0.1", 0), nLocalServices));

    Discover();

    //
    // Start threads
    //

    if (!GetBoolArg("-dnsseed", true))
        LogPrintf("DNS seeding disabled\n");
    else
        if (!CreateThread(ThreadDNSAddressSeed, nullptr))
            LogPrintf("Error: CreateThread(ThreadDNSAddressSeed) failed\n");

    // Map ports with UPnP
    if (fUseUPnP)
        MapPort();

    // Send and receive from sockets, accept connections
    if (!CreateThread(ThreadSocketHandler, nullptr))
        LogPrintf("Error: CreateThread(ThreadSocketHandler) failed\n");

    // Initiate outbound connections from -addnode (and later `addnode` RPC calls)
    {
        LOCK(cs_vAddedNodes);
        vAddedNodes = GetMultiArgs("-addnode");
    }
    if (!CreateThread(ThreadOpenAddedConnections, nullptr))
        LogPrintf("Error: CreateThread(ThreadOpenAddedConnections) failed\n");

    // Initiate outbound connections
    if (!CreateThread(ThreadOpenConnections, nullptr))
        LogPrintf("Error: CreateThread(ThreadOpenConnections) failed\n");

    // Process messages
    if (!CreateThread(ThreadMessageHandler, nullptr))
        LogPrintf("Error: CreateThread(ThreadMessageHandler) failed\n");

    // Dump network addresses
    if (!CreateThread(ThreadDumpAddress, nullptr))
        LogPrintf("Error; CreateThread(ThreadDumpAddress) failed\n");

    // Generate coins in the background
    GenerateBitcoins(GetBoolArg("-gen", false), pwalletMain.get());
}

bool StopNode()
{
    LogPrintf("StopNode()\n");
    vAnchorsAtStop = ChooseAnchors();   // before the connections are closed
    fShutdown = true;
    nTransactionsUpdated++;
    RPCAbortConnections();   // idle keep-alive clients would otherwise hold their handler threads, and this, forever
    int64 nStart = GetTime();
    if (semOutbound)
        for (int i=0; i<MAX_OUTBOUND_CONNECTIONS; i++)
            semOutbound->post();
    do
    {
        int nThreadsRunning = 0;
        for (int n = 0; n < static_cast<int>(ThreadId::Max); n++)
            nThreadsRunning += vnThreadsRunning[n];
        if (nThreadsRunning == 0)
            break;
        if (GetTime() - nStart > 20)
            break;
        Sleep(20);
    } while(true);
    if (vnThreadsRunning[static_cast<int>(ThreadId::SocketHandler)] > 0) LogPrintf("ThreadSocketHandler still running\n");
    if (vnThreadsRunning[static_cast<int>(ThreadId::OpenConnections)] > 0) LogPrintf("ThreadOpenConnections still running\n");
    if (vnThreadsRunning[static_cast<int>(ThreadId::MessageHandler)] > 0) LogPrintf("ThreadMessageHandler still running\n");
    if (vnThreadsRunning[static_cast<int>(ThreadId::Miner)] > 0) LogPrintf("ThreadBitcoinMiner still running\n");
    if (vnThreadsRunning[static_cast<int>(ThreadId::RpcListener)] > 0) LogPrintf("ThreadRPCListener still running\n");
    if (vnThreadsRunning[static_cast<int>(ThreadId::RpcHandler)] > 0) LogPrintf("ThreadsRPCServer still running\n");
#ifdef USE_UPNP
    if (vnThreadsRunning[static_cast<int>(ThreadId::Upnp)] > 0) LogPrintf("ThreadMapPort still running\n");
#endif
    if (vnThreadsRunning[static_cast<int>(ThreadId::DnsSeed)] > 0) LogPrintf("ThreadDNSAddressSeed still running\n");
    if (vnThreadsRunning[static_cast<int>(ThreadId::AddedConnections)] > 0) LogPrintf("ThreadOpenAddedConnections still running\n");
    if (vnThreadsRunning[static_cast<int>(ThreadId::DumpAddress)] > 0) LogPrintf("ThreadDumpAddresses still running\n");
    // Handlers finish the request they are in and exit. Connections that arrived late are aborted on each pass. There is
    // no time limit: a handler can be in a long rescan or reorganisation, and Shutdown() closes the databases and frees the
    // wallet without cs_main or cs_wallet, so going on without it would pull them from under a live thread.
    int64 nWaitStart = GetTime();
    bool fLoggedWait = false;
    while (vnThreadsRunning[static_cast<int>(ThreadId::MessageHandler)] > 0 || vnThreadsRunning[static_cast<int>(ThreadId::RpcHandler)] > 0)
    {
        RPCAbortConnections();
        if (!fLoggedWait && GetTime() - nWaitStart > 30)
        {
            LogPrintf("StopNode(): message or RPC handler threads still running after 30 seconds (a long command or reorganisation?); waiting for them\n");
            fLoggedWait = true;
        }
        Sleep(20);
    }
    Sleep(50);
    DumpAddresses();
    DumpAnchors();
    return true;
}

class CNetCleanup
{
public:
    CNetCleanup() = default;
    ~CNetCleanup()
    {
        // Close sockets
        for (CNode* pnode : vNodes)
            if (pnode->hSocket != INVALID_SOCKET)
                closesocket(pnode->hSocket);
        for (SOCKET hListenSocket : vhListenSocket)
            if (hListenSocket != INVALID_SOCKET)
                if (closesocket(hListenSocket) == SOCKET_ERROR)
                    LogPrintf("closesocket(hListenSocket) failed with error %d\n", WSAGetLastError());

#ifdef WIN32
        // Shutdown Windows Sockets
        WSACleanup();
#endif
    }
}
instance_of_cnetcleanup;
