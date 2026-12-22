/* CD-Text from cue sheets, read back through a decoder written from MMC-3 Annex J. The platform
   stubs are shared with cdrom_mcn_test.cpp, which is linked into the same test binary. */
#include <gtest/gtest.h>
#include <algorithm>
#include <array>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <utility>
#include <vector>
extern "C" {
#include <86box/86box.h>
#include <86box/timer.h>
#include <86box/cdrom.h>
#include <86box/cdrom_image.h>
}

namespace {
using Pack = std::array<uint8_t, 18>;

/* X^16 + X^12 + X^5 + 1, all bits inverted. */
uint16_t
packCrc(const Pack &pack)
{
    uint16_t crc = 0;
    for (int i = 0; i < 16; i++) {
        crc ^= pack[i] << 8;
        for (int j = 0; j < 8; j++)
            crc = (crc & 0x8000) ? ((crc << 1) ^ 0x1021) : (crc << 1);
    }
    return ~crc;
}

/* The three size information packs of Sony's sample, from libburn's cdtext.txt. */
const Pack kSony[3] = {
    { 0x8f, 0x00, 0x2a, 0x00, 0x01, 0x01, 0x03, 0x00, 0x06, 0x05, 0x04, 0x05, 0x07, 0x06, 0x01, 0x02, 0x48, 0x65 },
    { 0x8f, 0x01, 0x2b, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x06, 0x03, 0x2c, 0x00, 0x00, 0x00, 0xc0, 0x20 },
    { 0x8f, 0x02, 0x2c, 0x00, 0x00, 0x00, 0x00, 0x00, 0x09, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x11, 0x45 }
};

struct Text {
    int                                        charset   = -1;
    int                                        language  = -1;
    int                                        first     = -1;
    int                                        last      = -1;
    int                                        packs     = 0;
    std::map<std::pair<int, int>, std::string> strings; /* by pack type and track */

    std::string at(int type, int track) const
    {
        const auto it = strings.find({ type, track });
        return (it == strings.end()) ? "(none)" : it->second;
    }
};

class CdTextTest : public ::testing::Test {
protected:
    cdrom_t               dev {};
    std::filesystem::path dir;

    void SetUp() override
    {
        dir = std::filesystem::temp_directory_path() /
              ("86box-cdtext-" + std::to_string(reinterpret_cast<uintptr_t>(this)));
        std::filesystem::create_directories(dir);
        std::ofstream data(dir / "track.bin", std::ios::binary);
        data.seekp(200 * 2352 - 1);
        data.put(0);
        dev.bus_type = CDROM_BUS_ATAPI;
        cdrom_global_init(); /* CRC table */
    }

    void TearDown() override
    {
        close();
        std::filesystem::remove_all(dir);
    }

    void close()
    {
        if (dev.local)
            dev.ops->close(dev.local);
        dev.local = nullptr;
        dev.ops   = nullptr;
    }

    void write(const std::string &name, const std::string &data)
    {
        std::ofstream out(dir / name, std::ios::binary);
        out << data;
    }

    /* Opens a sheet made of the lines for the disc, and those for each track. */
    bool open(const std::string &disc, const std::vector<std::string> &tracks, int first = 1)
    {
        std::string cue = disc + "\r\nFILE \"track.bin\" BINARY\r\n";
        int         n   = first;

        close();
        for (const auto &track : tracks) {
            char buf[64];
            std::snprintf(buf, sizeof(buf), "  TRACK %02d AUDIO\r\n", n);
            cue += buf + track;
            std::snprintf(buf, sizeof(buf), "\r\n    INDEX 01 00:00:%02d\r\n", n - first);
            /* More than 75 tracks need the seconds. */
            if ((n - first) >= 75)
                std::snprintf(buf, sizeof(buf), "\r\n    INDEX 01 00:01:%02d\r\n", n - first - 75);
            cue += buf;
            n++;
        }
        write("disc.cue", cue);
        dev.local = image_open(&dev, (dir / "disc.cue").string().c_str());
        return dev.local != nullptr;
    }

    std::vector<uint8_t> read(int max_len = 65535, int *ret = nullptr)
    {
        std::vector<uint8_t> b(65536, 0xa5);
        const int            len = cdrom_read_cdtext(&dev, b.data(), max_len);
        if (ret)
            *ret = len;
        b.resize((len < 0) ? 0 : len);
        return b;
    }

