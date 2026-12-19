#pragma once

#include <app/ui/defs/settings_defs.hpp>

#include <app/ui/window_base.hpp>

#include <app/ui/views/settings/audio_settings_view.hpp>
#include <app/ui/views/settings/cartridge_settings_view.hpp>
#include <app/ui/views/settings/cdblock_settings_view.hpp>
#include <app/ui/views/settings/general_settings_view.hpp>
#include <app/ui/views/settings/gui_settings_view.hpp>
#include <app/ui/views/settings/hotkeys_settings_view.hpp>
#include <app/ui/views/settings/input_settings_view.hpp>
#include <app/ui/views/settings/ipl_settings_view.hpp>
#include <app/ui/views/settings/system_settings_view.hpp>
#include <app/ui/views/settings/tweaks_settings_view.hpp>
#include <app/ui/views/settings/video_settings_view.hpp>

#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace app::ui {

class SettingsCommandList {
public:
    explicit SettingsCommandList(const std::vector<std::string> &path, bool focusFirstItem);
    ~SettingsCommandList();

    void Group(const char *label);
    void Text(const char *text);
    bool Item(const char *label, const char *shortcut = nullptr, bool selected = false, bool enabled = true);
    bool Toggle(const char *label, const char *shortcut, bool *value, bool enabled = true);
    bool BeginPage(const char *label);
    void EndPage();

    std::string TakeNextPage() { return std::move(m_nextPage); }

private:
    bool Visible() const { return m_depth == m_path.size(); }
    void EndGrid();
    bool Tile(const char *label, const char *shortcut, const char *hint, bool selected, bool enabled);

    const std::vector<std::string> &m_path;
    size_t m_depth = 0;
    int m_gridIndex = 0;
    bool m_gridOpen = false;
    bool m_focusFirstItem;
    std::string m_nextPage;
};

class SettingsWindow : public WindowBase {
public:
    using DrawCommands = std::function<void(SettingsCategory, SettingsCommandList &)>;

    SettingsWindow(SharedContext &context, DrawCommands drawCommands);

    void OpenHub();
    void OpenLoadSlots();
    void SetMenuArtwork(ImTextureID texture) { m_menuArtwork = texture; }
    void SetLibraryExit(bool value) { m_libraryExit = value; }
    void OpenTab(SettingsTab tab);
    bool HasFocus() const { return Open && m_hasFocus; }

protected:
    void PrepareWindow() override;
    void DrawContents() override;

private:
    void DrawCategories(float width, float height);
    void DrawPage(float height);
    void DrawPreferences();
    void GoBack();

    DrawCommands m_drawCommands;
    SettingsCategory m_category = SettingsCategory::GameDisc;
    SettingsTab m_selectedTab = SettingsTab::None;
    std::vector<std::string> m_commandPath;
    ImTextureID m_menuArtwork{};
    bool m_libraryExit = false;
    bool m_focusCategory = false;
    bool m_focusPage = false;
    bool m_hasFocus = false;

    GeneralSettingsView m_generalSettingsView;
    GUISettingsView m_guiSettingsView;
    HotkeysSettingsView m_hotkeysSettingsView;
    SystemSettingsView m_systemSettingsView;
    IPLSettingsView m_iplSettingsView;
    InputSettingsView m_inputSettingsView;
    VideoSettingsView m_videoSettingsView;
    AudioSettingsView m_audioSettingsView;
    CartridgeSettingsView m_cartSettingsView;
    CDBlockSettingsView m_cdblockSettingsView;
    TweaksSettingsView m_tweaksSettingsView;
};

} // namespace app::ui
