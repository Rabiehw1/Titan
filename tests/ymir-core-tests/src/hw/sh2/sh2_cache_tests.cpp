#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <ymir/media/binary_reader/binary_reader_mem.hpp>
#include <ymir/sys/saturn.hpp>

#include <algorithm>
#include <memory>
#include <string_view>
#include <vector>

namespace {

using namespace ymir;

constexpr uint32 kCacheArray = 0xC0000020;
constexpr uint32 kLowerAlias = 0x80000020;
constexpr uint32 kUpperAlias = 0x88000020;
constexpr uint32 kCacheValue = 0x12345678;
constexpr auto kWesternDisc = "MK-81304";
constexpr auto kJapaneseDisc = "T-22101G";
constexpr auto kAstalDisc = "MK-81019";
constexpr auto kCreatureShockDisc = "T-01304H";

media::Disc MakeDisc(std::string_view productNumber) {
    // A minimal ISO 9660 data track. The filesystem hash includes the product number in the Saturn header.
    constexpr uint32 sectorSize = 2048;
    constexpr uint32 firstFAD = 150;
    constexpr uint32 sectorCount = 20;
    std::vector<uint8> data(sectorCount * sectorSize);
    std::ranges::copy(productNumber, data.begin() + 0x20);

    constexpr uint32 primary = 16 * sectorSize;
    constexpr uint32 terminator = 17 * sectorSize;
    constexpr uint32 pathTable = 18 * sectorSize;
    constexpr uint32 root = 19 * sectorSize;
    for (const auto offset : {primary, terminator}) {
        std::ranges::copy(std::string_view{"CD001"}, data.begin() + offset + 1);
        data[offset + 6] = 1; // Volume descriptor version
    }
    data[primary] = 1;                       // Primary descriptor
    data[primary + 132] = 10;                // Path table size
    data[primary + 140] = 18;                // Path table LBA
    data[terminator] = 255;
    data[pathTable] = 1;                     // Root identifier length
    data[pathTable + 2] = 19;                // Root extent LBA
    data[pathTable + 6] = 1;                 // Root parent directory number
    data[root] = 34;                         // Directory record length
    data[root + 2] = 19;                     // Extent LBA
    data[root + 11] = 8;                     // Extent size (2048, little endian)
    data[root + 25] = 2;                     // Directory flag
    data[root + 32] = 1;                     // File identifier length

    media::Disc disc;
    disc.header.productNumber = productNumber;
    auto &session = disc.sessions.emplace_back();
    session.numTracks = 1;
    session.startFrameAddress = firstFAD;
    session.endFrameAddress = firstFAD + sectorCount - 1;
    auto &track = session.tracks[0];
    track.binaryReader = std::make_unique<media::MemoryBinaryReader>(std::move(data));
    track.SetSectorSize(sectorSize);
    track.controlADR = 0x41;
    track.startFrameAddress = track.index01FrameAddress = session.startFrameAddress;
    track.endFrameAddress = session.endFrameAddress;
    track.indices = {{firstFAD - 1, firstFAD - 1}, {firstFAD, session.endFrameAddress}};
    session.BuildTOC();
    return disc;
}

void CheckAliasPolicy(Saturn &saturn, bool openBus) {
    auto &master = saturn.masterSH2.GetProbe();
    auto &slave = saturn.slaveSH2.GetProbe();
    master.MemWriteLong(kCacheArray, kCacheValue, false);
    slave.MemWriteLong(kCacheArray, kCacheValue, false);
    CHECK(master.MemReadLong(kUpperAlias, false) == (openBus ? 0xFFFFFFFF : kCacheValue));
    CHECK(slave.MemReadLong(kUpperAlias, false) == kCacheValue);
}

} // namespace

TEST_CASE("SH-2 upper cache alias reads are limited to the Western Dark Savior master", "[sh2][cache]") {
    auto saturn = std::make_unique<Saturn>();
    saturn->LoadDisc(MakeDisc(kWesternDisc));
    auto &master = saturn->masterSH2.GetProbe();
    auto &slave = saturn->slaveSH2.GetProbe();
    const auto bypassCache = GENERATE(false, true);

    for (auto *cpu : {&master, &slave}) {
        cpu->MemWriteLong(kCacheArray, kCacheValue, bypassCache);
        CHECK(cpu->MemReadLong(kCacheArray, bypassCache) == kCacheValue);
        CHECK(cpu->MemReadLong(kLowerAlias, bypassCache) == kCacheValue);
        CHECK(cpu->MemReadLong(0x87FFF020, bypassCache) == kCacheValue);
        for (const uint32 address : {kUpperAlias, 0x90000020u, 0x98000020u, 0x9FFFF020u}) {
            CAPTURE(address);
            const bool openBus = cpu == &master;
            CHECK(cpu->MemReadByte(address + 1, bypassCache) == (openBus ? 0xFF : 0x34));
            CHECK(cpu->MemReadWord(address + 2, bypassCache) == (openBus ? 0xFFFF : 0x5678));
            CHECK(cpu->MemReadLong(address, bypassCache) == (openBus ? 0xFFFFFFFF : kCacheValue));
            CHECK(cpu->MemPeekLong(address, bypassCache) == (openBus ? 0xFFFFFFFF : kCacheValue));
        }
        CHECK(cpu->MemReadLong(kCacheArray, bypassCache) == kCacheValue);
    }
}

