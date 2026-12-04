#include <catch2/catch_test_macros.hpp>
#include "kernel/kernel_fixture.h"
#include "kernel/test_access.h"
#include "kernel/title_state.h"
#include <rex/kernel/title_runtime.h>
#include <rex/kernel/function_dispatcher.h>
#include <rex/kernel/module.h>
#include <rex/ppc/recompiled_code.h>
#include <rex/settings_registry.h>
#include <rex/kernel/object/module_object.h>
#include <rex/kernel/object/object_table.h>
#include "synthetic_xex.h"
#include "../../titles/dash_17559/src/system_ui.h"
#include "../../titles/common/launch_handoff.h"

extern "C" REX_FUNC(__imp__XamUniSortCmpString);
extern "C" REX_FUNC(__imp__XamContentGetLocalizedString);
extern "C" REX_FUNC(__imp__XamGetLanguageTypefacePatch);

namespace {
struct SystemUiScope {
  struct Setting {rex::SettingBase* setting; std::string value; rex::SettingLayer layer;};
  std::vector<Setting> settings;
  bool installed=true;
  rex::kernel::TitleRuntime& runtime;
  explicit SystemUiScope(rex::kernel::TitleRuntime& rt, std::string native_directory = {}) : runtime(rt) {
    for (const auto* name : {"hid.guide_button", "hid.guide_chord_ms", "hid.guide_chord_users", "hid.keybind_guide"}) {
      auto setting = REX_SETTINGS().Find(name); REQUIRE(setting);
      settings.push_back({*setting, (*setting)->GetText(), (*setting)->GetLayer()});
    }
    dash17559::InstallSystemUi(rt, "game:", std::move(native_directory));
    x360n::ImportLaunchData(rt,dash17559::SystemXamPath(),true);
  }
  void Close() {
    if(!installed)return;
    installed=false;dash17559::ReleaseSystemUiHost(runtime);x360n::ReleaseSessionUi(runtime);
    for(const auto& setting:settings) {
      CHECK(setting.setting->Reset());
      if (setting.layer != rex::SettingLayer::kDefault)
        CHECK(setting.setting->SetText(setting.layer, setting.value));
    }
  }
  ~SystemUiScope(){Close();}
};
bool service_called=false, image_mapped=false;
void ServiceProbe(PPCContext& ctx,uint8_t*) {
  service_called=true;
  image_mapped=bool(REX_RUNTIME()->GetModuleRegistry().GetModule(dash17559::SystemXamPath()));
  CHECK(ctx.r3.u32==0x1234);CHECK(ctx.r4.u32==0x5678);
  CHECK(ctx.r5.u32==15);CHECK(ctx.r6.u32==7);
  ctx.r3.u64=77;
}
void RegisterServiceProbe(rex::kernel::TitleRuntime& rt) {
  auto* dispatcher=&rex::kernel::GetFunctionDispatcher(rt);
  REQUIRE(dispatcher->InitializeFunctionTable(0x81690000,0x60000,0x81690000,0x60000,false,true));
  REQUIRE(dispatcher->SetFunction(0x81699190,ServiceProbe));
  REQUIRE(dispatcher->SetFunction(0x816E35A8,ServiceProbe));
  REQUIRE(dispatcher->SetFunction(0x816EE090,ServiceProbe));
}

}

TEST_CASE("Original storage services refuse dispatch when their image cannot load","[sdk][original-xam-service]") {
  x360n::test::Workdir dir("x360n-original-service","missing-image");
  dir.write("anchor.xex",x360n::test::BuildXex({},nullptr,0,x360n::test::Entry::kReturnZero,0x83000000));
  rex::test::KernelFixture fixture({}, {}, {}, {}, {}, dir.dir);
  auto& rt = fixture.GetRuntime();
  REQUIRE(rex::kernel::StateOf(rt).LoadXEXImage("game:\\anchor.xex"));
  RegisterServiceProbe(rt);
  SystemUiScope host(rt);
  for(auto* call : {__imp__XamUniSortCmpString,__imp__XamContentGetLocalizedString,__imp__XamGetLanguageTypefacePatch}) {
    service_called=false;
    fixture.RunOnGuestThread([&](rex::test::Caller& caller) {
    auto& ctx=caller.GetContext(); ctx.r3.u64=0x1234;ctx.r4.u64=0x5678;ctx.r5.u64=15;ctx.r6.u64=7;call(ctx,caller.GetBase());
    CHECK_FALSE(service_called);CHECK(ctx.r3.u32==(call==__imp__XamGetLanguageTypefacePatch ? 0u : 0x80004001u));
    CHECK(ctx.r4.u32==0x5678);CHECK(ctx.r5.u32==15);CHECK(ctx.r6.u32==7);
    });
  }
}

