// Copyright (c) 2014-2026 Corgicoin Developers
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.
#ifndef CORGICOIN_CSVFORMULA_H
#define CORGICOIN_CSVFORMULA_H

#include <string>

// The text a CSV cell should hold so that a spreadsheet shows it and does not run it. A cell that starts with = or @, a tab or a
// carriage return is read as a formula (a label another person chose, in an address book or a payment, is such a cell), so it gets a
// leading apostrophe. A + or - also starts a formula, unless what follows is only a number: amounts such as -12.5 are left alone.
inline std::string CsvCellText(const std::string& text)
{
    if (text.empty())
        return text;
    const char c = text[0];
    bool fFormula = (c == '=' || c == '@' || c == '\t' || c == '\r');
    if (c == '+' || c == '-')
    {
        bool fDigit = false;
        bool fNumber = text.size() > 1;
        for (size_t i = 1; i < text.size(); i++)
        {
            const char d = text[i];
            if (d >= '0' && d <= '9')
                fDigit = true;
            else if (d != '.' && d != ',')
                fNumber = false;
        }
        fFormula = !(fNumber && fDigit);
    }
    return fFormula ? "'" + text : text;
}

#endif
