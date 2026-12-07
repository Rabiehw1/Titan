#include <ymir/hw/vdp/renderer/vdp_renderer_hw_vulkan.hpp>

#include <ymir/hw/vdp/renderer/common/vdp1_steppers.hpp>

#include "common_hw/common_hw_defs.hpp"
#include "common_hw/memory_usage_tracker.hpp"

#include "vulkan/vk_compute.hpp"
#include "vulkan/vk_dev_log.hpp"
#include "vulkan/vk_upload_buffer.hpp"

#include <ymir/util/bit_ops.hpp>
#include <ymir/util/dev_assert.hpp>
#include <ymir/util/dev_log.hpp>
#include <ymir/util/dirty_bitmap.hpp>
#include <ymir/util/scope_guard.hpp>
#include <ymir/util/string.hpp>

#include <fmt/format.h>

#include <array>
#include <atomic>
#include <memory>
#include <cassert>
#include <concepts>
#include <mutex>
#include <ostream>
#include <vector>

namespace ymir::vdp {

namespace {

namespace static_config {

    /// @brief Selects the method for copying the composite output texture to the frontend.
    /// `false` copies only the display region (HRes by VRes).
    /// `true` copies the entire resource.
    static constexpr bool copyFullCompositeResource = false;

} // namespace static_config

/// @brief Packs up boolean values into the least significant bits of an unsigned integer.
template <std::unsigned_integral T>
uint32 PackBools(std::span<const bool> bools) {
    T value = 0;
    size_t count = std::min(bools.size(), sizeof(T) * 8);
    for (size_t i = 0; i < count; ++i) {
        if (bools[i]) {
            value |= static_cast<T>(1u) << static_cast<T>(i);
        }
    }
    return value;
}

/// @brief Maximum number of frames in flight.
constexpr size_t kNumFrames = 3;

/// @brief Size of the upload buffers, in bytes.
/// Should be large enough to fit multiple worst case single transfers, but not waste space needlessly.
constexpr uint64 kUploadBufferSize = 16 * 1024 * 1024;

/// @brief Size of each frame's constants ring, in bytes.
constexpr uint64 kConstantRingSize = 8 * 1024 * 1024;

/// @brief Formats used by the renderer, named after their DXGI equivalents.
enum class Fmt { R8G8B8A8_UNORM, R8G8B8A8_UINT, R8_UINT, R16_UINT };

vk::Format ToVkFormat(Fmt fmt) {
    switch (fmt) {
    case Fmt::R8G8B8A8_UNORM: return vk::Format::eR8G8B8A8Unorm;
    case Fmt::R8G8B8A8_UINT: return vk::Format::eR8G8B8A8Uint;
    case Fmt::R8_UINT: return vk::Format::eR8Uint;
    case Fmt::R16_UINT: return vk::Format::eR16Uint;
    }
    return vk::Format::eUndefined;
}

uint32 GetElementSize(Fmt fmt) {
    switch (fmt) {
    case Fmt::R8G8B8A8_UNORM: return 4;
    case Fmt::R8G8B8A8_UINT: return 4;
    case Fmt::R8_UINT: return 1;
    case Fmt::R16_UINT: return 2;
    }
    return 4;
}

} // namespace

// ---------------------------------------------------------------------------------------------------------------------

struct VulkanVDPRenderer::Impl {
    Impl(const VulkanRendererCallbacks &hwCallbacks, VDPState &state,
         const config::VDP2AccessPatternsConfig &vdp2AccessPatternsConfig,
         const config::VDP2DebugRender &vdp2DebugRenderOptions, const config::Enhancements &enhancements)
        : vdpState(state)
        , enhancements(enhancements)
        , hwCallbacks(hwCallbacks)
        , vdp2(vdp2AccessPatternsConfig, vdp2DebugRenderOptions) {}

    VDPState &vdpState;

    /// @brief Set when an unrecoverable error happens; see `HardwareVDPRendererBase::HasFailed`.
    std::atomic_bool failed{false};

    void Fail(std::string_view reason) {
        if (!failed.exchange(true, std::memory_order_acq_rel)) {
            devlog::error<grp::vk_base>("Vulkan renderer failed: {}", reason);
        }
    }
    const config::Enhancements &enhancements;

    const VulkanRendererCallbacks &hwCallbacks;

    /// @brief Device objects provided by the frontend.
    VulkanRendererDeviceInfo deviceInfo{};

    /// @brief Device-level objects shared by the compute helpers.
    vkc::Context ctx;

    /// @brief Pipelines, created on first use.
    vkc::PipelineCache pipelineCache{ctx};

    /// @brief Timeline semaphore used as the compute fence.
    struct TimelineFence {
        vk::Device device;
        vk::Semaphore semaphore;

        TimelineFence *operator->() {
            return this;
        }

        uint64 GetCompletedValue() const {
            auto [result, value] = device.getSemaphoreCounterValue(semaphore);
            return result == vk::Result::eSuccess ? value : 0;
        }

        bool Wait(uint64 value) const {
            const vk::SemaphoreWaitInfo info{
                .semaphoreCount = 1,
                .pSemaphores = &semaphore,
                .pValues = &value,
            };
            return device.waitSemaphores(info, 5'000'000'000ull) == vk::Result::eSuccess;
        }
    } computeFence;

    /// @brief Submits a command buffer to the queue, signaling the timeline semaphore with the given value.
    vk::Result Submit(vk::CommandBuffer cb, uint64 signalValue) {
        const vk::TimelineSemaphoreSubmitInfo timelineInfo{
            .signalSemaphoreValueCount = 1,
            .pSignalSemaphoreValues = &signalValue,
        };
        const vk::SubmitInfo info{
            .pNext = &timelineInfo,
            .commandBufferCount = 1,
            .pCommandBuffers = &cb,
            .signalSemaphoreCount = 1,
            .pSignalSemaphores = &computeFence.semaphore,
        };
        std::unique_lock lock{*queueMutex};
        return deviceInfo.queue.submit(info);
    }

    /// @brief Fallback mutex used when the frontend doesn't provide one.
    std::mutex ownQueueMutex;
    std::mutex *queueMutex = &ownQueueMutex;

    // =================================================================================================================
    // VDP1 rendering

    /// @brief Current action being processed on the VDP1 side.
    enum class VDP1Action {
        None,       ///< No action -- just reset or flushed everything
        Erase,      ///< Erasing frame
        Swap,       ///< Swapping frame
        Draw,       ///< Executing drawing commands
        FBRAMWrite, ///< Writing to FBRAM
        RegWrite,   ///< Writing to registers
    };

    struct VDP1Resources {
        VDP1Resources() {
            memset(&cpuCommonRenderParams, 0, sizeof(cpuCommonRenderParams));
            memset(&cpuEraseParams, 0, sizeof(cpuEraseParams));
            memset(&cpuPolyDrawParams, 0, sizeof(cpuPolyDrawParams));
        }

        // VDP1 VRAM is exposed as a ByteAddressBuffer to shaders as they often need to access raw bytes in 8-bit and
        // 16-bit units.

        /// @brief VRAM buffer.
        vkc::Resource vramBuffer;
        /// @brief VRAM buffer SRV (offline).
        vkc::View vramSRV;

        /// @brief Bit shift for the granularity for VRAM dirty bitmap chunks.
        static constexpr size_t kVRAMDirtyBitmapChunkSizeShift = 8;

        /// @brief Granularity for VRAM dirty bitmap chunks, in bytes.
        static constexpr size_t kVRAMDirtyBitmapChunkSize = static_cast<size_t>(1) << kVRAMDirtyBitmapChunkSizeShift;

        /// @brief Number of bits in the VRAM dirty bitmap.
        static constexpr size_t kVRAMDirtyBitmapSize = kVDP1VRAMSize / kVRAMDirtyBitmapChunkSize;

        // D3D12 buffer transfers must be done in multiples of 4 bytes.
        // The chunk must not be larger than VDP1 VRAM itself. In fact, it shouldn't be too large as it wastes memory
        // and time with unnecessary copies of VRAM data.
        static_assert(kVRAMDirtyBitmapChunkSize >= sizeof(uint32) && kVRAMDirtyBitmapChunkSize <= kVDP1VRAMSize,
                      "VDP1 VRAM upload chunk size is out of range");

        /// @brief VRAM dirty bitmap.
        util::DirtyBitmap<kVRAMDirtyBitmapSize> vramDirty;
        /// @brief Tracks VRAM usage by textures in a batch of spans.
        MemoryUsageTracker<kVDP1VRAMSize> vramTexUsageTracker;

        // The VDP1 FBRAM buffer contains four FBRAM-sized buffers to accomodate the outputs of the enhancements.
        // The buffers are indexed as follows:
        //   [0] Main field
        //   [1] Alternate field (deinterlace)
        //   [2] Main mesh field
        //   [3] Alternate mesh field

        /// @brief FBRAM buffer.
        vkc::Resource fbramBuffer;
        /// @brief FBRAM buffer SRV (offline).
        vkc::View fbramSRV;
        /// @brief FBRAM buffer UAV (offline).
        vkc::View fbramUAV;

        /// @brief FBRAM dirty bitmap.
        util::DirtyBitmap<kVDP1FBRAMSize> fbramDirty;
        /// @brief FBRAM writes buffer.
        vkc::Resource fbramWritesBuffer;
        /// @brief FBRAM writes buffer SRV (offline).
        vkc::View fbramWritesSRV;
        /// @brief CPU-side list of FBRAM writes.
        std::vector<VDP1FBRAMWrite> cpuFBRAMWritesList;

        /// @brief FBRAM download buffer.
        vkc::Resource fbramDownloadBuffer;
        /// @brief Permanently mapped view of the FBRAM download buffer.
        void *fbramDownloadBufferPtr = nullptr;
        /// @brief Set by `VDP1DebugSyncFB` to lazily sync FBRAM when convenient.
        std::atomic_bool fbramDebugSyncRequest{false};
        /// @brief Set to `true` when submitting spans to indicate that FBRAM contents may have been modified by the
        /// GPU, requiring a download to synchronize the readback buffer.
        bool fbramReadbackDirty = false;
        /// @brief Whether the FBRAM readback buffer has new content to copy. Set when the FBRAM download command is
        /// submitted.
        uint32 fbramReadbackCopyPending = false;
        /// @brief Framebuffer whose contents are in the readback buffer (CPU reads only need the draw framebuffer).
        uint8 fbramReadbackFB = 0;
        /// @brief Transparent mesh buffers from a loaded save state, uploaded by the next `VDP1UploadFBRAM` instead
        /// of clearing the mesh buffers. Indexing: [altField][fbIndex], as in the save state.
        std::array<std::array<std::array<uint8, kVDP1FBRAMSize>, 2>, 2> pendingMeshFBRAM{};
        /// @brief Whether `pendingMeshFBRAM` holds data to upload.
        bool pendingMeshFBRAMValid = false;

        // ---------------------------------------------------------------------

        /// @brief Common rendering parameters, uploaded as 32-bit root constants.
        VDP1CommonRenderParams cpuCommonRenderParams{};

        /// @brief Erase parameters, uploaded as 32-bit root constants.
        VDP1EraseParams cpuEraseParams{};

        /// @brief Polygon drawing parameters, uploaded as 32-bit root constants.
        VDP1PolyDrawParams cpuPolyDrawParams{};

        /// @brief Compute shader for writing to the framebuffer.
        vk::ShaderModule fbramWriteShader;
        /// @brief Root signature for writing to the framebuffer.
        vkc::RootSignature fbramWriteRootSig;
        /// @brief Descriptor range for writing to the framebuffer.
        vkc::DescriptorTable fbramWriteDescs;
        /// @brief Pipeline state object for writing to the framebuffer.
        vkc::PipelineState fbramWritePSO;

        /// @brief Compute shader for erasing the framebuffer.
        vk::ShaderModule eraseShader;
        /// @brief Root signature for erasing the framebuffer.
        vkc::RootSignature eraseRootSig;

        // The polygon drawing shader operates on consecutive polygons span batches that share the same properties:
        // - System and user clipping areas
        // - CMDPMOD, CMDCOLR, CMDSRCA and CMDSIZE values
        // - Shader specializations:
        //   - Checkerboard vs. transparent meshes
        //   - Color blending mode:
        //     - Copy: Replace and Half-Luminance modes
        //     - Right shift: Shadow mode
        //     - OIT: Half-Transparency mode
        //     - MSB: MSB mode

        /// @brief Compute shaders for drawing polygons.
        std::array<vk::ShaderModule, 2 * 4> polyDrawShaders;
        /// @brief Root signature for drawing polygons.
        /// Applies to all non-OIT variants of the polygon drawing shader.
        vkc::RootSignature polyDrawRootSig;
        /// @brief Root signature for drawing polygons.
        /// Applies to the OIT variant of the polygon drawing shader.
        vkc::RootSignature polyDrawOITRootSig;

        // The polygon output merger shader applies the output of the polygon drawing shader to FBRAM, operating on
        // 32-bit values at a time.
        // Shader specializations:
        // - Checkerboard vs. transparent meshes
        // - Merging mode:
        //   - Copy: Replace and Half-Luminance modes
        //   - Right shift: Shadow mode
        //   - OIT: Half-Transparency mode

        /// @brief Compute shaders for merging polygon outputs.
        std::array<vk::ShaderModule, 2 * 3> outputMergerShaders;
        /// @brief Root signature for merging polygon outputs (non-OIT variants).
        vkc::RootSignature outputMergerRootSig;
        /// @brief Root signature for merging polygon outputs (OIT variant only).
        vkc::RootSignature outputMergerOITRootSig;

        // ---------------------------------------------------------------------
        // Rendering state

        /// @brief Currently active polygon drawing shader
        size_t currPolyDrawShaderIndex = -1;
        /// @brief Currently active output merger shader
        size_t currOutputMergerShaderIndex = -1;
        /// @brief Set to true if any transparent mesh polygon was drawn
        bool transparentMeshDrawn = false;
        /// @brief Whether to double vertical coordinates when drawing VDP1 sprites
        bool doubleV = false;

        /// @brief Current action being processed on the VDP1 side.
        VDP1Action action = VDP1Action::None;

        // ---------------------------------------------------------------------
        // Hi-res drawing (internal resolution scale)
        //
        // VDP1 graphics are drawn a second time into a framebuffer scaled by `hires.scale` in each direction, using
        // the same shaders with the scale passed in the enhancements parameter. Native FBRAM is still drawn for the
        // CPU. See docs/resolution-scaling.md.

        struct HiRes {
            /// @brief Scale of the allocated buffers (1 = not allocated).
            uint32 scale = 1;
            /// @brief Whether hi-res drawing is in effect (scale > 1, no double-density interlace).
            bool active = false;
            /// @brief Pixel size the hi-res framebuffer was last laid out for.
            bool pixel8Bits = false;

            /// @brief Hi-res framebuffer (same layout as FBRAM, every size times scale squared).
            vkc::Resource fbram;
            vkc::View fbramSRV;
            vkc::View fbramUAV;
            /// @brief Hi-res internal sprite output buffer.
            vkc::Resource internalOut;
            vkc::View internalOutUAV;
            /// @brief Hi-res OIT list heads buffer.
            vkc::Resource oitHeads;
            vkc::View oitHeadsUAV;

            vkc::DescriptorTable eraseDescs;
            vkc::DescriptorTable fbramWriteDescs;
            vkc::DescriptorTable upscaleDescs;

            /// @brief Expanded spans, prefix sums and commands of the current submission.
            std::vector<VDP1SpanParams> spans;
            std::vector<HLSLuint> prefixSums;
            std::vector<VDP1CommandParams> cmds;
        } hires;

        /// @brief Compute shader that rebuilds the hi-res framebuffer from native FBRAM.
        vk::ShaderModule upscaleShader;
        vkc::RootSignature upscaleRootSig;
        vkc::PipelineState upscalePSO;
    } vdp1;

    /// @brief Constructs a polygon drawing shader index from its variant options.
    /// @param[in] mode polygon drawing mode
    /// @return the shader index
    size_t MakeVDP1PolyDrawShaderIndex(VDP1Command::DrawMode mode) const {
        size_t value = 0;
        bit::deposit_into<0>(value, enhancements.transparentMeshes);
        if (mode.msbOn) {
            // MSB -> mode 3 (MSB)
            bit::deposit_into<1, 2>(value, 3);
        } else if (vdpState.regs1.tvmr.pixel8Bits) {
            // 8-bit sprite data -> mode 0 (Copy) -- shading modes not supported
            bit::deposit_into<1, 2>(value, 0);
        } else if (mode.colorCalcBits == 3) {
            // Half-Transparency -> mode 2 (OIT)
            bit::deposit_into<1, 2>(value, 2);
        } else if (mode.colorCalcBits == 1) {
            // Shadow -> mode 1 (Shift)
            bit::deposit_into<1, 2>(value, 1);
        }
        // Other modes -> mode 0 (Copy)
        return value;
    }

    struct PolyDrawShaderIndex {
        size_t meshMode;
        size_t shadingMode;
    };

    /// @brief Expands a bit-packed VDP1 polygon drawing shader index into its components.
    /// @param[in] index the shader index
    /// @return the index's components
    PolyDrawShaderIndex ExpandVDP1PolyDrawShaderIndex(size_t index) {
        return {
            .meshMode = bit::extract<0>(index),
            .shadingMode = bit::extract<1, 2>(index),
        };
    }

    /// @brief Updates the current VDP1 action, flushing any pending work if necessary.
    /// @param[in] newAction the new action
    void VDP1UpdateAction(VDP1Action newAction) {
        if (vdp1.action != newAction) {
            switch (vdp1.action) {
            case VDP1Action::None: break;
            case VDP1Action::Erase: /* nothing to sync */ break;
            case VDP1Action::Swap: vdp1.cpuCommonRenderParams.displayParams.drawFB = vdpState.fbIndex.draw; break;
            case VDP1Action::Draw:
                if (auto result = VDP1SubmitSpans(); !result) {
                    devlog::warn<grp::vk_vdp1>("Failed to submit VDP1 spans: {}", result.Error().message);
                }
                break;
            case VDP1Action::FBRAMWrite:
                if (auto result = VDP1FlushFBRAM(); !result) {
                    devlog::warn<grp::vk_vdp1>("Failed to submit VDP1 FBRAM writes: {}", result.Error().message);
                }

                break;
            case VDP1Action::RegWrite: VDP1UpdateCommonRenderParams(); break;
            }

            vdp1.action = newAction;
        }
    }

    /// @brief Flushes any pending VDP1 work.
    void VDP1FlushWork() {
        VDP1UpdateAction(VDP1Action::None);
    }

    /// @brief Determines if the given polygon drawing shader variant uses OIT shading mode.
    /// @param[in] index the shader index
    /// @return `true` if the shader uses OIT shading mode, `false` otherwise
    bool IsVDP1PolyDrawShaderOIT(size_t index) {
        return bit::extract<1, 2>(index) == 2;
    }

    /// @brief Determines if the given polygon drawing shader variant uses MSB shading mode.
    /// @param[in] index the shader index
    /// @return `true` if the shader uses MSB shading mode, `false` otherwise
    bool IsVDP1PolyDrawShaderMSB(size_t index) {
        return bit::extract<1, 2>(index) == 3;
    }

    /// @brief Retrieves the name of a polygon drawing shader variant.
    /// @param[in] index the shader index
    /// @return the shader variant name of the form "Ms#-Sh#"
    std::string GetVDP1PolyDrawShaderVariantName(size_t index) {
        const PolyDrawShaderIndex components = ExpandVDP1PolyDrawShaderIndex(index);
        return fmt::format("Ms{}-Sh{}", components.meshMode, components.shadingMode);
    }

    /// @brief Constructs an output merger shader index from its variant options.
    /// @param[in] mode polygon drawing mode
    /// @return the shader index
    size_t MakeVDP1OutputMergerShaderIndex(VDP1Command::DrawMode mode) const {
        size_t value = 0;
        bit::deposit_into<0>(value, enhancements.transparentMeshes);
        if (vdpState.regs1.tvmr.pixel8Bits) {
            // 8-bit sprite data -> mode 0 (Copy) -- shading modes not supported
            bit::deposit_into<1, 2>(value, 0);
        } else if (mode.colorCalcBits == 1) {
            // Shadow -> mode 1
            bit::deposit_into<1, 2>(value, 1);
        } else if (mode.colorCalcBits == 3) {
            // Half-Luminance -> mode 2
            bit::deposit_into<1, 2>(value, 2);
        }
        // Other modes -> mode 0
        // MSB doesn't invoke this shader.
        return value;
    }

    struct OutputMergerShaderIndex {
        size_t meshMode;
        size_t mergeMode;
    };

    /// @brief Expands a bit-packed VDP1 output merger shader index into its components.
    /// @param[in] index the shader index
    /// @return the index's components
    OutputMergerShaderIndex ExpandVDP1OutputMergerShaderIndex(size_t index) {
        return {
            .meshMode = bit::extract<0>(index),
            .mergeMode = bit::extract<1, 2>(index),
        };
    }

    /// @brief Determines if the given output merger shader variant uses OIT merging mode.
    /// @param[in] index the shader index
    /// @return `true` if the shader uses OIT merging mode, `false` otherwise
    bool IsVDP1OutputMergerShaderOIT(size_t index) {
        return bit::extract<1, 2>(index) == 2;
    }

    /// @brief Retrieves the name of an output merger shader variant.
    /// @param[in] index the shader index
    /// @return the shader variant name of the form "Ms#-Mg#"
    std::string GetVDP1OutputMergerShaderVariantName(size_t index) {
        const OutputMergerShaderIndex components = ExpandVDP1OutputMergerShaderIndex(index);
        return fmt::format("Ms{}-Mg{}", components.meshMode, components.mergeMode);
    }

    // =================================================================================================================
    // VDP2 rendering

    struct VDP2Resources {
        VDP2Resources(const config::VDP2AccessPatternsConfig &accessPatternsConfig,
                      const config::VDP2DebugRender &debugRenderOptions)
            : accessPatternsConfig(accessPatternsConfig)
            , debugRenderOptions(debugRenderOptions) {}

        // VDP2 VRAM is exposed as a ByteAddressBuffer to shaders as they often need to access raw bytes in 8-bit,
        // 16-bit and 32-bit units.

        /// @brief VRAM data buffer.
        vkc::Resource vramBuffer;
        /// @brief VRAM data buffer SRV (offline).
        vkc::View vramSRV;

        /// @brief Bit shift for the granularity for VRAM dirty bitmap chunks.
        static constexpr size_t kVRAMDirtyBitmapChunkSizeShift = 8;

        /// @brief Granularity for VRAM dirty bitmap chunks, in bytes.
        static constexpr size_t kVRAMDirtyBitmapChunkSize = static_cast<size_t>(1) << kVRAMDirtyBitmapChunkSizeShift;

        /// @brief Number of bits in the VRAM dirty bitmap.
        static constexpr size_t kVRAMDirtyBitmapSize = kVDP2VRAMSize / kVRAMDirtyBitmapChunkSize;

        // D3D12 buffer transfers must be done in multiples of 4 bytes.
        // The chunk must not be larger than VDP2 VRAM itself. In fact, it shouldn't be too large as it wastes memory
        // and time with unnecessary copies of VRAM data.
        static_assert(kVRAMDirtyBitmapChunkSize >= sizeof(uint32) && kVRAMDirtyBitmapChunkSize <= kVDP2VRAMSize,
                      "VDP2 VRAM upload chunk size is out of range");

        /// @brief VRAM dirty bitmap.
        util::DirtyBitmap<kVRAMDirtyBitmapSize> vramDirty;

        // VDP2 CRAM is not directly exposed. Instead, shaders get two convenient views:
        // - CRAM converted to R8G8B8A8 colors based on the current color RAM mode
        // - Top half of raw CRAM bytes, for rotation coefficients

        /// @brief CPU-side CRAM color buffer.
        CRAMColorCache cpuCRAMColorCache{};

        /// @brief Current CRAM generation (dirty tracking).
        uint32 cramGeneration = 0;

        /// @brief CPU-side LNCL/BACK screen buffer (0=LNCL; 1=BACK).
        std::array<std::array<ColorR8G8B8A8, kMaxNormalResV>, 2> cpuLnclBack{};

        /// @brief CPU-side VDP2 rotation parameter base values.
        std::array<VDP2RotParamBase, kMaxNormalResV * 2> cpuRotParamBases{};

        /// @brief 2D texture for the composited VDP2 output.
        /// This cannot be instantiated per frame because interlaced graphics are weaved into the same output frame.
        vkc::Resource compositeOutTexture;
        /// @brief Composited VDP2 output UAV (offline).
        vkc::View compositeOutUAV;

        /// @brief Hi-res sprite layers (slice 0 = sprite, 1 = transparent mesh), their attributes and the hi-res
        /// composite output. Allocated with the hi-res VDP1 buffers.
        vkc::Resource hiSpriteTexture;
        vkc::View hiSpriteSRV;
        vkc::View hiSpriteUAV;
        vkc::Resource hiSpriteAttrsTexture;
        vkc::View hiSpriteAttrsSRV;
        vkc::View hiSpriteAttrsUAV;
        vkc::Resource hiCompositeTexture;
        vkc::View hiCompositeUAV;
        /// @brief Hi-res NBG0-3 and RBG0/1 layer outputs (6 slices, as the native layer output).
        vkc::Resource hiRBGTexture;
        vkc::View hiRBGSRV;
        vkc::View hiRBGUAV;
        /// @brief Whether the current frame is composed at hi-res (decided at the start of the frame).
        bool hiFrame = false;

        // ---------------------------------------------------------------------

        /// @brief Common rendering parameters, uploaded as 32-bit root constants.
        VDP2CommonRenderParams cpuCommonRenderParams{};

        /// @brief CPU-side layer rendering parameters.
        VDP2LayerRenderParams cpuLayerRenderParams{};

        /// @brief CPU-side layer composition parameters.
        VDP2ComposeParams cpuComposeParams{};

        /// @brief Whether to reset the base offset of NBG2-3 scroll Y increments.
        /// Set to true when writing to SCYN2-3.
        std::array<bool, 2> resetNBGScrollY;

        /// @brief Compute shader for drawing the sprite layer.
        vk::ShaderModule drawSpriteShader;
        /// @brief Root signature for drawing the sprite layer.
        vkc::RootSignature drawSpriteRootSig;

        /// @brief Compute shader for drawing background layers.
        vk::ShaderModule drawBGsShader;
        /// @brief Root signature for drawing background layers.
        vkc::RootSignature drawBGsRootSig;

        /// @brief Compute shader for compositing layers.
        vk::ShaderModule composeShader;
        /// @brief Root signature for compositing layers.
        vkc::RootSignature composeRootSig;

        // ---------------------------------------------------------------------
        // Rendering state

        uint32 nextLayerRenderLine = 0;
        uint32 nextComposeLine = 0;

        uint32 layerRenderParamsGeneration = 0;
        uint32 composeParamsGeneration = 0;

        const config::VDP2AccessPatternsConfig &accessPatternsConfig;
        const config::VDP2DebugRender &debugRenderOptions;
    } vdp2;

    // =================================================================================================================
    // Per-frame and shared resources

    /// @brief Resources for a single frame.
    struct FrameContext {
        /// @brief Device that owns the command pool.
        vk::Device device;
        /// @brief Command pool for this frame's command buffers.
        vk::CommandPool cmdPool;
        /// @brief Command buffers allocated from the pool; a frame may be submitted in several parts.
        std::vector<vk::CommandBuffer> cmdBuffers;
        /// @brief Index of the next command buffer to use.
        size_t nextCmdBuffer = 0;
        /// @brief Constants written by this frame's dispatches.
        vkc::ConstantRing constRing;

        /// @brief Returns a command buffer ready to begin.
        vk::CommandBuffer NextCommandBuffer() {
            if (nextCmdBuffer == cmdBuffers.size()) {
                const vk::CommandBufferAllocateInfo info{
                    .commandPool = cmdPool,
                    .level = vk::CommandBufferLevel::ePrimary,
                    .commandBufferCount = 1,
                };
                auto [result, buffers] = device.allocateCommandBuffers(info);
                if (result != vk::Result::eSuccess) {
                    return nullptr;
                }
                cmdBuffers.push_back(buffers[0]);
            }
            return cmdBuffers[nextCmdBuffer++];
        }

        uint64 signaledValue = 0; // fence value associated with this frame. 0 means never used

        // -------------------------------------------------------------------------------------------------------------
        // VDP1

        /// @brief Span parameters buffer.
        vkc::Resource spanParamsBuffer;
        /// @brief Span parameters buffer SRV (offline).
        vkc::View spanParamsSRV;

        /// @brief Span prefix sum buffer.
        vkc::Resource spanPrefixSumsBuffer;
        /// @brief Span prefix sum buffer SRV (offline).
        vkc::View spanPrefixSumsSRV;

        /// @brief CPU-side span parameters buffer.
        std::array<VDP1SpanParams, kMaxVDP1Spans> cpuSpanParams{};
        /// @brief CPU-side span prefix sums buffer.
        /// The first entry is always 0 to simplify implementation.
        std::array<HLSLuint, kMaxVDP1Spans + 1> cpuSpanPrefixSums{};
        /// @brief Number of spans allocated so far.
        size_t cpuSpanCount = 0;

        /// @brief Command parameters buffer.
        vkc::Resource cmdParamsBuffer;
        /// @brief Command parameters buffer SRV (offline).
        vkc::View cmdParamsSRV;
        /// @brief CPU-side command parameters buffer.
        std::array<VDP1CommandParams, kMaxVDP1Commands> cpuCmdParams{};
        /// @brief Number of commands allocated so far.
        size_t cpuCmdCount = 0;

        /// @brief Internal sprite data output buffer.
        vkc::Resource internalSpriteOutBuffer;
        /// @brief Internal sprite data output buffer UAV (offline).
        vkc::View internalSpriteOutUAV;

        /// @brief Internal OIT fragments list heads buffer.
        vkc::Resource oitListHeadsBuffer;
        /// @brief Internal OIT fragments list heads UAV (offline).
        vkc::View oitListHeadsUAV;

        /// @brief Internal OIT fragment nodes buffer.
        vkc::Resource oitFragmentsBuffer;
        /// @brief Internal OIT fragment nodes SRV (offline).
        vkc::View oitFragmentsSRV;
        /// @brief Internal OIT fragment nodes UAV (offline).
        vkc::View oitFragmentsUAV;

