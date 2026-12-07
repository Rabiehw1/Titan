#pragma once

#include <ymir/gpu/vulkan/vulkan_api.hpp>

#include <ymir/util/callback.hpp>

#include <ymir/core/types.hpp>

#include <mutex>

namespace ymir::vdp {

/// @brief Vulkan objects the VDP renderer works with. All must belong to the same device, which must have these
/// enabled: Vulkan 1.2 `timelineSemaphore` and `scalarBlockLayout`, `shaderInt64`,
/// `shaderStorageImageExtendedFormats` and the `VK_KHR_push_descriptor` extension.
/// The renderer uses the global `vk` dispatcher (`VULKAN_HPP_DEFAULT_DISPATCHER`), which must be initialized for the
/// device.
struct VulkanRendererDeviceInfo {
    vk::PhysicalDevice physicalDevice;
    vk::Device device;
    /// @brief Index of a queue family with compute support.
    uint32 queueFamilyIndex = 0;
    /// @brief The queue to submit to. May be shared with the frontend.
    vk::Queue queue;
    /// @brief Mutex guarding submissions to the queue when it is shared with other threads. Optional.
    std::mutex *queueMutex = nullptr;
};

/// @brief Type of callback invoked when the Vulkan VDP renderer requests an image to copy the finished output frame
/// into. The returned image (if any) must be a `ymir::vdp::kMaxResH` by `ymir::vdp::kMaxResV` `R8G8B8A8_UNORM` 2D
/// image created with `TRANSFER_DST` and `SAMPLED` usage on the renderer's queue family. It must be in the
/// `SHADER_READ_ONLY_OPTIMAL` layout, which it is left in after the copy. The frontend must not use it until the
/// timeline semaphore reaches the given value.
///
/// @param[in] timeline the renderer's timeline semaphore
/// @param[in] value the semaphore value that signals the end of the copy
/// @param[in] width the current display width
/// @param[in] height the current display height
/// @param[in] scale the internal resolution scale of the frame; the frame occupies (width*scale) by (height*scale)
/// pixels, so the image must be `scale` times larger in each direction than the sizes above
/// @return the image to copy into, or a null handle to omit the copy for this frame
using CBVulkanFrameCopyRequestCallback =
    util::OptionalCallback<vk::Image(vk::Semaphore timeline, uint64 value, uint32 width, uint32 height, uint32 scale)>;

/// @brief Callbacks specific to the Vulkan VDP renderer.
struct VulkanRendererCallbacks {
    CBVulkanFrameCopyRequestCallback FrameCopyRequest;
    /// Completes the frame-copy request after queue submission, even if the copy was skipped.
    util::OptionalCallback<void(bool submitted)> FrameCopySubmitted;
};

} // namespace ymir::vdp
