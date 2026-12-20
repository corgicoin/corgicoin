#include "walletmodel.h"
#include "guiconstants.h"
#include "optionsmodel.h"
#include "addresstablemodel.h"
#include "transactiontablemodel.h"

#include "ui_interface.h"
#include "wallet.h"
#include "walletdb.h" // for BackupWallet
#include "base58.h"
#include "bip39.h"
#include "coincontrol.h"
#include "walletdump.h"

#include <QSet>
#include <QTimer>
#include "fileperm.h"     // (after the others: it brings windows.h)

WalletModel::WalletModel(CWallet *wallet, OptionsModel *optionsModel, QObject *parent) :
    QObject(parent), wallet(wallet), optionsModel(optionsModel), addressTableModel(0),
    transactionTableModel(0),
    cachedBalance(0), cachedUnconfirmedBalance(0), cachedImmatureBalance(0),
    cachedNumTransactions(0),
    cachedEncryptionStatus(EncryptionStatus::Unencrypted),
    cachedNumBlocks(0)
{
    addressTableModel = new AddressTableModel(wallet, this);
    transactionTableModel = new TransactionTableModel(wallet, this);

    // This timer will be fired repeatedly to update the balance
    pollTimer = new QTimer(this);
    connect(pollTimer, &QTimer::timeout, this, &WalletModel::pollBalanceChanged);
    pollTimer->start(MODEL_UPDATE_DELAY);

    subscribeToCoreSignals();
}

WalletModel::~WalletModel()
{
    unsubscribeFromCoreSignals();
}

qint64 WalletModel::getBalance() const
{
    return wallet->GetBalance();
}

qint64 WalletModel::getUnconfirmedBalance() const
{
    return wallet->GetUnconfirmedBalance();
}

qint64 WalletModel::getImmatureBalance() const
{
    return wallet->GetImmatureBalance();
}

int WalletModel::getNumTransactions() const
{
    int numTransactions = 0;
    {
        LOCK(wallet->cs_wallet);
        numTransactions = wallet->mapWallet.size();
    }
    return numTransactions;
}

void WalletModel::updateStatus()
{
    EncryptionStatus newEncryptionStatus = getEncryptionStatus();

    if(cachedEncryptionStatus != newEncryptionStatus)
        emit encryptionStatusChanged(static_cast<int>(newEncryptionStatus));
}

void WalletModel::pollBalanceChanged()
{
    if(nBestHeight != cachedNumBlocks)
    {
        // Balance and number of transactions might have changed
        cachedNumBlocks = nBestHeight;
        checkBalanceChanged();
    }
}

void WalletModel::checkBalanceChanged()
{
    qint64 newBalance = getBalance();
    qint64 newUnconfirmedBalance = getUnconfirmedBalance();
    qint64 newImmatureBalance = getImmatureBalance();

    if(cachedBalance != newBalance || cachedUnconfirmedBalance != newUnconfirmedBalance || cachedImmatureBalance != newImmatureBalance)
    {
        cachedBalance = newBalance;
        cachedUnconfirmedBalance = newUnconfirmedBalance;
        cachedImmatureBalance = newImmatureBalance;
        emit balanceChanged(newBalance, newUnconfirmedBalance, newImmatureBalance);
    }
}

void WalletModel::updateTransaction(const QString &hash, int status)
{
    if(transactionTableModel)
        transactionTableModel->updateTransaction(hash, status);

    // Balance and number of transactions might have changed
    checkBalanceChanged();

    int newNumTransactions = getNumTransactions();
    if(cachedNumTransactions != newNumTransactions)
    {
        cachedNumTransactions = newNumTransactions;
        emit numTransactionsChanged(newNumTransactions);
    }
}

void WalletModel::updateAddressBook(const QString &address, const QString &label, bool isMine, int status)
{
    if(addressTableModel)
        addressTableModel->updateEntry(address, label, isMine, status);
}

bool WalletModel::validateAddress(const QString &address)
{
    CBitcoinAddress addressParsed(address.toStdString());
    return addressParsed.IsValid();
}

qint64 WalletModel::estimateFee(const QList<SendCoinsRecipient> &recipients, const CCoinControl *coinControl)
{
    std::vector<std::pair<CScript, int64>> vecSend;
    for (const SendCoinsRecipient &rcp : recipients)
    {
        if(!validateAddress(rcp.address) || rcp.amount <= 0)
            return -1;
        CScript scriptPubKey;
        scriptPubKey.SetDestination(CBitcoinAddress(rcp.address.toStdString()).Get());
        vecSend.emplace_back(scriptPubKey, rcp.amount);
    }

    LOCK2(cs_main, wallet->cs_wallet);
    CWalletTx wtx;
    CReserveKey keyChange(wallet);       // goes back to the pool when this returns: nothing is committed
    int64 nFee = 0;
    if (!wallet->CreateTransaction(vecSend, wtx, keyChange, nFee, coinControl))
        return -1;
    return nFee;
}

