#include <catch2/catch_test_macros.hpp>
#include "kernel/kernel_fixture.h"
#include <rex/filesystem/file_system.h>
#include <rex/kernel/title_runtime.h>
#include <rex/kernel/heap.h>
#include <rex/memory/endian.h>
#include <rex/ppc/recompiled_code.h>
#include <rex/xam/loader_state.h>
#include <rex/xam/title_lifecycle.h>
#include "../supervisor/scratch.h"
#include "../../titles/dash_17559/src/system_ext_partition.h"
#include <fstream>

namespace dash17559 { void LaunchAvatarEditor(PPCContext&, uint8_t*); }
namespace x360n { void LaunchTitleEx(PPCContext&, uint8_t*); }

TEST_CASE("original system application launch preserves user command and asset", "[sdk][avatar-editor-launch]") {
  rex::test::KernelFixture fixture;
  auto& runtime = fixture.GetRuntime();
  auto& loader = REX_INTERFACE(rex::xam::IXAMTitleServices)->GetLoaderState();
  const auto dir = UniqueTempPath("avatar_editor_launch");
  std::filesystem::create_directories(dir / "systemext/20449700");
  struct Cleanup { std::filesystem::path dir; ~Cleanup() { std::error_code ec; std::filesystem::remove_all(dir, ec); } } cleanup{dir};
  const auto asset = runtime.GetGuestHeap().SystemHeapAlloc(260);
  auto* bytes = runtime.GetMembase().GetBase();
  rex::memory::store_and_swap<uint16_t>(bytes + asset, 0x65E5);
  rex::memory::store_and_swap<uint16_t>(bytes + asset + 2, 0);
  fixture.RunOnGuestThread([&](rex::test::Caller& caller) {
    auto& ctx = caller.GetContext();
    for (auto invalid : {uint32_t(4), uint32_t(0)}) {
      ctx.r3.u64 = invalid; ctx.r4.u64 = 7; ctx.r5.u64 = invalid ? asset : UINT32_MAX;
      dash17559::LaunchAvatarEditor(ctx, bytes);
      CHECK(ctx.r3.u32 == 0x80070057);
      CHECK_FALSE(loader.launch_data_present);
    }
    ctx.r3.u64 = 0; ctx.r4.u64 = 7; ctx.r5.u64 = asset;
    dash17559::LaunchAvatarEditor(ctx, bytes);
    CHECK(ctx.r3.u32 == 0x80070002);
    CHECK_FALSE(loader.launch_data_present);
  });
  std::ofstream(dir / "systemext/20449700/AvatarEditor.xex") << "synthetic original-system route";
  REQUIRE(dash17559::MountSystemExtPartition(runtime.GetFileSystem(), dir));
  bool returned = false;
  fixture.RunUntilGuestThreadEnds([&](rex::test::Caller& caller) {
    auto& ctx = caller.GetContext();
    ctx.r3.u64 = 2; ctx.r4.u64 = 7; ctx.r5.u64 = asset;
    dash17559::LaunchAvatarEditor(ctx, bytes);
    returned = true;
  });
  CHECK_FALSE(returned);
  CHECK(loader.launch_flags == 0);
  CHECK(loader.launch_path == "\\Device\\Harddisk0\\SystemExtPartition\\20449700\\AvatarEditor.xex");
  REQUIRE(loader.launch_data_present);
  REQUIRE(loader.launch_data.size() == 268);
  CHECK(std::string(loader.launch_data.begin(), loader.launch_data.begin() + 4) == "EPIX");
  CHECK(rex::memory::load_and_swap<uint32_t>(loader.launch_data.data() + 4) == 2);
  CHECK(rex::memory::load_and_swap<uint32_t>(loader.launch_data.data() + 8) == 7);
  CHECK(rex::memory::load_and_swap<uint16_t>(loader.launch_data.data() + 12) == 0x65E5);
  CHECK(rex::memory::load_and_swap<uint16_t>(loader.launch_data.data() + 266) == 0);
}

TEST_CASE("extended title return preserves context and flags", "[sdk][avatar-editor-launch]") {
  uint32_t flags = 0;
  SECTION("original editor return") {}
  SECTION("extended launch flags") { flags = 0x100; }
  rex::test::KernelFixture fixture;
  auto& loader = REX_INTERFACE(rex::xam::IXAMTitleServices)->GetLoaderState();
  std::vector<uint8_t> context(1020, 0);
  rex::memory::store_and_swap<uint32_t>(context.data() + 4, 53);
  rex::memory::store_and_swap<uint32_t>(context.data() + 8, 2);
  loader.launch_data = context; loader.launch_data_present = true;
  fixture.RunOnGuestThread([&](rex::test::Caller& caller) {
    auto& ctx = caller.GetContext();
    ctx.r3.u64 = 0; ctx.r4.u64 = 1; ctx.r5.u64 = 0; ctx.r6.u64 = 0x100;
    x360n::LaunchTitleEx(ctx, caller.GetBase());
    CHECK(ctx.r3.u32 == 0x80004001);
    CHECK(loader.exit_request == rex::xam::XAMLoaderState::ExitRequest::None);
  });
  bool returned = false;
  fixture.RunUntilGuestThreadEnds([&](rex::test::Caller& caller) {
    auto& ctx = caller.GetContext();
    ctx.r3.u64 = 0; ctx.r4.u64 = 0; ctx.r5.u64 = 0; ctx.r6.u64 = flags;
    x360n::LaunchTitleEx(ctx, caller.GetBase());
    returned = true;
  });
  CHECK_FALSE(returned);
  CHECK(loader.exit_request == rex::xam::XAMLoaderState::ExitRequest::Dashboard);
  CHECK(loader.launch_flags == flags);
  CHECK(loader.launch_data == context);
}
