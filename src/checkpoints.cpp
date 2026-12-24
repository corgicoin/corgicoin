// Copyright (c) 2009-2012 The Bitcoin developers
// Copyright (c) 2011-2012 Litecoin Developers
// Copyright (c) 2013 Dogecoin Developers
// Copyright (c) 2014-2026 Corgicoin Developers
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include "checkpoints.h"

#include "main.h"
#include "uint256.h"

namespace Checkpoints
{
    using MapCheckpoints = std::map<int, uint256>;

    //
    // What makes a good checkpoint block?
    // + Is surrounded by blocks with reasonable timestamps
    //   (no blocks before with a timestamp after, none after with
    //    timestamp before)
    // + Contains no strange transactions
    //

    // Block hashes from the mainnet node on corgicoin.co (height 121,413 at the time); 80,000 is also the block
    // MAINNET_MINIMUM_CHAIN_WORK was measured at (main.h). See doc/checkpoints.md before adding one.
    static MapCheckpoints mapCheckpoints =
            {
                {      0, hashGenesisBlockOfficial },
                { 80000, uint256("0xb9d09330ebf52c48015511933586fa4a01e50e401f6c5219bd9cf404f67e6674") },
                { 90000, uint256("0x908ee576fb22f53c4622d3fa2670ba59b0c9f05367ae168237b449c859ddafe1") },
            };

    // -regtestcheckpoint=<height>:<hash>, regtest only, for the functional tests: a checkpoint that GetLastCheckpoint() returns
    // (so the rule that refuses forks below it can be tested). It is not a lock-in and does not change GetTotalBlocksEstimate().
    static bool RegtestCheckpoint(uint256& hashRet)
    {
        if (!fRegTest)
            return false;
        const std::string str = GetArg("-regtestcheckpoint", "");
        const size_t nColon = str.find(':');
        if (nColon == std::string::npos || nColon + 1 >= str.size())
            return false;
        hashRet.SetHex(str.substr(nColon + 1));
        return true;
    }


    bool CheckBlock(int nHeight, const uint256& hash)
    {
        if (fTestNet) return true; // Testnet has no checkpoints

        auto i = mapCheckpoints.find(nHeight);
        if (i == mapCheckpoints.end()) return true;
        return hash == i->second;
		// return true;
    }

    int GetTotalBlocksEstimate()
    {
        if (fTestNet) return 0;
	
        return mapCheckpoints.rbegin()->first;
		// return 0;
    }

    CBlockIndex* GetLastCheckpoint(const std::map<uint256, CBlockIndex*>& mapBlockIndex)
    {
        uint256 hashRegtest;
        if (RegtestCheckpoint(hashRegtest))
        {
            auto t = mapBlockIndex.find(hashRegtest);
            return t == mapBlockIndex.end() ? nullptr : t->second;
        }
        if (fTestNet) return nullptr;

        for (auto it = mapCheckpoints.rbegin(); it != mapCheckpoints.rend(); ++it)
        {
            const MapCheckpoints::value_type& i = *it;
            const uint256& hash = i.second;
            auto t = mapBlockIndex.find(hash);
            if (t != mapBlockIndex.end())
                return t->second;
				// return nullptr;
        }
        return nullptr;
    }
}
