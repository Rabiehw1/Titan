#include <ymir/savestate/savestate_scsp.hpp>
// fwrun: runs an IPL image (and optionally a disc) headless on Titan's emulator
// core, for testing Titan's clean-room firmware.
//
// Usage: fwrun <ipl.bin> [--disc <image>] [--frames N] [--png out.png]
//              [--peek address[:count]] ... [--trace lo:hi:count] [--events 1]
//              [--calls from:to] [--pad 1] [--input frame:buttons:length,...]
//              [--shots prefix:every]
//
// --events prints, per frame, both CPUs' PC and PR, the CD block commands and
// responses, SCU DMA transfers, and any change in the firmware's trap record count.
// --calls prints call targets, call sites, argument registers and return
// values on the master SH-2 for frames from..to.
// --pad 1 connects a control pad to port 1; --input also presses buttons on
// it (S start, A B C X Y Z L R, U D < > directions) at the given frames.
// --shots saves the screen every `every` frames as prefix-NNNNN.png.
// --vdp2regs 1 prints the VDP2 registers at the end of the run.
// --at address prints the arguments each time a firmware entry point runs.
// --sectors fad:count prints the mode and subheader of disc sectors and exits.
// --watchw/--watchr address reports CPU writes/reads to a longword (at most one per frame).
// All of these show addresses and register values only, never code bytes.
//
// --trace steps the master SH-2 one instruction at a time until its PC is
// in [lo, hi) (firmware addresses), then prints PC and registers for the
// next `count` instructions instead of running frames.
//
// Prints the master SH-2 state, the firmware's debug log (see
// firmware/src/debug.h) and, with --png, saves the last frame.
//
// Diagnostics only print firmware state and the firmware's own log, never
// bytes from a game's code.

#include <ymir/media/loader/loader.hpp>
#include <ymir/sys/backup_ram.hpp>
#include <ymir/sys/saturn.hpp>

#include <stb_image_write.h> // implemented in vendor/stb

#include <ymir/debug/cdblock_tracer_base.hpp>
#include <ymir/debug/sh2_tracer_base.hpp>
#include <ymir/debug/scu_tracer_base.hpp>
#include <ymir/debug/watchpoint_defs.hpp>
#include <ymir/hw/smpc/peripheral/peripheral_report.hpp>

#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <sstream>
#include <memory>
#include <string>
#include <vector>

