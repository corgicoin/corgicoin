#include <limits>
#include <vector>
#include <boost/test/unit_test.hpp>
#include <boost/foreach.hpp>

#include "main.h"
#include "wallet.h"
#include "util.h"

using namespace std;

BOOST_AUTO_TEST_SUITE(util_tests)

BOOST_AUTO_TEST_CASE(empty_input_hashing_and_decoding)
{
    // These used to index &v[0] on an empty vector (undefined behaviour; UBSan reports it)
    uint160 h = Hash160(std::vector<unsigned char>());
    BOOST_CHECK_EQUAL(HexStr(h.begin(), h.end()), "b472a266d0bd89c13706a4132ccfb16f7c3b9fcb");
    BOOST_CHECK_EQUAL(DecodeBase64(std::string()), std::string());
    BOOST_CHECK_EQUAL(DecodeBase32(std::string()), std::string());
}

BOOST_AUTO_TEST_CASE(decoders_return_nothing_for_garbage)
{
    // Input that is not valid base64/base32 decodes to nothing; reading the first element of that empty
    // result is out of range (a standard-library assertion build stops on it, a plain build does not).
    // This is what a malformed HTTP Authorization header looks like to the RPC login check.
    BOOST_CHECK_EQUAL(DecodeBase64(std::string("!!!!")), std::string());
    BOOST_CHECK_EQUAL(DecodeBase64(std::string("====")), std::string());
    BOOST_CHECK_EQUAL(DecodeBase32(std::string("!!!!")), std::string());
}

BOOST_AUTO_TEST_CASE(util_criticalsection)
{
    CCriticalSection cs;

    do {
        LOCK(cs);
        break;

        BOOST_ERROR("break was swallowed!");
    } while(0);

    do {
        TRY_LOCK(cs, lockTest);
        if (lockTest)
            break;

        BOOST_ERROR("break was swallowed!");
    } while(0);
}

BOOST_AUTO_TEST_CASE(util_MedianFilter)
{    
    CMedianFilter<int> filter(5, 15);

    BOOST_CHECK_EQUAL(filter.median(), 15);

    filter.input(20); // [15 20]
    BOOST_CHECK_EQUAL(filter.median(), 17);

    filter.input(30); // [15 20 30]
    BOOST_CHECK_EQUAL(filter.median(), 20);

    filter.input(3); // [3 15 20 30]
    BOOST_CHECK_EQUAL(filter.median(), 17);

    filter.input(7); // [3 7 15 20 30]
    BOOST_CHECK_EQUAL(filter.median(), 15);

    filter.input(18); // [3 7 18 20 30]
    BOOST_CHECK_EQUAL(filter.median(), 18);

    filter.input(0); // [0 3 7 18 30]
    BOOST_CHECK_EQUAL(filter.median(), 7);
}

static const unsigned char ParseHex_expected[65] = {
    0x04, 0x67, 0x8a, 0xfd, 0xb0, 0xfe, 0x55, 0x48, 0x27, 0x19, 0x67, 0xf1, 0xa6, 0x71, 0x30, 0xb7, 
    0x10, 0x5c, 0xd6, 0xa8, 0x28, 0xe0, 0x39, 0x09, 0xa6, 0x79, 0x62, 0xe0, 0xea, 0x1f, 0x61, 0xde, 
    0xb6, 0x49, 0xf6, 0xbc, 0x3f, 0x4c, 0xef, 0x38, 0xc4, 0xf3, 0x55, 0x04, 0xe5, 0x1e, 0xc1, 0x12, 
    0xde, 0x5c, 0x38, 0x4d, 0xf7, 0xba, 0x0b, 0x8d, 0x57, 0x8a, 0x4c, 0x70, 0x2b, 0x6b, 0xf1, 0x1d, 
    0x5f
};
BOOST_AUTO_TEST_CASE(util_ParseHex)
{
    std::vector<unsigned char> result;
    std::vector<unsigned char> expected(ParseHex_expected, ParseHex_expected + sizeof(ParseHex_expected));
    // Basic test vector
    result = ParseHex("04678afdb0fe5548271967f1a67130b7105cd6a828e03909a67962e0ea1f61deb649f6bc3f4cef38c4f35504e51ec112de5c384df7ba0b8d578a4c702b6bf11d5f");
    BOOST_CHECK_EQUAL_COLLECTIONS(result.begin(), result.end(), expected.begin(), expected.end());

    // Spaces between bytes must be supported
    result = ParseHex("12 34 56 78");
    BOOST_CHECK(result.size() == 4 && result[0] == 0x12 && result[1] == 0x34 && result[2] == 0x56 && result[3] == 0x78);

    // Stop parsing at invalid value
    result = ParseHex("1234 invalid 1234");
    BOOST_CHECK(result.size() == 2 && result[0] == 0x12 && result[1] == 0x34);
}

