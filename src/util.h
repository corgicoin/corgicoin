// Copyright (c) 2009-2010 Satoshi Nakamoto
// Copyright (c) 2009-2012 The Bitcoin developers
// Copyright (c) 2011-2012 Litecoin Developers
// Copyright (c) 2013 Dogecoin Developers
// Copyright (c) 2014-2026 Corgicoin Developers
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_UTIL_H
#define BITCOIN_UTIL_H

#ifdef NDEBUG
#error "CorgiCoin must not be built with NDEBUG: assert() guards consensus and signing code. Remove -DNDEBUG from the build flags."
#endif

#include "uint256.h"

#ifndef WIN32
#include <sys/types.h>
#include <sys/time.h>
#include <sys/resource.h>
#else
#include <sys/types.h>  // provides pid_t on MinGW
#endif
#include <algorithm>
#include <atomic>
#include <cmath>
#include <map>
#include <vector>
#include <mutex>
#include <string>
#include <type_traits>

#include <thread>
#include <chrono>
#include <filesystem>

#include <openssl/sha.h>
#include <openssl/ripemd.h>

#include "netbase.h" // for AddTimeData
#include "logging.h"

// Note: int64 and uint64 are defined in uint256.h (included above)

constexpr int64 COIN = 100000000;
constexpr int64 CENT = 1000000;

// #define loop was removed — it conflicts with Qt6's qeventloop.h parameter names
#define BEGIN(a)            (reinterpret_cast<char*>(const_cast<std::remove_const_t<std::remove_reference_t<decltype(a)>>*>(&(a))))
#define END(a)              (reinterpret_cast<char*>(const_cast<std::remove_const_t<std::remove_reference_t<decltype(a)>>*>(&((&(a))[1]))))
#define UBEGIN(a)           (reinterpret_cast<unsigned char*>(const_cast<std::remove_const_t<std::remove_reference_t<decltype(a)>>*>(&(a))))
#define UEND(a)             (reinterpret_cast<unsigned char*>(const_cast<std::remove_const_t<std::remove_reference_t<decltype(a)>>*>(&((&(a))[1]))))
#define ARRAYLEN(array)     (sizeof(array)/sizeof((array)[0]))
// printf macro removed — use LogPrintf() from logging.h instead

#ifndef PRI64d
#if defined(_MSC_VER) || defined(__MSVCRT__)
#define PRI64d  "I64d"
#define PRI64u  "I64u"
#define PRI64x  "I64x"
#else
#define PRI64d  "lld"
#define PRI64u  "llu"
#define PRI64x  "llx"
#endif
#endif

// Align by increasing pointer, must have extra space at end of buffer
template <size_t nBytes, typename T>
T* alignup(T* p)
{
    union
    {
        T* ptr;
        size_t n;
    } u;
    u.ptr = p;
    u.n = (u.n + (nBytes-1)) & ~(nBytes-1);
    return u.ptr;
}

#ifdef WIN32
#define MSG_NOSIGNAL        0
#define MSG_DONTWAIT        0

#ifndef S_IRUSR
#define S_IRUSR             0400
#define S_IWUSR             0200
#endif
#define unlink              _unlink
#else
#define _vsnprintf(a,b,c,d) vsnprintf(a,b,c,d)
#define strlwr(psz)         to_lower(psz)
#define _strlwr(psz)        to_lower(psz)
#define MAX_PATH            1024
inline void Sleep(int64 n)
{
    // Clamp sleep time to 10 years to avoid potential overflow issues
    int64 clampedTime = (n > 315576000000LL) ? 315576000000LL : n;
    std::this_thread::sleep_for(std::chrono::milliseconds(clampedTime));
}
#endif









