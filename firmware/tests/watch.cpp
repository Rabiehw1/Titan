// Exercise the session watcher against the built IPL and synthetic unknown
// images. No external firmware is needed, and no instructions are executed.
#include "session.hpp"

#include <ymir/sys/saturn.hpp>

#include <algorithm>
#include <fstream>
#include <memory>
#include <vector>

int main(int argc, char **argv) {
    if (argc != 3) {
        return 2;
    }
    std::ifstream input(argv[1], std::ios::binary);
    std::vector<uint8_t> data((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
    if (data.size() != ymir::sys::kIPLSize) {
        return 2;
    }
    auto saturn = std::make_unique<ymir::Saturn>();
    std::span<uint8_t, ymir::sys::kIPLSize> image{data};
    app::session::Start(argv[2]);
    auto sample = [&](uint32_t sp) {
        saturn->mainBus.Poke<uint32_t>(0x06000CF0, sp);
        saturn->mainBus.Poke<uint32_t>(0x06000D00, 1);
        for (int frame = 0; frame < 60; ++frame) {
            app::session::Watch(*saturn);
        }
    };

    saturn->LoadIPL(image);
    sample(1);
    saturn->Reset(true);
    sample(2);
    image.back() ^= 1;
    saturn->LoadIPL(image);
    sample(3);
    std::fill(image.begin(), image.end(), 0);
    saturn->LoadIPL(image);
    sample(4);
    app::session::Finish();
}
