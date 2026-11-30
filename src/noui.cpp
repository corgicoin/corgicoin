// Copyright (c) 2010 Satoshi Nakamoto
// Copyright (c) 2009-2012 The Bitcoin developers
// Copyright (c) 2011-2012 Litecoin Developers
// Copyright (c) 2013 Dogecoin Developers
// Copyright (c) 2014-2026 Corgicoin Developers
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include "ui_interface.h"
#include "init.h"
#include "corgicoinrpc.h"

#include <string>

// The copy of a message box that goes to debug.log has the value of any "rpcpassword=..." line replaced: the box that says a
// password must be set suggests a freshly made one, and a log is kept, rotated and pasted into bug reports. A placeholder
// such as "rpcpassword=<password>" is left as it is. The text on the screen is unchanged.
static std::string RedactPasswords(const std::string& message)
{
    static const std::string strKey = "rpcpassword=";
    std::string strOut = message;
    for (std::string::size_type nPos = strOut.find(strKey); nPos != std::string::npos; nPos = strOut.find(strKey, nPos + 1))
    {
        const std::string::size_type nValue = nPos + strKey.size();
        if (nValue >= strOut.size() || strOut[nValue] == '<' || strOut[nValue] == '\n')
            continue;
        std::string::size_type nEnd = strOut.find_first_of("\r\n", nValue);
        if (nEnd == std::string::npos)
            nEnd = strOut.size();
        strOut.replace(nValue, nEnd - nValue, "<hidden>");
    }
    return strOut;
}

static int noui_ThreadSafeMessageBox(const std::string& message, const std::string& caption, int style)
{
    // also in debug.log: what a daemon has to say when it cannot start (a port it could not bind, an option it refuses) went only to
    // stdout and stderr, which a service manager or a test run may not keep, and the log said the node had simply shut down
    const std::string strLogged = RedactPasswords(message);
    LogPrintf("%s: %s\n", caption.c_str(), strLogged.c_str());
    if (!fPrintToConsole || strLogged != message)   // (with -printtoconsole the log line is already on stdout, unless it was redacted)
        printf("%s: %s\n", caption.c_str(), message.c_str());
    fprintf(stderr, "%s: %s\n", caption.c_str(), message.c_str());
    return 4;
}

static bool noui_ThreadSafeAskFee(int64 nFeeRequired, const std::string& strCaption)
{
    return true;
}

void noui_connect()
{
    // Connect bitcoind signal handlers
    uiInterface.ThreadSafeMessageBox.connect(noui_ThreadSafeMessageBox);
    uiInterface.ThreadSafeAskFee.connect(noui_ThreadSafeAskFee);
}
