#include "settings_window.hpp"

#include <app/imgui_data.hpp>

#include <algorithm>
#include <array>
#include <string_view>
#include <utility>

#include <app/console_menu.h>

namespace app::ui {

namespace {

struct Category {
    SettingsCategory id;
    const char *label;
};

constexpr std::array kCategories{
    Category{SettingsCategory::GameDisc, "Game & disc"},
    Category{SettingsCategory::Emulation, "Emulation"},
    Category{SettingsCategory::Saves, "Saves & storage"},
    Category{SettingsCategory::Video, "Video & window"},
    Category{SettingsCategory::Controllers, "Controllers & hotkeys"},
    Category{SettingsCategory::Audio, "Audio"},
    Category{SettingsCategory::Hardware, "Saturn hardware"},
    Category{SettingsCategory::Debugger, "Tools & debugger"},
    Category{SettingsCategory::General, "General & help"},
};

SettingsCategory CategoryFor(SettingsTab tab) {
    switch (tab) {
    case SettingsTab::Input:
    case SettingsTab::Hotkeys: return SettingsCategory::Controllers;
    case SettingsTab::Video: return SettingsCategory::Video;
    case SettingsTab::Audio: return SettingsCategory::Audio;
    case SettingsTab::System:
    case SettingsTab::IPL:
    case SettingsTab::Cartridge:
    case SettingsTab::CDBlock:
    case SettingsTab::Tweaks: return SettingsCategory::Hardware;
    case SettingsTab::General:
    case SettingsTab::GUI: return SettingsCategory::General;
    case SettingsTab::None: return SettingsCategory::GameDisc;
    }
    return SettingsCategory::GameDisc;
}

} // namespace

SettingsCommandList::SettingsCommandList(const std::vector<std::string> &path, bool focusFirstItem)
    : m_path(path)
    , m_focusFirstItem(focusFirstItem) {}

SettingsCommandList::~SettingsCommandList() {
    EndGrid();
}

void SettingsCommandList::EndGrid() {
    if (m_gridOpen) {
        ImGui::EndTable();
        m_gridOpen = false;
    }
}

void SettingsCommandList::Group(const char *label) {
    if (Visible()) {
        EndGrid();
        ImGui::Spacing();
        ImGui::SeparatorText(label);
    }
}

void SettingsCommandList::Text(const char *text) {
    if (Visible()) {
        EndGrid();
        ImGui::TextWrapped("%s", text);
    }
}

bool SettingsCommandList::Tile(const char *label, const char *shortcut, const char *hint, bool selected, bool enabled) {
    if (!Visible()) {
        return false;
    }
    if (!m_gridOpen) {
        const int columns = ImGui::GetContentRegionAvail().x >= 28.0f * ImGui::GetFontSize() ? 2 : 1;
        const std::string id = "commands" + std::to_string(m_gridIndex++);
        m_gridOpen = ImGui::BeginTable(id.c_str(), columns, ImGuiTableFlags_SizingStretchSame);
        if (!m_gridOpen) {
            return false;
        }
    }
    ImGui::TableNextColumn();
    const float width = ImGui::GetContentRegionAvail().x;
    const auto &style = ImGui::GetStyle();
    const bool clipped = ImGui::CalcTextSize(label, nullptr, true).x + 2 * style.FramePadding.x > width;
    if (m_focusFirstItem && enabled) {
        ImGui::SetKeyboardFocusHere();
        m_focusFirstItem = false;
    }
    if (selected) {
        ImGui::PushStyleColor(ImGuiCol_Button, style.Colors[ImGuiCol_Header]);
    }
    ImGui::BeginDisabled(!enabled);
    const bool pressed = ImGui::Button(label, ImVec2(width, ImGui::GetFrameHeight() * 1.45f));
    ImGui::EndDisabled();
    if (selected) {
        ImGui::PopStyleColor();
    }
    if (((clipped || (shortcut && *shortcut) || hint) && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) ||
        (clipped && ImGui::IsItemFocused())) {
        const auto text = std::string_view(label).substr(0, std::string_view(label).find("##"));
        ImGui::SetTooltip("%.*s%s%s%s%s", static_cast<int>(text.size()), text.data(), shortcut && *shortcut ? "\n" : "",
                          shortcut ? shortcut : "", hint ? "\n" : "", hint ? hint : "");
    }
    return pressed;
}

bool SettingsCommandList::Item(const char *label, const char *shortcut, bool selected, bool enabled) {
    return Tile(label, shortcut, nullptr, selected, enabled);
}

bool SettingsCommandList::Toggle(const char *label, const char *shortcut, bool *value, bool enabled) {
    const std::string caption = std::string(label) + (*value ? "  [On]###" : "  [Off]###") + label;
    if (Tile(caption.c_str(), shortcut, nullptr, *value, enabled)) {
        *value = !*value;
        return true;
    }
    return false;
}

bool SettingsCommandList::BeginPage(const char *label) {
    if (Visible()) {
        const std::string caption = std::string(label) + "  >###" + label;
        if (Item(caption.c_str())) {
            m_nextPage = label;
        }
        return false;
    }
    if (m_path[m_depth] != label) {
        return false;
    }
    ++m_depth;
    ImGui::PushID(label);
    return true;
}

void SettingsCommandList::EndPage() {
    EndGrid();
    ImGui::PopID();
    --m_depth;
}

SettingsWindow::SettingsWindow(SharedContext &context, DrawCommands drawCommands)
    : WindowBase(context)
    , m_drawCommands(std::move(drawCommands))
    , m_generalSettingsView(context)
    , m_guiSettingsView(context)
    , m_hotkeysSettingsView(context)
    , m_systemSettingsView(context)
    , m_iplSettingsView(context)
    , m_inputSettingsView(context)
    , m_videoSettingsView(context)
    , m_audioSettingsView(context)
    , m_cartSettingsView(context)
    , m_cdblockSettingsView(context)
    , m_tweaksSettingsView(context) {
    m_windowConfig.name = "Settings";
    m_windowConfig.flags = ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoDocking | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove;
    m_windowConfig.allowClosingWithGamepad = false;
}

void SettingsWindow::OpenHub() {
    Open = true;
    m_selectedTab = SettingsTab::None;
    m_commandPath.clear();
    m_focusCategory = true;
    RequestFocus();
}

void SettingsWindow::OpenLoadSlots() {
    OpenHub();
    m_category = SettingsCategory::Saves;
    m_commandPath.emplace_back("Load state");
    m_focusCategory = false;
    m_focusPage = true;
}

void SettingsWindow::OpenTab(SettingsTab tab) {
    Open = true;
    m_category = CategoryFor(tab);
    m_selectedTab = tab;
    m_commandPath.clear();
    m_focusCategory = tab == SettingsTab::None;
    m_focusPage = false;
    RequestFocus();
}

void SettingsWindow::PrepareWindow() {
    console_menu::Layout{}.position(true);
}

void SettingsWindow::DrawContents() {
    m_hasFocus = ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows | ImGuiFocusedFlags_NoPopupHierarchy);
    console_menu::Skin skin;
    console_menu::shade();
    console_menu::parentCard(m_menuArtwork, m_libraryExit ? "Return to library" : "Quit Titan");
    auto group = [](SettingsCategory id) {
        switch (id) {
        case SettingsCategory::Video: return 1;
        case SettingsCategory::Audio: return 2;
        case SettingsCategory::Controllers: return 3;
        case SettingsCategory::Hardware:
        case SettingsCategory::Debugger: return 4;
        default: return 0;
        }
    };
    const int current = group(m_category);
    int next = console_menu::tabs(current);
    if (m_hasFocus && !ImGui::IsAnyItemActive() && !m_context.inputContext.IsCapturing()) {
        if (ImGui::IsKeyPressed(ImGuiKey_PageUp,false) || ImGui::IsKeyPressed(ImGuiKey_GamepadL1,false))
            next = (current+4)%5;
        if (ImGui::IsKeyPressed(ImGuiKey_PageDown,false) || ImGui::IsKeyPressed(ImGuiKey_GamepadR1,false))
            next = (current+1)%5;
    }
    if (next != current) {
        for (auto entry : kCategories) {
            if (group(entry.id) != next) continue;
            m_category = entry.id;
            m_selectedTab = SettingsTab::None;
            m_commandPath.clear();
            m_focusPage = true;
            break;
        }
    }
    if (next == 0 || next == 4) {
        for (auto entry : kCategories) {
            if (group(entry.id) != next) continue;
            if (ImGui::GetCursorPosX() > ImGui::GetStyle().WindowPadding.x &&
                ImGui::GetContentRegionAvail().x < ImGui::CalcTextSize(entry.label).x + 24) ImGui::NewLine();
            if (entry.id == m_category && m_focusCategory) {
                ImGui::SetKeyboardFocusHere();
                m_focusCategory = false;
            }
            if (ImGui::Button(entry.label)) {
                m_category = entry.id;
                m_selectedTab = SettingsTab::None;
                m_commandPath.clear();
                m_focusPage = true;
            }
            ImGui::SameLine();
        }
        ImGui::NewLine();
    }
    DrawPage(std::max(1.f, ImGui::GetContentRegionAvail().y - ImGui::GetTextLineHeightWithSpacing()*2));
    ImGui::Separator();
    ImGui::TextDisabled("LB / RB  Tabs     D-pad  Navigate     A  Select     B  Back");

