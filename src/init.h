// Copyright (c) 2009-2010 Satoshi Nakamoto
// Copyright (c) 2009-2012 The Bitcoin developers
// Copyright (c) 2011-2012 Litecoin Developers
// Copyright (c) 2013 Dogecoin Developers
// Copyright (c) 2014-2026 Corgicoin Developers
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_INIT_H
#define BITCOIN_INIT_H

#include "wallet.h"
#include <memory>

extern std::unique_ptr<CWallet> pwalletMain;

/** Begin shutting down. A non-zero nExitCode (a fatal error) becomes the process's exit status; 0 leaves it as it was. */
void StartShutdown(int nExitCode = 0);
void Shutdown(void* parg);
bool AppInit2();
std::string HelpMessage();

#endif
