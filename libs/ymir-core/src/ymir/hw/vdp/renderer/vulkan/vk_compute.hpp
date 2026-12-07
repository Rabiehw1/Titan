#pragma once

/**
@file
@brief Small compute helpers for the Vulkan VDP renderer.

The Vulkan renderer is a port of the Direct3D 12 renderer and keeps its structure: resources with shader views,
descriptor tables made of views, "root signatures" with a block of 32-bit constants and compute dispatches recorded
through a command recorder. The types here provide that model on top of Vulkan:

- every buffer and image lives in its own device memory allocation
- images stay in the GENERAL layout for their whole life
- constants (HLSL `cbuffer` at b0) are written to a per-frame uniform ring and bound at binding 0
- SRVs (`tN`) bind at binding N and UAVs (`uN`) at binding 32+N, through push descriptors; shaders are compiled with
  `-fvk-u-shift 32 0 -fvk-use-dx-layout`
- pipelines are created on first use for each combination of shader and descriptor types
- synchronization is coarse: a global memory barrier between dependent operations
*/

#include <ymir/gpu/vulkan/vulkan_api.hpp>

#include <ymir/core/types.hpp>

#include <array>
#include <cassert>
#include <cstring>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace ymir::vdp::vkc {

/// @brief Device-level objects shared by all helpers.
struct Context {
    vk::Device device;
    vk::PhysicalDevice physicalDevice;
    vk::PhysicalDeviceMemoryProperties memProps;
    vk::DeviceSize uboAlignment = 256;

    std::optional<uint32> FindMemoryType(uint32 typeBits, vk::MemoryPropertyFlags required,
                                         vk::MemoryPropertyFlags preferred = {}) const {
        std::optional<uint32> fallback;
        for (uint32 i = 0; i < memProps.memoryTypeCount; ++i) {
            if ((typeBits & (1u << i)) == 0) {
                continue;
            }
            const auto flags = memProps.memoryTypes[i].propertyFlags;
            if ((flags & required) != required || (flags & vk::MemoryPropertyFlagBits::eProtected)) {
                continue;
            }
            if ((flags & preferred) == preferred) {
                return i;
            }
            if (!fallback) {
                fallback = i;
            }
        }
        return fallback;
    }
};

/// @brief Kind of shader binding a view is used as.
enum class ViewKind : uint8 {
    StorageBuffer,      ///< (RW)StructuredBuffer, (RW)ByteAddressBuffer
    UniformTexelBuffer, ///< Buffer<T>
    StorageTexelBuffer, ///< RWBuffer<T>
    SampledImage,       ///< Texture2D(Array)<T>
    StorageImage,       ///< RWTexture2D(Array)<T>
};

inline vk::DescriptorType ToDescriptorType(ViewKind kind) {
    switch (kind) {
    case ViewKind::StorageBuffer: return vk::DescriptorType::eStorageBuffer;
    case ViewKind::UniformTexelBuffer: return vk::DescriptorType::eUniformTexelBuffer;
    case ViewKind::StorageTexelBuffer: return vk::DescriptorType::eStorageTexelBuffer;
    case ViewKind::SampledImage: return vk::DescriptorType::eSampledImage;
    case ViewKind::StorageImage: return vk::DescriptorType::eStorageImage;
    }
    return vk::DescriptorType::eStorageBuffer;
}

/// @brief A buffer or an image with its memory.
struct Resource {
    Resource() = default;
    Resource(const Resource &) = delete;
    Resource &operator=(const Resource &) = delete;
    Resource(Resource &&o) noexcept {
        *this = std::move(o);
    }
    Resource &operator=(Resource &&o) noexcept {
        if (this != &o) {
            Release();
            ctx = std::exchange(o.ctx, nullptr);
            buffer = std::exchange(o.buffer, nullptr);
            image = std::exchange(o.image, nullptr);
            memory = std::exchange(o.memory, nullptr);
            size = std::exchange(o.size, 0);
            mapped = std::exchange(o.mapped, nullptr);
            format = o.format;
            width = o.width;
            height = o.height;
            layers = o.layers;
            bufferViews = std::move(o.bufferViews);
            imageViews = std::move(o.imageViews);
            name = std::move(o.name);
        }
        return *this;
    }
    ~Resource() {
        Release();
    }

