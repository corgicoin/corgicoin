// Copyright (c) 2009-2010 Satoshi Nakamoto
// Copyright (c) 2009-2012 The Bitcoin developers
// Copyright (c) 2011-2012 Litecoin Developers
// Copyright (c) 2013 Dogecoin Developers
// Copyright (c) 2014-2026 Corgicoin Developers
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include "util.h"
#include "sync.h"
#include "strlcpy.h"
#include "version.h"
#include "ui_interface.h"
#include "logging.h"

// Work around clang compilation problem in Boost 1.46:
// /usr/include/boost/program_options/detail/config_file.hpp:163:17: error: call to function 'to_internal' that is neither visible in the template definition nor found by argument-dependent lookup
// See also: http://stackoverflow.com/questions/10020179/compilation-fail-in-boost-librairies-program-options
//           http://clang.debian.net/status.php?version=3.0&key=CANNOT_FIND_FUNCTION
namespace boost {
    namespace program_options {
        std::string to_internal(const std::string&);
    }
}

#include <boost/program_options/detail/config_file.hpp>
#include <boost/program_options/parsers.hpp>
#include <filesystem>
#include <fstream>
#include <boost/thread.hpp>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>
#include <openssl/crypto.h>
#include <openssl/rand.h>
#include <stdarg.h>

#ifdef WIN32
#ifdef _MSC_VER
#pragma warning(disable:4786)
#pragma warning(disable:4804)
#pragma warning(disable:4805)
#pragma warning(disable:4717)
#endif
#ifdef _WIN32_WINNT
#undef _WIN32_WINNT
#endif
#define _WIN32_WINNT 0x0501
#ifdef _WIN32_IE
#undef _WIN32_IE
#endif
#define _WIN32_IE 0x0501
#define WIN32_LEAN_AND_MEAN 1
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <io.h> /* for _commit */
#include "shlobj.h"
#elif defined(__linux__)
# include <sys/prctl.h>
#endif

using namespace std;

map<string, string> mapArgs;
map<string, vector<string> > mapMultiArgs;

const std::vector<std::string>& GetMultiArgs(const std::string& strArg)
{
    static const std::vector<std::string> vEmpty;
    std::map<std::string, std::vector<std::string> >::const_iterator it = mapMultiArgs.find(strArg);
    return it == mapMultiArgs.end() ? vEmpty : it->second;
}
bool fDebug = false;
bool fDebugNet = false;
bool fPrintToConsole = false;
bool fPrintToDebugger = false;
std::atomic<bool> fRequestShutdown(false);
std::atomic<bool> fShutdown(false);
bool fDaemon = false;
bool fServer = false;
bool fCommandLine = false;
CLockedString strMiscWarning;
bool fTestNet = false;
bool fRegTest = false;
bool fNoListen = false;
bool fLogTimestamps = false;
bool fLogIPs = true;     // -logips, read at start-up (default on); true until then so early lines are not altered
bool fLogJson = false;

std::string MaskLogIPs(const std::string& str)
{
    std::string out;
    out.reserve(str.size());
    const size_t n = str.size();
    size_t i = 0;
    auto isdig = [&](size_t k) { return k < n && str[k] >= '0' && str[k] <= '9'; };
    while (i < n)
    {
        const bool fStart = isdig(i) && (i == 0 || !(isalnum((unsigned char)str[i - 1]) || str[i - 1] == '.' || str[i - 1] == '_'));
        if (fStart)
        {
            // up to four groups of one to three digits
            size_t j = i;
            int nGroups = 0;
            int v[4] = {0, 0, 0, 0};
            bool fOk = true;
            while (nGroups < 4)
            {
                size_t s = j;
                int val = 0;
                while (isdig(j) && j - s < 3) { val = val * 10 + (str[j] - '0'); j++; }
                if (j == s) { fOk = false; break; }
                v[nGroups++] = val;
                if (nGroups < 4)
                {
                    if (j < n && str[j] == '.') j++;
                    else { fOk = false; break; }
                }
            }
            // a fifth group, or a longer number, makes it something else (a version, a hash)
            if (fOk && (isdig(j) || (j + 1 < n && str[j] == '.' && isdig(j + 1))))
                fOk = false;
            if (fOk && v[0] <= 255 && v[1] <= 255 && v[2] <= 255 && v[3] <= 255)
            {
                const bool fPrivate = v[0] == 0 || v[0] == 10 || v[0] == 127 || (v[0] == 192 && v[1] == 168) ||
                                      (v[0] == 172 && v[1] >= 16 && v[1] <= 31) || (v[0] == 169 && v[1] == 254);
                if (!fPrivate)
                {
                    out += "[ip]";
                    if (j < n && str[j] == ':' && isdig(j + 1))
                    {
                        j++;
                        while (isdig(j)) j++;
                    }
                    i = j;
                    continue;
                }
            }
        }
        out += str[i++];
    }
    return out;
}

std::string LogLineToJson(const std::string& strLine, int64 nTime)
{
    std::string esc;
    for (unsigned char c : strLine)
    {
        switch (c)
        {
        case '"':  esc += "\\\""; break;
        case '\\': esc += "\\\\"; break;
        case '\t': esc += "\\t"; break;
        case '\r': esc += "\\r"; break;
        default:
            if (c < 0x20)
                esc += strprintf("\\u%04x", c);
            else
                esc += (char)c;
        }
    }
    return "{\"time\":\"" + DateTimeStrFormat("%Y-%m-%dT%H:%M:%SZ", nTime) + "\",\"msg\":\"" + esc + "\"}";
}
CMedianFilter<int64> vTimeOffsets(200,0);
bool fReopenDebugLog = false;
uint64_t nDebugLogMaxBytes = 0;

// Init openssl library multithreading support
#if OPENSSL_VERSION_NUMBER < 0x10100000L
// OpenSSL < 1.1.0 requires manual thread locking setup
static std::vector<std::unique_ptr<CCriticalSection>> vpmutexOpenSSL;
void locking_callback(int mode, int i, const char* file, int line)
{
    if (mode & CRYPTO_LOCK) {
        ENTER_CRITICAL_SECTION(*vpmutexOpenSSL[i]);
    } else {
        LEAVE_CRITICAL_SECTION(*vpmutexOpenSSL[i]);
    }
}
#endif
// OpenSSL >= 1.1.0 handles threading automatically