extern std::map<std::string, std::string> mapArgs;
extern std::map<std::string, std::vector<std::string> > mapMultiArgs;
// The values of a repeatable option. Unlike mapMultiArgs[...] this never inserts, so threads can read it while others do.
const std::vector<std::string>& GetMultiArgs(const std::string& strArg);
extern bool fDebug;
extern bool fDebugNet;
extern bool fPrintToConsole;
extern bool fPrintToDebugger;
extern std::atomic<bool> fRequestShutdown;
extern std::atomic<bool> fShutdown;   // set by the shutdown thread, read by every worker thread
extern bool fDaemon;
extern bool fServer;
extern bool fCommandLine;
/** A string several threads read and write (strMiscWarning): copies in and out under a lock of its own. */
class CLockedString
{
public:
    CLockedString& operator=(const std::string& str) { std::lock_guard<std::mutex> lock(m_mutex); m_str = str; return *this; }
    std::string get() const { std::lock_guard<std::mutex> lock(m_mutex); return m_str; }
    operator std::string() const { return get(); }
private:
    mutable std::mutex m_mutex;
    std::string m_str;
};
// Shown by GetWarnings() (getinfo, the status bar); written by the node, wallet and network threads.
extern CLockedString strMiscWarning;
extern bool fTestNet;
extern bool fRegTest;   // -regtest: private instant-mining chain; implies fTestNet
extern bool fNoListen;
extern bool fLogTimestamps;
extern bool fLogIPs;      // -logips: public IPv4 addresses are written to the log (default); -logips=0 replaces them by [ip]
extern bool fLogJson;     // -logformat=json: one JSON object per line in debug.log
/** Replace public IPv4 addresses (with their port) by [ip]; private and loopback ones, and version numbers like v4.8.0.0, stay. */
std::string MaskLogIPs(const std::string& str);
/** One JSON object for a log line: {"time":"...","msg":"..."} */
std::string LogLineToJson(const std::string& strLine, int64 nTime);
extern bool fReopenDebugLog;

void RandAddSeed();
void RandAddSeedPerfmon();
int OutputDebugStringF(const char* pszFormat, ...)
#if defined(__GNUC__) || defined(__clang__)
    __attribute__((format(printf, 1, 2)))
#endif
    ;
int my_snprintf(char* buffer, size_t limit, const char* format, ...);

/* It is not allowed to use va_start with a pass-by-reference argument.
   (C++ standard, 18.7, paragraph 3). Use a dummy argument to work around this, and use a
   macro to keep similar semantics.
*/
std::string real_strprintf(const std::string &format, int dummy, ...);
#define strprintf(format, ...) real_strprintf(format, 0, __VA_ARGS__)
std::string vstrprintf(const std::string &format, va_list ap);

bool error(const char *format, ...);
void LogException(std::exception* pex, const char* pszThread);
void PrintException(std::exception* pex, const char* pszThread);
void PrintExceptionContinue(std::exception* pex, const char* pszThread);
void ParseString(const std::string& str, char c, std::vector<std::string>& v);

// Small string helpers (replace the boost::algorithm::string uses).
std::string ToLower(const std::string& str);
std::string TrimString(const std::string& str);
/** Text that came from a peer, made safe to print, log or put in a JSON reply: printable ASCII only, at most nMaxLength bytes. */
std::string SanitizeString(const std::string& str, std::size_t nMaxLength = 256);

/** Compare two secrets without stopping at the first difference, so the time taken does not tell a caller how many
 *  leading characters it guessed right. Only the lengths can leak. */
