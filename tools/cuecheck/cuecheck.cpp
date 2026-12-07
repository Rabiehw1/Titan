// titan-cuecheck: loads a CUE sheet and prints the track layout and the marker (uint32 at byte 24) of every
// sector on the disc. Used by check_cue_layouts.py.
#include <ymir/media/loader/loader.hpp>
#include <ymir/media/disc.hpp>
#include <array>
#include <cstdio>
#include <cstring>
#include <utility>
int main(int argc, char **argv) {
    ymir::media::Disc disc{};
    if (!ymir::media::LoadDisc(argv[1], disc, false, [](auto t, std::string m) {
            if (t != decltype(t)::Debug) std::fprintf(stderr, "%s\n", m.c_str());
        })) {
        std::printf("LOADFAIL\n");
        return 1;
    }
    auto &s = disc.sessions.front();
    for (int i = s.firstTrackIndex; i <= s.lastTrackIndex; ++i) {
        auto &t = s.tracks[i];
        std::printf("TRACK %d start=%u idx01=%u end=%u\n", i + 1, t.startFrameAddress, t.index01FrameAddress, t.endFrameAddress);
    }
    std::array<uint8_t, 2352> buf;
    for (uint32_t fad = 150; fad <= s.endFrameAddress; ++fad) {
        auto *t = s.FindTrack(fad);
        uint32_t m = 0xFFFFFFFF;
        if (t && t->ReadSector(fad, buf)) {
            if (t->bigEndian) {
                // CHD stores CD audio big-endian; the CD block swaps it on playback
                for (size_t i = 0; i + 1 < buf.size(); i += 2) std::swap(buf[i], buf[i + 1]);
            }
            std::memcpy(&m, &buf[24], 4);
        }
        std::printf("S %u %u\n", fad, m);
    }
}