    void Release() {
        if (ctx == nullptr) {
            return;
        }
        vk::Device dev = ctx->device;
        for (auto view : bufferViews) {
            dev.destroyBufferView(view);
        }
        for (auto view : imageViews) {
            dev.destroyImageView(view);
        }
        bufferViews.clear();
        imageViews.clear();
        if (mapped != nullptr) {
            dev.unmapMemory(memory);
            mapped = nullptr;
        }
        if (buffer) {
            dev.destroyBuffer(buffer);
            buffer = nullptr;
        }
        if (image) {
            dev.destroyImage(image);
            image = nullptr;
        }
        if (memory) {
            dev.freeMemory(memory);
            memory = nullptr;
        }
        ctx = nullptr;
    }

    Resource *GetPointer() {
        return this;
    }

    Context *ctx = nullptr;
    vk::Buffer buffer;
    vk::Image image;
    vk::DeviceMemory memory;
    vk::DeviceSize size = 0;
    void *mapped = nullptr;
    vk::Format format = vk::Format::eUndefined;
    uint32 width = 0;
    uint32 height = 0;
    uint32 layers = 1;
    std::vector<vk::BufferView> bufferViews;
    std::vector<vk::ImageView> imageViews;
    std::string name;
};

/// @brief A shader view of a resource (stands in for a D3D12 SRV or UAV descriptor).
struct View {
    ViewKind kind = ViewKind::StorageBuffer;
    bool uav = false;
    Resource *res = nullptr;
    vk::BufferView bufferView;
    vk::ImageView imageView;
};

/// @brief Allocates and binds memory for a buffer or image.
inline vk::Result AllocateMemory(Context &ctx, Resource &res, vk::MemoryRequirements req,
                                 vk::MemoryPropertyFlags required, vk::MemoryPropertyFlags preferred = {}) {
    auto type = ctx.FindMemoryType(req.memoryTypeBits, required, preferred);
    if (!type) {
        return vk::Result::eErrorOutOfDeviceMemory;
    }
    const vk::MemoryAllocateInfo info{.allocationSize = req.size, .memoryTypeIndex = *type};
    auto [result, memory] = ctx.device.allocateMemory(info);
    if (result != vk::Result::eSuccess) {
        return result;
    }
    res.memory = memory;
    return vk::Result::eSuccess;
}

/// @brief Creates a buffer.
inline vk::Result CreateBuffer(Context &ctx, Resource &res, vk::DeviceSize size, vk::BufferUsageFlags usage,
                               vk::MemoryPropertyFlags required, vk::MemoryPropertyFlags preferred = {},
                               bool map = false) {
    res.Release();
    res.ctx = &ctx;
    res.size = size;
    const vk::BufferCreateInfo info{
        .size = size,
        .usage = usage,
        .sharingMode = vk::SharingMode::eExclusive,
    };
    auto [result, buffer] = ctx.device.createBuffer(info);
    if (result != vk::Result::eSuccess) {
        return result;
    }
    res.buffer = buffer;
    if (auto r = AllocateMemory(ctx, res, ctx.device.getBufferMemoryRequirements(buffer), required, preferred);
        r != vk::Result::eSuccess) {
        return r;
    }
    if (auto r = ctx.device.bindBufferMemory(buffer, res.memory, 0); r != vk::Result::eSuccess) {
        return r;
    }
    if (map) {
        auto [mr, ptr] = ctx.device.mapMemory(res.memory, 0, VK_WHOLE_SIZE);
        if (mr != vk::Result::eSuccess) {
            return mr;
        }
        res.mapped = ptr;
    }
    return vk::Result::eSuccess;
}