BOOST_AUTO_TEST_CASE(util_HexStr)
{
    BOOST_CHECK_EQUAL(
        HexStr(ParseHex_expected, ParseHex_expected + sizeof(ParseHex_expected)),
        "04678afdb0fe5548271967f1a67130b7105cd6a828e03909a67962e0ea1f61deb649f6bc3f4cef38c4f35504e51ec112de5c384df7ba0b8d578a4c702b6bf11d5f");

    BOOST_CHECK_EQUAL(
        HexStr(ParseHex_expected, ParseHex_expected + 5, true),
        "04 67 8a fd b0");

    BOOST_CHECK_EQUAL(
        HexStr(ParseHex_expected, ParseHex_expected, true),
        "");

    std::vector<unsigned char> ParseHex_vec(ParseHex_expected, ParseHex_expected + 5);

    BOOST_CHECK_EQUAL(
        HexStr(ParseHex_vec, true),
        "04 67 8a fd b0");
}


BOOST_AUTO_TEST_CASE(util_DateTimeStrFormat)
{
    BOOST_CHECK_EQUAL(DateTimeStrFormat("%x %H:%M:%S", 0), "01/01/70 00:00:00");
    BOOST_CHECK_EQUAL(DateTimeStrFormat("%x %H:%M:%S", 0x7FFFFFFF), "01/19/38 03:14:07");
    // Formats used within Bitcoin
    BOOST_CHECK_EQUAL(DateTimeStrFormat("%x %H:%M:%S", 1317425777), "09/30/11 23:36:17");
    BOOST_CHECK_EQUAL(DateTimeStrFormat("%x %H:%M", 1317425777), "09/30/11 23:36");
}

BOOST_AUTO_TEST_CASE(util_ParseParameters)
{
    const char *argv_test[] = {"-ignored", "-a", "-b", "-ccc=argument", "-ccc=multiple", "f", "-d=e"};

    ParseParameters(0, (char**)argv_test);
    BOOST_CHECK(mapArgs.empty() && mapMultiArgs.empty());

    ParseParameters(1, (char**)argv_test);
    BOOST_CHECK(mapArgs.empty() && mapMultiArgs.empty());

    ParseParameters(5, (char**)argv_test);
    // expectation: -ignored is ignored (program name argument), 
    // -a, -b and -ccc end up in map, -d ignored because it is after
    // a non-option argument (non-GNU option parsing)
    BOOST_CHECK(mapArgs.size() == 3 && mapMultiArgs.size() == 3);
    BOOST_CHECK(mapArgs.count("-a") && mapArgs.count("-b") && mapArgs.count("-ccc") 
                && !mapArgs.count("f") && !mapArgs.count("-d"));
    BOOST_CHECK(mapMultiArgs.count("-a") && mapMultiArgs.count("-b") && mapMultiArgs.count("-ccc") 
                && !mapMultiArgs.count("f") && !mapMultiArgs.count("-d"));

    BOOST_CHECK(mapArgs["-a"] == "" && mapArgs["-ccc"] == "multiple");
    BOOST_CHECK(mapMultiArgs["-ccc"].size() == 2);
}