    if (m_hasFocus && !ImGui::IsAnyItemActive() && !m_context.inputContext.IsCapturing() &&
        (ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) || ImGui::IsKeyPressed(ImGuiKey_Escape, false))) {
        GoBack();
    }
}

void SettingsWindow::DrawCategories(float width, float height) {
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImGui::GetStyleColorVec4(ImGuiCol_TitleBg));
    if (ImGui::BeginChild("Categories", ImVec2(width, height),
                          ImGuiChildFlags_Borders | ImGuiChildFlags_NavFlattened)) {
        for (const auto &[category, label] : kCategories) {
            const bool current = category == m_category;
            if (current && m_focusCategory) {
                ImGui::SetKeyboardFocusHere();
                m_focusCategory = false;
            }
            if (ImGui::Selectable(label, current, ImGuiSelectableFlags_None,
                                  ImVec2(0.0f, ImGui::GetFrameHeight()))) {
                m_category = category;
                m_selectedTab = SettingsTab::None;
                m_commandPath.clear();
                m_focusPage = ImGui::GetIO().NavVisible;
            }
        }
    }
    ImGui::EndChild();
    ImGui::PopStyleColor();
}

void SettingsWindow::DrawPage(float height) {
    const auto &category = *std::ranges::find(kCategories, m_category, &Category::id);
    ImGui::PushID(static_cast<int>(m_category));
    ImGui::PushID(static_cast<int>(m_selectedTab));
    for (const auto &page : m_commandPath) {
        ImGui::PushID(page.c_str());
    }
    const size_t pathDepth = m_commandPath.size();
    bool goBack = false;
    std::string nextPage;
    if (ImGui::BeginChild("Page", ImVec2(0.0f, height), ImGuiChildFlags_NavFlattened)) {
        if (m_selectedTab != SettingsTab::None || !m_commandPath.empty()) {
            goBack = ImGui::SmallButton("Back");
            ImGui::SameLine();
        }
        ImGui::TextUnformatted(m_commandPath.empty() ? category.label : m_commandPath.back().c_str());
        if (m_selectedTab == SettingsTab::None) {
            ImGui::PushStyleVar(ImGuiStyleVar_ButtonTextAlign, ImVec2(0.0f, 0.5f));
            {
                SettingsCommandList commands(m_commandPath, std::exchange(m_focusPage, false));
                m_drawCommands(m_category, commands);
                nextPage = commands.TakeNextPage();
            }
            ImGui::PopStyleVar();
        } else {
            DrawPreferences();
        }
    }
    ImGui::EndChild();
    for (size_t i = 0; i < pathDepth + 2; ++i) {
        ImGui::PopID();
    }
    if (goBack) {
        GoBack();
    } else if (!nextPage.empty()) {
        m_commandPath.push_back(std::move(nextPage));
        m_focusPage = true;
    }
}

