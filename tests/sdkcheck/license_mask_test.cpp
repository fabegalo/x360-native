#include <catch2/catch_test_macros.hpp>
#include <optional>
#include <string>
#include <rex/kernel/kernel_settings.h>
#include <rex/kernel/thread_state.h>
#include "kernel/kernel_fixture.h"
#include "kernel/title_fixture.h"
#include "kernel/title_state.h"
#include "license_settings.h"

// The launcher stores a value; only the runtime setting it names decides what
// a title reads. Takes the option exactly as a session hands it to the title.
TEST_CASE("the launcher's license mask is what the title reads through XAM", "[sdk][license-settings]") {
  for (const auto chosen : {std::optional<uint32_t>{}, std::optional(0u), std::optional(1u), std::optional(0x80000001u),
                            std::optional(0xFFFFFFFFu)}) {
    rex::test::TitleBoot boot;
    rex::kernel::TitleRuntime runtime({});
    auto& setting = runtime.GetKernelSettings().license_mask;
    REQUIRE(setting.Get() == 0);  // the default the launcher restores
    const auto args = x360n::SessionLicenseArguments({}, chosen);
    REQUIRE(args.size() == (chosen ? 1u : 0u));
    if (chosen) {
      const auto option = "--" + setting.GetName() + "=";
      REQUIRE(args[0].starts_with(option));
      REQUIRE(setting.SetText(rex::SettingLayer::kCommandLine, args[0].substr(option.size())));
    }
    REQUIRE(runtime.Load());
    rex::kernel::ThreadState state(1, 0x8000, 0,
        rex::kernel::StateOf(runtime).GetAddressSpace(), &runtime);
    auto* previous = rex::kernel::ThreadState::Get();
    rex::kernel::ThreadState::Bind(&state);
    rex::ScopeGuard restore([previous] { rex::kernel::ThreadState::Bind(previous); });
    rex::test::Caller caller(*state.GetContext(), runtime.GetMembase().GetBase(), runtime);
    const auto mask = caller.Alloc(4);
    caller.Store32(mask, 0xA5A5A5A5);
    CHECK(caller.XAM("XamContentGetLicenseMask", {mask, 0}) == 0);
    CHECK(caller.Load32(mask) == chosen.value_or(0));
  }
}