/// @brief Creates a 2D image (array). Images are used in the GENERAL layout; call `Recorder::InitImage` once before
/// using them.
inline vk::Result CreateImage(Context &ctx, Resource &res, vk::Format format, uint32 width, uint32 height,
                              uint32 layers, vk::ImageUsageFlags usage) {
    res.Release();
    res.ctx = &ctx;
    res.format = format;
    res.width = width;
    res.height = height;
    res.layers = layers;
    const vk::ImageCreateInfo info{
        .imageType = vk::ImageType::e2D,
        .format = format,
        .extent = {width, height, 1},
        .mipLevels = 1,
        .arrayLayers = layers,
        .samples = vk::SampleCountFlagBits::e1,
        .tiling = vk::ImageTiling::eOptimal,
        .usage = usage,
        .sharingMode = vk::SharingMode::eExclusive,
        .initialLayout = vk::ImageLayout::eUndefined,
    };
    auto [result, image] = ctx.device.createImage(info);
    if (result != vk::Result::eSuccess) {
        return result;
    }
    res.image = image;
    const auto req = ctx.device.getImageMemoryRequirements(image);
    res.size = req.size;
    if (auto r = AllocateMemory(ctx, res, req, vk::MemoryPropertyFlagBits::eDeviceLocal);
        r != vk::Result::eSuccess) {
        return r;
    }
    return ctx.device.bindImageMemory(image, res.memory, 0);
}

/// @brief Creates a buffer view owned by the resource.
inline vk::Result CreateBufferView(Resource &res, vk::Format format, vk::BufferView &out) {
    const vk::BufferViewCreateInfo info{
        .buffer = res.buffer,
        .format = format,
        .offset = 0,
        .range = VK_WHOLE_SIZE,
    };
    auto [result, view] = res.ctx->device.createBufferView(info);
    if (result != vk::Result::eSuccess) {
        return result;
    }
    res.bufferViews.push_back(view);
    out = view;
    return vk::Result::eSuccess;
}

/// @brief Creates an image view of all layers, owned by the resource.
inline vk::Result CreateImageView(Resource &res, bool array, vk::ImageView &out) {
    const vk::ImageViewCreateInfo info{
        .image = res.image,
        .viewType = array ? vk::ImageViewType::e2DArray : vk::ImageViewType::e2D,
        .format = res.format,
        .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, res.layers},
    };
    auto [result, view] = res.ctx->device.createImageView(info);
    if (result != vk::Result::eSuccess) {
        return result;
    }
    res.imageViews.push_back(view);
    out = view;
    return vk::Result::eSuccess;
}

/// @brief An ordered list of views, bound together for a dispatch (stands in for a D3D12 descriptor table).
/// SRVs must come before UAVs, as in the D3D12 tables; the n-th SRV binds to tn (binding n) and the n-th UAV to un
/// (binding 32+n), both starting at 1.
class DescriptorTable {
public:
    static constexpr std::size_t kMaxSources = 10;

    template <typename... TViews>
    void Bind(TViews... views) {
        static_assert(sizeof...(TViews) <= kMaxSources, "Too many descriptor sources");
        m_views = {static_cast<const View *>(views)...};
        m_count = sizeof...(TViews);
    }

    std::size_t Count() const {
        return m_count;
    }

    const View &operator[](std::size_t index) const {
        return *m_views[index];
    }

    uint32 BindingOf(std::size_t index) const {
        uint32 srvs = 0;
        uint32 uavs = 0;
        for (std::size_t i = 0; i <= index; ++i) {
            if (m_views[i]->uav) {
                ++uavs;
            } else {
                ++srvs;
            }
        }
        return m_views[index]->uav ? 32u + uavs : srvs;
    }

    /// @brief Returns the table itself; stands in for a GPU descriptor handle.
    const DescriptorTable *GetGPUHandle() const {
        return this;
    }

private:
    std::array<const View *, kMaxSources> m_views{};
    std::size_t m_count = 0;
};

