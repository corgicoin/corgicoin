/*
 * Qt bitcoin GUI.
 *
 * W.J. van der Laan 2011-2012
 * The Bitcoin Developers 2011-2012
 * The Litecoin Developers 2011-2013
 * The CorgiCoin Developers 2013
*/
 
#include "bitcoingui.h"
#include "transactiontablemodel.h"
#include "addressbookpage.h"
#include "sendcoinsdialog.h"
#include "signverifymessagedialog.h"
#include "optionsdialog.h"
#include "aboutdialog.h"
#include "clientmodel.h"
#include "walletmodel.h"
#include "editaddressdialog.h"
#include "optionsmodel.h"
#include "transactiondescdialog.h"
#include "addresstablemodel.h"
#include "transactionview.h"
#include "overviewpage.h"
#include "miningpage.h"
#include "bitcoinunits.h"
#include "guiconstants.h"
#include "askpassphrasedialog.h"
#include "notificator.h"
#include "guiutil.h"
#include "rpcconsole.h"

#ifdef Q_OS_MACOS
#include "macdockiconhandler.h"
#endif

#include <QApplication>
#include <QMainWindow>
#include <QMenuBar>
#include <QMenu>
#include <QIcon>
#include <QTabWidget>
#include <QVBoxLayout>
#include <QToolBar>
#include <QStatusBar>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QLocale>
#include <QFont>
#include <QMessageBox>
#include <QInputDialog>
#include <QLineEdit>
#include <QProgressBar>
#include <QStackedWidget>
#include <QDateTime>
#include <QMovie>
#include <QFileDialog>
#include <QDesktopServices>
#include <QStandardPaths>
#include <QTimer>
#include <QDragEnterEvent>
#include <QUrl>
#include <QActionGroup>
#include <QMimeData>
#include <QDialog>
#include <QDialogButtonBox>
#include <QDir>
#include <QFormLayout>

#include <iostream>

BitcoinGUI::BitcoinGUI(QWidget *parent):
    QMainWindow(parent),
    clientModel(0),
    walletModel(0),
    encryptWalletAction(0),
    changePassphraseAction(0),
    aboutQtAction(0),
    trayIcon(0),
    notificator(0),
    rpcConsole(0)
{
    resize(850, 550);
    setWindowTitle(tr("CorgiCoin") + " - " + tr("Wallet"));
#ifndef Q_OS_MACOS
    qApp->setWindowIcon(QIcon(":icons/bitcoin"));
    setWindowIcon(QIcon(":icons/bitcoin"));
#else
    setUnifiedTitleAndToolBarOnMac(true);
    QApplication::setAttribute(Qt::AA_DontShowIconsInMenus);
#endif

	//specify a new font.
//	QFont newFont("Comic Sans MS", 10);
#ifdef Q_OS_MACOS
	QFont newFont("Lucida Grande", 12);
#else
  QFont newFont("Arial", 10);
#endif
	//set font of application
	QApplication::setFont(newFont);
    
	// Accept D&D of URIs
    setAcceptDrops(true);

    // Create actions for the toolbar, menu bar and tray/dock icon
    createActions();

    // Create application menu bar
    createMenuBar();

    // Create the toolbars
    createToolBars();

    // Create the tray icon (or setup the dock icon)
    createTrayIcon();

    // Create tabs
    overviewPage = new OverviewPage();

    miningPage = new MiningPage(this);

    transactionsPage = new QWidget(this);
    QVBoxLayout *vbox = new QVBoxLayout();
    transactionView = new TransactionView(this);
    vbox->addWidget(transactionView);
    transactionsPage->setLayout(vbox);

    addressBookPage = new AddressBookPage(AddressBookPage::ForEditing, AddressBookPage::SendingTab);

    receiveCoinsPage = new AddressBookPage(AddressBookPage::ForEditing, AddressBookPage::ReceivingTab);

    sendCoinsPage = new SendCoinsDialog(this);

    signVerifyMessageDialog = new SignVerifyMessageDialog(this);

    centralWidget = new QStackedWidget(this);
    centralWidget->addWidget(overviewPage);
    centralWidget->addWidget(miningPage);
    centralWidget->addWidget(transactionsPage);
    centralWidget->addWidget(addressBookPage);
    centralWidget->addWidget(receiveCoinsPage);
    centralWidget->addWidget(sendCoinsPage);
#ifdef FIRST_CLASS_MESSAGING
    centralWidget->addWidget(signVerifyMessageDialog);
#endif
    setCentralWidget(centralWidget);

    // Create status bar
    statusBar();

    // Status bar notification icons
    QFrame *frameBlocks = new QFrame();
    frameBlocks->setContentsMargins(0,0,0,0);
    frameBlocks->setMinimumWidth(80);
    frameBlocks->setMaximumWidth(80);
    QHBoxLayout *frameBlocksLayout = new QHBoxLayout(frameBlocks);
    frameBlocksLayout->setContentsMargins(3,0,3,0);
    frameBlocksLayout->setSpacing(3);
    labelEncryptionIcon = new QLabel();
    labelMiningIcon = new QLabel();
    labelConnectionsIcon = new QLabel();
    labelBlocksIcon = new QLabel();
    frameBlocksLayout->addStretch();
    frameBlocksLayout->addWidget(labelEncryptionIcon);
    frameBlocksLayout->addStretch();
    frameBlocksLayout->addWidget(labelMiningIcon);
    frameBlocksLayout->addStretch();
    frameBlocksLayout->addWidget(labelConnectionsIcon);
    frameBlocksLayout->addStretch();
    frameBlocksLayout->addWidget(labelBlocksIcon);
    frameBlocksLayout->addStretch();

    // Progress bar and label for blocks download
    progressBarLabel = new QLabel();
    progressBarLabel->setVisible(false);
    progressBar = new QProgressBar();
    progressBar->setAlignment(Qt::AlignCenter);
    progressBar->setVisible(false);

    // Always-visible sync status text (e.g. "Up to date" / "Synchronizing")
    labelSyncStatus = new QLabel();
    labelSyncStatus->setText(tr("Connecting..."));

    statusBar()->addWidget(progressBarLabel);
    statusBar()->addWidget(progressBar);
    statusBar()->addPermanentWidget(labelSyncStatus);
    statusBar()->addPermanentWidget(frameBlocks);

    syncIconMovie = new QMovie(":/movies/update_spinner", "mng", this);
    labelBlocksIcon->setMovie(syncIconMovie);
    syncIconMovie->start();
  
    // Clicking on a transaction on the overview page simply sends you to transaction history page
    connect(overviewPage, &OverviewPage::transactionClicked, this, &BitcoinGUI::gotoHistoryPage);
    connect(overviewPage, &OverviewPage::transactionClicked, transactionView, &TransactionView::focusTransaction);

    // Doubleclicking on a transaction on the transaction history page shows details
    connect(transactionView, &TransactionView::doubleClicked, transactionView, &TransactionView::showDetails);

    rpcConsole = new RPCConsole(this);
    connect(openRPCConsoleAction, &QAction::triggered, rpcConsole, &RPCConsole::show);

    // Clicking on "Verify Message" in the address book sends you to the verify message tab
    connect(addressBookPage, &AddressBookPage::verifyMessage, this, &BitcoinGUI::gotoVerifyMessageTab);
    // Clicking on "Sign Message" in the Much receive page sends you to the sign message tab
    connect(receiveCoinsPage, &AddressBookPage::signMessage, this, &BitcoinGUI::gotoSignMessageTab);

    gotoOverviewPage();
}

