// Copyright (c) 2011-2012 The Bitcoin developers
// Copyright (c) 2011-2012 Litecoin Developers
// Copyright (c) 2013 Dogecoin Developers
// Copyright (c) 2014-2026 Corgicoin Developers
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include "sync.h"
#include "util.h"
#include "logging.h"

#include <memory>

#ifdef DEBUG_LOCKCONTENTION
void PrintLockContention(const char* pszName, const char* pszFile, int nLine)
{
    LogPrintf("LOCKCONTENTION: %s\n", pszName);
    LogPrintf("Locker: %s:%d\n", pszFile, nLine);
}
#endif /* DEBUG_LOCKCONTENTION */

#ifdef DEBUG_LOCKORDER
//
// Early deadlock detection.
// Problem being solved:
//    Thread 1 locks  A, then B, then C
//    Thread 2 locks  D, then C, then A
//     --> may result in deadlock between the two threads, depending on when they run.
// Solution implemented here:
// Keep track of pairs of locks: (A before B), (A before C), etc.
// Complain if any thread tries to lock in a different order.
//

struct CLockLocation
{
    CLockLocation(const char* pszName, const char* pszFile, int nLine)
    {
        mutexName = pszName;
        sourceFile = pszFile;
        sourceLine = nLine;
    }

    std::string ToString() const
    {
        return mutexName+"  "+sourceFile+":"+itostr(sourceLine);
    }

private:
    std::string mutexName;
    std::string sourceFile;
    int sourceLine;
};

using LockStack = std::vector< std::pair<void*, CLockLocation> >;

static std::mutex dd_mutex;
// One order seen between two locks: where first, and which other locks were held every time it was seen. Two opposite orders
// cannot deadlock if a third lock is held in both ("the gate"): only one thread at a time can be in either of them.
struct CLockOrder
{
    LockStack stack;
    std::set<void*> gates;
};
static std::map<std::pair<void*, void*>, CLockOrder> lockorders;
static std::set<std::pair<void*, void*> > reported;
static thread_local std::unique_ptr<LockStack> lockstack;


static void potential_deadlock_detected(const std::pair<void*, void*>& mismatch, const LockStack& s1, const LockStack& s2)
{
    LogPrintf("POTENTIAL DEADLOCK DETECTED\n");
    fprintf(stderr, "POTENTIAL DEADLOCK DETECTED (the lock orders are in debug.log)\n");     // where a test run looks
    LogPrintf("Previous lock order was:\n");
    for (const std::pair<void*, CLockLocation>& i : s2)
    {
        if (i.first == mismatch.first) LogPrintf(" (1)");
        if (i.first == mismatch.second) LogPrintf(" (2)");
        LogPrintf(" %s\n", i.second.ToString().c_str());
    }
    LogPrintf("Current lock order is:\n");
    for (const std::pair<void*, CLockLocation>& i : s1)
    {
        if (i.first == mismatch.first) LogPrintf(" (1)");
        if (i.first == mismatch.second) LogPrintf(" (2)");
        LogPrintf(" %s\n", i.second.ToString().c_str());
    }
}

static void push_lock(void* c, const CLockLocation& locklocation, bool fTry)
{
    // Nothing here may log while it holds dd_mutex, or for every lock at all: logging takes locks of its own, which come
    // back in here (a node built with these checks and run with -debug stopped dead before its first line).
    if (lockstack == nullptr)
        lockstack = std::make_unique<LockStack>();

    std::vector<std::pair<LockStack, LockStack> > vFound;
    std::vector<std::pair<void*, void*> > vMismatch;
    {
        std::lock_guard<std::mutex> lock(dd_mutex);

        (*lockstack).emplace_back(c, locklocation);

        for (const std::pair<void*, CLockLocation>& i : (*lockstack)) {
            if (fTry || i.first == c) break;

            std::set<void*> gates;
            for (const std::pair<void*, CLockLocation>& j : (*lockstack))
                if (j.first != i.first && j.first != c)
                    gates.insert(j.first);

            const auto p1 = std::make_pair(i.first, c);
            auto it1 = lockorders.find(p1);
            if (it1 == lockorders.end())
                it1 = lockorders.emplace(p1, CLockOrder{*lockstack, gates}).first;
            else
            {
                std::set<void*> both;
                for (void* g : it1->second.gates)
                    if (gates.count(g))
                        both.insert(g);
                if (both.size() == it1->second.gates.size())
                    continue;                               // nothing new about this order
                it1->second = CLockOrder{*lockstack, both};  // seen with fewer gates: look again
            }

            const auto it2 = lockorders.find(std::make_pair(c, i.first));
            if (it2 == lockorders.end() || reported.count(p1) || reported.count(it2->first))
                continue;
            bool fGated = false;
            for (void* g : it1->second.gates)
                fGated = fGated || it2->second.gates.count(g);
            if (!fGated)
            {
                reported.insert(p1);
                vMismatch.push_back(p1);
                vFound.emplace_back(it1->second.stack, it2->second.stack);
            }
        }
    }
    static thread_local bool fReporting = false;
    if (!fReporting && !vFound.empty())
    {
        fReporting = true;
        for (size_t n = 0; n < vFound.size(); n++)
            potential_deadlock_detected(vMismatch[n], vFound[n].first, vFound[n].second);
        fReporting = false;
    }
}

static void pop_lock()
{
    std::lock_guard<std::mutex> lock(dd_mutex);
    (*lockstack).pop_back();
}

void EnterCritical(const char* pszName, const char* pszFile, int nLine, void* cs, bool fTry)
{
    push_lock(cs, CLockLocation(pszName, pszFile, nLine), fTry);
}

void LeaveCritical()
{
    pop_lock();
}

#endif /* DEBUG_LOCKORDER */
