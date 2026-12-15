#include "generated/dash/dash_15574_init.h"
#include "../../common/session_title_app.h"
#include "../../common/dashboard_paths.h"
#include "original_assets.h"
#include "../../common/experimental_region.h"
#include <rex/kernel/object/module_object.h>
#include <rex/kernel/object/object_table.h>
#include <rex/filesystem/file_system.h>

class Dash15574Settings final : public rex::SettingOwner {
 public:
  Dash15574Settings() : SettingOwner("dash15574") {}
  REX_SETTING(bool, experimental_region, true, "Experimental zero-filled system region; actual contents unknown");
};

class Dash15574App : public x360n::SessionTitleApp {
 public:
  Dash15574App() : SessionTitleApp("dash_15574", GetRecompiledModule()) {}
  ~Dash15574App() override { Shutdown(); }
 protected:
  rex::Result<void> OnConfigure(rex::SettingsRegistry& settings) override {
    REX_TRY_VOID(SessionTitleApp::OnConfigure(settings));
    REX_TRY_VOID(settings.Register(configuration_));
    settings.AddAlias("dash15574_experimental_region", "dash15574.experimental_region");
    settings_ = rex::ScopeGuard([this, &settings] { settings.Unregister(configuration_); });
    return GetTitleRuntime().GetTitlePaths().entry.SetText(rex::SettingLayer::kTitle, "dash.xex");
  }
  rex::Result<void> OnSettingsLoaded(rex::SettingsRegistry& settings) override {
    REX_TRY_VOID(SessionTitleApp::OnSettingsLoaded(settings));
    return x360n::PrepareDashboardPaths(GetTitleRuntime().GetTitlePaths(), "15574", dash15574::kOriginalAssets);
  }
  rex::Result<void> OnSessionLaunch(rex::kernel::TitleRuntime& runtime) override {
    rex::filesystem::MountEntry mount;
    mount.path = "\\SystemRoot";
    mount.source = runtime.GetTitlePaths().game_root.Get();
    REX_TRY_VOID(runtime.GetFileSystem().Mount(mount));
    const auto executable = runtime.GetModuleRegistry().GetExecutable();
    if (!executable) return rex::Err(rex::ErrorCategory::kModule, "15574: no executable module");
    auto module = runtime.GetObjectTable().Get<rex::kernel::ModuleObject>(*executable);
    if (!module || !module->processor_module)
      return rex::Err(rex::ErrorCategory::kModule, "15574: executable image is unavailable");
    const auto mapped = experimental_region_.Map(*module->processor_module->GetAddressSpace(),
                                                configuration_.experimental_region.Get());
    using Region = x360n::ExperimentalRegion;
    if (mapped == Region::Result::Overlap || mapped == Region::Result::AllocationFailed)
      return rex::Err(rex::ErrorCategory::kMemory, "15574: experimental region setup failed");
    REXLOG_WARN("[compatibility-experiment] dash15574_experimental_region={}; "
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
  Dash15574Settings configuration_;
  rex::ScopeGuard settings_;
  x360n::ExperimentalRegion experimental_region_;
};
REX_TITLE_APP(Dash15574App)
