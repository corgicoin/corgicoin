//
// Unit tests for block-chain checkpoints
//
#include <boost/test/unit_test.hpp>

#include "../checkpoints.h"
#include "../main.h"

using namespace std;

BOOST_AUTO_TEST_SUITE(Checkpoints_tests)

BOOST_AUTO_TEST_CASE(sanity)
{
    // CorgiCoin only has a genesis block checkpoint (block 0)
    BOOST_CHECK(Checkpoints::CheckBlock(0, hashGenesisBlockOfficial));

    // Any hash at a non-checkpoint height should succeed:
    uint256 dummyHash = uint256("0x0000000000000000000000000000000000000000000000000000000000000001");
    BOOST_CHECK(Checkpoints::CheckBlock(1, dummyHash));
    BOOST_CHECK(Checkpoints::CheckBlock(1000, dummyHash));

    // Wrong hash at checkpoint 0 should fail:
    BOOST_CHECK(!Checkpoints::CheckBlock(0, dummyHash));

    // Total blocks estimate should be at least 0 (genesis)
    BOOST_CHECK(Checkpoints::GetTotalBlocksEstimate() >= 0);
}

BOOST_AUTO_TEST_CASE(mainnet_checkpoint_hashes_are_pinned)
{
    // The 80,000 and 90,000 checkpoints (#326): the right hash passes, a wrong or zero hash is refused,
    // and a one-block-off height is not a checkpoint. A typo in the table would otherwise only show on the network.
    const uint256 hash80000("0xb9d09330ebf52c48015511933586fa4a01e50e401f6c5219bd9cf404f67e6674");
    const uint256 hash90000("0x908ee576fb22f53c4622d3fa2670ba59b0c9f05367ae168237b449c859ddafe1");
    BOOST_CHECK(Checkpoints::CheckBlock(80000, hash80000));
    BOOST_CHECK(Checkpoints::CheckBlock(90000, hash90000));
    BOOST_CHECK(!Checkpoints::CheckBlock(80000, hash90000));
    BOOST_CHECK(!Checkpoints::CheckBlock(90000, hash80000));
    BOOST_CHECK(!Checkpoints::CheckBlock(80000, uint256(0)));
    BOOST_CHECK(Checkpoints::CheckBlock(80001, hash90000));
    BOOST_CHECK(Checkpoints::CheckBlock(89999, hash80000));
}

BOOST_AUTO_TEST_SUITE_END()
