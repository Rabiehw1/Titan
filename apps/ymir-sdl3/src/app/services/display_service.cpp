// Titan contributors modified this file on 2026-12-20 for Arcadia TV.
#include "display_service.hpp"
#include "../arcadia_tv.h"

#include <app/imgui_data.hpp>
#include <app/profile.hpp>
#include <app/settings.hpp>
#include <app/shared_context.hpp>

#include <app/ui/fonts/IconsMaterialSymbols.h>

#include <ymir/util/dev_log.hpp>
#include <ymir/util/scope_guard.hpp>

#include <SDL3/SDL.h>

#include <backends/imgui_impl_sdl3.h>
#include <backends/imgui_impl_sdlrenderer3.h>

#include <cmrc/cmrc.hpp>

#include <imgui.h>

#include <algorithm>
#include <fstream>
#include <numbers>
#include <span>
#include <string_view>
#include <vector>

CMRC_DECLARE(Ymir_sdl3_rc);

namespace app::services {

DisplayService::DisplayService(SharedContext &context, Settings &settings)
    : m_context(context)
    , m_settings(settings) {}

namespace {

    float LogicalUIScale(SDL_Window *window) {
        // ImGui handles Retina via DisplayFramebufferScale
#if defined(__APPLE__)
        (void)window;
        return 1.0f;
#else
        const SDL_DisplayID display = window != nullptr ? SDL_GetDisplayForWindow(window) : SDL_GetPrimaryDisplay();
        const float contentScale = SDL_GetDisplayContentScale(display);
        return contentScale > 0.0f ? contentScale : 1.0f;
#endif
    }

} // namespace

void DisplayService::RescaleUI() {
    const auto &settings = m_settings;
    float displayScale = LogicalUIScale(m_context.screen.window);
    if (settings.gui.overrideUIScale) {
        displayScale = settings.gui.uiScale;
    }
    devlog::info<grp::base>("Window DPI scaling: {:.1f}%", displayScale * 100.0f);

    YmirImGuiData *imguiData = GetYmirImGuiData();
    imguiData->displayScale = displayScale;
    devlog::info<grp::base>("UI scaling set to {:.1f}%", imguiData->displayScale * 100.0f);
    ReloadStyle(imguiData->displayScale);
}

void DisplayService::ReloadStyle(float displayScale) {
    // Create a new style from scratch because ImGuiStyle::ScaleAllSizes(...) multiplies and rounds existing values,
    // causing successive display scale changes to accumulate error and scaling from previous changes.

    ImGuiStyle style{};

    // Orbit theme: deep space panels, ice text and Titan-haze amber as the one accent.
    // Spacing and rounding are a little looser than ImGui's defaults for a calmer, app-like feel.
    style.WindowPadding = ImVec2(10, 10);
    style.FramePadding = ImVec2(8, 5);
    style.ItemSpacing = ImVec2(8, 6);
    style.ItemInnerSpacing = ImVec2(6, 4);
    style.TouchExtraPadding = ImVec2(0, 0);
    style.IndentSpacing = 21.0f;
    style.ScrollbarSize = 12.0f;
    style.GrabMinSize = 12.0f;
    style.WindowBorderSize = 1.0f * displayScale;
    style.ChildBorderSize = 1.0f * displayScale;
    style.PopupBorderSize = 1.0f * displayScale;
    style.FrameBorderSize = 1.0f * displayScale;
    style.WindowRounding = 10.0f;
    style.ChildRounding = 8.0f;
    style.FrameRounding = 6.0f;
    style.PopupRounding = 8.0f;
    style.ScrollbarRounding = 6.0f;
    style.GrabRounding = 6.0f;
    style.TabBorderSize = 0.0f * displayScale;
    style.TabBarBorderSize = 1.0f * displayScale;
    style.TabBarOverlineSize = 2.0f;
    style.TabCloseButtonMinWidthSelected = -1.0f;
    style.TabCloseButtonMinWidthUnselected = 0.0f;
    style.TabRounding = 6.0f;
    style.CellPadding = ImVec2(6, 3);
    style.TableAngledHeadersAngle = 50.0f * (2.0f * std::numbers::pi / 360.0f);
    style.TableAngledHeadersTextAlign = ImVec2(0.50f, 0.00f);
    style.WindowTitleAlign = ImVec2(0.00f, 0.50f);
    style.WindowBorderHoverPadding = 5.0f;
    style.WindowMenuButtonPosition = ImGuiDir_None;
    style.ColorButtonPosition = ImGuiDir_Right;
    style.ButtonTextAlign = ImVec2(0.50f, 0.50f);
    style.SelectableTextAlign = ImVec2(0.00f, 0.00f);
    style.SeparatorTextBorderSize = 1.0f * displayScale;
    style.SeparatorTextPadding = ImVec2(21, 4);
    style.LogSliderDeadzone = 4.0f;
    style.ImageBorderSize = 0.0f;
    style.DockingSeparatorSize = 2.0f;
    style.DisplayWindowPadding = ImVec2(21, 21);
    style.DisplaySafeAreaPadding = ImVec2(3, 3);
    style.ScaleAllSizes(displayScale);
    style.FontScaleMain = displayScale;

    // Orbit palette (sRGB): Void #0E0F14, Chrome #12131A, Panel #171922, Line #2A2D3A, Lift #323646,
    // Ice #ECEDF2, Muted #A3A7B5, Haze #F2A93B, Haze light #FFC56B
    const auto rgb = [](uint32 hex, float a = 1.0f) {
        return ImVec4(((hex >> 16) & 0xFF) / 255.0f, ((hex >> 8) & 0xFF) / 255.0f, (hex & 0xFF) / 255.0f, a);
    };
    const ImVec4 voidBg = rgb(0x0E0F14);
    const ImVec4 chrome = rgb(0x12131A);
    const ImVec4 panel = rgb(0x171922);
    const ImVec4 line = rgb(0x2A2D3A);
    const ImVec4 lift = rgb(0x323646);
    const ImVec4 ice = rgb(0xECEDF2);
    const ImVec4 haze = rgb(0xF2A93B);
    const ImVec4 hazeLight = rgb(0xFFC56B);

    ImVec4 *colors = style.Colors;
    colors[ImGuiCol_Text] = ice;
    colors[ImGuiCol_TextDisabled] = rgb(0x8B8FA0);
    colors[ImGuiCol_WindowBg] = rgb(0x171922, 0.97f);
    colors[ImGuiCol_ChildBg] = rgb(0x0E0F14, 0.45f);
    colors[ImGuiCol_PopupBg] = rgb(0x12131A, 0.98f);
    colors[ImGuiCol_Border] = line;
    colors[ImGuiCol_BorderShadow] = ImVec4(0, 0, 0, 0);
    colors[ImGuiCol_FrameBg] = voidBg;
    colors[ImGuiCol_FrameBgHovered] = rgb(0x1E2130);
    colors[ImGuiCol_FrameBgActive] = lift;
    colors[ImGuiCol_TitleBg] = chrome;
    colors[ImGuiCol_TitleBgActive] = chrome;
    colors[ImGuiCol_TitleBgCollapsed] = rgb(0x12131A, 0.75f);
    colors[ImGuiCol_MenuBarBg] = chrome;
    colors[ImGuiCol_ScrollbarBg] = ImVec4(0, 0, 0, 0);
    colors[ImGuiCol_ScrollbarGrab] = line;
    colors[ImGuiCol_ScrollbarGrabHovered] = lift;
    colors[ImGuiCol_ScrollbarGrabActive] = rgb(0x4A4F63);
    colors[ImGuiCol_CheckMark] = haze;
    colors[ImGuiCol_CheckboxSelectedBg] = rgb(0xF2A93B, 0.25f);
    colors[ImGuiCol_SliderGrab] = haze;
    colors[ImGuiCol_SliderGrabActive] = hazeLight;
    colors[ImGuiCol_Button] = rgb(0x2A2D3A, 0.70f);
    colors[ImGuiCol_ButtonHovered] = lift;
    colors[ImGuiCol_ButtonActive] = rgb(0xF2A93B, 0.55f);
    colors[ImGuiCol_Header] = rgb(0xF2A93B, 0.18f);
    colors[ImGuiCol_HeaderHovered] = rgb(0xF2A93B, 0.30f);
    colors[ImGuiCol_HeaderActive] = rgb(0xF2A93B, 0.45f);
    colors[ImGuiCol_Separator] = line;
    colors[ImGuiCol_SeparatorHovered] = rgb(0xF2A93B, 0.60f);
    colors[ImGuiCol_SeparatorActive] = haze;
    colors[ImGuiCol_ResizeGrip] = rgb(0xF2A93B, 0.15f);
    colors[ImGuiCol_ResizeGripHovered] = rgb(0xF2A93B, 0.55f);
    colors[ImGuiCol_ResizeGripActive] = haze;
    colors[ImGuiCol_InputTextCursor] = haze;
    colors[ImGuiCol_TabHovered] = lift;
    colors[ImGuiCol_Tab] = chrome;
    colors[ImGuiCol_TabSelected] = rgb(0x22252F);
    colors[ImGuiCol_TabSelectedOverline] = haze;
    colors[ImGuiCol_TabDimmed] = chrome;
    colors[ImGuiCol_TabDimmedSelected] = rgb(0x1C1E27);
    colors[ImGuiCol_TabDimmedSelectedOverline] = rgb(0xF2A93B, 0.0f);
    colors[ImGuiCol_DockingPreview] = rgb(0xF2A93B, 0.55f);
    colors[ImGuiCol_DockingEmptyBg] = voidBg;
    colors[ImGuiCol_PlotLines] = rgb(0xA3A7B5);
    colors[ImGuiCol_PlotLinesHovered] = hazeLight;
    colors[ImGuiCol_PlotHistogram] = haze;
    colors[ImGuiCol_PlotHistogramHovered] = hazeLight;
    colors[ImGuiCol_TableHeaderBg] = chrome;
    colors[ImGuiCol_TableBorderStrong] = line;
    colors[ImGuiCol_TableBorderLight] = rgb(0x22252F);
    colors[ImGuiCol_TableRowBg] = ImVec4(0, 0, 0, 0);
    colors[ImGuiCol_TableRowBgAlt] = rgb(0xFFFFFF, 0.03f);
    colors[ImGuiCol_TextLink] = haze;
    colors[ImGuiCol_TextSelectedBg] = rgb(0xF2A93B, 0.35f);
    colors[ImGuiCol_TreeLines] = line;
    colors[ImGuiCol_DragDropTarget] = hazeLight;
    colors[ImGuiCol_DragDropTargetBg] = ImVec4(0, 0, 0, 0);
    colors[ImGuiCol_UnsavedMarker] = haze;
    colors[ImGuiCol_NavCursor] = haze;
    colors[ImGuiCol_NavWindowingHighlight] = rgb(0xECEDF2, 0.70f);
    colors[ImGuiCol_NavWindowingDimBg] = rgb(0x0E0F14, 0.60f);
    colors[ImGuiCol_ModalWindowDimBg] = rgb(0x0E0F14, 0.70f);
    (void)panel;

    ImGui::GetStyle() = style;
}

void DisplayService::LoadFonts() {
    YmirImGuiData *imguiData = GetYmirImGuiData();
    ImGuiIO &io = ImGui::GetIO();
    ImGuiStyle &style = ImGui::GetStyle();

    style.FontSizeBase = 16.0f;

    // cmrc keeps the embedded font buffers alive for the lifetime of the application.
    ImFontConfig config;
    config.FontDataOwnedByAtlas = false;
    static constexpr ImWchar iconsRanges[] = {ICON_MIN_MS, ICON_MAX_16_MS, 0};

    auto embedfs = cmrc::Ymir_sdl3_rc::get_filesystem();

    io.Fonts->Clear();

    auto loadFont = [&](std::string_view name, const char *path, bool includeIcons) {
        std::span configName{config.Name};
        std::fill(configName.begin(), configName.end(), '\0');
        name = name.substr(0, configName.size());
        std::copy(name.begin(), name.end(), configName.begin());

        cmrc::file file = embedfs.open(path);

        // ImGui uses the first matching glyph. Inter has private alternates at Material Symbols codepoints.
        ImFontConfig textConfig = config;
        textConfig.GlyphExcludeRanges = includeIcons ? iconsRanges : nullptr;
        ImFont *font = io.Fonts->AddFontFromMemoryTTF((void *)file.begin(), file.size(), style.FontSizeBase, &textConfig);
        IM_ASSERT(font != nullptr);
        if (includeIcons) {
            cmrc::file iconFile = embedfs.open("fonts/MaterialSymbolsOutlined_Filled-Regular.ttf");

            ImFontConfig iconsConfig;
            iconsConfig.FontDataOwnedByAtlas = false;
            iconsConfig.MergeMode = true;
            iconsConfig.PixelSnapH = true;
            iconsConfig.GlyphMinAdvanceX = 20.0f;
            iconsConfig.GlyphOffset.y = 4.0f;
            font = io.Fonts->AddFontFromMemoryTTF((void *)iconFile.begin(), iconFile.size(), 20.0f, &iconsConfig,
                                                  iconsRanges);
        }
        return font;
    };

    auto mergeFont = [&](const char *path) {
        ImFontConfig mergeConfig = config;
        mergeConfig.MergeMode = true;

        cmrc::file file = embedfs.open(path);

        ImFont *font =
            io.Fonts->AddFontFromMemoryTTF((void *)file.begin(), file.size(), style.FontSizeBase, &mergeConfig);
        IM_ASSERT(font != nullptr);
        return font;
    };

    imguiData->fonts.sansSerif.regular = loadFont("Inter Medium", "fonts/Inter-Medium.ttf", true);
    imguiData->fonts.sansSerif.regular = mergeFont("fonts/MPLUSU-Ymir-Bold.ttf");
    imguiData->fonts.sansSerif.bold = loadFont("Inter SemiBold", "fonts/Inter-SemiBold.ttf", true);
    imguiData->fonts.sansSerif.bold = mergeFont("fonts/MPLUSU-Ymir-ExtraBold.ttf");

    imguiData->fonts.monospace.regular = loadFont("SplineSansMono Medium", "fonts/SplineSansMono-Medium.ttf", false);
    imguiData->fonts.monospace.regular = mergeFont("fonts/MPLUSU-Ymir-Bold.ttf");
    imguiData->fonts.monospace.bold = loadFont("SplineSansMono Bold", "fonts/SplineSansMono-Bold.ttf", false);
    imguiData->fonts.monospace.bold = mergeFont("fonts/MPLUSU-Ymir-ExtraBold.ttf");

    imguiData->fonts.display = loadFont("Space Grotesk Bold", "fonts/SpaceGrotesk-Bold.ttf", false);

    io.FontDefault = imguiData->fonts.sansSerif.regular;
}

void DisplayService::OnDisplayAdded(SDL_DisplayID id) {
    auto &info = m_context.display.list[id];
    info.name = SDL_GetDisplayName(id);
    SDL_GetDisplayBounds(id, &info.bounds);
    info.modes.clear();

    devlog::info<grp::base>("Display {} ({}) added", id, info.name);

    int modeCount = 0;
    SDL_DisplayMode **modes = SDL_GetFullscreenDisplayModes(id, &modeCount);
    if (modes != nullptr) {
        util::ScopeGuard sgFreeModes{[&] { SDL_free(modes); }};

        info.modes.reserve(modeCount);
        for (SDL_DisplayMode **currMode = modes; *currMode != nullptr; ++currMode) {
            auto &mode = info.modes.emplace_back();
            mode.width = (*currMode)->w;
            mode.height = (*currMode)->h;
            mode.pixelFormat = (*currMode)->format;
            mode.refreshRate = (*currMode)->refresh_rate;
            mode.pixelDensity = (*currMode)->pixel_density;
        }
    }
}

void DisplayService::OnDisplayRemoved(SDL_DisplayID id) {
    if (auto it = m_context.display.list.find(id); it != m_context.display.list.end()) {
        devlog::info<grp::base>("Display {} ({}) removed", id, it->second.name);
        m_context.display.list.erase(it);
    } else {
        devlog::info<grp::base>("Display {} removed", id);
    }
}

void DisplayService::ApplyFullscreenMode() const {
#ifdef _WIN32
    if (GetEnvironmentVariableW(L"ARCADIA_PRIVATE_TV", nullptr, 0)) return;
#endif
    SDL_Window *window = m_context.screen.window;
    SDL_DisplayID displayID = m_context.GetSelectedDisplay();
    const auto &settings = m_settings;
    const auto &mode = settings.video.fullScreenMode;
    const bool borderless = arcadia_tv::active() || settings.video.borderlessFullScreen;
    SDL_DisplayMode closest;
    if (!borderless && !mode.IsValid()) {
        // Use desktop resolution
        const SDL_DisplayMode *desktopMode = SDL_GetDesktopDisplayMode(displayID);
        SDL_SetWindowFullscreenMode(window, desktopMode);
    } else if (!borderless && SDL_GetClosestFullscreenDisplayMode(displayID, mode.width, mode.height, mode.refreshRate,
                                                                  true, &closest)) {
        // Use exclusive display mode if found
        SDL_SetWindowFullscreenMode(window, &closest);
    } else {
        // Use borderless full screen mode, or fallback to borderless if no valid exclusive mode found
        if (settings.video.fullScreen && SDL_GetDisplayForWindow(window) != displayID) {
            // Move window to new display if in fullscreen mode
            SDL_Rect bounds;
            SDL_GetDisplayBounds(displayID, &bounds);
            SDL_SetWindowPosition(window, bounds.x, bounds.y);
            SDL_SetWindowSize(window, bounds.w, bounds.h);
        }
        SDL_SetWindowFullscreenMode(window, nullptr);
    }
    SDL_SyncWindow(window);
}

void DisplayService::PersistWindowGeometry() {
    const auto &settings = m_settings;
    if (!arcadia_tv::active() && settings.gui.rememberWindowGeometry && !settings.video.fullScreen) {
        int wx, wy, ww, wh;
        const bool posOK = SDL_GetWindowPosition(m_context.screen.window, &wx, &wy);
        const bool sizeOK = SDL_GetWindowSize(m_context.screen.window, &ww, &wh);
        if (posOK && sizeOK) {
            std::ofstream out{m_context.profile.GetPath(ProfilePath::PersistentState) / "window.txt"};
            out << fmt::format("{} {} {} {}", wx, wy, ww, wh);
        }
    }
}

} // namespace app::services