WalletModel::SendCoinsReturn WalletModel::sendCoins(const QList<SendCoinsRecipient> &recipients, const CCoinControl *coinControl)
{
    qint64 total = 0;
    QSet<QString> setAddress;
    QString hex;

    if(recipients.empty())
    {
        return SendCoinsReturn(StatusCode::OK);
    }

    // Pre-check input data for validity
    for (const SendCoinsRecipient &rcp : recipients)
    {
        if(!validateAddress(rcp.address))
        {
            return StatusCode::InvalidAddress;
        }
        setAddress.insert(rcp.address);

        if(rcp.amount <= 0)
        {
            return StatusCode::InvalidAmount;
        }
        total += rcp.amount;
    }

    if(recipients.size() > setAddress.size())
    {
        return StatusCode::DuplicateAddress;
    }

    // With coin control inputs chosen, only they can fund the payment.
    qint64 nBalance = (coinControl && coinControl->HasSelected()) ? getSelectedBalance(*coinControl) : getBalance();

    if(total > nBalance)
    {
        return StatusCode::AmountExceedsBalance;
    }

    if((total + nTransactionFee) > nBalance)
    {
        return SendCoinsReturn(StatusCode::AmountWithFeeExceedsBalance, nTransactionFee);
    }

    {
        LOCK2(cs_main, wallet->cs_wallet);

        // Sendmany
        std::vector<std::pair<CScript, int64>> vecSend;
        for (const SendCoinsRecipient &rcp : recipients)
        {
            CScript scriptPubKey;
            scriptPubKey.SetDestination(CBitcoinAddress(rcp.address.toStdString()).Get());
            vecSend.emplace_back(scriptPubKey, rcp.amount);
        }

        CWalletTx wtx;
        CReserveKey keyChange(wallet);
        int64 nFeeRequired = 0;
        bool fCreated = wallet->CreateTransaction(vecSend, wtx, keyChange, nFeeRequired, coinControl);

        if(!fCreated)
        {
            if((total + nFeeRequired) > nBalance)
            {
                return SendCoinsReturn(StatusCode::AmountWithFeeExceedsBalance, nFeeRequired);
            }
            return SendCoinsReturn(StatusCode::TransactionCreationFailed);
        }
        if(!uiInterface.ThreadSafeAskFee(nFeeRequired, tr("Sending...").toStdString()))
        {
            return SendCoinsReturn(StatusCode::Aborted);
        }
        if(!wallet->CommitTransaction(wtx, keyChange))
        {
            return SendCoinsReturn(StatusCode::TransactionCommitFailed);
        }
        hex = QString::fromStdString(wtx.GetHash().GetHex());
    }

    // Add addresses / update labels that we've sent to to the address book
    for (const SendCoinsRecipient &rcp : recipients)
    {
        std::string strAddress = rcp.address.toStdString();
        CTxDestination dest = CBitcoinAddress(strAddress).Get();
        std::string strLabel = rcp.label.toStdString();
        {
            LOCK(wallet->cs_wallet);

            auto mi = wallet->mapAddressBook.find(dest);

            // Check if we have a new address or an updated label
            if (mi == wallet->mapAddressBook.end() || mi->second != strLabel)
            {
                wallet->SetAddressBookName(dest, strLabel);
            }
        }
    }

    return SendCoinsReturn(StatusCode::OK, 0, hex);
}

OptionsModel *WalletModel::getOptionsModel()
{
    return optionsModel;
}

AddressTableModel *WalletModel::getAddressTableModel()
{
    return addressTableModel;
}

TransactionTableModel *WalletModel::getTransactionTableModel()
{
    return transactionTableModel;
}

WalletModel::EncryptionStatus WalletModel::getEncryptionStatus() const
{
    if(!wallet->IsCrypted())
    {
        return EncryptionStatus::Unencrypted;
    }
    else if(wallet->IsLocked())
    {
        return EncryptionStatus::Locked;
    }
    else
    {
        return EncryptionStatus::Unlocked;
    }
}