// Init
class CInit
{
public:
    CInit()
    {
#if OPENSSL_VERSION_NUMBER < 0x10100000L
        // Init openssl library multithreading support (OpenSSL < 1.1.0 only)
        vpmutexOpenSSL.resize(CRYPTO_num_locks());
        for (int i = 0; i < CRYPTO_num_locks(); i++)
            vpmutexOpenSSL[i] = std::make_unique<CCriticalSection>();
        CRYPTO_set_locking_callback(locking_callback);
#endif
        // OpenSSL >= 1.1.0 handles threading automatically

#ifdef WIN32
        // Seed random number generator with screen scrape and other hardware sources
        RAND_screen();
#endif

        // Seed random number generator with performance counter
        RandAddSeed();
    }
    ~CInit()
    {
#if OPENSSL_VERSION_NUMBER < 0x10100000L
        // Shutdown openssl library multithreading support (OpenSSL < 1.1.0 only)
        CRYPTO_set_locking_callback(nullptr);
        vpmutexOpenSSL.clear();  // unique_ptr automatically deletes
#endif
        // OpenSSL >= 1.1.0 cleanup is automatic
    }
}
instance_of_cinit;








void RandAddSeed()
{
    // Seed with CPU performance counter
    int64 nCounter = GetPerformanceCounter();
    RAND_add(&nCounter, sizeof(nCounter), 1.5);
    memset(&nCounter, 0, sizeof(nCounter));
}

void RandAddSeedPerfmon()
{
    RandAddSeed();

    // This can take up to 2 seconds, so only do it every 10 minutes
    static int64 nLastPerfmon;
    if (GetTime() < nLastPerfmon + 10 * 60)
        return;
    nLastPerfmon = GetTime();

#ifdef WIN32
    // Don't need this on Linux, OpenSSL automatically uses /dev/urandom
    // Seed with the entire set of perfmon data
    unsigned char pdata[250000];
    memset(pdata, 0, sizeof(pdata));
    unsigned long nSize = sizeof(pdata);
    long ret = RegQueryValueExA(HKEY_PERFORMANCE_DATA, "Global", nullptr, nullptr, pdata, &nSize);
    RegCloseKey(HKEY_PERFORMANCE_DATA);
    if (ret == ERROR_SUCCESS)
    {
        RAND_add(pdata, nSize, nSize/100.0);
        memset(pdata, 0, nSize);
        LogPrintf("RandAddSeed() %d bytes\n", nSize);
    }
#endif
}

bool GetRandBytesChecked(unsigned char* buf, int num)
{
    return RAND_bytes(buf, num) == 1;
}

void GetRandBytes(unsigned char* buf, int num)
{
    if (!GetRandBytesChecked(buf, num))
    {
        fprintf(stderr, "ERROR: RAND_bytes failed: the OpenSSL random number generator is unusable, aborting\n");
        LogPrintf("ERROR: RAND_bytes failed: the OpenSSL random number generator is unusable, aborting\n");
        std::abort();
    }
}

uint64 GetRand(uint64 nMax)
{
    if (nMax == 0)
        return 0;

    // The range of the random source must be a multiple of the modulus
    // to give every possible output value an equal possibility
    uint64 nRange = (std::numeric_limits<uint64>::max() / nMax) * nMax;
    uint64 nRand = 0;
    do
        GetRandBytes(reinterpret_cast<unsigned char*>(&nRand), sizeof(nRand));
    while (nRand >= nRange);
    return (nRand % nMax);
}

int GetRandInt(int nMax)
{
    return GetRand(nMax);
}

uint256 GetRandHash()
{
    uint256 hash;
    GetRandBytes(reinterpret_cast<unsigned char*>(&hash), sizeof(hash));
    return hash;
}








int OutputDebugStringF(const char* pszFormat, ...)
{
    int ret = 0;
    if (fPrintToConsole)
    {
        // print to console
        va_list arg_ptr;
        va_start(arg_ptr, pszFormat);
        if (fLogIPs)
            ret = vprintf(pszFormat, arg_ptr);
        else
        {
            const std::string strMasked = MaskLogIPs(vstrprintf(pszFormat, arg_ptr));
            ret = fputs(strMasked.c_str(), stdout) < 0 ? -1 : (int)strMasked.size();
        }
        va_end(arg_ptr);
    }
    else
    {
        // print to debug.log
        static FILE* fileout = nullptr;
        static bool fStartedNewLine = true;
        static std::mutex mutexDebugLog;
        // the lock covers opening the file too: two threads logging for the first time used to open it twice
        std::lock_guard<std::mutex> scoped_lock(mutexDebugLog);

        if (!fileout)
        {
            std::filesystem::path pathDebug = GetDataDir() / "debug.log";
            fileout = fopen(pathDebug.string().c_str(), "a");
            if (fileout) setbuf(fileout, nullptr); // unbuffered
        }
        if (fileout)
        {

            // reopen the log file, if requested
            if (fReopenDebugLog) {
                fReopenDebugLog = false;
                std::filesystem::path pathDebug = GetDataDir() / "debug.log";
                if (freopen(pathDebug.string().c_str(),"a",fileout) != nullptr)
                    setbuf(fileout, nullptr); // unbuffered
            }

            // -debuglogmaxkb: closed before it is renamed, which Windows insists on
            if (nDebugLogMaxBytes && static_cast<uint64_t>(ftell(fileout)) > nDebugLogMaxBytes)
            {
                const std::filesystem::path pathDebug = GetDataDir() / "debug.log";
                fclose(fileout);
                RenameOver(pathDebug, GetDataDir() / "debug.log.old");
                fileout = fopen(pathDebug.string().c_str(), "a");
                if (!fileout)
                    return ret;
                setbuf(fileout, nullptr);
            }

            // Format first, then stamp: whether a message ended its line has to be read from the text that is
            // written, not from the format (every message here is "%s", so the old test never saw a newline and
            // only the first line of the log was ever timestamped). Each line gets a stamp, so does each line
            // of a message that has several.
            va_list arg_ptr;
            va_start(arg_ptr, pszFormat);
            std::string strMessage = vstrprintf(pszFormat, arg_ptr);
            va_end(arg_ptr);
            if (!fLogIPs)
                strMessage = MaskLogIPs(strMessage);

            std::string strOut;
            strOut.reserve(strMessage.size() + 32);
            if (fLogJson)
            {
                // a line at a time: what has no newline yet waits for the rest of it
                static std::string strPartial;
                for (char c : strMessage)
                {
                    if (c == '\n')
                    {
                        strOut += LogLineToJson(strPartial, GetTime());
                        strOut += '\n';
                        strPartial.clear();
                    }
                    else
                        strPartial += c;
                }
            }
            else
            for (char c : strMessage)
            {
                if (fLogTimestamps && fStartedNewLine)
                {
                    strOut += DateTimeStrFormat("%x %H:%M:%S", GetTime());
                    strOut += ' ';
                }
                strOut += c;
                fStartedNewLine = (c == '\n');
            }
            ret = static_cast<int>(strOut.size());
            fwrite(strOut.data(), 1, strOut.size(), fileout);
        }
    }

#ifdef WIN32
    if (fPrintToDebugger)
    {
        static CCriticalSection cs_OutputDebugStringF;

        // accumulate and output a line at a time
        {
            LOCK(cs_OutputDebugStringF);
            static std::string buffer;

            va_list arg_ptr;
            va_start(arg_ptr, pszFormat);
            buffer += vstrprintf(pszFormat, arg_ptr);
            va_end(arg_ptr);

            int line_start = 0, line_end;
            while((line_end = buffer.find('\n', line_start)) != -1)
            {
                OutputDebugStringA(buffer.substr(line_start, line_end - line_start).c_str());
                line_start = line_end + 1;
            }
            buffer.erase(0, line_start);
        }
    }
#endif
    return ret;
}

