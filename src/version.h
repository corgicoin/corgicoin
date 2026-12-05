// Copyright (c) 2012 The Bitcoin developers
// Copyright (c) 2012 Litecoin Developers
// Copyright (c) 2013 Dogecoin Developers
// Copyright (c) 2014-2026 Corgicoin Developers
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_VERSION_H
#define BITCOIN_VERSION_H

#include <string>

//
// client versioning
//

// These need to be macro's, as version.cpp's voodoo requires it
#define CLIENT_VERSION_MAJOR       4
#define CLIENT_VERSION_MINOR       15
#define CLIENT_VERSION_REVISION    0
#define CLIENT_VERSION_BUILD       0

constexpr int CLIENT_VERSION =
                           1000000 * CLIENT_VERSION_MAJOR
                         +   10000 * CLIENT_VERSION_MINOR
                         +     100 * CLIENT_VERSION_REVISION
                         +       1 * CLIENT_VERSION_BUILD;

extern const std::string CLIENT_NAME;
extern const std::string CLIENT_BUILD;
extern const std::string CLIENT_DATE;

//
// network protocol versioning
//

// 70013 adds `feefilter` (BIP 133): a peer at this version or above tells us the lowest fee rate it wants announced. A peer below
// it is unaffected: both sides speak the lower of the two versions.
constexpr int FEEFILTER_VERSION = 70013;
// 70014: a peer that says this speaks headers-first. We ask for headers only from such a peer. Releases before v4.10.0.0 crash on a
// getheaders whose range holds a merged-mined block (the chain has had them since block 50000; fixed in v4.10.0.0, 1cf5494). v4.10.0.0
// and the releases after it up to this one have the fix but announce an older version, and the version is all a peer tells us, so they
// are synced with getblocks, as before.
constexpr int PROTOCOL_VERSION = 70014;
constexpr int HEADERSFIRST_VERSION = 70014;

// earlier versions not supported as of Feb 2012, and are disconnected
constexpr int MIN_PROTO_VERSION = 209;

// nTime field added to CAddress, starting with this version;
// if possible, avoid requesting addresses nodes older than this
constexpr int CADDR_TIME_VERSION = 31402;

// only request blocks from nodes outside this range of versions
constexpr int NOBLKS_VERSION_START = 60000;
constexpr int NOBLKS_VERSION_END = 60002;

// BIP 0031, pong message, is enabled for all versions AFTER this one
constexpr int BIP0031_VERSION = 60000;

#endif