        /// @brief Internal OIT counter buffer.
        vkc::Resource oitCounterBuffer;
        /// @brief Internal OIT counter UAV (offline).
        vkc::View oitCounterUAV;

        /// @brief Descriptor range for erasing the framebuffer.
        vkc::DescriptorTable eraseDescs;
        /// @brief Pipeline state object for erasing the framebuffer.
        vkc::PipelineState erasePSO;

        /// @brief Descriptor range for drawing polygons (Copy and Shift variants).
        vkc::DescriptorTable polyDrawDescs;
        /// @brief Descriptor range for drawing polygons (OIT variants).
        vkc::DescriptorTable polyDrawOITDescs;
        /// @brief Descriptor range for drawing polygons (MSB variants).
        vkc::DescriptorTable polyDrawMSBDescs;
        /// @brief Pipeline state objects for drawing polygons.
        std::array<vkc::PipelineState, 2 * 4> polyDrawPSOs;

        /// @brief Descriptor range for the output merger (non-OIT variants).
        vkc::DescriptorTable outputMergerDescs;
        /// @brief Descriptor range for the output merger (OIT variants).
        vkc::DescriptorTable outputMergerOITDescs;
        /// @brief Pipeline state objects for the output merger.
        std::array<vkc::PipelineState, 2 * 3> outputMergerPSOs;

        /// @brief Descriptor tables for hi-res drawing (same shaders, hi-res buffers).
        vkc::DescriptorTable hiPolyDrawDescs;
        vkc::DescriptorTable hiPolyDrawOITDescs;
        vkc::DescriptorTable hiPolyDrawMSBDescs;
        vkc::DescriptorTable hiOutputMergerDescs;
        vkc::DescriptorTable hiOutputMergerOITDescs;

        // -------------------------------------------------------------------------------------------------------------
        // VDP2

        /// @brief CRAM color buffer.
        vkc::Resource cramColorBuffer;
        /// @brief CRAM color buffer SRV (offline).
        vkc::View cramColorSRV;

        /// @brief Raw CRAM rotation coefficients buffer.
        vkc::Resource cramRotCoeffBuffer;
        /// @brief Raw CRAM rotation coefficients buffer SRV (offline).
        vkc::View cramRotCoeffSRV;

        /// @brief Current CRAM generation of this frame (dirty tracking).
        uint32 cramGeneration = 0xFFFFFFFF;

        /// @brief 2D texture array for the outputs of NBG0-3, RBG0-1, sprite and mesh layers (in that order).
        /// Contains the intermediate per-layer outputs of the VDP2 rendering process.
        vkc::Resource layerOutTexture;
        /// @brief Layer outputs SRV (offline).
        vkc::View layerOutSRV;
        /// @brief Layer outputs UAV (offline).
        vkc::View layerOutUAV;

        /// @brief 2D texture array for RBG0-1 line color outputs (in that order).
        vkc::Resource rbgLineColorOutTexture;
        /// @brief RBG0-1 line color outputs SRV (offline).
        vkc::View rbgLineColorOutSRV;
        /// @brief RBG0-1 line color outputs UAV (offline).
        vkc::View rbgLineColorOutUAV;

        /// @brief Color calculation window 2D texture.
        vkc::Resource colorCalcWindowTexture;
        /// @brief Color calculation window SRV (offline).
        vkc::View colorCalcWindowSRV;
        /// @brief Color calculation window UAV (offline).
        vkc::View colorCalcWindowUAV;

        /// @brief LNCL/BACK screen buffer.
        vkc::Resource lnclBackBuffer;
        /// @brief LNCL/BACK screen buffer SRV (offline).
        vkc::View lnclBackSRV;

        /// @brief VDP2 rotation parameter base values buffer.
        vkc::Resource rotParamBasesBuffer;
        /// @brief VDP2 rotation parameter base values buffer SRV (offline).
        vkc::View rotParamBasesSRV;

        /// @brief VDP2 sprite attributes 2D texture array (sprite then mesh).
        vkc::Resource spriteAttrsTexture;
        /// @brief VDP2 sprite attributes SRV (offline).
        vkc::View spriteAttrsSRV;
        /// @brief VDP2 sprite attributes UAV (offline).
        vkc::View spriteAttrsUAV;

        // ---------------------------------------------------------------------

        /// @brief Layer rendering parameters buffer.
        vkc::Resource layerRenderParamsBuffer;
        /// @brief Layer rendering parameters buffer SRV (offline).
        vkc::View layerRenderParamsSRV;
        /// @brief Current layer rendering parameters generation (dirty tracking).
        uint32 layerRenderParamsGeneration = 0xFFFFFFFF;

        /// @brief Layer composition parameters buffer.
        vkc::Resource composeParamsBuffer;
        /// @brief Layer composition parameters buffer SRV (offline).
        vkc::View composeParamsSRV;
        /// @brief Current composition parameters generation (dirty tracking).
        uint32 composeParamsGeneration = 0xFFFFFFFF;

        /// @brief Pipeline state object for drawing the sprite layer.
        vkc::PipelineState drawSpritePSO;
        /// @brief Descriptor range for drawing the sprite layer.
        vkc::DescriptorTable drawSpriteDescs;
        /// @brief Descriptor tables for the hi-res sprite layer and composition.
        vkc::DescriptorTable hiDrawSpriteDescs;
        vkc::DescriptorTable hiComposeDescs;
        vkc::DescriptorTable hiDrawBGsDescs;

        /// @brief Pipeline state object for drawing background layers.
        vkc::PipelineState drawBGsPSO;
        /// @brief Descriptor range for drawing background layers.
        vkc::DescriptorTable drawBGsDescs;

        /// @brief Pipeline state object for compositing layers.
        vkc::PipelineState composePSO;
        /// @brief Descriptor range for compositing layers.
        vkc::DescriptorTable composeDescs;

        // ---------------------------------------------------------------------

        void Reset() {
            if (cmdPool) {
                (void)device.resetCommandPool(cmdPool);
            }
            nextCmdBuffer = 0;
            constRing.Reset();
            cpuSpanCount = 0;
            cpuCmdCount = 0;
        }
    };

    /// @brief Ring buffer of frame resources.
    /// @tparam count number of frames
    template <size_t count>
    struct FrameSet {
        std::array<FrameContext, count> frames;
        size_t frameIndex = 0;
        uint64 currFenceValue = 0;

        FrameContext &GetCurrentFrame() {
            return frames[frameIndex];
        }
        const FrameContext &GetCurrentFrame() const {
            return frames[frameIndex];
        }

        uint64 GetNextFenceValue() const {
            return currFenceValue + 1;
        }

        /// @brief Records that the current frame's latest submission signals the next fence value.
        uint64 IncrementFence() {
            const uint64 signalValue = currFenceValue + 1;
            GetCurrentFrame().signaledValue = signalValue;
            currFenceValue = signalValue;
            return signalValue;
        }

        /// @brief Moves to the next frame, waiting for the GPU to finish with it.
        bool MoveToNextFrame(TimelineFence &fence) {
            ++frameIndex;
            if (frameIndex >= count) {
                frameIndex = 0;
            }

            FrameContext &nextFrame = GetCurrentFrame();
            if (!fence.Wait(nextFrame.signaledValue)) {
                return false;
            }
            nextFrame.Reset();
            return true;
        }

        bool WaitForLatestFrame(TimelineFence &fence) {
            return fence.Wait(currFenceValue);
        }

        FrameContext &operator[](size_t index) {
            return frames[index];
        }
        const FrameContext &operator[](size_t index) const {
            return frames[index];
        }

        constexpr size_t Count() const {
            return count;
        }
    };

    /// @brief Per-frame resources.
    FrameSet<kNumFrames> frames;

    /// @brief Command recorder for the current command buffer.
    vkc::Recorder cmdList{ctx, pipelineCache};

    /// @brief Upload ring buffer.
    VkUploadRingBuffer uploadBuffer;

    // =================================================================================================================
    // Resource management

    struct RootSignatureSpec {
        uint64 constantsSize = 0;
        uint32 numSRVs = 0;
        uint32 numUAVs = 0;
        std::string name;
    };

    [[nodiscard]] util::VoidResult<> CreateRootSignature(vkc::RootSignature &rootSig, const RootSignatureSpec &spec) {
        if (spec.constantsSize > 1024) {
            return util::ErrorMessage{fmt::format("Constants of \"{}\" are too large", spec.name)};
        }
        rootSig.constantsSize = static_cast<uint32>(spec.constantsSize);
        rootSig.name = spec.name;
        return {};
    }

    /// @brief Shader modules created by the renderer.
    std::vector<vk::ShaderModule> shaderModules;

    [[nodiscard]] util::VoidResult<> CreateShader(vk::ShaderModule &shader, std::string_view path) {
        auto shaderBlobResult = LoadShader(path.data());
        if (!shaderBlobResult) {
            return util::ErrorMessage{
                fmt::format("Could not load compute shader from \"{}\": {}", path, shaderBlobResult.Error().message)};
        }
        const std::vector<char> &code = shaderBlobResult.Value();
        if (code.empty() || code.size() % 4 != 0) {
            return util::ErrorMessage{fmt::format("Compute shader \"{}\" is not valid SPIR-V", path)};
        }
        std::vector<uint32> words(code.size() / 4);
        memcpy(words.data(), code.data(), code.size());
        const vk::ShaderModuleCreateInfo info{
            .codeSize = code.size(),
            .pCode = words.data(),
        };
        auto [result, module] = ctx.device.createShaderModule(info);
        if (result != vk::Result::eSuccess) {
            return util::ErrorMessage{
                fmt::format("Could not create shader module \"{}\": {}", path, vk::to_string(result))};
        }
        shaderModules.push_back(module);
        shader = module;
        return {};
    }

    [[nodiscard]] util::VoidResult<> CreatePSO(vkc::PipelineState &pso, vkc::RootSignature &rootSig,
                                               vk::ShaderModule &shader, std::string_view name) {
        pso.module = shader;
        pso.rootSig = &rootSig;
        pso.name = name;
        return {};
    }

    struct BufferSpec {
        vkc::View *srv = nullptr;
        vkc::View *uav = nullptr;
        std::string name;
    };

    enum class BufferType { Raw, Primitive, Structured };

    struct FullBufferSpec {
        BufferSpec bufferSpec;
        BufferType type;
        union {
            struct {
                uint64 size;
            } raw;
            struct {
                Fmt format;
                uint32 numElements;
            } primitive;
            struct {
                uint32 elementSize;
                uint32 numElements;
            } structured;
        };
    };

    /// @brief Images created since the last command buffer began, to be moved to the GENERAL layout.
    std::vector<vkc::Resource *> pendingImageInits;

    /// @brief Creates a buffer.
    /// @param[out] buffer the resource object to create
    /// @param[in] spec buffer specifications
    /// @return nothing, or an error message
    [[nodiscard]] util::VoidResult<> CreateBuffer(vkc::Resource &buffer, const FullBufferSpec &spec) {
        const bool raw = spec.type == BufferType::Raw;
        const bool primitive = spec.type == BufferType::Primitive;
        const bool structured = spec.type == BufferType::Structured;
        assert(raw || primitive || structured);

        const char *bufferTypeName = raw ? "raw" : primitive ? "primitive" : "structured";

        const uint64 elementSize = raw         ? 1u
                                   : primitive ? GetElementSize(spec.primitive.format)
                                               : spec.structured.elementSize;
        const uint64 numElements = raw         ? spec.raw.size
                                   : primitive ? spec.primitive.numElements
                                               : spec.structured.numElements;
        const uint64 size = elementSize * numElements;

        vk::BufferUsageFlags usage = vk::BufferUsageFlagBits::eTransferSrc | vk::BufferUsageFlagBits::eTransferDst;
        if (primitive) {
            if (spec.bufferSpec.srv != nullptr) {
                usage |= vk::BufferUsageFlagBits::eUniformTexelBuffer;
            }
            if (spec.bufferSpec.uav != nullptr) {
                usage |= vk::BufferUsageFlagBits::eStorageTexelBuffer;
            }
        } else {
            usage |= vk::BufferUsageFlagBits::eStorageBuffer;
        }

        if (auto r = vkc::CreateBuffer(ctx, buffer, size, usage, vk::MemoryPropertyFlagBits::eDeviceLocal);
            r != vk::Result::eSuccess) {
            return util::ErrorMessage{fmt::format("Could not create {} buffer \"{}\": {}", bufferTypeName,
                                                  spec.bufferSpec.name, vk::to_string(r))};
        }
        buffer.name = spec.bufferSpec.name;

        vk::BufferView texelView{};
        if (primitive) {
            if (auto r = vkc::CreateBufferView(buffer, ToVkFormat(spec.primitive.format), texelView);
                r != vk::Result::eSuccess) {
                return util::ErrorMessage{fmt::format("Could not create {} buffer \"{}\" view: {}", bufferTypeName,
                                                      spec.bufferSpec.name, vk::to_string(r))};
            }
        }

        if (spec.bufferSpec.srv != nullptr) {
            *spec.bufferSpec.srv = vkc::View{
                .kind = primitive ? vkc::ViewKind::UniformTexelBuffer : vkc::ViewKind::StorageBuffer,
                .uav = false,
                .res = &buffer,
                .bufferView = texelView,
            };
        }
        if (spec.bufferSpec.uav != nullptr) {
            *spec.bufferSpec.uav = vkc::View{
                .kind = primitive ? vkc::ViewKind::StorageTexelBuffer : vkc::ViewKind::StorageBuffer,
                .uav = true,
                .res = &buffer,
                .bufferView = texelView,
            };
        }

        return {};
    }

    /// @brief Creates a `ByteAddressBuffer`.
    [[nodiscard]] util::VoidResult<> CreateRawBuffer(vkc::Resource &buffer, uint64 size, const BufferSpec &spec) {
        const FullBufferSpec fullSpec{
            .bufferSpec = spec,
            .type = BufferType::Raw,
            .raw = {.size = size},
        };
        return CreateBuffer(buffer, fullSpec);
    }

    /// @brief Creates a `Buffer`.
    [[nodiscard]] util::VoidResult<> CreatePrimitiveBuffer(vkc::Resource &buffer, Fmt format, uint32 numElements,
                                                           const BufferSpec &spec) {
        const FullBufferSpec fullSpec{
            .bufferSpec = spec,
            .type = BufferType::Primitive,
            .primitive =
                {
                    .format = format,
                    .numElements = numElements,
                },
        };
        return CreateBuffer(buffer, fullSpec);
    }

    /// @brief Creates a `StructuredBuffer`.
    [[nodiscard]] util::VoidResult<> CreateStructuredBuffer(vkc::Resource &buffer, uint32 elementSize,
                                                            uint32 numElements, const BufferSpec &spec) {
        assert((elementSize & 3ull) == 0);
        const FullBufferSpec fullSpec{
            .bufferSpec = spec,
            .type = BufferType::Structured,
            .structured =
                {
                    .elementSize = elementSize,
                    .numElements = numElements,
                },
        };
        return CreateBuffer(buffer, fullSpec);
    }

    /// @brief Creates a `StructuredBuffer<T>`.
    template <typename T>
    [[nodiscard]] util::VoidResult<> CreateStructuredBuffer(vkc::Resource &buffer, uint64 numElements,
                                                            const BufferSpec &spec) {
        return CreateStructuredBuffer(buffer, sizeof(T), static_cast<uint32>(numElements), spec);
    }

    struct TextureSpec {
        vkc::View *srv = nullptr;
        vkc::View *uav = nullptr;
        std::string name;
    };

    /// @brief Creates a `Texture2DArray` (or a `Texture2D` if `array` is false).
    [[nodiscard]] util::VoidResult<> CreateTexture(vkc::Resource &texture, Fmt format, uint32 width, uint32 height,
                                                   uint32 arraySize, bool array, const TextureSpec &spec) {
        vk::ImageUsageFlags usage = vk::ImageUsageFlagBits::eTransferSrc | vk::ImageUsageFlagBits::eTransferDst;
        if (spec.srv != nullptr) {
            usage |= vk::ImageUsageFlagBits::eSampled;
        }
        if (spec.uav != nullptr) {
            usage |= vk::ImageUsageFlagBits::eStorage;
        }
        if (auto r = vkc::CreateImage(ctx, texture, ToVkFormat(format), width, height, arraySize, usage);
            r != vk::Result::eSuccess) {
            return util::ErrorMessage{fmt::format("Could not create texture \"{}\": {}", spec.name, vk::to_string(r))};
        }
        texture.name = spec.name;
        pendingImageInits.push_back(&texture);

        vk::ImageView view{};
        if (auto r = vkc::CreateImageView(texture, array, view); r != vk::Result::eSuccess) {
            return util::ErrorMessage{
                fmt::format("Could not create texture \"{}\" view: {}", spec.name, vk::to_string(r))};
        }
        if (spec.srv != nullptr) {
            *spec.srv = vkc::View{
                .kind = vkc::ViewKind::SampledImage,
                .uav = false,
                .res = &texture,
                .imageView = view,
            };
        }
        if (spec.uav != nullptr) {
            *spec.uav = vkc::View{
                .kind = vkc::ViewKind::StorageImage,
                .uav = true,
                .res = &texture,
                .imageView = view,
            };
        }
        return {};
    }

    /// @brief Creates a `Texture2D`.
    [[nodiscard]] util::VoidResult<> Create2DTexture(vkc::Resource &texture, Fmt format, uint32 width, uint32 height,
                                                     const TextureSpec &spec) {
        return CreateTexture(texture, format, width, height, 1, false, spec);
    }

    /// @brief Creates a `Texture2DArray`.
    [[nodiscard]] util::VoidResult<> Create2DTextureArray(vkc::Resource &texture, Fmt format, uint32 width,
                                                          uint32 height, uint32 arraySize, const TextureSpec &spec) {
        return CreateTexture(texture, format, width, height, arraySize, true, spec);
    }

    // =================================================================================================================
    // Operations