string vstrprintf(const std::string &format, va_list ap)
{
    char buffer[50000];
    char* p = buffer;
    int limit = sizeof(buffer);
    int ret;
    while(true)
    {
        va_list arg_ptr;
        va_copy(arg_ptr, ap);
        ret = _vsnprintf(p, limit, format.c_str(), arg_ptr);
        va_end(arg_ptr);
        if (ret >= 0 && ret < limit)
            break;
        if (p != buffer)
            delete[] p;
        limit *= 2;
        p = new char[limit];
        if (p == nullptr)
            throw std::bad_alloc();
    }
    string str(p, p+ret);
    if (p != buffer)
        delete[] p;
    return str;
}

string real_strprintf(const std::string &format, int dummy, ...)
{
    va_list arg_ptr;
    va_start(arg_ptr, dummy);
    string str = vstrprintf(format, arg_ptr);
    va_end(arg_ptr);
    return str;
}

bool error(const char *format, ...)
{
    va_list arg_ptr;
    va_start(arg_ptr, format);
    std::string str = vstrprintf(format, arg_ptr);
    va_end(arg_ptr);
    LogPrintStr("ERROR: " + str + "\n");
    return false;
}


std::string ToLower(const std::string& str)
{
    std::string r(str);
    for (char& c : r)
        c = (char)tolower((unsigned char)c);
    return r;
}

bool TimingResistantEqual(const std::string& a, const std::string& b)
{
    // Walk the longer string end to end and fold a length mismatch into the result, instead of returning early
    const std::size_t n = a.size() > b.size() ? a.size() : b.size();
    unsigned char diff = a.size() == b.size() ? 0 : 1;
    for (std::size_t i = 0; i < n; i++)
    {
        const unsigned char ca = i < a.size() ? static_cast<unsigned char>(a[i]) : 0;
        const unsigned char cb = i < b.size() ? static_cast<unsigned char>(b[i]) : 0;
        diff |= ca ^ cb;
    }
    return diff == 0;
}

std::string SanitizeString(const std::string& str, std::size_t nMaxLength)
{
    std::string out;
    out.reserve(std::min(str.size(), nMaxLength));
    for (unsigned char c : str)
    {
        if (out.size() >= nMaxLength)
            break;
        if (c >= 0x20 && c <= 0x7e)
            out += static_cast<char>(c);
    }
    return out;
}

std::string TrimString(const std::string& str)
{
    std::string::size_type b = str.find_first_not_of(" \t\r\n");
    if (b == std::string::npos)
        return "";
    std::string::size_type e = str.find_last_not_of(" \t\r\n");
    return str.substr(b, e - b + 1);
}

bool IStartsWith(const std::string& str, const std::string& prefix)
{
    if (str.size() < prefix.size())
        return false;
    for (std::string::size_type i = 0; i < prefix.size(); i++)
        if (tolower((unsigned char)str[i]) != tolower((unsigned char)prefix[i]))
            return false;
    return true;
}

std::vector<std::string> ParseCommandLine(const std::string& str)
{
    std::vector<std::string> out;
    if (str.empty())
        return out;
    std::string cur;
    bool inQuotes = false;
    for (std::string::size_type i = 0; i < str.size(); i++)
    {
        char c = str[i];
        if (c == '\\')
        {
            if (i + 1 >= str.size())
                throw std::runtime_error("trailing escape character");
            cur += str[++i];
        }
        else if (c == '"')
        {
            inQuotes = !inQuotes;
        }
        else if (c == ' ' && !inQuotes)
        {
            out.push_back(cur);
            cur.clear();
        }
        else
        {
            cur += c;
        }
    }
    if (inQuotes)
        throw std::runtime_error("unterminated quote");
    out.push_back(cur);
    return out;
}

void ParseString(const string& str, char c, vector<string>& v)
{
    if (str.empty())
        return;
    string::size_type i1 = 0;
    string::size_type i2;
    while(true)
    {
        i2 = str.find(c, i1);
        if (i2 == str.npos)
        {
            v.push_back(str.substr(i1));
            return;
        }
        v.push_back(str.substr(i1, i2-i1));
        i1 = i2+1;
    }
}


string FormatMoney(int64 n, bool fPlus)
{
    // Note: not using straight sprintf here because we do NOT want
    // localized number formatting.
    // Unsigned, so that the lowest int64 (which has no positive counterpart) does not overflow when its sign is dropped
    uint64 n_abs = (n > 0 ? (uint64)n : (uint64)0 - (uint64)n);
    uint64 quotient = n_abs/COIN;
    uint64 remainder = n_abs%COIN;
    string str = strprintf("%" PRI64u ".%08" PRI64u, quotient, remainder);

    // Right-trim excess 0's before the decimal point:
    int nTrim = 0;
    for (int i = str.size()-1; (str[i] == '0' && isdigit(str[i-2])); --i)
        ++nTrim;
    if (nTrim)
        str.erase(str.size()-nTrim, nTrim);

    if (n < 0)
        str.insert(static_cast<unsigned int>(0), 1, '-');
    else if (fPlus && n > 0)
        str.insert(static_cast<unsigned int>(0), 1, '+');
    return str;
}


bool ParseMoney(const string& str, int64& nRet)
{
    return ParseMoney(str.c_str(), nRet);
}

