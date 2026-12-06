// titan-rcompare: runs a game on two emulated Saturns in lockstep, one with
// the software (CPU) VDP renderer and one with the Direct3D 12 renderer, and
// compares every frame. The software renderer is the reference.
//
// Usage: titan-rcompare --ipl <titan-ipl.bin> --disc <image> [options]
//   --frames N            frames to run (default 3600, one minute)
//   --input f:btn:len,... pad presses on both machines (S A B C X Y Z L R U D < >)
//   --out <dir>           where the report and pictures go (default rcompare-out)
//   --shots N             most mismatching frames to save as pictures (default 20)
//   --mesh 1              enable the "transparent meshes" enhancement on both
//   --deinterlace 1       enable the deinterlace enhancement on both
//   --reference sw        compare two software renderers (checks that the two
//                         machines stay in step; needs no GPU)
//
// Writes <out>/report.txt (summary), <out>/frames.csv (differing pixels per
// frame) and, for mismatching frames, <out>/NNNNN-sw.png, -hw.png and
// -diff.png (differing pixels in red over a dimmed reference).
//
// The process exit code is 0 when every frame matched, 2 when some differed
// and 1 on errors.

#include <ymir/media/loader/loader.hpp>
#include <ymir/sys/backup_ram.hpp>
#include <ymir/sys/saturn.hpp>

#include <ymir/hw/smpc/peripheral/peripheral_report.hpp>

#include <stb_image_write.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <span>
#include <string>
#include <vector>

#if YMIR_PLATFORM_HAS_DIRECT3D
    #define WIN32_LEAN_AND_MEAN
    #define NOMINMAX
    #include <d3d12.h>
    #include <dxgi1_4.h>
    #include <windows.h>
    #include <wrl/client.h>
using Microsoft::WRL::ComPtr;
#endif

namespace {

// -----------------------------------------------------------------------------
// Frames

struct Frame {
    std::vector<uint32_t> pixels; // R in the low byte (as the software renderer writes them)
    uint32_t width = 0, height = 0;
    bool fresh = false;
};

void SaveRGB(const std::string &path, const Frame &f) {
    std::vector<uint8_t> rgb(size_t(f.width) * f.height * 3);
    for (size_t i = 0; i < size_t(f.width) * f.height; i++) {
        const uint32_t px = f.pixels[i];
        rgb[i * 3 + 0] = px & 0xFF;
        rgb[i * 3 + 1] = (px >> 8) & 0xFF;
        rgb[i * 3 + 2] = (px >> 16) & 0xFF;
    }
    stbi_write_png(path.c_str(), int(f.width), int(f.height), 3, rgb.data(), int(f.width) * 3);
}

void SaveDiff(const std::string &path, const Frame &ref, const Frame &test) {
    std::vector<uint8_t> rgb(size_t(ref.width) * ref.height * 3);
    for (size_t i = 0; i < size_t(ref.width) * ref.height; i++) {
        const uint32_t a = ref.pixels[i] & 0xFFFFFF, b = test.pixels[i] & 0xFFFFFF;
        if (a != b) {
            rgb[i * 3 + 0] = 255;
            rgb[i * 3 + 1] = 0;
            rgb[i * 3 + 2] = 0;
        } else {
            rgb[i * 3 + 0] = (a & 0xFF) / 4;
            rgb[i * 3 + 1] = ((a >> 8) & 0xFF) / 4;
            rgb[i * 3 + 2] = ((a >> 16) & 0xFF) / 4;
        }
    }
    stbi_write_png(path.c_str(), int(ref.width), int(ref.height), 3, rgb.data(), int(ref.width) * 3);
}

void OnSoftwareFrame(uint32_t *fb, uint32_t width, uint32_t height, void *ctx) {
    auto &f = *static_cast<Frame *>(ctx);
    f.pixels.assign(fb, fb + size_t(width) * height);
    f.width = width;
    f.height = height;
    f.fresh = true;
}

// -----------------------------------------------------------------------------
// Scripted input, identical on both machines

struct Press {
    unsigned frame, length;
    uint16_t buttons;
};
std::vector<Press> g_presses;
unsigned g_frameNo = 0;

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
    report.report.controlPad.buttons = static_cast<B>(static_cast<uint16_t>(B::Default) & ~pressed);
}