BitcoinGUI::~BitcoinGUI()
{
    if(trayIcon) // Hide tray icon, as deleting will let it linger until quit (on Ubuntu)
        trayIcon->hide();
#ifdef Q_OS_MACOS
    delete appMenuBar;
#endif
}

void BitcoinGUI::createActions()
{
    QActionGroup *tabGroup = new QActionGroup(this);

    overviewAction = new QAction(QIcon(":/icons/overview"), tr("&Overview"), this);
    overviewAction->setToolTip(tr("Show general overview of wallet"));
    overviewAction->setCheckable(true);
    overviewAction->setShortcut(QKeySequence(Qt::ALT + Qt::Key_1));
    tabGroup->addAction(overviewAction);

    miningAction = new QAction(QIcon(":/icons/mining"), tr("&Strut"), this);
    miningAction->setToolTip(tr("Mining configuration"));
    miningAction->setCheckable(true);
    tabGroup->addAction(miningAction);

    historyAction = new QAction(QIcon(":/icons/history"), tr("&History"), this);
    historyAction->setToolTip(tr("Browse transaction history"));
    historyAction->setCheckable(true);
    historyAction->setShortcut(QKeySequence(Qt::ALT + Qt::Key_4));
    tabGroup->addAction(historyAction);

    addressBookAction = new QAction(QIcon(":/icons/address-book"), tr("&Address Book"), this);
    addressBookAction->setToolTip(tr("Edit the list of stored addresses and labels for sending"));
    addressBookAction->setCheckable(true);
    addressBookAction->setShortcut(QKeySequence(Qt::ALT + Qt::Key_5));
    tabGroup->addAction(addressBookAction);

    receiveCoinsAction = new QAction(QIcon(":/icons/receiving_addresses"), tr("&Receive"), this);
    receiveCoinsAction->setToolTip(tr("Show the list of addresses for receiving payments"));
    receiveCoinsAction->setCheckable(true);
    receiveCoinsAction->setShortcut(QKeySequence(Qt::ALT + Qt::Key_3));
    tabGroup->addAction(receiveCoinsAction);

    sendCoinsAction = new QAction(QIcon(":/icons/send"), tr("&Send"), this);
    sendCoinsAction->setToolTip(tr("Send coins to a CorgiCoin address"));
    sendCoinsAction->setCheckable(true);
    sendCoinsAction->setShortcut(QKeySequence(Qt::ALT + Qt::Key_2));
    tabGroup->addAction(sendCoinsAction);

    signMessageAction = new QAction(QIcon(":/icons/edit"), tr("Sign &message..."), this);
    signMessageAction->setToolTip(tr("Sign a message to prove you own a Bitcoin address"));
    tabGroup->addAction(signMessageAction);

    verifyMessageAction = new QAction(QIcon(":/icons/transaction_0"), tr("&Verify message..."), this);
    verifyMessageAction->setToolTip(tr("Verify a message to ensure it was signed with a specified Bitcoin address"));
    tabGroup->addAction(verifyMessageAction);

#ifdef FIRST_CLASS_MESSAGING
    firstClassMessagingAction = new QAction(QIcon(":/icons/edit"), tr("S&ignatures"), this);
    firstClassMessagingAction->setToolTip(signMessageAction->toolTip() + QString(". / ") + verifyMessageAction->toolTip() + QString("."));
    firstClassMessagingAction->setCheckable(true);
    tabGroup->addAction(firstClassMessagingAction);
#endif

    connect(overviewAction, &QAction::triggered, this, [this]() { showNormalIfMinimized(); });
    connect(overviewAction, &QAction::triggered, this, &BitcoinGUI::gotoOverviewPage);
    connect(miningAction, &QAction::triggered, this, [this]() { showNormalIfMinimized(); });
    connect(miningAction, &QAction::triggered, this, &BitcoinGUI::gotoMiningPage);
    connect(historyAction, &QAction::triggered, this, [this]() { showNormalIfMinimized(); });
    connect(historyAction, &QAction::triggered, this, &BitcoinGUI::gotoHistoryPage);
    connect(addressBookAction, &QAction::triggered, this, [this]() { showNormalIfMinimized(); });
    connect(addressBookAction, &QAction::triggered, this, &BitcoinGUI::gotoAddressBookPage);
    connect(receiveCoinsAction, &QAction::triggered, this, [this]() { showNormalIfMinimized(); });
    connect(receiveCoinsAction, &QAction::triggered, this, &BitcoinGUI::gotoReceiveCoinsPage);
    connect(sendCoinsAction, &QAction::triggered, this, [this]() { showNormalIfMinimized(); });
    connect(sendCoinsAction, &QAction::triggered, this, &BitcoinGUI::gotoSendCoinsPage);
    connect(signMessageAction, &QAction::triggered, this, [this]() { showNormalIfMinimized(); });
    connect(signMessageAction, &QAction::triggered, this, [this]() { gotoSignMessageTab(); });
    connect(verifyMessageAction, &QAction::triggered, this, [this]() { showNormalIfMinimized(); });
    connect(verifyMessageAction, &QAction::triggered, this, [this]() { gotoVerifyMessageTab(); });
#ifdef FIRST_CLASS_MESSAGING
    connect(firstClassMessagingAction, &QAction::triggered, this, [this]() { showNormalIfMinimized(); });
    // Always start with the sign message tab for FIRST_CLASS_MESSAGING
    connect(firstClassMessagingAction, &QAction::triggered, this, [this]() { gotoSignMessageTab(); });
#endif

    quitAction = new QAction(QIcon(":/icons/quit"), tr("E&xit"), this);
    quitAction->setToolTip(tr("Quit application"));
    quitAction->setShortcut(QKeySequence(Qt::CTRL + Qt::Key_Q));
    quitAction->setMenuRole(QAction::QuitRole);
    aboutAction = new QAction(QIcon(":/icons/bitcoin"), tr("&About CorgiCoin"), this);
    aboutAction->setToolTip(tr("Show information about CorgiCoin"));
    aboutAction->setMenuRole(QAction::AboutRole);
    aboutQtAction = new QAction(tr("About &Qt"), this);
    aboutQtAction->setToolTip(tr("Show information about Qt"));
    aboutQtAction->setMenuRole(QAction::AboutQtRole);
    optionsAction = new QAction(QIcon(":/icons/options"), tr("&Options..."), this);
    optionsAction->setToolTip(tr("Modify configuration options for CorgiCoin"));
    optionsAction->setMenuRole(QAction::PreferencesRole);
    toggleHideAction = new QAction(QIcon(":/icons/bitcoin"), tr("Show/Hide &CorgiCoin"), this);
    toggleHideAction->setToolTip(tr("Show or hide the CorgiCoin window"));
    exportAction = new QAction(QIcon(":/icons/export"), tr("&Export..."), this);
    exportAction->setToolTip(tr("Export the data in the current tab to a file"));
    encryptWalletAction = new QAction(QIcon(":/icons/lock_closed"), tr("&Encrypt Wallet..."), this);
    encryptWalletAction->setToolTip(tr("Encrypt or decrypt wallet"));
    encryptWalletAction->setCheckable(true);
    backupWalletAction = new QAction(QIcon(":/icons/filesave"), tr("&Backup Wallet..."), this);
    backupWalletAction->setToolTip(tr("Backup wallet to another location"));
    importPrivKeyAction = new QAction(QIcon(":/icons/key"), tr("Import Private &Key..."), this);
    importPrivKeyAction->setToolTip(tr("Add a single private key to the wallet"));
    exportKeysAction = new QAction(QIcon(":/icons/export"), tr("Export &All Keys..."), this);
    exportKeysAction->setToolTip(tr("Write every private key in the wallet to a text file"));
    importKeysAction = new QAction(QIcon(":/icons/key"), tr("Import Keys from &File..."), this);
    importKeysAction->setToolTip(tr("Import the keys from an exported key file"));
    changePassphraseAction = new QAction(QIcon(":/icons/key"), tr("&Change Passphrase..."), this);
    changePassphraseAction->setToolTip(tr("Change the passphrase used for wallet encryption"));
    openRPCConsoleAction = new QAction(QIcon(":/icons/debugwindow"), tr("&Debug window"), this);
    openRPCConsoleAction->setToolTip(tr("Open debugging and diagnostic console"));
    showMnemonicAction = new QAction(QIcon(":/icons/key"), tr("Show &Recovery Phrase..."), this);
    showMnemonicAction->setToolTip(tr("Show the wallet's HD recovery phrase"));
    setupHDAction = new QAction(QIcon(":/icons/key"), tr("Set up / Restore &HD Seed..."), this);
    setupHDAction->setToolTip(tr("Create or restore the wallet's HD recovery phrase"));

    connect(quitAction, &QAction::triggered, qApp, &QApplication::quit);
    connect(optionsAction, &QAction::triggered, this, &BitcoinGUI::optionsClicked);
    connect(aboutAction, &QAction::triggered, this, &BitcoinGUI::aboutClicked);
    connect(aboutQtAction, &QAction::triggered, qApp, &QApplication::aboutQt);
    connect(toggleHideAction, &QAction::triggered, this, &BitcoinGUI::toggleHidden);
    connect(encryptWalletAction, &QAction::triggered, this, &BitcoinGUI::encryptWallet);
    connect(backupWalletAction, &QAction::triggered, this, &BitcoinGUI::backupWallet);
    connect(importPrivKeyAction, &QAction::triggered, this, &BitcoinGUI::importPrivKey);
    connect(exportKeysAction, &QAction::triggered, this, &BitcoinGUI::exportKeys);
    connect(importKeysAction, &QAction::triggered, this, &BitcoinGUI::importKeys);
    connect(changePassphraseAction, &QAction::triggered, this, &BitcoinGUI::changePassphrase);
    connect(showMnemonicAction, &QAction::triggered, this, &BitcoinGUI::showMnemonic);
    connect(setupHDAction, &QAction::triggered, this, &BitcoinGUI::setupHD);
}