bool ParseMoney(const char* pszIn, int64& nRet)
{
    string strWhole;
    int64 nUnits = 0;
    bool fDigits = false; // an amount has at least one digit: "", " " and "." are not 0
    const char* p = pszIn;
    // isspace and isdigit take an unsigned char value: a byte of 0x80 or more is not a valid argument as a plain char
    while (isspace((unsigned char)*p))
        p++;
    for (; *p; p++)
    {
        if (*p == '.')
        {
            p++;
            int64 nMult = CENT*10;
            while (isdigit((unsigned char)*p) && (nMult > 0))
            {
                fDigits = true;
                nUnits += nMult * (*p++ - '0');
                nMult /= 10;
            }
            break;
        }
        if (isspace((unsigned char)*p))
            break;
        if (!isdigit((unsigned char)*p))
            return false;
        fDigits = true;
        strWhole.insert(strWhole.end(), *p);
    }
    for (; *p; p++)
        if (!isspace((unsigned char)*p))
            return false;
    if (!fDigits)
        return false;
    if (strWhole.size() > 10) // guard against 63 bit overflow
        return false;
    if (nUnits < 0 || nUnits > COIN)
        return false;
    int64 nWhole = atoi64(strWhole);
    int64 nValue = nWhole*COIN + nUnits;

    nRet = nValue;
    return true;
}


static signed char phexdigit[256] =
{ -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
  -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
  -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
  0,1,2,3,4,5,6,7,8,9,-1,-1,-1,-1,-1,-1,
  -1,0xa,0xb,0xc,0xd,0xe,0xf,-1,-1,-1,-1,-1,-1,-1,-1,-1,
  -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
  -1,0xa,0xb,0xc,0xd,0xe,0xf,-1,-1,-1,-1,-1,-1,-1,-1,-1,
  -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
  -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
  -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
  -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
  -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
  -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
  -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
  -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
  -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1, };

bool IsHex(const string& str)
{
    for (unsigned char c : str)
    {
        if (phexdigit[c] < 0)
            return false;
    }
    return (str.size() > 0) && (str.size()%2 == 0);
}

vector<unsigned char> ParseHex(const char* psz)
{
    // convert hex dump to vector
    vector<unsigned char> vch;
    while(true)
    {
        while (isspace(*psz))
            psz++;
        signed char c = phexdigit[(unsigned char)*psz++];
        if (c == (signed char)-1)
            break;
        unsigned char n = (c << 4);
        c = phexdigit[(unsigned char)*psz++];
        if (c == (signed char)-1)
            break;
        n |= c;
        vch.push_back(n);
    }
    return vch;
}

vector<unsigned char> ParseHex(const string& str)
{
    return ParseHex(str.c_str());
}

static void InterpretNegativeSetting(string name, map<string, string>& mapSettingsRet)
{
    // interpret -nofoo as -foo=0 (and -nofoo=0 as -foo=1) as long as -foo not set
    if (name.find("-no") == 0)
    {
        std::string positive("-");
        positive.append(name.begin()+3, name.end());
        if (mapSettingsRet.count(positive) == 0)
        {
            bool value = !GetBoolArg(name);
            mapSettingsRet[positive] = (value ? "1" : "0");
        }
    }
}

void ParseParameters(int argc, const char* const argv[])
{
    mapArgs.clear();
    mapMultiArgs.clear();
    for (int i = 1; i < argc; i++)
    {
        char psz[10000];
        strlcpy(psz, argv[i], sizeof(psz));
        char* pszValue = const_cast<char*>("");
        if (strchr(psz, '='))
        {
            pszValue = strchr(psz, '=');
            *pszValue++ = '\0';
        }
        #ifdef WIN32
        _strlwr(psz);
        if (psz[0] == '/')
            psz[0] = '-';
        #endif
        if (psz[0] != '-')
            break;

        mapArgs[psz] = pszValue;
        mapMultiArgs[psz].push_back(pszValue);
    }

    // New 0.6 features:
    for (const auto& entry : mapArgs)
    {
        string name = entry.first;

        //  interpret --foo as -foo (as long as both are not set)
        if (name.find("--") == 0)
        {
            std::string singleDash(name.begin()+1, name.end());
            if (mapArgs.count(singleDash) == 0)
                mapArgs[singleDash] = entry.second;
            name = singleDash;
        }

        // interpret -nofoo as -foo=0 (and -nofoo=0 as -foo=1) as long as -foo not set
        InterpretNegativeSetting(name, mapArgs);
    }
}

std::string GetArg(const std::string& strArg, const std::string& strDefault)
{
    if (mapArgs.count(strArg))
        return mapArgs[strArg];
    return strDefault;
}

int64 GetArg(const std::string& strArg, int64 nDefault)
{
    if (mapArgs.count(strArg))
        return atoi64(mapArgs[strArg]);
    return nDefault;
}

bool GetBoolArg(const std::string& strArg, bool fDefault)
{
    if (mapArgs.count(strArg))
    {
        if (mapArgs[strArg].empty())
            return true;
        return (atoi(mapArgs[strArg]) != 0);
    }
    return fDefault;
}

bool SoftSetArg(const std::string& strArg, const std::string& strValue)
{
    if (mapArgs.count(strArg))
        return false;
    mapArgs[strArg] = strValue;
    return true;
}

bool SoftSetBoolArg(const std::string& strArg, bool fValue)
{
    if (fValue)
        return SoftSetArg(strArg, std::string("1"));
    else
        return SoftSetArg(strArg, std::string("0"));
}


string EncodeBase64(const unsigned char* pch, size_t len)
{
    static const char *pbase64 = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

    string strRet="";
    strRet.reserve((len+2)/3*4);

    int mode=0, left=0;
    const unsigned char *pchEnd = pch+len;

    while (pch<pchEnd)
    {
        int enc = *(pch++);
        switch (mode)
        {
            case 0: // we have no bits
                strRet += pbase64[enc >> 2];
                left = (enc & 3) << 4;
                mode = 1;
                break;

            case 1: // we have two bits
                strRet += pbase64[left | (enc >> 4)];
                left = (enc & 15) << 2;
                mode = 2;
                break;

            case 2: // we have four bits
                strRet += pbase64[left | (enc >> 6)];
                strRet += pbase64[enc & 63];
                mode = 0;
                break;
        }
    }

    if (mode)
    {
        strRet += pbase64[left];
        strRet += '=';
        if (mode == 1)
            strRet += '=';
    }

    return strRet;
}

string EncodeBase64(const string& str)
{
    return EncodeBase64(reinterpret_cast<const unsigned char*>(str.c_str()), str.size());
}

