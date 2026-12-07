#pragma once

#include "gfx_context.hpp"

#include <ymir/hw/vdp/renderer/vdp_renderer_hw_vulkan_callbacks.hpp>

#include <optional>

namespace app::gfx {

struct VulkanGraphicsContextSpec;

class VulkanGraphicsContext final : public IGraphicsContext {
    struct Impl;

public:
    static constexpr Backend kBackend = Backend::Vulkan;

    VulkanGraphicsContext(const VulkanGraphicsContextSpec &spec);
    ~VulkanGraphicsContext();

    /// @brief Creates a Vulkan graphics context.
    /// @param[in] spec the backend specifications
    /// @return the graphics context instance or an error message
    static util::ObjectResult<VulkanGraphicsContext> Create(const VulkanGraphicsContextSpec &spec);

    util::VoidResult<> Initialize() override;
    void Shutdown() override;
    bool IsInitialized() const override;

    util::VoidResult<> ResizeFramebuffer(uint32 width, uint32 height) override;

    void ClearScreen(gfx::ColorRGBA color) override;

    bool ImGuiInit() override;
    void ImGuiShutdown() override;
    void ImGuiNewFrame() override;
    void ImGuiRenderFrame() override;

    util::ValueResult<TextureID> CreateTexture(const Texture2DSpec &spec) override;
    void DestroyTexture(TextureID id) override;
    bool IsTextureValid(TextureID id) const override;
    ImTextureID GetImGuiTextureID(TextureID id) const override;
    util::VoidResult<> ResizeTexture(TextureID id, uint32 width, uint32 height) override;
    util::VoidResult<> UpdateTexture(TextureID id, const IRect *rect,
                                     const std::function<void(void *data, size_t pitch)> &fnUpdate) override;
    util::VoidResult<> RenderToTexture(TextureID src, TextureID dst, const FRect &srcRect,
                                       const FRect &dstRect) override;
    util::VoidResult<> DrawTextureRotated(TextureID id, const FRect &srcRect, const FRect &dstRect, double rotAngle,
                                          const FPoint2D *anchorPoint = nullptr) override;

    std::optional<DisplayTextureSpec> AcquireCurrentDisplayOutputTexture() override;
    void ReleaseCurrentDisplayOutputTexture() override;
    void ResetDisplayOutputTextures() override;
    uint32 GetFailedDisplayScale() override;
    util::ValueResult<size_t> DownloadDisplayOutputTexture(void *buffer, size_t size) override;

    util::VoidResult<> SetPresentMode(PresentMode mode) override;

    /// @brief Retrieves the device objects for the Vulkan VDP renderer, if the device supports it.
    std::optional<ymir::vdp::VulkanRendererDeviceInfo> GetVDPRendererDeviceInfo();

    /// @brief Returns the next display output image for the Vulkan VDP renderer to copy a finished frame into.
    /// @param[in] semaphore the renderer's timeline semaphore
    /// @param[in] value the value signaled when the copy is done
    /// @param[in] width the display width
    /// @param[in] height the display height
    /// @return the image, in the shader-read layout
    vk::Image ReserveDisplayOutputTexture(uint32 width, uint32 height, uint32 scale);
    void CompleteDisplayOutputTexture(bool submitted);
    util::ValueResult<PresentResult> Present() override;

private:
    std::unique_ptr<Impl> m_impl;

    bool m_imguiInitialized = false;
};

} // namespace app::gfx