    util::VoidResult<> Initialize(const VulkanRendererDeviceInfo &info) {
        deviceInfo = info;
        if (info.queueMutex != nullptr) {
            queueMutex = info.queueMutex;
        }
        ctx.device = info.device;
        ctx.physicalDevice = info.physicalDevice;
        ctx.memProps = info.physicalDevice.getMemoryProperties();
        ctx.uboAlignment = std::max<vk::DeviceSize>(
            info.physicalDevice.getProperties().limits.minUniformBufferOffsetAlignment, 16);

        // Main compute fence (timeline semaphore)
        {
            const vk::SemaphoreTypeCreateInfo typeInfo{
                .semaphoreType = vk::SemaphoreType::eTimeline,
                .initialValue = 0,
            };
            const vk::SemaphoreCreateInfo semInfo{.pNext = &typeInfo};
            auto [result, semaphore] = ctx.device.createSemaphore(semInfo);
            if (result != vk::Result::eSuccess) {
                return util::ErrorMessage{
                    fmt::format("Could not create VDP renderer timeline semaphore: {}", vk::to_string(result))};
            }
            computeFence.device = ctx.device;
            computeFence.semaphore = semaphore;
        }

        // Per-frame command pools and constant rings
        for (int i = 0; i < frames.Count(); ++i) {
            FrameContext &frame = frames[i];
            frame.device = ctx.device;
            const vk::CommandPoolCreateInfo poolInfo{
                .flags = vk::CommandPoolCreateFlagBits::eTransient,
                .queueFamilyIndex = info.queueFamilyIndex,
            };
            auto [result, pool] = ctx.device.createCommandPool(poolInfo);
            if (result != vk::Result::eSuccess) {
                return util::ErrorMessage{fmt::format("Could not create VDP renderer command pool #{}: {}", i,
                                                      vk::to_string(result))};
            }
            frame.cmdPool = pool;

            if (auto r = vkc::CreateBuffer(ctx, frame.constRing.buffer, kConstantRingSize,
                                           vk::BufferUsageFlagBits::eUniformBuffer,
                                           vk::MemoryPropertyFlagBits::eHostVisible |
                                               vk::MemoryPropertyFlagBits::eHostCoherent,
                                           vk::MemoryPropertyFlagBits::eDeviceLocal, true);
                r != vk::Result::eSuccess) {
                return util::ErrorMessage{
                    fmt::format("Could not create VDP renderer constants ring #{}: {}", i, vk::to_string(r))};
            }
        }
        BeginCommandBuffer();

        // Generic upload buffer
        {
            if (auto result = uploadBuffer.Create(ctx, kUploadBufferSize); !result) {
                return util::ErrorMessage{
                    fmt::format("Could not create VDP upload buffer: {}", result.Error().message)};
            }
            uploadBuffer.SetDebugName("VDP");
        }

        // =============================================================================================================
        // VDP1

        // -------------------------------------------------------------------------------------------------------------
        // Common resources

        // VDP1 VRAM buffer
        if (auto result = CreateRawBuffer(vdp1.vramBuffer, kVDP1VRAMSize,
                                          {
                                              .srv = &vdp1.vramSRV,
                                              .name = "[Ymir-VDP1] VRAM buffer",
                                          });
            !result) {
            return result;
        }

        // VDP1 FBRAM buffer
        if (auto result = CreateRawBuffer(vdp1.fbramBuffer,
                                          // kVDP1FBRAMSize is the size of a single framebuffer.
                                          // *2 for the the two framebuffers in VDP1 FBRAM.
                                          // *2 for deinterlace alternate field buffers.
                                          // *2 for transparent mesh buffers.
                                          kVDP1FBRAMSize * 2 * 2 * 2,
                                          {

                                              .srv = &vdp1.fbramSRV,
                                              .uav = &vdp1.fbramUAV,
                                              .name = "[Ymir-VDP1] FBRAM buffer",
                                          });
            !result) {
            return result;
        }

        // VDP1 FBRAM writes buffer
        if (auto result = CreateStructuredBuffer<VDP1FBRAMWrite>(vdp1.fbramWritesBuffer, kVDP1VRAMSize,
                                                                 {
                                                                     .srv = &vdp1.fbramWritesSRV,
                                                                     .name = "[Ymir-VDP1] FBRAM writes buffer",
                                                                 });
            !result) {
            return result;
        }

        // VDP1 FBRAM download buffer
        {
            // Room for all four FBRAM-sized buffers (main, deinterlace alternate field, main and alternate
            // transparent mesh), so save states and framebuffer dumps can read the enhancement buffers too.
            static constexpr uint64 kSize = kVDP1FBRAMSize * 2 * 4;

            if (auto r = vkc::CreateBuffer(ctx, vdp1.fbramDownloadBuffer, kSize, vk::BufferUsageFlagBits::eTransferDst,
                                           vk::MemoryPropertyFlagBits::eHostVisible,
                                           vk::MemoryPropertyFlagBits::eHostCached |
                                               vk::MemoryPropertyFlagBits::eHostCoherent,
                                           true);
                r != vk::Result::eSuccess) {
                return util::ErrorMessage{
                    fmt::format("Could not create VDP1 FBRAM download buffer: {}", vk::to_string(r))};
            }
            vdp1.fbramDownloadBufferPtr = vdp1.fbramDownloadBuffer.mapped;
        }

        // -------------------------------------------------------------------------------------------------------------
        // Shaders and root signatures

        // Framebuffer write
        {
            if (auto result = CreateShader(vdp1.fbramWriteShader, "src/vdp/cs_vdp1_fbram_write.spv"); !result) {
                return util::ErrorMessage{
                    fmt::format("Could not create VDP1 framebuffer write compute shader: {}", result.Error().message)};
            }

            const RootSignatureSpec rootSigSpec{
                .constantsSize = sizeof(VDP1CommonRenderParams) + sizeof(HLSLuint),
                .numSRVs = 1,
                .numUAVs = 1,
                .name = "[Ymir-VDP1] Framebuffer write root signature",
            };
            if (auto result = CreateRootSignature(vdp1.fbramWriteRootSig, rootSigSpec); !result) {
                return result;
            }
            if (auto result = CreatePSO(vdp1.fbramWritePSO, vdp1.fbramWriteRootSig, vdp1.fbramWriteShader,
                                        "[Ymir-VDP1] Framebuffer write pipeline state object");
                !result) {
                return result;
            }

            vdp1.fbramWriteDescs.Bind(&vdp1.fbramWritesSRV, &vdp1.fbramUAV);
        }

        // Framebuffer erase
        {
            if (auto result = CreateShader(vdp1.eraseShader, "src/vdp/cs_vdp1_erase.spv"); !result) {
                return util::ErrorMessage{
                    fmt::format("Could not create VDP1 framebuffer erase compute shader: {}", result.Error().message)};
            }

            const RootSignatureSpec rootSigSpec{
                .constantsSize = sizeof(VDP1CommonRenderParams) + sizeof(VDP1EraseParams),
                .numUAVs = 1,
                .name = "[Ymir-VDP1] Framebuffer erase root signature",
            };
            if (auto result = CreateRootSignature(vdp1.eraseRootSig, rootSigSpec); !result) {
                return result;
            }
        }

        // Hi-res framebuffer rebuild
        {
            if (auto result = CreateShader(vdp1.upscaleShader, "src/vdp/cs_vdp1_upscale.spv"); !result) {
                return util::ErrorMessage{
                    fmt::format("Could not create VDP1 framebuffer upscale compute shader: {}", result.Error().message)};
            }
            const RootSignatureSpec rootSigSpec{
                .constantsSize = sizeof(VDP1CommonRenderParams),
                .numSRVs = 1,
                .numUAVs = 1,
                .name = "[Ymir-VDP1] Framebuffer upscale root signature",
            };
            if (auto result = CreateRootSignature(vdp1.upscaleRootSig, rootSigSpec); !result) {
                return result;
            }
            if (auto result = CreatePSO(vdp1.upscalePSO, vdp1.upscaleRootSig, vdp1.upscaleShader,
                                        "[Ymir-VDP1] Framebuffer upscale pipeline state object");
                !result) {
                return result;
            }
        }

        // Polygon drawing
        for (size_t shaderIndex = 0; shaderIndex < vdp1.polyDrawShaders.size(); ++shaderIndex) {
            const auto [meshMode, shadingMode] = ExpandVDP1PolyDrawShaderIndex(shaderIndex);
            const std::string variantName = GetVDP1PolyDrawShaderVariantName(shaderIndex);
            const std::string filename = fmt::format("src/vdp/cs_vdp1_polydraw_{}_{}.spv", meshMode, shadingMode);
            if (auto result = CreateShader(vdp1.polyDrawShaders[shaderIndex], filename); !result) {
                return util::ErrorMessage{
                    fmt::format("Could not create VDP1 polygon drawing compute shader variant {}: {}", variantName,
                                result.Error().message)};
            }
        }

        // Polygon drawing root signatures
        {
            const RootSignatureSpec rootSigSpec{
                .constantsSize = sizeof(VDP1CommonRenderParams) + sizeof(VDP1PolyDrawParams),
                .numSRVs = 4,
                .numUAVs = 1,
                .name = "[Ymir-VDP1] Polygon drawing root signature",
            };
            if (auto result = CreateRootSignature(vdp1.polyDrawRootSig, rootSigSpec); !result) {
                return result;
            }

            const RootSignatureSpec rootSigOITSpec{
                .constantsSize = sizeof(VDP1CommonRenderParams) + sizeof(VDP1PolyDrawParams),
                .numSRVs = 4,
                .numUAVs = 3,
                .name = "[Ymir-VDP1] Polygon drawing root OIT signature",
            };
            if (auto result = CreateRootSignature(vdp1.polyDrawOITRootSig, rootSigOITSpec); !result) {
                return result;
            }
        }

        // Polygon output merger shaders
        for (size_t shaderIndex = 0; shaderIndex < vdp1.outputMergerShaders.size(); ++shaderIndex) {
            const auto [meshMode, mergeMode] = ExpandVDP1OutputMergerShaderIndex(shaderIndex);
            const std::string variantName = GetVDP1OutputMergerShaderVariantName(shaderIndex);
            const std::string filename = fmt::format("src/vdp/cs_vdp1_output_merger_{}_{}.spv", meshMode, mergeMode);
            if (auto result = CreateShader(vdp1.outputMergerShaders[shaderIndex], filename); !result) {
                return util::ErrorMessage{
                    fmt::format("Could not create VDP1 output merger compute shader variant {}: {}", variantName,
                                result.Error().message)};
            }
        }

        // Polygon output merger root signatures
        {
            const RootSignatureSpec rootSigSpec{
                .constantsSize = sizeof(VDP1CommonRenderParams),
                .numUAVs = 2,
                .name = "[Ymir-VDP1] Output merger root signature",
            };
            if (auto result = CreateRootSignature(vdp1.outputMergerRootSig, rootSigSpec); !result) {
                return result;
            }

            const RootSignatureSpec rootSigOITSpec{
                .constantsSize = sizeof(VDP1CommonRenderParams),
                .numSRVs = 1,
                .numUAVs = 2,
                .name = "[Ymir-VDP1] Output merger OIT root signature",
            };
            if (auto result = CreateRootSignature(vdp1.outputMergerOITRootSig, rootSigOITSpec); !result) {
                return result;
            }
        }

        // -------------------------------------------------------------------------------------------------------------
        // Per-frame VDP1 resources

        for (int i = 0; i < frames.Count(); ++i) {
            FrameContext &frameCtx = frames[i];

            // Span parameters buffer
            if (auto result = CreateStructuredBuffer<VDP1SpanParams>(
                    frameCtx.spanParamsBuffer, frameCtx.cpuSpanParams.size(),
                    {
                        .srv = &frameCtx.spanParamsSRV,
                        .name = fmt::format("[Ymir-VDP1] Span parameters buffer #{}", i),
                    });
                !result) {
                return result;
            }

            // Span prefix sums buffer
            if (auto result = CreateStructuredBuffer<HLSLuint>(
                    frameCtx.spanPrefixSumsBuffer, frameCtx.cpuSpanPrefixSums.size(),
                    {
                        .srv = &frameCtx.spanPrefixSumsSRV,
                        .name = fmt::format("[Ymir-VDP1] Span prefix sums buffer #{}", i),
                    });
                !result) {
                return result;
            }

            // Command parameters buffer
            if (auto result = CreateStructuredBuffer<VDP1CommandParams>(
                    frameCtx.cmdParamsBuffer, frameCtx.cpuCmdParams.size(),
                    {
                        .srv = &frameCtx.cmdParamsSRV,
                        .name = fmt::format("[Ymir-VDP1] Command parameters buffer #{}", i),
                    });
                !result) {
                return result;
            }

            // Internal sprite data output buffer
            if (auto result = CreateStructuredBuffer<HLSLuint>(
                    frameCtx.internalSpriteOutBuffer,
                    // Each entry in this buffer represents a logical output pixel.
                    // Entries are 32-bit, holding the sprite data in the 8 or 16 LSBs and the span index in the 16
                    // MSBsto enable parallel rendering with guaranteed pixel ordering.
                    // *2 for deinterlace alternate field
                    // *2 for transparent mesh buffer
                    kVDP1FBRAMSize * 2 * 2,
                    {
                        .uav = &frameCtx.internalSpriteOutUAV,
                        .name = fmt::format("[Ymir-VDP1] Internal sprite data output buffer #{}", i),
                    });
                !result) {
                return result;
            }

            // OIT fragments list heads buffer
            if (auto result = CreateStructuredBuffer<HLSLuint>(
                    frameCtx.oitListHeadsBuffer,
                    // Each entry in this buffer represents a logical output pixel.
                    // Entries are 32-bit, holding the index of the head of the list.
                    // *2 for deinterlace alternate field
                    // *2 for transparent mesh buffer
                    kVDP1FBRAMSize * 2 * 2,
                    {
                        .uav = &frameCtx.oitListHeadsUAV,
                        .name = fmt::format("[Ymir-VDP1] OIT fragments list heads buffer #{}", i),
                    });
                !result) {
                return result;
            }

            // OIT fragments buffer
            if (auto result = CreateStructuredBuffer<VDP1OITFragment>(
                    frameCtx.oitFragmentsBuffer, kMaxVDP1OITFragmentsPerDispatch,
                    {
                        .srv = &frameCtx.oitFragmentsSRV,
                        .uav = &frameCtx.oitFragmentsUAV,
                        .name = fmt::format("[Ymir-VDP1] OIT fragments buffer #{}", i),
                    });
                !result) {
                return result;
            }

            // OIT counter buffer
            // This buffer contains a single `uint` used as an atomic counter.
            if (auto result = CreateRawBuffer(frameCtx.oitCounterBuffer, sizeof(HLSLuint),
                                              {
                                                  .uav = &frameCtx.oitCounterUAV,
                                                  .name = fmt::format("[Ymir-VDP1] OIT counter buffer #{}", i),
                                              });
                !result) {
                return result;
            }

            // Framebuffer erase
            if (auto result = CreatePSO(frameCtx.erasePSO, vdp1.eraseRootSig, vdp1.eraseShader,
                                        fmt::format("[Ymir-VDP1] Framebuffer erase pipeline state object #{}", i));
                !result) {
                return result;
            }
            frameCtx.eraseDescs.Bind(&vdp1.fbramUAV);

            // Polygon drawing pipeline state objects
            for (size_t shaderIndex = 0; shaderIndex < vdp1.polyDrawShaders.size(); ++shaderIndex) {
                const std::string variantName = GetVDP1PolyDrawShaderVariantName(shaderIndex);
                const bool isOIT = IsVDP1PolyDrawShaderOIT(shaderIndex);
                vkc::RootSignature &rootSig = isOIT ? vdp1.polyDrawOITRootSig : vdp1.polyDrawRootSig;
                vk::ShaderModule &shader = vdp1.polyDrawShaders[shaderIndex];
                std::string name =
                    fmt::format("[Ymir-VDP1] Polygon drawing variant {} pipeline state object #{}", variantName, i);
                if (auto result = CreatePSO(frameCtx.polyDrawPSOs[shaderIndex], rootSig, shader, name); !result) {
                    return result;
                }
            }

            // Polygon drawing descriptors (Copy and Shift variants)
            frameCtx.polyDrawDescs.Bind(&frameCtx.spanParamsSRV, &frameCtx.spanPrefixSumsSRV, &frameCtx.cmdParamsSRV,
                                        &vdp1.vramSRV, &frameCtx.internalSpriteOutUAV);

            // Polygon drawing descriptors (OIT variant only)
            frameCtx.polyDrawOITDescs.Bind(&frameCtx.spanParamsSRV, &frameCtx.spanPrefixSumsSRV, &frameCtx.cmdParamsSRV,
                                           &vdp1.vramSRV, &frameCtx.oitListHeadsUAV, &frameCtx.oitFragmentsUAV,
                                           &frameCtx.oitCounterUAV);

            // Polygon drawing descriptors (MSB variant only)
            frameCtx.polyDrawMSBDescs.Bind(&frameCtx.spanParamsSRV, &frameCtx.spanPrefixSumsSRV, &frameCtx.cmdParamsSRV,
                                           &vdp1.vramSRV, &vdp1.fbramUAV);

            // Output merger
            for (size_t shaderIndex = 0; shaderIndex < vdp1.outputMergerShaders.size(); ++shaderIndex) {
                const std::string variantName = GetVDP1OutputMergerShaderVariantName(shaderIndex);
                const bool isOIT = IsVDP1OutputMergerShaderOIT(shaderIndex);
                vkc::RootSignature &rootSig = isOIT ? vdp1.outputMergerOITRootSig : vdp1.outputMergerRootSig;
                vk::ShaderModule &shader = vdp1.outputMergerShaders[shaderIndex];
                std::string name =
                    fmt::format("[Ymir-VDP1] Output merger variant {} pipeline state object #{}", variantName, i);
                if (auto result = CreatePSO(frameCtx.outputMergerPSOs[shaderIndex], rootSig, shader, name); !result) {
                    return result;
                }
            }
            frameCtx.outputMergerDescs.Bind(&vdp1.fbramUAV, &frameCtx.internalSpriteOutUAV);
            frameCtx.outputMergerOITDescs.Bind(&frameCtx.oitFragmentsSRV, &vdp1.fbramUAV, &frameCtx.oitListHeadsUAV);
        }

        // =============================================================================================================
        // VDP2

        // -------------------------------------------------------------------------------------------------------------
        // Common resources

        // VDP2 VRAM buffer
        if (auto result = CreateRawBuffer(vdp2.vramBuffer, kVDP2VRAMSize,
                                          {
                                              .srv = &vdp2.vramSRV,
                                              .name = "[Ymir-VDP2] VRAM buffer",
                                          });
            !result) {
            return result;
        }

        // Composited VDP2 output texture
        if (auto result = Create2DTexture(vdp2.compositeOutTexture, Fmt::R8G8B8A8_UNORM, kMaxResH, kMaxResV,
                                          {
                                              .uav = &vdp2.compositeOutUAV,
                                              .name = "[Ymir-VDP2] Composited output texture",
                                          });
            !result) {
            return result;
        }

        // -------------------------------------------------------------------------------------------------------------
        // Shaders and root signatures

        // Sprite layer rendering
        {
            if (auto result = CreateShader(vdp2.drawSpriteShader, "src/vdp/cs_vdp2_render_sprite.spv"); !result) {
                return util::ErrorMessage{fmt::format("Could not create VDP2 sprite layer rendering compute shader: {}",
                                                      result.Error().message)};
            }

            const RootSignatureSpec rootSigSpec{
                .constantsSize = sizeof(VDP2CommonRenderParams),
                .numSRVs = 5,
                .numUAVs = 2,
                .name = "[Ymir-VDP2] Sprite layer rendering root signature",
            };
            if (auto result = CreateRootSignature(vdp2.drawSpriteRootSig, rootSigSpec); !result) {
                return result;
            }
        }

        // Layer rendering
        {
            if (auto result = CreateShader(vdp2.drawBGsShader, "src/vdp/cs_vdp2_render_bgs.spv"); !result) {
                return util::ErrorMessage{fmt::format(
                    "Could not create VDP2 background layer rendering compute shader: {}", result.Error().message)};
            }

            const RootSignatureSpec rootSigSpec{
                .constantsSize = sizeof(VDP2CommonRenderParams),
                .numSRVs = 6,
                .numUAVs = 3,
                .name = "[Ymir-VDP2] Background layer rendering root signature",
            };
            if (auto result = CreateRootSignature(vdp2.drawBGsRootSig, rootSigSpec); !result) {
                return result;
            }
        }

        // Layer compositing
        {
            if (auto result = CreateShader(vdp2.composeShader, "src/vdp/cs_vdp2_compose.spv"); !result) {
                return util::ErrorMessage{fmt::format(
                    "Could not create VDP2 layer compositing rendering compute shader: {}", result.Error().message)};
            }

            const RootSignatureSpec rootSigSpec{
                .constantsSize = sizeof(VDP2CommonRenderParams),
                .numSRVs = 6,
                .numUAVs = 1,
                .name = "[Ymir-VDP2] Layer compositing root signature",
            };
            if (auto result = CreateRootSignature(vdp2.composeRootSig, rootSigSpec); !result) {
                return result;
            }
        }

        // -------------------------------------------------------------------------------------------------------------
        // Per-frame VDP2 resources

        for (int i = 0; i < frames.Count(); ++i) {
            FrameContext &frameCtx = frames[i];

            // VDP2 CRAM color buffer
            if (auto result =
                    CreatePrimitiveBuffer(frameCtx.cramColorBuffer, Fmt::R8G8B8A8_UINT, kVDP2CRAMColorBufferSize,
                                          {
                                              .srv = &frameCtx.cramColorSRV,
                                              .name = fmt::format("[Ymir-VDP2] CRAM color buffer #{}", i),
                                          });
                !result) {
                return result;
            }

            // VDP2 CRAM rotation coefficients buffer
            if (auto result =
                    CreateRawBuffer(frameCtx.cramRotCoeffBuffer, kVDP2CRAMRotCoeffBufferSize,
                                    {
                                        .srv = &frameCtx.cramRotCoeffSRV,
                                        .name = fmt::format("[Ymir-VDP2] CRAM rotation coefficients buffer #{}", i),
                                    });
                !result) {
                return result;
            }

            // Layer outputs 2D texture array
            if (auto result =
                    Create2DTextureArray(frameCtx.layerOutTexture, Fmt::R8G8B8A8_UINT, kMaxResH, kMaxResV,
                                         // The array contains:
                                         //   [0..3] NBG0-3
                                         //   [4..5] RBG0-1
                                         //      [6] Sprite
                                         //      [7] Transparent meshes
                                         // The alpha channel is used for pixel attributes:
                                         //   [0..2] Priority
                                         //      [6] Color format (0=RGB, 1=Palette)
                                         //      [7] Special color calculation flag
                                         4 + 2 + 1 + 1,
                                         {
                                             .srv = &frameCtx.layerOutSRV,
                                             .uav = &frameCtx.layerOutUAV,
                                             .name = fmt::format("[Ymir-VDP2] Layer outputs texture array #{}", i),
                                         });
                !result) {
                return result;
            }

            // RBG0-1 line color outputs 2D texture array
            if (auto result = Create2DTextureArray(
                    frameCtx.rbgLineColorOutTexture, Fmt::R8G8B8A8_UINT, kMaxNormalResH, kMaxNormalResV, 2,
                    {
                        .srv = &frameCtx.rbgLineColorOutSRV,
                        .uav = &frameCtx.rbgLineColorOutUAV,
                        .name = fmt::format("[Ymir-VDP2] RBG line color outputs texture array #{}", i),
                    });
                !result) {
                return result;
            }

            // Color calculation window texture
            if (auto result =
                    Create2DTexture(frameCtx.colorCalcWindowTexture, Fmt::R8_UINT, kMaxResH, kMaxResV,
                                    {
                                        .srv = &frameCtx.colorCalcWindowSRV,
                                        .uav = &frameCtx.colorCalcWindowUAV,
                                        .name = fmt::format("[Ymir-VDP2] Color calculation window texture #{}", i),
                                    });
                !result) {
                return result;
            }

            // LNCL/BACK screen buffer
            if (auto result =
                    CreatePrimitiveBuffer(frameCtx.lnclBackBuffer, Fmt::R8G8B8A8_UINT, kMaxNormalResV * 2u,
                                          {
                                              .srv = &frameCtx.lnclBackSRV,
                                              .name = fmt::format("[Ymir-VDP2] LNCL/BACK screen buffer #{}", i),
                                          });
                !result) {
                return result;
            }

            // VDP2 rotation parameter base values buffer
            if (auto result = CreateStructuredBuffer<VDP2RotParamBase>(
                    frameCtx.rotParamBasesBuffer, kMaxNormalResV * 2u,
                    {
                        .srv = &frameCtx.rotParamBasesSRV,
                        .name = fmt::format("[Ymir-VDP2] Rotation parameter base values buffer #{}", i),
                    });
                !result) {
                return result;
            }

            // VDP2 sprite attributes 2D texture array
            if (auto result =
                    Create2DTextureArray(frameCtx.spriteAttrsTexture, Fmt::R16_UINT, kMaxResH, kMaxResV, 2,
                                         {
                                             .srv = &frameCtx.spriteAttrsSRV,
                                             .uav = &frameCtx.spriteAttrsUAV,
                                             .name = fmt::format("[Ymir-VDP2] Sprite attributes texture array #{}", i),
                                         });
                !result) {
                return result;
            }

            // VDP2 layer rendering parameters buffer
            if (auto result = CreateStructuredBuffer<VDP2LayerRenderParams>(
                    frameCtx.layerRenderParamsBuffer, 1,
                    {
                        .srv = &frameCtx.layerRenderParamsSRV,
                        .name = fmt::format("[Ymir-VDP2] Layer rendering parameters buffer #{}", i),
                    });
                !result) {
                return result;
            }

            // VDP2 layer compositing parameters buffer
            if (auto result = CreateStructuredBuffer<VDP2ComposeParams>(
                    frameCtx.composeParamsBuffer, 1,
                    {
                        .srv = &frameCtx.composeParamsSRV,
                        .name = fmt::format("[Ymir-VDP2] Layer compositing parameters buffer #{}", i),
                    });
                !result) {
                return result;
            }

            // Sprite layer rendering
            if (auto result = CreatePSO(frameCtx.drawSpritePSO, vdp2.drawSpriteRootSig, vdp2.drawSpriteShader,
                                        fmt::format("[Ymir-VDP2] Sprite layer rendering pipeline state object #{}", i));
                !result) {
                return result;
            }
            frameCtx.drawSpriteDescs.Bind(&frameCtx.layerRenderParamsSRV, &vdp2.vramSRV, &frameCtx.cramColorSRV,
                                          &frameCtx.rotParamBasesSRV, &vdp1.fbramSRV, &frameCtx.layerOutUAV,
                                          &frameCtx.spriteAttrsUAV);

            // Layer rendering
            if (auto result =
                    CreatePSO(frameCtx.drawBGsPSO, vdp2.drawBGsRootSig, vdp2.drawBGsShader,
                              fmt::format("[Ymir-VDP2] Background layer rendering pipeline state object #{}", i));
                !result) {
                return result;
            }
            frameCtx.drawBGsDescs.Bind(&frameCtx.layerRenderParamsSRV, &vdp2.vramSRV, &frameCtx.cramColorSRV,
                                       &frameCtx.cramRotCoeffSRV, &frameCtx.rotParamBasesSRV, &frameCtx.spriteAttrsSRV,
                                       &frameCtx.layerOutUAV, &frameCtx.rbgLineColorOutUAV,
                                       &frameCtx.colorCalcWindowUAV);

            // Layer compositing
            if (auto result = CreatePSO(frameCtx.composePSO, vdp2.composeRootSig, vdp2.composeShader,
                                        fmt::format("[Ymir-VDP2] Layer compositing pipeline state object #{}", i));
                !result) {
                return result;
            }
            // (t7/t8 are the hi-res sprite inputs, unused at native resolution)
            frameCtx.composeDescs.Bind(&frameCtx.composeParamsSRV, &frameCtx.layerOutSRV, &frameCtx.lnclBackSRV,
                                       &frameCtx.rbgLineColorOutSRV, &frameCtx.spriteAttrsSRV,
                                       &frameCtx.colorCalcWindowSRV, &frameCtx.layerOutSRV, &frameCtx.spriteAttrsSRV,
                                       &frameCtx.layerOutSRV, &vdp2.compositeOutUAV);
        }

        // Move all images to the GENERAL layout
        for (vkc::Resource *image : pendingImageInits) {
            cmdList.InitImage(*image);
        }
        pendingImageInits.clear();

        // Initialize VDP1 OIT fragment list heads buffers
        for (int i = 0; i < frames.Count(); ++i) {
            FrameContext &frameCtx = frames[i];
            cmdList->FillBuffer(frameCtx.oitListHeadsBuffer.GetPointer(), 0, VK_WHOLE_SIZE, 0xFFFFFFFF);
        }

        Reset();

        return {};
    }

    void Shutdown() {
        if (!ctx.device) {
            return;
        }
        {
            std::unique_lock lock{*queueMutex};
            (void)deviceInfo.queue.waitIdle();
        }
        // Drop the open command buffer; the pools are destroyed below
        pipelineCache.Clear();
        for (vk::ShaderModule module : shaderModules) {
            ctx.device.destroyShaderModule(module);
        }
        shaderModules.clear();
        for (int i = 0; i < frames.Count(); ++i) {
            FrameContext &frame = frames[i];
            if (frame.cmdPool) {
                ctx.device.destroyCommandPool(frame.cmdPool);
                frame.cmdPool = nullptr;
                frame.cmdBuffers.clear();
            }
        }
        if (computeFence.semaphore) {
            ctx.device.destroySemaphore(computeFence.semaphore);
            computeFence.semaphore = nullptr;
        }
    }

    /// @brief Begins recording the next command buffer of the current frame.
    void BeginCommandBuffer() {
        FrameContext &frame = frames.GetCurrentFrame();
        cmdList.Begin(frame.NextCommandBuffer(), &frame.constRing);
    }

    util::ValueResult<std::vector<char>> LoadShader(const char *path) {
        if (!g_fsShaders.is_file(path)) {
            return util::ErrorMessage{fmt::format("Embedded file not found: {}", path)};
        }
        auto file = g_fsShaders.open(path);
        return std::vector<char>{file.begin(), file.end()};
    }

    // -----------------------------------------------------------------------------------------------------------------
    // State

    void Reset() {
        // VDP1
        vdp1.vramDirty.SetAll();
        if (auto result = VDP1UploadFBRAM(); !result) {
            devlog::warn<grp::vk_base>("Failed to upload VDP1 FBRAM: {}", result.Error().message);
        }
        vdp1.action = VDP1Action::None;

        // VDP2
        vdp2.vramDirty.SetAll();
        ++vdp2.cramGeneration;
        ++vdp2.layerRenderParamsGeneration;
        ++vdp2.composeParamsGeneration;

        vdp2.nextLayerRenderLine = 0;
        vdp2.nextComposeLine = 0;

        VDP2CacheAllCRAMColors();
        VDP2UpdateEnabledLayers();
    }

    // -----------------------------------------------------------------------------------------------------------------
    // Common

    /// @brief Attempts to allocate a chunk of data in the specified upload buffer, waiting to free up space if needed.
    /// @param[in] uploadBuffer the upload buffer
    /// @param[in] size the requested size
    /// @param[in] alignment the requested alignment
    /// @param[out] outAlloc receives the allocation information
    /// @return nothing on success, an error message on failure
    util::VoidResult<> AllocateUploadBuffer(VkUploadRingBuffer &uploadBuffer, size_t size, size_t alignment,
                                            VkUploadAllocation &outAlloc) {
        // Sanity check: the upload buffer can hold transfers of this size
        YMIR_DEV_ASSERT(size < uploadBuffer.GetSize());

        if (!uploadBuffer.Allocate(size, alignment, computeFence.GetCompletedValue(), outAlloc)) {
            // Block until next fence completes and retry
            const uint64 waitValue = uploadBuffer.FindFenceValueForAllocation(size, alignment);
            if (!computeFence.Wait(waitValue)) {
                Fail("Vulkan upload wait failed");
                return util::ErrorMessage{"Vulkan upload wait failed"};
            }

            // At this point, we really should be able to allocate the buffer
            if (!uploadBuffer.Allocate(size, alignment, computeFence->GetCompletedValue(), outAlloc)) {
                // The space is held by uploads recorded in the current, not yet submitted, command list (a very busy
                // frame). Submit that work, wait for it and retry: the ring is free afterwards. Everything recorded so
                // far runs in order, and bindings are set again before each dispatch.
                if (auto submitted = SubmitCommandList()) {
                    uploadBuffer.EndFrame(submitted.Value());
                    if (!computeFence.Wait(submitted.Value())) {
                        Fail("Vulkan upload wait failed");
                        return util::ErrorMessage{"Vulkan upload wait failed"};
                    }
                    if (uploadBuffer.Allocate(size, alignment, computeFence->GetCompletedValue(), outAlloc)) {
                        devlog::debug<grp::vk_base>("Upload buffer was full; submitted pending work early");
                        return {};
                    }
                }
                YMIR_DEV_CHECK();
                std::string message = fmt::format("Failed to allocate {} bytes (align {}) in {} upload buffer", size,
                                                  alignment, uploadBuffer.GetDebugName());
                devlog::warn<grp::vk_vdp2>("{}", message);
                Fail(message);
                return util::ErrorMessage{std::move(message)};
            }
        }
        return {};
    }

    void UpdateEnhancements() {
        VDP1CommonRenderParams &params1 = vdp1.cpuCommonRenderParams;
        params1.enhancements.deinterlace = enhancements.deinterlace;
        params1.enhancements.transparentMeshes = enhancements.transparentMeshes;
        params1.enhancements.smoothBackgrounds = enhancements.smoothBackgrounds;

        vdp2.cpuCommonRenderParams.enhancements = params1.enhancements;

        const uint32 scale = std::clamp<uint32>(enhancements.resolutionScale, 1u, config::Enhancements::kMaxResolutionScale);
        if (scale != vdp1.hires.scale) {
            if (auto result = HiResAllocate(scale); !result) {
                devlog::warn<grp::vk_vdp1>("Could not set resolution scale {}: {}", scale, result.Error().message);
                (void)HiResAllocate(1);
            }
        }
        HiResUpdateActive();
    }

    // -----------------------------------------------------------------------------------------------------------------
    // Hi-res VDP1 drawing

    /// @brief Returns the VDP1 common parameters for drawing into the hi-res framebuffer.
    VDP1CommonRenderParams HiResParams() const {
        VDP1CommonRenderParams params = vdp1.cpuCommonRenderParams;
        params.enhancements.fbScale = vdp1.hires.scale;
        return params;
    }

    /// @brief (Re)allocates the hi-res buffers for the given scale (1 frees them).
    util::VoidResult<> HiResAllocate(uint32 scale) {
        auto &hires = vdp1.hires;

        // The buffers may be in use by recorded or in-flight work
        if (hires.scale > 1) {
            if (!SubmitCommandList() || !frames.WaitForLatestFrame(computeFence)) {
                Fail("could not finish work before resizing Vulkan resources");
                return util::ErrorMessage{"Vulkan resolution change could not finish pending GPU work"};
            }
        }
        hires.fbram.Release();
        hires.internalOut.Release();
        hires.oitHeads.Release();
        vdp2.hiSpriteTexture.Release();
        vdp2.hiSpriteAttrsTexture.Release();
        vdp2.hiCompositeTexture.Release();
        vdp2.hiRBGTexture.Release();
        hires.scale = 1;
        hires.active = false;
        if (scale <= 1) {
            return {};
        }

        const size_t previousImageInitCount = pendingImageInits.size();
        util::ScopeGuard rollbackImageInits{[&] { pendingImageInits.resize(previousImageInitCount); }};
        const uint32 area = scale * scale;
        if (auto result = CreateRawBuffer(hires.fbram, kVDP1FBRAMSize * 2 * 2 * 2 * area,
                                          {
                                              .srv = &hires.fbramSRV,
                                              .uav = &hires.fbramUAV,
                                              .name = "[Ymir-VDP1] Hi-res framebuffer",
                                          });
            !result) {
            return result;
        }
        if (auto result = CreateStructuredBuffer<HLSLuint>(hires.internalOut, kVDP1FBRAMSize * 2 * 2 * area,
                                                           {
                                                               .uav = &hires.internalOutUAV,
                                                               .name = "[Ymir-VDP1] Hi-res internal sprite output",
                                                           });
            !result) {
            return result;
        }
        if (auto result = CreateStructuredBuffer<HLSLuint>(hires.oitHeads, kVDP1FBRAMSize * 2 * 2 * area,
                                                           {
                                                               .uav = &hires.oitHeadsUAV,
                                                               .name = "[Ymir-VDP1] Hi-res OIT list heads",
                                                           });
            !result) {
            return result;
        }

        if (auto result = CreateTexture(vdp2.hiSpriteTexture, Fmt::R8G8B8A8_UINT, kMaxResH * scale, kMaxResV * scale,
                                        2, true,
                                        {
                                            .srv = &vdp2.hiSpriteSRV,
                                            .uav = &vdp2.hiSpriteUAV,
                                            .name = "[Ymir-VDP2] Hi-res sprite layers",
                                        });
            !result) {
            return result;
        }
        if (auto result = CreateTexture(vdp2.hiSpriteAttrsTexture, Fmt::R16_UINT, kMaxResH * scale, kMaxResV * scale,
                                        2, true,
                                        {
                                            .srv = &vdp2.hiSpriteAttrsSRV,
                                            .uav = &vdp2.hiSpriteAttrsUAV,
                                            .name = "[Ymir-VDP2] Hi-res sprite attributes",
                                        });
            !result) {
            return result;
        }
        if (auto result = CreateTexture(vdp2.hiCompositeTexture, Fmt::R8G8B8A8_UNORM, kMaxResH * scale,
                                        kMaxResV * scale, 1, false,
                                        {
                                            .uav = &vdp2.hiCompositeUAV,
                                            .name = "[Ymir-VDP2] Hi-res composite output",
                                        });
            !result) {
            return result;
        }
        if (auto result = CreateTexture(vdp2.hiRBGTexture, Fmt::R8G8B8A8_UINT, kMaxResH * scale, kMaxResV * scale, 6,
                                        true,
                                        {
                                            .srv = &vdp2.hiRBGSRV,
                                            .uav = &vdp2.hiRBGUAV,
                                            .name = "[Ymir-VDP2] Hi-res background layers",
                                        });
            !result) {
            return result;
        }
        // Only record references to the new resources after every allocation succeeds.
        rollbackImageInits.Cancel();
        cmdList->FillBuffer(hires.fbram.GetPointer(), 0, VK_WHOLE_SIZE, 0);
        cmdList->FillBuffer(hires.internalOut.GetPointer(), 0, VK_WHOLE_SIZE, 0);
        cmdList->FillBuffer(hires.oitHeads.GetPointer(), 0, VK_WHOLE_SIZE, 0xFFFFFFFF);
        for (vkc::Resource *image : pendingImageInits) {
            cmdList.InitImage(*image);
        }
        pendingImageInits.clear();

        hires.eraseDescs.Bind(&hires.fbramUAV);
        hires.fbramWriteDescs.Bind(&vdp1.fbramWritesSRV, &hires.fbramUAV);
        hires.upscaleDescs.Bind(&vdp1.fbramSRV, &hires.fbramUAV);
        for (int i = 0; i < frames.Count(); ++i) {
            FrameContext &frameCtx = frames[i];
            frameCtx.hiPolyDrawDescs.Bind(&frameCtx.spanParamsSRV, &frameCtx.spanPrefixSumsSRV,
                                          &frameCtx.cmdParamsSRV, &vdp1.vramSRV, &hires.internalOutUAV);
            frameCtx.hiPolyDrawOITDescs.Bind(&frameCtx.spanParamsSRV, &frameCtx.spanPrefixSumsSRV,
                                             &frameCtx.cmdParamsSRV, &vdp1.vramSRV, &hires.oitHeadsUAV,
                                             &frameCtx.oitFragmentsUAV, &frameCtx.oitCounterUAV);
            frameCtx.hiPolyDrawMSBDescs.Bind(&frameCtx.spanParamsSRV, &frameCtx.spanPrefixSumsSRV,
                                             &frameCtx.cmdParamsSRV, &vdp1.vramSRV, &hires.fbramUAV);
            frameCtx.hiOutputMergerDescs.Bind(&hires.fbramUAV, &hires.internalOutUAV);
            frameCtx.hiOutputMergerOITDescs.Bind(&frameCtx.oitFragmentsSRV, &hires.fbramUAV, &hires.oitHeadsUAV);
            frameCtx.hiDrawSpriteDescs.Bind(&frameCtx.layerRenderParamsSRV, &vdp2.vramSRV, &frameCtx.cramColorSRV,
                                            &frameCtx.rotParamBasesSRV, &hires.fbramSRV, &vdp2.hiSpriteUAV,
                                            &vdp2.hiSpriteAttrsUAV);
            frameCtx.hiComposeDescs.Bind(&frameCtx.composeParamsSRV, &frameCtx.layerOutSRV, &frameCtx.lnclBackSRV,
                                         &frameCtx.rbgLineColorOutSRV, &frameCtx.spriteAttrsSRV,
                                         &frameCtx.colorCalcWindowSRV, &vdp2.hiSpriteSRV, &vdp2.hiSpriteAttrsSRV,
                                         &vdp2.hiRBGSRV, &vdp2.hiCompositeUAV);
            frameCtx.hiDrawBGsDescs.Bind(&frameCtx.layerRenderParamsSRV, &vdp2.vramSRV, &frameCtx.cramColorSRV,
                                         &frameCtx.cramRotCoeffSRV, &frameCtx.rotParamBasesSRV,
                                         &frameCtx.spriteAttrsSRV, &vdp2.hiRBGUAV, &frameCtx.rbgLineColorOutUAV,
                                         &frameCtx.colorCalcWindowUAV);
        }

        hires.scale = scale;
        return {};
    }

    /// @brief Updates whether hi-res drawing is in effect; rebuilds the hi-res framebuffer when it starts.
    void HiResUpdateActive() {
        auto &hires = vdp1.hires;
        const auto &display = vdp1.cpuCommonRenderParams.displayParams;
        const bool active = hires.scale > 1 && !display.doubleDensity;
        if (active && hires.active && display.pixel8Bits != hires.pixel8Bits) {
            // Pixel size changed: the hi-res framebuffer layout follows native FBRAM
            hires.pixel8Bits = display.pixel8Bits;
            HiResRebuild();
        }
        hires.pixel8Bits = display.pixel8Bits;
        if (active && !hires.active) {
            hires.active = true;
            HiResRebuild();
        }
        hires.active = active;
    }