BOOST_AUTO_TEST_CASE(util_GetArg)
{
    mapArgs.clear();
    mapArgs["strtest1"] = "string...";
    // strtest2 undefined on purpose
    mapArgs["inttest1"] = "12345";
    mapArgs["inttest2"] = "81985529216486895";
    // inttest3 undefined on purpose
    mapArgs["booltest1"] = "";
    // booltest2 undefined on purpose
    mapArgs["booltest3"] = "0";
    mapArgs["booltest4"] = "1";

    BOOST_CHECK_EQUAL(GetArg("strtest1", "default"), "string...");
    BOOST_CHECK_EQUAL(GetArg("strtest2", "default"), "default");
    BOOST_CHECK_EQUAL(GetArg("inttest1", -1), 12345);
    BOOST_CHECK_EQUAL(GetArg("inttest2", -1), 81985529216486895LL);
    BOOST_CHECK_EQUAL(GetArg("inttest3", -1), -1);
    BOOST_CHECK_EQUAL(GetBoolArg("booltest1"), true);
    BOOST_CHECK_EQUAL(GetBoolArg("booltest2"), false);
    BOOST_CHECK_EQUAL(GetBoolArg("booltest3"), false);
    BOOST_CHECK_EQUAL(GetBoolArg("booltest4"), true);
}

BOOST_AUTO_TEST_CASE(util_WildcardMatch)
{
    BOOST_CHECK(WildcardMatch("127.0.0.1", "*"));
    BOOST_CHECK(WildcardMatch("127.0.0.1", "127.*"));
    BOOST_CHECK(WildcardMatch("abcdef", "a?cde?"));
    BOOST_CHECK(!WildcardMatch("abcdef", "a?cde??"));
    BOOST_CHECK(WildcardMatch("abcdef", "a*f"));
    BOOST_CHECK(!WildcardMatch("abcdef", "a*x"));
    BOOST_CHECK(WildcardMatch("", "*"));
}

BOOST_AUTO_TEST_CASE(util_FormatMoney)
{
    BOOST_CHECK_EQUAL(FormatMoney(0, false), "0.00");
    BOOST_CHECK_EQUAL(FormatMoney((COIN/10000)*123456789, false), "12345.6789");
    BOOST_CHECK_EQUAL(FormatMoney(COIN, true), "+1.00");
    BOOST_CHECK_EQUAL(FormatMoney(-COIN, false), "-1.00");
    BOOST_CHECK_EQUAL(FormatMoney(-COIN, true), "-1.00");

    BOOST_CHECK_EQUAL(FormatMoney(COIN*100000000, false), "100000000.00");
    BOOST_CHECK_EQUAL(FormatMoney(COIN*10000000, false), "10000000.00");
    BOOST_CHECK_EQUAL(FormatMoney(COIN*1000000, false), "1000000.00");
    BOOST_CHECK_EQUAL(FormatMoney(COIN*100000, false), "100000.00");
    BOOST_CHECK_EQUAL(FormatMoney(COIN*10000, false), "10000.00");
    BOOST_CHECK_EQUAL(FormatMoney(COIN*1000, false), "1000.00");
    BOOST_CHECK_EQUAL(FormatMoney(COIN*100, false), "100.00");
    BOOST_CHECK_EQUAL(FormatMoney(COIN*10, false), "10.00");
    BOOST_CHECK_EQUAL(FormatMoney(COIN, false), "1.00");
    BOOST_CHECK_EQUAL(FormatMoney(COIN/10, false), "0.10");
    BOOST_CHECK_EQUAL(FormatMoney(COIN/100, false), "0.01");
    BOOST_CHECK_EQUAL(FormatMoney(COIN/1000, false), "0.001");
    BOOST_CHECK_EQUAL(FormatMoney(COIN/10000, false), "0.0001");
    BOOST_CHECK_EQUAL(FormatMoney(COIN/100000, false), "0.00001");
    BOOST_CHECK_EQUAL(FormatMoney(COIN/1000000, false), "0.000001");
    BOOST_CHECK_EQUAL(FormatMoney(COIN/10000000, false), "0.0000001");
    BOOST_CHECK_EQUAL(FormatMoney(COIN/100000000, false), "0.00000001");

    // The lowest and the highest int64 have no sign-flipped counterpart; formatting them is not undefined
    BOOST_CHECK_EQUAL(FormatMoney(std::numeric_limits<int64>::min(), false), "-92233720368.54775808");
    BOOST_CHECK_EQUAL(FormatMoney(std::numeric_limits<int64>::max(), false), "92233720368.54775807");
    BOOST_CHECK_EQUAL(FormatMoney(std::numeric_limits<int64>::max(), true), "+92233720368.54775807");
}