void BitcoinGUI::createMenuBar()
{
#ifdef Q_OS_MACOS
    // Create a decoupled menu bar on Mac which stays even if the window is closed
    appMenuBar = new QMenuBar();
#else
    // Get the main window's menu bar on other platforms
    appMenuBar = menuBar();
#endif

    // Configure the menus
    QMenu *file = appMenuBar->addMenu(tr("&File"));
    file->addAction(backupWalletAction);
    file->addAction(exportAction);
    file->addSeparator();
    file->addAction(importPrivKeyAction);
    file->addAction(importKeysAction);
    file->addAction(exportKeysAction);
    file->addSeparator();
#ifndef FIRST_CLASS_MESSAGING
    file->addAction(signMessageAction);
    file->addAction(verifyMessageAction);
#endif
    file->addSeparator();
    file->addAction(quitAction);

    QMenu *settings = appMenuBar->addMenu(tr("&Settings"));
    settings->addAction(encryptWalletAction);
    settings->addAction(changePassphraseAction);
    settings->addSeparator();
    settings->addAction(setupHDAction);
    settings->addAction(showMnemonicAction);
    settings->addSeparator();
    settings->addAction(optionsAction);

    QMenu *help = appMenuBar->addMenu(tr("&Help"));
    help->addAction(openRPCConsoleAction);
    help->addSeparator();
    help->addAction(aboutAction);
    help->addAction(aboutQtAction);
}