vector<unsigned char> DecodeBase64(const char* p, bool* pfInvalid)
{
    static const int decode64_table[256] =
    {
        -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
        -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
        -1, -1, -1, 62, -1, -1, -1, 63, 52, 53, 54, 55, 56, 57, 58, 59, 60, 61, -1, -1,
        -1, -1, -1, -1, -1,  0,  1,  2,  3,  4,  5,  6,  7,  8,  9, 10, 11, 12, 13, 14,
        15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, -1, -1, -1, -1, -1, -1, 26, 27, 28,
        29, 30, 31, 32, 33, 34, 35, 36, 37, 38, 39, 40, 41, 42, 43, 44, 45, 46, 47, 48,
        49, 50, 51, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
        -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
        -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
        -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
        -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
        -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
        -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1
    };

    if (pfInvalid)
        *pfInvalid = false;

    vector<unsigned char> vchRet;
    vchRet.reserve(strlen(p)*3/4);

    int mode = 0;
    int left = 0;

    while (1)
    {
         int dec = decode64_table[(unsigned char)*p];
         if (dec == -1) break;
         p++;
         switch (mode)
         {
             case 0: // we have no bits and get 6
                 left = dec;
                 mode = 1;
                 break;

              case 1: // we have 6 bits and keep 4
                  vchRet.push_back((left<<2) | (dec>>4));
                  left = dec & 15;
                  mode = 2;
                  break;

             case 2: // we have 4 bits and get 6, we keep 2
                 vchRet.push_back((left<<4) | (dec>>2));
                 left = dec & 3;
                 mode = 3;
                 break;

             case 3: // we have 2 bits and get 6
                 vchRet.push_back((left<<6) | dec);
                 mode = 0;
                 break;
         }
    }

    if (pfInvalid)
        switch (mode)
        {
            case 0: // 4n base64 characters processed: ok
                break;

            case 1: // 4n+1 base64 character processed: impossible
                *pfInvalid = true;
                break;

            case 2: // 4n+2 base64 characters processed: require '=='
                if (left || p[0] != '=' || p[1] != '=' || decode64_table[(unsigned char)p[2]] != -1)
                    *pfInvalid = true;
                break;

            case 3: // 4n+3 base64 characters processed: require '='
                if (left || p[0] != '=' || decode64_table[(unsigned char)p[1]] != -1)
                    *pfInvalid = true;
                break;
        }

    return vchRet;
}

string DecodeBase64(const string& str)
{
    vector<unsigned char> vchRet = DecodeBase64(str.c_str());
    return string(reinterpret_cast<const char*>(vchRet.data()), vchRet.size());
}

string EncodeBase32(const unsigned char* pch, size_t len)
{
    static const char *pbase32 = "abcdefghijklmnopqrstuvwxyz234567";

    string strRet="";
    strRet.reserve((len+4)/5*8);

    int mode=0, left=0;
    const unsigned char *pchEnd = pch+len;

    while (pch<pchEnd)
    {
        int enc = *(pch++);
        switch (mode)
        {
            case 0: // we have no bits
                strRet += pbase32[enc >> 3];
                left = (enc & 7) << 2;
                mode = 1;
                break;

            case 1: // we have three bits
                strRet += pbase32[left | (enc >> 6)];
                strRet += pbase32[(enc >> 1) & 31];
                left = (enc & 1) << 4;
                mode = 2;
                break;

            case 2: // we have one bit
                strRet += pbase32[left | (enc >> 4)];
                left = (enc & 15) << 1;
                mode = 3;
                break;

            case 3: // we have four bits
                strRet += pbase32[left | (enc >> 7)];
                strRet += pbase32[(enc >> 2) & 31];
                left = (enc & 3) << 3;
                mode = 4;
                break;

            case 4: // we have two bits
                strRet += pbase32[left | (enc >> 5)];
                strRet += pbase32[enc & 31];
                mode = 0;
        }
    }

    static const int nPadding[5] = {0, 6, 4, 3, 1};
    if (mode)
    {
        strRet += pbase32[left];
        for (int n=0; n<nPadding[mode]; n++)
             strRet += '=';
    }

    return strRet;
}

string EncodeBase32(const string& str)
{
    return EncodeBase32(reinterpret_cast<const unsigned char*>(str.c_str()), str.size());
}

vector<unsigned char> DecodeBase32(const char* p, bool* pfInvalid)
{
    static const int decode32_table[256] =
    {
        -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
        -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
        -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, 26, 27, 28, 29, 30, 31, -1, -1, -1, -1,
        -1, -1, -1, -1, -1,  0,  1,  2,  3,  4,  5,  6,  7,  8,  9, 10, 11, 12, 13, 14,
        15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, -1, -1, -1, -1, -1, -1,  0,  1,  2,
         3,  4,  5,  6,  7,  8,  9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22,
        23, 24, 25, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
        -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
        -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
        -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
        -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
        -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
        -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1
    };

    if (pfInvalid)
        *pfInvalid = false;

    vector<unsigned char> vchRet;
    vchRet.reserve((strlen(p))*5/8);

    int mode = 0;
    int left = 0;

    while (1)
    {
         int dec = decode32_table[(unsigned char)*p];
         if (dec == -1) break;
         p++;
         switch (mode)
         {
             case 0: // we have no bits and get 5
                 left = dec;
                 mode = 1;
                 break;

              case 1: // we have 5 bits and keep 2
                  vchRet.push_back((left<<3) | (dec>>2));
                  left = dec & 3;
                  mode = 2;
                  break;

             case 2: // we have 2 bits and keep 7
                 left = left << 5 | dec;
                 mode = 3;
                 break;

             case 3: // we have 7 bits and keep 4
                 vchRet.push_back((left<<1) | (dec>>4));
                 left = dec & 15;
                 mode = 4;
                 break;

             case 4: // we have 4 bits, and keep 1
                 vchRet.push_back((left<<4) | (dec>>1));
                 left = dec & 1;
                 mode = 5;
                 break;

             case 5: // we have 1 bit, and keep 6
                 left = left << 5 | dec;
                 mode = 6;
                 break;

             case 6: // we have 6 bits, and keep 3
                 vchRet.push_back((left<<2) | (dec>>3));
                 left = dec & 7;
                 mode = 7;
                 break;

             case 7: // we have 3 bits, and keep 0
                 vchRet.push_back((left<<5) | dec);
                 mode = 0;
                 break;
         }
    }

    if (pfInvalid)
        switch (mode)
        {
            case 0: // 8n base32 characters processed: ok
                break;

            case 1: // 8n+1 base32 characters processed: impossible
            case 3: //   +3
            case 6: //   +6
                *pfInvalid = true;
                break;

            case 2: // 8n+2 base32 characters processed: require '======'
                if (left || p[0] != '=' || p[1] != '=' || p[2] != '=' || p[3] != '=' || p[4] != '=' || p[5] != '=' || decode32_table[(unsigned char)p[6]] != -1)
                    *pfInvalid = true;
                break;

            case 4: // 8n+4 base32 characters processed: require '===='
                if (left || p[0] != '=' || p[1] != '=' || p[2] != '=' || p[3] != '=' || decode32_table[(unsigned char)p[4]] != -1)
                    *pfInvalid = true;
                break;

            case 5: // 8n+5 base32 characters processed: require '==='
                if (left || p[0] != '=' || p[1] != '=' || p[2] != '=' || decode32_table[(unsigned char)p[3]] != -1)
                    *pfInvalid = true;
                break;

            case 7: // 8n+7 base32 characters processed: require '='
                if (left || p[0] != '=' || decode32_table[(unsigned char)p[1]] != -1)
                    *pfInvalid = true;
                break;
        }

    return vchRet;
}

