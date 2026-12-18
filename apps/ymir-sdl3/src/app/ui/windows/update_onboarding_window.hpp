// Titan contributors modified this file on 2026-12-18 for Titan release checks.
#pragma once

#include <app/ui/window_base.hpp>

namespace app::ui {

class UpdateOnboardingWindow : public WindowBase {
public:
    UpdateOnboardingWindow(SharedContext &context);

protected:
    void PrepareWindow() override;
    void DrawContents() override;

private:
    bool m_checkForUpdates = false;
};

} // namespace app::ui