TEST_CASE("Original storage services load the selected XAM before invoking its collation and localization",
          "[sdk][original-xam-service]") {
  x360n::test::Workdir dir("x360n-original-service","selected-image");
  std::filesystem::create_directories(dir.dir/"system");
  dir.write("system/xam_ui.xex",x360n::test::BuildXex({},nullptr,0,x360n::test::Entry::kReturnZero));
  dir.write("anchor.xex",x360n::test::BuildXex({},nullptr,0,x360n::test::Entry::kReturnZero,0x83000000));
  rex::test::KernelFixture fixture({}, {}, {}, {}, {}, dir.dir);
  auto& rt = fixture.GetRuntime();
  REQUIRE(rex::kernel::StateOf(rt).LoadXEXImage("game:\\anchor.xex"));
  RegisterServiceProbe(rt);SystemUiScope host(rt);
  REQUIRE(dash17559::SystemXamPath()=="game:\\system\\xam_ui.xex");
  for(auto* call : {__imp__XamUniSortCmpString,__imp__XamContentGetLocalizedString,__imp__XamGetLanguageTypefacePatch}) {
    service_called=false;image_mapped=false;
    fixture.RunOnGuestThread([&](rex::test::Caller& caller) {
    auto& ctx=caller.GetContext(); ctx.r3.u64=0x1234;ctx.r4.u64=0x5678;ctx.r5.u64=15;ctx.r6.u64=7;call(ctx,caller.GetBase());
    CHECK(service_called);CHECK(image_mapped);CHECK(ctx.r3.u32==77);
    });
  }
  REQUIRE(rt.GetModuleRegistry().GetModule(dash17559::SystemXamPath()));
  host.Close();CHECK(dash17559::SystemXamPath().empty());
}

TEST_CASE("Original 17559 XAM selects the installed font supplement slot", "[sdk][typeface][local]") {
  const auto root=std::filesystem::path(X360N_SOURCE_ROOT);
  const auto originals=root/".local/inputs/dashboards/17559/runtime";
  const auto native=root/".local/build/titles/dash_17559";
  if (!std::filesystem::exists(originals/"system/xam_ui.xex") ||
      !std::filesystem::exists(native/"dash_17559_xam_ui.dll")) SKIP("needs local original XAM and its matching AOT module");
  x360n::test::Workdir dir("x360n-original-font-slot","selected-image");
  std::filesystem::create_directories(dir.dir/"system");
  std::filesystem::copy_file(originals/"system/xam_ui.xex",dir.dir/"system/xam_ui.xex");
  dir.write("anchor.xex",x360n::test::BuildXex({},nullptr,0,x360n::test::Entry::kReturnZero,0x83000000));
  rex::test::KernelFixture fixture({}, {}, {}, {}, {}, dir.dir);
  auto& rt=fixture.GetRuntime();
  REQUIRE(rex::kernel::StateOf(rt).LoadXEXImage("game:\\anchor.xex"));
  SystemUiScope host(rt,native.string());
  const auto kernel=rt.GetModuleRegistry().FindKernelModule("xboxkrnl.exe"); REQUIRE(kernel);
  auto module=rt.GetObjectTable().Get<rex::kernel::ModuleObject>(*kernel); REQUIRE(module);
  const auto hardware=module->GetVariable(0x156); REQUIRE(hardware);
  fixture.RunOnGuestThread([&](rex::test::Caller& caller) {
    auto* base=caller.GetBase();
    CHECK((base[hardware+14]&0x30)==0x20);
    for (uint8_t slot : {0x00,0x10,0x20}) {
      base[hardware+14]=slot;
      for (auto [language,name] : {std::pair{1u,u"XenonJKLatin"}, {8u,u"XenonCLatin"}, {17u,u"XenonSCLatin"}}) {
        auto& ctx=caller.GetContext(); ctx.r3.u64=language;
        __imp__XamGetLanguageTypefacePatch(ctx,base);
        if (!slot) { CHECK(ctx.r3.u32==0); continue; }
        const auto path=std::u16string(u"file://media:/")+name+(slot==0x10?u".xttp1":u".xttp2");
        REQUIRE(ctx.r3.u32);
        for (size_t i=0;i<=path.size();++i) {
          const auto c=i==path.size()?char16_t{}:path[i];
          CHECK(base[ctx.r3.u32+2*i]==uint8_t(c>>8));
          CHECK(base[ctx.r3.u32+2*i+1]==uint8_t(c));
        }
      }
    }
  });
}