namespace {

struct Frame {
    std::vector<uint32_t> pixels;
    uint32_t width = 0;
    uint32_t height = 0;
    unsigned count = 0;
} g_frame;

void OnFrame(uint32_t *fb, uint32_t width, uint32_t height, void *) {
    g_frame.pixels.assign(fb, fb + size_t(width) * height);
    g_frame.width = width;
    g_frame.height = height;
    g_frame.count++;
}

// The firmware's debug log: a length word and text in low work RAM, written
// only by Titan's firmware (firmware/src/debug.h).
constexpr uint32_t kLogLength = 0x002FC000;
constexpr uint32_t kLogText = 0x002FC004;
constexpr uint32_t kLogMax = 0x3FFC;

void PrintLog(ymir::Saturn &saturn) {
    const uint32_t length = saturn.mainBus.Peek<uint32_t>(kLogLength);
    if (length == 0 || length > kLogMax) {
        std::printf("firmware log: (empty)\n");
        return;
    }
    std::string text;
    for (uint32_t i = 0; i < length; i++) {
        text += static_cast<char>(saturn.mainBus.Peek<uint8_t>(kLogText + i));
    }
    std::printf("firmware log:\n%s", text.c_str());
    if (!text.empty() && text.back() != '\n') {
        std::printf("\n");
    }
}

unsigned g_frameNo = 0;

bool g_events = false;

struct CDLog : ymir::debug::ICDBlockTracer {
    void ProcessCommand(uint16_t cr1, uint16_t cr2, uint16_t cr3, uint16_t cr4) override {
        std::printf("[%5u] cd cmd %04X %04X %04X %04X\n", g_frameNo, cr1, cr2, cr3, cr4);
    }
    void ProcessCommandResponse(uint16_t cr1, uint16_t cr2, uint16_t cr3, uint16_t cr4) override {
        std::printf("[%5u] cd rsp %04X %04X %04X %04X\n", g_frameNo, cr1, cr2, cr3, cr4);
    }
};

bool g_pad = false;
bool g_cache = false;
std::string g_interactive;
unsigned g_cdSpeed = 2;
unsigned g_sh2Speed = 100;
bool g_fastBus = false;
bool g_fastSoundCPU = false;
bool g_singleThread = false;

// Scripted pad input: presses of `buttons` from `frame` for `length` frames.
struct Press {
    unsigned frame, length;
    uint16_t buttons;
};
std::vector<Press> g_presses;
std::string g_shotPrefix;
uint32_t g_watch = 0;
ymir::debug::WatchpointFlags g_watchFlags = ymir::debug::WatchpointFlags::Write;
uint32_t g_sectorFad = 0, g_sectorCount = 0;
unsigned g_shotEvery = 0;

uint16_t ParseButtons(const std::string &text) {
    using B = ymir::peripheral::Button;
    uint16_t bits = 0;
    for (char c : text) {
        B b = B::None;
        switch (c) {
        case 'S': b = B::Start; break;
        case 'A': b = B::A; break;
        case 'B': b = B::B; break;
        case 'C': b = B::C; break;
        case 'X': b = B::X; break;
        case 'Y': b = B::Y; break;
        case 'Z': b = B::Z; break;
        case 'L': b = B::L; break;
        case 'R': b = B::R; break;
        case 'U': b = B::Up; break;
        case 'D': b = B::Down; break;
        case '<': b = B::Left; break;
        case '>': b = B::Right; break;
        }
        bits |= static_cast<uint16_t>(b);
    }
    return bits;
}

void PadReport(ymir::peripheral::PeripheralReport &report, void *) {
    using B = ymir::peripheral::Button;
    uint16_t pressed = 0;
    for (const auto &p : g_presses) {
        if (g_frameNo >= p.frame && g_frameNo < p.frame + p.length) {
            pressed |= p.buttons;
        }
    }
    // Buttons are active low: a cleared bit is a pressed button.
    report.report.controlPad.buttons = static_cast<B>(static_cast<uint16_t>(B::Default) & ~pressed);
}

void SavePNG(const std::string &path) {
    if (g_frame.width == 0) {
        return;
    }
    std::vector<uint8_t> rgb(size_t(g_frame.width) * g_frame.height * 3);
    for (size_t i = 0; i < g_frame.pixels.size(); i++) {
        const uint32_t px = g_frame.pixels[i];
        rgb[i * 3 + 0] = px & 0xFF;
        rgb[i * 3 + 1] = (px >> 8) & 0xFF;
        rgb[i * 3 + 2] = (px >> 16) & 0xFF;
    }
    stbi_write_png(path.c_str(), int(g_frame.width), int(g_frame.height), 3, rgb.data(), int(g_frame.width) * 3);
}
struct SCULog : ymir::debug::ISCUTracer {
    void DMA(uint8_t ch, uint32_t src, uint32_t dst, uint32_t count, uint32_t, uint32_t, bool indirect,
             uint32_t) override {
        std::printf("[%5u] scu dma ch%u %08X -> %08X count %X%s\n", g_frameNo, ch, src, dst, count,
                    indirect ? " (indirect)" : "");
    }
};

unsigned g_callFrom = ~0u, g_callTo = 0;
uint32_t g_atPC = ~0u;
bool g_vdp2Regs = false;

// Logs call targets (addresses only) on the master SH-2 in a frame range.
struct CallLog : ymir::debug::ISH2Tracer {
    ymir::Saturn *saturn = nullptr;
    void Call(uint32_t target) override {
        if (g_frameNo >= g_callFrom && g_frameNo <= g_callTo) {
            auto &p = saturn->masterSH2.GetProbe();
            std::printf("[%5u] call %08X from %08X r4=%08X r5=%08X r6=%08X r7=%08X\n", g_frameNo, target, p.PC(),
                        p.R(4), p.R(5), p.R(6), p.R(7));
        }
    }
    void ExecuteInstruction(uint32_t pc, uint16_t, bool) override {
        // Firmware entry points only (pc < 0x80000), with their arguments.
        if (pc == g_atPC && pc < 0x80000) {
            auto &p = saturn->masterSH2.GetProbe();
            std::printf("[%5u] at %08X r4=%08X r5=%08X r6=%08X r7=%08X PR=%08X\n", g_frameNo, pc, p.R(4), p.R(5),
                        p.R(6), p.R(7), p.PR());
        }
    }
    void DelaySlot(uint32_t pc, uint32_t target) override {
        if (g_frameNo >= g_callFrom && g_frameNo <= g_callTo && target < 0x400) {
            auto &p = saturn->masterSH2.GetProbe();
            std::printf("[%5u] branch to %08X at %08X r0=%08X r1=%08X r2=%08X r3=%08X r4=%08X\n", g_frameNo,
                        target, pc, p.R(0), p.R(1), p.R(2), p.R(3), p.R(4));
        }
    }
    void Exception(uint8_t vec, uint32_t oldPC, uint32_t, uint32_t, uint32_t newPC) override {
        if (g_frameNo >= g_callFrom && g_frameNo <= g_callTo) {
            auto &p = saturn->masterSH2.GetProbe();
            std::printf("[%5u] exception %u at %08X -> %08X VBR=%08X SP=%08X\n", g_frameNo, vec, oldPC, newPC,
                        p.VBR(), p.R(15));
        }
    }
    void Return(uint32_t target) override {
        if (g_frameNo >= g_callFrom && g_frameNo <= g_callTo) {
            auto &p = saturn->masterSH2.GetProbe();
            std::printf("[%5u] ret to %08X r0=%08X\n", g_frameNo, target, p.R(0));
        }
    }
};

} // namespace