bool WalletModel::setWalletEncrypted(bool encrypted, const SecureString &passphrase, bool *pfRewritten)
{
    if(encrypted)
    {
        // Encrypt
        bool fRewritten = true;
        if (!wallet->EncryptWallet(passphrase, &fRewritten))
            return false;
        if (pfRewritten)
            *pfRewritten = fRewritten;
        // a copy of a file that could not be rewritten could carry the old unencrypted keys in its free space
        if (fRewritten)
            AutoBackupWallet(*wallet, "encrypted");
        else
            LogPrintf("encryptwallet: no -walletbackupdir copy, the wallet file could not be rewritten\n");
        return true;
    }
    else
    {
        // Decrypt -- TODO; not supported yet
        return false;
    }
}

bool WalletModel::setWalletLocked(bool locked, const SecureString &passPhrase)
{
    if(locked)
    {
        // Lock
        return wallet->Lock();
    }
    else
    {
        // Unlock
        return wallet->Unlock(passPhrase);
    }
}

bool WalletModel::changePassphrase(const SecureString &oldPass, const SecureString &newPass)
{
    bool retval;
    {
        LOCK(wallet->cs_wallet);
        wallet->Lock(); // Make sure wallet is locked before attempting pass change
        retval = wallet->ChangeWalletPassphrase(oldPass, newPass);
    }
    if (retval)
        AutoBackupWallet(*wallet, "passphrase");
    return retval;
}

bool WalletModel::backupWallet(const QString &filename)
{
    const std::string strDest = filename.toLocal8Bit().data();
    if (!BackupWallet(*wallet, strDest))
        return false;
    if (!RestrictBackupToOwner(strDest, wallet->strWalletFile))
        LogPrintf("Backup: cannot limit %s to its owner; the folder's permissions apply\n", strDest.c_str());
    return true;
}

static std::filesystem::path QStringToPath(const QString &str)
{
#ifdef WIN32
    return std::filesystem::path(str.toStdWString());
#else
    return std::filesystem::path(str.toStdString());
#endif
}

bool WalletModel::exportKeys(const QString &filename, QString &errorOut)
{
    // The save dialog has already asked before replacing an existing file
    std::string strError;
    if (!DumpWalletToFile(wallet, QStringToPath(filename), true, strError)) {
        errorOut = QString::fromStdString(strError);
        return false;
    }
    return true;
}

bool WalletModel::importKeys(const QString &filename, int &importedOut, QString &errorOut)
{
    std::string strError;
    if (!ImportWalletFromFile(wallet, QStringToPath(filename), importedOut, strError)) {
        errorOut = QString::fromStdString(strError);
        return false;
    }
    return true;
}

bool WalletModel::importPrivateKey(const QString &wif, const QString &label, bool &alreadyHadOut, QString &errorOut)
{
    std::string strError;
    if (!ImportPrivateKey(wallet, wif.trimmed().toStdString(), label.toStdString(), alreadyHadOut, strError)) {
        errorOut = QString::fromStdString(strError);
        return false;
    }
    return true;
}

bool WalletModel::isHDEnabled() const
{
    return wallet->IsHDEnabled();
}

QString WalletModel::getHDMnemonic() const
{
    return QString::fromStdString(wallet->GetHDMnemonic());
}

bool WalletModel::setHDSeed(QString &mnemonic, QString &errorOut)
{
    std::string mn = mnemonic.trimmed().toStdString();
    const bool fRestore = !mn.empty();      // a phrase that was typed in may already have coins on the chain
    if (!fRestore)
    {
        mn = bip39::GenerateMnemonic(128);
        if (mn.empty())
        {
            errorOut = "Could not generate a recovery phrase: the random number generator failed";
            return false;
        }
        mnemonic = QString::fromStdString(mn); // return the generated phrase
    }
    std::string err;
    int nUsed = 0;
    if (!wallet->UseHDSeed(mn, fRestore, nUsed, err))
    {
        errorOut = QString::fromStdString(err);
        return false;
    }
    AutoBackupWallet(*wallet, "seed");
    return true;
}

// Handlers for core signals
static void NotifyKeyStoreStatusChanged(WalletModel *walletmodel, CCryptoKeyStore *wallet)
{
    OutputDebugStringF("NotifyKeyStoreStatusChanged\n");
    QMetaObject::invokeMethod(walletmodel, "updateStatus", Qt::QueuedConnection);
}

static void NotifyAddressBookChanged(WalletModel *walletmodel, CWallet *wallet, const CTxDestination &address, const std::string &label, bool isMine, ChangeType status)
{
    OutputDebugStringF("NotifyAddressBookChanged %s %s isMine=%i status=%i\n", CBitcoinAddress(address).ToString().c_str(), label.c_str(), isMine, status);
    QMetaObject::invokeMethod(walletmodel, "updateAddressBook", Qt::QueuedConnection,
                              Q_ARG(QString, QString::fromStdString(CBitcoinAddress(address).ToString())),
                              Q_ARG(QString, QString::fromStdString(label)),
                              Q_ARG(bool, isMine),
                              Q_ARG(int, static_cast<int>(status)));
}

