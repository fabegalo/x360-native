#include "generated/dash/dash_9199_init.h"
#include "../../common/session_title_app.h"
#include "../../common/dashboard_paths.h"
#include "original_assets.h"
#include "../../common/experimental_region.h"
#include <rex/kernel/object/module_object.h>
#include <rex/kernel/object/object_table.h>
#include <rex/filesystem/file_system.h>

class Dash9199Settings final : public rex::SettingOwner {
 public:
  Dash9199Settings() : SettingOwner("dash9199") {}
  REX_SETTING(bool, experimental_region, true, "Experimental zero-filled system region; actual contents unknown");
};

class Dash9199App : public x360n::SessionTitleApp {
 public:
  Dash9199App() : SessionTitleApp("dash_9199", GetRecompiledModule()) {}
  ~Dash9199App() override { Shutdown(); }
 protected:
  rex::Result<void> OnConfigure(rex::SettingsRegistry& settings) override {
    REX_TRY_VOID(SessionTitleApp::OnConfigure(settings));
    REX_TRY_VOID(settings.Register(configuration_));
    settings.AddAlias("dash9199_experimental_region", "dash9199.experimental_region");
    settings_ = rex::ScopeGuard([this, &settings] { settings.Unregister(configuration_); });
    return GetTitleRuntime().GetTitlePaths().entry.SetText(rex::SettingLayer::kTitle, "dash.xex");
  }
  rex::Result<void> OnSettingsLoaded(rex::SettingsRegistry& settings) override {
    REX_TRY_VOID(SessionTitleApp::OnSettingsLoaded(settings));
    return x360n::PrepareDashboardPaths(GetTitleRuntime().GetTitlePaths(), "9199", dash9199::kOriginalAssets);
  }
  rex::Result<void> OnSessionLaunch(rex::kernel::TitleRuntime& runtime) override {
    rex::filesystem::MountEntry mount;
    mount.path = "\\SystemRoot";
    mount.source = runtime.GetTitlePaths().game_root.Get();
    REX_TRY_VOID(runtime.GetFileSystem().Mount(mount));
    const auto executable = runtime.GetModuleRegistry().GetExecutable();
    if (!executable) return rex::Err(rex::ErrorCategory::kModule, "9199: no executable module");
    auto module = runtime.GetObjectTable().Get<rex::kernel::ModuleObject>(*executable);
    if (!module || !module->processor_module)
      return rex::Err(rex::ErrorCategory::kModule, "9199: executable image is unavailable");
    const auto mapped = experimental_region_.Map(*module->processor_module->GetAddressSpace(),
                                                configuration_.experimental_region.Get());
    using Region = x360n::ExperimentalRegion;
    if (mapped == Region::Result::Overlap || mapped == Region::Result::AllocationFailed)
      return rex::Err(rex::ErrorCategory::kMemory, "9199: experimental region setup failed");
    REXLOG_WARN("[compatibility-experiment] dash9199_experimental_region={}; "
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
  Dash9199Settings configuration_;
  rex::ScopeGuard settings_;
  x360n::ExperimentalRegion experimental_region_;
};
REX_TITLE_APP(Dash9199App)