int main(int argc, char **argv) {
    if (argc < 2) {
        std::fprintf(stderr, "usage: fwrun <ipl.bin> [--disc image] [--frames N] [--png out.png]\n");
        return 2;
    }
    std::string discPath, pngPath;
    std::vector<std::pair<uint32_t, uint32_t>> peeks;
    unsigned frames = 120;
    uint32_t traceLo = 0, traceHi = 0, traceCount = 0;
    for (int i = 2; i + 1 < argc; i += 2) {
        if (!std::strcmp(argv[i], "--disc")) {
            discPath = argv[i + 1];
        } else if (!std::strcmp(argv[i], "--frames")) {
            frames = std::stoul(argv[i + 1]);
        } else if (!std::strcmp(argv[i], "--png")) {
            pngPath = argv[i + 1];
        } else if (!std::strcmp(argv[i], "--calls")) {
            std::sscanf(argv[i + 1], "%u:%u", &g_callFrom, &g_callTo);
        } else if (!std::strcmp(argv[i], "--input")) {
            // frame:buttons:length[,frame:buttons:length...]
            g_pad = true;
            std::string list = argv[i + 1];
            size_t pos = 0;
            while (pos < list.size()) {
                size_t end = list.find(',', pos);
                if (end == std::string::npos) {
                    end = list.size();
                }
                const std::string item = list.substr(pos, end - pos);
                const size_t c1 = item.find(':'), c2 = item.rfind(':');
                if (c1 != std::string::npos && c2 != c1) {
                    g_presses.push_back({unsigned(std::stoul(item.substr(0, c1))),
                                         unsigned(std::stoul(item.substr(c2 + 1))),
                                         ParseButtons(item.substr(c1 + 1, c2 - c1 - 1))});
                }
                pos = end + 1;
            }
        } else if (!std::strcmp(argv[i], "--vdp2regs")) {
            g_vdp2Regs = std::atoi(argv[i + 1]) != 0;
        } else if (!std::strcmp(argv[i], "--at")) {
            g_atPC = uint32_t(std::stoul(argv[i + 1], nullptr, 16));
            if (g_callFrom == ~0u) {
                g_callFrom = 0x7FFFFFFF; // attach the tracer without logging calls
            }
        } else if (!std::strcmp(argv[i], "--sectors")) {
            std::sscanf(argv[i + 1], "%x:%u", &g_sectorFad, &g_sectorCount);
        } else if (!std::strcmp(argv[i], "--watchw") || !std::strcmp(argv[i], "--watchr")) {
            g_watch = uint32_t(std::stoul(argv[i + 1], nullptr, 16));
            g_watchFlags = argv[i][7] == 'r' ? ymir::debug::WatchpointFlags::Read : ymir::debug::WatchpointFlags::Write;
        } else if (!std::strcmp(argv[i], "--shots")) {
            // prefix:every - saves a PNG every `every` frames
            std::string v = argv[i + 1];
            const size_t c = v.rfind(':');
            g_shotPrefix = v.substr(0, c);
            g_shotEvery = unsigned(std::stoul(v.substr(c + 1)));
        } else if (!std::strcmp(argv[i], "--interactive")) {
            g_interactive = argv[i + 1];
            g_pad = true;
        } else if (!std::strcmp(argv[i], "--cd-speed")) {
            g_cdSpeed = unsigned(std::stoul(argv[i + 1]));
        } else if (!std::strcmp(argv[i], "--sh2-speed")) {
            g_sh2Speed = unsigned(std::stoul(argv[i + 1]));
        } else if (!std::strcmp(argv[i], "--fast-sound")) {
            g_fastSoundCPU = std::atoi(argv[i + 1]) != 0;
        } else if (!std::strcmp(argv[i], "--fast-bus")) {
            g_fastBus = std::atoi(argv[i + 1]) != 0;
        } else if (!std::strcmp(argv[i], "--single-thread")) {
            g_singleThread = std::atoi(argv[i + 1]) != 0;
        } else if (!std::strcmp(argv[i], "--cache")) {
            g_cache = std::atoi(argv[i + 1]) != 0;
        } else if (!std::strcmp(argv[i], "--pad")) {
            g_pad = std::atoi(argv[i + 1]) != 0;
        } else if (!std::strcmp(argv[i], "--events")) {
            g_events = std::atoi(argv[i + 1]) != 0;
        } else if (!std::strcmp(argv[i], "--trace")) {
            std::sscanf(argv[i + 1], "%x:%x:%u", &traceLo, &traceHi, &traceCount);
        } else if (!std::strcmp(argv[i], "--peek")) {
            // Firmware or test-program state only (see the file comment).
            const std::string arg = argv[i + 1];
            const auto colon = arg.find(':');
            const uint32_t addr = std::stoul(arg.substr(0, colon), nullptr, 16);
            const uint32_t count = colon == std::string::npos ? 1 : std::stoul(arg.substr(colon + 1));
            peeks.emplace_back(addr, count);
        }
    }

    std::ifstream in(argv[1], std::ios::binary);
    std::vector<uint8_t> ipl((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (ipl.size() != ymir::sys::kIPLSize) {
        std::fprintf(stderr, "IPL image must be %zu bytes, got %zu\n", ymir::sys::kIPLSize, ipl.size());
        return 1;
    }

    auto saturn = std::make_unique<ymir::Saturn>();
    saturn->LoadIPL(std::span<uint8_t, ymir::sys::kIPLSize>(ipl.data(), ipl.size()));
    saturn->VDP.SetSoftwareRenderCallback({nullptr, OnFrame});
    {
        // A blank internal backup RAM, as a new Titan profile has.
        ymir::bup::BackupMemory bram;
        bram.CreateInMemory(ymir::bup::BackupMemorySize::_256Kbit);
        saturn->mem.SetInternalBackupRAM(std::move(bram));
    }

    if (!discPath.empty()) {
        ymir::media::Disc disc;
        if (!ymir::media::LoadDisc(discPath, disc, false, [](ymir::media::MessageType, std::string msg) {
                std::fprintf(stderr, "disc: %s\n", msg.c_str());
            })) {
            std::fprintf(stderr, "could not load disc %s\n", discPath.c_str());
            return 1;
        }
        if (g_sectorCount) {
            // Sector headers only (mode and subheader), never user data.
            std::array<uint8_t, 2352> buf{};
            for (uint32_t i = 0; i < g_sectorCount; i++) {
                const uint32_t fad = g_sectorFad + i;
                const auto *t = disc.sessions[0].FindTrack(fad);
                if (!t || !t->ReadSector(fad, buf)) {
                    std::printf("sector %06X: unreadable\n", fad);
                    continue;
                }
                std::printf("sector %06X: mode %u subheader %02X %02X %02X %02X\n", fad, buf[15], buf[16], buf[17],
                            buf[18], buf[19]);
            }
            return 0;
        }
        saturn->LoadDisc(std::move(disc));
        saturn->CloseTray();
    }

    if (g_pad) {
        saturn->SMPC.GetPeripheralPort1().SetPeripheralReportCallback({nullptr, PadReport});
        saturn->SMPC.GetPeripheralPort1().ConnectControlPad();
    }
    saturn->configuration.system.emulateSH2Cache = g_cache;
    saturn->configuration.cdblock.readSpeedFactor = uint8_t(g_cdSpeed);
    saturn->configuration.system.sh2ClockFactor =
        Ratio::FromPercentage(g_sh2Speed);
    if (g_singleThread) {
        saturn->configuration.swRenderer.threadedVDP1 = false;
        saturn->configuration.swRenderer.threadedVDP2 = false;
        saturn->configuration.swRenderer.threadedDeinterlacer = false;
    }
    if (g_fastBus) {
        saturn->mainBus.SetAccessCycles(0, 0x7FF'FFFF, 1, 1, 1, 1, 1, 1);
    }
    if (g_fastSoundCPU) {
        saturn->SCSP.SetCPUClockShift(1);
    }
    saturn->Reset(true);
    if (traceCount > 0) {
        auto &p = saturn->masterSH2.GetProbe();
        uint64_t steps = 0;
        while (!(p.PC() >= traceLo && p.PC() < traceHi) && steps < 2'000'000'000ull) {
            saturn->StepMasterSH2();
            steps++;
        }
        for (uint32_t i = 0; i < traceCount; i++) {
            std::printf("PC=%08X SR=%08X R0=%08X R4=%08X R15=%08X PR=%08X\n", p.PC(), p.SR().u32, p.R(0),
                        p.R(4), p.R(15), p.PR());
            saturn->StepMasterSH2();
        }
    } else {
        CDLog cdlog;
        if (g_events) {
            saturn->EnableDebugTracing(true);
            saturn->CDBlock.UseTracer(&cdlog);
            static SCULog scuLog;
            saturn->SCU.UseTracer(&scuLog);
        }
        CallLog calllog;
        calllog.saturn = saturn.get();
        if (g_callFrom != ~0u) {
            saturn->EnableDebugTracing(true);
            saturn->masterSH2.UseTracer(&calllog);
        }
        if (g_watch) {
            saturn->EnableDebugTracing(true);
            saturn->masterSH2.AddWatchpoint(g_watch, g_watchFlags);
            saturn->slaveSH2.AddWatchpoint(g_watch, g_watchFlags);
            auto *sat = saturn.get();
            static ymir::Saturn *s_sat;
            s_sat = sat;
            saturn->SetDebugBreakRaisedCallback({nullptr, [](const ymir::debug::DebugBreakInfo &info, void *) {
                                                     auto &m = s_sat->masterSH2.GetProbe();
                                                     std::printf("[%5u] access to %08X: master PC=%08X PR=%08X regs",
                                                                 g_frameNo, g_watch, m.PC(), m.PR());
                                                     for (int r = 0; r < 16; r++) {
                                                         std::printf(" %08X", m.R(r));
                                                     }
                                                     std::printf("\n");
                                                     (void)info;
                                                     s_sat->masterSH2.RemoveWatchpoint(
                                                         g_watch, g_watchFlags);
                                                     s_sat->slaveSH2.RemoveWatchpoint(
                                                         g_watch, g_watchFlags);
                                                 }});
        }
        uint32_t lastTraps = 0;
        for (unsigned f = 0; f < frames; f++) {
            g_frameNo = f;
            saturn->RunFrame();
            if (g_watch) {
                saturn->masterSH2.AddWatchpoint(g_watch, g_watchFlags);
                saturn->slaveSH2.AddWatchpoint(g_watch, g_watchFlags);
            }
            if (g_shotEvery && (f + 1) % g_shotEvery == 0) {
                char name[32];
                std::snprintf(name, sizeof(name), "-%05u.png", f + 1);
                SavePNG(g_shotPrefix + name);
            }
            if (g_events) {
                auto &mp = saturn->masterSH2.GetProbe();
                auto &sp = saturn->slaveSH2.GetProbe();
                std::printf("[%5u] master PC=%08X PR=%08X | slave PC=%08X PR=%08X | regs", f, mp.PC(), mp.PR(),
                            sp.PC(), sp.PR());
                for (int r = 0; r < 16; r++) {
                    std::printf(" %08X", mp.R(r));
                }
                std::printf("\n");
                const uint32_t traps = saturn->mainBus.Peek<uint32_t>(0x06000D00);
                if (traps != lastTraps) {
                    std::printf("[%5u] trap records %u -> %u, master PC=%08X\n", f, lastTraps, traps,
                                saturn->masterSH2.GetProbe().PC());
                    lastTraps = traps;
                }
            }
        }
    }

    if (!g_interactive.empty()) {
        unsigned next = frames;
        std::string line;
        unsigned index = 0;
        SavePNG(g_interactive + "/ready.png");
        while (std::getline(std::cin, line)) {
            std::istringstream command(line);
            unsigned framesToRun = 0, hold = 0;
            std::string buttons;
            if (!(command >> framesToRun >> buttons >> hold)) {
                break;
            }
            if (hold) {
                std::erase_if(g_presses, [next](const Press &press) { return press.frame >= next; });
                g_presses.push_back({next, hold, ParseButtons(buttons)});
            }
            for (unsigned i = 0; i < framesToRun; ++i) {
                g_frameNo = next++;
                saturn->RunFrame();
            }
            const std::string prefix = g_interactive + "/" + std::to_string(++index);
            SavePNG(prefix + ".png");
            std::ofstream(prefix + ".done") << next << '\n';
        }
        frames = next;
    }
    auto &probe = saturn->masterSH2.GetProbe();
    auto &statusCPU = saturn->masterSH2.GetProbe();
    auto &statusSCU = saturn->SCU.GetProbe();
    std::printf("SR=%08X VBR=%08X IMS=%08X IST=%08X timer0=%04X/%04X IRQ=%02X/%02X\n", statusCPU.SR().u32,
                statusCPU.VBR(), statusSCU.GetInterruptMask().u32, statusSCU.GetInterruptStatus().u32,
                statusSCU.GetTimer0Counter(), statusSCU.GetTimer0Compare(), statusSCU.GetPendingInterruptIndex(),
                statusSCU.GetPendingInterruptLevel());
    std::printf("frames: %u (rendered %u)\n", frames, g_frame.count);
    std::printf("master PC=%08X PR=%08X SP=%08X GBR=%08X\n", probe.PC(), probe.PR(), probe.R(15), probe.GBR());
    for (int r = 0; r < 15; r += 4) {
        std::printf("  R%-2d=%08X R%-2d=%08X R%-2d=%08X R%-2d=%08X\n", r, probe.R(r), r + 1, probe.R(r + 1), r + 2,
                    probe.R(r + 2), r + 3, r + 3 < 16 ? probe.R(r + 3) : 0);
    }
    const auto sound = std::make_unique<ymir::savestate::SCSPSaveState>();
    saturn->SCSP.SaveState(*sound);
    std::printf("sound enabled=%u PC=%08X SR=%04X SP=%08X IRL=%u SCIEB=%03X SCIPD=%03X MCIEB=%03X MCIPD=%03X\n",
                unsigned(sound->m68kEnabled), sound->m68k.PC, sound->m68k.SR, sound->m68k.DA[15],
                unsigned(sound->m68k.extIntrLevel), sound->SCIEB, sound->SCIPD, sound->MCIEB, sound->MCIPD);
    for (unsigned i = 0; i < 8; ++i) {
        std::printf("sound D%u=%08X A%u=%08X\n", i, sound->m68k.DA[i], i, sound->m68k.DA[8+i]);
    }
    const auto &slave = saturn->slaveSH2.GetProbe();
    std::printf("slave PC=%08X PR=%08X SP=%08X SR=%08X VBR=%08X\n", slave.PC(), slave.PR(), slave.R(15),
                slave.SR().u32, slave.VBR());
    PrintLog(*saturn);
    if (g_vdp2Regs) {
        const auto &regs = saturn->VDP.GetProbe().GetVDP2Regs();
        for (uint32_t r = 0; r < 0x120; r += 16) {
            std::printf("vdp2 %03X:", r);
            for (uint32_t k = 0; k < 16; k += 2) {
                std::printf(" %04X", regs.Read<true>(r + k));
            }
            std::printf("\n");
        }
    }
    for (const auto &[addr, count] : peeks) {
        std::printf("%08X:", addr);
        for (uint32_t i = 0; i < count; i++) {
            std::printf(" %08X", saturn->mainBus.Peek<uint32_t>(addr + i * 4));
        }
        std::printf("\n");
    }

    if (!pngPath.empty() && g_frame.width > 0) {
        std::vector<uint8_t> rgb(size_t(g_frame.width) * g_frame.height * 3);
        for (size_t i = 0; i < g_frame.pixels.size(); i++) {
            const uint32_t px = g_frame.pixels[i];
            rgb[i * 3 + 0] = px & 0xFF;
            rgb[i * 3 + 1] = (px >> 8) & 0xFF;
            rgb[i * 3 + 2] = (px >> 16) & 0xFF;
        }
        stbi_write_png(pngPath.c_str(), int(g_frame.width), int(g_frame.height), 3, rgb.data(),
                       int(g_frame.width) * 3);
        std::printf("frame %ux%u saved to %s\n", g_frame.width, g_frame.height, pngPath.c_str());
    }
    return 0;
}