    /// @brief Rebuilds the hi-res framebuffer from native FBRAM.
    void HiResRebuild() {
        auto &hires = vdp1.hires;
        if (!hires.active) {
            return;
        }
        const VDP1CommonRenderParams params = HiResParams();
        // One thread per hi-res 32-bit word; native rows are 1 KiB in every 16-bit and 8-bit mode used here
        const uint32 rowBytes = (512u << params.displayParams.fbSizeH) * (params.displayParams.pixel8Bits ? 1u : 2u);
        const uint32 hiW = rowBytes * hires.scale / 4u;
        const uint32 hiH = (256u * 1024u / rowBytes) * hires.scale;
        cmdList->SetPipelineState(vdp1.upscalePSO.GetPointer());
        cmdList->SetComputeRootSignature(vdp1.upscaleRootSig.GetPointer());
        cmdList->SetComputeRoot32BitConstants(0, sizeof(params) / sizeof(uint32), &params, 0);
        cmdList->SetComputeRootDescriptorTable(1, hires.upscaleDescs.GetGPUHandle());
        cmdList->Dispatch((hiW + 31) / 32, (hiH + 7) / 8, enhancements.transparentMeshes ? 4 : 2);
    }

    /// @brief Erases the hi-res framebuffer with the current erase parameters.
    void HiResErase() {
        auto &hires = vdp1.hires;
        if (!hires.active) {
            return;
        }
        const VDP1CommonRenderParams params = HiResParams();
        const auto &erase = vdp1.cpuEraseParams;
        const uint32 width = ((erase.coords.x3 << 3) - (erase.coords.x1 << 3) + 1) * hires.scale;
        const uint32 height = (erase.coords.y3 - erase.coords.y1 + 2) * hires.scale;

        FrameContext &frameCtx = frames.GetCurrentFrame();
        cmdList->SetPipelineState(frameCtx.erasePSO.GetPointer());
        cmdList->SetComputeRootSignature(vdp1.eraseRootSig.GetPointer());
        cmdList->SetComputeRoot32BitConstants(0, sizeof(params) / sizeof(uint32), &params, 0);
        cmdList->SetComputeRoot32BitConstants(0, sizeof(vdp1.cpuEraseParams) / sizeof(uint32), &vdp1.cpuEraseParams,
                                              sizeof(params) / sizeof(uint32));
        cmdList->SetComputeRootDescriptorTable(1, hires.eraseDescs.GetGPUHandle());
        cmdList->Dispatch((width + 63) / 64, (height + 31) / 32, 1);
    }

    /// @brief Applies the uploaded FBRAM writes list to the hi-res framebuffer.
    void HiResFlushFBRAM(uint32 writeCount) {
        auto &hires = vdp1.hires;
        if (!hires.active) {
            return;
        }
        const VDP1CommonRenderParams params = HiResParams();
        cmdList->SetPipelineState(vdp1.fbramWritePSO.GetPointer());
        cmdList->SetComputeRootSignature(vdp1.fbramWriteRootSig.GetPointer());
        cmdList->SetComputeRoot32BitConstants(0, sizeof(params) / sizeof(uint32), &params, 0);
        cmdList->SetComputeRoot32BitConstants(0, 1, &writeCount, sizeof(params) / sizeof(uint32));
        cmdList->SetComputeRootDescriptorTable(1, hires.fbramWriteDescs.GetGPUHandle());
        cmdList->Dispatch((writeCount + 63) / 64, 1, 1);
    }

    /// @brief Expands one native span into hi-res spans.
    /// @param[in] spans the native span list
    /// @param[in] count the number of native spans
    /// @param[in] index the span to expand
    /// @param[in] emit function called with each hi-res span (coordinates in hi-res pixels; skip not yet computed)
    template <typename TEmit>
    void HiResExpandSpan(const std::array<VDP1SpanParams, kMaxVDP1Spans> &spans, size_t count, size_t index,
                         const std::array<VDP1CommandParams, kMaxVDP1Commands> &cmds, TEmit &&emit) {
        const sint32 S = vdp1.hires.scale;
        const VDP1SpanParams &span = spans[index];
        const sint32 c0x = span.coord0.x, c0y = span.coord0.y;
        const sint32 c1x = span.coord1.x, c1y = span.coord1.y;

        // Extends the endpoint further along the span's major axis to the far side of its pixel block
        auto extend = [&](sint32 &ax, sint32 &ay, sint32 &bx, sint32 &by) {
            const sint32 dx = c1x - c0x;
            const sint32 dy = c1y - c0y;
            if (std::abs(dx) >= std::abs(dy)) {
                (dx >= 0 ? bx : ax) += S - 1;
            } else {
                (dy >= 0 ? by : ay) += S - 1;
            }
        };

        if (!span.attrs.antialias) {
            // Line or polyline edge: the scaled line, thickened along the minor axis
            const bool xMajor = std::abs(c1x - c0x) >= std::abs(c1y - c0y);
            for (sint32 k = 0; k < S; ++k) {
                VDP1SpanParams out = span;
                sint32 ax = c0x * S + (xMajor ? 0 : k);
                sint32 ay = c0y * S + (xMajor ? k : 0);
                sint32 bx = c1x * S + (xMajor ? 0 : k);
                sint32 by = c1y * S + (xMajor ? k : 0);
                extend(ax, ay, bx, by);
                out.coord0 = {ax, ay};
                out.coord1 = {bx, by};
                emit(out);
            }
            return;
        }

        // Filled shape: interpolate towards the next line of the same command
        auto sameShape = [&](size_t other) {
            return spans[other].cmdIndex == span.cmdIndex && spans[other].attrs.antialias &&
                   spans[other].attrs.textured == span.attrs.textured;
        };
        sint32 n0x, n0y, n1x, n1y;
        const VDP1SpanParams *next = nullptr;
        if (index + 1 < count && sameShape(index + 1)) {
            next = &spans[index + 1];
            n0x = next->coord0.x;
            n0y = next->coord0.y;
            n1x = next->coord1.x;
            n1y = next->coord1.y;
        } else if (index > 0 && sameShape(index - 1)) {
            const VDP1SpanParams &prev = spans[index - 1];
            n0x = 2 * c0x - prev.coord0.x;
            n0y = 2 * c0y - prev.coord0.y;
            n1x = 2 * c1x - prev.coord1.x;
            n1y = 2 * c1y - prev.coord1.y;
        } else {
            n0x = c0x;
            n0y = c0y + 1;
            n1x = c1x;
            n1y = c1y + 1;
        }

        const VDP1CommandParams &cmd = cmds[span.cmdIndex];
        const bool endCodesEnabled = !bit::test<7>(cmd.cmdpmod);
        const bool gouraud = bit::test<2>(cmd.cmdpmod);

        for (sint32 k = 0; k < S; ++k) {
            VDP1SpanParams out = span;
            sint32 ax = c0x * S + (n0x - c0x) * k;
            sint32 ay = c0y * S + (n0y - c0y) * k;
            sint32 bx = c1x * S + (n1x - c1x) * k;
            sint32 by = c1y * S + (n1y - c1y) * k;
            extend(ax, ay, bx, by);
            out.coord0 = {ax, ay};
            out.coord1 = {bx, by};
            if (next != nullptr) {
                if (span.attrs.textured && !endCodesEnabled) {
                    const sint32 v0 = span.attrs.texV;
                    const sint32 v1 = next->attrs.texV;
                    out.attrs.texV = static_cast<uint32>(v0 + (v1 - v0) * k / S);
                }
                if (gouraud) {
                    auto lerp = [&](HLSLuint a, HLSLuint b) {
                        return static_cast<HLSLuint>(static_cast<sint32>(a) +
                                                     (static_cast<sint32>(b) - static_cast<sint32>(a)) * k / S);
                    };
                    out.gouraud0 = {lerp(span.gouraud0.x, next->gouraud0.x), lerp(span.gouraud0.y, next->gouraud0.y),
                                    lerp(span.gouraud0.z, next->gouraud0.z)};
                    out.gouraud1 = {lerp(span.gouraud1.x, next->gouraud1.x), lerp(span.gouraud1.y, next->gouraud1.y),
                                    lerp(span.gouraud1.z, next->gouraud1.z)};
                }
            }
            emit(out);
        }
    }

    /// @brief Draws the current native span list into the hi-res framebuffer.
    util::VoidResult<> HiResSubmitSpans(bool isOIT, bool isMSB) {
        auto &hires = vdp1.hires;
        if (!hires.active) {
            return {};
        }
        FrameContext &frameCtx = frames.GetCurrentFrame();
        const sint32 S = hires.scale;
        const VDP1CommonRenderParams params = HiResParams();

        // Commands with scaled clipping rectangles
        hires.cmds.assign(frameCtx.cpuCmdParams.begin(), frameCtx.cpuCmdParams.begin() + frameCtx.cpuCmdCount);
        for (VDP1CommandParams &cmd : hires.cmds) {
            cmd.sysClip.h = (cmd.sysClip.h + 1) * S - 1;
            cmd.sysClip.v = (cmd.sysClip.v + 1) * S - 1;
            cmd.userClip0.x = cmd.userClip0.x * S;
            cmd.userClip0.y = cmd.userClip0.y * S;
            cmd.userClip1.x = (cmd.userClip1.x + 1) * S - 1;
            cmd.userClip1.y = (cmd.userClip1.y + 1) * S - 1;
        }
        const uint32 fragLimit = isOIT ? kMaxVDP1OITFragmentsPerDispatch : kMaxVDP1FragmentsPerDispatch;

        hires.spans.clear();
        hires.prefixSums.assign(1, 0);

        auto dispatch = [&]() -> util::VoidResult<> {
            if (hires.spans.empty()) {
                return {};
            }
            util::ScopeGuard sgClear{[&] {
                hires.spans.clear();
                hires.prefixSums.assign(1, 0);
            }};
            vkc::Resource *uploadBufferPtr = uploadBuffer.GetBufferResource().GetPointer();
            VkUploadAllocation alloc{};
            auto upload = [&](vkc::Resource &dst, const void *data, size_t size) -> util::VoidResult<> {
                if (auto result = AllocateUploadBuffer(uploadBuffer, size, 4, alloc); !result) {
                    return result;
                }
                memcpy(alloc.data, data, size);
                cmdList->CopyBufferRegion(dst.GetPointer(), 0, uploadBufferPtr, alloc.offset, size);
                return {};
            };
            if (auto r = upload(frameCtx.spanParamsBuffer, hires.spans.data(),
                                hires.spans.size() * sizeof(VDP1SpanParams));
                !r) {
                return r;
            }
            if (auto r = upload(frameCtx.spanPrefixSumsBuffer, hires.prefixSums.data(),
                                hires.prefixSums.size() * sizeof(HLSLuint));
                !r) {
                return r;
            }
            if (auto r = upload(frameCtx.cmdParamsBuffer, hires.cmds.data(),
                                hires.cmds.size() * sizeof(VDP1CommandParams));
                !r) {
                return r;
            }

            if (isOIT) {
                cmdList->FillBuffer(frameCtx.oitCounterBuffer.GetPointer(), 0, VK_WHOLE_SIZE, 0);
            }

            VDP1PolyDrawParams polyParams = vdp1.cpuPolyDrawParams;
            polyParams.numSpans = hires.spans.size();
            const vkc::RootSignature &rootSig = isOIT ? vdp1.polyDrawOITRootSig : vdp1.polyDrawRootSig;
            const vkc::DescriptorTable &descs = isOIT   ? frameCtx.hiPolyDrawOITDescs
                                                : isMSB ? frameCtx.hiPolyDrawMSBDescs
                                                        : frameCtx.hiPolyDrawDescs;
            cmdList->SetPipelineState(frameCtx.polyDrawPSOs[vdp1.currPolyDrawShaderIndex].GetPointer());
            cmdList->SetComputeRootSignature(rootSig.GetPointer());
            cmdList->SetComputeRoot32BitConstants(0, sizeof(params) / sizeof(uint32), &params, 0);
            cmdList->SetComputeRoot32BitConstants(0, sizeof(polyParams) / sizeof(uint32), &polyParams,
                                                  sizeof(params) / sizeof(uint32));
            cmdList->SetComputeRootDescriptorTable(1, descs.GetGPUHandle());
            cmdList->Dispatch((hires.prefixSums.back() + 63) / 64, 1, 1);

            if (!isMSB) {
                const bool isMergerOIT = IsVDP1OutputMergerShaderOIT(vdp1.currOutputMergerShaderIndex);
                const vkc::RootSignature &mergeRootSig =
                    isMergerOIT ? vdp1.outputMergerOITRootSig : vdp1.outputMergerRootSig;
                const vkc::DescriptorTable &tbl =
                    isMergerOIT ? frameCtx.hiOutputMergerOITDescs : frameCtx.hiOutputMergerDescs;
                const VDP1Regs &regs1 = vdpState.regs1;
                const uint32 pixelsPerEntry = regs1.tvmr.pixel8Bits ? 4u : 2u; // each entry is 32 bits
                const uint32 mergeW = regs1.tvmr.fbSizeH * S / pixelsPerEntry;
                const uint32 mergeH = regs1.tvmr.fbSizeV * S;
                cmdList->SetPipelineState(frameCtx.outputMergerPSOs[vdp1.currOutputMergerShaderIndex].GetPointer());
                cmdList->SetComputeRootSignature(mergeRootSig.GetPointer());
                cmdList->SetComputeRoot32BitConstants(0, sizeof(params) / sizeof(uint32), &params, 0);
                cmdList->SetComputeRootDescriptorTable(1, tbl.GetGPUHandle());
                cmdList->Dispatch((mergeW + 7) / 8, (mergeH + 7) / 8, 1);
            }
            return {};
        };

        const sint32 clipH = vdpState.state1.sysClipH;
        const sint32 clipV = vdpState.state1.sysClipV;
        const sint32 hiClipH = (clipH + 1) * S - 1;
        const sint32 hiClipV = (clipV + 1) * S - 1;
        util::VoidResult<> status{};

        for (size_t i = 0; i < frameCtx.cpuSpanCount; ++i) {
            HiResExpandSpan(frameCtx.cpuSpanParams, frameCtx.cpuSpanCount, i, frameCtx.cpuCmdParams,
                            [&](VDP1SpanParams &out) {
                                if (!status) {
                                    return;
                                }
                                LineStepper line{CoordS32{out.coord0.x, out.coord0.y},
                                                 CoordS32{out.coord1.x, out.coord1.y}};
                                const uint32 skip = line.SystemClip(hiClipH, hiClipV);
                                const uint32 length = line.Length();
                                if (length == 0 || skip > 0xFFFF) {
                                    return;
                                }
                                if (hires.spans.size() + 1 >= kMaxVDP1Spans ||
                                    hires.prefixSums.back() + length >= fragLimit) {
                                    status = dispatch();
                                }
                                out.skip = skip;
                                hires.spans.push_back(out);
                                hires.prefixSums.push_back(hires.prefixSums.back() + length);
                            });
        }
        if (!status) {
            return status;
        }
        return dispatch();
    }

    // -----------------------------------------------------------------------------------------------------------------
    // VDP1 rendering

    void VDP1WriteVRAM(uint32 address) {
        // Submit spans if the target address is in use by a textured polygon in the current batch
        if (vdp1.vramTexUsageTracker.IsInUse(address)) [[unlikely]] {
            devlog::trace<grp::vk_vdp1>("VDP1 VRAM write to {:05X} which is in use by pending spans; submitting now",
                                          address);
            VDP1SubmitSpans();
        }
        vdp1.vramDirty.Set(address >> VDP1Resources::kVRAMDirtyBitmapChunkSizeShift);
    }

    /// @brief Makes GPU writes to the FBRAM download buffer visible to the CPU (non-coherent memory).
    void InvalidateDownloadBuffer() {
        const vk::MappedMemoryRange range{
            .memory = vdp1.fbramDownloadBuffer.memory,
            .offset = 0,
            .size = VK_WHOLE_SIZE,
        };
        (void)ctx.device.invalidateMappedMemoryRanges(range);
    }

    void VDP1DownloadFBRAM() {
        // Bail out if there have been no changes
        if (!vdp1.fbramReadbackCopyPending) {
            return;
        }
        vdp1.fbramReadbackCopyPending = false;

        // Submit partial GPU command list
        auto result = SubmitCommandList();
        if (!result) {
            devlog::warn<grp::vk_base>("Failed to submit command list: {}", result.Error().message);
            return;
        }

        // Wait for it to complete
        if (!computeFence.Wait(result.Value())) {
            Fail("Vulkan framebuffer readback wait failed");
            return;
        }
        InvalidateDownloadBuffer();

        // Copy the downloaded framebuffer
        const uint8 fb = vdp1.fbramReadbackFB;
        memcpy(vdpState.mem1.FBRAM[fb].data(),
               static_cast<const uint8 *>(vdp1.fbramDownloadBufferPtr) + kVDP1FBRAMSize * fb, kVDP1FBRAMSize);
    }

    /// @brief Downloads all four FBRAM-sized buffers (main, deinterlace alternate field, main and alternate
    /// transparent mesh; two framebuffers each) and waits for the GPU.
    /// @return a pointer to the downloaded data (`kVDP1FBRAMSize * 2 * 4` bytes, valid until the next download), or
    /// `nullptr` on failure
    const uint8 *VDP1DownloadAllFBRAM() {
        static constexpr size_t kFrameSize = kVDP1FBRAMSize * 2;
        if (vdp1.action != VDP1Action::FBRAMWrite) {
            VDP1FlushWork();
        }
        cmdList->CopyBufferRegion(vdp1.fbramDownloadBuffer.GetPointer(), 0, vdp1.fbramBuffer.GetPointer(), 0,
                                  kFrameSize * 4);
        // The standard FBRAM copy is in the download buffer now; any pending one is superseded.
        vdp1.fbramReadbackCopyPending = false;

        auto result = SubmitCommandList();
        if (!result) {
            devlog::warn<grp::vk_base>("Failed to submit command list: {}", result.Error().message);
            return nullptr;
        }
        if (!computeFence.Wait(result.Value())) {
            Fail("Vulkan framebuffer readback wait failed");
            return nullptr;
        }
        InvalidateDownloadBuffer();
        return static_cast<const uint8 *>(vdp1.fbramDownloadBufferPtr);
    }

    /// @brief Syncs FBRAM before a save state. With transparent meshes on, downloads all buffers in one GPU round
    /// trip and keeps the mesh buffers for `SaveState`; otherwise the usual FBRAM sync.
    void VDP1PreSaveStateSync() {
        static constexpr size_t kFrameSize = kVDP1FBRAMSize * 2;
        savedMeshFBRAMValid = false;
        if (!enhancements.transparentMeshes) {
            VDP1SyncBothFB();
            return;
        }
        const uint8 *data = VDP1DownloadAllFBRAM();
        if (data == nullptr) {
            return;
        }
        memcpy(vdpState.mem1.FBRAM.data(), data, kFrameSize);
        vdp1.fbramReadbackDirty = false;
        vdp1.fbramReadbackFB = vdpState.fbIndex.draw;
        for (size_t alt = 0; alt < 2; ++alt) {
            for (size_t fb = 0; fb < 2; ++fb) {
                memcpy(savedMeshFBRAM[alt][fb].data(), data + kFrameSize * (2 + alt) + kVDP1FBRAMSize * fb,
                       kVDP1FBRAMSize);
            }
        }
        savedMeshFBRAMValid = true;
    }

    /// @brief Mesh buffers downloaded by `VDP1PreSaveStateSync` ([altField][fbIndex]).
    std::array<std::array<std::array<uint8, kVDP1FBRAMSize>, 2>, 2> savedMeshFBRAM{};
    bool savedMeshFBRAMValid = false;

    /// @brief Writes the enhancement framebuffers in the same order as the software renderer: deinterlace alternate
    /// field (draw, display), then main and alternate transparent mesh buffers (draw, display each).
    void VDP1DumpExtraFramebuffers(std::ostream &out) {
        static constexpr size_t kFrameSize = kVDP1FBRAMSize * 2;
        if (!enhancements.deinterlace && !enhancements.transparentMeshes) {
            return;
        }
        const uint8 *data = VDP1DownloadAllFBRAM();
        if (data == nullptr) {
            return;
        }
        const size_t drawFB = vdpState.fbIndex.draw;
        const size_t dispFB = vdpState.fbIndex.display;
        auto write = [&](size_t buffer, size_t fb) {
            out.write(reinterpret_cast<const char *>(data + kFrameSize * buffer + kVDP1FBRAMSize * fb),
                      kVDP1FBRAMSize);
        };
        if (enhancements.deinterlace) {
            write(1, drawFB);
            write(1, dispFB);
        }
        if (enhancements.transparentMeshes) {
            write(2, drawFB);
            write(2, dispFB);
            write(3, drawFB);
            write(3, dispFB);
        }
    }

    void VDP1SyncFB() {
        // NOTE: intentionally not syncing FBRAM writes because these happened before the reads
        if (vdp1.action != VDP1Action::FBRAMWrite) {
            VDP1FlushWork();
        }
        VDP1CopyFBRAMToReadback();
        VDP1DownloadFBRAM();
    }

    void VDP1DebugSyncFB() {
        vdp1.fbramDebugSyncRequest.store(true, std::memory_order_release);
    }

    void VDP1WriteFB(uint32 address, uint32 size) {
        VDP1UpdateAction(VDP1Action::FBRAMWrite);
        for (uint32 i = 0; i < size; ++i) {
            vdp1.fbramDirty.Set(address + i);
        }
    }

    void VDP1WriteReg() {
        VDP1UpdateAction(VDP1Action::RegWrite);
    }

    [[nodiscard]] util::VoidResult<> VDP1FlushVRAM() {
        if (!vdp1.vramDirty) {
            return {};
        }

        vkc::Resource *dstResource = vdp1.vramBuffer.GetPointer();
        vkc::Resource *uploadBufferPtr = uploadBuffer.GetBufferResource().GetPointer();

        // Emit barrier transition

        // Upload all modified VRAM chunks
        size_t pos, count = 0;
        VkUploadAllocation alloc{};
        for (pos = vdp1.vramDirty.FindNext(count); pos < vdp1.vramDirty.Size();
             pos = vdp1.vramDirty.FindNext(count, pos + count)) {
            const uint32 vramOffset = pos << VDP2Resources::kVRAMDirtyBitmapChunkSizeShift;
            const uint32 size = count << VDP2Resources::kVRAMDirtyBitmapChunkSizeShift;

            // Get upload buffer chunk for this transfer
            if (auto result = AllocateUploadBuffer(uploadBuffer, size, 4, alloc); !result) {
                return util::ErrorMessage{
                    fmt::format("Failed to allocate upload buffer for VDP1 VRAM chunk: {}", result.Error().message)};
            }

            // Upload VRAM chunk
            memcpy(alloc.data, &vdpState.mem1.VRAM[vramOffset], size);
            cmdList->CopyBufferRegion(dstResource, vramOffset, uploadBufferPtr, alloc.offset, size);
        }
        vdp1.vramDirty.ClearAll();

        return {};
    }

    /// @brief Uploads the entire VDP1 FBRAM to the GPU.
    /// @return nothing, or an error message
    [[nodiscard]] util::VoidResult<> VDP1UploadFBRAM() {
        static constexpr size_t kFrameSize = kVDP1FBRAMSize * 2;

        vkc::Resource *dstResource = vdp1.fbramBuffer.GetPointer();
        vkc::Resource *uploadBufferPtr = uploadBuffer.GetBufferResource().GetPointer();

        // Transition to copy

        // Get upload buffer chunk
        VkUploadAllocation alloc{};
        if (auto result = AllocateUploadBuffer(uploadBuffer, kFrameSize, 4, alloc); !result) {
            return util::ErrorMessage{
                fmt::format("Failed to allocate upload buffer for VDP1 FBRAM: {}", result.Error().message)};
        }

        // Upload buffer
        memcpy(alloc.data, vdpState.mem1.FBRAM.data(), kFrameSize);
        cmdList->CopyBufferRegion(dstResource, kFrameSize * 0, uploadBufferPtr, alloc.offset, kFrameSize);
        if (enhancements.deinterlace) {
            cmdList->CopyBufferRegion(dstResource, kFrameSize * 1, uploadBufferPtr, alloc.offset, kFrameSize);
        }

        if (enhancements.transparentMeshes && vdp1.pendingMeshFBRAMValid) {
            // Restore the mesh buffers from a loaded save state
            // Buffers 2 and 3 are the main and alternate mesh buffers respectively
            vdp1.pendingMeshFBRAMValid = false;
            VkUploadAllocation meshAlloc{};
            if (auto result = AllocateUploadBuffer(uploadBuffer, kFrameSize * 2, 4, meshAlloc); !result) {
                return util::ErrorMessage{
                    fmt::format("Failed to allocate upload buffer for VDP1 mesh FBRAM: {}", result.Error().message)};
            }
            auto *meshData = static_cast<uint8 *>(meshAlloc.data);
            for (size_t alt = 0; alt < 2; ++alt) {
                for (size_t fb = 0; fb < 2; ++fb) {
                    memcpy(meshData + kFrameSize * alt + kVDP1FBRAMSize * fb, vdp1.pendingMeshFBRAM[alt][fb].data(),
                           kVDP1FBRAMSize);
                }
            }
            cmdList->CopyBufferRegion(dstResource, kFrameSize * 2, uploadBufferPtr, meshAlloc.offset, kFrameSize * 2);
        } else if (enhancements.transparentMeshes) {
            // Transition to UAV usage for clearing

            // Clear mesh buffers
            // Buffers 2 and 3 are the main and alternate mesh buffers respectively
            // (byte range; buffer 3 only exists with deinterlacing)
            const uint64 clearEnd = kFrameSize * (enhancements.deinterlace ? 4 : 3);
            cmdList->FillBuffer(dstResource, kFrameSize * 2, clearEnd - kFrameSize * 2, 0);
        }

        // A loaded state's mesh buffers only apply to this upload
        vdp1.pendingMeshFBRAMValid = false;

        // No longer dirty
        vdp1.fbramDirty.ClearAll();

        // Mark GPU-side FBRAM as dirty
        vdp1.fbramReadbackDirty = true;

        // Hi-res framebuffer follows the uploaded contents
        HiResRebuild();

        return {};
    }

    /// @brief Uploads modified portions of VDP1 FBRAM to the GPU
    /// @return nothing, or an error message
    [[nodiscard]] util::VoidResult<> VDP1FlushFBRAM() {
        if (!vdp1.fbramDirty) {
            return {};
        }

        vkc::Resource *dstResource = vdp1.fbramWritesBuffer.GetPointer();
        vkc::Resource *uploadBufferPtr = uploadBuffer.GetBufferResource().GetPointer();

        // Transition to copy

        auto &fb = vdpState.mem1.FBRAM[vdpState.fbIndex.draw];

        // Group modified FBRAM writes into 32-bit chunks
        size_t pos, count = 0;
        const uint64 *bitmapData = vdp1.fbramDirty.GetData();
        for (pos = vdp1.fbramDirty.FindNextGroup<4>(count); pos < vdp1.fbramDirty.Size();
             pos = vdp1.fbramDirty.FindNextGroup<4>(count, pos + count)) {
            const uint32 baseAddress = pos;

            for (size_t i = 0; i < count; i += 4) {
                VDP1FBRAMWrite &write = vdp1.cpuFBRAMWritesList.emplace_back();
                write.address = baseAddress + i;

                const uint8 bits = bitmapData[write.address >> 6u] >> (write.address & 63u);
                write.andMask = 0;
                for (uint32 j = 0; j < 4; ++j) {
                    const uint32 shift = j * 8u;
                    if (((bits >> j) & 1u) == 0u) {
                        write.andMask |= (0xFFu << shift);
                    }
                }
                write.orMask = util::ReadLE<uint32>(&fb[write.address]);
                write.orMask &= ~write.andMask;
            }
        }
        vdp1.fbramDirty.ClearAll();

        assert(!vdp1.cpuFBRAMWritesList.empty());

        // Get upload buffer chunk for this transfer
        VkUploadAllocation alloc{};
        const size_t size = vdp1.cpuFBRAMWritesList.size() * sizeof(VDP1FBRAMWrite);
        if (auto result = AllocateUploadBuffer(uploadBuffer, size, 4, alloc); !result) {
            return util::ErrorMessage{
                fmt::format("Failed to allocate upload buffer for VDP1 FBRAM writes list: {}", result.Error().message)};
        }

        // Upload list
        memcpy(alloc.data, vdp1.cpuFBRAMWritesList.data(), size);
        cmdList->CopyBufferRegion(dstResource, 0, uploadBufferPtr, alloc.offset, size);

        // Transition to SRV usage

        // Dispatch FBRAM write compute shader
        const uint32 writeCount = vdp1.cpuFBRAMWritesList.size();
        cmdList->SetPipelineState(vdp1.fbramWritePSO.GetPointer());
        cmdList->SetComputeRootSignature(vdp1.fbramWriteRootSig.GetPointer());
        cmdList->SetComputeRoot32BitConstants(0, sizeof(vdp1.cpuCommonRenderParams) / sizeof(uint32),
                                              &vdp1.cpuCommonRenderParams, 0);
        cmdList->SetComputeRoot32BitConstants(0, 1, &writeCount, sizeof(vdp1.cpuCommonRenderParams) / sizeof(uint32));
        cmdList->SetComputeRootDescriptorTable(1, vdp1.fbramWriteDescs.GetGPUHandle());
        cmdList->Dispatch((writeCount + 63) / 64, 1, 1);

        HiResFlushFBRAM(writeCount);

        // Insert UAV barrier to ensure the following shaders see these changes

        // Mark GPU-side FBRAM as dirty
        vdp1.fbramReadbackDirty = true;

        vdp1.cpuFBRAMWritesList.clear();

        return {};
    }