// -----------------------------------------------------------------------------
// Direct3D 12 output capture

#if YMIR_PLATFORM_HAS_DIRECT3D
struct D3D12Capture {
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Resource> target;   // renderer copies the finished frame here
    ComPtr<ID3D12Resource> readback; // CPU-visible copy
    ComPtr<ID3D12Fence> fence;
    UINT64 fenceValue = 0;
    HANDLE event = nullptr;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};

    // Set by the renderer's request for the current frame.
    ID3D12Fence *computeFence = nullptr;
    UINT64 computeValue = 0;
    uint32_t width = 0, height = 0;
    bool requested = false;

    bool Init(std::string &error) {
        if (FAILED(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)))) {
            error = "no Direct3D 12 device";
            return false;
        }
        D3D12_COMMAND_QUEUE_DESC qd{};
        qd.Type = D3D12_COMMAND_LIST_TYPE_COMPUTE; // same queue type as the renderer
        if (FAILED(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue))) ||
            FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_COMPUTE, IID_PPV_ARGS(&alloc))) ||
            FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_COMPUTE, alloc.Get(), nullptr,
                                             IID_PPV_ARGS(&list)))) {
            error = "could not create command objects";
            return false;
        }
        list->Close();

        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC td{};
        td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        td.Width = ymir::vdp::kMaxResH;
        td.Height = ymir::vdp::kMaxResV;
        td.DepthOrArraySize = 1;
        td.MipLevels = 1;
        td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_COPY_DEST,
                                                   nullptr, IID_PPV_ARGS(&target)))) {
            error = "could not create the capture texture";
            return false;
        }

        UINT64 total = 0;
        device->GetCopyableFootprints(&td, 0, 1, 0, &footprint, nullptr, nullptr, &total);
        heap.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC bd{};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = total;
        bd.Height = 1;
        bd.DepthOrArraySize = 1;
        bd.MipLevels = 1;
        bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST,
                                                   nullptr, IID_PPV_ARGS(&readback)))) {
            error = "could not create the readback buffer";
            return false;
        }
        if (FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) {
            error = "could not create a fence";
            return false;
        }
        event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        return true;
    }

    static ID3D12Resource *OnRequest(ID3D12Fence *computeFence, uint64_t value, uint32_t width, uint32_t height,
                                     void *ctx) {
        auto &self = *static_cast<D3D12Capture *>(ctx);
        self.computeFence = computeFence;
        self.computeValue = value;
        self.width = width;
        self.height = height;
        self.requested = true;
        return self.target.Get();
    }

    // Copies the frame the renderer produced into `out`; waits for the GPU.
    bool Fetch(Frame &out) {
        if (!requested) {
            return false;
        }
        requested = false;
        alloc->Reset();
        list->Reset(alloc.Get(), nullptr);
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = target.Get();
        b.Transition.Subresource = 0;
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        list->ResourceBarrier(1, &b);
        D3D12_TEXTURE_COPY_LOCATION dst{};
        dst.pResource = readback.Get();
        dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dst.PlacedFootprint = footprint;
        D3D12_TEXTURE_COPY_LOCATION src{};
        src.pResource = target.Get();
        src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
        list->ResourceBarrier(1, &b);
        list->Close();

        queue->Wait(computeFence, computeValue); // the renderer's copy into `target`
        ID3D12CommandList *lists[] = {list.Get()};
        queue->ExecuteCommandLists(1, lists);
        queue->Signal(fence.Get(), ++fenceValue);
        if (fence->GetCompletedValue() < fenceValue) {
            fence->SetEventOnCompletion(fenceValue, event);
            WaitForSingleObject(event, INFINITE);
        }

        void *data = nullptr;
        D3D12_RANGE range{0, SIZE_T(footprint.Footprint.RowPitch) * height};
        if (FAILED(readback->Map(0, &range, &data))) {
            return false;
        }
        out.width = width;
        out.height = height;
        out.pixels.resize(size_t(width) * height);
        for (uint32_t y = 0; y < height; y++) {
            std::memcpy(&out.pixels[size_t(y) * width],
                        static_cast<uint8_t *>(data) + footprint.Offset + size_t(y) * footprint.Footprint.RowPitch,
                        size_t(width) * 4);
        }
        D3D12_RANGE none{0, 0};
        readback->Unmap(0, &none);
        out.fresh = true;
        return true;
    }
};
#endif

