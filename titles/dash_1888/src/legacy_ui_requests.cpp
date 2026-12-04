#include "system_ui_request.h"
#include "system_ui.h"
#include <rex/xam/title_lifecycle.h>
#include <rex/xam/system_ui.h>
#include <rex/kernel/title_runtime.h>
#include <rex/kernel/heap.h>
#include <rex/kernel/object/kernel_thread.h>
#include <rex/kernel/module.h>
#include <rex/kernel/object/module_object.h>
#include <rex/kernel/object/object_table.h>
#include <rex/logging/log_category.h>
#include <rex/ppc/hook.h>
#include <rex/memory.h>
#include <cstring>

namespace {
uint32_t Request(uint32_t message, uint32_t user, uint32_t size) {
  auto* memory = rex::kernel::KernelThread::GetCallingThread()->GetAddressSpace();
  auto* services = REX_INTERFACE(rex::xam::IXAMTitleServices);
  auto* xam = services ? &services->GetSystemUI() : nullptr;
  if (!xam || !xam->system_ui_request) return 0x80070490u;
  const auto request = memory->SystemHeapAlloc(size);
  if (!request) return 0x8007000Eu;
  std::memset(memory->TranslateVirtual(request), 0, size);
  rex::memory::store_and_swap<uint32_t>(memory->TranslateVirtual(request), user);
  const auto result = xam->system_ui_request(message, request, size);
  memory->SystemHeapFree(request);
  return result;
}
}
std::optional<uint32_t> dash1888::EnsureSystemXam(rex::kernel::TitleRuntime& runtime) {
  auto& registry = runtime.GetModuleRegistry();
  // GetModule resolves guest aliases to the module's canonical path before lookup.
  if (const auto existing = registry.GetModule("game:\\xam.xex", true)) return existing;
  const auto loaded = registry.LoadUserModule("game:\\xam.xex", false);
  return loaded ? std::optional<uint32_t>(*loaded) : std::nullopt;
}
// The original 1888 export takes only the controller (818E6A08); r4 is not
// a modern mode argument. Keep this adapter private to this dashboard build.
REX_HOOK_RAW(__imp__XamShowCreateProfileUI) {
  ctx.r3.u64 = ctx.r3.u32 < 4 ? Request(0x2100E, ctx.r3.u32, 16) : 87;
}
REX_HOOK_RAW(__imp__XamShowGamerCardUI) {
  ctx.r3.u64 = ctx.r3.u32 < 4 ? Request(0x21008, ctx.r3.u32, 24) : 87;
}
// The local identity/settings service does not expose a console profile volume
// (GPD/dictionary files). VK checks the Win32 result and uses its own empty
// dictionary path. Never treat a stub's unchanged XUID as a successful mount.
REX_HOOK_RAW(__imp__XamProfileOpen) { ctx.r3.u64 = 50; /* ERROR_NOT_SUPPORTED */ }

// 818DB4B0 uses the original XAM's embedded gamercrd archive. The extracted-file
// locator cannot serve this revision, including first logon before the Guide.
REX_HOOK_RAW(__imp__XamBuildGamercardResourceLocator) {
  auto& runtime = *REX_RUNTIME();
  const auto loaded = dash1888::EnsureSystemXam(runtime);
  auto module = runtime.GetObjectTable().Get<rex::kernel::ModuleObject>(loaded.value_or(0));
  const auto address = module ? module->GetExportAddress(runtime, 0x31D) : 0;
  const auto original = runtime.FindFunction(address);
  const auto hmodule = module ? module->hmodule_ptr : 0;
  module = {}; // No object pin spans original guest execution.
  if (address != 0x818DB4B0 || !original) {
    REXLOG_ERROR("1888 gamercard: original XAM resource locator unavailable");
    ctx.r3.u64 = 0x80004001u;
    return;
  }
  // Original XAM entry 818E7EA0 publishes this identity; its scheduler is not run.
  rex::memory::store_and_swap<uint32_t>(base + 0x81AAF6B8, hmodule);
  (*original)(ctx, base);
}