void SettingsWindow::DrawPreferences() {
    switch (m_selectedTab) {
    case SettingsTab::General: m_generalSettingsView.Display(); break;
    case SettingsTab::GUI: m_guiSettingsView.Display(); break;
    case SettingsTab::Hotkeys: m_hotkeysSettingsView.Display(); break;
    case SettingsTab::System: m_systemSettingsView.Display(); break;
    case SettingsTab::IPL: m_iplSettingsView.Display(); break;
    case SettingsTab::Input: m_inputSettingsView.Display(); break;
    case SettingsTab::Video: m_videoSettingsView.Display(); break;
    case SettingsTab::Audio: m_audioSettingsView.Display(); break;
    case SettingsTab::Cartridge: m_cartSettingsView.Display(); break;
    case SettingsTab::CDBlock: m_cdblockSettingsView.Display(); break;
    case SettingsTab::Tweaks: m_tweaksSettingsView.Display(); break;
    case SettingsTab::None: break;
    }
}

void SettingsWindow::GoBack() {
    if (!m_commandPath.empty()) {
        m_commandPath.pop_back();
        m_focusPage = true;
    } else if (m_selectedTab != SettingsTab::None) {
        m_selectedTab = SettingsTab::None;
        m_focusPage = true;
    } else {
        Open = false;
    }
}

} // namespace app::ui
