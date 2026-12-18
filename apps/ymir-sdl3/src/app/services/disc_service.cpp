// Titan contributors modified this file on 2026-12-18 for Titan identity and distribution.
#include "disc_service.hpp"
#include "rom_service.hpp"

#include <app/events/emu_event_factory.hpp>
#include <app/events/gui_event_factory.hpp>

#include <app/imgui_data.hpp>
#include <app/profile.hpp>
#include <app/session.hpp>
#include <app/settings.hpp>
#include <app/shared_context.hpp>

#include <ymir/media/disc.hpp>
#include <ymir/media/loader/playlist_m3u.hpp>
#include <ymir/media/loader/loader.hpp>
#include <ymir/sys/saturn.hpp>
#include <ymir/util/dev_log.hpp>
#include <ymir/ymir.hpp>

#include <SDL3/SDL.h>

#include <fmt/format.h>
#include <fmt/std.h>

#include <imgui.h>

#include <algorithm>
#include <fstream>
#include <mutex>

namespace app::services {

DiscService::DiscService(SharedContext &context, Settings &settings, ShowModalCallback showModal)
    : m_context(context)
    , m_settings(settings)
    , m_showModal(std::move(showModal)) {}

void DiscService::OpenLoadDiscDialog() {
    FileDialogParams params{};
    params.dialogTitle = "Load Sega Saturn disc image";
    params.defaultPath = m_context.state.loadedDiscImagePath;
    params.filters = {
        {.name = "All supported formats (*.ccd, *.chd, *.cue, *.iso, *.mds, *.m3u)", .filters = "ccd;chd;cue;iso;mds;m3u;m3u8"},
        {.name = "Multi-disc playlists (*.m3u)", .filters = "m3u;m3u8"},
        {.name = "All files (*.*)", .filters = "*"}};
    params.userdata = this;
    params.callback = [](void *userdata, const char *const *filelist, int filter) {
        static_cast<DiscService *>(userdata)->ProcessOpenDiscImageFileDialogSelection(filelist, filter);
    };

    m_context.EnqueueEvent(events::gui::OpenFile(std::move(params)));
}

void DiscService::ProcessOpenDiscImageFileDialogSelection(const char *const *filelist, int filter) {
    if (filelist == nullptr) {
        devlog::error<grp::base>("Failed to open file dialog: {}", SDL_GetError());
    } else if (*filelist == nullptr) {
        devlog::info<grp::base>("File dialog cancelled");
    } else {
        // Only one file should be selected
        const char *file = *filelist;
        std::string fileStr = file;
        const std::u8string u8File{fileStr.begin(), fileStr.end()};
        m_context.EnqueueEvent(events::emu::LoadDisc(u8File));
    }
}

bool DiscService::LoadDiscImage(std::filesystem::path path, bool showErrorModal) {
    auto &settings = m_settings;

    // Try to load disc image from specified path
    devlog::info<grp::base>("Loading disc image from {}", path);
    ymir::media::Disc disc{};

    auto showError = [this, path, showErrorModal](std::string message) {
        m_showModal("Error", [this, path, message] {
            ImGui::TextUnformatted(fmt::format("Could not load {} as a game disc image.", path).c_str());
            ImGui::NewLine();
            ImGui::TextUnformatted(message.c_str());
#ifdef __linux__
            // Check if we're running inside Flatpak's sandbox and warn user about filesystem permissions
            if (getenv("FLATPAK_ID") != nullptr) {
                const YmirImGuiData *imguiData = GetYmirImGuiData();
                ImGui::Separator();
                ImGui::PushFont(imguiData->fonts.sansSerif.bold, imguiData->fontSizes.medium);
                ImGui::TextColored(imguiData->colors.notice, "Flatpak restricts access to the filesystem by default.");
                ImGui::TextColored(imguiData->colors.notice,
                                   "You must manually grant Titan permission to access the directory.");
                ImGui::PopFont();
                ImGui::TextUnformatted(
                    "You can ignore this error if you already granted permission to read the files.\n"
                    "In this case, the image is probably invalid or unsupported by Titan.");
                ImGui::NewLine();
                ImGui::TextUnformatted("Learn more about Flatpak's sandbox system:");
                ImGui::Bullet();
                ImGui::TextLinkOpenURL("Flatpak - Sandbox permissions",
                                       R"(https://docs.flatpak.org/en/latest/sandbox-permissions.html)");
                ImGui::Bullet();
                ImGui::TextLinkOpenURL("Flatseal - Filesystem permissions",
                                       R"(https://github.com/tchx84/Flatseal/blob/master/DOCUMENTATION.md#filesystem)");
                ImGui::Bullet();
                ImGui::TextLinkOpenURL(
                    "How to configure Titan using Flatseal",
                    R"(https://github.com/Rabiehw1/Titan/blob/main/TROUBLESHOOTING.md#game-discs-dont-load-with-the-flatpak-release)");
            }
#endif
            ImGui::Separator();
        });
    };

    // An M3U playlist loads its first disc; the playlist path stays the game's identity (recent list, save states,
    // per-game backup memory) so all discs share them
    std::filesystem::path imagePath = path;
    std::vector<std::filesystem::path> playlist;
    if (ymir::media::playlist::IsPlaylistPath(path)) {
        std::string error;
        playlist = ymir::media::playlist::LoadM3U(path, error);
        if (playlist.empty()) {
            devlog::error<grp::media>("{}: {}", path, error);
            if (showErrorModal) {
                showError(error);
            }
            return false;
        }
        imagePath = playlist.front();
        devlog::info<grp::base>("Playlist with {} disc(s); loading {}", playlist.size(), imagePath);
    }

    bool hasErrors = false;
    if (!ymir::media::LoadDisc(imagePath, disc, settings.general.preloadDiscImagesToRAM,
                               [&](ymir::media::MessageType type, std::string message) {
                                   switch (type) {
                                   case ymir::media::MessageType::InvalidFormat:
                                       devlog::trace<grp::media>("{}", message);
                                       break;
                                   case ymir::media::MessageType::Debug:
                                       devlog::trace<grp::media>("{}", message);
                                       break;
                                   case ymir::media::MessageType::Error:
                                       devlog::error<grp::media>("{}", message);
                                       if (showErrorModal) {
                                           hasErrors = true;
                                           showError(message);
                                       }
                                       break;
                                   case ymir::media::MessageType::NotValid:
                                       devlog::error<grp::media>("{}", message);
                                       if (showErrorModal && !hasErrors) {
                                           showError(message);
                                       }
                                       break;
                                   default: break;
                                   }
                               })) {
        devlog::error<grp::base>("Failed to load disc image");
        return false;
    }
    devlog::info<grp::base>("Disc image loaded succesfully");

    // Insert disc into the Saturn drive
    {
        std::unique_lock lock{m_context.locks.disc};
        m_context.saturn.instance->LoadDisc(std::move(disc));
        if (m_context.saturn.GetConfiguration().system.autodetectRegion) {
            settings.system.videoStandard = m_context.saturn.GetConfiguration().system.videoStandard.Get();
            settings.MakeDirty();
        }
    }

    // Load new internal backup memory image if using per-game images
    if (settings.system.internalBackupRAMPerGame) {
        m_context.EnqueueEvent(events::emu::LoadInternalBackupMemory());
    }

    // Update currently loaded disc path
    m_context.state.loadedDiscImagePath = path;
    m_context.state.discPlaylist = std::move(playlist);
    m_context.state.discPlaylistIndex = 0;
    m_context.state.loadedDiscDrivePath.clear();
    session::SetGame(path);

    // Add to recent games list
    if (auto it = std::find(m_context.state.recentDiscs.begin(), m_context.state.recentDiscs.end(), path);
        it != m_context.state.recentDiscs.end()) {
        m_context.state.recentDiscs.erase(it);
    }
    m_context.state.recentDiscs.push_front(path);

    // Limit to 10 entries
    if (m_context.state.recentDiscs.size() > 10) {
        m_context.state.recentDiscs.resize(10);
    }

    SaveRecentDiscs();

    // Load cartridge
    if (settings.cartridge.autoLoadGameCarts) {
        if (auto *romService = m_context.serviceLocator.Get<ROMService>()) {
            romService->LoadRecommendedCartridge();
        }
    } else {
        m_context.EnqueueEvent(events::emu::InsertCartridgeFromSettings());
    }

    m_context.rewindBuffer.Reset();

    if (m_context.paused && settings.general.unpauseOnDiscLoad) {
        m_context.EnqueueEvent(events::emu::SetPaused(false));
    }
    return true;
}

bool DiscService::SwapPlaylistDisc(size_t index) {
    auto &playlist = m_context.state.discPlaylist;
    if (index >= playlist.size()) {
        return false;
    }
    const std::filesystem::path &imagePath = playlist[index];

    ymir::media::Disc disc{};
    std::string lastError;
    if (!ymir::media::LoadDisc(imagePath, disc, m_settings.general.preloadDiscImagesToRAM,
                               [&](ymir::media::MessageType type, std::string message) {
                                   if (type == ymir::media::MessageType::Error ||
                                       type == ymir::media::MessageType::NotValid) {
                                       devlog::error<grp::media>("{}", message);
                                       lastError = std::move(message);
                                   }
                               })) {
        m_context.DisplayMessage(fmt::format("Could not load disc {}: {}", index + 1, lastError));
        return false;
    }

    {
        std::unique_lock lock{m_context.locks.disc};
        auto &saturn = *m_context.saturn.instance;
        // Swap like a player would: open the tray, change the disc, close the tray
        if (!saturn.IsTrayOpen()) {
            saturn.OpenTray();
        }
        saturn.LoadDisc(std::move(disc));
        saturn.CloseTray();
    }
    m_context.state.discPlaylistIndex = index;
    m_context.DisplayMessage(fmt::format("Disc {} of {} inserted", index + 1, playlist.size()));
    return true;
}

void DiscService::LoadRecentDiscs() {
    auto listPath = m_context.profile.GetPath(ProfilePath::PersistentState) / "recent_discs.txt";
    std::ifstream in{listPath};
    if (!in) {
        return;
    }

    m_context.state.recentDiscs.clear();
    while (in) {
        std::string line;
        if (!std::getline(in, line)) {
            break;
        }
        std::u8string u8line{line.begin(), line.end()};
        std::filesystem::path path = u8line;
        if (!path.empty()) {
            m_context.state.recentDiscs.push_back(path);
        }
    }
}

void DiscService::SaveRecentDiscs() {
    auto listPath = m_context.profile.GetPath(ProfilePath::PersistentState) / "recent_discs.txt";
    std::ofstream out{listPath};
    for (auto &path : m_context.state.recentDiscs) {
        std::u8string u8path = path.u8string();
        out << reinterpret_cast<const char *>(u8path.data()) << "\n";
    }
}

} // namespace app::services