    void VDP1EraseFramebuffer(uint64 cycles) {
        VDP1UpdateAction(VDP1Action::Erase);

        const VDP1Regs &regs1 = vdpState.regs1;

        if (regs1.eraseX1Latch == regs1.eraseX3Latch || regs1.eraseY1Latch == regs1.eraseY3Latch) {
            // Nothing to erase
            return;
        }

        const VDP2Regs &regs2 = vdpState.regs2;

        // Vertical scale is doubled in double-interlace mode
        const bool doubleDensity = regs2.TVMD.LSMDn == InterlaceMode::DoubleDensity;
        const uint32 scaleV = doubleDensity ? 1u : 0u;

        // Constrain erase area to certain limits based on current resolution
        const uint32 maxH = (regs2.TVMD.HRESOn & 1) ? 428 : 400;
        const uint32 maxV = (VRes - 1u) >> scaleV;

        vdp1.cpuEraseParams.coords.x1 = std::min<uint32>(regs1.eraseX1Latch, maxH) >> 3u;
        vdp1.cpuEraseParams.coords.y1 = std::min<uint32>(regs1.eraseY1Latch, maxV);
        vdp1.cpuEraseParams.coords.x3 = std::min<uint32>(regs1.eraseX3Latch, maxH) >> 3u;
        vdp1.cpuEraseParams.coords.y3 = std::min<uint32>(regs1.eraseY3Latch, maxV);
        vdp1.cpuEraseParams.coords.scaleV = scaleV;

        vdp1.cpuEraseParams.erase.writeValue = bit::byte_swap<uint16>(regs1.eraseWriteValueLatch);
        vdp1.cpuEraseParams.erase.addressShift = regs1.tvmr.eraseOffsetShift - 8;

        vdp1.cpuEraseParams.vblank.enable = cycles != 0;
        if (vdp1.cpuEraseParams.vblank.enable) {
            // Compute last line and pixel that can be drawn with the given cycle budget
            const uint32 lineWidth = (vdp1.cpuEraseParams.coords.x3 << 3u) - (vdp1.cpuEraseParams.coords.x1 << 3u);
            if (lineWidth > 0) {
                vdp1.cpuEraseParams.vblank.maxY = cycles / lineWidth + vdp1.cpuEraseParams.coords.y1;
                vdp1.cpuEraseParams.vblank.maxX = cycles % lineWidth + vdp1.cpuEraseParams.coords.x1;
            } else {
                vdp1.cpuEraseParams.vblank.maxY = 0;
                vdp1.cpuEraseParams.vblank.maxX = 0;
            }
        }

        // Do framebuffer erase
        const auto &erase = vdp1.cpuEraseParams;
        const uint32 width = (erase.coords.x3 << 3) - (erase.coords.x1 << 3) + 1;
        const uint32 height = erase.coords.y3 - erase.coords.y1 + 1;

        FrameContext &frameCtx = frames.GetCurrentFrame();

        // Transition FBRAM to UAV usage

        // Dispatch erase shader
        cmdList->SetPipelineState(frameCtx.erasePSO.GetPointer());
        cmdList->SetComputeRootSignature(vdp1.eraseRootSig.GetPointer());
        cmdList->SetComputeRoot32BitConstants(0, sizeof(vdp1.cpuCommonRenderParams) / sizeof(uint32),
                                              &vdp1.cpuCommonRenderParams, 0);
        cmdList->SetComputeRoot32BitConstants(0, sizeof(vdp1.cpuEraseParams) / sizeof(uint32), &vdp1.cpuEraseParams,
                                              sizeof(vdp1.cpuCommonRenderParams) / sizeof(uint32));
        cmdList->SetComputeRootDescriptorTable(1, frameCtx.eraseDescs.GetGPUHandle());
        cmdList->Dispatch((width + 63) / 64, (height + 31) / 32, 1);
        // NOTE: works on 32-bit units, so two writes per thread, hence why (width+63)/64 instead of +31/32

        HiResErase();

        // Insert UAV barrier to ensure the following shaders see these changes

        // Mark GPU-side FBRAM as dirty
        vdp1.fbramReadbackDirty = true;
    }

    void VDP1SwapFramebuffer() {
        VDP1UpdateAction(VDP1Action::Swap);

        VDP1CopyFBRAMToReadback();
    }

    /// @brief Copies GPU-modified FBRAM to the readback buffer.
    void VDP1CopyFBRAMToReadback() {
        // The CPU reads the draw framebuffer, so only that one is downloaded
        const uint8 fb = vdpState.fbIndex.draw;
        if (!vdp1.fbramReadbackDirty && vdp1.fbramReadbackFB == fb) {
            return;
        }
        vdp1.fbramReadbackDirty = false;
        vdp1.fbramReadbackCopyPending = true;
        vdp1.fbramReadbackFB = fb;

        // Download FBRAM
        cmdList->CopyBufferRegion(vdp1.fbramDownloadBuffer.GetPointer(), kVDP1FBRAMSize * fb,
                                  vdp1.fbramBuffer.GetPointer(), kVDP1FBRAMSize * fb, kVDP1FBRAMSize);
    }

    /// @brief Downloads both framebuffers into VDP1 FBRAM (save states, debugger).
    void VDP1SyncBothFB() {
        static constexpr size_t kFrameSize = kVDP1FBRAMSize * 2;
        const uint8 *data = VDP1DownloadAllFBRAM();
        if (data == nullptr) {
            return;
        }
        memcpy(vdpState.mem1.FBRAM.data(), data, kFrameSize);
        vdp1.fbramReadbackDirty = false;
        vdp1.fbramReadbackFB = vdpState.fbIndex.draw;
    }

    void VDP1BeginFrame() {
        const VDP1Regs &regs1 = vdpState.regs1;
        const VDP2Regs &regs2 = vdpState.regs2;
        vdp1.doubleV =
            enhancements.deinterlace && regs2.TVMD.LSMDn == InterlaceMode::DoubleDensity && !regs1.dblInterlaceEnable;
    }

    void VDP1ExecuteCommand(uint32 cmdAddress, VDP1Command::Control control) {
        VDP1UpdateAction(VDP1Action::Draw);

        switch (control.command) {
        case VDP1Command::CommandType::DrawNormalSprite: VDP1Cmd_DrawNormalSprite(cmdAddress, control); break;
        case VDP1Command::CommandType::DrawScaledSprite: VDP1Cmd_DrawScaledSprite(cmdAddress, control); break;
        case VDP1Command::CommandType::DrawDistortedSprite: [[fallthrough]];
        case VDP1Command::CommandType::DrawDistortedSpriteAlt: VDP1Cmd_DrawDistortedSprite(cmdAddress, control); break;

        case VDP1Command::CommandType::DrawPolygon: VDP1Cmd_DrawPolygon(cmdAddress); break;
        case VDP1Command::CommandType::DrawPolylines: [[fallthrough]];
        case VDP1Command::CommandType::DrawPolylinesAlt: VDP1Cmd_DrawPolylines(cmdAddress); break;
        case VDP1Command::CommandType::DrawLine: VDP1Cmd_DrawLine(cmdAddress); break;

        case VDP1Command::CommandType::UserClipping: [[fallthrough]];
        case VDP1Command::CommandType::UserClippingAlt: VDP1Cmd_SetUserClipping(cmdAddress); break;
        case VDP1Command::CommandType::SystemClipping: VDP1Cmd_SetSystemClipping(cmdAddress); break;
        case VDP1Command::CommandType::SetLocalCoordinates: VDP1Cmd_SetLocalCoordinates(cmdAddress); break;
        }
    }

    struct VDP1CommandData {
        VDP1Command::DrawMode mode;
        uint16 color;

        uint32 charAddr;
        VDP1Command::Size size;
    };

    struct VDP1SpanData {
        uint16 cmdIndex;
        VDP1Command::DrawMode mode;
        Color555 gouraud0;
        Color555 gouraud1;

        uint32 charAddr;
        VDP1Command::Size size;
        uint32 texV;
        bool flipH;
        uint32 endCodeIndex;
    };

    util::VoidResult<> VDP1SubmitSpans() {
        FrameContext &frameCtx = frames.GetCurrentFrame();
        if (frameCtx.cpuSpanCount == 0) {
            // No spans to dispatch
            frameCtx.cpuCmdCount = 0;
            return {};
        }

        // Clear counters even if we fail to submit them to avoid crashes on extreme cases.
        // Errors should never happen, however.
        util::ScopeGuard sgFinish{[&] {
            frameCtx.cpuSpanCount = 0;
            frameCtx.cpuCmdCount = 0;
            vdp1.vramTexUsageTracker.Clear();
        }};

        // We should have a shader selected by now
        assert(vdp1.currPolyDrawShaderIndex != -1);

        vdp1.cpuPolyDrawParams.numSpans = frameCtx.cpuSpanCount;

        if (auto result = VDP1FlushVRAM(); !result) {
            devlog::warn<grp::vk_vdp1>("VDP1 VRAM flush failed: {}", result.Error().message);
        }

        vkc::Resource *uploadBufferPtr = uploadBuffer.GetBufferResource().GetPointer();
        VkUploadAllocation alloc{};


        // Upload spans
        {
            const size_t size = sizeof(VDP1SpanParams) * frameCtx.cpuSpanCount;
            if (auto result = AllocateUploadBuffer(uploadBuffer, size, 4, alloc); !result) {
                return util::ErrorMessage{fmt::format("Failed to allocate upload buffer for VDP1 span parameters: {}",
                                                      result.Error().message)};
            }
            memcpy(alloc.data, &frameCtx.cpuSpanParams, size);

            cmdList->CopyBufferRegion(frameCtx.spanParamsBuffer.GetPointer(), 0, uploadBufferPtr, alloc.offset, size);
        }

        // Upload prefix sums
        {
            const size_t size = sizeof(HLSLuint) * (frameCtx.cpuSpanCount + 1);
            if (auto result = AllocateUploadBuffer(uploadBuffer, size, 4, alloc); !result) {
                return util::ErrorMessage{fmt::format("Failed to allocate upload buffer for VDP1 span prefix sums: {}",
                                                      result.Error().message)};
            }
            memcpy(alloc.data, &frameCtx.cpuSpanPrefixSums, size);

            cmdList->CopyBufferRegion(frameCtx.spanPrefixSumsBuffer.GetPointer(), 0, uploadBufferPtr, alloc.offset,
                                      size);
        }

        // Upload commands
        {
            const size_t size = sizeof(VDP1CommandParams) * frameCtx.cpuCmdCount;
            if (auto result = AllocateUploadBuffer(uploadBuffer, size, 4, alloc); !result) {
                return util::ErrorMessage{fmt::format(
                    "Failed to allocate upload buffer for VDP1 commands parameters: {}", result.Error().message)};
            }
            memcpy(alloc.data, &frameCtx.cpuCmdParams, size);

            cmdList->CopyBufferRegion(frameCtx.cmdParamsBuffer.GetPointer(), 0, uploadBufferPtr, alloc.offset, size);
        }


        const bool isOIT = IsVDP1PolyDrawShaderOIT(vdp1.currPolyDrawShaderIndex);
        const bool isMSB = IsVDP1PolyDrawShaderMSB(vdp1.currPolyDrawShaderIndex);

        if (isMSB) {
        } else if (isOIT) {

            // Reset atomic counter
            cmdList->FillBuffer(frameCtx.oitCounterBuffer.GetPointer(), 0, VK_WHOLE_SIZE, 0);

        }

        // Dispatch polygon drawing shader
        const vkc::RootSignature &rootSig = isOIT ? vdp1.polyDrawOITRootSig : vdp1.polyDrawRootSig;
        const vkc::DescriptorTable &descs = isOIT   ? frameCtx.polyDrawOITDescs
                                       : isMSB ? frameCtx.polyDrawMSBDescs
                                               : frameCtx.polyDrawDescs;
        cmdList->SetPipelineState(frameCtx.polyDrawPSOs[vdp1.currPolyDrawShaderIndex].GetPointer());
        cmdList->SetComputeRootSignature(rootSig.GetPointer());
        cmdList->SetComputeRoot32BitConstants(0, sizeof(vdp1.cpuCommonRenderParams) / sizeof(uint32),
                                              &vdp1.cpuCommonRenderParams, 0);
        cmdList->SetComputeRoot32BitConstants(0, sizeof(vdp1.cpuPolyDrawParams) / sizeof(uint32),
                                              &vdp1.cpuPolyDrawParams,
                                              sizeof(vdp1.cpuCommonRenderParams) / sizeof(uint32));
        cmdList->SetComputeRootDescriptorTable(1, descs.GetGPUHandle());
        cmdList->Dispatch((frameCtx.cpuSpanPrefixSums[frameCtx.cpuSpanCount] + 63) / 64, 1, 1);

        // Merge output into FBRAM if needed.
        // MSB shader writes directly to FBRAM, no merging needed.
        if (!isMSB) {
            const bool isMergerOIT = IsVDP1OutputMergerShaderOIT(vdp1.currOutputMergerShaderIndex);
            if (isMergerOIT) {
            }

            // Set up parameters
            const vkc::RootSignature &rootSig = isMergerOIT ? vdp1.outputMergerOITRootSig : vdp1.outputMergerRootSig;
            const vkc::DescriptorTable &tbl = isMergerOIT ? frameCtx.outputMergerOITDescs : frameCtx.outputMergerDescs;
            const VDP1Regs &regs1 = vdpState.regs1;
            const VDP2Regs &regs2 = vdpState.regs2;
            const uint32 pixelsPerEntry = regs1.tvmr.pixel8Bits ? 4u : 2u; // each entry is 32 bits
            const uint32 mergeW = regs1.tvmr.fbSizeH / pixelsPerEntry;
            const uint32 mergeH = regs1.tvmr.fbSizeV;
            const uint32 mergeZ = regs2.TVMD.IsInterlaced() && enhancements.deinterlace ? 2 : 1;

            // Dispatch output merger shader
            cmdList->SetPipelineState(frameCtx.outputMergerPSOs[vdp1.currOutputMergerShaderIndex].GetPointer());
            cmdList->SetComputeRootSignature(rootSig.GetPointer());
            cmdList->SetComputeRoot32BitConstants(0, sizeof(vdp1.cpuCommonRenderParams) / sizeof(uint32),
                                                  &vdp1.cpuCommonRenderParams, 0);
            cmdList->SetComputeRootDescriptorTable(1, tbl.GetGPUHandle());
            cmdList->Dispatch((mergeW + 7) / 8, (mergeH + 7) / 8, mergeZ);
        }

        if (auto result = HiResSubmitSpans(isOIT, isMSB); !result) {
            devlog::warn<grp::vk_vdp1>("Hi-res VDP1 drawing failed: {}", result.Error().message);
        }

        vdp1.fbramReadbackDirty = true;

        return {};
    }

    void VDP1UpdateCommonRenderParams() {
        VDP1CommonRenderParams &params = vdp1.cpuCommonRenderParams;
        const VDP1Regs &regs1 = vdpState.regs1;
        const VDP2Regs &regs2 = vdpState.regs2;
        const bool doubleDensity = regs2.TVMD.LSMDn == InterlaceMode::DoubleDensity;

        auto &displayParams = params.displayParams;
        displayParams.fbSizeH = std::countr_zero(regs1.tvmr.fbSizeH) - 9u;
        displayParams.fbSizeV = std::countr_zero(regs1.tvmr.fbSizeV) - 8u;
        displayParams.pixel8Bits = regs1.tvmr.pixel8Bits;
        displayParams.doubleDensity = doubleDensity;
        displayParams.dblInterlaceEnable = regs1.dblInterlaceEnable;
        displayParams.dblInterlaceDrawLine = regs1.dblInterlaceDrawLine;
        displayParams.evenOddCoordSelect = regs1.evenOddCoordSelect;

        HiResUpdateActive();
    }

    void VDP1SelectPolyDrawShader(VDP1Command::DrawMode mode) {
        // Submit existing spans before switching shaders
        const size_t polyDrawIndex = MakeVDP1PolyDrawShaderIndex(mode);
        const size_t outputMergerIndex = MakeVDP1OutputMergerShaderIndex(mode);
        if (vdp1.currPolyDrawShaderIndex != polyDrawIndex || vdp1.currOutputMergerShaderIndex != outputMergerIndex) {
            VDP1SubmitSpans();
            vdp1.currPolyDrawShaderIndex = polyDrawIndex;
            vdp1.currOutputMergerShaderIndex = outputMergerIndex;
        }
    }

    uint16 VDP1AddCommand(const VDP1CommandData &data, bool textured) {
        FrameContext &frameCtx = frames.GetCurrentFrame();

        // If list is full, flush it
        if (frameCtx.cpuCmdCount + 1 >= kMaxVDP1Commands) {
            VDP1SubmitSpans();
        }

        // Switch polygon drawing shader based on the current settings
        VDP1SelectPolyDrawShader(data.mode);

        const uint16 cmdIndex = frameCtx.cpuCmdCount++;
        VDP1CommandParams &cmdParams = frameCtx.cpuCmdParams[cmdIndex];

        const VDP1State &state = vdpState.state1;
        const sint32 doubleV = vdp1.doubleV ? 1 : 0;
        cmdParams.userClip0.x = state.userClipX0;
        cmdParams.userClip0.y = (state.userClipY0 << doubleV) | doubleV;
        cmdParams.userClip1.x = state.userClipX1;
        cmdParams.userClip1.y = (state.userClipY1 << doubleV) | doubleV;
        cmdParams.sysClip.h = state.sysClipH;
        cmdParams.sysClip.v = (state.sysClipV << doubleV) | doubleV;

        cmdParams.cmdcolr = data.color;
        cmdParams.cmdpmod = data.mode.u16;
        if (textured) {
            cmdParams.cmdsize = data.size.u16;
            cmdParams.cmdsrca = data.charAddr >> 3u;
        }

        return cmdIndex;
    }

    bool VDP1AddSpan(CoordS32 coord0, CoordS32 coord1, VDP1SpanData &data, bool textured, bool antialias) {
        // Discard if completely out of bounds
        if (coord0.x() < 0 && coord1.x() < 0) {
            return false;
        }
        if (coord0.y() < 0 && coord1.y() < 0) {
            return false;
        }
        const sint32 sysClipH = vdpState.state1.sysClipH;
        if (coord0.x() > sysClipH && coord1.x() > sysClipH) {
            return false;
        }
        const sint32 doubleV = vdp1.doubleV ? 1 : 0;
        const sint32 sysClipV = (vdpState.state1.sysClipV << doubleV) | doubleV;
        if (coord0.y() > sysClipV && coord1.y() > sysClipV) {
            return false;
        }

        // Mark transparent mesh drawn if that's the case
        if (data.mode.meshEnable && enhancements.transparentMeshes) {
            vdp1.transparentMeshDrawn = true;
        }

        // Determine span length
        LineStepper line{coord0, coord1};
        const uint32 skip = line.SystemClip(sysClipH, sysClipV);
        const uint32 length = line.Length();

        if (length == 0) {
            // Entire line was clipped
            return false;
        }

        const bool isOIT = IsVDP1PolyDrawShaderOIT(vdp1.currPolyDrawShaderIndex);
        const uint32 fragLimit = isOIT ? kMaxVDP1OITFragmentsPerDispatch : kMaxVDP1FragmentsPerDispatch;

        // Submit spans now if the total fragment count would exceed the limit
        FrameContext &frameCtx = frames.GetCurrentFrame();
        if (frameCtx.cpuSpanPrefixSums[frameCtx.cpuSpanCount] + length >= fragLimit) {
            VDP1SubmitSpans();

            // Readd command
            frameCtx.cpuCmdParams[0] = frameCtx.cpuCmdParams[data.cmdIndex];
            frameCtx.cpuCmdCount = 1;
            data.cmdIndex = 0;
        }

        // Append span to list
        VDP1SpanParams &spanParams = frameCtx.cpuSpanParams[frameCtx.cpuSpanCount];

        const auto [x0, y0] = coord0;
        const auto [x1, y1] = coord1;

        spanParams.coord0 = {x0, y0};
        spanParams.coord1 = {x1, y1};
        spanParams.cmdIndex = data.cmdIndex;
        spanParams.skip = skip;
        spanParams.attrs.antialias = antialias;

        if (data.mode.gouraudEnable) {
            spanParams.gouraud0.r = data.gouraud0.r;
            spanParams.gouraud0.g = data.gouraud0.g;
            spanParams.gouraud0.b = data.gouraud0.b;
            spanParams.gouraud1.r = data.gouraud1.r;
            spanParams.gouraud1.g = data.gouraud1.g;
            spanParams.gouraud1.b = data.gouraud1.b;
        }

        spanParams.attrs.textured = textured;
        if (textured) {
            spanParams.attrs.texV = data.texV;
            spanParams.attrs.flipH = data.flipH;
            spanParams.attrs.endCodeIndex = data.endCodeIndex;
        }

        // Update prefix sum
        HLSLuint &nextSum = frameCtx.cpuSpanPrefixSums[frameCtx.cpuSpanCount + 1];
        const HLSLuint currSum = frameCtx.cpuSpanPrefixSums[frameCtx.cpuSpanCount];
        nextSum = currSum + length;

        // If list is full, flush it
        ++frameCtx.cpuSpanCount;
        if (frameCtx.cpuSpanCount >= frameCtx.cpuSpanParams.size()) {
            VDP1SubmitSpans();

            // Readd command
            frameCtx.cpuCmdParams[0] = frameCtx.cpuCmdParams[data.cmdIndex];
            frameCtx.cpuCmdCount = 1;
            data.cmdIndex = 0;
        }

        // Indicate that the span was drawn
        return true;
    }

    void VDP1PlotTexturedQuad(VDP1SpanData &data, uint32 cmdAddress, VDP1Command::Control control, CoordS32 coordA,
                              CoordS32 coordB, CoordS32 coordC, CoordS32 coordD) {
        QuadStepper quad{coordA, coordB, coordC, coordD};

        if (data.mode.gouraudEnable) {
            const uint32 gouraudTable = static_cast<uint32>(vdpState.mem1.ReadVRAM<uint16>(cmdAddress + 0x1C)) << 3u;
            Color555 gouraudA;
            Color555 gouraudB;
            Color555 gouraudC;
            Color555 gouraudD;
            gouraudA.u16 = vdpState.mem1.ReadVRAM<uint16>(gouraudTable + 0u);
            gouraudB.u16 = vdpState.mem1.ReadVRAM<uint16>(gouraudTable + 2u);
            gouraudC.u16 = vdpState.mem1.ReadVRAM<uint16>(gouraudTable + 4u);
            gouraudD.u16 = vdpState.mem1.ReadVRAM<uint16>(gouraudTable + 6u);
            quad.SetupGouraud(gouraudA, gouraudB, gouraudC, gouraudD);
        }

        // A width of zero results in the first fetched texel being used for the entire texture.
        // We simulate this by reducing the texture height to one.
        const uint32 charSizeH = data.size.H * 8;
        const uint32 charSizeV = data.size.V;
        const bool flipV = control.flipV;
        TextureStepper texVStepper{};
        quad.SetupTexture(texVStepper, charSizeH == 0 ? 1 : charSizeV, flipV);

        data.texV = charSizeV; // out of range value to ensure first iteration fetches end codes

        // Optimization for the case where the quad goes outside the system clipping area.
        // Skip rendering the rest of the quad when a line is clipped after plotting at least one line.
        // The first few lines of the quad could also be clipped; that is accounted for by requiring at least one
        // plotted line. The point is to skip the calculations once the quad iterator reaches a point where no more
        // lines can be plotted because they all sit outside the system clip area.
        //
        // This also handles a degenerate case with a bowtie quad sitting outside the corner of the screen with two
        // points poking into the screen area in a configuration similar to this:
        //
        //                       D
        //                        B
        //   +-----------------+
        //   |            A    |
        //   |               C |
        //   |                 |
        //   |                 |
        //   |                 |
        //   +-----------------+
        //
        // In this case, the line gets fully clipped partway through the quad, but comes back into view at the end, so
        // we need to check for two sequences of plotted lines rather than one.
        bool linePlotted = false;
        int plottedSegmentsCount = 0;
        const int plottedSegmentsMax = quad.IsDegenerate() ? 2 : 1;

        // Mark VRAM as in use for this texture
        uint32 texSize = charSizeH * charSizeV;
        switch (data.mode.colorMode) {
        case 0: [[fallthrough]];       // 4 bpp, 16 colors, bank mode
        case 1: texSize >>= 1u; break; // 4 bpp, 16 colors, lookup table mode
        case 2: [[fallthrough]];       // 8 bpp, 64 colors, bank mode
        case 3: [[fallthrough]];       // 8 bpp, 128 colors, bank mode
        case 4: break;                 // 8 bpp, 256 colors, bank mode
        case 5: texSize <<= 1u; break; // 16 bpp, 32768 colors, RGB mode
        }
        devlog::trace<grp::vk_vdp1>("Tracking VRAM usage for texture: {:05X}..{:05X}", data.charAddr,
                                      data.charAddr + texSize - 1);
        vdp1.vramTexUsageTracker.MarkRange(data.charAddr, texSize);

        // TODO: cache this
        auto findEndCodeIndex = [&](uint32 v) -> uint32 {
            if (data.mode.endCodeDisable) {
                return charSizeH;
            }

            int endCodeCount = 0;

            for (uint32 i = 0; i < charSizeH; ++i) {
                const uint32 u = control.flipH ? charSizeH - 1 - i : i;

                const uint32 charIndex = u + v * charSizeH;

                auto processEndCode = [&](bool endCode) -> bool {
                    if (endCode && !data.mode.endCodeDisable) {
                        ++endCodeCount;
                    }
                    return endCodeCount >= 2;
                };

                // Read next texel
                uint32 color;
                switch (data.mode.colorMode) {
                case 0: // 4 bpp, 16 colors, bank mode
                    color = vdpState.mem1.ReadVRAM<uint8>(data.charAddr + (charIndex >> 1));
                    color = (color >> ((~u & 1) * 4)) & 0xF;
                    if (processEndCode(color == 0xF)) {
                        return u;
                    }
                    break;
                case 1: // 4 bpp, 16 colors, lookup table mode
                    color = vdpState.mem1.ReadVRAM<uint8>(data.charAddr + (charIndex >> 1));
                    color = (color >> ((~u & 1) * 4)) & 0xF;
                    if (processEndCode(color == 0xF)) {
                        return u;
                    }
                    break;
                case 2: // 8 bpp, 64 colors, bank mode
                    color = vdpState.mem1.ReadVRAM<uint8>(data.charAddr + charIndex);
                    if (processEndCode(color == 0xFF)) {
                        return u;
                    }
                    break;
                case 3: // 8 bpp, 128 colors, bank mode
                    color = vdpState.mem1.ReadVRAM<uint8>(data.charAddr + charIndex);
                    if (processEndCode(color == 0xFF)) {
                        return u;
                    }
                    break;
                case 4: // 8 bpp, 256 colors, bank mode
                    color = vdpState.mem1.ReadVRAM<uint8>(data.charAddr + charIndex);
                    if (processEndCode(color == 0xFF)) {
                        return u;
                    }
                    break;
                case 5: // 16 bpp, 32768 colors, RGB mode
                    color = vdpState.mem1.ReadVRAM<uint16>(data.charAddr + charIndex * sizeof(uint16));
                    if (processEndCode(color == 0x7FFF)) {
                        return u;
                    }
                    break;
                }
            };
            return charSizeH;
        };

        // Interpolate linearly over edges A-D and B-C
        for (; quad.CanStep(); quad.Step()) {
            // Plot lines between the interpolated points
            const CoordS32 coordL = quad.LeftEdge().Coord();
            const CoordS32 coordR = quad.RightEdge().Coord();

            while (texVStepper.ShouldStepTexel()) {
                texVStepper.StepTexel();
            }
            texVStepper.StepPixel();

            const uint32 newTexV = texVStepper.Value();
            if (newTexV != data.texV) {
                data.texV = newTexV;
                data.endCodeIndex = findEndCodeIndex(newTexV);
            }

            if (data.mode.gouraudEnable) {
                data.gouraud0 = quad.LeftEdge().GouraudValue();
                data.gouraud1 = quad.RightEdge().GouraudValue();
            }

            if (VDP1AddSpan(coordL, coordR, data, true, true)) {
                if (!linePlotted) {
                    linePlotted = true;
                    ++plottedSegmentsCount;
                }
            } else if (plottedSegmentsCount >= plottedSegmentsMax) {
                // No more lines can be drawn past this point
                break;
            } else {
                linePlotted = false;
            }
        }
    }

    void VDP1Cmd_DrawNormalSprite(uint32 cmdAddress, VDP1Command::Control control) {
        if (!vdpState.state2.layerEnabled[0]) {
            return;
        }
        const VDP1State &state = vdpState.state1;

        const VDP1Command::DrawMode mode{.u16 = vdpState.mem1.ReadVRAM<uint16>(cmdAddress + 0x04)};
        const uint16 color = vdpState.mem1.ReadVRAM<uint16>(cmdAddress + 0x06);
        const uint32 charAddr = vdpState.mem1.ReadVRAM<uint16>(cmdAddress + 0x08) << 3u;
        const VDP1Command::Size size{.u16 = vdpState.mem1.ReadVRAM<uint16>(cmdAddress + 0x0A)};
        const sint32 xa = bit::sign_extend<13>(vdpState.mem1.ReadVRAM<uint16>(cmdAddress + 0x0C)) + state.localCoordX;
        const sint32 ya = bit::sign_extend<13>(vdpState.mem1.ReadVRAM<uint16>(cmdAddress + 0x0E)) + state.localCoordY;
        const uint32 charSizeH = size.H * 8;
        const uint32 charSizeV = size.V;

        const sint32 xb = xa + std::max(charSizeH, 1u) - 1u; // right X
        const sint32 yb = ya + std::max(charSizeV, 1u) - 1u; // bottom Y

        const sint32 doubleV = vdp1.doubleV ? 1 : 0;
        const sint32 yAdd = enhancements.deinterlace ? doubleV : 0;

        const CoordS32 coordA{xa, ya << doubleV};
        const CoordS32 coordB{xb, ya << doubleV};
        const CoordS32 coordC{xb, (yb << doubleV) + yAdd};
        const CoordS32 coordD{xa, (yb << doubleV) + yAdd};

        const VDP1CommandData cmdData{
            .mode = mode,
            .color = color,
            .charAddr = charAddr,
            .size = size,
        };
        const uint16 cmdIndex = VDP1AddCommand(cmdData, true);

        VDP1SpanData spanData{
            .cmdIndex = cmdIndex,
            .mode = mode,
            .charAddr = charAddr,
            .size = size,
            .flipH = control.flipH != 0,
        };

        VDP1PlotTexturedQuad(spanData, cmdAddress, control, coordA, coordB, coordC, coordD);
    }