/// @brief Size of the constants block (stands in for a root signature with 32-bit root constants).
struct RootSignature {
    uint32 constantsSize = 0;
    std::string name;

    const RootSignature *GetPointer() const {
        return this;
    }
};

/// @brief A compute shader with its constants layout. The pipeline itself is created on first use for the descriptor
/// types it is dispatched with.
struct PipelineState {
    vk::ShaderModule module;
    const RootSignature *rootSig = nullptr;
    std::string name;

    PipelineState *GetPointer() {
        return this;
    }
};

/// @brief Creates pipelines on demand and owns them.
class PipelineCache {
public:
    struct Entry {
        vk::DescriptorSetLayout setLayout;
        vk::PipelineLayout layout;
        vk::Pipeline pipeline;
    };

    explicit PipelineCache(Context &ctx)
        : m_ctx(ctx) {}

    ~PipelineCache() {
        Clear();
    }

    void Clear() {
        if (!m_ctx.device) {
            return;
        }
        for (auto &[key, entry] : m_entries) {
            m_ctx.device.destroyPipeline(entry.pipeline);
            m_ctx.device.destroyPipelineLayout(entry.layout);
            m_ctx.device.destroyDescriptorSetLayout(entry.setLayout);
        }
        m_entries.clear();
    }

    const Entry *Get(const PipelineState &pso, const DescriptorTable &table) {
        std::string key;
        key.reserve(24);
        key.append(reinterpret_cast<const char *>(&pso.module), sizeof(VkShaderModule));
        for (std::size_t i = 0; i < table.Count(); ++i) {
            key.push_back(static_cast<char>(table[i].kind));
            key.push_back(static_cast<char>(table.BindingOf(i)));
        }
        if (auto it = m_entries.find(key); it != m_entries.end()) {
            return &it->second;
        }

        std::vector<vk::DescriptorSetLayoutBinding> bindings;
        bindings.push_back({
            .binding = 0,
            .descriptorType = vk::DescriptorType::eUniformBuffer,
            .descriptorCount = 1,
            .stageFlags = vk::ShaderStageFlagBits::eCompute,
        });
        for (std::size_t i = 0; i < table.Count(); ++i) {
            bindings.push_back({
                .binding = table.BindingOf(i),
                .descriptorType = ToDescriptorType(table[i].kind),
                .descriptorCount = 1,
                .stageFlags = vk::ShaderStageFlagBits::eCompute,
            });
        }

        Entry entry{};
        const vk::DescriptorSetLayoutCreateInfo setInfo{
            .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
            .bindingCount = static_cast<uint32>(bindings.size()),
            .pBindings = bindings.data(),
        };
        auto [r1, setLayout] = m_ctx.device.createDescriptorSetLayout(setInfo);
        if (r1 != vk::Result::eSuccess) {
            return nullptr;
        }
        entry.setLayout = setLayout;

        const vk::PipelineLayoutCreateInfo layoutInfo{
            .setLayoutCount = 1,
            .pSetLayouts = &entry.setLayout,
        };
        auto [r2, layout] = m_ctx.device.createPipelineLayout(layoutInfo);
        if (r2 != vk::Result::eSuccess) {
            m_ctx.device.destroyDescriptorSetLayout(entry.setLayout);
            return nullptr;
        }
        entry.layout = layout;

        const vk::ComputePipelineCreateInfo pipelineInfo{
            .stage =
                {
                    .stage = vk::ShaderStageFlagBits::eCompute,
                    .module = pso.module,
                    .pName = "CSMain",
                },
            .layout = entry.layout,
        };
        auto [r3, pipeline] = m_ctx.device.createComputePipeline(nullptr, pipelineInfo);
        if (r3 != vk::Result::eSuccess) {
            m_ctx.device.destroyPipelineLayout(entry.layout);
            m_ctx.device.destroyDescriptorSetLayout(entry.setLayout);
            return nullptr;
        }
        entry.pipeline = pipeline;
        return &m_entries.emplace(std::move(key), entry).first->second;
    }

private:
    Context &m_ctx;
    std::map<std::string, Entry> m_entries;
};