BOOST_AUTO_TEST_CASE(util_ParseMoney)
{
    int64 ret = 0;
    BOOST_CHECK(ParseMoney("0.0", ret));
    BOOST_CHECK_EQUAL(ret, 0);

    BOOST_CHECK(ParseMoney("12345.6789", ret));
    BOOST_CHECK_EQUAL(ret, (COIN/10000)*123456789);

    BOOST_CHECK(ParseMoney("100000000.00", ret));
    BOOST_CHECK_EQUAL(ret, COIN*100000000);
    BOOST_CHECK(ParseMoney("10000000.00", ret));
    BOOST_CHECK_EQUAL(ret, COIN*10000000);
    BOOST_CHECK(ParseMoney("1000000.00", ret));
    BOOST_CHECK_EQUAL(ret, COIN*1000000);
    BOOST_CHECK(ParseMoney("100000.00", ret));
    BOOST_CHECK_EQUAL(ret, COIN*100000);
    BOOST_CHECK(ParseMoney("10000.00", ret));
    BOOST_CHECK_EQUAL(ret, COIN*10000);
    BOOST_CHECK(ParseMoney("1000.00", ret));
    BOOST_CHECK_EQUAL(ret, COIN*1000);
    BOOST_CHECK(ParseMoney("100.00", ret));
    BOOST_CHECK_EQUAL(ret, COIN*100);
    BOOST_CHECK(ParseMoney("10.00", ret));
    BOOST_CHECK_EQUAL(ret, COIN*10);
    BOOST_CHECK(ParseMoney("1.00", ret));
    BOOST_CHECK_EQUAL(ret, COIN);
    BOOST_CHECK(ParseMoney("0.1", ret));
    BOOST_CHECK_EQUAL(ret, COIN/10);
    BOOST_CHECK(ParseMoney("0.01", ret));
    BOOST_CHECK_EQUAL(ret, COIN/100);
    BOOST_CHECK(ParseMoney("0.001", ret));
    BOOST_CHECK_EQUAL(ret, COIN/1000);
    BOOST_CHECK(ParseMoney("0.0001", ret));
    BOOST_CHECK_EQUAL(ret, COIN/10000);
    BOOST_CHECK(ParseMoney("0.00001", ret));
    BOOST_CHECK_EQUAL(ret, COIN/100000);
    BOOST_CHECK(ParseMoney("0.000001", ret));
    BOOST_CHECK_EQUAL(ret, COIN/1000000);
    BOOST_CHECK(ParseMoney("0.0000001", ret));
    BOOST_CHECK_EQUAL(ret, COIN/10000000);
    BOOST_CHECK(ParseMoney("0.00000001", ret));
    BOOST_CHECK_EQUAL(ret, COIN/100000000);

    // Attempted 63 bit overflow should fail
    BOOST_CHECK(!ParseMoney("92233720368.54775808", ret));

    // Shapes that are an amount: a whole part, a fraction, or both, with spaces around
    BOOST_CHECK(ParseMoney("5.", ret));
    BOOST_CHECK_EQUAL(ret, 5*COIN);
    BOOST_CHECK(ParseMoney(".5", ret));
    BOOST_CHECK_EQUAL(ret, COIN/2);
    BOOST_CHECK(ParseMoney("  7  ", ret));
    BOOST_CHECK_EQUAL(ret, 7*COIN);

    // Without a digit there is no amount: it used to be 0, so "-paytxfee=" or "-mininput=" silently meant zero
    ret = 12345;
    BOOST_CHECK(!ParseMoney("", ret));
    BOOST_CHECK(!ParseMoney(" ", ret));
    BOOST_CHECK(!ParseMoney(".", ret));
    BOOST_CHECK(!ParseMoney(" . ", ret));
    BOOST_CHECK(!ParseMoney("-", ret));
    BOOST_CHECK(!ParseMoney("abc", ret));
    BOOST_CHECK(!ParseMoney("1.2.3", ret));
    BOOST_CHECK(!ParseMoney("1 2", ret));
    BOOST_CHECK(!ParseMoney("\xe9", ret));  // a byte of 0x80 or more
    BOOST_CHECK(!ParseMoney("1\xa0", ret)); // and after the digits
    BOOST_CHECK_EQUAL(ret, 12345);           // a refusal does not touch the result
}