string DecodeBase32(const string& str)
{
    vector<unsigned char> vchRet = DecodeBase32(str.c_str());
    return string(reinterpret_cast<const char*>(vchRet.data()), vchRet.size());
}


bool WildcardMatch(const char* psz, const char* mask)
{
    while(true)
    {
        switch (*mask)
        {
        case '\0':
            return (*psz == '\0');
        case '*':
            return WildcardMatch(psz, mask+1) || (*psz && WildcardMatch(psz+1, mask));
        case '?':
            if (*psz == '\0')
                return false;
            break;
        default:
            if (*psz != *mask)
                return false;
            break;
        }
        psz++;
        mask++;
    }
}

bool WildcardMatch(const string& str, const string& mask)
{
    return WildcardMatch(str.c_str(), mask.c_str());
}








static std::string FormatException(std::exception* pex, const char* pszThread)
{
#ifdef WIN32
    char pszModule[MAX_PATH] = "";
    GetModuleFileNameA(nullptr, pszModule, sizeof(pszModule));
#else
    const char* pszModule = "corgicoin";
#endif
    if (pex)
        return strprintf(
            "EXCEPTION: %s       \n%s       \n%s in %s       \n", typeid(*pex).name(), pex->what(), pszModule, pszThread);
    else
        return strprintf(
            "UNKNOWN EXCEPTION       \n%s in %s       \n", pszModule, pszThread);
}

void LogException(std::exception* pex, const char* pszThread)
{
    std::string message = FormatException(pex, pszThread);
    LogPrintf("\n%s", message.c_str());
}

void PrintException(std::exception* pex, const char* pszThread)
{
    std::string message = FormatException(pex, pszThread);
    LogPrintf("\n\n************************\n%s\n", message.c_str());
    fprintf(stderr, "\n\n************************\n%s\n", message.c_str());
    strMiscWarning = message;
    throw;
}

void PrintExceptionContinue(std::exception* pex, const char* pszThread)
{
    std::string message = FormatException(pex, pszThread);
    LogPrintf("\n\n************************\n%s\n", message.c_str());
    fprintf(stderr, "\n\n************************\n%s\n", message.c_str());
    strMiscWarning = message;
}

std::filesystem::path GetDefaultDataDir()
{
    namespace fs = std::filesystem;
    // Windows < Vista: C:\Documents and Settings\Username\Application Data\CorgiCoin
    // Windows >= Vista: C:\Users\Username\AppData\Roaming\CorgiCoin
    // Mac: ~/Library/Application Support/CorgiCoin
    // Unix: ~/.corgicoin
#ifdef WIN32
    // Windows
    return GetSpecialFolderPath(CSIDL_APPDATA) / "CorgiCoin";
#else
    fs::path pathRet;
    char* pszHome = getenv("HOME");
    if (pszHome == nullptr || strlen(pszHome) == 0)
        pathRet = fs::path("/");
    else
        pathRet = fs::path(pszHome);
#ifdef MAC_OSX
    // Mac
    pathRet /= "Library/Application Support";
    fs::create_directory(pathRet);
    return pathRet / "CorgiCoin";
#else
    // Unix
    return pathRet / ".corgicoin";
#endif
#endif
}

const std::filesystem::path &GetDataDir(bool fNetSpecific)
{
    namespace fs = std::filesystem;

    static fs::path pathCached[2];
    static CCriticalSection csPathCached;
    static bool cachedPath[2] = {false, false};

    fs::path &path = pathCached[fNetSpecific];

    // This can be called during exceptions by printf, so we cache the
    // value so we don't have to do memory allocations after that.
    if (cachedPath[fNetSpecific])
        return path;

    LOCK(csPathCached);

    if (mapArgs.count("-datadir")) {
        path = fs::absolute(mapArgs["-datadir"]);
        if (!fs::is_directory(path)) {
            path = "";
            return path;
        }
    } else {
        path = GetDefaultDataDir();
    }
    if (fNetSpecific && GetBoolArg("-regtest", false))
        path /= "regtest";
    else if (fNetSpecific && GetBoolArg("-testnet", false))
        path /= "testnet3";

    // A directory made here is the owner's alone. The umask is set later (in AppInit2), and until then the default one made
    // the data directory readable by everybody on the machine (0755 under a umask of 022); what is in it was private already.
    std::error_code ecDir;
    if (fs::create_directory(path))
    {
#ifndef WIN32
        fs::permissions(path, fs::perms::owner_all, ecDir);
#endif
    }

    cachedPath[fNetSpecific]=true;
    return path;
}

std::filesystem::path GetConfigFile()
{
    std::filesystem::path pathConfigFile(GetArg("-conf", "corgicoin.conf"));
    if (!pathConfigFile.is_absolute()) pathConfigFile = GetDataDir(false) / pathConfigFile;
    return pathConfigFile;
}

void ReadConfigFile(map<string, string>& mapSettingsRet,
                    map<string, vector<string> >& mapMultiSettingsRet)
{
    std::ifstream streamConfig(GetConfigFile().string());
    if (!streamConfig.good())
        return; // No CorgiCoin.conf file is OK

    set<string> setOptions;
    setOptions.insert("*");

    for (auto it = boost::program_options::detail::config_file_iterator(streamConfig, setOptions), end = boost::program_options::detail::config_file_iterator(); it != end; ++it)
    {
        // Don't overwrite existing settings so command line settings override corgicoin.conf
        string strKey = string("-") + it->string_key;
        if (mapSettingsRet.count(strKey) == 0)
        {
            mapSettingsRet[strKey] = it->value[0];
            // interpret nofoo=1 as foo=0 (and nofoo=0 as foo=1) as long as foo not set)
            InterpretNegativeSetting(strKey, mapSettingsRet);
        }
        mapMultiSettingsRet[strKey].push_back(it->value[0]);
    }
}

