#include "generated/dash/dash_7357_init.h"
#include "../../common/session_title_app.h"
#include "../../common/dashboard_paths.h"
#include "original_assets.h"
#include "../../common/experimental_region.h"
#include <rex/kernel/object/module_object.h>
#include <rex/kernel/object/object_table.h>
#include <rex/filesystem/file_system.h>

class Dash7357Settings final : public rex::SettingOwner {
 public:
  Dash7357Settings() : SettingOwner("dash7357") {}
  REX_SETTING(bool, experimental_region, true, "Experimental zero-filled system region; actual contents unknown");
};

class Dash7357App : public x360n::SessionTitleApp {
 public:
  Dash7357App() : SessionTitleApp("dash_7357", GetRecompiledModule()) {}
  ~Dash7357App() override { Shutdown(); }
 protected:
  rex::Result<void> OnConfigure(rex::SettingsRegistry& settings) override {
    REX_TRY_VOID(SessionTitleApp::OnConfigure(settings));
    REX_TRY_VOID(settings.Register(configuration_));
    settings.AddAlias("dash7357_experimental_region", "dash7357.experimental_region");
    settings_ = rex::ScopeGuard([this, &settings] { settings.Unregister(configuration_); });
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
    REX_TRY_VOID(runtime.GetFileSystem().Mount(mount));
    const auto executable = runtime.GetModuleRegistry().GetExecutable();
    if (!executable) return rex::Err(rex::ErrorCategory::kModule, "7357: no executable module");
    auto module = runtime.GetObjectTable().Get<rex::kernel::ModuleObject>(*executable);
    if (!module || !module->processor_module)
      return rex::Err(rex::ErrorCategory::kModule, "7357: executable image is unavailable");
    const auto mapped = experimental_region_.Map(*module->processor_module->GetAddressSpace(),
                                                configuration_.experimental_region.Get());
    using Region = x360n::ExperimentalRegion;
    if (mapped == Region::Result::Overlap || mapped == Region::Result::AllocationFailed)
      return rex::Err(rex::ErrorCategory::kMemory, "7357: experimental region setup failed");
    REXLOG_WARN("[compatibility-experiment] dash7357_experimental_region={}; "
                "0x8E030000 size=65536 RW; actual original contents unknown",
                mapped == Region::Result::Disabled ? "disabled" : "enabled");
    return rex::Ok();
  }
  void OnSessionUnload(rex::kernel::TitleRuntime& runtime) override {
    experimental_region_ = {};
    SessionTitleApp::OnSessionUnload(runtime);
  }
  void OnRelease() override {
    SessionTitleApp::OnRelease();
    settings_.Reset();
  }
 private:
  Dash7357Settings configuration_;
  rex::ScopeGuard settings_;
  x360n::ExperimentalRegion experimental_region_;
};
REX_TITLE_APP(Dash7357App)