BOOST_AUTO_TEST_CASE(util_IsHex)
{
    BOOST_CHECK(IsHex("00"));
    BOOST_CHECK(IsHex("00112233445566778899aabbccddeeffAABBCCDDEEFF"));
    BOOST_CHECK(IsHex("ff"));
    BOOST_CHECK(IsHex("FF"));

    BOOST_CHECK(!IsHex(""));
    BOOST_CHECK(!IsHex("0"));
    BOOST_CHECK(!IsHex("a"));
    BOOST_CHECK(!IsHex("eleven"));
    BOOST_CHECK(!IsHex("00xx00"));
    BOOST_CHECK(!IsHex("0x0000"));
}

BOOST_AUTO_TEST_CASE(util_StringHelpers)
{
    BOOST_CHECK_EQUAL(ToLower("HeLLo-World"), "hello-world");
    BOOST_CHECK_EQUAL(ToLower(""), "");

    BOOST_CHECK_EQUAL(TrimString("  hi \t\r\n"), "hi");
    BOOST_CHECK_EQUAL(TrimString("no-trim"), "no-trim");
    BOOST_CHECK_EQUAL(TrimString("   "), "");
    BOOST_CHECK_EQUAL(TrimString(""), "");

    BOOST_CHECK(IStartsWith("corgicoin:abc", "corgicoin:"));
    BOOST_CHECK(IStartsWith("CORGICOIN:abc", "corgicoin:"));
    BOOST_CHECK(IStartsWith("CorgiCoin:", "corgicoin:"));
    BOOST_CHECK(!IStartsWith("bitcoin:abc", "corgicoin:"));
    BOOST_CHECK(!IStartsWith("corg", "corgicoin:"));
}

BOOST_AUTO_TEST_CASE(util_ParseCommandLine)
{
    using V = std::vector<std::string>;

    BOOST_CHECK(ParseCommandLine("") == V{});
    BOOST_CHECK((ParseCommandLine("getinfo") == V{"getinfo"}));
    BOOST_CHECK((ParseCommandLine("sendto addr 1.0") == V{"sendto", "addr", "1.0"}));

    // Quoted section kept whole, quotes stripped
    BOOST_CHECK((ParseCommandLine("cmd \"hello world\"") == V{"cmd", "hello world"}));
    // Backslash escapes the next char
    BOOST_CHECK((ParseCommandLine("cmd a\\ b") == V{"cmd", "a b"}));
    BOOST_CHECK((ParseCommandLine("cmd \\\"quoted\\\"") == V{"cmd", "\"quoted\""}));
    // Consecutive separators yield empty tokens (as boost did)
    BOOST_CHECK((ParseCommandLine("a  b") == V{"a", "", "b"}));

    // Malformed input throws (preserving the old parse-error path)
    BOOST_CHECK_THROW(ParseCommandLine("bad\\"), std::runtime_error);
    BOOST_CHECK_THROW(ParseCommandLine("\"unterminated"), std::runtime_error);
}


