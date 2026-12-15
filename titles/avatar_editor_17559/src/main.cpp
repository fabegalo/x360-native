#include "generated/editor/avatar_editor_17559_init.h"
#include "../../common/session_title_app.h"
#include <rex/kernel/title_paths.h>

class AvatarEditorApp : public x360n::SessionTitleApp {
 public:
  AvatarEditorApp() : SessionTitleApp("avatar_editor_17559", GetRecompiledModule()) {}
 protected:
  bool IsSystemApplication() const override { return true; }
  rex::Result<void> OnConfigure(rex::SettingsRegistry& settings) override {
    REX_TRY_VOID(SessionTitleApp::OnConfigure(settings));
    return GetTitleRuntime().GetTitlePaths().entry.SetText(rex::SettingLayer::kTitle, "AvatarEditor.xex");
  }
};
REX_TITLE_APP(AvatarEditorApp)