void BitcoinGUI::createToolBars()
{
    QToolBar *toolbar = addToolBar(tr("Tabs toolbar"));
    toolbar->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
    toolbar->addAction(overviewAction);
    toolbar->addAction(sendCoinsAction);
    toolbar->addAction(receiveCoinsAction);
    toolbar->addAction(historyAction);
    toolbar->addAction(addressBookAction);
    toolbar->addAction(miningAction);
#ifdef FIRST_CLASS_MESSAGING
    toolbar->addAction(firstClassMessagingAction);
#endif

    QToolBar *toolbar2 = addToolBar(tr("Actions toolbar"));
    toolbar2->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
    toolbar2->addAction(exportAction);
}

void BitcoinGUI::setClientModel(ClientModel *clientModel)
{
    this->clientModel = clientModel;
    if(clientModel)
    {
        // Replace some strings and icons, when using the testnet
        if(clientModel->isTestNet())
        {
            setWindowTitle(windowTitle() + QString(" ") + tr("[testnet]"));
#ifndef Q_OS_MACOS
            qApp->setWindowIcon(QIcon(":icons/bitcoin_testnet"));
            setWindowIcon(QIcon(":icons/bitcoin_testnet"));
#else
            MacDockIconHandler::instance()->setIcon(QIcon(":icons/bitcoin_testnet"));
#endif
            if(trayIcon)
            {
                trayIcon->setToolTip(tr("CorgiCoin client") + QString(" ") + tr("[testnet]"));
                trayIcon->setIcon(QIcon(":/icons/toolbar_testnet"));
                toggleHideAction->setIcon(QIcon(":/icons/toolbar_testnet"));
            }

            aboutAction->setIcon(QIcon(":/icons/toolbar_testnet"));
        }

        // Keep up to date with client
        setNumConnections(clientModel->getNumConnections());
        connect(clientModel, &ClientModel::numConnectionsChanged, this, &BitcoinGUI::setNumConnections);

        setNumBlocks(clientModel->getNumBlocks(), clientModel->getNumBlocksOfPeers());
        connect(clientModel, &ClientModel::numBlocksChanged, this, &BitcoinGUI::setNumBlocks);

        setMining(false, 0);
        connect(clientModel, &ClientModel::miningChanged, this, &BitcoinGUI::setMining);

        // Report errors from network/worker thread
        connect(clientModel, &ClientModel::error, this, &BitcoinGUI::error);

        rpcConsole->setClientModel(clientModel);
        addressBookPage->setOptionsModel(clientModel->getOptionsModel());
        receiveCoinsPage->setOptionsModel(clientModel->getOptionsModel());
    }
}

void BitcoinGUI::setWalletModel(WalletModel *walletModel)
{
    this->walletModel = walletModel;
    if(walletModel)
    {
        // Report errors from wallet thread
        connect(walletModel, &WalletModel::error, this, &BitcoinGUI::error);

        // Put transaction list in tabs
        transactionView->setModel(walletModel);

        overviewPage->setModel(walletModel);
        addressBookPage->setModel(walletModel->getAddressTableModel());
        receiveCoinsPage->setModel(walletModel->getAddressTableModel());
        sendCoinsPage->setModel(walletModel);
        signVerifyMessageDialog->setModel(walletModel);
        miningPage->setModel(clientModel);

        setEncryptionStatus(static_cast<int>(walletModel->getEncryptionStatus()));
        connect(walletModel, &WalletModel::encryptionStatusChanged, this, &BitcoinGUI::setEncryptionStatus);

        // Balloon popup for new transaction
        connect(walletModel->getTransactionTableModel(), &TransactionTableModel::rowsInserted,
                this, &BitcoinGUI::incomingTransaction);

        // Ask for passphrase if needed
        connect(walletModel, &WalletModel::requireUnlock, this, &BitcoinGUI::unlockWallet);
    }
}

void BitcoinGUI::createTrayIcon()
{
    QMenu *trayIconMenu;
#ifndef Q_OS_MACOS
    trayIcon = new QSystemTrayIcon(this);
    trayIconMenu = new QMenu(this);
    trayIcon->setContextMenu(trayIconMenu);
    trayIcon->setToolTip(tr("CorgiCoin client"));
    trayIcon->setIcon(QIcon(":/icons/toolbar"));
    connect(trayIcon, &QSystemTrayIcon::activated,
            this, &BitcoinGUI::trayIconActivated);
    trayIcon->show();
#else
    // Note: On Mac, the dock icon is used to provide the tray's functionality.
    MacDockIconHandler *dockIconHandler = MacDockIconHandler::instance();
    trayIconMenu = dockIconHandler->dockMenu();
#endif

    // Configuration of the tray icon (or dock icon) icon menu
    trayIconMenu->addAction(toggleHideAction);
    trayIconMenu->addSeparator();
    trayIconMenu->addAction(sendCoinsAction);
    trayIconMenu->addAction(receiveCoinsAction);
#ifndef FIRST_CLASS_MESSAGING
    trayIconMenu->addSeparator();
#endif
    trayIconMenu->addAction(signMessageAction);
    trayIconMenu->addAction(verifyMessageAction);
    trayIconMenu->addSeparator();
    trayIconMenu->addAction(optionsAction);
    trayIconMenu->addAction(openRPCConsoleAction);
#ifndef Q_OS_MACOS // This is built-in on Mac
    trayIconMenu->addSeparator();
    trayIconMenu->addAction(quitAction);
#endif

    notificator = new Notificator(qApp->applicationName(), trayIcon);
}

#ifndef Q_OS_MACOS
void BitcoinGUI::trayIconActivated(QSystemTrayIcon::ActivationReason reason)
{
    if(reason == QSystemTrayIcon::Trigger)
    {
        // Click on system tray icon triggers "show/hide CorgiCoin"
        toggleHideAction->trigger();
    }
}
#endif

void BitcoinGUI::optionsClicked()
{
    if(!clientModel || !clientModel->getOptionsModel())
        return;
    OptionsDialog dlg;
    dlg.setModel(clientModel->getOptionsModel());
    dlg.exec();
}

void BitcoinGUI::aboutClicked()
{
    AboutDialog dlg;
    dlg.setModel(clientModel);
    dlg.exec();
}