BOOST_AUTO_TEST_CASE(rand_bytes_checked)
{
    unsigned char a[32] = {0}, b[32] = {0}, zero[32] = {0};
    BOOST_CHECK(GetRandBytesChecked(a, sizeof(a)));
    BOOST_CHECK(GetRandBytesChecked(b, sizeof(b)));
    BOOST_CHECK(memcmp(a, zero, sizeof(a)) != 0);
    BOOST_CHECK(memcmp(a, b, sizeof(a)) != 0);
    GetRandBytes(a, sizeof(a)); // must not abort while the generator works
    BOOST_CHECK(memcmp(a, zero, sizeof(a)) != 0);
}

BOOST_AUTO_TEST_CASE(timing_resistant_equal)
{
    BOOST_CHECK(TimingResistantEqual("", ""));
    BOOST_CHECK(TimingResistantEqual("user:password", "user:password"));
    BOOST_CHECK(!TimingResistantEqual("user:password", "user:passworD"));   // last character
    BOOST_CHECK(!TimingResistantEqual("user:password", "Xser:password"));   // first character
    BOOST_CHECK(!TimingResistantEqual("user:password", "user:passwor"));    // shorter
    BOOST_CHECK(!TimingResistantEqual("user:password", "user:password!"));  // longer
    BOOST_CHECK(!TimingResistantEqual("", "x"));
    BOOST_CHECK(!TimingResistantEqual("x", ""));
    // embedded NULs, which a C-string compare would stop at
    BOOST_CHECK(!TimingResistantEqual(std::string("ab\0c", 4), std::string("ab\0d", 4)));
    BOOST_CHECK(!TimingResistantEqual(std::string("ab\0", 3), "ab"));
    BOOST_CHECK(TimingResistantEqual(std::string("\xff\x80", 2), std::string("\xff\x80", 2)));
}

// An inventory item of a type this node does not know is printed (with -debug, for every item of a peer's message) and
// must not throw while it is.
BOOST_AUTO_TEST_CASE(inv_tostring_does_not_throw_on_an_unknown_type)
{
    CInv unknown(99, GetRandHash());
    std::string str;
    BOOST_CHECK_NO_THROW(str = unknown.ToString());
    BOOST_CHECK_EQUAL(str.substr(0, 11), "unknown(99)");
    CInv tx(1, GetRandHash());
    BOOST_CHECK_EQUAL(tx.ToString().substr(0, 3), "tx ");
}

// Peers must not be able to move our clock by more than MAX_TIME_OFFSET. AddTimeData keeps its samples in process-wide
// state (and ignores a second sample from the same address), so this is one sequence in one test.
BOOST_AUTO_TEST_CASE(peer_time_offset_is_capped_and_keeps_updating)
{
    int nPeer = 0;
    auto Feed = [&](int64 nOffset) {
        // a distinct address for every sample
        CNetAddr addr(strprintf("10.99.%d.%d", nPeer / 250, 1 + nPeer % 250));
        nPeer++;
        AddTimeData(addr, GetTime() + nOffset);
    };

    // four peers that agree we are 34 minutes behind (five samples with the filter's own 0): beyond the cap, so ignored
    for (int i = 0; i < 4; i++)
        Feed(-34 * 60);
    BOOST_CHECK_EQUAL(GetTimeOffset(), 0);

    // fill the filter far past its 200 samples with peers that are 60 s ahead: the median must follow them, and go on
    // following them (it used to stop updating once the filter was full)
    for (int i = 0; i < 260; i++)
        Feed(60);
    BOOST_CHECK(GetTimeOffset() >= 55 && GetTimeOffset() <= 65);

    // then peers that are 100 s behind take over: still inside the cap, so the offset moves to them
    for (int i = 0; i < 260; i++)
        Feed(-100);
    BOOST_CHECK(GetTimeOffset() >= -105 && GetTimeOffset() <= -95);

    // and a flood of peers far outside the cap does not move it past MAX_TIME_OFFSET
    for (int i = 0; i < 260; i++)
        Feed(3 * 3600);
    BOOST_CHECK(abs64(GetTimeOffset()) <= MAX_TIME_OFFSET);

    // and so does a flood of peers whose time makes the sample the lowest int64 there is: abs64 of that is negative, which got
    // past the cap, and the offset became the median, INT64_MIN. (Our own time is fixed here: the sample is nTime minus it, so the
    // peers' time is the lowest int64 plus ours.)
    const int64 nNow = 1700000000;
    SetMockTime(nNow);
    for (int64 nPeerTime : {std::numeric_limits<int64>::min() + nNow, std::numeric_limits<int64>::min(), std::numeric_limits<int64>::max()})
    {
        for (int i = 0; i < 260; i++)
        {
            CNetAddr addr(strprintf("10.99.%d.%d", nPeer / 250, 1 + nPeer % 250));
            nPeer++;
            AddTimeData(addr, nPeerTime);
        }
        BOOST_CHECK(abs64(GetTimeOffset()) <= MAX_TIME_OFFSET);
    }
    SetMockTime(0);
}

