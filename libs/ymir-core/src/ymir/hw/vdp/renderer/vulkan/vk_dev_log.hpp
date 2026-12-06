#pragma once

namespace ymir::vdp {

namespace grp {

    // -------------------------------------------------------------------------
    // Dev log groups

    // Hierarchy:
    //
    // vk_base
    //   vk_upload
    //   vk_vdp1
    //   vk_vdp2

    struct vk_base {
        static constexpr bool enabled = true;
        static constexpr devlog::Level level = devlog::level::debug;
        static constexpr std::string_view name = "VDP-VK";
    };

    struct vk_upload : public vk_base {
        static constexpr std::string_view name = "VDP-VK-Upload";
    };

    struct vk_vdp1 : public vk_base {
        static constexpr std::string_view name = "VDP1-VK";
    };

    struct vk_vdp2 : public vk_base {
        static constexpr std::string_view name = "VDP2-VK";
    };

} // namespace grp

} // namespace ymir::vdp