    void VDP1Cmd_DrawScaledSprite(uint32 cmdAddress, VDP1Command::Control control) {
        if (!vdpState.state2.layerEnabled[0]) {
            return;
        }

        const VDP1State &state = vdpState.state1;

        const VDP1Command::DrawMode mode{.u16 = vdpState.mem1.ReadVRAM<uint16>(cmdAddress + 0x04)};
        const uint16 color = vdpState.mem1.ReadVRAM<uint16>(cmdAddress + 0x06);
        const uint32 charAddr = vdpState.mem1.ReadVRAM<uint16>(cmdAddress + 0x08) << 3u;
        const VDP1Command::Size size{.u16 = vdpState.mem1.ReadVRAM<uint16>(cmdAddress + 0x0A)};
        const sint32 xa = bit::sign_extend<13>(vdpState.mem1.ReadVRAM<uint16>(cmdAddress + 0x0C));
        const sint32 ya = bit::sign_extend<13>(vdpState.mem1.ReadVRAM<uint16>(cmdAddress + 0x0E));

        // Calculated quad coordinates
        sint32 qxa = xa;
        sint32 qya = ya;
        sint32 qxb = xa;
        sint32 qyb = ya;
        sint32 qxc = xa;
        sint32 qyc = ya;
        sint32 qxd = xa;
        sint32 qyd = ya;

        const uint8 zoomPointH = bit::extract<0, 1>(control.zoomPoint);
        const uint8 zoomPointV = bit::extract<2, 3>(control.zoomPoint);

        if (zoomPointH == 0) {
            const sint32 xc = bit::sign_extend<13>(vdpState.mem1.ReadVRAM<uint16>(cmdAddress + 0x14));

            qxb = xc;
            qxc = xc;
        } else {
            const sint32 xb = bit::sign_extend<13>(vdpState.mem1.ReadVRAM<uint16>(cmdAddress + 0x10));

            switch (zoomPointH) {
            case 1:
                qxb += xb;
                qxc += xb;
                break;
            case 2:
                qxa -= xb >> 1;
                qxb += (xb + 1) >> 1;
                qxc += (xb + 1) >> 1;
                qxd -= xb >> 1;
                break;
            case 3:
                qxa -= xb;
                qxd -= xb;
                break;
            }
        }

        if (zoomPointV == 0) {
            const sint32 yc = bit::sign_extend<13>(vdpState.mem1.ReadVRAM<uint16>(cmdAddress + 0x16));

            qyc = yc;
            qyd = yc;
        } else {
            const sint32 yb = bit::sign_extend<13>(vdpState.mem1.ReadVRAM<uint16>(cmdAddress + 0x12));

            switch (zoomPointV) {
            case 1:
                qyc += yb;
                qyd += yb;
                break;
            case 2:
                qya -= yb >> 1;
                qyb -= yb >> 1;
                qyc += (yb + 1) >> 1;
                qyd += (yb + 1) >> 1;
                break;
            case 3:
                qya -= yb;
                qyb -= yb;
                break;
            }
        }

        qxa += state.localCoordX;
        qya += state.localCoordY;
        qxb += state.localCoordX;
        qyb += state.localCoordY;
        qxc += state.localCoordX;
        qyc += state.localCoordY;
        qxd += state.localCoordX;
        qyd += state.localCoordY;

        const sint32 doubleV = vdp1.doubleV ? 1 : 0;
        const sint32 yAdd = enhancements.deinterlace ? doubleV : 0;

        const CoordS32 coordA{qxa, qya << doubleV};
        const CoordS32 coordB{qxb, qyb << doubleV};
        const CoordS32 coordC{qxc, (qyc << doubleV) + yAdd};
        const CoordS32 coordD{qxd, (qyd << doubleV) + yAdd};

        const VDP1CommandData cmdData{
            .mode = mode,
            .color = color,
            .charAddr = charAddr,
            .size = size,
        };
        const uint16 cmdIndex = VDP1AddCommand(cmdData, true);

        VDP1SpanData spanData{
            .cmdIndex = cmdIndex,
            .mode = mode,
            .charAddr = charAddr,
            .size = size,
            .flipH = control.flipH != 0,
        };

        VDP1PlotTexturedQuad(spanData, cmdAddress, control, coordA, coordB, coordC, coordD);
    }

    void VDP1Cmd_DrawDistortedSprite(uint32 cmdAddress, VDP1Command::Control control) {
        if (!vdpState.state2.layerEnabled[0]) {
            return;
        }

        const VDP1State &state = vdpState.state1;

        const VDP1Command::DrawMode mode{.u16 = vdpState.mem1.ReadVRAM<uint16>(cmdAddress + 0x04)};
        const uint16 color = vdpState.mem1.ReadVRAM<uint16>(cmdAddress + 0x06);
        const uint32 charAddr = vdpState.mem1.ReadVRAM<uint16>(cmdAddress + 0x08) << 3u;
        const VDP1Command::Size size{.u16 = vdpState.mem1.ReadVRAM<uint16>(cmdAddress + 0x0A)};
        const sint32 xa = bit::sign_extend<13>(vdpState.mem1.ReadVRAM<uint16>(cmdAddress + 0x0C)) + state.localCoordX;
        const sint32 ya = bit::sign_extend<13>(vdpState.mem1.ReadVRAM<uint16>(cmdAddress + 0x0E)) + state.localCoordY;
        const sint32 xb = bit::sign_extend<13>(vdpState.mem1.ReadVRAM<uint16>(cmdAddress + 0x10)) + state.localCoordX;
        const sint32 yb = bit::sign_extend<13>(vdpState.mem1.ReadVRAM<uint16>(cmdAddress + 0x12)) + state.localCoordY;
        const sint32 xc = bit::sign_extend<13>(vdpState.mem1.ReadVRAM<uint16>(cmdAddress + 0x14)) + state.localCoordX;
        const sint32 yc = bit::sign_extend<13>(vdpState.mem1.ReadVRAM<uint16>(cmdAddress + 0x16)) + state.localCoordY;
        const sint32 xd = bit::sign_extend<13>(vdpState.mem1.ReadVRAM<uint16>(cmdAddress + 0x18)) + state.localCoordX;
        const sint32 yd = bit::sign_extend<13>(vdpState.mem1.ReadVRAM<uint16>(cmdAddress + 0x1A)) + state.localCoordY;

        const bool isRegularRect = (xa == xd) && (xb == xc) && (ya == yb) && (yc == yd);

        const sint32 doubleV = vdp1.doubleV ? 1 : 0;
        const sint32 yAddAB = enhancements.deinterlace && isRegularRect && (ya >= yc) ? doubleV : 0;
        const sint32 yAddCD = enhancements.deinterlace && isRegularRect && (ya < yc) ? doubleV : 0;

        const CoordS32 coordA{xa, (ya << doubleV) + yAddAB};
        const CoordS32 coordB{xb, (yb << doubleV) + yAddAB};
        const CoordS32 coordC{xc, (yc << doubleV) + yAddCD};
        const CoordS32 coordD{xd, (yd << doubleV) + yAddCD};

        const VDP1CommandData cmdData{
            .mode = mode,
            .color = color,
            .charAddr = charAddr,
            .size = size,
        };
        const uint16 cmdIndex = VDP1AddCommand(cmdData, true);

        VDP1SpanData spanData{
            .cmdIndex = cmdIndex,
            .mode = mode,
            .charAddr = charAddr,
            .size = size,
            .flipH = control.flipH != 0,
        };

        VDP1PlotTexturedQuad(spanData, cmdAddress, control, coordA, coordB, coordC, coordD);
    }

    void VDP1Cmd_DrawPolygon(uint32 cmdAddress) {
        if (!vdpState.state2.layerEnabled[0]) {
            return;
        }

        const VDP1State &state = vdpState.state1;
        const VDP1Command::DrawMode mode{.u16 = vdpState.mem1.ReadVRAM<uint16>(cmdAddress + 0x04)};

        const uint16 color = vdpState.mem1.ReadVRAM<uint16>(cmdAddress + 0x06);
        const sint32 xa = bit::sign_extend<13>(vdpState.mem1.ReadVRAM<uint16>(cmdAddress + 0x0C)) + state.localCoordX;
        const sint32 ya = bit::sign_extend<13>(vdpState.mem1.ReadVRAM<uint16>(cmdAddress + 0x0E)) + state.localCoordY;
        const sint32 xb = bit::sign_extend<13>(vdpState.mem1.ReadVRAM<uint16>(cmdAddress + 0x10)) + state.localCoordX;
        const sint32 yb = bit::sign_extend<13>(vdpState.mem1.ReadVRAM<uint16>(cmdAddress + 0x12)) + state.localCoordY;
        const sint32 xc = bit::sign_extend<13>(vdpState.mem1.ReadVRAM<uint16>(cmdAddress + 0x14)) + state.localCoordX;
        const sint32 yc = bit::sign_extend<13>(vdpState.mem1.ReadVRAM<uint16>(cmdAddress + 0x16)) + state.localCoordY;
        const sint32 xd = bit::sign_extend<13>(vdpState.mem1.ReadVRAM<uint16>(cmdAddress + 0x18)) + state.localCoordX;
        const sint32 yd = bit::sign_extend<13>(vdpState.mem1.ReadVRAM<uint16>(cmdAddress + 0x1A)) + state.localCoordY;
        const uint32 gouraudTable = static_cast<uint32>(vdpState.mem1.ReadVRAM<uint16>(cmdAddress + 0x1C)) << 3u;

        const bool isRegularRect = (xa == xd) && (xb == xc) && (ya == yb) && (yc == yd);

        const sint32 doubleV = vdp1.doubleV ? 1 : 0;
        const sint32 yAddAB = enhancements.deinterlace && isRegularRect && (ya >= yc) ? doubleV : 0;
        const sint32 yAddCD = enhancements.deinterlace && isRegularRect && (ya < yc) ? doubleV : 0;

        const CoordS32 coordA{xa, (ya << doubleV) + yAddAB};
        const CoordS32 coordB{xb, (yb << doubleV) + yAddAB};
        const CoordS32 coordC{xc, (yc << doubleV) + yAddCD};
        const CoordS32 coordD{xd, (yd << doubleV) + yAddCD};

        Color555 gouraudA;
        Color555 gouraudB;
        Color555 gouraudC;
        Color555 gouraudD;
        if (mode.gouraudEnable) {
            gouraudA.u16 = vdpState.mem1.ReadVRAM<uint16>(gouraudTable + 0u);
            gouraudB.u16 = vdpState.mem1.ReadVRAM<uint16>(gouraudTable + 2u);
            gouraudC.u16 = vdpState.mem1.ReadVRAM<uint16>(gouraudTable + 4u);
            gouraudD.u16 = vdpState.mem1.ReadVRAM<uint16>(gouraudTable + 6u);
        }

        const VDP1CommandData cmdData{
            .mode = mode,
            .color = color,
        };
        const uint16 cmdIndex = VDP1AddCommand(cmdData, false);

        VDP1SpanData spanData{
            .cmdIndex = cmdIndex,
            .mode = mode,
        };

        QuadStepper quad{coordA, coordB, coordC, coordD};

        if (mode.gouraudEnable) {
            quad.SetupGouraud(gouraudA, gouraudB, gouraudC, gouraudD);
        }

        // Optimization for the case where the quad goes outside the system clipping area.
        // Skip rendering the rest of the quad when a line is clipped after plotting at least one line.
        // The first few lines of the quad could also be clipped; that is accounted for by requiring at least one
        // plotted line. The point is to skip the calculations once the quad iterator reaches a point where no more
        // lines can be plotted because they all sit outside the system clip area.
        //
        // This also handles a degenerate case with a bowtie quad sitting outside the corner of the screen with two
        // points poking into the screen area in a configuration similar to this:
        //
        //                       D
        //                        B
        //   +-----------------+
        //   |            A    |
        //   |               C |
        //   |                 |
        //   |                 |
        //   |                 |
        //   +-----------------+
        //
        // In this case, the line gets fully clipped partway through the quad, but comes back into view at the end, so
        // we need to check for two sequences of plotted lines rather than one.
        bool linePlotted = false;
        int plottedSegmentsCount = 0;
        const int plottedSegmentsMax = quad.IsDegenerate() ? 2 : 1;

        // Interpolate linearly over edges A-D and B-C
        for (; quad.CanStep(); quad.Step()) {
            // Plot lines between the interpolated points
            const CoordS32 coordL = quad.LeftEdge().Coord();
            const CoordS32 coordR = quad.RightEdge().Coord();

            if (mode.gouraudEnable) {
                spanData.gouraud0 = quad.LeftEdge().GouraudValue();
                spanData.gouraud1 = quad.RightEdge().GouraudValue();
            }

            if (VDP1AddSpan(coordL, coordR, spanData, false, true)) {
                if (!linePlotted) {
                    linePlotted = true;
                    ++plottedSegmentsCount;
                }
            } else if (plottedSegmentsCount >= plottedSegmentsMax) {
                // No more lines can be drawn past this point
                break;
            } else {
                linePlotted = false;
            }
        }
    }

    void VDP1Cmd_DrawPolylines(uint32 cmdAddress) {
        if (!vdpState.state2.layerEnabled[0]) {
            return;
        }

        const VDP1State &state = vdpState.state1;
        const VDP1Command::DrawMode mode{.u16 = vdpState.mem1.ReadVRAM<uint16>(cmdAddress + 0x04)};

        const uint16 color = vdpState.mem1.ReadVRAM<uint16>(cmdAddress + 0x06);
        const sint32 xa = bit::sign_extend<13>(vdpState.mem1.ReadVRAM<uint16>(cmdAddress + 0x0C)) + state.localCoordX;
        const sint32 ya = bit::sign_extend<13>(vdpState.mem1.ReadVRAM<uint16>(cmdAddress + 0x0E)) + state.localCoordY;
        const sint32 xb = bit::sign_extend<13>(vdpState.mem1.ReadVRAM<uint16>(cmdAddress + 0x10)) + state.localCoordX;
        const sint32 yb = bit::sign_extend<13>(vdpState.mem1.ReadVRAM<uint16>(cmdAddress + 0x12)) + state.localCoordY;
        const sint32 xc = bit::sign_extend<13>(vdpState.mem1.ReadVRAM<uint16>(cmdAddress + 0x14)) + state.localCoordX;
        const sint32 yc = bit::sign_extend<13>(vdpState.mem1.ReadVRAM<uint16>(cmdAddress + 0x16)) + state.localCoordY;
        const sint32 xd = bit::sign_extend<13>(vdpState.mem1.ReadVRAM<uint16>(cmdAddress + 0x18)) + state.localCoordX;
        const sint32 yd = bit::sign_extend<13>(vdpState.mem1.ReadVRAM<uint16>(cmdAddress + 0x1A)) + state.localCoordY;
        const uint32 gouraudTable = static_cast<uint32>(vdpState.mem1.ReadVRAM<uint16>(cmdAddress + 0x1C)) << 3u;

        const bool isRegularRect = (xa == xd) && (xb == xc) && (ya == yb) && (yc == yd);

        const sint32 doubleV = vdp1.doubleV ? 1 : 0;
        const sint32 yAddAB = enhancements.deinterlace && isRegularRect && (ya >= yc) ? doubleV : 0;
        const sint32 yAddCD = enhancements.deinterlace && isRegularRect && (ya < yc) ? doubleV : 0;

        const CoordS32 coordA{xa, (ya << doubleV) + yAddAB};
        const CoordS32 coordB{xb, (yb << doubleV) + yAddAB};
        const CoordS32 coordC{xc, (yc << doubleV) + yAddCD};
        const CoordS32 coordD{xd, (yd << doubleV) + yAddCD};

        Color555 gouraudA;
        Color555 gouraudB;
        Color555 gouraudC;
        Color555 gouraudD;
        if (mode.gouraudEnable) {
            gouraudA.u16 = vdpState.mem1.ReadVRAM<uint16>(gouraudTable + 0u);
            gouraudB.u16 = vdpState.mem1.ReadVRAM<uint16>(gouraudTable + 2u);
            gouraudC.u16 = vdpState.mem1.ReadVRAM<uint16>(gouraudTable + 4u);
            gouraudD.u16 = vdpState.mem1.ReadVRAM<uint16>(gouraudTable + 6u);
        }

        const VDP1CommandData cmdData{
            .mode = mode,
            .color = color,
        };
        const uint16 cmdIndex = VDP1AddCommand(cmdData, false);

        VDP1SpanData spanData{
            .cmdIndex = cmdIndex,
            .mode = mode,
        };

        if (mode.gouraudEnable) {
            spanData.gouraud0 = gouraudA;
            spanData.gouraud1 = gouraudB;
        }
        VDP1AddSpan(coordA, coordB, spanData, false, false);
        if (mode.gouraudEnable) {
            spanData.gouraud0 = gouraudB;
            spanData.gouraud1 = gouraudC;
        }
        VDP1AddSpan(coordB, coordC, spanData, false, false);
        if (mode.gouraudEnable) {
            spanData.gouraud0 = gouraudC;
            spanData.gouraud1 = gouraudD;
        }
        VDP1AddSpan(coordC, coordD, spanData, false, false);
        if (mode.gouraudEnable) {
            spanData.gouraud0 = gouraudD;
            spanData.gouraud1 = gouraudA;
        }
        VDP1AddSpan(coordD, coordA, spanData, false, false);
    }

    void VDP1Cmd_DrawLine(uint32 cmdAddress) {
        if (!vdpState.state2.layerEnabled[0]) {
            return;
        }

        const VDP1State &state = vdpState.state1;
        const VDP1Command::DrawMode mode{.u16 = vdpState.mem1.ReadVRAM<uint16>(cmdAddress + 0x04)};

        const uint16 color = vdpState.mem1.ReadVRAM<uint16>(cmdAddress + 0x06);
        const sint32 xa = bit::sign_extend<13>(vdpState.mem1.ReadVRAM<uint16>(cmdAddress + 0x0C)) + state.localCoordX;
        const sint32 ya = bit::sign_extend<13>(vdpState.mem1.ReadVRAM<uint16>(cmdAddress + 0x0E)) + state.localCoordY;
        const sint32 xb = bit::sign_extend<13>(vdpState.mem1.ReadVRAM<uint16>(cmdAddress + 0x10)) + state.localCoordX;
        const sint32 yb = bit::sign_extend<13>(vdpState.mem1.ReadVRAM<uint16>(cmdAddress + 0x12)) + state.localCoordY;

        const CoordS32 coordA{xa, ya};
        const CoordS32 coordB{xb, yb};

        const VDP1CommandData cmdData{
            .mode = mode,
            .color = color,
        };
        const uint16 cmdIndex = VDP1AddCommand(cmdData, false);

        VDP1SpanData spanData{
            .cmdIndex = cmdIndex,
            .mode = mode,
        };

        if (mode.gouraudEnable) {
            const uint32 gouraudTable = static_cast<uint32>(vdpState.mem1.ReadVRAM<uint16>(cmdAddress + 0x1C)) << 3u;
            spanData.gouraud0.u16 = vdpState.mem1.ReadVRAM<uint16>(gouraudTable + 0u);
            spanData.gouraud1.u16 = vdpState.mem1.ReadVRAM<uint16>(gouraudTable + 2u);
        }

        VDP1AddSpan(coordA, coordB, spanData, false, false);
    }

    void VDP1Cmd_SetUserClipping(uint32 cmdAddress) {
        VDP1State &state = vdpState.state1;
        const sint32 doubleV = vdp1.doubleV ? 1 : 0;
        state.userClipX0 = bit::extract<0, 9>(vdpState.mem1.ReadVRAM<uint16>(cmdAddress + 0x0C));
        state.userClipX1 = bit::extract<0, 9>(vdpState.mem1.ReadVRAM<uint16>(cmdAddress + 0x14));
        state.userClipY0 = bit::extract<0, 8>(vdpState.mem1.ReadVRAM<uint16>(cmdAddress + 0x0E));
        state.userClipY1 = bit::extract<0, 8>(vdpState.mem1.ReadVRAM<uint16>(cmdAddress + 0x16));
    }

    void VDP1Cmd_SetSystemClipping(uint32 cmdAddress) {
        VDP1State &state = vdpState.state1;
        const sint32 doubleV = vdp1.doubleV ? 1 : 0;
        state.sysClipH = bit::extract<0, 9>(vdpState.mem1.ReadVRAM<uint16>(cmdAddress + 0x14));
        state.sysClipV = bit::extract<0, 8>(vdpState.mem1.ReadVRAM<uint16>(cmdAddress + 0x16));
    }

    void VDP1Cmd_SetLocalCoordinates(uint32 cmdAddress) {
        VDP1State &state = vdpState.state1;
        state.localCoordX = bit::sign_extend<13>(vdpState.mem1.ReadVRAM<uint16>(cmdAddress + 0x0C));
        state.localCoordY = bit::sign_extend<13>(vdpState.mem1.ReadVRAM<uint16>(cmdAddress + 0x0E));
    }

    // -----------------------------------------------------------------------------------------------------------------
    // VDP2 rendering

    bool resChangedToInterlaced = false;
    uint32 HRes = kDefaultResH;
    uint32 VRes = kDefaultResV;
    bool exclusiveMonitor = false;

    void VDP2CacheCRAMColor(uint32 address) {
        CRAMColorCache &colorCache = vdp2.cpuCRAMColorCache;
        switch (vdpState.regs2.vramControl.colorRAMMode) {
        case 0: { // RGB 5:5:5, half CRAM
            const auto value = vdpState.mem2.ReadCRAM<uint16>(address & ~1u);
            const Color555 color5{.u16 = value};
            const Color888 color8 = ConvertRGB555to888(color5);
            ColorR8G8B8A8 &color = colorCache[address >> 1u];
            color.r = color8.r;
            color.g = color8.g;
            color.b = color8.b;
            color.a = color8.msb;
            break;
        }
        case 1: { // RGB 5:5:5, full CRAM
            const auto value = vdpState.mem2.ReadCRAM<uint16>(address & ~1u);
            const Color555 color5{.u16 = value};
            const Color888 color8 = ConvertRGB555to888(color5);
            ColorR8G8B8A8 &color = colorCache[address >> 1u];
            color.r = color8.r;
            color.g = color8.g;
            color.b = color8.b;
            color.a = color8.msb;
            break;
        }
        case 2: [[fallthrough]]; // RGB 8:8:8, full CRAM
        case 3: [[fallthrough]]; // RGB 8:8:8, full CRAM
        default: {
            address = vdpState.mem2.UnmapCRAMAddress<uint8>(address);
            const auto value = vdpState.mem2.ReadCRAM<uint32>(address & ~3u);
            const Color888 color8{.u32 = value};
            ColorR8G8B8A8 &color = colorCache[address >> 2u];
            color.r = color8.r;
            color.g = color8.g;
            color.b = color8.b;
            color.a = color8.msb;
            break;
        }
        }
    }

    void VDP2CacheAllCRAMColors() {
        CRAMColorCache &colorCache = vdp2.cpuCRAMColorCache;
        switch (vdpState.regs2.vramControl.colorRAMMode) {
        case 0: // RGB 5:5:5, half CRAM
            for (uint32 i = 0; i < 1024; ++i) {
                const auto value = vdpState.mem2.ReadCRAM<uint16>(i * sizeof(uint16));
                const Color555 color5{.u16 = value};
                const Color888 color8 = ConvertRGB555to888(color5);
                colorCache[i].r = color8.r;
                colorCache[i].g = color8.g;
                colorCache[i].b = color8.b;
                colorCache[i].a = color8.msb;
            }
            break;
        case 1: // RGB 5:5:5, full CRAM
            for (uint32 i = 0; i < 2048; ++i) {
                const auto value = vdpState.mem2.ReadCRAM<uint16>(i * sizeof(uint16));
                const Color555 color5{.u16 = value};
                const Color888 color8 = ConvertRGB555to888(color5);
                colorCache[i].r = color8.r;
                colorCache[i].g = color8.g;
                colorCache[i].b = color8.b;
                colorCache[i].a = color8.msb;
            }
            break;
        case 2: [[fallthrough]]; // RGB 8:8:8, full CRAM
        case 3: [[fallthrough]]; // RGB 8:8:8, full CRAM
        default:
            for (uint32 i = 0; i < 1024; ++i) {
                const auto value = vdpState.mem2.ReadCRAM<uint32>(i * sizeof(uint32));
                const Color888 color8{.u32 = value};
                colorCache[i].r = color8.r;
                colorCache[i].g = color8.g;
                colorCache[i].b = color8.b;
                colorCache[i].a = color8.msb;
            }
            break;
        }
    }

    void VDP2WriteVRAM(uint32 address) {
        vdp2.vramDirty.Set(address >> VDP2Resources::kVRAMDirtyBitmapChunkSizeShift);
    }

    void VDP2WriteCRAM(uint32 address) {
        ++vdp2.cramGeneration;
        VDP2CacheCRAMColor(address);
    }

    void VDP2WriteReg(uint32 address, uint16 value) {
        struct DirtyFlags {
            bool render = false;
            bool compose = false;
            bool enabledLayers = false;
            bool cram = false;
        };
        static constexpr auto kDirtyFlags = [] {
            std::array<DirtyFlags, 0x11E / sizeof(uint16) + 1> arr{};

            for (uint32 addr : {
                     0x000 /*TVMD*/,   0x002 /*EXTEN*/,  0x006 /*VRSIZE*/, 0x00E /*RAMCTL*/, 0x010 /*CYCA0L*/,
                     0x012 /*CYCA0U*/, 0x014 /*CYCA1L*/, 0x016 /*CYCA1U*/, 0x018 /*CYCB0L*/, 0x01A /*CYCB0U*/,
                     0x01C /*CYCB1L*/, 0x01E /*CYCB1U*/, 0x020 /*BGON*/,   0x022 /*MZCTL*/,  0x024 /*SFSEL*/,
                     0x026 /*SFCODE*/, 0x028 /*CHCTLA*/, 0x02A /*CHCTLB*/, 0x02C /*BMPNA*/,  0x02E /*BMPNB*/,
                     0x030 /*PNCNA*/,  0x032 /*PNCNB*/,  0x034 /*PNCNC*/,  0x036 /*PNCND*/,  0x038 /*PNCR*/,
                     0x03A /*PLSZ*/,   0x03C /*MPOFN*/,  0x03E /*MPOFR*/,  0x040 /*MPABN0*/, 0x042 /*MPCDN0*/,
                     0x044 /*MPABN1*/, 0x046 /*MPCDN1*/, 0x048 /*MPABN2*/, 0x04A /*MPCDN2*/, 0x04C /*MPABN3*/,
                     0x04E /*MPCDN3*/, 0x050 /*MPABRA*/, 0x052 /*MPCDRA*/, 0x054 /*MPEFRA*/, 0x056 /*MPGHRA*/,
                     0x058 /*MPIJRA*/, 0x05A /*MPKLRA*/, 0x05C /*MPMNRA*/, 0x05E /*MPOPRA*/, 0x060 /*MPABRB*/,
                     0x062 /*MPCDRB*/, 0x064 /*MPEFRB*/, 0x066 /*MPGHRB*/, 0x068 /*MPIJRB*/, 0x06A /*MPKLRB*/,
                     0x06C /*MPMNRB*/, 0x06E /*MPOPRB*/, 0x070 /*SCXIN0*/, 0x072 /*SCXDN0*/, 0x074 /*SCYIN0*/,
                     0x076 /*SCYDN0*/, 0x078 /*ZMXIN0*/, 0x07A /*ZMXDN0*/, 0x07C /*ZMYIN0*/, 0x07E /*ZMYDN0*/,
                     0x080 /*SCXIN1*/, 0x082 /*SCXDN1*/, 0x084 /*SCYIN1*/, 0x086 /*SCYDN1*/, 0x088 /*ZMXIN1*/,
                     0x08A /*ZMXDN1*/, 0x08C /*ZMYIN1*/, 0x08E /*ZMYDN1*/, 0x090 /*SCXN2*/,  0x092 /*SCYN2*/,
                     0x094 /*SCXN3*/,  0x096 /*SCYN3*/,  0x098 /*ZMCTL*/,  0x09A /*SCRCTL*/, 0x09C /*VCSTAU*/,
                     0x09E /*VCSTAL*/, 0x0A0 /*LSTA0U*/, 0x0A2 /*LSTA0L*/, 0x0A4 /*LSTA1U*/, 0x0A6 /*LSTA1L*/,
                     0x0A8 /*LCTAU*/,  0x0AA /*LCTAL*/,  0x0AC /*BKTAU*/,  0x0AE /*BKTAL*/,  0x0B0 /*RPMD*/,
                     0x0B2 /*RPRCTL*/, 0x0B4 /*KTCTL*/,  0x0B6 /*KTAOF*/,  0x0B8 /*OVPNRA*/, 0x0BA /*OVPNRB*/,
                     0x0BC /*RPTAU*/,  0x0BE /*RPTAL*/,  0x0C0 /*WPSX0*/,  0x0C2 /*WPSY0*/,  0x0C4 /*WPEX0*/,
                     0x0C6 /*WPEY0*/,  0x0C8 /*WPSX1*/,  0x0CA /*WPSY1*/,  0x0CC /*WPEX1*/,  0x0CE /*WPEY1*/,
                     0x0D0 /*WCTLA*/,  0x0D2 /*WCTLB*/,  0x0D4 /*WCTLC*/,  0x0D6 /*WCTLD*/,  0x0D8 /*LWTA0U*/,
                     0x0DA /*LWTA0L*/, 0x0DC /*LWTA1U*/, 0x0DE /*LWTA1L*/, 0x0E0 /*SPCTL*/,  0x0E2 /*SDCTL*/,
                     0x0E4 /*CRAOFA*/, 0x0E6 /*CRAOFB*/, 0x0E8 /*LNCLEN*/, 0x0EA /*SFPRMD*/, 0x0EC /*CCCTL*/,
                     0x0EE /*SFCCMD*/, 0x0F0 /*PRISA*/,  0x0F2 /*PRISB*/,  0x0F4 /*PRISC*/,  0x0F6 /*PRISD*/,
                     0x0F8 /*PRINA*/,  0x0FA /*PRINB*/,  0x0FC /*PRIR*/,
                 }) {
                arr[addr / sizeof(uint16)].render = true;
            }

            for (uint32 addr : {
                     0x000 /*TVMD*/,   0x006 /*VRSIZE*/, 0x020 /*BGON*/,  0x0E0 /*SPCTL*/, 0x0E2 /*SDCTL*/,
                     0x0E8 /*LNCLEN*/, 0x0EC /*CCCTL*/,  0x100 /*CCRSA*/, 0x102 /*CCRSB*/, 0x104 /*CCRSC*/,
                     0x106 /*CCRSD*/,  0x108 /*CCRNA*/,  0x10A /*CCRNB*/, 0x10C /*CCRR*/,  0x10E /*CCRLB*/,
                     0x110 /*CLOFEN*/, 0x112 /*CLOFSL*/, 0x114 /*COAR*/,  0x116 /*COAG*/,  0x118 /*COAB*/,
                     0x11A /*COBR*/,   0x11C /*COBG*/,   0x11E /*COBB*/,
                 }) {
                arr[addr / sizeof(uint16)].compose = true;
            }

            for (uint32 addr : {0x020 /*BGON*/, 0x028 /*CHCTLA*/, 0x02A /*CHCTLB*/}) {
                arr[addr / sizeof(uint16)].enabledLayers = true;
            }

            arr[0x00E / sizeof(uint16) /*RAMCTL*/].cram = true;

            return arr;
        }();

        if (address <= 0x11E) {
            const auto &dirtyFlags = kDirtyFlags[address / sizeof(uint16)];
            if (dirtyFlags.render) {
                ++vdp2.layerRenderParamsGeneration;
            }
            if (dirtyFlags.compose) {
                ++vdp2.composeParamsGeneration;
            }

            if (dirtyFlags.enabledLayers) {
                VDP2UpdateEnabledLayers();
            }

            if (dirtyFlags.cram) {
                ++vdp2.cramGeneration;
                VDP2CacheAllCRAMColors();
            }

            switch (address) {
            case 0x092: // SCYN2
                vdp2.resetNBGScrollY[0] = true;
                break;
            case 0x096: // SCYN3
                vdp2.resetNBGScrollY[1] = true;
                break;
            }
        }
    }