void BitcoinGUI::setNumConnections(int count)
{
    QString icon;
    switch(count)
    {
    case 0: icon = ":/icons/connect_0"; break;
    case 1: case 2: case 3: icon = ":/icons/connect_1"; break;
    case 4: case 5: case 6: icon = ":/icons/connect_2"; break;
    case 7: case 8: case 9: icon = ":/icons/connect_3"; break;
    default: icon = ":/icons/connect_4"; break;
    }
    labelConnectionsIcon->setPixmap(QIcon(icon).pixmap(STATUSBAR_ICONSIZE,STATUSBAR_ICONSIZE));
    labelConnectionsIcon->setToolTip(tr("%n active connection(s) to CorgiCoin network", "", count));

    // Refresh the sync status text: when the wallet opens already synced,
    // no new block arrives to fire numBlocksChanged, so update it here too.
    if (clientModel)
        setNumBlocks(clientModel->getNumBlocks(), clientModel->getNumBlocksOfPeers());
}

void BitcoinGUI::setNumBlocks(int count, int nTotalBlocks)
{
    // don't show / hide progressBar and it's label if we have no connection(s) to the network
    if (!clientModel || clientModel->getNumConnections() == 0)
    {
        progressBarLabel->setVisible(false);
        progressBar->setVisible(false);
        labelSyncStatus->setText(tr("No block source available"));
        return;
    }

    QString tooltip;

    if(count < nTotalBlocks)
    {
        int nRemainingBlocks = nTotalBlocks - count;
        float nPercentageDone = count / (nTotalBlocks * 0.01f);

        if (clientModel->getStatusBarWarnings() == "")
        {
            progressBarLabel->setText(tr("Synchronizing with network..."));
            progressBarLabel->setVisible(true);
            labelSyncStatus->setText(tr("Synchronizing (%1 blocks left)").arg(nRemainingBlocks));
            progressBar->setFormat(tr("~%n block(s) remaining", "", nRemainingBlocks));
            progressBar->setMaximum(nTotalBlocks);
            progressBar->setValue(count);
            progressBar->setVisible(true);
        }
        else
        {
            progressBarLabel->setText(clientModel->getStatusBarWarnings());
            progressBarLabel->setVisible(true);
            progressBar->setVisible(false);
        }
        tooltip = tr("Downloaded %1 of %2 blocks of transaction history (%3% done).").arg(count).arg(nTotalBlocks).arg(nPercentageDone, 0, 'f', 2);
    }
    else
    {
        if (clientModel->getStatusBarWarnings() == "")
            progressBarLabel->setVisible(false);
        else
        {
            progressBarLabel->setText(clientModel->getStatusBarWarnings());
            progressBarLabel->setVisible(true);
        }
        progressBar->setVisible(false);
        tooltip = tr("Downloaded %1 blocks of transaction history.").arg(count);
    }

    tooltip = tr("Difficulty %1.").arg(clientModel->GetDifficulty()) + QString("<br>") + tooltip;

    QDateTime now = QDateTime::currentDateTime();
    QDateTime lastBlockDate = clientModel->getLastBlockDate();
    int secs = lastBlockDate.secsTo(now);
    QString text;

    // Represent time from last generated block in human readable text
    if(secs <= 0)
    {
        // Fully up to date. Leave text empty.
    }
    else if(secs < 60)
    {
        text = tr("%n second(s) ago","",secs);
    }
    else if(secs < 60*60)
    {
        text = tr("%n minute(s) ago","",secs/60);
    }
    else if(secs < 24*60*60)
    {
        text = tr("%n hour(s) ago","",secs/(60*60));
    }
    else
    {
        text = tr("%n day(s) ago","",secs/(60*60*24));
    }

    // Set icon state: spinning if catching up, tick otherwise
    if(secs < 90*60 && count >= nTotalBlocks)
    {
        tooltip = tr("Up to date") + QString(".<br>") + tooltip;
        labelSyncStatus->setText(tr("Up to date"));
        if (syncIconMovie) syncIconMovie->stop();
        labelBlocksIcon->setPixmap(QIcon(":/icons/synced").pixmap(STATUSBAR_ICONSIZE, STATUSBAR_ICONSIZE));

        overviewPage->showOutOfSyncWarning(false);
    }
    else
    {
        tooltip = tr("Catching up...") + QString("<br>") + tooltip;
        if (labelSyncStatus->text().isEmpty() || !(count < nTotalBlocks))
            labelSyncStatus->setText(tr("Catching up..."));
        labelBlocksIcon->setMovie(syncIconMovie);
        syncIconMovie->start();

        overviewPage->showOutOfSyncWarning(true);
    }

    if(!text.isEmpty())
    {
        tooltip += QString("<br>");
        tooltip += tr("Last received block was generated %1.").arg(text);
    }

    // Don't word-wrap this (fixed-width) tooltip
    tooltip = QString("<nobr>") + tooltip + QString("</nobr>");

    labelBlocksIcon->setToolTip(tooltip);
    progressBarLabel->setToolTip(tooltip);
    progressBar->setToolTip(tooltip);
}

void BitcoinGUI::setMining(bool mining, int hashrate)
{
    if (mining)
    {
        labelMiningIcon->setPixmap(QIcon(":/icons/mining_active").pixmap(STATUSBAR_ICONSIZE,STATUSBAR_ICONSIZE));
        labelMiningIcon->setToolTip(tr("Mine CorgiCoins at %1 hashes per second").arg(hashrate));
    }
    else
    {
        labelMiningIcon->setPixmap(QIcon(":/icons/mining_inactive").pixmap(STATUSBAR_ICONSIZE,STATUSBAR_ICONSIZE));
        labelMiningIcon->setToolTip(tr("Not mining CorgiCoins"));
    }
}

void BitcoinGUI::error(const QString &title, const QString &message, bool modal)
{
    // Report errors from network/worker thread
    if(modal)
    {
        QMessageBox::critical(this, title, message, QMessageBox::Ok, QMessageBox::Ok);
    } else {
        notificator->notify(Notificator::Critical, title, message);
    }
}

