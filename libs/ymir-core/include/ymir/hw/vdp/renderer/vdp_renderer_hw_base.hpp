#pragma once

#include <ymir/hw/vdp/renderer/vdp_renderer_base.hpp>

namespace ymir::vdp {

/// @brief Base type for all hardware renderers.
/// Defines some hardware rendere specific features and functions.
class HardwareVDPRendererBase : public IVDPRenderer {
public:
    HardwareVDPRendererBase(VDPRendererType type)
        : IVDPRenderer(type) {}

    virtual ~HardwareVDPRendererBase() = default;

    // -------------------------------------------------------------------------
    // Basics

    bool IsHardwareRenderer() const override {
        return true;
    }

    /// @brief Whether the renderer hit an error it cannot recover from (lost device, failed submission or upload).
    /// The frontend should switch to the software renderer. Thread-safe.
    virtual bool HasFailed() const {
        return false;
    }

    // -------------------------------------------------------------------------
    // Type casting and information

    HardwareVDPRendererBase *AsHardwareRenderer() override {
        return this;
    }
};

} // namespace ymir::vdp
