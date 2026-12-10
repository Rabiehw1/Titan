#include <ymir/sys/saturn.hpp>

#include <cstdio>
#include <memory>
#include <utility>

namespace {

using namespace ymir;

void LoadDiscHeader(Saturn &saturn, const char *productNumber) {
    media::Disc disc;
    disc.header.productNumber = productNumber;
    saturn.LoadDisc(std::move(disc));
}

bool CheckDiscProfiles() {
    auto saturn = std::make_unique<Saturn>();
    auto &master = saturn->masterSH2.GetProbe();
    auto &slave = saturn->slaveSH2.GetProbe();
    constexpr uint32 dataArray = 0xC0000020;
    constexpr uint32 lowerMirror = 0x80000020;
    constexpr uint32 upperMirror = 0x90200020;
    constexpr uint32 marker = 0x13579BDF;

    master.GetCache().WriteDataArray(dataArray, marker);
    slave.GetCache().WriteDataArray(dataArray, marker);
    if (master.MemPeekLong(upperMirror, false) != marker) {
        return false;
    }
    LoadDiscHeader(*saturn, "MK-81304");
    if (master.MemPeekLong(upperMirror, false) != 0xFFFFFFFF ||
        master.MemPeekWord(upperMirror, false) != 0xFFFF ||
        master.MemPeekByte(upperMirror, false) != 0xFF ||
        master.MemPeekLong(lowerMirror, false) != marker ||
        master.MemPeekLong(dataArray, false) != marker ||
        slave.MemPeekLong(upperMirror, false) != marker) {
        return false;
    }

    constexpr uint32 cdBusAddress = 0x05800000;
    const auto normalCycles = saturn->mainBus.GetAccessCycles<uint32, false>(cdBusAddress);
    LoadDiscHeader(*saturn, "T-01304H");
    if (saturn->mainBus.GetAccessCycles<uint32, false>(cdBusAddress) >= normalCycles ||
        master.MemPeekLong(upperMirror, false) != marker) {
        return false;
    }

    LoadDiscHeader(*saturn, "T-TEST");
    return saturn->mainBus.GetAccessCycles<uint32, false>(cdBusAddress) == normalCycles &&
           master.MemPeekLong(upperMirror, false) == marker;
}

constexpr uint32 kSCUBase = 0x05FE0000;
constexpr uint32 kDMAStatus = kSCUBase + 0x7C;
constexpr uint32 kInterruptStatus = kSCUBase + 0xA4;
constexpr uint32 kDMA0Busy = 1 << 4;
constexpr uint32 kDMA0End = 1 << 11;
constexpr uint32 kDMA1End = 1 << 10;
constexpr uint32 kDMAIllegal = 1 << 12;

bool CheckCDTransferCompletion() {
    auto saturn = std::make_unique<Saturn>();
    auto &bus = saturn->mainBus;
    constexpr uint32 source = 0x05800000;
    constexpr uint32 destination = 0x06001000;
    constexpr uint32 transferSize = 2048;

    // Supply data on the CD bus independently of the drive and disc mechanics.
    bus.MapNormal(source, source + 0xFFFF, nullptr,
                  [](uint32, void *) -> uint8 { return 0x5A; },
                  [](uint32, void *) -> uint16 { return 0x5A5A; },
                  [](uint32, void *) -> uint32 { return 0x5A5A5A5A; },
                  [](uint32, uint8, void *) {}, [](uint32, uint16, void *) {},
                  [](uint32, uint32, void *) {});
    bus.Write<uint32>(kSCUBase + 0x00, source);
    bus.Write<uint32>(kSCUBase + 0x04, destination);
    bus.Write<uint32>(kSCUBase + 0x08, transferSize);
    bus.Write<uint32>(kSCUBase + 0x0C, 2); // Fixed source, four-byte destination increment.
    bus.Write<uint32>(kSCUBase + 0x14, static_cast<uint32>(scu::DMATrigger::Immediate));
    bus.Write<uint32>(kSCUBase + 0x10, 0x101); // Enable and start DMA0.

    // The old transfer finished by 65 cycles. A game must still be able to observe DMA0 as busy.
    saturn->SCU.Advance<false>(128);
    if (!(bus.Read<uint32>(kDMAStatus) & kDMA0Busy) || (bus.Read<uint32>(kInterruptStatus) & kDMA0End)) {
        return false;
    }

    saturn->SCU.Advance<false>(4096);
    return !(bus.Read<uint32>(kDMAStatus) & kDMA0Busy) && (bus.Read<uint32>(kInterruptStatus) & kDMA0End) &&
           bus.Read<uint32>(destination) == 0x5A5A5A5A &&
           bus.Read<uint32>(destination + transferSize - 4) == 0x5A5A5A5A;
}

bool CheckIndirectTransferCompletion() {
    auto saturn = std::make_unique<Saturn>();
    auto &bus = saturn->mainBus;
    constexpr uint32 descriptor = 0x06001000;
    constexpr uint32 destination = 0x05A01000;
    constexpr uint32 marker = 0x13579BDF;

    bus.Write<uint32>(destination, marker);
    bus.Write<uint32>(descriptor, 4);
    bus.Write<uint32>(descriptor + 4, destination);
    bus.Write<uint32>(descriptor + 8, 0); // Uninitialized source on an unfinished descriptor.
    bus.Write<uint32>(kSCUBase + 0x24, descriptor);
    bus.Write<uint32>(kSCUBase + 0x34, (1 << 24) | static_cast<uint32>(scu::DMATrigger::Immediate));
    bus.Write<uint32>(kSCUBase + 0x30, 0x101); // Enable and start DMA1.

    const uint32 statusMask = kDMA1End | kDMAIllegal;
    if (bus.Read<uint32>(kInterruptStatus) & statusMask) {
        return false;
    }
    saturn->SCU.Advance<false>(1024);
    return (bus.Read<uint32>(kInterruptStatus) & statusMask) == kDMA1End &&
           bus.Read<uint32>(destination) == marker;
}

} // namespace

int main() {
    const struct {
        const char *name;
        bool (*run)();
    } checks[] = {
        {"Dark Savior cache mirrors and Creature Shock bus timing stay scoped to their disc profiles",
         CheckDiscProfiles},
        {"CD DMA stays busy until transfer completion", CheckCDTransferCompletion},
        {"Unfinished indirect DMA completes without an illegal interrupt or a write", CheckIndirectTransferCompletion},
    };
    bool passed = true;
    for (const auto &check : checks) {
        const bool result = check.run();
        std::printf("%s: %s\n", result ? "PASS" : "FAIL", check.name);
        passed &= result;
    }
    return passed ? 0 : 1;
}