void BitcoinGUI::changeEvent(QEvent *e)
{
    QMainWindow::changeEvent(e);
#ifndef Q_OS_MACOS // Ignored on Mac
    if(e->type() == QEvent::WindowStateChange)
    {
        if(clientModel && clientModel->getOptionsModel()->getMinimizeToTray())
        {
            QWindowStateChangeEvent *wsevt = static_cast<QWindowStateChangeEvent*>(e);
            if(!(wsevt->oldState() & Qt::WindowMinimized) && isMinimized())
            {
                QTimer::singleShot(0, this, &BitcoinGUI::hide);
                e->ignore();
            }
        }
    }
#endif
}

void BitcoinGUI::closeEvent(QCloseEvent *event)
{
    if(clientModel)
    {
#ifndef Q_OS_MACOS // Ignored on Mac
        if(!clientModel->getOptionsModel()->getMinimizeToTray() &&
           !clientModel->getOptionsModel()->getMinimizeOnClose())
        {
            qApp->quit();
        }
#endif
    }
    QMainWindow::closeEvent(event);
}

void BitcoinGUI::askFee(qint64 nFeeRequired, bool *payFee)
{
    QString strMessage =
        tr("This transaction is over the size limit.  You can still send it for a fee of %1, "
          "which goes to the nodes that process your transaction and helps to support the network.  "
          "Do you want to pay the fee?").arg(
                BitcoinUnits::formatWithUnit(BitcoinUnits::BTC, nFeeRequired));
    QMessageBox::StandardButton retval = QMessageBox::question(
          this, tr("Confirm transaction fee"), strMessage,
          QMessageBox::Yes|QMessageBox::Cancel, QMessageBox::Yes);
    *payFee = (retval == QMessageBox::Yes);
}

void BitcoinGUI::incomingTransaction(const QModelIndex & parent, int start, int end)
{
    if(!walletModel || !clientModel)
        return;
    TransactionTableModel *ttm = walletModel->getTransactionTableModel();
    qint64 amount = ttm->index(start, TransactionTableModel::Amount, parent)
                    .data(Qt::EditRole).toULongLong();
    if(!clientModel->inInitialBlockDownload())
    {
        // On new transaction, make an info balloon
        // Unless the initial block download is in progress, to prevent balloon-spam
        QString date = ttm->index(start, TransactionTableModel::Date, parent)
                        .data().toString();
        QString type = ttm->index(start, TransactionTableModel::Type, parent)
                        .data().toString();
        QString address = ttm->index(start, TransactionTableModel::ToAddress, parent)
                        .data().toString();
        QIcon icon = qvariant_cast<QIcon>(ttm->index(start,
                            TransactionTableModel::ToAddress, parent)
                        .data(Qt::DecorationRole));

        notificator->notify(Notificator::Information,
                            (amount)<0 ? tr("Sent transaction") :
                                         tr("Incoming transaction"),
                              tr("Date: %1\n"
                                 "Amount: %2\n"
                                 "Type: %3\n"
                                 "Address: %4\n")
                              .arg(date)
                              .arg(BitcoinUnits::formatWithUnit(walletModel->getOptionsModel()->getDisplayUnit(), amount, true))
                              .arg(type)
                              .arg(address), icon);
    }
}

void BitcoinGUI::gotoOverviewPage()
{
    overviewAction->setChecked(true);
    centralWidget->setCurrentWidget(overviewPage);

    exportAction->setEnabled(false);
    disconnect(exportAction, &QAction::triggered, nullptr, nullptr);
}

void BitcoinGUI::gotoMiningPage()
{
    miningAction->setChecked(true);
    centralWidget->setCurrentWidget(miningPage);

    exportAction->setEnabled(false);
    disconnect(exportAction, &QAction::triggered, nullptr, nullptr);
}

void BitcoinGUI::gotoHistoryPage()
{
    historyAction->setChecked(true);
    centralWidget->setCurrentWidget(transactionsPage);

    exportAction->setEnabled(true);
    disconnect(exportAction, &QAction::triggered, nullptr, nullptr);
    connect(exportAction, &QAction::triggered, transactionView, &TransactionView::exportClicked);
}

void BitcoinGUI::gotoAddressBookPage()
{
    addressBookAction->setChecked(true);
    centralWidget->setCurrentWidget(addressBookPage);

    exportAction->setEnabled(true);
    disconnect(exportAction, &QAction::triggered, nullptr, nullptr);
    connect(exportAction, &QAction::triggered, addressBookPage, &AddressBookPage::exportClicked);
}

void BitcoinGUI::gotoReceiveCoinsPage()
{
    receiveCoinsAction->setChecked(true);
    centralWidget->setCurrentWidget(receiveCoinsPage);

    exportAction->setEnabled(true);
    disconnect(exportAction, &QAction::triggered, nullptr, nullptr);
    connect(exportAction, &QAction::triggered, receiveCoinsPage, &AddressBookPage::exportClicked);
}

void BitcoinGUI::gotoSendCoinsPage()
{
    sendCoinsAction->setChecked(true);
    centralWidget->setCurrentWidget(sendCoinsPage);

    exportAction->setEnabled(false);
    disconnect(exportAction, &QAction::triggered, nullptr, nullptr);
}

void BitcoinGUI::gotoSignMessageTab(QString addr)
{
#ifdef FIRST_CLASS_MESSAGING
    firstClassMessagingAction->setChecked(true);
    centralWidget->setCurrentWidget(signVerifyMessageDialog);

    exportAction->setEnabled(false);
    disconnect(exportAction, &QAction::triggered, nullptr, nullptr);

    signVerifyMessageDialog->showTab_SM(false);
#else
    // call show() in showTab_SM()
    signVerifyMessageDialog->showTab_SM(true);
#endif

    if(!addr.isEmpty())
        signVerifyMessageDialog->setAddress_SM(addr);
}

void BitcoinGUI::gotoVerifyMessageTab(QString addr)
{
#ifdef FIRST_CLASS_MESSAGING
    firstClassMessagingAction->setChecked(true);
    centralWidget->setCurrentWidget(signVerifyMessageDialog);

    exportAction->setEnabled(false);
    disconnect(exportAction, &QAction::triggered, nullptr, nullptr);

    signVerifyMessageDialog->showTab_VM(false);
#else
    // call show() in showTab_VM()
    signVerifyMessageDialog->showTab_VM(true);
#endif

    if(!addr.isEmpty())
        signVerifyMessageDialog->setAddress_VM(addr);
}

