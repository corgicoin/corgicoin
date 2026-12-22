//
// A pool transaction that spends a coin a block's transaction spends otherwise is removed with what is built on it (CTxMemPool::RemoveConflicts).
//
#include <boost/test/unit_test.hpp>

#include "main.h"
#include "script.h"

namespace {

CScript PayToNobody(unsigned char n)
{
    std::vector<unsigned char> vch(20, n);
    return CScript() << OP_DUP << OP_HASH160 << vch << OP_EQUALVERIFY << OP_CHECKSIG;
}

CTransaction Spend(const std::vector<COutPoint>& prevs, unsigned char nTag)
{
    CTransaction tx;
    for (const COutPoint& prev : prevs)
        tx.vin.push_back(CTxIn(prev, CScript(), 0xffffffff));
    tx.vout.push_back(CTxOut(1 * COIN, PayToNobody(nTag)));
    return tx;
}

CTransaction Spend(const COutPoint& prev, unsigned char nTag)
{
    return Spend(std::vector<COutPoint>(1, prev), nTag);
}

void Put(const CTransaction& txIn)
{
    CTransaction tx = txIn;
    LOCK(mempool.cs);
    const uint256 hash = tx.GetHash();
    mempool.addUnchecked(hash, tx);
    CTxMemPool::PoolEntry entry = { 1000, ::GetSerializeSize(tx, SER_NETWORK, PROTOCOL_VERSION), GetTime(), true, 0 };
    mempool.SetEntry(hash, entry);
}

void Clear()
{
    mempool.Clear();
}

bool In(const CTransaction& tx)
{
    return mempool.exists(tx.GetHash());
}

}

BOOST_AUTO_TEST_SUITE(pool_conflict_tests)

BOOST_AUTO_TEST_CASE(a_conflict_goes_with_its_children_and_nothing_else)
{
    Clear();
    const COutPoint coinA(uint256(1001), 0), coinB(uint256(1002), 0), coinZ(uint256(1003), 0);
    CTransaction t1 = Spend(coinA, 1);                 // spends A
    CTransaction c1 = Spend(COutPoint(t1.GetHash(), 0), 2);          // built on t1
    CTransaction g1 = Spend(COutPoint(c1.GetHash(), 0), 3);          // built on c1
    CTransaction t2 = Spend(coinB, 4);                 // spends B
    CTransaction z = Spend(coinZ, 5);                  // unrelated
    for (const CTransaction* t : {&t1, &c1, &g1, &t2, &z})
        Put(*t);

    CTransaction mined = Spend(std::vector<COutPoint>{coinA, coinB}, 9);        // a block's transaction: spends A and B
    mempool.RemoveConflicts(mined);
    BOOST_CHECK(!In(t1) && !In(c1) && !In(g1));        // t1 and everything built on it
    BOOST_CHECK(!In(t2));                              // the second conflict too
    BOOST_CHECK(In(z));                                // not touched
    BOOST_CHECK_EQUAL(mempool.mapTx.size(), 1u);
    BOOST_CHECK(mempool.mapNextTx.count(coinZ) == 1 && mempool.mapNextTx.count(coinA) == 0 && mempool.mapNextTx.count(COutPoint(t1.GetHash(), 0)) == 0);
    Clear();
}

BOOST_AUTO_TEST_CASE(the_same_transaction_is_not_a_conflict)
{
    Clear();
    const COutPoint coinA(uint256(2001), 0);
    CTransaction t1 = Spend(coinA, 1);
    CTransaction c1 = Spend(COutPoint(t1.GetHash(), 0), 2);
    Put(t1);
    Put(c1);
    mempool.RemoveConflicts(t1);                       // the block carries t1 itself: remove() takes it, and its child stays (it can still be mined)
    BOOST_CHECK(In(t1) && In(c1));
    mempool.remove(t1);
    BOOST_CHECK(!In(t1));
    BOOST_CHECK(In(c1));
    Clear();
}

