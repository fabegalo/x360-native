#include "generated/dash/dash_7357_init.h"
#include "../../common/session_title_app.h"
#include "../../common/dashboard_paths.h"
#include "original_assets.h"
#include <rex/filesystem/file_system.h>

class Dash7357App : public x360n::SessionTitleApp {
 public:
  Dash7357App() : SessionTitleApp("dash_7357", kPPCImageConfig) {}
  ~Dash7357App() override { Shutdown(); }
 protected:
  rex::Result<void> OnConfigure(rex::SettingsRegistry& settings) override {
    REX_TRY_VOID(SessionTitleApp::OnConfigure(settings));
    return GetTitleRuntime().GetTitlePaths().entry.SetText(rex::SettingLayer::kTitle, "dash.xex");
  }
  rex::Result<void> OnSettingsLoaded(rex::SettingsRegistry& settings) override {
    REX_TRY_VOID(SessionTitleApp::OnSettingsLoaded(settings));
    return x360n::PrepareDashboardPaths(GetTitleRuntime().GetTitlePaths(), "7357", dash7357::kOriginalAssets);
  }
  rex::Result<void> OnSessionLaunch(rex::kernel::TitleRuntime& runtime) override {
    rex::filesystem::MountEntry mount;
    mount.path = "\\SystemRoot";
    mount.source = runtime.GetTitlePaths().game_root.Get();
    return runtime.GetFileSystem().Mount(mount);
  }
};
REX_TITLE_APP(Dash7357App)
