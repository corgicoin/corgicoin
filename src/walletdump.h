// Copyright (c) 2014-2026 Corgicoin Developers
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef CORGICOIN_WALLETDUMP_H
#define CORGICOIN_WALLETDUMP_H

#include "util.h"
#include <filesystem>
#include <string>

class CWallet;

// Shared by the dumpwallet/importwallet/importprivkey RPCs and the Qt wallet.
// The wallet must be unlocked. Each returns false with strError set on failure.

/** Write every private key in the wallet to path, one per line.
 *  Refuses to touch an existing file unless fOverwrite is set. */
bool DumpWalletToFile(CWallet* pwallet, const std::filesystem::path& path, bool fOverwrite, std::string& strError);

/** Add the keys from a dump file (skipping ones already present), restore
 *  their labels, then rescan the chain. nImported receives the new key count. */
bool ImportWalletFromFile(CWallet* pwallet, const std::filesystem::path& path, int& nImported, std::string& strError);

/** Add one WIF private key with a label, then rescan the chain.
 *  fAlreadyHad is set if the wallet already held it (no rescan is done). */
bool ImportPrivateKey(CWallet* pwallet, const std::string& strSecret, const std::string& strLabel, bool& fAlreadyHad, std::string& strError,
                      int64 nTimestamp = 0);

/** An encrypted backup of the wallet's keys, recovery phrase, labels, key dates and watch-only scripts (scrypt + AES-256-GCM).
 *  The wallet must be unlocked. Export refuses to touch an existing file. Import adds what the wallet does not have, refuses a
 *  backup of another network or of a different recovery phrase, and rescans from the oldest key's date. */
bool ExportEncryptedBackup(CWallet* pwallet, const std::filesystem::path& path, const std::string& strPass, std::string& strError);
/** fAdoptPhrase: a wallet that has no recovery phrase takes the backup's only when this is set (every later address comes from
 *  it); fPhraseAdopted says whether it did. */
bool ImportEncryptedBackup(CWallet* pwallet, const std::filesystem::path& path, const std::string& strPass, bool fAdoptPhrase,
                           int& nKeysAdded, int& nLabels, bool& fPhraseAdopted, std::string& strError);

/** With -walletbackupdir=<dir>, write a copy of an encrypted wallet there, named for the time and strWhy. Called after its
 *  keys or passphrase have changed. Nothing for an unencrypted wallet: the copy would hold its keys in clear text. A failure
 *  is logged and does not undo the change. */
void AutoBackupWallet(const CWallet& wallet, const std::string& strWhy);

std::string EncodeDumpString(const std::string& str);
std::string DecodeDumpString(const std::string& str);

#endif // CORGICOIN_WALLETDUMP_H
