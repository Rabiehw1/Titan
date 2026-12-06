// fwrun: runs an IPL image (and optionally a disc) headless on Titan's emulator
// core, for testing Titan's clean-room firmware.
//
// Usage: fwrun <ipl.bin> [--disc <image>] [--frames N] [--png out.png]
//              [--peek address[:count]] ... [--trace lo:hi:count] [--events 1]
//              [--calls from:to] [--pad 1]
//
// --events prints, per frame, both CPUs' PC and PR, the CD block commands and
// responses, and any change in the firmware's trap record count.
// --calls prints call targets, call sites, argument registers and return
// values on the master SH-2 for frames from..to.
// --pad 1 connects a control pad to port 1.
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
#include <ymir/sys/saturn.hpp>

#include <stb_image_write.h> // implemented in vendor/stb

#include <ymir/debug/cdblock_tracer_base.hpp>
#include <ymir/debug/sh2_tracer_base.hpp>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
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
unsigned g_callFrom = ~0u, g_callTo = 0;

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

    if (!discPath.empty()) {
        ymir::media::Disc disc;
        if (!ymir::media::LoadDisc(discPath, disc, false, [](ymir::media::MessageType, std::string msg) {
                std::fprintf(stderr, "disc: %s\n", msg.c_str());
            })) {
            std::fprintf(stderr, "could not load disc %s\n", discPath.c_str());
            return 1;
        }
        saturn->LoadDisc(std::move(disc));
        saturn->CloseTray();
    }

    if (g_pad) {
        saturn->SMPC.GetPeripheralPort1().ConnectControlPad();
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
        }
        CallLog calllog;
        calllog.saturn = saturn.get();
        if (g_callFrom != ~0u) {
            saturn->EnableDebugTracing(true);
            saturn->masterSH2.UseTracer(&calllog);
        }
        uint32_t lastTraps = 0;
        for (unsigned f = 0; f < frames; f++) {
            g_frameNo = f;
            saturn->RunFrame();
            if (g_events) {
                auto &mp = saturn->masterSH2.GetProbe();
                auto &sp = saturn->slaveSH2.GetProbe();
                std::printf("[%5u] master PC=%08X PR=%08X | slave PC=%08X PR=%08X\n", f, mp.PC(), mp.PR(), sp.PC(),
                            sp.PR());
                const uint32_t traps = saturn->mainBus.Peek<uint32_t>(0x06000D00);
                if (traps != lastTraps) {
                    std::printf("[%5u] trap records %u -> %u, master PC=%08X\n", f, lastTraps, traps,
                                saturn->masterSH2.GetProbe().PC());
                    lastTraps = traps;
                }
            }
        }
    }

    auto &probe = saturn->masterSH2.GetProbe();
    std::printf("frames: %u (rendered %u)\n", frames, g_frame.count);
    std::printf("master PC=%08X PR=%08X SP=%08X\n", probe.PC(), probe.PR(), probe.R(15));
    for (int r = 0; r < 15; r += 4) {
        std::printf("  R%-2d=%08X R%-2d=%08X R%-2d=%08X R%-2d=%08X\n", r, probe.R(r), r + 1, probe.R(r + 1), r + 2,
                    probe.R(r + 2), r + 3, r + 3 < 16 ? probe.R(r + 3) : 0);
    }
    PrintLog(*saturn);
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
