// titan-rewindcheck <ipl> <disc> <frames to run first> <frames to rewind>
// Usage example: titan-rewindcheck titan-ipl.bin game.cue 1400 120
// Rewind audio check: records a stretch of game audio, then rewinds over it the way the app does (load the previous
// frame's state, run one frame) and compares the rewind audio against the forward audio played backwards.
#include <ymir/media/loader/loader.hpp>
#include <ymir/sys/backup_ram.hpp>
#include <ymir/sys/saturn.hpp>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <memory>
#include <vector>
struct S { int16_t l, r; };
static std::vector<S> *g_out;
static void OnSample(sint16 l, sint16 r, void *) { if (g_out) g_out->push_back({l, r}); }
static void WriteWav(const char *path, const std::vector<S> &v) {
    std::ofstream f(path, std::ios::binary);
    auto w32 = [&](uint32_t x) { f.write((char *)&x, 4); };
    auto w16 = [&](uint16_t x) { f.write((char *)&x, 2); };
    f.write("RIFF", 4); w32(36 + v.size() * 4); f.write("WAVEfmt ", 8); w32(16); w16(1); w16(2); w32(44100); w32(44100 * 4); w16(4); w16(16);
    f.write("data", 4); w32(v.size() * 4); f.write((const char *)v.data(), v.size() * 4);
}
// Mean absolute sample step across chunk boundaries vs inside chunks
static void Report(const char *name, const std::vector<S> &v, const std::vector<size_t> &bounds, const std::vector<S> &ideal) {
    double inside = 0, at = 0; size_t ni = 0, na = 0;
    std::vector<bool> isB(v.size(), false);
    for (size_t b : bounds) if (b < v.size()) isB[b] = true;
    for (size_t i = 1; i < v.size(); ++i) {
        double d = std::abs(v[i].l - v[i - 1].l) + std::abs(v[i].r - v[i - 1].r);
        if (isB[i]) { at += d; ++na; } else { inside += d; ++ni; }
    }
    double err = 0, pow = 0; size_t n = std::min(v.size(), ideal.size());
    for (size_t i = 0; i < n; ++i) { err += std::pow(v[i].l - ideal[i].l, 2) + std::pow(v[i].r - ideal[i].r, 2); pow += std::pow(ideal[i].l, 2) + std::pow(ideal[i].r, 2); }
    std::printf("%-34s step inside chunks %.1f, at chunk joins %.1f; difference from forward-audio-reversed %.1f%%\n", name, inside / std::max<size_t>(ni, 1), at / std::max<size_t>(na, 1), 100.0 * err / std::max(pow, 1.0));
}
int main(int argc, char **argv) {
    const unsigned startFrames = std::atoi(argv[3]), count = std::atoi(argv[4]);
    std::vector<uint8_t> ipl(ymir::sys::kIPLSize);
    std::ifstream(argv[1], std::ios::binary).read((char *)ipl.data(), ipl.size());
    auto sat = std::make_unique<ymir::Saturn>();
    sat->configuration.rtc.mode = ymir::core::config::rtc::Mode::Virtual;
    sat->configuration.rtc.virtHardResetStrategy = ymir::core::config::rtc::HardResetStrategy::ResetToFixedTime;
    sat->LoadIPL(std::span<uint8_t, ymir::sys::kIPLSize>(ipl.data(), ipl.size()));
    { ymir::bup::BackupMemory b; b.CreateInMemory(ymir::bup::BackupMemorySize::_256Kbit); sat->mem.SetInternalBackupRAM(std::move(b)); }
    ymir::media::Disc disc;
    ymir::media::LoadDisc(argv[2], disc, false, [](auto, std::string) {});
    sat->LoadDisc(std::move(disc)); sat->CloseTray(); sat->Reset(true);
    sat->SCSP.SetSampleCallback({nullptr, OnSample});
    for (unsigned i = 0; i < startFrames; ++i) sat->RunFrame();
    // Forward: state before each frame, then the frame's audio
    std::vector<ymir::savestate::SaveState> states(count);
    std::vector<std::vector<S>> frameAudio(count);
    for (unsigned i = 0; i < count; ++i) {
        sat->SaveState(states[i]);
        g_out = &frameAudio[i]; sat->RunFrame(); g_out = nullptr;
    }
    std::vector<S> forward, ideal;
    for (auto &a : frameAudio) forward.insert(forward.end(), a.begin(), a.end());
    ideal.assign(forward.rbegin(), forward.rend());
    // Rewind as the app does: load the previous state, run one frame, play its audio as produced (old) or reversed (new)
    std::vector<S> oldRw, newRw; std::vector<size_t> oldB, newB;
    for (unsigned k = count; k-- > 0;) {
        if (!sat->LoadState(states[k])) { std::puts("load failed"); return 1; }
        std::vector<S> chunk; g_out = &chunk; sat->RunFrame(); g_out = nullptr;
        oldB.push_back(oldRw.size()); oldRw.insert(oldRw.end(), chunk.begin(), chunk.end());
        newB.push_back(newRw.size()); newRw.insert(newRw.end(), chunk.rbegin(), chunk.rend());
    }
    Report("forward", forward, oldB, forward); // reference: ordinary playback (joins at the same sample positions)
    Report("rewind (frame audio as produced)", oldRw, oldB, ideal);
    Report("rewind (frame audio reversed)", newRw, newB, ideal);
    WriteWav("./forward.wav", forward); WriteWav("./rewind_old.wav", oldRw); WriteWav("./rewind_new.wav", newRw);
}