bool TimingResistantEqual(const std::string& a, const std::string& b);
// Case-insensitive ASCII prefix test (boost::algorithm::istarts_with).
bool IStartsWith(const std::string& str, const std::string& prefix);
// Shell-style tokenizer matching boost::escaped_list_separator('\\',' ','"'):
// space-separated, double-quoted sections kept whole, backslash escapes the
// next char. Throws std::runtime_error on a trailing escape or unterminated
// quote. Consecutive separators yield empty tokens, as the boost version did.
std::vector<std::string> ParseCommandLine(const std::string& str);
std::string FormatMoney(int64 n, bool fPlus=false);
bool ParseMoney(const std::string& str, int64& nRet);
bool ParseMoney(const char* pszIn, int64& nRet);
std::vector<unsigned char> ParseHex(const char* psz);
std::vector<unsigned char> ParseHex(const std::string& str);
bool IsHex(const std::string& str);
std::vector<unsigned char> DecodeBase64(const char* p, bool* pfInvalid = nullptr);
std::string DecodeBase64(const std::string& str);
std::string EncodeBase64(const unsigned char* pch, size_t len);
std::string EncodeBase64(const std::string& str);
std::vector<unsigned char> DecodeBase32(const char* p, bool* pfInvalid = nullptr);
std::string DecodeBase32(const std::string& str);
std::string EncodeBase32(const unsigned char* pch, size_t len);
std::string EncodeBase32(const std::string& str);
void ParseParameters(int argc, const char*const argv[]);
bool WildcardMatch(const char* psz, const char* mask);
bool WildcardMatch(const std::string& str, const std::string& mask);
bool FileCommit(FILE *fileout);   // false when the data could not be written out
int GetFilesize(FILE* file);
bool RenameOver(std::filesystem::path src, std::filesystem::path dest);
std::filesystem::path GetDefaultDataDir();
const std::filesystem::path &GetDataDir(bool fNetSpecific = true);
std::filesystem::path GetConfigFile();
std::filesystem::path GetPidFile();
void CreatePidFile(const std::filesystem::path &path, pid_t pid);
void ReadConfigFile(std::map<std::string, std::string>& mapSettingsRet, std::map<std::string, std::vector<std::string> >& mapMultiSettingsRet);
#ifdef WIN32
std::filesystem::path GetSpecialFolderPath(int nFolder, bool fCreate = true);
#endif
/** Cut debug.log down to its last 200 kB if it is over nMaxBytes. */
void ShrinkDebugFile(uint64_t nMaxBytes = 10 * 1000000);
/** -debuglogmaxkb: debug.log past this size becomes debug.log.old and a new one is begun. 0 (the default): never. */
extern uint64_t nDebugLogMaxBytes;
int GetRandInt(int nMax);
uint64 GetRand(uint64 nMax);
// Fill buf with num cryptographically strong random bytes. RAND_bytes can fail (OS entropy unavailable,
// DRBG reseed failure) and then leaves the buffer untouched; carrying on would silently hand out zero or
// stale nonces, keys and seeds, so this aborts instead.
void GetRandBytes(unsigned char* buf, int num);
// Same, but reports failure to the caller so key and seed generation can fail cleanly.
bool GetRandBytesChecked(unsigned char* buf, int num);
uint256 GetRandHash();
int64 GetTime();
void SetMockTime(int64 nMockTimeIn);
int64 GetAdjustedTime();
int64 GetTimeOffset();
/** The most the peers' clocks may move ours (seconds): half the 5 minutes a block may be ahead of it. */
static constexpr int64 MAX_TIME_OFFSET = 150;
long hex2long(const char* hexString);
std::string FormatFullVersion();
std::string FormatSubVersion(const std::string& name, int nClientVersion, const std::vector<std::string>& comments);
void AddTimeData(const CNetAddr& ip, int64 nTime);
void runCommand(std::string strCommand);
// Run a -blocknotify or -walletnotify command on one of a few worker threads (bounded; false if it could not be queued)
bool QueueNotifyCommand(const std::string& strCommand);









inline std::string i64tostr(int64 n)
{
    return strprintf("%" PRI64d, n);
}

inline std::string itostr(int n)
{
    return strprintf("%d", n);
}

inline int64 atoi64(const char* psz)
{
#ifdef _MSC_VER
    return _atoi64(psz);
#else
    return strtoll(psz, nullptr, 10);
#endif
}

inline int64 atoi64(const std::string& str)
{
#ifdef _MSC_VER
    return _atoi64(str.c_str());
#else
    return strtoll(str.c_str(), nullptr, 10);
#endif
}

inline int atoi(const std::string& str)
{
    return atoi(str.c_str());
}

inline int roundint(double d)
{
    return static_cast<int>(d > 0 ? d + 0.5 : d - 0.5);
}

inline int64 roundint64(double d)
{
    return static_cast<int64>(d > 0 ? d + 0.5 : d - 0.5);
}

inline int64 abs64(int64 n)
{
    return (n >= 0 ? n : -n);
}

template<typename T>
std::string HexStr(const T itbegin, const T itend, bool fSpaces=false)
{
    std::vector<char> rv;
    static char hexmap[16] = { '0', '1', '2', '3', '4', '5', '6', '7',
                               '8', '9', 'a', 'b', 'c', 'd', 'e', 'f' };
    rv.reserve((itend-itbegin)*3);
    for(T it = itbegin; it < itend; ++it)
    {
        unsigned char val = static_cast<unsigned char>(*it);
        if(fSpaces && it != itbegin)
            rv.push_back(' ');
        rv.push_back(hexmap[val>>4]);
        rv.push_back(hexmap[val&15]);
    }

    return std::string(rv.begin(), rv.end());
}