/// @brief Linear per-frame allocator for constant blocks.
struct ConstantRing {
    Resource buffer;
    vk::DeviceSize head = 0;
    vk::DeviceSize peak = 0;

    void Reset() {
        peak = std::max(peak, head);
        head = 0;
    }
};

/// @brief Records commands into the current command buffer (stands in for a D3D12 command list).
class Recorder {
public:
    Recorder(Context &ctx, PipelineCache &cache)
        : m_ctx(ctx)
        , m_cache(cache) {}

    Recorder *operator->() {
        return this;
    }

    void Begin(vk::CommandBuffer cb, ConstantRing *ring) {
        m_cb = cb;
        m_ring = ring;
        m_pendingWork = false;
        m_lastWasCopy = false;
        m_copyCount = 0;
        m_pso = nullptr;
        m_rootSig = nullptr;
        m_table = nullptr;
        m_boundPipeline = nullptr;
        const vk::CommandBufferBeginInfo info{.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit};
        (void)m_cb.begin(info);
    }

    vk::Result End() {
        return m_cb.end();
    }

    vk::CommandBuffer CommandBuffer() const {
        return m_cb;
    }

    /// @brief Set when a dispatch could not be recorded (no pipeline or constant space).
    bool failed = false;

    /// @brief Transitions an image from UNDEFINED to GENERAL. Contents are discarded.
    void InitImage(Resource &res) {
        const vk::ImageMemoryBarrier barrier{
            .srcAccessMask = {},
            .dstAccessMask = vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eShaderWrite |
                             vk::AccessFlagBits::eTransferRead | vk::AccessFlagBits::eTransferWrite,
            .oldLayout = vk::ImageLayout::eUndefined,
            .newLayout = vk::ImageLayout::eGeneral,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = res.image,
            .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, res.layers},
        };
        m_cb.pipelineBarrier(vk::PipelineStageFlagBits::eTopOfPipe,
                             vk::PipelineStageFlagBits::eComputeShader | vk::PipelineStageFlagBits::eTransfer, {}, {},
                             {}, barrier);
    }

    /// @brief Makes all prior writes visible to all following reads and writes (compute, transfer and host).
    void FullBarrier() {
        const vk::MemoryBarrier barrier{
            .srcAccessMask = vk::AccessFlagBits::eShaderWrite | vk::AccessFlagBits::eTransferWrite |
                             vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eTransferRead,
            .dstAccessMask = vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eShaderWrite |
                             vk::AccessFlagBits::eTransferRead | vk::AccessFlagBits::eTransferWrite |
                             vk::AccessFlagBits::eHostRead | vk::AccessFlagBits::eUniformRead,
        };
        m_cb.pipelineBarrier(vk::PipelineStageFlagBits::eComputeShader | vk::PipelineStageFlagBits::eTransfer,
                             vk::PipelineStageFlagBits::eComputeShader | vk::PipelineStageFlagBits::eTransfer |
                                 vk::PipelineStageFlagBits::eHost,
                             {}, barrier, {}, {});
        m_pendingWork = false;
        m_copyCount = 0;
    }

    void CopyBufferRegion(Resource *dst, uint64 dstOffset, Resource *src, uint64 srcOffset, uint64 size) {
        // Dirty chunks can run together, but a later upload may rewrite a queued destination range.
        BeforeOp(true);
        const bool overlap = std::any_of(m_copies.begin(), m_copies.begin() + m_copyCount,
            [&](const CopyRange &copy) {
                return copy.buffer == dst->buffer && copy.start < dstOffset + size && dstOffset < copy.end;
            });
        if (overlap || m_copyCount == m_copies.size()) {
            const vk::MemoryBarrier barrier{.srcAccessMask = vk::AccessFlagBits::eTransferWrite,
                                           .dstAccessMask = vk::AccessFlagBits::eTransferWrite};
            m_cb.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer, vk::PipelineStageFlagBits::eTransfer,
                                 {}, barrier, {}, {});
            m_copyCount = 0;
        }
        m_copies[m_copyCount++] = {dst->buffer, dstOffset, dstOffset + size};
        const vk::BufferCopy region{.srcOffset = srcOffset, .dstOffset = dstOffset, .size = size};
        m_cb.copyBuffer(src->buffer, dst->buffer, region);
        m_pendingWork = true;
    }

    void FillBuffer(Resource *dst, uint64 offset, uint64 size, uint32 value) {
        BeforeOp(false);
        m_cb.fillBuffer(dst->buffer, offset, size, value);
        m_pendingWork = true;
    }

    /// @brief Copies the top-left area of `src` (GENERAL layout) into the external image `dst`, which is in the
    /// SHADER_READ_ONLY_OPTIMAL layout before and after the copy.
    void CopyToExternalImage(vk::Image dst, Resource *src, uint32 width, uint32 height) {
        BeforeOp(false);
        const vk::ImageSubresourceRange range{vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1};
        const vk::ImageMemoryBarrier toDst{
            .srcAccessMask = vk::AccessFlagBits::eShaderRead,
            .dstAccessMask = vk::AccessFlagBits::eTransferWrite,
            .oldLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
            .newLayout = vk::ImageLayout::eTransferDstOptimal,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = dst,
            .subresourceRange = range,
        };
        m_cb.pipelineBarrier(vk::PipelineStageFlagBits::eAllCommands, vk::PipelineStageFlagBits::eTransfer, {}, {},
                             {}, toDst);
        const vk::ImageCopy region{
            .srcSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
            .srcOffset = {0, 0, 0},
            .dstSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
            .dstOffset = {0, 0, 0},
            .extent = {width, height, 1},
        };
        m_cb.copyImage(src->image, vk::ImageLayout::eGeneral, dst, vk::ImageLayout::eTransferDstOptimal, region);
        const vk::ImageMemoryBarrier toRead{
            .srcAccessMask = vk::AccessFlagBits::eTransferWrite,
            .dstAccessMask = vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eTransferRead,
            .oldLayout = vk::ImageLayout::eTransferDstOptimal,
            .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = dst,
            .subresourceRange = range,
        };
        m_cb.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer, vk::PipelineStageFlagBits::eAllCommands, {}, {},
                             {}, toRead);
        m_pendingWork = true;
    }

    void CopyImageToBuffer(Resource *dst, Resource *src, uint32 width, uint32 height) {
        BeforeOp(false);
        const vk::BufferImageCopy region{
            .bufferOffset = 0,
            .bufferRowLength = 0,
            .bufferImageHeight = 0,
            .imageSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
            .imageOffset = {0, 0, 0},
            .imageExtent = {width, height, 1},
        };
        m_cb.copyImageToBuffer(src->image, vk::ImageLayout::eGeneral, dst->buffer, region);
        m_pendingWork = true;
    }

    void SetPipelineState(PipelineState *pso) {
        m_pso = pso;
    }

    void SetComputeRootSignature(const RootSignature *rootSig) {
        m_rootSig = rootSig;
    }

    void SetComputeRoot32BitConstants(uint32 /*rootParam*/, uint32 num32BitValues, const void *data,
                                      uint32 destOffsetIn32BitValues) {
        assert((destOffsetIn32BitValues + num32BitValues) * 4 <= m_constants.size());
        std::memcpy(m_constants.data() + destOffsetIn32BitValues * 4, data, num32BitValues * 4);
    }

    void SetComputeRootDescriptorTable(uint32 /*rootParam*/, const DescriptorTable *table) {
        m_table = table;
    }

    void Dispatch(uint32 x, uint32 y, uint32 z) {
        if (x == 0 || y == 0 || z == 0) {
            return;
        }
        assert(m_pso != nullptr && m_rootSig != nullptr && m_table != nullptr);
        const PipelineCache::Entry *entry = m_cache.Get(*m_pso, *m_table);
        if (entry == nullptr) {
            failed = true;
            return;
        }

        // Constants
        const vk::DeviceSize constSize = std::max<vk::DeviceSize>(m_rootSig->constantsSize, 16);
        const vk::DeviceSize offset = (m_ring->head + m_ctx.uboAlignment - 1) & ~(m_ctx.uboAlignment - 1);
        if (offset + constSize > m_ring->buffer.size) {
            failed = true;
            return;
        }
        std::memcpy(static_cast<uint8 *>(m_ring->buffer.mapped) + offset, m_constants.data(), constSize);
        m_ring->head = offset + constSize;

        BeforeOp(false);

        if (m_boundPipeline != entry->pipeline) {
            m_cb.bindPipeline(vk::PipelineBindPoint::eCompute, entry->pipeline);
            m_boundPipeline = entry->pipeline;
        }

        std::array<vk::WriteDescriptorSet, DescriptorTable::kMaxSources + 1> writes{};
        std::array<vk::DescriptorBufferInfo, DescriptorTable::kMaxSources + 1> bufferInfos{};
        std::array<vk::DescriptorImageInfo, DescriptorTable::kMaxSources> imageInfos{};
        bufferInfos[0] = vk::DescriptorBufferInfo{.buffer = m_ring->buffer.buffer, .offset = offset, .range = constSize};
        writes[0] = {
            .dstBinding = 0,
            .descriptorCount = 1,
            .descriptorType = vk::DescriptorType::eUniformBuffer,
            .pBufferInfo = &bufferInfos[0],
        };
        for (std::size_t i = 0; i < m_table->Count(); ++i) {
            const View &view = (*m_table)[i];
            vk::WriteDescriptorSet &write = writes[i + 1];
            write.dstBinding = m_table->BindingOf(i);
            write.descriptorCount = 1;
            write.descriptorType = ToDescriptorType(view.kind);
            switch (view.kind) {
            case ViewKind::StorageBuffer:
                bufferInfos[i + 1] = vk::DescriptorBufferInfo{.buffer = view.res->buffer, .offset = 0, .range = VK_WHOLE_SIZE};
                write.pBufferInfo = &bufferInfos[i + 1];
                break;
            case ViewKind::UniformTexelBuffer:
            case ViewKind::StorageTexelBuffer: write.pTexelBufferView = &view.bufferView; break;
            case ViewKind::SampledImage:
            case ViewKind::StorageImage:
                imageInfos[i] = vk::DescriptorImageInfo{.imageView = view.imageView, .imageLayout = vk::ImageLayout::eGeneral};
                write.pImageInfo = &imageInfos[i];
                break;
            }
        }
        m_cb.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, entry->layout, 0,
                                  static_cast<uint32>(m_table->Count() + 1), writes.data());
        m_cb.dispatch(x, y, z);
        m_pendingWork = true;
    }

private:
    void BeforeOp(bool isCopy) {
        if (m_pendingWork && !(isCopy && m_lastWasCopy)) {
            FullBarrier();
        }
        m_lastWasCopy = isCopy;
    }

    Context &m_ctx;
    PipelineCache &m_cache;
    vk::CommandBuffer m_cb;
    ConstantRing *m_ring = nullptr;
    PipelineState *m_pso = nullptr;
    const RootSignature *m_rootSig = nullptr;
    const DescriptorTable *m_table = nullptr;
    vk::Pipeline m_boundPipeline;
    bool m_pendingWork = false;
    bool m_lastWasCopy = false;
    struct CopyRange {
        vk::Buffer buffer;
        uint64 start, end;
    };
    std::array<CopyRange, 32> m_copies{};
    size_t m_copyCount = 0;
    alignas(16) std::array<uint8, 1024> m_constants{};
};

/// @brief Stands in for the D3D12 barrier tracker. The recorder orders all operations with global barriers, so the
/// transitions themselves need no tracking.
struct BarrierTracker {
    void Flush(Recorder & /*recorder*/) {}
};

} // namespace ymir::vdp::vkc