static void NotifyTransactionChanged(WalletModel *walletmodel, CWallet *wallet, const uint256 &hash, ChangeType status)
{
    OutputDebugStringF("NotifyTransactionChanged %s status=%i\n", hash.GetHex().c_str(), status);
    QMetaObject::invokeMethod(walletmodel, "updateTransaction", Qt::QueuedConnection,
                              Q_ARG(QString, QString::fromStdString(hash.GetHex())),
                              Q_ARG(int, static_cast<int>(status)));
}

void WalletModel::subscribeToCoreSignals()
{
    // Connect signals to wallet, storing connections for later disconnection
    coreSignalConnections.push_back(
        wallet->NotifyStatusChanged.connect([this](CCryptoKeyStore* ks) { NotifyKeyStoreStatusChanged(this, ks); }));
    coreSignalConnections.push_back(
        wallet->NotifyAddressBookChanged.connect([this](CWallet* wallet, const CTxDestination& address, const std::string& label, bool isMine, ChangeType status) {
            NotifyAddressBookChanged(this, wallet, address, label, isMine, status);
        }));
    coreSignalConnections.push_back(
        wallet->NotifyTransactionChanged.connect([this](CWallet* wallet, const uint256& hash, ChangeType status) {
            NotifyTransactionChanged(this, wallet, hash, status);
        }));
}

void WalletModel::unsubscribeFromCoreSignals()
{
    // Disconnect all signals from wallet
    for (auto& conn : coreSignalConnections)
        conn.disconnect();
    coreSignalConnections.clear();
}

// WalletModel::UnlockContext implementation
WalletModel::UnlockContext WalletModel::requestUnlock()
{
    bool was_locked = getEncryptionStatus() == EncryptionStatus::Locked;
    if(was_locked)
    {
        // Request UI to unlock wallet
        emit requireUnlock();
    }
    // If wallet is still locked, unlock was failed or cancelled, mark context as invalid
    bool valid = getEncryptionStatus() != EncryptionStatus::Locked;

    return UnlockContext(this, valid, was_locked);
}

WalletModel::UnlockContext::UnlockContext(WalletModel *wallet, bool valid, bool relock):
        wallet(wallet),
        valid(valid),
        relock(relock)
{
}

WalletModel::UnlockContext::~UnlockContext()
{
    if(valid && relock)
    {
        wallet->setWalletLocked(true);
    }
}

void WalletModel::UnlockContext::CopyFrom(const UnlockContext& rhs)
{
    // Transfer context; old object no longer relocks wallet
    *this = rhs;
    rhs.relock = false;
}

void WalletModel::listCoins(std::vector<COutput> &vCoins) const
{
    wallet->AvailableCoins(vCoins, true);
}

void WalletModel::listLockedCoins(std::vector<COutput> &vCoins) const
{
    vCoins.clear();
    std::vector<COutPoint> vOutpoints;
    wallet->ListLockedCoins(vOutpoints);
    LOCK2(cs_main, wallet->cs_wallet);
    for (const COutPoint &outpoint : vOutpoints)
    {
        auto it = wallet->mapWallet.find(outpoint.hash);
        if (it == wallet->mapWallet.end() || outpoint.n >= it->second.vout.size() || it->second.IsSpent(outpoint.n))
            continue;
        vCoins.emplace_back(&it->second, outpoint.n, it->second.GetDepthInMainChain());
    }
}

bool WalletModel::isLockedCoin(const uint256 &hash, unsigned int n) const
{
    return wallet->IsLockedCoin(hash, n);
}

void WalletModel::lockCoin(const COutPoint &output)
{
    wallet->LockCoin(output);
}

void WalletModel::unlockCoin(const COutPoint &output)
{
    wallet->UnlockCoin(output);
}

qint64 WalletModel::getSelectedBalance(const CCoinControl &coinControl) const
{
    std::vector<COutput> vCoins;
    wallet->AvailableCoins(vCoins, true, &coinControl);
    qint64 nTotal = 0;
    for (const COutput &out : vCoins)
        nTotal += out.tx->vout[out.i].nValue;
    return nTotal;
}

bool WalletModel::isMine(const QString &address) const
{
    CBitcoinAddress addr(address.toStdString());
    return addr.IsValid() && IsMine(*wallet, addr.Get());
}
