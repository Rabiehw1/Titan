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
//   --scale N             internal resolution scale of the GPU renderer under test
//                         (frames are compared at the block centres; --hires
//                         DIR also saves every --hires-every'th frame at full size)
//   --deinterlace 1       enable the deinterlace enhancement on both
//   --reference sw        compare two software renderers (checks that the two
//                         machines stay in step; needs no GPU)
//   --reference vk        test the Vulkan renderer instead of Direct3D 12
//   --vkdevice N          Vulkan physical device index (default: first discrete
//                         GPU, else the first device)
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
#include <optional>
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

#if YMIR_PLATFORM_HAS_VULKAN
    #include <ymir/gpu/vulkan/vulkan_api.hpp>
    #include <mutex>
#endif

namespace {

// -----------------------------------------------------------------------------
// Frames

struct Frame {
    std::vector<uint32_t> pixels; // R in the low byte (as the software renderer writes them)
    uint32_t width = 0, height = 0, scale = 1;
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
    uint32_t width = 0, height = 0, scale = 1;
    bool requested = false;
    bool submitted = false;

    bool Init(uint32_t scale, std::string &error) {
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
        td.Width = ymir::vdp::kMaxResH * scale;
        td.Height = ymir::vdp::kMaxResV * scale;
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
                                     uint32_t scale, void *ctx) {
        auto &self = *static_cast<D3D12Capture *>(ctx);
        self.computeFence = computeFence;
        self.computeValue = value;
        self.width = width * scale;
        self.height = height * scale;
        self.scale = scale;
        self.requested = true;
        return self.target.Get();
    }

    // Copies the frame the renderer produced into `out`; waits for the GPU.
    static void OnSubmitted(bool success, void *ctx) {
        static_cast<D3D12Capture *>(ctx)->submitted = success;
    }