TEST_CASE("Disc changes replace the SH-2 alias policy", "[sh2][cache][media]") {
    auto saturn = std::make_unique<Saturn>();
    CheckAliasPolicy(*saturn, false);

    for (const auto *otherDisc : {kJapaneseDisc, kAstalDisc, kCreatureShockDisc, "TEST-0001"}) {
        CAPTURE(otherDisc);
        saturn->LoadDisc(MakeDisc(kWesternDisc));
        CheckAliasPolicy(*saturn, true);
        saturn->LoadDisc(MakeDisc(otherDisc));
        CheckAliasPolicy(*saturn, false);
    }

    saturn->LoadDisc(MakeDisc(kWesternDisc));
    saturn->EjectDisc();
    CheckAliasPolicy(*saturn, false);
    saturn->LoadDisc(MakeDisc(kWesternDisc));
    CheckAliasPolicy(*saturn, true);
}

TEST_CASE("Saturn resets clear cache state and retain the mounted disc's alias policy", "[sh2][cache][reset]") {
    auto saturn = std::make_unique<Saturn>();
    const auto hardReset = GENERATE(false, true);
    saturn->LoadDisc(MakeDisc(kWesternDisc));
    CheckAliasPolicy(*saturn, true);

    saturn->Reset(hardReset);
    auto &master = saturn->masterSH2.GetProbe();
    auto &slave = saturn->slaveSH2.GetProbe();
    CHECK(master.MemReadLong(kCacheArray, false) == 0);
    CHECK(slave.MemReadLong(kCacheArray, false) == 0);
    CHECK(master.MemReadLong(kUpperAlias, false) == 0xFFFFFFFF);

    saturn->EjectDisc();
    saturn->Reset(hardReset);
    CheckAliasPolicy(*saturn, false);
}

TEST_CASE("Save states restore cache data for the mounted disc", "[sh2][cache][savestate]") {
    auto saturn = std::make_unique<Saturn>();
    auto state = std::make_unique<savestate::SaveState>();
    saturn->LoadDisc(MakeDisc(kWesternDisc));
    REQUIRE(saturn->GetDiscHash() != XXH128Hash{});

    auto &master = saturn->masterSH2.GetProbe();
    auto &slave = saturn->slaveSH2.GetProbe();
    master.MemWriteLong(kCacheArray, kCacheValue, false);
    slave.MemWriteLong(kCacheArray, 0x87654321, false);
    saturn->SaveState(*state);

    saturn->LoadDisc(MakeDisc(kAstalDisc));
    REQUIRE(saturn->GetDiscHash() != XXH128Hash{});
    REQUIRE(saturn->GetDiscHash() != state->discHash);
    REQUIRE_FALSE(saturn->LoadState(*state, false));
    CheckAliasPolicy(*saturn, false);
    saturn->EjectDisc();
    REQUIRE_FALSE(saturn->LoadState(*state, false));

    saturn->LoadDisc(MakeDisc(kWesternDisc));
    saturn->Reset(true);
    REQUIRE(saturn->LoadState(*state, false));
    CHECK(master.MemReadLong(kCacheArray, false) == kCacheValue);
    CHECK(master.MemReadLong(kUpperAlias, false) == 0xFFFFFFFF);
    CHECK(slave.MemReadLong(kUpperAlias, false) == 0x87654321);
}

TEST_CASE("Debugger peeks cannot purge an SH-2 cache line", "[sh2][cache]") {
    auto saturn = std::make_unique<Saturn>();
    auto &cpu = saturn->masterSH2.GetProbe();
    saturn->configuration.system.emulateSH2Cache = true;
    constexpr uint32 kCachedAddress = 0x06000420;
    constexpr uint32 kPurgeAddress = 0x40000000 | kCachedAddress;

    cpu.MemWriteLong(kCachedAddress, kCacheValue, false);
    cpu.MemWriteByte(0xFFFFFE92, 1, false);
    REQUIRE(cpu.MemReadLong(kCachedAddress, false) == kCacheValue);
    auto &entry = cpu.GetCache().GetEntry(kCachedAddress);
    REQUIRE(sh2::IsValidCacheWay(entry.FindWay(kCachedAddress)));

    CHECK(cpu.MemPeekByte(kPurgeAddress, false) == 0x12);
    CHECK(sh2::IsValidCacheWay(entry.FindWay(kCachedAddress)));
    CHECK(cpu.MemPeekWord(kPurgeAddress, false) == 0x2312);
    CHECK(sh2::IsValidCacheWay(entry.FindWay(kCachedAddress)));
    CHECK(cpu.MemPeekLong(kPurgeAddress, false) == 0x23122312);
    CHECK(sh2::IsValidCacheWay(entry.FindWay(kCachedAddress)));

    CHECK(cpu.MemReadLong(kPurgeAddress, false) == 0x23122312);
    CHECK_FALSE(sh2::IsValidCacheWay(entry.FindWay(kCachedAddress)));
    CHECK(cpu.MemReadLong(kCachedAddress, false) == kCacheValue);
    REQUIRE(sh2::IsValidCacheWay(entry.FindWay(kCachedAddress)));
    cpu.MemWriteLong(kPurgeAddress, 0, false);
    CHECK_FALSE(sh2::IsValidCacheWay(entry.FindWay(kCachedAddress)));
}