    [[nodiscard]] util::VoidResult<> VDP2FlushVRAM() {
        if (!vdp2.vramDirty) {
            return {};
        }

        vkc::Resource *dstResource = vdp2.vramBuffer.GetPointer();
        vkc::Resource *uploadBufferPtr = uploadBuffer.GetBufferResource().GetPointer();

        // Emit barrier transition

        // Upload all modified VRAM chunks
        size_t pos, count = 0;
        VkUploadAllocation alloc{};
        for (pos = vdp2.vramDirty.FindNext(count); pos < vdp2.vramDirty.Size();
             pos = vdp2.vramDirty.FindNext(count, pos + count)) {
            const uint32 vramOffset = pos << VDP2Resources::kVRAMDirtyBitmapChunkSizeShift;
            const uint32 size = count << VDP2Resources::kVRAMDirtyBitmapChunkSizeShift;

            // Get upload buffer chunk for this transfer
            if (auto result = AllocateUploadBuffer(uploadBuffer, size, 4, alloc); !result) {
                return util::ErrorMessage{
                    fmt::format("Failed to allocate upload buffer for VDP2 VRAM chunk: {}", result.Error().message)};
            }

            // Upload VRAM chunk
            memcpy(alloc.data, &vdpState.mem2.VRAM[vramOffset], size);
            cmdList->CopyBufferRegion(dstResource, vramOffset, uploadBufferPtr, alloc.offset, size);
        }
        vdp2.vramDirty.ClearAll();

        return {};
    }

    [[nodiscard]] util::VoidResult<> VDP2FlushCRAM() {
        FrameContext &frameCtx = frames.GetCurrentFrame();
        if (frameCtx.cramGeneration == vdp2.cramGeneration) {
            return {};
        }
        frameCtx.cramGeneration = vdp2.cramGeneration;

        vkc::Resource *uploadBufferPtr = uploadBuffer.GetBufferResource().GetPointer();

        VkUploadAllocation alloc{};

        // Update color cache
        {
            const size_t size = sizeof(CRAMColorCache);
            if (auto result = AllocateUploadBuffer(uploadBuffer, size, 4, alloc); !result) {
                return util::ErrorMessage{fmt::format("Failed to allocate upload buffer for VDP2 CRAM color cache: {}",
                                                      result.Error().message)};
            }
            memcpy(alloc.data, vdp2.cpuCRAMColorCache.data(), size);

            vkc::Resource *dstResource = frameCtx.cramColorBuffer.GetPointer();

            // Emit barrier transition

            cmdList->CopyBufferRegion(dstResource, 0, uploadBufferPtr, alloc.offset, size);
        }

        // Update rotation coefficients view
        const VDP2Regs &regs2 = vdpState.regs2;
        if ((regs2.bgEnabled[4] || regs2.bgEnabled[5]) && regs2.vramControl.colorRAMCoeffTableEnable) {
            const size_t size = kVDP2CRAMRotCoeffBufferSize;
            if (auto result = AllocateUploadBuffer(uploadBuffer, size, 4, alloc); !result) {
                return util::ErrorMessage{
                    fmt::format("Failed to allocate upload buffer for VDP2 CRAM rotation coefficients: {}",
                                result.Error().message)};
            }
            memcpy(alloc.data, &vdpState.mem2.CRAM[kVDP2CRAMSize / 2], size);

            vkc::Resource *dstResource = frameCtx.cramRotCoeffBuffer.GetPointer();

            // Emit barrier transition

            cmdList->CopyBufferRegion(dstResource, 0, uploadBufferPtr, alloc.offset, size);
        }

        return {};
    }

    void VDP2UpdateCommonRenderParams() {
        // vdp2.cpuCommonRenderParams.startY is updated by the line rendering functions.

        const VDP1Regs &regs1 = vdpState.regs1;
        const VDP2Regs &regs2 = vdpState.regs2;
        VDP2CommonRenderParams &params = vdp2.cpuCommonRenderParams;

        // Layers are only prepared while the latched display enable is set (as in the software renderer), so
        // a display enabled mid-frame shows nothing until the next latch
        params.displayParams.displayEnable = regs2.TVMD.DISP && regs2.displayEnabledLatch;
        params.displayParams.borderColorMode = regs2.borderColorModeLatch;
        params.displayParams.interlaceMode = static_cast<HLSLuint>(regs2.TVMD.LSMDn);
        params.displayParams.oddField = regs2.TVSTAT.ODD;
        params.displayParams.exclusiveMonitor = exclusiveMonitor;
        params.displayParams.colorRAMMode = regs2.vramControl.colorRAMMode;
        params.displayParams.hiResH = bit::test<1>(regs2.TVMD.HRESOn);
        params.displayParams.palMode = regs2.TVSTAT.PAL;
        params.displayParams.hresMode = regs2.TVMD.HRESOn;
        params.displayParams.vresMode = regs2.TVMD.VRESOn;
        params.displayParams.dblInterlaceEnable = regs1.dblInterlaceEnable;
        params.displayParams.dblInterlaceDrawLine = regs1.dblInterlaceDrawLine;

        params.layerParams.layerEnabled = PackBools<HLSLuint>(vdpState.state2.layerEnabled);
        params.layerParams.bgEnabled = PackBools<HLSLuint>(regs2.bgEnabled);
        params.layerParams.lineColorEnableRBG0 = regs2.bgParams[0].lineColorScreenEnable;
        params.layerParams.lineColorEnableRBG1 = regs2.bgParams[1].lineColorScreenEnable;
        params.layerParams.mosaicH = regs2.mosaicH - 1;
        params.layerParams.mosaicV = regs2.mosaicV - 1;
        params.layerParams.rotParamMode = static_cast<HLSLuint>(regs2.commonRotParams.rotParamMode);
        params.layerParams.restrictedColorCalc = regs2.restrictedColorCalc;
        params.layerParams.extendedColorCalc = regs2.colorCalcParams.extendedColorCalcEnable && regs2.TVMD.HRESOn < 2;
        params.layerParams.useAdditiveBlend = regs2.colorCalcParams.useAdditiveBlend;
        params.layerParams.useSecondScreenRatio = regs2.colorCalcParams.useSecondScreenRatio;
        params.layerParams.colorGradEnable = regs2.colorCalcParams.colorGradEnable;
        params.layerParams.colorGradScreen = static_cast<HLSLuint>(regs2.colorCalcParams.colorGradScreen);

        auto isCoeff = [](RotDataBankSel sel) { return sel == RotDataBankSel::Coefficients; };

        const VRAMControl &vramCtl = regs2.vramControl;
        params.rotParams.coeffTableCRAM = vramCtl.colorRAMCoeffTableEnable;
        params.rotParams.coeffDataAccess = 0;
        if (isCoeff(vramCtl.rotDataBankSelA0)) {
            params.rotParams.coeffDataAccess |= 1u << 0u;
        }
        if (isCoeff(vramCtl.partitionVRAMA ? vramCtl.rotDataBankSelA1 : vramCtl.rotDataBankSelA0)) {
            params.rotParams.coeffDataAccess |= 1u << 1u;
        }
        if (isCoeff(vramCtl.rotDataBankSelB0)) {
            params.rotParams.coeffDataAccess |= 1u << 2u;
        }
        if (isCoeff(vramCtl.partitionVRAMB ? vramCtl.rotDataBankSelB1 : vramCtl.rotDataBankSelB0)) {
            params.rotParams.coeffDataAccess |= 1u << 3u;
        }
        params.rotParams.coeffDataPerDot = vramCtl.perDotRotationCoeffs;

        const RotationParams &rotParamsA = regs2.rotParams[0];
        params.rotParams.coeffATableEnable = rotParamsA.coeffTableEnable;
        params.rotParams.coeffAUseLineColorData = rotParamsA.coeffUseLineColorData;
        params.rotParams.coeffADataSize = rotParamsA.coeffDataSize;
        params.rotParams.coeffADataMode = static_cast<HLSLuint>(rotParamsA.coeffDataMode);

        const RotationParams &rotParamsB = regs2.rotParams[1];
        params.rotParams.coeffBTableEnable = rotParamsB.coeffTableEnable;
        params.rotParams.coeffBUseLineColorData = rotParamsB.coeffUseLineColorData;
        params.rotParams.coeffBDataSize = rotParamsB.coeffDataSize;
        params.rotParams.coeffBDataMode = static_cast<HLSLuint>(rotParamsB.coeffDataMode);

        params.spriteParams.rotate = regs1.tvmr.fbRotEnable;
        params.spriteParams.pixel8Bits = regs1.tvmr.pixel8Bits;
        params.spriteParams.type = regs2.spriteParams.type;
        params.spriteParams.fbSizeH = std::countr_zero(regs1.tvmr.fbSizeH) - 9;
        params.spriteParams.fbSizeV = std::countr_zero(regs1.tvmr.fbSizeV) - 8;
        params.spriteParams.inHalfResH = false;
        params.spriteParams.outHalfResH = false;
        if (!regs1.tvmr.hdtvEnable && !regs1.tvmr.fbRotEnable) {
            if (regs1.tvmr.pixel8Bits) {
                params.spriteParams.inHalfResH = (regs2.TVMD.HRESOn & 0b110) == 0b000;
            } else {
                params.spriteParams.outHalfResH = (regs2.TVMD.HRESOn & 0b110) == 0b010;
            }
        }
        params.spriteParams.mixedFormat = regs2.spriteParams.mixedFormat;
        params.spriteParams.colorCalcEnable = regs2.spriteParams.colorCalcEnable;
        params.spriteParams.colorCalcValue = regs2.spriteParams.colorCalcValue;
        params.spriteParams.colorCalcCond = static_cast<HLSLuint>(regs2.spriteParams.colorCalcCond);
        params.spriteParams.colorDataOffset = regs2.spriteParams.colorDataOffset >> 8u;
        params.spriteParams.useSpriteWindow = regs2.spriteParams.useSpriteWindow;
        params.spriteParams.windowEnabled = regs2.spriteParams.spriteWindowEnabled;
        params.spriteParams.windowInverted = regs2.spriteParams.spriteWindowInverted;
        params.spriteParams.displayFB = vdpState.fbIndex.display;

        params.spritePriosRatios.x = 0;
        params.spritePriosRatios.y = 0;
        for (uint32 i = 0; i < 4; i++) {
            params.spritePriosRatios.x |= regs2.spriteParams.priorities[i] << (8 * i);
            params.spritePriosRatios.x |= regs2.spriteParams.colorCalcRatios[i] << (8 * i + 3);

            params.spritePriosRatios.y |= regs2.spriteParams.priorities[i + 4] << (8 * i);
            params.spritePriosRatios.y |= regs2.spriteParams.colorCalcRatios[i + 4] << (8 * i + 3);
        }

        params.vcellScroll.tableAddress = regs2.vcellScrollTableAddress;
        params.vcellScroll.inc = regs2.vcellScrollInc >> 2u;

        params.windows.spriteWindowLogic = regs2.spriteParams.windowSet.logic == WindowLogic::And;
        params.windows.spriteW0Enable = regs2.spriteParams.windowSet.enabled[0];
        params.windows.spriteW0Invert = regs2.spriteParams.windowSet.inverted[0];
        params.windows.spriteW1Enable = regs2.spriteParams.windowSet.enabled[1];
        params.windows.spriteW1Invert = regs2.spriteParams.windowSet.inverted[1];

        params.windows.colorCalcWindowLogic = regs2.colorCalcParams.windowSet.logic == WindowLogic::And;
        params.windows.colorCalcW0Enable = regs2.colorCalcParams.windowSet.enabled[0];
        params.windows.colorCalcW0Invert = regs2.colorCalcParams.windowSet.inverted[0];
        params.windows.colorCalcW1Enable = regs2.colorCalcParams.windowSet.enabled[1];
        params.windows.colorCalcW1Invert = regs2.colorCalcParams.windowSet.inverted[1];
        params.windows.colorCalcSWEnable = regs2.colorCalcParams.windowSet.enabled[2];
        params.windows.colorCalcSWInvert = regs2.colorCalcParams.windowSet.inverted[2];

        // NOTE: this is uploaded as 32-bit root constants, not through the upload buffer.
        // No uploads or barriers are needed here.
    }

    util::VoidResult<> VDP2UpdateLayerRenderParams(uint32 y) {
        FrameContext &frameCtx = frames.GetCurrentFrame();
        if (frameCtx.layerRenderParamsGeneration == vdp2.layerRenderParamsGeneration) {
            return {};
        }
        frameCtx.layerRenderParamsGeneration = vdp2.layerRenderParamsGeneration;

        const VDP2Regs &regs2 = vdpState.regs2;

        // These can be either 0 or 8, but we'll condense them to single bits
        auto packVRAMDataOffsets = [](const std::array<uint32, 4> values) {
            uint32 value = 0;
            for (size_t i = 0; i < values.size(); ++i) {
                if (values[i] != 0u) {
                    value |= 1u << i;
                }
            }
            return value;
        };

        // NBG0-3
        for (int i = 0; i < 4; ++i) {
            const BGParams &bgParams = regs2.bgParams[i + 1];
            const NBGLayerState &bgState = vdpState.state2.nbgLayerStates[i];

            const bool bitmap = bgParams.bitmap;

            NBGParams &renderParams = vdp2.cpuLayerRenderParams.nbg[i];
            renderParams.base.enabled = regs2.bgEnabled[i];
            renderParams.base.enableTransparency = bgParams.enableTransparency;
            renderParams.base.bitmap = bgParams.bitmap;
            renderParams.base.priorityNumber = bgParams.priorityNumber;
            renderParams.base.priorityMode = static_cast<HLSLuint>(bgParams.priorityMode);
            renderParams.base.specialFunctionSelect = bgParams.specialFunctionSelect;
            renderParams.base.cellSizeShift = bgParams.cellSizeShift;
            renderParams.base.colorFormat = static_cast<HLSLuint>(bgParams.colorFormat);
            renderParams.base.cramOffset = bgParams.cramOffset;
            renderParams.base.supplScrollCharNum = bgParams.supplScrollCharNum;
            renderParams.base.supplPalNum = bitmap ? bgParams.supplBitmapPalNum : bgParams.supplScrollPalNum;
            renderParams.base.supplSpecialColorCalc =
                bitmap ? bgParams.supplBitmapSpecialColorCalc : bgParams.supplScrollSpecialColorCalc;
            renderParams.base.supplSpecialPriority =
                bitmap ? bgParams.supplBitmapSpecialPriority : bgParams.supplScrollSpecialPriority;
            renderParams.base.mosaicEnable = bgParams.mosaicEnable;
            renderParams.base.colorCalcEnable = bgParams.colorCalcEnable;
            renderParams.base.extChar = bgParams.extChar;
            renderParams.base.twoWordChar = bgParams.twoWordChar;
            renderParams.base.patNameAccess = PackBools<HLSLuint>(bgParams.patNameAccess);
            renderParams.base.charPatAccess = PackBools<HLSLuint>(bgParams.charPatAccess);
            renderParams.base.charPatDelay = PackBools<HLSLuint>(bgParams.charPatDelay);
            renderParams.base.vramDataOffset = packVRAMDataOffsets(bgParams.vramDataOffset);
            renderParams.base.specialColorCalcMode = static_cast<HLSLuint>(bgParams.specialColorCalcMode);
            renderParams.base.pageShift = {bgParams.pageShiftH, bgParams.pageShiftV};
            renderParams.base.bitmapSize = {bgParams.bitmapSizeH, bgParams.bitmapSizeV};
            renderParams.base.bitmapBaseAddress = bgParams.bitmapBaseAddress;
            renderParams.base.windowParams.base.windowLogicAnd = bgParams.windowSet.logic == WindowLogic::And;
            renderParams.base.windowParams.base.window0Enable = bgParams.windowSet.enabled[0];
            renderParams.base.windowParams.base.window0Invert = bgParams.windowSet.inverted[0];
            renderParams.base.windowParams.base.window1Enable = bgParams.windowSet.enabled[1];
            renderParams.base.windowParams.base.window1Invert = bgParams.windowSet.inverted[1];
            renderParams.base.windowParams.spriteWindowEnable = bgParams.windowSet.enabled[2];
            renderParams.base.windowParams.spriteWindowInvert = bgParams.windowSet.inverted[2];

            renderParams.scrollAmount = {bgParams.scrollAmountH, bgParams.scrollAmountV};
            renderParams.scrollInc = {bgParams.scrollIncH, bgParams.scrollIncV};
            renderParams.pageBaseAddresses = bgParams.pageBaseAddresses;
            renderParams.vcellScrollEnable = bgParams.vcellScrollEnable;
            renderParams.lineScrollXEnable = bgParams.lineScrollXEnable;
            renderParams.lineScrollYEnable = bgParams.lineScrollYEnable;
            renderParams.lineZoomEnable = bgParams.lineZoomEnable;
            renderParams.lineScrollInterval = bgParams.lineScrollInterval;
            if (i < 2) {
                renderParams.lineScrollTableAddress = lineScrollTrackers[i].used;
                renderParams.lineScrollBaseY = lineScrollTrackers[i].lineY;
            } else {
                renderParams.lineScrollTableAddress = bgState.lineScrollTableAddress;
                renderParams.lineScrollBaseY = 0;
            }
            renderParams.lineScrollSetsPerUpdate = regs2.TVMD.LSMDn == InterlaceMode::DoubleDensity ? 2u : 1u;
            renderParams.vcellScrollOffset = bgState.vcellScrollOffset;
            renderParams.vcellScrollDelay = bgState.vcellScrollDelay;
            renderParams.vcellScrollRepeat = bgState.vcellScrollRepeat;
            if (i >= 2 && vdp2.resetNBGScrollY[i - 2]) {
                renderParams.scrollYIncBase = y;
                vdp2.resetNBGScrollY[i - 2] = false;
            }
        }

        // RBG0-1 / RotParam A-B
        for (int i = 0; i < 2; ++i) {
            const BGParams &bgParams = regs2.bgParams[i];
            const RotationParams &rotParams = regs2.rotParams[i];

            const bool bitmap = bgParams.bitmap;

            RBGParams &renderParams = vdp2.cpuLayerRenderParams.rbg[i];
            renderParams.base.enabled = regs2.bgEnabled[i + 4];
            renderParams.base.enableTransparency = bgParams.enableTransparency;
            renderParams.base.bitmap = bgParams.bitmap;
            renderParams.base.priorityNumber = bgParams.priorityNumber;
            renderParams.base.priorityMode = static_cast<HLSLuint>(bgParams.priorityMode);
            renderParams.base.specialFunctionSelect = bgParams.specialFunctionSelect;
            renderParams.base.cellSizeShift = bgParams.cellSizeShift;
            renderParams.base.colorFormat = static_cast<HLSLuint>(bgParams.colorFormat);
            renderParams.base.cramOffset = bgParams.cramOffset;
            renderParams.base.supplScrollCharNum = bgParams.supplScrollCharNum;
            renderParams.base.supplPalNum = bitmap ? bgParams.supplBitmapPalNum : bgParams.supplScrollPalNum;
            renderParams.base.supplSpecialColorCalc =
                bitmap ? bgParams.supplBitmapSpecialColorCalc : bgParams.supplScrollSpecialColorCalc;
            renderParams.base.supplSpecialPriority =
                bitmap ? bgParams.supplBitmapSpecialPriority : bgParams.supplScrollSpecialPriority;
            renderParams.base.mosaicEnable = bgParams.mosaicEnable;
            renderParams.base.colorCalcEnable = bgParams.colorCalcEnable;
            renderParams.base.extChar = bgParams.extChar;
            renderParams.base.twoWordChar = bgParams.twoWordChar;
            renderParams.base.patNameAccess = PackBools<HLSLuint>(bgParams.patNameAccess);
            renderParams.base.charPatAccess = PackBools<HLSLuint>(bgParams.charPatAccess);
            renderParams.base.charPatDelay = PackBools<HLSLuint>(bgParams.charPatDelay);
            renderParams.base.vramDataOffset = packVRAMDataOffsets(bgParams.vramDataOffset);
            renderParams.base.specialColorCalcMode = static_cast<HLSLuint>(bgParams.specialColorCalcMode);
            renderParams.base.pageShift = {rotParams.pageShiftH, rotParams.pageShiftV};
            renderParams.base.bitmapSize = {bgParams.bitmapSizeH, bgParams.bitmapSizeV};
            renderParams.base.bitmapBaseAddress = rotParams.bitmapBaseAddress;
            renderParams.base.windowParams.base.windowLogicAnd = bgParams.windowSet.logic == WindowLogic::And;
            renderParams.base.windowParams.base.window0Enable = bgParams.windowSet.enabled[0];
            renderParams.base.windowParams.base.window0Invert = bgParams.windowSet.inverted[0];
            renderParams.base.windowParams.base.window1Enable = bgParams.windowSet.enabled[1];
            renderParams.base.windowParams.base.window1Invert = bgParams.windowSet.inverted[1];
            renderParams.base.windowParams.spriteWindowEnable = bgParams.windowSet.enabled[2];
            renderParams.base.windowParams.spriteWindowInvert = bgParams.windowSet.inverted[2];

            renderParams.screenOverProcess = static_cast<HLSLuint>(rotParams.screenOverProcess);
            renderParams.screenOverPatternName = rotParams.screenOverPatternName;
            renderParams.pageBaseAddresses[0] = vdpState.state2.rbgPageBaseAddresses[0][i];
            renderParams.pageBaseAddresses[1] = vdpState.state2.rbgPageBaseAddresses[1][i];
        }

        // Windows 0 and 1
        for (int i = 0; i < 2; ++i) {
            const WindowParams &windowParams = regs2.windowParams[i];
            VDP2GlobalWindowParams &renderParams = vdp2.cpuLayerRenderParams.windows[i];
            renderParams.start = {windowParams.startX, windowParams.startY};
            renderParams.end = {windowParams.endX, windowParams.endY};
            renderParams.lineWindowTableAddress = windowParams.lineWindowTableAddress;
            renderParams.lineWindowTableEnable = windowParams.lineWindowTableEnable;
        }

        VDP2LayerWindowParams &rotWindows = vdp2.cpuLayerRenderParams.rotWindows;
        rotWindows.windowLogicAnd = regs2.commonRotParams.windowSet.logic == WindowLogic::And;
        rotWindows.window0Enable = regs2.commonRotParams.windowSet.enabled[0];
        rotWindows.window0Invert = regs2.commonRotParams.windowSet.inverted[0];
        rotWindows.window1Enable = regs2.commonRotParams.windowSet.enabled[1];
        rotWindows.window1Invert = regs2.commonRotParams.windowSet.inverted[1];

        VDP2LineBackScreenParams &lnclParams = vdp2.cpuLayerRenderParams.lineScreenParams;
        lnclParams.baseAddress = regs2.lineScreenParams.baseAddress;
        lnclParams.perLine = regs2.lineScreenParams.perLine;

        VDP2LineBackScreenParams &backParams = vdp2.cpuLayerRenderParams.backScreenParams;
        backParams.baseAddress = regs2.backScreenParams.baseAddress;
        backParams.perLine = regs2.backScreenParams.perLine;

        // Special function codes
        vdp2.cpuLayerRenderParams.specialFunctionCodes =
            PackBools<uint32>(regs2.specialFunctionCodes[0].colorMatches) |
            (PackBools<uint32>(regs2.specialFunctionCodes[1].colorMatches) << 8u);

        // Update buffer
        {
            FrameContext &frameCtx = frames.GetCurrentFrame();

            vkc::Resource *dstResource = frameCtx.layerRenderParamsBuffer.GetPointer();
            vkc::Resource *uploadBufferPtr = uploadBuffer.GetBufferResource().GetPointer();
            const size_t size = sizeof(vdp2.cpuLayerRenderParams);
            VkUploadAllocation alloc{};
            if (auto result = AllocateUploadBuffer(uploadBuffer, size, 4, alloc); !result) {
                return util::ErrorMessage{
                    fmt::format("Failed to allocate upload buffer for VDP2 layer rendering parameters: {}",
                                result.Error().message)};
            }
            memcpy(alloc.data, &vdp2.cpuLayerRenderParams, size);

            // Emit barrier transition

            cmdList->CopyBufferRegion(dstResource, 0, uploadBufferPtr, alloc.offset, size);
        }

        return {};
    }

    util::VoidResult<> VDP2UpdateComposeParams() {
        FrameContext &frameCtx = frames.GetCurrentFrame();
        if (frameCtx.composeParamsGeneration == vdp2.composeParamsGeneration) {
            return {};
        }
        frameCtx.composeParamsGeneration = vdp2.composeParamsGeneration;

        const VDP2Regs &regs2 = vdpState.regs2;

        auto &params = vdp2.cpuComposeParams;
        params.colorCalcEnable = 0                                               //
                                 | (regs2.spriteParams.colorCalcEnable << 0)     //
                                 | (regs2.bgParams[0].colorCalcEnable << 1)      //
                                 | (regs2.bgParams[1].colorCalcEnable << 2)      //
                                 | (regs2.bgParams[2].colorCalcEnable << 3)      //
                                 | (regs2.bgParams[3].colorCalcEnable << 4)      //
                                 | (regs2.bgParams[4].colorCalcEnable << 5)      //
                                 | (regs2.backScreenParams.colorCalcEnable << 6) //
                                 | (regs2.lineScreenParams.colorCalcEnable << 7) //
            ;
        params.colorOffsetEnable = PackBools<HLSLuint>(regs2.colorOffsetEnable);
        params.colorOffsetSelect = PackBools<HLSLuint>(regs2.colorOffsetSelect);
        params.lineColorEnable = 0                                                 //
                                 | (regs2.spriteParams.lineColorScreenEnable << 0) //
                                 | (regs2.bgParams[0].lineColorScreenEnable << 1)  //
                                 | (regs2.bgParams[1].lineColorScreenEnable << 2)  //
                                 | (regs2.bgParams[2].lineColorScreenEnable << 3)  //
                                 | (regs2.bgParams[3].lineColorScreenEnable << 4)  //
                                 | (regs2.bgParams[4].lineColorScreenEnable << 5)  //
            ;

        params.colorOffsetA.r = bit::sign_extend<9>(regs2.colorOffset[0].r);
        params.colorOffsetA.g = bit::sign_extend<9>(regs2.colorOffset[0].g);
        params.colorOffsetA.b = bit::sign_extend<9>(regs2.colorOffset[0].b);

        params.colorOffsetB.r = bit::sign_extend<9>(regs2.colorOffset[1].r);
        params.colorOffsetB.g = bit::sign_extend<9>(regs2.colorOffset[1].g);
        params.colorOffsetB.b = bit::sign_extend<9>(regs2.colorOffset[1].b);

        for (int i = 0; i < 5; ++i) {
            params.bgColorCalcRatios[i] = regs2.bgParams[i].colorCalcRatio;
        }
        params.backLineColorCalcRatios[0] = regs2.backScreenParams.colorCalcRatio;
        params.backLineColorCalcRatios[1] = regs2.lineScreenParams.colorCalcRatio;

        // Update buffer
        {
            FrameContext &frameCtx = frames.GetCurrentFrame();

            vkc::Resource *dstResource = frameCtx.composeParamsBuffer.GetPointer();
            vkc::Resource *uploadBufferPtr = uploadBuffer.GetBufferResource().GetPointer();
            const size_t size = sizeof(vdp2.cpuComposeParams);

            VkUploadAllocation alloc{};
            if (auto result = AllocateUploadBuffer(uploadBuffer, size, 4, alloc); !result) {
                return util::ErrorMessage{
                    fmt::format("Failed to allocate upload buffer for VDP2 layer compositing parameters: {}",
                                result.Error().message)};
            }
            memcpy(alloc.data, &vdp2.cpuComposeParams, size);

            // Emit barrier transition

            cmdList->CopyBufferRegion(dstResource, 0, uploadBufferPtr, alloc.offset, size);
        }

        return {};
    }