BOOST_AUTO_TEST_CASE(no_conflict_no_change)
{
    Clear();
    CTransaction a = Spend(COutPoint(uint256(3001), 0), 1), b = Spend(COutPoint(uint256(3002), 1), 2);
    Put(a);
    Put(b);
    CTransaction other = Spend(COutPoint(uint256(3003), 0), 3);
    mempool.RemoveConflicts(other);
    BOOST_CHECK(In(a) && In(b));
    BOOST_CHECK_EQUAL(mempool.mapTx.size(), 2u);
    Clear();
}

// What setEvictable has to hold, worked out from scratch
static std::set<uint256> Removable()
{
    std::set<uint256> v;
    for (const auto& item : mempool.mapEntry)
    {
        const uint256& hash = item.first;
        bool fHasChild = false;
        for (unsigned int n = 0; n < mempool.mapTx[hash].vout.size(); n++)
            fHasChild |= mempool.mapNextTx.count(COutPoint(hash, n)) != 0;
        if (item.second.fFeeKnown && !fHasChild)
            v.insert(hash);
    }
    return v;
}

static std::set<uint256> Kept()
{
    std::set<uint256> v;
    for (const auto& item : mempool.setEvictable)
        v.insert(item.second);
    return v;
}

// A parent is removable again when its last child goes, and not while it has one, whichever of the two arrived first
BOOST_AUTO_TEST_CASE(the_removable_set_follows_the_pool)
{
    Clear();
    CTransaction parent = Spend(COutPoint(uint256(4001), 0), 1);
    CTransaction child = Spend(COutPoint(parent.GetHash(), 0), 2);
    CTransaction grandchild = Spend(COutPoint(child.GetHash(), 0), 3);
    LOCK(mempool.cs);
    Put(parent);
    BOOST_CHECK(Kept() == Removable() && Kept().count(parent.GetHash()));
    Put(child);
    Put(grandchild);
    BOOST_CHECK(Kept() == Removable() && Kept().size() == 1);
    mempool.RemoveRecursive(child.GetHash());
    BOOST_CHECK(Kept() == Removable() && Kept().count(parent.GetHash()));
    Clear();
    Put(grandchild);                                   // after a reorganisation a child can be in the pool before its parent is put back
    Put(child);
    Put(parent);
    BOOST_CHECK(Kept() == Removable() && Kept().size() == 1 && Kept().count(grandchild.GetHash()));
    mempool.remove(parent);                            // mined: what is built on it stays
    BOOST_CHECK(Kept() == Removable() && Kept().size() == 1);
    Clear();
    BOOST_CHECK(mempool.setEvictable.empty());
}

// Trim() takes the lowest entry of setEvictable until the pool fits. If a hash were left in the set that the pool no longer holds,
// removing it would change nothing and the loop would take it again, under cs_main, for ever.
BOOST_AUTO_TEST_CASE(trim_does_not_loop_on_an_entry_the_pool_does_not_hold)
{
    Clear();
    mapArgs["-maxmempoolkb"] = "1";                    // 1000 bytes
    std::vector<CTransaction> vtx;
    for (unsigned int i = 0; i < 20; i++)              // 20 unrelated transactions: well over 1000 bytes
    {
        vtx.push_back(Spend(COutPoint(uint256(5000 + i), 0), (unsigned char)(10 + i)));
        Put(vtx.back());
    }
    {
        LOCK(mempool.cs);
        mempool.setEvictable.insert(std::make_pair(-1.0, uint256(9999)));     // sorts first; the pool does not hold it
        BOOST_CHECK(mempool.Trim() > 0);
        BOOST_CHECK(Kept() == Removable());
        BOOST_CHECK(!mempool.setEvictable.count(std::make_pair(-1.0, uint256(9999))));
    }
    mapArgs.erase("-maxmempoolkb");
    Clear();
}

BOOST_AUTO_TEST_SUITE_END()