std::filesystem::path GetPidFile()
{
    std::filesystem::path pathPidFile(GetArg("-pid", "corgicoind.pid"));
    if (!pathPidFile.is_absolute()) pathPidFile = GetDataDir() / pathPidFile;
    return pathPidFile;
}

void CreatePidFile(const std::filesystem::path &path, pid_t pid)
{
    FILE* file = fopen(path.string().c_str(), "w");
    if (file)
    {
        fprintf(file, "%d\n", pid);
        fclose(file);
    }
}

#ifndef WIN32
#include <fcntl.h>
#include <unistd.h>
#endif

bool RenameOver(std::filesystem::path src, std::filesystem::path dest)
{
#ifdef WIN32
    return MoveFileExA(src.string().c_str(), dest.string().c_str(),
                      MOVEFILE_REPLACE_EXISTING);
#else
    if (std::rename(src.string().c_str(), dest.string().c_str()) != 0)
        return false;
    // the new name is in the directory, which has to reach the disk too
    const std::filesystem::path dir = dest.has_parent_path() ? dest.parent_path() : std::filesystem::path(".");
    int fd = open(dir.string().c_str(), O_RDONLY);
    if (fd >= 0)
    {
        fsync(fd);
        close(fd);
    }
    return true;
#endif /* WIN32 */
}

bool FileCommit(FILE *fileout)
{
    bool fOk = fflush(fileout) == 0;    // harmless if redundantly called
#ifdef WIN32
    fOk = _commit(_fileno(fileout)) == 0 && fOk;
#elif defined(__APPLE__)
    // on macOS fsync leaves the data in the drive's cache
    fOk = (fcntl(fileno(fileout), F_FULLFSYNC, 0) == 0 || fsync(fileno(fileout)) == 0) && fOk;
#else
    fOk = fsync(fileno(fileout)) == 0 && fOk;
#endif
    return fOk && !ferror(fileout);
}

int GetFilesize(FILE* file)
{
    int nSavePos = ftell(file);
    int nFilesize = -1;
    if (fseek(file, 0, SEEK_END) == 0)
        nFilesize = ftell(file);
    fseek(file, nSavePos, SEEK_SET);
    return nFilesize;
}

void ShrinkDebugFile(uint64_t nMaxBytes)
{
    // Scroll debug.log if it's getting too big. The size comes from the file system: GetFilesize is an int, so a log
    // over 2 GB looked like a negative size and was never shrunk.
    std::filesystem::path pathLog = GetDataDir() / "debug.log";
    std::error_code ecSize;
    const uintmax_t nSize = std::filesystem::file_size(pathLog, ecSize);
    // opened only when it is to be shrunk: a small log used to be left open for the life of the node, and Windows does not
    // let a file that is open like that be renamed (-debuglogmaxkb, or an operator moving it aside)
    FILE* file = ecSize || nSize <= nMaxBytes ? nullptr : fopen(pathLog.string().c_str(), "r");
    if (file)
    {
        // Restart the file with some of the end
        char pch[200000];
        fseek(file, -sizeof(pch), SEEK_END);
        int nBytes = fread(pch, 1, sizeof(pch), file);
        fclose(file);

        file = fopen(pathLog.string().c_str(), "w");
        if (file)
        {
            fwrite(pch, 1, nBytes, file);
            fclose(file);
        }
    }
}








//
// "Never go to sea with two chronometers; take one or three."
// Our three time sources are:
//  - System clock
//  - Median of other nodes clocks
//  - The user (asking the user to fix the system clock if the first two disagree)
//
static int64 nMockTime = 0;  // For unit testing

int64 GetTime()
{
    if (nMockTime) return nMockTime;

    return time(nullptr);
}

void SetMockTime(int64 nMockTimeIn)
{
    nMockTime = nMockTimeIn;
}

static int64 nTimeOffset = 0;

int64 GetTimeOffset()
{
    return nTimeOffset;
}

int64 GetAdjustedTime()
{
    return GetTime() + nTimeOffset;
}

void AddTimeData(const CNetAddr& ip, int64 nTime)
{
    // The time is a number a peer chose, as an int64. At the extremes the difference below overflows (signed overflow), and
    // abs64() of the lowest value is negative, which passed the check on the median against MAX_TIME_OFFSET: with enough such
    // samples the offset was taken to be that median. Nothing outside a few thousand years either side means anything here.
    nTime = std::max<int64>(0, std::min<int64>(nTime, int64(1) << 40));
    int64 nOffsetSample = nTime - GetTime();

    // Ignore duplicates
    static set<CNetAddr> setKnown;
    if (!setKnown.insert(ip).second)
        return;

    // Add data
    vTimeOffsets.input(nOffsetSample);
    LogPrintf("Added time data, samples %d, offset %+" PRI64d " (%+" PRI64d " minutes)\n", vTimeOffsets.size(), nOffsetSample, nOffsetSample/60);
    // Recomputed on every sample once there are five: the filter holds 200, and the odd-size condition this had
    // meant that once it was full (an even size, for ever) the offset never changed again until a restart
    if (vTimeOffsets.size() >= 5)
    {
        int64 nMedian = vTimeOffsets.median();
        std::vector<int64> vSorted = vTimeOffsets.sorted();
        // Only let other nodes change our time by so much. Blocks more than 5 minutes ahead of our clock are refused
        // (LWMA_FUTURE_TIME_LIMIT), so peers must not be able to move the clock by more than half of that: an offset of
        // -34 minutes, which this used to allow, made every honest block look 34 minutes too far ahead and refused it
        if (abs64(nMedian) <= MAX_TIME_OFFSET)
        {
            nTimeOffset = nMedian;
        }
        else
        {
            nTimeOffset = 0;

            static bool fDone;
            if (!fDone)
            {
                // If nobody has a time different than ours but within 5 minutes of ours, give a warning
                bool fMatch = false;
                for (int64 nOffset : vSorted)
                    if (nOffset != 0 && abs64(nOffset) < 5 * 60)
                        fMatch = true;

                if (!fMatch)
                {
                    fDone = true;
                    string strMessage = _("Warning: Please check that your computer's date and time are correct.  If your clock is wrong CorgiCoin will not work properly.");
                    strMiscWarning = strMessage;
                    LogPrintf("*** %s\n", strMessage.c_str());
                    uiInterface.ThreadSafeMessageBox(strMessage+" ", string("CorgiCoin"), CClientUIInterface::OK | CClientUIInterface::ICON_EXCLAMATION);
                }
            }
        }
        if (fDebug) {
            for (int64 n : vSorted)
                LogDebug("%+" PRI64d "  ", n);
            LogDebug("|  ");
        }
        LogPrintf("nTimeOffset = %+" PRI64d "  (%+" PRI64d " minutes)\n", nTimeOffset, nTimeOffset/60);
    }
}


