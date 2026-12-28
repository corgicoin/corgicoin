#include <boost/test/unit_test.hpp>

#include "../csvformula.h"

BOOST_AUTO_TEST_SUITE(csvformula_tests)

BOOST_AUTO_TEST_CASE(formulas_are_neutralised)
{
    BOOST_CHECK_EQUAL(CsvCellText("=1+1"), "'=1+1");
    BOOST_CHECK_EQUAL(CsvCellText("@SUM(A1)"), "'@SUM(A1)");
    BOOST_CHECK_EQUAL(CsvCellText("\tx"), "'\tx");
    BOOST_CHECK_EQUAL(CsvCellText("\rx"), "'\rx");
    BOOST_CHECK_EQUAL(CsvCellText("+cmd|' /C calc'!A0"), "'+cmd|' /C calc'!A0");
    BOOST_CHECK_EQUAL(CsvCellText("-2+3"), "'-2+3");
    BOOST_CHECK_EQUAL(CsvCellText("-HYPERLINK(\"x\")"), "'-HYPERLINK(\"x\")");
    BOOST_CHECK_EQUAL(CsvCellText("+"), "'+");
    BOOST_CHECK_EQUAL(CsvCellText("-"), "'-");
    BOOST_CHECK_EQUAL(CsvCellText("-."), "'-.");
}

BOOST_AUTO_TEST_CASE(ordinary_cells_are_left_alone)
{
    BOOST_CHECK_EQUAL(CsvCellText(""), "");
    BOOST_CHECK_EQUAL(CsvCellText("Exchange deposit"), "Exchange deposit");
    BOOST_CHECK_EQUAL(CsvCellText("DLq3example"), "DLq3example");
    BOOST_CHECK_EQUAL(CsvCellText("a=b"), "a=b");
    // amounts keep their sign
    BOOST_CHECK_EQUAL(CsvCellText("-12.5"), "-12.5");
    BOOST_CHECK_EQUAL(CsvCellText("+0.00000001"), "+0.00000001");
    BOOST_CHECK_EQUAL(CsvCellText("-1,234.50"), "-1,234.50");
}

BOOST_AUTO_TEST_SUITE_END()