// -----------------------------------------------------------------------------
// Machines

std::unique_ptr<ymir::Saturn> MakeSaturn(std::span<uint8_t, ymir::sys::kIPLSize> ipl, const std::string &discPath,
                                         bool mesh, bool deinterlace, std::string &error) {
    auto saturn = std::make_unique<ymir::Saturn>();
    // Identical, deterministic set-up on both machines.
    saturn->configuration.rtc.mode = ymir::core::config::rtc::Mode::Virtual;
    saturn->configuration.rtc.virtHardResetStrategy = ymir::core::config::rtc::HardResetStrategy::ResetToFixedTime;
    saturn->VDP.ModifyEnhancements([&](ymir::vdp::config::Enhancements &e) {
        e.deinterlace = deinterlace;
        e.transparentMeshes = mesh;
    });
    saturn->LoadIPL(ipl);
    {
        ymir::bup::BackupMemory bram;
        bram.CreateInMemory(ymir::bup::BackupMemorySize::_256Kbit);
        saturn->mem.SetInternalBackupRAM(std::move(bram));
    }
    ymir::media::Disc disc;
    if (!ymir::media::LoadDisc(discPath, disc, false, [](ymir::media::MessageType, std::string msg) {
            std::fprintf(stderr, "disc: %s\n", msg.c_str());
        })) {
        error = "could not load disc " + discPath;
        return nullptr;
    }
    saturn->LoadDisc(std::move(disc));
    saturn->CloseTray();
    saturn->SMPC.GetPeripheralPort1().SetPeripheralReportCallback({nullptr, PadReport});
    saturn->SMPC.GetPeripheralPort1().ConnectControlPad();
    saturn->Reset(true);
    return saturn;
}

} // namespace