static const long hextable[] = 
{
	-1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
	-1, -1, -1, -1, -1, -1, -1, -1, -1, -1,		// 10-19
	-1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
	-1, -1, -1, -1, -1, -1, -1, -1, -1, -1,		// 30-39
	-1, -1, -1, -1, -1, -1, -1, -1,  0,  1,
	 2,  3,  4,  5,  6,  7,  8,  9, -1, -1,		// 50-59
	-1, -1, -1, -1, -1, 10, 11, 12, 13, 14,
	15, -1, -1, -1, -1, -1, -1, -1, -1, -1,		// 70-79
	-1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
	-1, -1, -1, -1, -1, -1, -1, 10, 11, 12,		// 90-99
	13, 14, 15, -1, -1, -1, -1, -1, -1, -1,
	-1, -1, -1, -1, -1, -1, -1, -1, -1, -1,		// 110-109
	-1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
	-1, -1, -1, -1, -1, -1, -1, -1, -1, -1,		// 130-139
	-1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
	-1, -1, -1, -1, -1, -1, -1, -1, -1, -1,		// 150-159
	-1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
	-1, -1, -1, -1, -1, -1, -1, -1, -1, -1,		// 170-179
	-1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
	-1, -1, -1, -1, -1, -1, -1, -1, -1, -1,		// 190-199
	-1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
	-1, -1, -1, -1, -1, -1, -1, -1, -1, -1,		// 210-219
	-1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
	-1, -1, -1, -1, -1, -1, -1, -1, -1, -1,		// 230-239
	-1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
	-1, -1, -1, -1, -1, -1
};


long hex2long(const char* hexString)
{
	long ret = 0; 

	while (*hexString && ret >= 0) 
	{
		ret = (ret << 4) | hextable[static_cast<unsigned char>(*hexString++)];
	}

	return ret; 
}



string FormatVersion(int nVersion)
{
    if (nVersion%100 == 0)
        return strprintf("%d.%d.%d", nVersion/1000000, (nVersion/10000)%100, (nVersion/100)%100);
    else
        return strprintf("%d.%d.%d.%d", nVersion/1000000, (nVersion/10000)%100, (nVersion/100)%100, nVersion%100);
}

string FormatFullVersion()
{
    return CLIENT_BUILD;
}

// Format the subversion field according to BIP 14 spec (https://en.bitcoin.it/wiki/BIP_0014)
std::string FormatSubVersion(const std::string& name, int nClientVersion, const std::vector<std::string>& comments)
{
    std::ostringstream ss;
    ss << "/";
    ss << name << ":" << FormatVersion(nClientVersion);
    if (!comments.empty())
    {
        ss << "(";
        for (size_t i = 0; i < comments.size(); i++)
            ss << (i ? "; " : "") << comments[i];
        ss << ")";
    }
    ss << "/";
    return ss.str();
}

#ifdef WIN32
std::filesystem::path GetSpecialFolderPath(int nFolder, bool fCreate)
{
    namespace fs = std::filesystem;

    char pszPath[MAX_PATH] = "";

    if(SHGetSpecialFolderPathA(nullptr, pszPath, nFolder, fCreate))
    {
        return fs::path(pszPath);
    }

    LogPrintf("SHGetSpecialFolderPathA() failed, could not obtain requested path.\n");
    return fs::path("");
}
#endif

void runCommand(std::string strCommand)
{
    int nErr = ::system(strCommand.c_str());
    if (nErr)
        LogPrintf("runCommand error: system(%s) returned %d\n", strCommand.c_str(), nErr);
}

void RenameThread(const char* name)
{
#if defined(PR_SET_NAME)
    // Only the first 15 characters are used (16 - NUL terminator)
    ::prctl(PR_SET_NAME, name, 0, 0, 0);
#elif 0 && (defined(__FreeBSD__) || defined(__OpenBSD__))
    // TODO: This is currently disabled because it needs to be verified to work
    //       on FreeBSD or OpenBSD first. When verified the '0 &&' part can be
    //       removed.
    pthread_set_name_np(pthread_self(), name);
#elif defined(MAC_OSX)
    pthread_setname_np(name);
#else
    // Prevent warnings for unused parameters...
    (void)name;
#endif
}

// -blocknotify and -walletnotify commands run on a few worker threads fed by a queue. A rescan or a burst of wallet
// transactions used to start one thread and one process for each command at once, without a limit.
namespace {
class NotifyQueue
{
    std::mutex mtx;
    std::condition_variable cv;
    std::deque<std::string> q;
    int nWorkers = 0;
    int nIdle = 0;
    bool fDropLogged = false;
    static const int MAX_WORKERS = 8;
    static const size_t MAX_QUEUED = 10000;

    void Worker()
    {
        for (;;)
        {
            std::string cmd;
            {
                std::unique_lock<std::mutex> lock(mtx);
                nIdle++;
                cv.wait(lock, [this] { return !q.empty(); });
                nIdle--;
                cmd = std::move(q.front());
                q.pop_front();
            }
            runCommand(cmd);
        }
    }

public:
    bool Push(const std::string& cmd)
    {
        std::lock_guard<std::mutex> lock(mtx);
        if (q.size() >= MAX_QUEUED)
        {
            if (!fDropLogged)
                LogPrintf("notify commands: %u are waiting to run, dropping new ones until they catch up\n", (unsigned)q.size());
            fDropLogged = true;
            return false;
        }
        fDropLogged = false;
        q.push_back(cmd);
        if (nIdle == 0 && nWorkers < MAX_WORKERS)
        {
            try
            {
                std::thread(&NotifyQueue::Worker, this).detach();
                nWorkers++;
            }
            catch (const std::system_error& e)
            {
                LogPrintf("notify commands: could not start a worker thread: %s\n", e.what());
                if (nWorkers == 0)
                {
                    q.pop_back();
                    return false;
                }
            }
        }
        cv.notify_one();
        return true;
    }
};
}

bool QueueNotifyCommand(const std::string& strCommand)
{
    static NotifyQueue* pQueue = new NotifyQueue;       // never destroyed: its workers run until the process ends
    return pQueue->Push(strCommand);
}