inline std::string HexStr(const std::vector<unsigned char>& vch, bool fSpaces=false)
{
    return HexStr(vch.begin(), vch.end(), fSpaces);
}

template<typename T>
void PrintHex(const T pbegin, const T pend, const char* pszFormat="%s", bool fSpaces=true)
{
    LogPrintf(pszFormat, HexStr(pbegin, pend, fSpaces).c_str());
}

inline void PrintHex(const std::vector<unsigned char>& vch, const char* pszFormat="%s", bool fSpaces=true)
{
    LogPrintf(pszFormat, HexStr(vch, fSpaces).c_str());
}

inline int64 GetPerformanceCounter()
{
    int64 nCounter = 0;
#ifdef WIN32
    QueryPerformanceCounter(reinterpret_cast<LARGE_INTEGER*>(&nCounter));
#else
    timeval t;
    gettimeofday(&t, nullptr);
    nCounter = static_cast<int64>(t.tv_sec) * 1000000 + t.tv_usec;
#endif
    return nCounter;
}

inline int64 GetTimeMillis()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

inline int64 GetTimeMicros()
{
    return std::chrono::duration_cast<std::chrono::microseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

inline std::string DateTimeStrFormat(const char* pszFormat, int64 nTime)
{
    time_t n = nTime;
    struct tm tmTime;      // gmtime() hands out a buffer shared by every thread
#ifdef WIN32
    gmtime_s(&tmTime, &n);
#else
    gmtime_r(&n, &tmTime);
#endif
    struct tm* ptmTime = &tmTime;
    char pszTime[200];
    strftime(pszTime, sizeof(pszTime), pszFormat, ptmTime);
    return pszTime;
}

template<typename T>
void skipspaces(T& it)
{
    while (isspace(*it))
        ++it;
}

inline bool IsSwitchChar(char c)
{
#ifdef WIN32
    return c == '-' || c == '/';
#else
    return c == '-';
#endif
}

/**
 * Return string argument or default value
 *
 * @param strArg Argument to get (e.g. "-foo")
 * @param default (e.g. "1")
 * @return command-line argument or default value
 */
std::string GetArg(const std::string& strArg, const std::string& strDefault);

/**
 * Return integer argument or default value
 *
 * @param strArg Argument to get (e.g. "-foo")
 * @param default (e.g. 1)
 * @return command-line argument (0 if invalid number) or default value
 */
int64 GetArg(const std::string& strArg, int64 nDefault);

/**
 * Return boolean argument or default value
 *
 * @param strArg Argument to get (e.g. "-foo")
 * @param default (true or false)
 * @return command-line argument or default value
 */
bool GetBoolArg(const std::string& strArg, bool fDefault=false);

/**
 * Set an argument if it doesn't already have a value
 *
 * @param strArg Argument to set (e.g. "-foo")
 * @param strValue Value (e.g. "1")
 * @return true if argument gets set, false if it already had a value
 */
bool SoftSetArg(const std::string& strArg, const std::string& strValue);

/**
 * Set a boolean argument if it doesn't already have a value
 *
 * @param strArg Argument to set (e.g. "-foo")
 * @param fValue Value (e.g. false)
 * @return true if argument gets set, false if it already had a value
 */
bool SoftSetBoolArg(const std::string& strArg, bool fValue);









// Randomize the stack to help protect against buffer overrun exploits
#define IMPLEMENT_RANDOMIZE_STACK(ThreadFn)     \
    {                                           \
        static std::atomic<int> nLoops;               \
        if (nLoops <= 0)                        \
            nLoops = GetRand(20) + 1;           \
        if (nLoops-- > 1)                       \
        {                                       \
            ThreadFn;                           \
            return;                             \
        }                                       \
    }


template<typename T1>
inline uint256 Hash(const T1 pbegin, const T1 pend)
{
    static unsigned char pblank[1];
    uint256 hash1;
    SHA256((pbegin == pend ? pblank : reinterpret_cast<const unsigned char*>(&pbegin[0])), (pend - pbegin) * sizeof(pbegin[0]), reinterpret_cast<unsigned char*>(&hash1));
    uint256 hash2;
    SHA256(reinterpret_cast<const unsigned char*>(&hash1), sizeof(hash1), reinterpret_cast<unsigned char*>(&hash2));
    return hash2;
}

class CHashWriter
{
private:
    SHA256_CTX ctx;

public:
    int nType;
    int nVersion;

    void Init() {
        SHA256_Init(&ctx);
    }

    CHashWriter(int nTypeIn, int nVersionIn) : nType(nTypeIn), nVersion(nVersionIn) {
        Init();
    }

    CHashWriter& write(const char *pch, size_t size) {
        SHA256_Update(&ctx, pch, size);
        return (*this);
    }

    // invalidates the object
    uint256 GetHash() {
        uint256 hash1;
        SHA256_Final(reinterpret_cast<unsigned char*>(&hash1), &ctx);
        uint256 hash2;
        SHA256(reinterpret_cast<const unsigned char*>(&hash1), sizeof(hash1), reinterpret_cast<unsigned char*>(&hash2));
        return hash2;
    }

    template<typename T>
    CHashWriter& operator<<(const T& obj) {
        // Serialize to this stream
        ::Serialize(*this, obj, nType, nVersion);
        return (*this);
    }
};


template<typename T1, typename T2>
inline uint256 Hash(const T1 p1begin, const T1 p1end,
                    const T2 p2begin, const T2 p2end)
{
    static unsigned char pblank[1];
    uint256 hash1;
    SHA256_CTX ctx;
    SHA256_Init(&ctx);
    SHA256_Update(&ctx, (p1begin == p1end ? pblank : reinterpret_cast<const unsigned char*>(&p1begin[0])), (p1end - p1begin) * sizeof(p1begin[0]));
    SHA256_Update(&ctx, (p2begin == p2end ? pblank : reinterpret_cast<const unsigned char*>(&p2begin[0])), (p2end - p2begin) * sizeof(p2begin[0]));
    SHA256_Final(reinterpret_cast<unsigned char*>(&hash1), &ctx);
    uint256 hash2;
    SHA256(reinterpret_cast<const unsigned char*>(&hash1), sizeof(hash1), reinterpret_cast<unsigned char*>(&hash2));
    return hash2;
}

template<typename T1, typename T2, typename T3>
inline uint256 Hash(const T1 p1begin, const T1 p1end,
                    const T2 p2begin, const T2 p2end,
                    const T3 p3begin, const T3 p3end)
{
    static unsigned char pblank[1];
    uint256 hash1;
    SHA256_CTX ctx;
    SHA256_Init(&ctx);
    SHA256_Update(&ctx, (p1begin == p1end ? pblank : reinterpret_cast<const unsigned char*>(&p1begin[0])), (p1end - p1begin) * sizeof(p1begin[0]));
    SHA256_Update(&ctx, (p2begin == p2end ? pblank : reinterpret_cast<const unsigned char*>(&p2begin[0])), (p2end - p2begin) * sizeof(p2begin[0]));
    SHA256_Update(&ctx, (p3begin == p3end ? pblank : reinterpret_cast<const unsigned char*>(&p3begin[0])), (p3end - p3begin) * sizeof(p3begin[0]));
    SHA256_Final(reinterpret_cast<unsigned char*>(&hash1), &ctx);
    uint256 hash2;
    SHA256(reinterpret_cast<const unsigned char*>(&hash1), sizeof(hash1), reinterpret_cast<unsigned char*>(&hash2));
    return hash2;
}

template<typename T>
uint256 SerializeHash(const T& obj, int nType=SER_GETHASH, int nVersion=PROTOCOL_VERSION)
{
    CHashWriter ss(nType, nVersion);
    ss << obj;
    return ss.GetHash();
}

inline uint160 Hash160(const std::vector<unsigned char>& vch)
{
    uint256 hash1;
    SHA256(vch.data(), vch.size(), reinterpret_cast<unsigned char*>(&hash1));
    uint160 hash2;
    RIPEMD160(reinterpret_cast<const unsigned char*>(&hash1), sizeof(hash1), reinterpret_cast<unsigned char*>(&hash2));
    return hash2;
}


/** Median filter over a stream of values. 
 * Returns the median of the last N numbers
 */
template <typename T> class CMedianFilter
{
private:
    std::vector<T> vValues;
    std::vector<T> vSorted;
    unsigned int nSize;
public:
    CMedianFilter(unsigned int size, T initial_value):
        nSize(size)
    {
        vValues.reserve(size);
        vValues.push_back(initial_value);
        vSorted = vValues;
    }
    
    void input(T value)
    {
        if(vValues.size() == nSize)
        {
            vValues.erase(vValues.begin());
        }
        vValues.push_back(value);

        vSorted.resize(vValues.size());
        std::copy(vValues.begin(), vValues.end(), vSorted.begin());
        std::sort(vSorted.begin(), vSorted.end());
    }

    T median() const
    {
        int size = vSorted.size();
        assert(size>0);
        if(size & 1) // Odd number of elements
        {
            return vSorted[size/2];
        }
        else // Even number of elements
        {
            return (vSorted[size/2-1] + vSorted[size/2]) / 2;
        }
    }

    int size() const
    {
        return vValues.size();
    }

    std::vector<T> sorted () const
    {
        return vSorted;
    }
};










// Note: It turns out we might have been able to use std::thread
// by using TerminateThread(std::thread.native_handle(), 0);
#ifdef WIN32

inline bool CreateThread(void(*pfn)(void*), void* parg, bool fWantHandle=false)
{
    DWORD nUnused = 0;
    HANDLE hthread =
        ::CreateThread(
            nullptr,                     // default security
            0,                           // inherit stack size from parent
            (LPTHREAD_START_ROUTINE)pfn, // function pointer
            parg,                        // argument
            0,                           // creation option, start immediately
            &nUnused);                   // thread identifier
    if (hthread == nullptr)
    {
        LogPrintf("Error: CreateThread() returned %d\n", GetLastError());
        return false;
    }
    if (!fWantHandle)
        CloseHandle(hthread);
    return true;
}

inline void SetThreadPriority(int nPriority)
{
    SetThreadPriority(GetCurrentThread(), nPriority);
}
#else
inline bool CreateThread(void(*pfn)(void*), void* parg, bool fWantHandle=false)
{
    pthread_t hthread{};
    // pthread_create requires void*(*)(void*) but our thread functions are void(*)(void*).
    // The cast is safe on all POSIX platforms.
#ifdef __GNUC__
#pragma GCC diagnostic push
#if defined(__clang__)
#pragma GCC diagnostic ignored "-Wcast-function-type"
#else
#pragma GCC diagnostic ignored "-Wcast-function-type"
#endif
#endif
    int ret = pthread_create(&hthread, nullptr, reinterpret_cast<void*(*)(void*)>(pfn), parg);
#ifdef __GNUC__
#pragma GCC diagnostic pop
#endif
    if (ret != 0)
    {
        LogPrintf("Error: pthread_create() returned %d\n", ret);
        return false;
    }
    if (!fWantHandle)
        pthread_detach(hthread);
    return true;
}

#define THREAD_PRIORITY_LOWEST          PRIO_MAX
#define THREAD_PRIORITY_BELOW_NORMAL    2
#define THREAD_PRIORITY_NORMAL          0
#define THREAD_PRIORITY_ABOVE_NORMAL    0

inline void SetThreadPriority(int nPriority)
{
    // It's unclear if it's even possible to change thread priorities on Linux,
    // but we really and truly need it for the generation threads.
#ifdef PRIO_THREAD
    setpriority(PRIO_THREAD, 0, nPriority);
#else
    setpriority(PRIO_PROCESS, 0, nPriority);
#endif
}

inline void ExitThread(size_t nExitCode)
{
    pthread_exit(reinterpret_cast<void*>(nExitCode));
}
#endif

void RenameThread(const char* name);

inline uint32_t ByteReverse(uint32_t value)
{
    value = ((value & 0xFF00FF00) >> 8) | ((value & 0x00FF00FF) << 8);
    return (value<<16) | (value>>16);
}

#endif

