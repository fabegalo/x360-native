#include <rex/filesystem/file_system.h>
#include <rex/kernel/guest_memory.h>
#include <rex/kernel/object/kernel_thread.h>
#include <rex/kernel/thread_registry.h>
#include <rex/kernel/title_runtime.h>
#include <rex/logging/log_category.h>
#include <rex/memory/endian.h>
#include <rex/ppc/hook.h>
#include <rex/xam/loader_state.h>
#include <rex/xam/title_lifecycle.h>
#include <cstring>

// Retail 17559 export 7DB (816E2ED0): EPIX, user, command, WCHAR[128].
// The original package registry places this executable in version 20449700.
namespace dash17559 {
void LaunchAvatarEditor(PPCContext& ctx, uint8_t*) {
  constexpr const char* path = "\\Device\\Harddisk0\\SystemExtPartition\\20449700\\AvatarEditor.xex";
  auto* runtime = REX_RUNTIME();
  auto* thread = rex::kernel::KernelThread::GetCallingThread();
  auto* xam = REX_INTERFACE(rex::xam::IXAMTitleServices);
  if (!runtime || !thread || !xam || ctx.r3.u32 > 3) { ctx.r3.u64 = 0x80070057; return; }
  std::vector<uint8_t> data(268, 0);
  std::memcpy(data.data(), "EPIX", 4);
  rex::memory::store_and_swap<uint32_t>(data.data() + 4, ctx.r3.u32);
  rex::memory::store_and_swap<uint32_t>(data.data() + 8, ctx.r4.u32);
  if (const uint32_t asset = ctx.r5.u32) {
    for (uint32_t i = 0; i < 127; ++i) {
      const uint64_t address = uint64_t(asset) + i * 2;
      if (address > UINT32_MAX - 1) { ctx.r3.u64 = 0x80070057; return; }
      const auto character = runtime->GetGuestMemory().Load<rex::be_u16>(uint32_t(address));
      if (!character) { ctx.r3.u64 = 0x80070057; return; }
      if (!uint16_t(*character)) break;
      rex::memory::store_and_swap<uint16_t>(data.data() + 12 + i * 2, uint16_t(*character));
    }
  }
  const auto original = runtime->GetFileSystem().ResolveHostPath(path);
  if (!original || !std::filesystem::is_regular_file(*original)) {
    ctx.r3.u64 = 0x80070002; return;
  }
  auto& loader = xam->GetLoaderState();
  loader.launch_data = std::move(data);
  loader.launch_data_present = true;
  loader.launch_path = path;
  loader.launch_flags = 0;
  loader.exit_request = rex::xam::XAMLoaderState::ExitRequest::None;
  REXLOG_INFO("17559: launching original avatar editor user={} command={:08X}", ctx.r3.u32, ctx.r4.u32);
  runtime->GetTitleExit().TerminateTitle();
}
}
#ifndef X360N_RUNTIME_IMPORT_TESTS
REX_HOOK_RAW(__imp__XamLaunchAvatarEditor) { dash17559::LaunchAvatarEditor(ctx, base); }
#endif