// -logips: public IPv4 addresses are masked, nothing else is touched
BOOST_AUTO_TEST_CASE(log_ip_masking)
{
    // a public address, with and without a port, anywhere in a line
    BOOST_CHECK_EQUAL(MaskLogIPs("accepted connection 8.8.8.8"), "accepted connection [ip]");
    BOOST_CHECK_EQUAL(MaskLogIPs("accepted connection 203.0.113.9:62556 ok"), "accepted connection [ip] ok");
    BOOST_CHECK_EQUAL(MaskLogIPs("a 1.2.3.4, b 5.6.7.8."), "a [ip], b [ip].");
    // private and loopback ranges stay: they say nothing about a person
    BOOST_CHECK_EQUAL(MaskLogIPs("peer 127.0.0.1:62556"), "peer 127.0.0.1:62556");
    BOOST_CHECK_EQUAL(MaskLogIPs("peer 10.1.2.3 192.168.0.7 172.16.5.5 172.31.1.1 169.254.9.9"),
                      "peer 10.1.2.3 192.168.0.7 172.16.5.5 172.31.1.1 169.254.9.9");
    BOOST_CHECK_EQUAL(MaskLogIPs("peer 172.32.0.1"), "peer [ip]");
    // version numbers, hashes and other dotted numbers are not addresses
    BOOST_CHECK_EQUAL(MaskLogIPs("CorgiCoin version v4.8.0.0-180-g94d88f7"), "CorgiCoin version v4.8.0.0-180-g94d88f7");
    BOOST_CHECK_EQUAL(MaskLogIPs("OpenSSL 3.5.9 and Berkeley DB 5.3.28"), "OpenSSL 3.5.9 and Berkeley DB 5.3.28");
    BOOST_CHECK_EQUAL(MaskLogIPs("number 1.2.3.4.5 here"), "number 1.2.3.4.5 here");
    BOOST_CHECK_EQUAL(MaskLogIPs("300.1.2.3 and 1.2.3.999"), "300.1.2.3 and 1.2.3.999");
    BOOST_CHECK_EQUAL(MaskLogIPs("hash 12345678.9.9.9"), "hash 12345678.9.9.9");
    BOOST_CHECK_EQUAL(MaskLogIPs("no address here, 12:34:56"), "no address here, 12:34:56");
    BOOST_CHECK_EQUAL(MaskLogIPs(""), "");
}

// -logformat=json: a line becomes one valid JSON object, whatever is in it
BOOST_AUTO_TEST_CASE(log_json_line)
{
    BOOST_CHECK_EQUAL(LogLineToJson("hello", 0), "{\"time\":\"1970-01-01T00:00:00Z\",\"msg\":\"hello\"}");
    BOOST_CHECK_EQUAL(LogLineToJson("say \"hi\" \\ tab\there", 0),
                      "{\"time\":\"1970-01-01T00:00:00Z\",\"msg\":\"say \\\"hi\\\" \\\\ tab\\there\"}");
    BOOST_CHECK_EQUAL(LogLineToJson(std::string("a\x01" "b", 3), 0), "{\"time\":\"1970-01-01T00:00:00Z\",\"msg\":\"a\\u0001b\"}");
}

BOOST_AUTO_TEST_SUITE_END()