void BitcoinGUI::dragEnterEvent(QDragEnterEvent *event)
{
    // Accept only URIs
    if(event->mimeData()->hasUrls())
        event->acceptProposedAction();
}

void BitcoinGUI::dropEvent(QDropEvent *event)
{
    if(event->mimeData()->hasUrls())
    {
        int nValidUrisFound = 0;
        QList<QUrl> uris = event->mimeData()->urls();
        for (const QUrl &uri : uris)
        {
            if (sendCoinsPage->handleURI(uri.toString()))
                nValidUrisFound++;
        }

        // if valid URIs were found
        if (nValidUrisFound)
            gotoSendCoinsPage();
        else
            notificator->notify(Notificator::Warning, tr("URI handling"), tr("URI can not be parsed! This can be caused by an invalid CorgiCoin address or malformed URI parameters."));
    }

    event->acceptProposedAction();
}

void BitcoinGUI::handleURI(QString strURI)
{
    // URI has to be valid
    if (sendCoinsPage->handleURI(strURI))
    {
        showNormalIfMinimized();
        gotoSendCoinsPage();
    }
    else
        notificator->notify(Notificator::Warning, tr("URI handling"), tr("URI can not be parsed! This can be caused by an invalid CorgiCoin address or malformed URI parameters."));
}

void BitcoinGUI::setEncryptionStatus(int status)
{
    switch(status)
    {
    case static_cast<int>(WalletModel::EncryptionStatus::Unencrypted):
        labelEncryptionIcon->hide();
        encryptWalletAction->setChecked(false);
        changePassphraseAction->setEnabled(false);
        encryptWalletAction->setEnabled(true);
        break;
    case static_cast<int>(WalletModel::EncryptionStatus::Unlocked):
        labelEncryptionIcon->show();
        labelEncryptionIcon->setPixmap(QIcon(":/icons/lock_open").pixmap(STATUSBAR_ICONSIZE,STATUSBAR_ICONSIZE));
        labelEncryptionIcon->setToolTip(tr("Wallet is <b>encrypted</b> and currently <b>unlocked</b>"));
        encryptWalletAction->setChecked(true);
        changePassphraseAction->setEnabled(true);
        encryptWalletAction->setEnabled(false); // TODO: decrypt currently not supported
        break;
    case static_cast<int>(WalletModel::EncryptionStatus::Locked):
        labelEncryptionIcon->show();
        labelEncryptionIcon->setPixmap(QIcon(":/icons/lock_closed").pixmap(STATUSBAR_ICONSIZE,STATUSBAR_ICONSIZE));
        labelEncryptionIcon->setToolTip(tr("Wallet is <b>encrypted</b> and currently <b>locked</b>"));
        encryptWalletAction->setChecked(true);
        changePassphraseAction->setEnabled(true);
        encryptWalletAction->setEnabled(false); // TODO: decrypt currently not supported
        break;
    }
}

void BitcoinGUI::encryptWallet(bool status)
{
    if(!walletModel)
        return;
    AskPassphraseDialog dlg(status ? AskPassphraseDialog::Encrypt:
                                     AskPassphraseDialog::Decrypt, this);
    dlg.setModel(walletModel);
    dlg.exec();

    setEncryptionStatus(static_cast<int>(walletModel->getEncryptionStatus()));
}

void BitcoinGUI::backupWallet()
{
    QString saveDir = QStandardPaths::writableLocation(QStandardPaths::DocumentsLocation);
    QString filename = QFileDialog::getSaveFileName(this, tr("Backup Wallet"), saveDir, tr("Wallet Data (*.dat)"));
    if(!filename.isEmpty()) {
        if(!walletModel->backupWallet(filename)) {
            QMessageBox::warning(this, tr("Backup Failed"), tr("There was an error trying to save the wallet data to the new location."));
        }
    }
}

void BitcoinGUI::importPrivKey()
{
    if (!walletModel)
        return;

    QDialog dlg(this);
    dlg.setWindowTitle(tr("Import Private Key"));
    QFormLayout *form = new QFormLayout(&dlg);
    QLabel *intro = new QLabel(tr("Paste a private key (as shown by dumpprivkey). "
                                  "The wallet rescans the block chain for its coins afterwards, which can take a while."), &dlg);
    intro->setWordWrap(true);
    form->addRow(intro);
    QLineEdit *keyEdit = new QLineEdit(&dlg);
    keyEdit->setEchoMode(QLineEdit::Password);
    form->addRow(tr("Private key:"), keyEdit);
    QLineEdit *labelEdit = new QLineEdit(&dlg);
    form->addRow(tr("Label:"), labelEdit);
    QDialogButtonBox *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dlg);
    connect(buttons, &QDialogButtonBox::accepted, &dlg, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, &dlg, &QDialog::reject);
    form->addRow(buttons);
    if (dlg.exec() != QDialog::Accepted || keyEdit->text().trimmed().isEmpty())
        return;

    bool alreadyHad = false;
    bool ok = false;
    QString error;
    {
        WalletModel::UnlockContext ctx(walletModel->requestUnlock());
        if (!ctx.isValid())
            return;

        QApplication::setOverrideCursor(Qt::WaitCursor);
        ok = walletModel->importPrivateKey(keyEdit->text(), labelEdit->text(), alreadyHad, error);
        keyEdit->clear();
        QApplication::restoreOverrideCursor();
    }   // locked again before the result is shown: that window waits for the user

    if (!ok)
        QMessageBox::warning(this, tr("Import Failed"), error);
    else if (alreadyHad)
        QMessageBox::information(this, tr("Import Private Key"), tr("This key is already in the wallet. Its label has been updated."));
    else
        QMessageBox::information(this, tr("Import Private Key"), tr("The key was imported and the block chain rescanned."));
}