    void VDP2CalcAccessPatterns() {
        if (vdpState.regs2.accessPatternsDirty) {
            ++vdp2.layerRenderParamsGeneration;
        }
        vdpState.state2.CalcAccessPatterns(vdpState.regs2, vdp2.accessPatternsConfig);
    }

    /// @brief Position in the NBG0/NBG1 line scroll tables, advanced line by line exactly as the software renderer
    /// reads them (VDP2UpdateLineScreenScroll), so the shaders get the right entries even when the table flags or the
    /// interlace mode change during the frame.
    struct LineScrollTracker {
        uint32 next = 0;     ///< Address of the next set of entries to read
        uint32 used = 0;     ///< Address of the set of entries used on line `lineY`
        uint32 lineY = 0;    ///< Last line processed
        bool started = false; ///< Whether any line was processed this frame
    };
    std::array<LineScrollTracker, 2> lineScrollTrackers;

    void VDP2AdvanceLineScroll(uint32 y) {
        const VDP2Regs &regs2 = vdpState.regs2;
        for (uint32 i = 0; i < 2; ++i) {
            const BGParams &bgParams = regs2.bgParams[i + 1];
            LineScrollTracker &tracker = lineScrollTrackers[i];
            if (tracker.started && tracker.lineY == y) {
                continue;
            }
            tracker.started = true;
            tracker.lineY = y;
            if ((y & ((1u << bgParams.lineScrollInterval) - 1)) != 0) {
                continue;
            }
            const uint32 setSize = sizeof(uint32) * ((bgParams.lineScrollXEnable ? 1u : 0u) +
                                                     (bgParams.lineScrollYEnable ? 1u : 0u) +
                                                     (bgParams.lineZoomEnable ? 1u : 0u));
            uint32 count = 1;
            if (regs2.TVMD.LSMDn == InterlaceMode::DoubleDensity &&
                (y > 0 || (!enhancements.deinterlace && regs2.TVSTAT.ODD))) {
                ++count;
            }
            // The values of the last set read are the ones in use
            tracker.used = tracker.next + (count - 1) * setSize;
            tracker.next += count * setSize;
        }
    }

    void VDP2InitNBGs() {
        const VDP2Regs &regs2 = vdpState.regs2;

        for (uint32 i = 0; i < 4; ++i) {
            const BGParams &bgParams = regs2.bgParams[i + 1];
            NBGLayerState &nbgState = vdpState.state2.nbgLayerStates[i];

            // NOTE: fracScrollX/Y are computed from scratch in the shader
            nbgState.scrollIncH = bgParams.scrollIncH;

            if (i < 2) {
                nbgState.lineScrollTableAddress = bgParams.lineScrollTableAddress;
                lineScrollTrackers[i] = {.next = bgParams.lineScrollTableAddress,
                                         .used = bgParams.lineScrollTableAddress};
            }
        }
        VDP2AdvanceLineScroll(0);

        ++vdp2.layerRenderParamsGeneration;
    }

    void VDP2UpdateEnabledLayers() {
        vdpState.state2.UpdateEnabledBGs(vdpState.regs2, vdp2.debugRenderOptions);
    }

    void VDP2CalcVCellScrollDelay() {
        if (vdpState.regs2.accessPatternsDirty) {
            ++vdp2.layerRenderParamsGeneration;
        }
        vdpState.state2.CalcVCellScrollDelay(vdpState.regs2);
    }

    void VDP2DrawLineColorBackScreens(uint32 y) {
        if (y >= kMaxNormalResV) {
            return;
        }

        const VDP2Regs &regs = vdpState.regs2;

        if (regs.displayEnabledLatch) {
            // Read line color screen color
            const LineBackScreenParams &lineParams = regs.lineScreenParams;
            const uint32 lnclY = lineParams.perLine ? y : 0;
            const uint32 lineAddress = lineParams.baseAddress + lnclY * sizeof(uint16);
            const uint32 cramAddress = vdpState.mem2.ReadVRAM<uint16>(lineAddress);
            vdp2.cpuLnclBack[0][y] = vdp2.cpuCRAMColorCache[cramAddress & 0x7FF];

            // Read back screen color
            const LineBackScreenParams &backParams = regs.backScreenParams;
            const uint32 backY = backParams.perLine ? y : 0;
            const uint32 backAddress = backParams.baseAddress + backY * sizeof(Color555);
            const Color555 color5{.u16 = vdpState.mem2.ReadVRAM<uint16>(backAddress)};
            const Color888 color8 = ConvertRGB555to888(color5);
            vdp2.cpuLnclBack[1][y].r = color8.r;
            vdp2.cpuLnclBack[1][y].g = color8.g;
            vdp2.cpuLnclBack[1][y].b = color8.b;
            vdp2.cpuLnclBack[1][y].a = color8.msb;
        } else if (y > 0) {
            vdp2.cpuLnclBack[0][y] = vdp2.cpuLnclBack[0][y - 1];
            vdp2.cpuLnclBack[1][y] = vdp2.cpuLnclBack[1][y - 1];
        }
    }

    util::VoidResult<> VDP2UploadLineColorBackScreens() {
        FrameContext &frameCtx = frames.GetCurrentFrame();

        vkc::Resource *dstResource = frameCtx.lnclBackBuffer.GetPointer();
        vkc::Resource *uploadBufferPtr = uploadBuffer.GetBufferResource().GetPointer();
        const size_t size = sizeof(vdp2.cpuLnclBack);

        VkUploadAllocation alloc{};
        if (auto result = AllocateUploadBuffer(uploadBuffer, size, 4, alloc); !result) {
            return util::ErrorMessage{
                fmt::format("Failed to allocate upload buffer for VDP2 LNCL/BACK screens: {}", result.Error().message)};
        }
        memcpy(alloc.data, &vdp2.cpuLnclBack, size);

        // Emit barrier transition

        cmdList->CopyBufferRegion(dstResource, 0, uploadBufferPtr, alloc.offset, size);

        return {};
    }

    void VDP2UpdateRotationParameterBases(uint16 y) {
        VDP2Regs &regs2 = vdpState.regs2;
        if (!regs2.bgEnabled[4] && !regs2.bgEnabled[5]) {
            // Skip if no RBGs are enabled
            return;
        }

        const bool readAll = y == 0;

        const uint32 baseAddress = regs2.commonRotParams.baseAddress & 0xFFF7C; // mask bit 6 (shifted left by 1)
        for (uint32 i = 0; i < 2; ++i) {
            VDP2RotParamBase &base = vdp2.cpuRotParamBases[i * kMaxNormalResV + y];
            RotationParams &src = regs2.rotParams[i];

            const uint32 address = baseAddress + i * 0x80;

            base.tableAddress = address;

            if (readAll || src.readXst) {
                base.Xst = bit::extract_signed<6, 28, sint32>(vdpState.mem2.ReadVRAM<uint32>(address + 0x00));
                src.readXst = false;
            } else {
                const VDP2RotParamBase &prevBase = vdp2.cpuRotParamBases[i * kMaxNormalResV + y - 1];
                base.Xst =
                    prevBase.Xst + bit::extract_signed<6, 18, sint32>(vdpState.mem2.ReadVRAM<uint32>(address + 0x0C));
            }

            if (readAll || src.readYst) {
                base.Yst = bit::extract_signed<6, 28, sint32>(vdpState.mem2.ReadVRAM<uint32>(address + 0x04));
                src.readYst = false;
            } else {
                const VDP2RotParamBase &prevBase = vdp2.cpuRotParamBases[i * kMaxNormalResV + y - 1];
                base.Yst =
                    prevBase.Yst + bit::extract_signed<6, 18, sint32>(vdpState.mem2.ReadVRAM<uint32>(address + 0x10));
            }

            if (readAll || src.readKAst) {
                const uint32 KAst = bit::extract<6, 31>(vdpState.mem2.ReadVRAM<uint32>(address + 0x54));
                base.KA = src.coeffTableAddressOffset + KAst;
                src.readKAst = false;
            } else {
                const VDP2RotParamBase &prevBase = vdp2.cpuRotParamBases[i * kMaxNormalResV + y - 1];
                base.KA = prevBase.KA + bit::extract_signed<6, 25>(vdpState.mem2.ReadVRAM<uint32>(address + 0x58));
            }
        }
    }

    util::VoidResult<> VDP2UploadRotationParameterBases() {
        FrameContext &frameCtx = frames.GetCurrentFrame();

        vkc::Resource *dstResource = frameCtx.rotParamBasesBuffer.GetPointer();
        vkc::Resource *uploadBufferPtr = uploadBuffer.GetBufferResource().GetPointer();
        const size_t size = sizeof(vdp2.cpuRotParamBases);

        VkUploadAllocation alloc{};
        if (auto result = AllocateUploadBuffer(uploadBuffer, size, 4, alloc); !result) {
            return util::ErrorMessage{fmt::format(
                "Failed to allocate upload buffer for VDP2 rotation parameter bases: {}", result.Error().message)};
        }
        memcpy(alloc.data, &vdp2.cpuRotParamBases, size);

        // Emit barrier transition

        cmdList->CopyBufferRegion(dstResource, 0, uploadBufferPtr, alloc.offset, size);

        return {};
    }

    void VDP2UpdateState(uint32 y) {
        if (auto result = VDP2FlushVRAM(); !result) {
            devlog::warn<grp::vk_vdp2>("VDP2 VRAM flush failed: {}", result.Error().message);
        }
        if (auto result = VDP2FlushCRAM(); !result) {
            devlog::warn<grp::vk_vdp2>("VDP2 CRAM flush failed: {}", result.Error().message);
        }
        VDP2UpdateCommonRenderParams();
        VDP2UpdateLayerRenderParams(y);
        VDP2UpdateComposeParams();
    }

    void VDP2SetResolution(uint32 h, uint32 v, bool exclusive) {
        resChangedToInterlaced = !exclusive && v > vdp::kMaxNormalResV && v != VRes;
        HRes = h;
        VRes = v;
        exclusiveMonitor = exclusive;
    }

    void VDP2BeginFrame() {
        vdp2.nextLayerRenderLine = 0;
        vdp2.nextComposeLine = 0;

        // Hi-res composition needs hi-res VDP1 drawing, a progressive display and an unrotated sprite layer
        vdp2.hiFrame = vdp1.hires.active && !vdpState.regs2.TVMD.IsInterlaced() &&
                       !vdp2.cpuCommonRenderParams.spriteParams.rotate;

        VDP2CalcAccessPatterns();
        VDP2InitNBGs();

        vdp2.cpuCommonRenderParams.displayParams.firstInterlacedFrame = resChangedToInterlaced ? 1u : 0u;
        if (resChangedToInterlaced) {
            resChangedToInterlaced = false;
        }

        for (int i = 0; i < 4; ++i) {
            vdp2.cpuLayerRenderParams.nbg[i].scrollYIncBase = 0;
        }
        VDP2UpdateState(0);

        // VDP2 consumes VDP1 FBRAM, so it needs to be synced here
        if (auto result = VDP1FlushFBRAM(); !result) {
            devlog::warn<grp::vk_vdp1>("VDP1 FBRAM flush failed: {}", result.Error().message);
        }

        // If the frontend requested a VDP1 FBRAM sync via the debugger, do so now
        bool expect = true;
        if (vdp1.fbramDebugSyncRequest.compare_exchange_strong(expect, false)) {
            VDP1SyncBothFB();
        }
    }

    void VDP2RenderLayerLines(uint32 y) {
        // Bail out if there's nothing to render
        if (y < vdp2.nextLayerRenderLine) {
            return;
        }

        VDP1FlushWork();

        FrameContext &frameCtx = frames.GetCurrentFrame();

        const bool deinterlace = enhancements.deinterlace && vdpState.regs2.TVMD.IsInterlaced();
        const uint32 yShift = deinterlace ? 1u : 0u;

        const uint32 startY = vdp2.nextLayerRenderLine;

        // Determine how many lines to draw and update next scanline counter
        const uint32 baseNumLines = y - startY + 1;
        const uint32 numLines = baseNumLines << yShift;
        vdp2.nextLayerRenderLine = y + 1;

        vdp2.cpuCommonRenderParams.startY = startY << yShift;

        // ---------------------------------------------------------------------

        // Transition resources for rendering layers

        // Compute rotation parameters if any RBGs are enabled
        if (vdpState.regs2.bgEnabled[4] || vdpState.regs2.bgEnabled[5]) {
            VDP2UploadRotationParameterBases();
        }

        // ---------------------------------------------------------------------

        // Transition resources for drawing the sprite layer
        if (vdp2.cpuCommonRenderParams.spriteParams.rotate) {
        }

        // Draw sprite layer
        cmdList->SetPipelineState(frameCtx.drawSpritePSO.GetPointer());
        cmdList->SetComputeRootSignature(vdp2.drawSpriteRootSig.GetPointer());
        cmdList->SetComputeRoot32BitConstants(0, sizeof(vdp2.cpuCommonRenderParams) / sizeof(uint32),
                                              &vdp2.cpuCommonRenderParams, 0);
        cmdList->SetComputeRootDescriptorTable(1, frameCtx.drawSpriteDescs.GetGPUHandle());
        cmdList->Dispatch((HRes + 31) / 32, numLines, enhancements.transparentMeshes ? 2 : 1);

        if (vdp2.hiFrame) {
            // Hi-res sprite layer from the hi-res VDP1 framebuffer
            const uint32 S = vdp1.hires.scale;
            VDP2CommonRenderParams params = vdp2.cpuCommonRenderParams;
            params.enhancements.fbScale = S;
            cmdList->SetComputeRoot32BitConstants(0, sizeof(params) / sizeof(uint32), &params, 0);
            cmdList->SetComputeRootDescriptorTable(1, frameCtx.hiDrawSpriteDescs.GetGPUHandle());
            cmdList->Dispatch((HRes * S + 31) / 32, numLines * S, enhancements.transparentMeshes ? 2 : 1);
        }

        // ---------------------------------------------------------------------

        // Transition resources for drawing background layers
        if (vdpState.regs2.bgEnabled[4] || vdpState.regs2.bgEnabled[5]) {
        }

        // Draw NBGs and RBGs
        cmdList->SetPipelineState(frameCtx.drawBGsPSO.GetPointer());
        cmdList->SetComputeRootSignature(vdp2.drawBGsRootSig.GetPointer());
        cmdList->SetComputeRoot32BitConstants(0, sizeof(vdp2.cpuCommonRenderParams) / sizeof(uint32),
                                              &vdp2.cpuCommonRenderParams, 0);
        cmdList->SetComputeRootDescriptorTable(1, frameCtx.drawBGsDescs.GetGPUHandle());
        cmdList->Dispatch(HRes / 32, numLines, 1);

        if (vdp2.hiFrame) {
            // Hi-res NBG0-3 and RBG0/1, sampled at sub-pixel positions
            const uint32 S = vdp1.hires.scale;
            VDP2CommonRenderParams params = vdp2.cpuCommonRenderParams;
            params.enhancements.fbScale = S;
            cmdList->SetComputeRoot32BitConstants(0, sizeof(params) / sizeof(uint32), &params, 0);
            cmdList->SetComputeRootDescriptorTable(1, frameCtx.hiDrawBGsDescs.GetGPUHandle());
            cmdList->Dispatch((HRes * S + 31) / 32, numLines * S, 1);
        }
    }

    void VDP2ComposeLines(uint32 y) {
        // Bail out if there's nothing to render
        if (y < vdp2.nextComposeLine) {
            return;
        }

        FrameContext &frameCtx = frames.GetCurrentFrame();

        vdp2.cpuCommonRenderParams.startY = vdp2.nextComposeLine;
        VDP2UploadLineColorBackScreens();

        // Determine how many lines to draw and update next scanline counter
        const uint32 numLines = y - vdp2.nextComposeLine + 1;
        vdp2.nextComposeLine = y + 1;

        // ---------------------------------------------------------------------

        // Transition resources for compositing layers

        // Compose final image
        cmdList->SetPipelineState(frameCtx.composePSO.GetPointer());
        cmdList->SetComputeRootSignature(vdp2.composeRootSig.GetPointer());
        cmdList->SetComputeRoot32BitConstants(0, sizeof(vdp2.cpuCommonRenderParams) / sizeof(uint32),
                                              &vdp2.cpuCommonRenderParams, 0);
        if (vdp2.hiFrame) {
            const uint32 S = vdp1.hires.scale;
            VDP2CommonRenderParams params = vdp2.cpuCommonRenderParams;
            params.enhancements.fbScale = S;
            cmdList->SetComputeRoot32BitConstants(0, sizeof(params) / sizeof(uint32), &params, 0);
            cmdList->SetComputeRootDescriptorTable(1, frameCtx.hiComposeDescs.GetGPUHandle());
            cmdList->Dispatch((HRes * S + 31) / 32, numLines * S, 1);
            return;
        }
        cmdList->SetComputeRootDescriptorTable(1, frameCtx.composeDescs.GetGPUHandle());
        cmdList->Dispatch((HRes + 31) / 32, numLines, 1);
    }

    void VDP2RenderLine(uint32 y) {
        VDP2CalcAccessPatterns();
        VDP2CalcVCellScrollDelay();
        VDP2DrawLineColorBackScreens(y);
        VDP2UpdateRotationParameterBases(y);
        vdpState.state2.UpdateRotationPageBaseAddresses(vdpState.regs2);

        // When Y=0, the changes happened during vblank (or, more precisely, between the last Y of the previous frame
        // and the first line of this frame). Otherwise, the changes happened between Y-1 and Y. Therefore, we need to
        // render lines up to Y-1 then sync the state, unless Y=0, in which case we just sync the state.

        if (y > 0) {
            const FrameContext &frameCtx = frames.GetCurrentFrame();
            const bool cramDirty = vdp2.cramGeneration != frameCtx.cramGeneration;
            const bool layerRenderParamsDirty =
                vdp2.layerRenderParamsGeneration != frameCtx.layerRenderParamsGeneration;
            const bool composeParamsDirty = vdp2.composeParamsGeneration != frameCtx.composeParamsGeneration;
            const bool renderLayers = vdp2.vramDirty || cramDirty || layerRenderParamsDirty || composeParamsDirty;
            const bool compose = composeParamsDirty;
            if (renderLayers) {
                VDP2RenderLayerLines(y - 1);
            }
            if (compose) {
                VDP2ComposeLines(y - 1);
            }
        }

        VDP2AdvanceLineScroll(y);
        VDP2UpdateState(y);
    }

    void VDP2EndFrame() {
        if (failed.load(std::memory_order_acquire)) {
            return;
        }
        const uint32 vShift = vdpState.regs2.TVMD.IsInterlaced() ? 1u : 0u;
        const uint32 vres = VRes >> vShift;
        VDP2RenderLayerLines(vres - 1);
        VDP2ComposeLines(VRes - 1);

        // Request a frame from the frontend
        if (vdp2.hiFrame) {
            const uint32 S = vdp1.hires.scale;
            vk::Image hiTarget =
                hwCallbacks.FrameCopyRequest(computeFence.semaphore, frames.GetNextFenceValue(), HRes, VRes, S);
            if (hiTarget) {
                cmdList->CopyToExternalImage(hiTarget, vdp2.hiCompositeTexture.GetPointer(), HRes * S, VRes * S);
            }
        }
        vk::Image copyTarget =
            vdp2.hiFrame ? vk::Image{}
                         : hwCallbacks.FrameCopyRequest(computeFence.semaphore, frames.GetNextFenceValue(), HRes, VRes, 1);
        if (copyTarget) {
            // Copy composited output texture to provided image
            if constexpr (static_config::copyFullCompositeResource) {
                cmdList->CopyToExternalImage(copyTarget, vdp2.compositeOutTexture.GetPointer(), kMaxResH, kMaxResV);
            } else {
                cmdList->CopyToExternalImage(copyTarget, vdp2.compositeOutTexture.GetPointer(), HRes, VRes);
            }
        }

        // Publish the frame only after submitting its copy to the shared queue.
        auto result = SubmitCurrent();
        hwCallbacks.FrameCopySubmitted(result.HasValue());
        if (!result) {
            Fail(result.Error().message);
            return;
        }

        uploadBuffer.EndFrame(result.Value());
        if (!frames.MoveToNextFrame(computeFence)) {
            Fail("Vulkan frame retirement wait failed");
            return;
        }

        // Setup command buffer
        BeginCommandBuffer();
    }

    /// @brief Ends and submits the current command buffer, signaling the next fence value.
    /// @return the signaled fence value or an error message
    util::ValueResult<uint64> SubmitCurrent() {
        if (failed.load(std::memory_order_acquire)) {
            return util::ErrorMessage{"Vulkan renderer has already failed"};
        }
        if (cmdList.failed) {
            return util::ErrorMessage{"could not record a dispatch (pipeline creation or constants ring overflow)"};
        }
        cmdList.FullBarrier();
        if (auto r = cmdList.End(); r != vk::Result::eSuccess) {
            return util::ErrorMessage{fmt::format("Could not end command buffer: {}", vk::to_string(r))};
        }
        const uint64 signalValue = frames.GetNextFenceValue();
        if (auto r = Submit(cmdList.CommandBuffer(), signalValue); r != vk::Result::eSuccess) {
            // A lost device (driver reset, GPU hang) makes every later frame fail
            return util::ErrorMessage{fmt::format("Could not submit command buffer: {}", vk::to_string(r))};
        }
        return frames.IncrementFence();
    }

    /// @brief Submits the command buffer as is and continues the frame in a new command buffer.
    /// Signals and increments the compute fence without advancing the frame.
    /// @return the signaled fence value or an error message
    util::ValueResult<uint64> SubmitCommandList() {
        auto result = SubmitCurrent();
        if (!result) {
            Fail(result.Error().message);
            return result;
        }
        BeginCommandBuffer();
        return result;
    }
};

// ---------------------------------------------------------------------------------------------------------------------

VulkanVDPRenderer::VulkanVDPRenderer(VDPState &state, const config::VDP2DebugRender &vdp2DebugRenderOptions,
                                             const config::VDP2AccessPatternsConfig &vdp2AccessPatternsConfig)
    : HardwareVDPRendererBase(VDPRendererType::Vulkan)
    , m_impl(std::make_unique<Impl>(HwCallbacks, state, vdp2AccessPatternsConfig, vdp2DebugRenderOptions,
                                    m_enhancements)) {}

VulkanVDPRenderer::~VulkanVDPRenderer() {
    m_impl->Shutdown();
}

util::VoidResult<> VulkanVDPRenderer::Initialize(const VulkanRendererDeviceInfo &info) {
    return m_impl->Initialize(info);
}

util::ObjectResult<VulkanVDPRenderer>
VulkanVDPRenderer::Create(VDPState &state, const config::VDP2DebugRender &vdp2DebugRenderOptions,
                          const config::VDP2AccessPatternsConfig &vdp2AccessPatternsConfig,
                          const VulkanRendererDeviceInfo &info) {
    if (!info.device || !info.physicalDevice || !info.queue) {
        return util::ErrorMessage{"No Vulkan device provided"};
    }
    std::unique_ptr<VulkanVDPRenderer> renderer{
        new VulkanVDPRenderer(state, vdp2DebugRenderOptions, vdp2AccessPatternsConfig)};
    util::VoidResult<> result = renderer->Initialize(info);
    if (!result) {
        return result.Error();
    }
    return renderer;
}

// -----------------------------------------------------------------------------
// Configuration

void VulkanVDPRenderer::UpdateEnhancements() {
    m_impl->UpdateEnhancements();
}

// -----------------------------------------------------------------------------
// Basics

bool VulkanVDPRenderer::IsValid() const {
    return true;
}

bool VulkanVDPRenderer::HasFailed() const {
    return m_impl->failed.load(std::memory_order_acquire);
}

void VulkanVDPRenderer::Reset(bool hard) {
    m_impl->Reset();
}

// -----------------------------------------------------------------------------
// Save states

void VulkanVDPRenderer::PreSaveStateSync() {
    m_impl->VDP1PreSaveStateSync();
}

void VulkanVDPRenderer::PostLoadStateSync() {
    m_impl->vdp1.vramDirty.SetAll();
    m_impl->vdp1.fbramDirty.SetAll();
    if (auto result = m_impl->VDP1UploadFBRAM(); !result) {
        devlog::warn<grp::vk_base>("Failed to upload VDP1 FBRAM: {}", result.Error().message);
    }

    m_impl->VDP2CacheAllCRAMColors();
    m_impl->VDP2UpdateEnabledLayers();
    m_impl->vdp2.vramDirty.SetAll();
    ++m_impl->vdp2.cramGeneration;
    ++m_impl->vdp2.layerRenderParamsGeneration;
    ++m_impl->vdp2.composeParamsGeneration;
}

void VulkanVDPRenderer::SaveState(savestate::VDPSaveState::VDPRendererSaveState &state) {
    // Same contents as the software renderer's, so states move between renderers. The software renderer's VRAM fetcher
    // state has no counterpart here and is saved empty.
    state.vdp1State.doubleV = m_impl->vdp1.doubleV;
    // Mesh buffers as downloaded by PreSaveStateSync; zeros when the enhancement is off, as the software renderer
    // keeps them.
    for (size_t alt = 0; alt < 2; ++alt) {
        for (size_t fb = 0; fb < 2; ++fb) {
            if (m_impl->savedMeshFBRAMValid) {
                state.vdp1State.meshFBRAM[alt][fb] = m_impl->savedMeshFBRAM[alt][fb];
            } else {
                state.vdp1State.meshFBRAM[alt][fb].fill(0);
            }
        }
    }
    for (auto &fetchers : state.vramFetchers) {
        for (auto &fetcher : fetchers) {
            fetcher = {};
        }
    }
    state.vcellScrollInc = m_impl->vdpState.regs2.vcellScrollInc;
}

bool VulkanVDPRenderer::ValidateState(const savestate::VDPSaveState::VDPRendererSaveState &state) const {
    return true;
}

void VulkanVDPRenderer::LoadState(const savestate::VDPSaveState::VDPRendererSaveState &state) {
    m_impl->vdp1.doubleV = state.vdp1State.doubleV;
    // Uploaded by PostLoadStateSync
    m_impl->vdp1.pendingMeshFBRAM = state.vdp1State.meshFBRAM;
    m_impl->vdp1.pendingMeshFBRAMValid = true;
    m_impl->vdpState.regs2.vcellScrollInc = state.vcellScrollInc;
}

// -----------------------------------------------------------------------------
// VDP1 memory and register writes

void VulkanVDPRenderer::VDP1WriteVRAM(uint32 address, uint8 value) {
    m_impl->VDP1WriteVRAM(address);
}

void VulkanVDPRenderer::VDP1WriteVRAM(uint32 address, uint16 value) {
    // The address is always word-aligned
    m_impl->VDP1WriteVRAM(address);
}

void VulkanVDPRenderer::VDP1SyncFB() {
    m_impl->VDP1SyncFB();
}

void VulkanVDPRenderer::VDP1DebugSyncFB() {
    m_impl->VDP1DebugSyncFB();
}

void VulkanVDPRenderer::VDP1WriteFB(uint32 address, uint8 value) {
    m_impl->VDP1WriteFB(address, 1);
}

void VulkanVDPRenderer::VDP1WriteFB(uint32 address, uint16 value) {
    m_impl->VDP1WriteFB(address, 2);
}

void VulkanVDPRenderer::VDP1WriteReg(uint32 address, uint16 value) {
    m_impl->VDP1WriteReg();
}

// -------------------------------------------------------------------------
// VDP2 memory and register writes

void VulkanVDPRenderer::VDP2WriteVRAM(uint32 address, uint8 value) {
    m_impl->VDP2WriteVRAM(address);
}

void VulkanVDPRenderer::VDP2WriteVRAM(uint32 address, uint16 value) {
    // The address is always word-aligned
    m_impl->VDP2WriteVRAM(address);
}

void VulkanVDPRenderer::VDP2WriteCRAM(uint32 address, uint8 value) {
    m_impl->VDP2WriteCRAM(address);
}

void VulkanVDPRenderer::VDP2WriteCRAM(uint32 address, uint16 value) {
    // The address is always word-aligned
    m_impl->VDP2WriteCRAM(address);
}

void VulkanVDPRenderer::VDP2WriteReg(uint32 address, uint16 value) {
    m_impl->VDP2WriteReg(address, value);
}

// -----------------------------------------------------------------------------
// Debugger

void VulkanVDPRenderer::UpdateEnabledLayers() {
    m_impl->VDP2UpdateEnabledLayers();
}

// -----------------------------------------------------------------------------
// Utilities

void VulkanVDPRenderer::DumpExtraVDP1Framebuffers(std::ostream &out) const {
    m_impl->VDP1DumpExtraFramebuffers(out);
}

// -----------------------------------------------------------------------------
// Rendering process

void VulkanVDPRenderer::VDP1EraseFramebuffer(uint64 cycles) {
    m_impl->VDP1EraseFramebuffer(cycles);
}

void VulkanVDPRenderer::VDP1SwapFramebuffer() {
    m_impl->VDP1SwapFramebuffer();
    Callbacks.VDP1FramebufferSwap();
}

void VulkanVDPRenderer::VDP1BeginFrame() {
    m_impl->VDP1BeginFrame();
}

void VulkanVDPRenderer::VDP1ExecuteCommand(uint32 cmdAddress, VDP1Command::Control control) {
    m_impl->VDP1ExecuteCommand(cmdAddress, control);
}

void VulkanVDPRenderer::VDP1EndFrame() {
    Callbacks.VDP1DrawFinished();
}

void VulkanVDPRenderer::VDP2SetResolution(uint32 h, uint32 v, bool exclusive) {
    m_impl->VDP2SetResolution(h, v, exclusive);
}

void VulkanVDPRenderer::VDP2SetField(bool odd) {
    // Nothing to do. We're using the main VDP2 state for this.
}

void VulkanVDPRenderer::VDP2LatchTVMD() {
    // Nothing to do. We're using the main VDP2 state for this.
}

void VulkanVDPRenderer::VDP2BeginFrame() {
    m_impl->VDP2BeginFrame();
}

void VulkanVDPRenderer::VDP2RenderLine(uint32 y) {
    m_impl->VDP2RenderLine(y);
}

void VulkanVDPRenderer::VDP2EndFrame() {
    m_impl->VDP2EndFrame();
    Callbacks.VDP2DrawFinished();
}

} // namespace ymir::vdp
