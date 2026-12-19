// Titan contributors modified this file on 2026-12-18 for Titan release checks.
#include "app.hpp"

#include "actions.hpp"

#include <app/events/emu_event_factory.hpp>
#include <app/events/emu_debug_event_factory.hpp>
#include <app/events/gui_event_factory.hpp>
#include <app/input/input_utils.hpp>
#include <app/ui/widgets/cartridge_widgets.hpp>
#include <app/ui/widgets/system_widgets.hpp>

#include <ymir/media/host_cd.hpp>
#include <ymir/sys/saturn.hpp>

#include <util/std_lib.hpp>

#include <SDL3/SDL.h>
#include <fmt/chrono.h>
#include <fmt/format.h>

#include <mutex>

using namespace ymir;

namespace app {

void App::DrawSettingsCommands(ui::SettingsCategory category, ui::SettingsCommandList &menu) {
    auto &settingsWindow = m_windowManagerService.SettingsWindow();
    auto shortcut = [&](auto action) { return input::ToShortcut(m_context.inputContext, action); };
    auto preference = [&](const char *label, ui::SettingsTab tab) {
        if (menu.Item(label)) {
            settingsWindow.OpenTab(tab);
        }
    };
    auto window = [&](const char *label, auto &target, const char *keys = nullptr) {
        if (menu.Toggle(label, keys, &target.Open) && target.Open) {
            target.RequestFocus();
        }
    };

    switch (category) {
    case ui::SettingsCategory::GameDisc: {
        menu.Group("Disc image");
        if (menu.Item("Load disc image", shortcut(actions::cd_drive::LoadDisc).c_str())) {
            m_discService.OpenLoadDiscDialog();
        }
        if (menu.BeginPage("Recent disc images")) {
            if (m_context.state.recentDiscs.empty()) {
                menu.Text("No recent disc images.");
            } else {
                for (size_t i = 0; const auto &path : m_context.state.recentDiscs) {
                    if (menu.Item(fmt::format("{}##recent{}", path, i).c_str())) {
                        m_context.EnqueueEvent(events::emu::LoadDisc(path));
                    }
                    ++i;
                }
                menu.Group("Manage history");
                if (menu.Item("Clear recent disc images")) {
                    m_context.state.recentDiscs.clear();
                    m_discService.SaveRecentDiscs();
                }
            }
            menu.EndPage();
        }
#if Ymir_FF_HOST_CD_DRIVES
        if (menu.BeginPage("Load from drive")) {
            for (const auto &drive : media::host::GetEnumeratedHostCDDrives()) {
                const char *state;
                switch (drive.driveState) {
                default: [[fallthrough]];
                case media::DriveState::Unknown: state = "Unknown"; break;
                case media::DriveState::TrayOpen: state = "Tray open"; break;
                case media::DriveState::NoDisc: state = "No disc"; break;
                case media::DriveState::MediaPresent: state = "Disc inserted"; break;
                }
                const std::string path = drive.GetDisplayPath();
                if (menu.Item(fmt::format("[{}] {}", path, state).c_str())) {
                    m_context.EnqueueEvent(events::emu::OpenHostDevice(path));
                }
            }
            if (menu.Item("Reenumerate devices")) {
                media::host::EnumerateHostCDDrives();
            }
            menu.EndPage();
        }
#endif
        if (menu.BeginPage("Change disc")) {
            const auto &playlist = m_context.state.discPlaylist;
            for (size_t i = 0; i < playlist.size(); ++i) {
                const auto label = fmt::format("Disc {}: {}##playlist{}", i + 1, playlist[i].filename(), i);
                if (menu.Item(label.c_str(), nullptr, i == m_context.state.discPlaylistIndex)) {
                    m_context.EnqueueEvent(events::emu::RunFunction([i](SharedContext &context) {
                        context.serviceLocator.GetRequired<services::DiscService>().SwapPlaylistDisc(i);
                    }));
                }
            }
            if (menu.Item("Load a different disc image")) {
                m_discService.OpenLoadDiscDialog();
            }
            menu.EndPage();
        }
        if (menu.Item("Open/close tray", shortcut(actions::cd_drive::OpenCloseTray).c_str())) {
            m_context.EnqueueEvent(events::emu::OpenCloseTray());
        }
        if (menu.Item("Eject disc", shortcut(actions::cd_drive::EjectDisc).c_str())) {
            m_context.EnqueueEvent(events::emu::EjectDisc());
        }
        menu.Group("Game session");
        if (menu.Item("Screenshot", shortcut(actions::general::TakeScreenshot).c_str())) {
            m_context.EnqueueEvent(events::gui::TakeScreenshot());
        }
        if (menu.BeginPage("Restart game")) {
            if (menu.Item("Cancel")) settingsWindow.OpenHub();
            if (menu.Item("Confirm restart")) {
                m_context.EnqueueEvent(events::emu::SoftReset());
                settingsWindow.Open = false;
            }
            menu.EndPage();
        }
        if (menu.Item("Resume game")) {
            m_settingsOpenedFromGameMenu = false;
            settingsWindow.Open = false;
            m_context.EnqueueEvent(events::emu::SetPaused(false));
        }
        if (menu.Item(m_options.launchedByArcadia ? "Return to library" : "Exit Titan", "Alt+F4")) {
            SDL_Event quitEvent{.type = SDL_EVENT_QUIT};
            SDL_PushEvent(&quitEvent);
        }
        break;
    }
    case ui::SettingsCategory::Emulation: {
        menu.Group("Session controls");
        if (menu.Item("Pause/resume", shortcut(actions::emu::PauseResume).c_str())) {
            m_context.EnqueueEvent(events::emu::SetPaused(!m_context.paused));
        }
        if (menu.Item("Soft reset", shortcut(actions::sys::SoftReset).c_str())) {
            m_context.EnqueueEvent(events::emu::SoftReset());
        }
        if (menu.Item("Hard reset", shortcut(actions::sys::HardReset).c_str())) {
            m_context.EnqueueEvent(events::emu::HardReset());
        }
        menu.Group("Frame controls");
        const bool rewindEnabled = m_settings.general.enableRewindBuffer;
        if (menu.Item("Forward frame step", shortcut(actions::emu::ForwardFrameStep).c_str())) {
            m_context.EnqueueEvent(events::emu::ForwardFrameStep());
        }
        if (menu.Item("Reverse frame step", shortcut(actions::emu::ReverseFrameStep).c_str(), false, rewindEnabled)) {
            m_context.EnqueueEvent(events::emu::ReverseFrameStep());
        }
        if (menu.Item("Rewind buffer", shortcut(actions::emu::ToggleRewindBuffer).c_str(), rewindEnabled)) {
            ToggleRewindBuffer();
        }
        break;
    }
    case ui::SettingsCategory::Saves: {
        auto slots = [&](bool save) {
            if (menu.BeginPage(save ? "Save state" : "Load state")) {
                const auto currentSlot = m_saveStateService.CurrentSlot();
                for (const auto &slot : m_saveStateService.List()) {
                    const auto index = slot.index;
                    const auto keys = shortcut(save ? actions::save_states::GetSaveStateAction(index)
                                                    : actions::save_states::GetLoadStateAction(index));
                    std::string label;
                    if (!slot.present) {
                        label = fmt::format("{}: (empty)", index + 1);
                    } else {
                        label = fmt::format("{}: {}", index + 1, util::to_local_time(slot.ts));
                        if (slot.backupCount) {
                            label += fmt::format(" ({} {})", slot.backupCount, slot.backupCount == 1 ? "undo" : "undos");
                        }
                    }
                    if (menu.Item(label.c_str(), keys.c_str(), currentSlot == index, save || slot.present)) {
                        if (save) {
                            m_saveStateService.SaveSaveStateSlot(index);
                        } else {
                            m_saveStateService.LoadSaveStateSlot(index);
                        }
                    }
                }
                menu.EndPage();
            }
        };

        menu.Group("Save states");
        slots(true);
        slots(false);
        if (menu.Item("Undo save state", shortcut(actions::save_states::UndoSaveState).c_str(), false,
                      m_saveStateService.GetCurrentSlotBackupStatesCount() > 0)) {
            m_context.EnqueueEvent(events::emu::UndoSaveState());
        }
        if (menu.Item("Undo load state", shortcut(actions::save_states::UndoLoadState).c_str(), false,
                      m_saveStateService.CanUndoLoadState())) {
            m_context.EnqueueEvent(events::emu::UndoLoadState());
        }
        if (menu.Item("Reload save states from disk")) {
            m_saveStateService.LoadSaveStates();
        }
        if (menu.Item("Open save states directory")) {
            std::unique_lock lock{m_context.locks.disc};
            const auto path = m_context.profile.GetPath(ProfilePath::SaveStates) /
                              ToString(m_context.saturn.instance->GetDiscHash());
            lock.unlock();
            SDL_OpenURL(fmt::format("file:///{}", path).c_str());
        }
        if (menu.BeginPage("Clear all save states")) {
            menu.Text("Clear all save states for this game?");
            if (menu.Item("Clear save states")) {
                m_saveStateService.ClearSaveStates();
            }
            menu.EndPage();
        }
        menu.Group("Backup memory & profile");
        window("Manage saves", m_windowManagerService.BackupMemoryManagerWindow());
        if (menu.Item("Open profile directory")) {
            SDL_OpenURL(fmt::format("file:///{}", m_context.profile.GetPath(ProfilePath::Root)).c_str());
        }
        break;
    }
    case ui::SettingsCategory::Video: {
        auto &video = m_settings.video;
        auto fit = [&](uint32 scale = 0) { m_context.EnqueueEvent(events::gui::FitWindowToScreen(scale)); };
        menu.Group("Display");
        preference("Video settings", ui::SettingsTab::Video);
        m_settings.MakeDirty(menu.Toggle("Force integer scaling", nullptr, &video.forceIntegerScaling));
        if (menu.BeginPage("Force aspect ratio")) {
            m_settings.MakeDirty(menu.Toggle("Enable forced aspect ratio", nullptr, &video.forceAspectRatio));
            auto aspect = [&](const char *label, Ratio ratio) {
                if (menu.Item(label, nullptr, video.forcedAspect == ratio)) {
                    video.forcedAspect = ratio;
                    m_settings.MakeDirty();
                }
            };
            aspect("4:3", {4, 3});
            aspect("3:2", {3, 2});
            aspect("16:10", {16, 10});
            aspect("16:9", {16, 9});
            menu.EndPage();
        }
        if (menu.BeginPage("Display rotation")) {
            using Rotation = Settings::Video::DisplayRotation;
            auto rotation = [&](const char *label, Rotation value) {
                if (menu.Item(label, nullptr, video.rotation == value)) {
                    video.rotation = value;
                    m_settings.MakeDirty();
                }
            };
            rotation("Normal", Rotation::Normal);
            rotation("90° CW", Rotation::_90CW);
            rotation("180°", Rotation::_180);
            rotation("90° CCW", Rotation::_90CCW);
            menu.EndPage();
        }
        menu.Group("Window");
        bool fullScreen = video.fullScreen.Get();
        if (menu.Toggle("Full screen", shortcut(actions::general::ToggleFullScreen).c_str(), &fullScreen)) {
            video.fullScreen = fullScreen;
            m_settings.MakeDirty();
        }
        if (menu.Toggle("Auto-fit window to screen", nullptr, &video.autoResizeWindow)) {
            if (video.autoResizeWindow) {
                fit();
            }
            m_settings.MakeDirty();
        }
        if (menu.Item("Fit window to screen", nullptr, false, !video.displayVideoOutputInWindow)) {
            fit();
        }
        m_settings.MakeDirty(menu.Toggle("Remember window geometry", nullptr, &m_settings.gui.rememberWindowGeometry));
        if (menu.BeginPage("View scale")) {
            for (uint32 scale = 1; scale <= 4; ++scale) {
                if (menu.Item(fmt::format("{}x", scale).c_str(), nullptr, false, !fullScreen)) {
                    fit(scale);
                }
            }
            menu.EndPage();
        }
        if (menu.Toggle("Windowed video output", shortcut(actions::general::ToggleWindowedVideoOutput).c_str(),
                        &video.displayVideoOutputInWindow)) {
            fit();
            m_settings.MakeDirty();
        }
        menu.Group("Capture");
        if (menu.Item("Take screenshot", shortcut(actions::general::TakeScreenshot).c_str())) {
            m_context.EnqueueEvent(events::gui::TakeScreenshot());
        }
        if (menu.Item("Open screenshots directory")) {
            SDL_OpenURL(fmt::format("file:///{}", m_context.profile.GetPath(ProfilePath::Screenshots)).c_str());
        }
        break;
    }
    case ui::SettingsCategory::Controllers:
        menu.Group("Input");
        preference("Input settings", ui::SettingsTab::Input);
        preference("Hotkeys", ui::SettingsTab::Hotkeys);
        break;
    case ui::SettingsCategory::Audio:
        menu.Group("Sound");
        preference("Audio settings", ui::SettingsTab::Audio);
        break;
    case ui::SettingsCategory::Hardware:
        menu.Group("Console");
        preference("System settings", ui::SettingsTab::System);
        if (menu.BeginPage("Video standard")) {
            ui::widgets::VideoStandardSelector(m_context);
            menu.EndPage();
        }
        if (menu.BeginPage("Region")) {
            menu.Text("Changing region will hard reset the Saturn.");
            ui::widgets::RegionSelector(m_context);
            menu.EndPage();
        }
        preference("IPL (BIOS)", ui::SettingsTab::IPL);
        preference("CD Block settings", ui::SettingsTab::CDBlock);
        preference("Tweaks", ui::SettingsTab::Tweaks);
        menu.Group("Expansion");
        preference("Cartridge settings", ui::SettingsTab::Cartridge);
        if (menu.BeginPage("Cartridge slot")) {
            ui::widgets::CartridgeInfo(m_context);
            if (menu.Item("Insert backup RAM…")) {
                m_romService.OpenBackupMemoryCartFileDialog();
            }
            if (menu.Item("Insert 8 Mbit DRAM")) {
                m_context.EnqueueEvent(events::emu::Insert8MbitDRAMCartridge());
            }
            if (menu.Item("Insert 32 Mbit DRAM")) {
                m_context.EnqueueEvent(events::emu::Insert32MbitDRAMCartridge());
            }
            if (menu.Item("Insert 48 Mbit DRAM (dev)")) {
                m_context.EnqueueEvent(events::emu::Insert48MbitDRAMCartridge());
            }
            if (menu.Item("Insert 16 Mbit ROM…")) {
                m_romService.OpenROMCartFileDialog();
            }
            if (menu.Item("Remove cartridge")) {
                m_context.EnqueueEvent(events::emu::RemoveCartridge());
            }
            menu.EndPage();
        }
        break;
    case ui::SettingsCategory::Debugger: {
        menu.Group("Diagnostics");
        window("System state", m_windowManagerService.SystemStateWindow());
        if (menu.Item("Copy disc hash")) {
            std::unique_lock lock{m_context.locks.disc};
            const std::string hash = ToString(m_context.saturn.instance->GetDiscHash());
            lock.unlock();
            SDL_SetClipboardText(hash.c_str());
        }
        bool debugTrace = m_context.saturn.instance->IsDebugTracingEnabled();
        if (menu.Toggle("Enable tracing", shortcut(actions::dbg::ToggleDebugTrace).c_str(), &debugTrace)) {
            m_context.EnqueueEvent(events::emu::SetDebugTrace(debugTrace));
        }
        window("Debug output", m_windowManagerService.DebugOutputWindow());
        if (menu.Item("Open memory viewer")) {
            m_windowManagerService.OpenMemoryViewer();
        }
        if (menu.BeginPage("Memory viewers")) {
            for (auto &viewer : m_windowManagerService.MemoryViewerWindows()) {
                window(fmt::format("Memory viewer #{}", viewer.Index() + 1).c_str(), viewer);
            }
            menu.EndPage();
        }
        if (menu.Item("Dump all memory", shortcut(actions::dbg::DumpMemory).c_str())) {
            m_context.EnqueueEvent(events::emu::DumpMemory());
        }
        menu.Group("Saturn components");
        auto sh2 = [&](const char *name, ui::SH2WindowSet &set) {
            if (menu.BeginPage(name)) {
                menu.Group("Processor");
                window("Debugger", set.debugger);
                window("Breakpoints", set.breakpoints);
                window("Watchpoints", set.watchpoints);
                window("Interrupts", set.interrupts);
                window("Interrupt trace", set.interruptTrace);
                window("Exception vectors", set.exceptionVectors);
                menu.Group("Hardware units");
                window("Cache", set.cache);
                window("Division unit (DIVU)", set.divisionUnit);
                window("Timers (FRT and WDT)", set.timers);
                window("Power module", set.power);
                window("DMA Controller (DMAC)", set.dmaController);
                window("DMA Controller trace", set.dmaControllerTrace);
                menu.EndPage();
            }
        };
        sh2("Master SH2", m_windowManagerService.MasterSH2WindowSet());
        sh2("Slave SH2", m_windowManagerService.SlaveSH2WindowSet());
        if (menu.BeginPage("SCU")) {
            auto &set = m_windowManagerService.SCUWindowSet();
            window("Registers", set.regs);
            window("DSP", set.dsp);
            window("DMA", set.dma);
            window("DMA trace", set.dmaTrace);
            window("Interrupt trace", set.intrTrace);
            menu.EndPage();
        }
        if (menu.BeginPage("SCSP")) {
            auto &set = m_windowManagerService.SCSPWindowSet();
            window("Output", set.output);
            window("Slots", set.slots);
            window("KYONEX trace", set.kyonexTrace);
            menu.EndPage();
        }
        if (menu.BeginPage("VDP")) {
            auto &set = m_windowManagerService.VDPWindowSet();
            if (menu.BeginPage("Layer visibility")) {
                window("Layer visibility window", set.vdp2LayerVisibility);
                auto layer = [&](const char *name, vdp::Layer id) {
                    bool enabled = m_context.saturn.GetVDP().IsLayerEnabled(id);
                    if (menu.Toggle(name, nullptr, &enabled)) {
                        m_context.EnqueueEvent(events::emu::debug::SetLayerEnabled(id, enabled));
                    }
                };
                layer("Sprite", vdp::Layer::Sprite);
                layer("RBG0", vdp::Layer::RBG0);
                layer("NBG0/RBG1", vdp::Layer::NBG0_RBG1);
                layer("NBG1/EXBG", vdp::Layer::NBG1_EXBG);
                layer("NBG2", vdp::Layer::NBG2);
                layer("NBG3", vdp::Layer::NBG3);
                menu.EndPage();
            }
            menu.Group("VDP1");
            window("VDP1 registers", set.vdp1Regs);
            menu.Group("VDP2");
            window("VDP2 registers", set.vdp2Regs);
            window("Background layer parameters", set.vdp2BGLayerParams);
            window("Sprite layer parameters", set.vdp2SpriteLayerParams);
            window("Window parameters", set.vdp2WindowParams);
            window("Color calculation parameters", set.vdp2ColorCalcParams);
            window("Debug overlay", set.vdp2DebugOverlay);
            window("VRAM access patterns", set.vdp2VRAMAccessPatterns);
            window("Color RAM palette", set.vdp2CRAM);
            menu.EndPage();
        }
        if (menu.BeginPage("CD Block")) {
            auto &set = m_windowManagerService.CDBlockWindowSet();
            menu.Group("High-level emulation");
            window("Command trace", set.cmdTrace);
            window("Filters", set.filters);
            window("Partitions", set.partitions);
            menu.Group("Low-level emulation");
            window("CD drive state trace", set.driveStateTrace);
            window("YGR command trace", set.ygrCmdTrace);
            menu.EndPage();
        }
        break;
    }
    case ui::SettingsCategory::General:
        menu.Group("Preferences");
        preference("General settings", ui::SettingsTab::General);
        preference("GUI settings", ui::SettingsTab::GUI);
        menu.Group("Support");
        if (menu.Item("Open welcome window")) {
            m_windowManagerService.OpenWelcomeModal(false);
        }
#if Ymir_ENABLE_UPDATE_CHECKS
        if (menu.Item("Check for updates")) {
            m_updateCheckerService.CheckForUpdates(true);
        }
#endif
        window("Show message history", m_windowManagerService.MessageHistoryWindow(),
               shortcut(actions::general::ShowMessageHistory).c_str());
        window("About Titan", m_windowManagerService.AboutWindow());
#if Ymir_ENABLE_IMGUI_DEMO
        menu.Group("Developer builds");
        menu.Toggle("ImGui demo window", nullptr, &m_showImGuiDemoWindow);
#endif
        break;
    }
}

} // namespace app