void BitcoinGUI::exportKeys()
{
    if (!walletModel)
        return;

    QMessageBox::StandardButton answer = QMessageBox::warning(this, tr("Export All Keys"),
        tr("This writes every private key in the wallet to an unencrypted text file.\n\n"
           "Anyone who reads that file can spend your coins. Keep it offline and delete it when you no longer need it.\n\n"
           "Continue?"),
        QMessageBox::Yes | QMessageBox::Cancel, QMessageBox::Cancel);
    if (answer != QMessageBox::Yes)
        return;

    QString saveDir = QStandardPaths::writableLocation(QStandardPaths::DocumentsLocation);
    QString filename = QFileDialog::getSaveFileName(this, tr("Export All Keys"), saveDir, tr("Key Export (*.txt)"));
    if (filename.isEmpty())
        return;

    QString error;
    bool ok = false;
    {
        WalletModel::UnlockContext ctx(walletModel->requestUnlock());
        if (!ctx.isValid())
            return;
        ok = walletModel->exportKeys(filename, error);
    }   // locked again before the result is shown

    if (!ok)
        QMessageBox::warning(this, tr("Export Failed"), error);
    else
        QMessageBox::information(this, tr("Export All Keys"), tr("Keys written to %1").arg(QDir::toNativeSeparators(filename)));
}

void BitcoinGUI::importKeys()
{
    if (!walletModel)
        return;

    QString openDir = QStandardPaths::writableLocation(QStandardPaths::DocumentsLocation);
    QString filename = QFileDialog::getOpenFileName(this, tr("Import Keys from File"), openDir, tr("Key Export (*.txt);;All Files (*)"));
    if (filename.isEmpty())
        return;

    int imported = 0;
    bool ok = false;
    QString error;
    {
        WalletModel::UnlockContext ctx(walletModel->requestUnlock());
        if (!ctx.isValid())
            return;

        QApplication::setOverrideCursor(Qt::WaitCursor);
        ok = walletModel->importKeys(filename, imported, error);
        QApplication::restoreOverrideCursor();
    }   // locked again before the result is shown

    if (!ok)
        QMessageBox::warning(this, tr("Import Failed"),
            tr("%1\n\n%n other key(s) were imported.", "", imported).arg(error));
    else if (imported == 0)
        QMessageBox::information(this, tr("Import Keys from File"), tr("No new keys found: every key in the file is already in this wallet."));
    else
        QMessageBox::information(this, tr("Import Keys from File"), tr("Imported %n key(s) and rescanned the block chain.", "", imported));
}

void BitcoinGUI::changePassphrase()
{
    AskPassphraseDialog dlg(AskPassphraseDialog::ChangePass, this);
    dlg.setModel(walletModel);
    dlg.exec();
}

static void ShowMnemonicBox(QWidget* parent, const QString& title, const QString& intro, const QString& mnemonic)
{
    QMessageBox box(parent);
    box.setWindowTitle(title);
    box.setIcon(QMessageBox::Warning);
    box.setText(intro);
    box.setInformativeText("<p style='font-family:monospace; font-size:13px;'>" + mnemonic.toHtmlEscaped() + "</p>");
    box.setStandardButtons(QMessageBox::Ok);
    box.setTextInteractionFlags(Qt::TextSelectableByMouse);
    box.exec();
}

void BitcoinGUI::showMnemonic()
{
    if (!walletModel)
        return;
    if (!walletModel->isHDEnabled())
    {
        QMessageBox::information(this, tr("Recovery Phrase"),
            tr("This wallet does not use an HD recovery phrase yet.\n"
               "Use Settings → \"Set up / Restore HD Seed\" to create one."));
        return;
    }
    QString m;
    {
        WalletModel::UnlockContext ctx(walletModel->requestUnlock());
        if (!ctx.isValid())
            return; // unlock cancelled
        m = walletModel->getHDMnemonic();
    }   // locked again: the phrase window may stay open for a long time
    if (m.isEmpty())
    {
        QMessageBox::warning(this, tr("Recovery Phrase"),
            tr("The recovery phrase is not available (locked or not set)."));
        return;
    }
    ShowMnemonicBox(this, tr("Recovery Phrase"),
        tr("Write down these words in order and keep them somewhere safe and private.\n"
           "Anyone who has them can spend your coins."), m);
}

void BitcoinGUI::setupHD()
{
    if (!walletModel)
        return;
    if (walletModel->isHDEnabled())
    {
        if (QMessageBox::question(this, tr("Set up HD Seed"),
                tr("This wallet already has an HD seed. Replacing it means new addresses "
                   "come from the new phrase; coins on existing addresses remain spendable.\n\nContinue?"),
                QMessageBox::Yes | QMessageBox::No, QMessageBox::No) != QMessageBox::Yes)
            return;
    }

    bool ok = false;
    QString input = QInputDialog::getText(this, tr("Set up / Restore HD Seed"),
        tr("Enter a 12 or 24-word recovery phrase to restore a wallet,\n"
           "or leave this blank to generate a brand-new phrase:"),
        QLineEdit::Normal, "", &ok);
    if (!ok)
        return;

    QString mnemonic = input;
    QString err;
    bool fSet = false;
    {
        WalletModel::UnlockContext ctx(walletModel->requestUnlock());
        if (!ctx.isValid())
            return;

        // restoring a phrase rescans the chain, which takes a while
        QApplication::setOverrideCursor(Qt::WaitCursor);
        fSet = walletModel->setHDSeed(mnemonic, err);
        QApplication::restoreOverrideCursor();
    }   // locked again before the phrase or the error is shown
    if (!fSet)
    {
        QMessageBox::critical(this, tr("Set up HD Seed"), tr("Could not set the HD seed:\n%1").arg(err));
        return;
    }
    ShowMnemonicBox(this, tr("HD Seed Set"),
        tr("Your wallet now derives addresses from this recovery phrase.\n"
           "WRITE IT DOWN NOW — it is the only backup of these keys."), mnemonic);
}

void BitcoinGUI::unlockWallet()
{
    if(!walletModel)
        return;
    // Unlock wallet when requested by wallet model
    if(walletModel->getEncryptionStatus() == WalletModel::EncryptionStatus::Locked)
    {
        AskPassphraseDialog dlg(AskPassphraseDialog::Unlock, this);
        dlg.setModel(walletModel);
        dlg.exec();
    }
}

void BitcoinGUI::showNormalIfMinimized(bool fToggleHidden)
{
    // activateWindow() (sometimes) helps with keyboard focus on Windows
    if (isHidden())
    {
        show();
        activateWindow();
    }
    else if (isMinimized())
    {
        showNormal();
        activateWindow();
    }
    else if (GUIUtil::isObscured(this))
    {
        raise();
        activateWindow();
    }
    else if(fToggleHidden)
        hide();
}

void BitcoinGUI::toggleHidden()
{
    showNormalIfMinimized(true);
}