    bool Fetch(Frame &out) {
        const bool ready = requested && submitted;
        submitted = requested = false;
        if (!ready) {
            return false;
        }
        if (FAILED(alloc->Reset()) || FAILED(list->Reset(alloc.Get(), nullptr))) {
            return false;
        }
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
        if (FAILED(list->Close()) || FAILED(queue->Wait(computeFence, computeValue))) {
            return false;
        }
        ID3D12CommandList *lists[] = {list.Get()};
        queue->ExecuteCommandLists(1, lists);
        if (FAILED(queue->Signal(fence.Get(), ++fenceValue))) {
            return false;
        }
        if (fence->GetCompletedValue() < fenceValue &&
            (FAILED(fence->SetEventOnCompletion(fenceValue, event)) ||
             WaitForSingleObject(event, 5000) != WAIT_OBJECT_0)) {
            return false;
        }
        if (fence->GetCompletedValue() == UINT64_MAX) {
            return false;
        }

        void *data = nullptr;
        D3D12_RANGE range{0, SIZE_T(footprint.Footprint.RowPitch) * height};
        if (FAILED(readback->Map(0, &range, &data))) {
            return false;
        }
        out.width = width;
        out.height = height;
        out.scale = scale;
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

#if YMIR_PLATFORM_HAS_VULKAN
// -----------------------------------------------------------------------------
// Vulkan capture: the renderer copies the finished frame into `target`, which is
// then copied into a host-visible buffer.

    #if VK_HEADER_VERSION >= 301
using RcVkDynamicLoader = vk::detail::DynamicLoader;
    #else
using RcVkDynamicLoader = vk::DynamicLoader;
    #endif

struct VulkanCapture {
    RcVkDynamicLoader loader;
    vk::Instance instance;
    vk::PhysicalDevice physicalDevice;
    vk::Device device;
    uint32_t queueFamily = 0;
    vk::Queue queue;
    std::mutex queueMutex;
    vk::Image target;
    vk::DeviceMemory targetMemory;
    vk::Buffer readback;
    vk::DeviceMemory readbackMemory;
    void *readbackPtr = nullptr;
    vk::CommandPool pool;
    vk::CommandBuffer cmd;
    vk::Fence fence;

    vk::Semaphore timeline;
    uint64_t timelineValue = 0;
    uint32_t width = 0, height = 0, scale = 1;
    bool requested = false;
    bool submitted = false;

    ~VulkanCapture() {
        if (device) {
            (void)device.waitIdle();
            device.destroyFence(fence);
            device.destroyCommandPool(pool);
            device.destroyBuffer(readback);
            device.freeMemory(readbackMemory);
            device.destroyImage(target);
            device.freeMemory(targetMemory);
            device.destroy();
        }
        if (instance) {
            instance.destroy();
        }
    }

    std::optional<uint32_t> FindMemory(uint32_t bits, vk::MemoryPropertyFlags flags) {
        const auto props = physicalDevice.getMemoryProperties();
        for (uint32_t i = 0; i < props.memoryTypeCount; i++) {
            if ((bits & (1u << i)) && (props.memoryTypes[i].propertyFlags & flags) == flags) {
                return i;
            }
        }
        return std::nullopt;
    }

    bool Init(int deviceIndex, uint32_t scale, std::string &error) {
        VULKAN_HPP_DEFAULT_DISPATCHER.init(loader.getProcAddress<PFN_vkGetInstanceProcAddr>("vkGetInstanceProcAddr"));
        const vk::ApplicationInfo app{
            .pApplicationName = "titan-rcompare",
            .apiVersion = VK_API_VERSION_1_2,
        };
        auto [ir, inst] = vk::createInstance(vk::InstanceCreateInfo{.pApplicationInfo = &app});
        if (ir != vk::Result::eSuccess) {
            error = "could not create instance: " + vk::to_string(ir);
            return false;
        }
        instance = inst;
        VULKAN_HPP_DEFAULT_DISPATCHER.init(instance);

        auto [er, devices] = instance.enumeratePhysicalDevices();
        if (er != vk::Result::eSuccess || devices.empty()) {
            error = "no Vulkan devices";
            return false;
        }
        for (size_t i = 0; i < devices.size(); i++) {
            const auto p = devices[i].getProperties();
            std::fprintf(stderr, "vulkan device %zu: %s\n", i, p.deviceName.data());
        }
        if (deviceIndex >= 0 && size_t(deviceIndex) < devices.size()) {
            physicalDevice = devices[deviceIndex];
        } else {
            physicalDevice = devices[0];
            for (auto &d : devices) {
                if (d.getProperties().deviceType == vk::PhysicalDeviceType::eDiscreteGpu) {
                    physicalDevice = d;
                    break;
                }
            }
        }
        const auto props = physicalDevice.getProperties();
        std::fprintf(stderr, "using vulkan device: %s\n", props.deviceName.data());

        const auto families = physicalDevice.getQueueFamilyProperties();
        bool found = false;
        for (uint32_t i = 0; i < families.size(); i++) {
            if (families[i].queueFlags & vk::QueueFlagBits::eCompute) {
                queueFamily = i;
                found = true;
                break;
            }
        }
        if (!found) {
            error = "no compute queue";
            return false;
        }

        const float priority = 1.0f;
        const vk::DeviceQueueCreateInfo queueInfo{
            .queueFamilyIndex = queueFamily,
            .queueCount = 1,
            .pQueuePriorities = &priority,
        };
        vk::PhysicalDeviceVulkan12Features features12{.scalarBlockLayout = VK_TRUE, .timelineSemaphore = VK_TRUE};
        vk::PhysicalDeviceFeatures2 features{.pNext = &features12};
        features.features.shaderStorageImageExtendedFormats = VK_TRUE;
        features.features.shaderInt64 = physicalDevice.getFeatures().shaderInt64;
        const char *extensions[] = {VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME};
        const vk::DeviceCreateInfo deviceInfo{
            .pNext = &features,
            .queueCreateInfoCount = 1,
            .pQueueCreateInfos = &queueInfo,
            .enabledExtensionCount = 1,
            .ppEnabledExtensionNames = extensions,
        };
        auto [dr, dev] = physicalDevice.createDevice(deviceInfo);
        if (dr != vk::Result::eSuccess) {
            error = "could not create device: " + vk::to_string(dr);
            return false;
        }
        device = dev;
        VULKAN_HPP_DEFAULT_DISPATCHER.init(device);
        queue = device.getQueue(queueFamily, 0);

        // Target image
        const vk::ImageCreateInfo imageInfo{
            .imageType = vk::ImageType::e2D,
            .format = vk::Format::eR8G8B8A8Unorm,
            .extent = {ymir::vdp::kMaxResH * scale, ymir::vdp::kMaxResV * scale, 1},
            .mipLevels = 1,
            .arrayLayers = 1,
            .samples = vk::SampleCountFlagBits::e1,
            .tiling = vk::ImageTiling::eOptimal,
            .usage = vk::ImageUsageFlagBits::eTransferSrc | vk::ImageUsageFlagBits::eTransferDst |
                     vk::ImageUsageFlagBits::eSampled,
            .initialLayout = vk::ImageLayout::eUndefined,
        };
        target = device.createImage(imageInfo).value;
        const auto imageReq = device.getImageMemoryRequirements(target);
        targetMemory =
            device
                .allocateMemory({.allocationSize = imageReq.size,
                                 .memoryTypeIndex = *FindMemory(imageReq.memoryTypeBits,
                                                                vk::MemoryPropertyFlagBits::eDeviceLocal)})
                .value;
        (void)device.bindImageMemory(target, targetMemory, 0);

        // Readback buffer
        const vk::DeviceSize size = vk::DeviceSize(ymir::vdp::kMaxResH) * ymir::vdp::kMaxResV * 4 * scale * scale;
        readback = device.createBuffer({.size = size, .usage = vk::BufferUsageFlagBits::eTransferDst}).value;
        const auto bufferReq = device.getBufferMemoryRequirements(readback);
        const auto hostType =
            FindMemory(bufferReq.memoryTypeBits,
                       vk::MemoryPropertyFlagBits::eHostVisible | vk::MemoryPropertyFlagBits::eHostCoherent);
        if (!hostType) {
            error = "no host-visible memory";
            return false;
        }
        readbackMemory = device.allocateMemory({.allocationSize = bufferReq.size, .memoryTypeIndex = *hostType}).value;
        (void)device.bindBufferMemory(readback, readbackMemory, 0);
        readbackPtr = device.mapMemory(readbackMemory, 0, VK_WHOLE_SIZE).value;

        pool = device.createCommandPool({.flags = vk::CommandPoolCreateFlagBits::eResetCommandBuffer,
                                         .queueFamilyIndex = queueFamily})
                   .value;
        cmd = device
                  .allocateCommandBuffers(
                      {.commandPool = pool, .level = vk::CommandBufferLevel::ePrimary, .commandBufferCount = 1})
                  .value[0];
        fence = device.createFence({}).value;

        // Move the target image to the layout the renderer expects it in
        (void)cmd.begin(vk::CommandBufferBeginInfo{.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit});
        const vk::ImageMemoryBarrier barrier{
            .dstAccessMask = vk::AccessFlagBits::eTransferWrite | vk::AccessFlagBits::eTransferRead,
            .oldLayout = vk::ImageLayout::eUndefined,
            .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = target,
            .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
        };
        cmd.pipelineBarrier(vk::PipelineStageFlagBits::eTopOfPipe, vk::PipelineStageFlagBits::eTransfer, {}, {}, {},
                            barrier);
        if (cmd.end() != vk::Result::eSuccess || !Submit()) {
            error = "could not initialize the Vulkan capture image";
            return false;
        }
        return true;
    }

    bool Submit() {
        {
            std::unique_lock lock{queueMutex};
            if (queue.submit(vk::SubmitInfo{.commandBufferCount = 1, .pCommandBuffers = &cmd}, fence) !=
                vk::Result::eSuccess) {
                return false;
            }
        }
        return device.waitForFences(fence, VK_TRUE, 5'000'000'000ull) == vk::Result::eSuccess &&
               device.resetFences(fence) == vk::Result::eSuccess;
    }

    ymir::vdp::VulkanRendererDeviceInfo DeviceInfo() {
        return {
            .physicalDevice = physicalDevice,
            .device = device,
            .queueFamilyIndex = queueFamily,
            .queue = queue,
            .queueMutex = &queueMutex,
        };
    }

    static vk::Image OnRequest(vk::Semaphore sem, uint64_t value, uint32_t w, uint32_t h, uint32_t scale, void *ctx) {
        auto &self = *static_cast<VulkanCapture *>(ctx);
        self.timeline = sem;
        self.timelineValue = value;
        self.width = w * scale;
        self.height = h * scale;
        self.scale = scale;
        self.requested = true;
        return self.target;
    }

    static void OnSubmitted(bool success, void *ctx) {
        static_cast<VulkanCapture *>(ctx)->submitted = success;
    }

    bool Fetch(Frame &out) {
        const bool ready = requested && submitted;
        submitted = requested = false;
        if (!ready) {
            return false;
        }
        const vk::SemaphoreWaitInfo waitInfo{
            .semaphoreCount = 1,
            .pSemaphores = &timeline,
            .pValues = &timelineValue,
        };
        if (device.waitSemaphores(waitInfo, 5'000'000'000ull) != vk::Result::eSuccess) {
            return false;
        }
        if (cmd.reset() != vk::Result::eSuccess ||
            cmd.begin(vk::CommandBufferBeginInfo{.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit}) !=
                vk::Result::eSuccess) {
            return false;
        }
        const vk::BufferImageCopy region{
            .bufferOffset = 0,
            .bufferRowLength = width,
            .bufferImageHeight = height,
            .imageSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
            .imageOffset = {0, 0, 0},
            .imageExtent = {width, height, 1},
        };
        const vk::ImageSubresourceRange range{vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1};
        vk::ImageMemoryBarrier layout{
            .srcAccessMask = vk::AccessFlagBits::eShaderRead,
            .dstAccessMask = vk::AccessFlagBits::eTransferRead,
            .oldLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
            .newLayout = vk::ImageLayout::eTransferSrcOptimal,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = target,
            .subresourceRange = range,
        };
        cmd.pipelineBarrier(vk::PipelineStageFlagBits::eAllCommands, vk::PipelineStageFlagBits::eTransfer, {}, {}, {},
                            layout);
        cmd.copyImageToBuffer(target, vk::ImageLayout::eTransferSrcOptimal, readback, region);
        std::swap(layout.oldLayout, layout.newLayout);
        std::swap(layout.srcAccessMask, layout.dstAccessMask);
        cmd.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer, vk::PipelineStageFlagBits::eAllCommands, {}, {}, {},
                            layout);
        const vk::MemoryBarrier toHost{.srcAccessMask = vk::AccessFlagBits::eTransferWrite,
                                       .dstAccessMask = vk::AccessFlagBits::eHostRead};
        cmd.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer, vk::PipelineStageFlagBits::eHost, {}, toHost, {},
                            {});
        if (cmd.end() != vk::Result::eSuccess || !Submit()) {
            return false;
        }
        out.width = width;
        out.height = height;
        out.scale = scale;
        out.pixels.resize(size_t(width) * height);
        std::memcpy(out.pixels.data(), readbackPtr, out.pixels.size() * 4);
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
    int vkDevice = -1;
    unsigned frames = 3600, maxShots = 20;
    bool mesh = false, deinterlace = false;
    uint32_t scale = 1, hiresEvery = 300;
    std::vector<std::pair<unsigned, uint32_t>> scaleSwitches;
    bool smoothBackgrounds = false;
    unsigned dumpFrom = 1, dumpTo = 0, dumpEvery = 1;
    std::string hiresDir;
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
        } else if (a == "--scale") {
            scale = std::clamp<uint32_t>(std::stoul(v), 1u, ymir::vdp::config::Enhancements::kMaxResolutionScale);
        } else if (a == "--hires") {
            hiresDir = v;
        } else if (a == "--dump") {
            // FROM:TO[:EVERY] saves the reference (software) frames in that range to <out>/dump
            const size_t c1 = v.find(':'), c2 = v.find(':', c1 + 1);
            dumpFrom = unsigned(std::stoul(v.substr(0, c1)));
            dumpTo = unsigned(std::stoul(v.substr(c1 + 1, c2 == std::string::npos ? std::string::npos : c2 - c1 - 1)));
            if (c2 != std::string::npos) {
                dumpEvery = std::max(1u, unsigned(std::stoul(v.substr(c2 + 1))));
            }
        } else if (a == "--smooth") {
            smoothBackgrounds = v != "0";
        } else if (a == "--switch-scale") {
            // FRAME:SCALE[,FRAME:SCALE...] changes the internal resolution scale while running
            for (size_t pos = 0; pos < v.size();) {
                size_t end = v.find(',', pos);
                const std::string item = v.substr(pos, end == std::string::npos ? std::string::npos : end - pos);
                const size_t colon = item.find(':');
                if (colon == std::string::npos) {
                    std::fprintf(stderr, "invalid scale switch: %s\n", item.c_str());
                    return 1;
                }
                const auto nextScale = std::clamp<uint32_t>(std::stoul(item.substr(colon + 1)), 1u,
                    ymir::vdp::config::Enhancements::kMaxResolutionScale);
                scaleSwitches.emplace_back(std::stoul(item.substr(0, colon)), nextScale);
                pos = end == std::string::npos ? v.size() : end + 1;
            }
        } else if (a == "--hires-every") {
            hiresEvery = std::max(1, std::stoi(v));
        } else if (a == "--mesh") {
            mesh = v != "0";
        } else if (a == "--deinterlace") {
            deinterlace = v != "0";
        } else if (a == "--reference") {
            reference = v == "sw" ? "sw" : v == "vk" ? "vk" : "hw";
        } else if (a == "--vkdevice") {
            vkDevice = std::stoi(v);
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
    const bool useVK = reference == "vk";
    const bool useHW = reference == "hw";
#if YMIR_PLATFORM_HAS_VULKAN
    VulkanCapture vkCapture;
    if (useVK) {
        if (!vkCapture.Init(vkDevice, scaleSwitches.empty() ? scale : 5, error)) {
            std::fprintf(stderr, "Vulkan: %s\n", error.c_str());
            return 1;
        }
        auto result = test->VDP.UseVulkanRenderer(vkCapture.DeviceInfo());
        if (!result) {
            std::fprintf(stderr, "Vulkan renderer: %s\n", result.Error().message.c_str());
            return 1;
        }
        test->VDP.SetVulkanFrameCopyRequestCallback({&vkCapture, VulkanCapture::OnRequest});
        test->VDP.SetVulkanFrameCopySubmittedCallback({&vkCapture, VulkanCapture::OnSubmitted});
        test->VDP.ModifyEnhancements([&](ymir::vdp::config::Enhancements &e) { e.resolutionScale = scale;
            e.smoothBackgrounds = smoothBackgrounds;
        });
    }
#else
    if (useVK) {
        std::fprintf(stderr, "this build has no Vulkan renderer\n");
        return 1;
    }
#endif
#if YMIR_PLATFORM_HAS_DIRECT3D
    D3D12Capture capture;
    if (useHW) {
        if (!capture.Init(scaleSwitches.empty() ? scale : 5, error)) {
            std::fprintf(stderr, "Direct3D 12: %s\n", error.c_str());
            return 1;
        }
        auto result = test->VDP.UseDirect3D12Renderer(capture.device.Get());
        if (!result) {
            std::fprintf(stderr, "Direct3D 12 renderer: %s\n", result.Error().message.c_str());
            return 1;
        }
        test->VDP.SetDirect3D12FrameCopyRequestCallback({&capture, D3D12Capture::OnRequest});
        test->VDP.SetDirect3D12FrameCopySubmittedCallback({&capture, D3D12Capture::OnSubmitted});
        test->VDP.ModifyEnhancements([&](ymir::vdp::config::Enhancements &e) { e.resolutionScale = scale;
            e.smoothBackgrounds = smoothBackgrounds;
        });
    }
#else
    if (useHW) {
        std::fprintf(stderr, "this build has no Direct3D 12 renderer; use --reference sw\n");
        return 1;
    }
#endif
    if (!useHW && !useVK) {
        test->VDP.SetSoftwareRenderCallback({&testFrame, OnSoftwareFrame});
    }

    std::filesystem::create_directories(outDir);
    std::ofstream csv(outDir + "/frames.csv");
    csv << "frame,width,height,differing_pixels\n";

    unsigned compared = 0, differing = 0, shots = 0, firstDiff = ~0u, worstFrame = 0, sizeMismatch = 0;
    unsigned missing = 0, captureFailures = 0, scaledFrames = 0;
    uint64_t worstCount = 0;
    for (g_frameNo = 0; g_frameNo < frames; g_frameNo++) {
        refFrame.fresh = testFrame.fresh = false;
        ref->RunFrame();
        for (auto [frame, newScale] : scaleSwitches) {
            if (frame == g_frameNo) {
                std::fprintf(stderr, "frame %u: switching scale to %u\n", frame, newScale);
                test->VDP.ModifyEnhancements([&](ymir::vdp::config::Enhancements &e) { e.resolutionScale = newScale; });
            }
        }
        test->RunFrame();
#if YMIR_PLATFORM_HAS_DIRECT3D
        if (useHW) {
            if (capture.requested && !capture.Fetch(testFrame)) {
                ++captureFailures;
                break;
            }
        }
#endif
#if YMIR_PLATFORM_HAS_VULKAN
        if (useVK) {
            if (vkCapture.requested && !vkCapture.Fetch(testFrame)) {
                ++captureFailures;
                break;
            }
        }
#endif
        if (auto *renderer = test->VDP.GetRenderer().AsHardwareRenderer(); renderer && renderer->HasFailed()) {
            ++captureFailures;
            break;
        }
        if (refFrame.fresh && g_frameNo >= dumpFrom && g_frameNo <= dumpTo && (g_frameNo - dumpFrom) % dumpEvery == 0) {
            std::filesystem::create_directories(outDir + "/dump");
            char base[64];
            std::snprintf(base, sizeof(base), "/dump/%05u.png", g_frameNo);
            SaveRGB(outDir + base, refFrame);
        }
        if (!refFrame.fresh || !testFrame.fresh) {
            missing += refFrame.fresh != testFrame.fresh;
            continue;
        }
        const uint32_t scale = testFrame.scale;
        scaledFrames += scale > 1;
        if (scale > 1 && testFrame.width == refFrame.width * scale && testFrame.height == refFrame.height * scale) {
            if (!hiresDir.empty() && g_frameNo % hiresEvery == 0) {
                char base[64];
                std::snprintf(base, sizeof(base), "/%05u-hires.png", g_frameNo);
                SaveRGB(hiresDir + base, testFrame);
            }
            // Compare at the centre of each block
            Frame down;
            down.width = refFrame.width;
            down.height = refFrame.height;
            down.pixels.resize(size_t(down.width) * down.height);
            for (uint32_t y = 0; y < down.height; y++) {
                for (uint32_t x = 0; x < down.width; x++) {
                    down.pixels[size_t(y) * down.width + x] =
                        testFrame.pixels[size_t(y * scale + scale / 2) * testFrame.width + x * scale + scale / 2];
                }
            }
            down.fresh = true;
            testFrame = std::move(down);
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
                  "worst frame: %u (%llu pixels)\npictures saved: %u\n"
                  "scaled frames: %u\nmissing frames: %u\ncapture failures: %u\n",
                  discPath.c_str(), useHW ? "Direct3D 12" : useVK ? "Vulkan" : "software (self-check)", frames, compared, differing,
                  sizeMismatch, firstDiff == ~0u ? "none" : std::to_string(firstDiff).c_str(), worstFrame,
                  (unsigned long long)worstCount, shots, scaledFrames, missing, captureFailures);
    report << text;
    std::fputs(text, stdout);
    // Drop the GPU renderer while its device still exists
    test->VDP.UseNullRenderer();
    if (compared == 0 || missing != 0 || captureFailures != 0) {
        return 1;
    }
    return differing == 0 ? 0 : 2;
}