int main(int argc, char **argv) {
    std::string iplPath, discPath, outDir = "rcompare-out", reference = "hw";
    unsigned frames = 3600, maxShots = 20;
    bool mesh = false, deinterlace = false;
    for (int i = 1; i + 1 < argc; i += 2) {
        const std::string a = argv[i], v = argv[i + 1];
        if (a == "--ipl") {
            iplPath = v;
        } else if (a == "--disc") {
            discPath = v;
        } else if (a == "--frames") {
            frames = unsigned(std::stoul(v));
        } else if (a == "--out") {
            outDir = v;
        } else if (a == "--shots") {
            maxShots = unsigned(std::stoul(v));
        } else if (a == "--mesh") {
            mesh = v != "0";
        } else if (a == "--deinterlace") {
            deinterlace = v != "0";
        } else if (a == "--reference") {
            reference = v == "sw" ? "sw" : "hw";
        } else if (a == "--input") {
            size_t pos = 0;
            while (pos < v.size()) {
                size_t end = v.find(',', pos);
                if (end == std::string::npos) {
                    end = v.size();
                }
                const std::string item = v.substr(pos, end - pos);
                const size_t c1 = item.find(':'), c2 = item.rfind(':');
                if (c1 != std::string::npos && c2 != c1) {
                    g_presses.push_back({unsigned(std::stoul(item.substr(0, c1))),
                                         unsigned(std::stoul(item.substr(c2 + 1))),
                                         ParseButtons(item.substr(c1 + 1, c2 - c1 - 1))});
                }
                pos = end + 1;
            }
        }
    }
    if (iplPath.empty() || discPath.empty()) {
        std::fprintf(stderr, "usage: titan-rcompare --ipl <titan-ipl.bin> --disc <image> [options]\n");
        return 1;
    }

    std::ifstream in(iplPath, std::ios::binary);
    std::vector<uint8_t> ipl((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (ipl.size() != ymir::sys::kIPLSize) {
        std::fprintf(stderr, "IPL image must be %zu bytes\n", ymir::sys::kIPLSize);
        return 1;
    }
    std::span<uint8_t, ymir::sys::kIPLSize> iplSpan(ipl.data(), ipl.size());

    std::string error;
    auto ref = MakeSaturn(iplSpan, discPath, mesh, deinterlace, error);
    auto test = ref ? MakeSaturn(iplSpan, discPath, mesh, deinterlace, error) : nullptr;
    if (!test) {
        std::fprintf(stderr, "%s\n", error.c_str());
        return 1;
    }

    Frame refFrame, testFrame;
    ref->VDP.SetSoftwareRenderCallback({&refFrame, OnSoftwareFrame});
    const bool useHW = reference == "hw";
#if YMIR_PLATFORM_HAS_DIRECT3D
    D3D12Capture capture;
    if (useHW) {
        if (!capture.Init(error)) {
            std::fprintf(stderr, "Direct3D 12: %s\n", error.c_str());
            return 1;
        }
        auto result = test->VDP.UseDirect3D12Renderer(capture.device.Get());
        if (!result) {
            std::fprintf(stderr, "Direct3D 12 renderer: %s\n", result.Error().message.c_str());
            return 1;
        }
        test->VDP.SetDirect3D12FrameCopyRequestCallback({&capture, D3D12Capture::OnRequest});
    }
#else
    if (useHW) {
        std::fprintf(stderr, "this build has no Direct3D 12 renderer; use --reference sw\n");
        return 1;
    }
#endif
    if (!useHW) {
        test->VDP.SetSoftwareRenderCallback({&testFrame, OnSoftwareFrame});
    }

    std::filesystem::create_directories(outDir);
    std::ofstream csv(outDir + "/frames.csv");
    csv << "frame,width,height,differing_pixels\n";

    unsigned compared = 0, differing = 0, shots = 0, firstDiff = ~0u, worstFrame = 0, sizeMismatch = 0;
    uint64_t worstCount = 0;
    for (g_frameNo = 0; g_frameNo < frames; g_frameNo++) {
        refFrame.fresh = testFrame.fresh = false;
        ref->RunFrame();
        test->RunFrame();
#if YMIR_PLATFORM_HAS_DIRECT3D
        if (useHW) {
            capture.Fetch(testFrame);
        }
#endif
        if (!refFrame.fresh || !testFrame.fresh) {
            continue;
        }
        compared++;
        uint64_t count = 0;
        if (refFrame.width != testFrame.width || refFrame.height != testFrame.height) {
            count = uint64_t(refFrame.width) * refFrame.height;
            sizeMismatch++;
        } else {
            for (size_t i = 0; i < refFrame.pixels.size(); i++) {
                count += (refFrame.pixels[i] & 0xFFFFFF) != (testFrame.pixels[i] & 0xFFFFFF);
            }
        }
        csv << g_frameNo << ',' << testFrame.width << ',' << testFrame.height << ',' << count << '\n';
        if (count == 0) {
            continue;
        }
        differing++;
        if (firstDiff == ~0u) {
            firstDiff = g_frameNo;
        }
        if (count > worstCount) {
            worstCount = count;
            worstFrame = g_frameNo;
        }
        // Save the first mismatching frames, then every 60th, up to the limit.
        if (shots < maxShots && (shots < maxShots / 2 || g_frameNo % 60 == 0) &&
            refFrame.width == testFrame.width && refFrame.height == testFrame.height) {
            char base[64];
            std::snprintf(base, sizeof(base), "/%05u", g_frameNo);
            SaveRGB(outDir + base + "-sw.png", refFrame);
            SaveRGB(outDir + base + "-hw.png", testFrame);
            SaveDiff(outDir + base + "-diff.png", refFrame, testFrame);
            shots++;
        }
        if (g_frameNo % 600 == 0) {
            std::fflush(stdout);
        }
    }

    std::ofstream report(outDir + "/report.txt");
    char text[512];
    std::snprintf(text, sizeof(text),
                  "disc: %s\nrenderer under test: %s\nframes run: %u\nframes compared: %u\n"
                  "frames differing: %u\nsize mismatches: %u\nfirst differing frame: %s\n"
                  "worst frame: %u (%llu pixels)\npictures saved: %u\n",
                  discPath.c_str(), useHW ? "Direct3D 12" : "software (self-check)", frames, compared, differing,
                  sizeMismatch, firstDiff == ~0u ? "none" : std::to_string(firstDiff).c_str(), worstFrame,
                  (unsigned long long)worstCount, shots);
    report << text;
    std::fputs(text, stdout);
    return differing == 0 ? 0 : 2;
}