    /* Decodes the only block, checking everything a player could rely on. */
    Text decode()
    {
        Text                 text;
        std::vector<uint8_t> b = read();
        std::vector<Pack>    packs;

        if (b.empty())
            return text;
        EXPECT_EQ((b[0] << 8) | b[1], (int) b.size() - 2);
        EXPECT_EQ(b[2], 0);
        EXPECT_EQ(b[3], 0);
        EXPECT_EQ((b.size() - 4) % 18, 0u);
        for (size_t i = 4; i < b.size(); i += 18) {
            Pack pack;
            std::copy_n(&b[i], 18, pack.begin());
            packs.push_back(pack);
        }
        text.packs = (int) packs.size();
        EXPECT_GE(packs.size(), 4u);
        EXPECT_LE(packs.size(), 255u);

        std::vector<uint8_t> info;
        std::array<int, 16>  count {};
        for (size_t i = packs.size() - 3; i < packs.size(); i++) {
            EXPECT_EQ(packs[i][0], 0x8f);
            EXPECT_EQ(packs[i][1], i + 3 - packs.size());
            EXPECT_EQ(packs[i][3], 0);
            info.insert(info.end(), &packs[i][4], &packs[i][16]);
        }
        text.charset   = info[0];
        text.first     = info[1];
        text.last      = info[2];
        text.language  = info[28];
        const size_t w = (text.charset == 0x80) ? 2 : 1;
        EXPECT_EQ(info[20], packs.size() - 1);

        int         type  = 0;
        int         track = 0;
        std::string cur;
        std::string prev;
        size_t      started = 0; /* pack */
        for (size_t i = 0; i < packs.size(); i++) {
            const Pack &p = packs[i];
            EXPECT_EQ((p[16] << 8) | p[17], packCrc(p));
            EXPECT_EQ(p[2], i);
            count[p[0] - 0x80]++;
            EXPECT_GE(p[0], type);
            if (p[0] == 0x8f)
                continue;
            EXPECT_EQ(p[3] & 0xf0, (w == 2) ? 0x80 : 0x00);
            if (p[0] != type) {
                /* Every track has a string of each type. */
                if (type) {
                    EXPECT_GT(track, text.last);
                }
                EXPECT_TRUE(cur.empty());
                EXPECT_TRUE((p[1] == 0) || (p[1] == text.first));
                type  = p[0];
                track = p[1];
            }
            if (track <= text.last) {
                EXPECT_EQ(p[1], track);
            }
            const size_t pos = (!cur.empty() && ((started + 1) < i)) ? 15 : (cur.size() / w);
            EXPECT_EQ(p[3] & 0x0f, pos) << "pack " << i;
            for (size_t j = 0; j < 12; j += w) {
                const std::string c(reinterpret_cast<const char *>(&p[4 + j]), w);
                if (track > text.last) {
                    EXPECT_EQ(c, std::string(w, '\0')) << "padding";
                    continue;
                }
                if (c != std::string(w, '\0')) {
                    if (cur.empty())
                        started = i;
                    cur += c;
                    continue;
                }
                EXPECT_LT(cur.size() + w, 160u);
                if (cur == std::string(w, '\t')) {
                    EXPECT_GT(track, text.first);
                    cur = prev;
                }
                text.strings[{ type, track }] = cur;
                prev                          = cur;
                cur.clear();
                track = track ? (track + 1) : text.first;
            }
        }
        EXPECT_GT(track, text.last);
        for (int i = 0; i < 16; i++)
            EXPECT_EQ(info[4 + i], count[i]) << "type " << i;
        return text;
    }
};

TEST(CdTextCrc, MatchesSonySample)
{
    for (const auto &pack : kSony)
        EXPECT_EQ((pack[16] << 8) | pack[17], packCrc(pack));
}

TEST_F(CdTextTest, SheetWithoutTextsHasNone)
{
    ASSERT_TRUE(open("REM GENRE Rock\r\nCATALOG 0123456789012", { "    ISRC USABC1234567", "    TITLE \"\"" }));
    int ret;
    read(65535, &ret);
    EXPECT_EQ(ret, -1);
}

TEST_F(CdTextTest, AllTextTypes)
{
    ASSERT_TRUE(open("TITLE \"Album\"\r\nPERFORMER \"P0\"\r\nSONGWRITER \"S0\"\r\nCOMPOSER \"C0\"\r\n"
                     "ARRANGER \"A0\"\r\nMESSAGE \"M0\"",
                     { "    TITLE \"First\"\r\n    PERFORMER \"P1\"\r\n    SONGWRITER \"S1\"\r\n"
                       "    COMPOSER \"C1\"\r\n    ARRANGER \"A1\"\r\n    MESSAGE \"M1\"",
                       "    TITLE \"Second\"" }));
    const Text t = decode();
    EXPECT_EQ(t.charset, 0x00);
    EXPECT_EQ(t.language, 0x09);
    EXPECT_EQ(t.first, 1);
    EXPECT_EQ(t.last, 2);
    EXPECT_EQ(t.at(0x80, 0), "Album");
    EXPECT_EQ(t.at(0x80, 1), "First");
    EXPECT_EQ(t.at(0x80, 2), "Second");
    const char *names = "PSCA";
    for (int i = 0; i < 4; i++) {
        EXPECT_EQ(t.at(0x81 + i, 0), std::string(1, names[i]) + "0");
        EXPECT_EQ(t.at(0x81 + i, 1), std::string(1, names[i]) + "1");
        /* The people credited for the disc made this track too. */
        EXPECT_EQ(t.at(0x81 + i, 2), std::string(1, names[i]) + "0");
    }
    EXPECT_EQ(t.at(0x85, 1), "M1");
    EXPECT_EQ(t.at(0x85, 2), "");
}

TEST_F(CdTextTest, HeaderReadReturnsFullLength)
{
    ASSERT_TRUE(open("TITLE \"An album with a title that needs a few packs\"", { "" }));
    const auto all = read();
    int        ret;
    const auto header = read(4, &ret);
    EXPECT_EQ(ret, 4);
    EXPECT_EQ((header[0] << 8) | header[1], (int) all.size() - 2);
    EXPECT_EQ(read(30), std::vector<uint8_t>(all.begin(), all.begin() + 30));
}

TEST_F(CdTextTest, DiscWithoutTextOfATypeStartsAtTheFirstTrack)
{
    ASSERT_TRUE(open("TITLE \"Album\"", { "    PERFORMER \"One\"", "    PERFORMER \"Two\"" }));
    const Text t = decode();
    EXPECT_EQ(t.at(0x81, 0), "(none)");
    EXPECT_EQ(t.at(0x81, 1), "One");
    EXPECT_EQ(t.at(0x81, 2), "Two");
}

TEST_F(CdTextTest, FirstTrackOtherThanOne)
{
    ASSERT_TRUE(open("TITLE \"Album\"", { "    TITLE \"Five\"", "    TITLE \"Six\"" }, 5));
    const Text t = decode();
    EXPECT_EQ(t.first, 5);
    EXPECT_EQ(t.last, 6);
    EXPECT_EQ(t.at(0x80, 5), "Five");
    EXPECT_EQ(t.at(0x80, 6), "Six");
}

TEST_F(CdTextTest, StringLengthsAroundPackBoundaries)
{
    for (int len = 1; len <= 40; len++) {
        SCOPED_TRACE(len);
        const std::string a(len, 'a');
        const std::string b(41 - len, 'b');
        ASSERT_TRUE(open("TITLE \"" + a + "\"", { "    TITLE \"" + b + "\"", "    TITLE \"c\"" }));
        const Text t = decode();
        EXPECT_EQ(t.at(0x80, 0), a);
        EXPECT_EQ(t.at(0x80, 1), b);
        EXPECT_EQ(t.at(0x80, 2), "c");
    }
}

TEST_F(CdTextTest, Quoting)
{
    ASSERT_TRUE(open("TITLE Several unquoted words  ",
                     { "    TITLE \"The 7\" Mix\"", "\tTITLE\t\"  Unterminated", "    title \"Lower\"" }));
    const Text t = decode();
    EXPECT_EQ(t.at(0x80, 0), "Several unquoted words");
    EXPECT_EQ(t.at(0x80, 1), "The 7\" Mix");
    EXPECT_EQ(t.at(0x80, 2), "  Unterminated");
    EXPECT_EQ(t.at(0x80, 3), "Lower");
}

TEST_F(CdTextTest, Latin1)
{
    /* The same texts in UTF-8, with typographic punctuation, and in Windows-1252. */
    const std::string expected[] = { "Caf\xe9 d'\xe9t\xe9", "\"It's\" - D\xe9sir\xe9" "e...", "\xc9l\xe8ve" };
    ASSERT_TRUE(open("TITLE \"Caf\u00e9 d\u2019\u00e9t\u00e9\"",
                     { "    TITLE \"\u201cIt\u2019s\u201d \u2013 D\u00e9sir\u00e9e\u2026\"", "    TITLE \"\u00c9l\u00e8ve\"" }));
    Text t = decode();
    for (int i = 0; i < 3; i++)
        EXPECT_EQ(t.at(0x80, i), expected[i]);
    EXPECT_EQ(t.charset, 0x00);
    ASSERT_TRUE(open("TITLE \"Caf\xe9 d\x92\xe9t\xe9\"",
                     { "    TITLE \"\x93It\x92s\x94 \x96 D\xe9sir\xe9" "e\x85\"", "    TITLE \"\xc9l\xe8ve\"" }));
    t = decode();
    for (int i = 0; i < 3; i++)
        EXPECT_EQ(t.at(0x80, i), expected[i]);
    EXPECT_EQ(t.charset, 0x00);
}

TEST_F(CdTextTest, AccentsThatPassForShiftJisAreNotJapanese)
{
    ASSERT_TRUE(open("TITLE \"r\xe9p\xe9t\xe9" "e\"", { "    TITLE \"D\xe9sir\xe9" "e\"" }));
    const Text t = decode();
    EXPECT_EQ(t.charset, 0x00);
    EXPECT_EQ(t.at(0x80, 0), "r\xe9p\xe9t\xe9" "e");
}

/* "きっとエンゲージ (Mix)" and "這いよれ", as they go on the disc. */
const std::string kEngage = "\x82\xab\x82\xc1\x82\xc6\x83\x47\x83\x93\x83\x51\x81\x5b\x83\x57"
                            "\x81\x40\x81\x69\x82\x6c\x82\x89\x82\x98\x81\x6a";
const std::string kHaiyore = "\x94\x87\x82\xa2\x82\xe6\x82\xea";

TEST_F(CdTextTest, JapaneseUtf8)
{
    for (const char *bom : { "", "\xef\xbb\xbf" }) {
        ASSERT_TRUE(open(std::string(bom) + "TITLE \"きっとエンゲージ (Mix)\"",
                         { "    TITLE \"這いよれ\"\r\n    PERFORMER \"Ray\"", "    TITLE \"~\u301c-\u2212'\"\"" }));
        const Text t = decode();
        EXPECT_EQ(t.charset, 0x80);
        EXPECT_EQ(t.language, 0x69);
        EXPECT_EQ(t.at(0x80, 0), kEngage);
        EXPECT_EQ(t.at(0x80, 1), kHaiyore);
        EXPECT_EQ(t.at(0x80, 2), "\x81\x60\x81\x60\x81\x7c\x81\x7c\x81\x66\x81\x68");
        EXPECT_EQ(t.at(0x81, 1), "\x82\x71\x82\x81\x82\x99");
        EXPECT_EQ(t.at(0x81, 2), "");
    }
}

TEST_F(CdTextTest, JapaneseShiftJis)
{
    ASSERT_TRUE(open("TITLE \"\x82\xab\x82\xc1\x82\xc6\x83\x47\x83\x93\x83\x51\x81\x5b\x83\x57 (Mix)\"",
                     { "    TITLE \"" + kHaiyore + "\"" }));
    const Text t = decode();
    EXPECT_EQ(t.charset, 0x80);
    EXPECT_EQ(t.at(0x80, 0), kEngage);
    EXPECT_EQ(t.at(0x80, 1), kHaiyore);
}

TEST_F(CdTextTest, HalfWidthKatakana)
{
    /* ニャル子 and ガパヴ, in UTF-8 and Shift-JIS. */
    const std::string expected = "\x83\x6a\x83\x83\x83\x8b\x8e\x71\x83\x4b\x83\x70\x83\x94";
    ASSERT_TRUE(open("TITLE \"ﾆｬﾙ子ｶﾞﾊﾟｳﾞ\"", { "" }));
    EXPECT_EQ(decode().at(0x80, 0), expected);
    ASSERT_TRUE(open("TITLE \"\xc6\xac\xd9\x8e\x71\xb6\xde\xca\xdf\xb3\xde\"", { "    TITLE \"" + kHaiyore + "\"" }));
    EXPECT_EQ(decode().at(0x80, 0), expected);
}

TEST_F(CdTextTest, UnencodableCharacters)
{
    /* Korean isn't in either character set, so this takes the one all players support. */
    ASSERT_TRUE(open("TITLE \"a한b\"", { "" }));
    Text t = decode();
    EXPECT_EQ(t.charset, 0x00);
    EXPECT_EQ(t.at(0x80, 0), "a?b");
    ASSERT_TRUE(open("TITLE \"這いé\"", { "" }));
    t = decode();
    EXPECT_EQ(t.charset, 0x80);
    EXPECT_EQ(t.at(0x80, 0), "\x94\x87\x82\xa2\x82\x85");
}

TEST_F(CdTextTest, LongStringsAreCutAtACharacter)
{
    std::string kana;
    for (int i = 0; i < 1000; i++)
        kana += "あ";
    ASSERT_TRUE(open("TITLE \"" + std::string(3000, 'x') + "\"", { "    TITLE \"y\"" }));
    EXPECT_EQ(decode().at(0x80, 0), std::string(158, 'x'));
    ASSERT_TRUE(open("TITLE \"" + kana + "\"", { "    TITLE \"y\"" }));
    const Text t = decode();
    EXPECT_EQ(t.at(0x80, 0).size(), 156u);
    EXPECT_EQ(t.at(0x80, 1), "\x82\x99");
}

TEST_F(CdTextTest, RepeatedStringsAreOnlyReplacedToFit)
{
    std::vector<std::string> tracks;
    for (int i = 1; i <= 99; i++)
        tracks.push_back("    TITLE \"Song number " + std::to_string(i) + "\"\r\n    PERFORMER \"The Same Performer\"");
    ASSERT_TRUE(open("TITLE \"Album\"", tracks));
    Text t = decode();
    EXPECT_EQ(t.last, 99);
    for (int i = 1; i <= 99; i++) {
        EXPECT_EQ(t.at(0x80, i), "Song number " + std::to_string(i));
        EXPECT_EQ(t.at(0x81, i), "The Same Performer");
    }
    tracks.resize(2);
    ASSERT_TRUE(open("TITLE \"Album\"", tracks));
    const auto b = read();
    for (size_t i = 4; b[i] != 0x8f; i += 18)
        EXPECT_EQ(std::count(&b[i + 4], &b[i + 16], '\t'), 0);
    t = decode();
    EXPECT_EQ(t.at(0x81, 2), "The Same Performer");
}

TEST_F(CdTextTest, FullestDiscStillFits)
{
    std::vector<std::string> tracks;
    for (int i = 1; i <= 99; i++) {
        std::string track;
        for (const char *command : { "TITLE", "PERFORMER", "SONGWRITER", "COMPOSER", "ARRANGER", "MESSAGE" })
            track += std::string("    ") + command + " \"" + std::to_string(i) + "これはとても長い文字列です\"\r\n";
        tracks.push_back(track);
    }
    ASSERT_TRUE(open("TITLE \"Album\"", tracks));
    const Text t = decode();
    EXPECT_EQ(t.charset, 0x80);
    EXPECT_EQ(t.last, 99);
    EXPECT_FALSE(t.at(0x85, 99).empty());
}

std::string
samplePacks()
{
    std::string s;
    for (const auto &pack : kSony)
        s.append(pack.begin(), pack.end());
    return s;
}

TEST_F(CdTextTest, CdTextFile)
{
    const std::string packs = samplePacks();
    /* Bare, as CDRWIN writes it, and as cdrecord does. */
    for (const auto &data : { packs, packs + std::string(1, '\0'), std::string("\0\x38\0\0", 4) + packs }) {
        write("disc.cdt", data);
        ASSERT_TRUE(open("CDTEXTFILE \"disc.cdt\"\r\nTITLE \"Ignored\"", { "" }));
        const auto b = read();
        ASSERT_EQ(b.size(), 58u);
        EXPECT_EQ(std::string(b.begin() + 4, b.end()), packs);
        EXPECT_EQ((b[0] << 8) | b[1], 56);
    }
}

TEST_F(CdTextTest, BadCdTextFileFallsBackToTheSheet)
{
    for (const auto &data : { std::string(), std::string("\0", 1), std::string(36, 'x'), samplePacks() + "xy",
                              std::string(65536, '\x80') }) {
        write("disc.cdt", data);
        ASSERT_TRUE(open("CDTEXTFILE \"disc.cdt\"\r\nTITLE \"Album\"", { "" }));
        EXPECT_EQ(decode().at(0x80, 0), "Album");
    }
    ASSERT_TRUE(open("CDTEXTFILE \"missing.cdt\"\r\nTITLE \"Album\"", { "" }));
    EXPECT_EQ(decode().at(0x80, 0), "Album");
}

TEST_F(CdTextTest, UnknownCommandIsStillRejected)
{
    EXPECT_FALSE(open("NONSENSE \"x\"\r\nTITLE \"Album\"", { "" }));
}

TEST_F(CdTextTest, BackendWithoutCdText)
{
    cdrom_ops_t ops {};
    uint8_t     b[8];
    dev.ops = &ops;
    EXPECT_EQ(cdrom_read_cdtext(&dev, b, sizeof(b)), -1);
    dev.ops = nullptr;
    EXPECT_EQ(cdrom_read_cdtext(&dev, b, sizeof(b)), -1);
}
}
