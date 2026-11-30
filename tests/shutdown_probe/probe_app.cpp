// Exercises real TitleApp/SDL/graphics teardown with a synthetic returning title.
#include <windows.h>
#include <chrono>
#include <thread>
#include <string>
#include <rex/app/title_app.h>
#include <rex/kernel/title_exit.h>
#include <rex/ppc/recompiled_code.h>
#include <rex/ppc/context.h>
#include <rex/ui/ui_system.h>
#include <rex/logging/logger.h>

namespace {
bool child_focus = false;
std::string focus_ready, focus_release;
void Entry(PPCContext& ctx, uint8_t*) {
  if (child_focus || !focus_ready.empty()) std::this_thread::sleep_for(std::chrono::milliseconds(1500));
  ctx.r3.u64 = 0;
}
PPCFuncMapping mappings[] = {{0x82010000, Entry}, {0, nullptr}};
rex::ppc::PPCImage Image(bool fail) {
  if (fail) return {.code_base=0x9FFF0000, .code_size=0x1000,
      .image_base=0x9FFF0000, .image_size=0x8000, .func_mappings=mappings};
  return {.code_base=0x82010000, .code_size=0x200,
      .image_base=0x82000000, .image_size=0x20000, .func_mappings=mappings};
}
class ProbeApp final : public rex::app::TitleApp, public rex::ui::IUIEventListener {
 public:
  explicit ProbeApp(bool fail, bool no_gpu) : TitleApp("x360n_shutdown_probe", Image(fail), false), no_gpu_(no_gpu) {}
 protected:
  rex::AppSysRequirements GetRequirements() const override {
    auto needs = TitleApp::GetRequirements();
    if (no_gpu_) needs.graphics_family = rex::GraphicsFamily::kNone;
    return needs;
  }
  void ReportError(std::string_view message) override { rex::app::App::ReportError(message); }
  rex::Result<void> OnTitleLaunch(rex::kernel::TitleRuntime&) override {
    if (!child_focus && focus_ready.empty()) return rex::Ok();
    const auto native = GetUI().GetNativeWindow();
    if (!native) return std::unexpected(native.error());
    child_ = static_cast<HWND>(native->window);
    auto parent = GetAncestor(child_, GA_ROOT);
    SetForegroundWindow(parent);
    REXLOG_INFO("child-focus foreground root={}", GetForegroundWindow() == parent);
    if (!focus_ready.empty()) {
      const std::wstring ready_name(focus_ready.begin(), focus_ready.end());
      const std::wstring release_name(focus_release.begin(), focus_release.end());
      focus_ready_event_ = OpenEventW(EVENT_MODIFY_STATE, FALSE, ready_name.c_str());
      focus_release_event_ = OpenEventW(SYNCHRONIZE, FALSE, release_name.c_str());
      if (!focus_ready_event_ || !focus_release_event_ || !SetPropW(child_, L"x360n.focus-probe", this))
        return rex::Err(rex::ErrorCategory::kPlatform, "focus probe events unavailable");
      original_proc_ = reinterpret_cast<WNDPROC>(SetWindowLongPtrW(child_, GWLP_WNDPROC,
          reinterpret_cast<LONG_PTR>(&FocusProbeProc)));
      if (!original_proc_ || !PostMessageW(child_, WM_APP + 0x364, 0, 0))
        return rex::Err(rex::ErrorCategory::kPlatform, "focus probe window hook unavailable");
      return rex::Ok();
    }
    listener_ = GetUI().AddEventListener(*this);
    phase_ = 1;
    SetFocus(nullptr);
    SetFocus(child_);
    return rex::Ok();
  }
  void OnUIEvent(const rex::ui::UIEvent& event) override {
    if (!phase_ || event.GetType() != rex::ui::UIEvent::Type::kFocus) return;
    const bool focused = GetUI().IsFocused();
    if (phase_ == 1 && focused) {
      REXLOG_INFO("child-focus gain: native={}, sdk={}", GetFocus() == child_, focused);
      phase_ = 2; SetFocus(nullptr);
    } else if (phase_ == 2 && !focused) {
      REXLOG_INFO("child-focus loss: native={}, sdk={}", GetFocus() == nullptr, !focused);
      phase_ = 3; SetFocus(child_);
    } else if (phase_ == 3 && focused) {
      REXLOG_INFO("child-focus regain: native={}, sdk={}", GetFocus() == child_, focused);
      phase_ = 4;
    }
  }
  void OnInputEvent(rex::InputEvent&) override {}
  void OnTitleExit(rex::kernel::TitleExitReason reason) override {
    if (reason == rex::kernel::TitleExitReason::kNormalExit) {
      REXLOG_INFO("Execution complete");
      rex::app::RequestShutdown(focus_wait_failed_ ? 1 : 0);
    } else TitleApp::OnTitleExit(reason);
  }
  void OnShutdown() override {
    if (original_proc_ && IsWindow(child_)) {
      SetWindowLongPtrW(child_, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(original_proc_));
      RemovePropW(child_, L"x360n.focus-probe");
    }
    if (focus_ready_event_) CloseHandle(focus_ready_event_);
    if (focus_release_event_) CloseHandle(focus_release_event_);
    listener_.Reset(); TitleApp::OnShutdown();
  }
 private:
  static LRESULT CALLBACK FocusProbeProc(HWND window, UINT message, WPARAM wp, LPARAM lp) {
    auto* app = static_cast<ProbeApp*>(GetPropW(window, L"x360n.focus-probe"));
    if (!app) return DefWindowProcW(window, message, wp, lp);
    if (message == WM_APP + 0x364) {
      SetFocus(nullptr);
      SetEvent(app->focus_ready_event_);
      app->focus_wait_failed_ = WaitForSingleObject(app->focus_release_event_, 5000) != WAIT_OBJECT_0;
      return 0;
    }
    return CallWindowProcW(app->original_proc_, window, message, wp, lp);
  }
  bool no_gpu_;
  bool focus_wait_failed_ = false;
  WNDPROC original_proc_ = nullptr;
  HANDLE focus_ready_event_ = nullptr, focus_release_event_ = nullptr;
  rex::ScopeGuard listener_;
  HWND child_ = nullptr;
  unsigned phase_ = 0;
};
int Run(const rex::CLIArgList& args) {
  const bool fail = args.Get("x360n_probe_fail_setup") == "true";
  child_focus = args.Get("x360n_probe_child_focus") == "true";
  focus_ready = args.Get("x360n_probe_focus_ready").value_or("");
  focus_release = args.Get("x360n_probe_focus_release").value_or("");
  std::vector<std::string> forwarded;
  for (const auto& option : args.GetOptions()) {
    if (option.name == "x360n_probe_fail_setup" || option.name == "x360n_probe_child_focus" ||
        option.name == "x360n_probe_focus_ready" || option.name == "x360n_probe_focus_release") continue;
    forwarded.push_back("--" + option.name + (option.value ? "=" + *option.value : ""));
  }
  ProbeApp app(fail, args.Get("gpu.driver") == "none");
  if (app.Init(rex::CLIArgList::Parse(forwarded))) {
    if (app.LaunchTitle()) app.Run();
    else REXLOG_ERROR("Runtime setup failed");
  }
  return app.Shutdown();
}
}
REX_DETAIL_ENTRY_POINTS(Run)
