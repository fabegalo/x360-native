// Bridge to the original Retail 2.0.17559.0 avatar algorithms, for any title
// started from the dashboard 17559 session (avatar_service_17559.cmake).
// Console services (files, memory, threads and completion events/APCs) remain
// owned by the SDK. No XAM entry point, app manager, worker thread or global heap
// is initialized.
//
// On by default. The original files come only from the session dashboard 17559
// profile: the supervisor verifies them (preparation.toml [avatar], SHA-256) and
// passes their paths; a title never searches for or shares another version's XAM.
// The code runs in that dashboard's single XAM image, shared with its Guide.
#include <rex/filesystem/file_system.h>
#include <rex/logging/log_category.h>
#include <rex/memory.h>
#include <rex/string/text.h>
#include <rex/ppc/context.h>
#include <rex/ppc/hook.h>
#include <rex/kernel/title_runtime.h>
#include <rex/kernel/function_dispatcher.h>
#include <rex/kernel/thread_state.h>
#include <rex/kernel/heap.h>
#include <rex/kernel/module.h>
#include <rex/kernel/object/module_object.h>
#include <rex/kernel/object/object_table.h>
#include <rex/kernel/thread_registry.h>
#include <rex/kernel/types/io.h>

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <mutex>

#include "../launch_handoff.h"
#include "avatar_aot_catalog.h"
#include "xam17559_static_init.h"
#include "xam17559_profile.h"
#include "../../../src/supervisor/fs_io.h"

namespace {
using namespace x360n::avatar;
std::mutex service_mutex;
auto* Runtime() { return REX_RUNTIME(); }
auto* Memory() {
  auto* thread = rex::kernel::ThreadState::Get();
  REX_CHECK(thread && thread->GetRuntime() == Runtime(), "Original avatar service requires its title thread");
  return thread->GetAddressSpace();
}
auto* Functions() {
  const auto executable = Runtime()->GetModuleRegistry().GetExecutable();
  REX_CHECK(executable, "Original avatar executable is unavailable");
  auto module = Runtime()->GetObjectTable().Get<rex::kernel::ModuleObject>(*executable);
  REX_CHECK(module && module->processor_module, "Original avatar executable image is unavailable");
  return module->processor_module->GetFunctionDispatcher();
}
uint8_t* Host(uint32_t p) { return Memory()->TranslateVirtual<uint8_t*>(p); }
uint32_t Read(uint32_t p) {
  return rex::memory::load_and_swap<uint32_t>(Host(p));
}
void Put(uint32_t p, uint32_t v) {
  rex::memory::store_and_swap<uint32_t>(Host(p), v);
}
uint32_t Call(uint32_t fn, std::initializer_list<uint64_t> args) {
  std::vector<uint64_t> a(args);
  auto* thread = rex::kernel::ThreadState::Get();
  if (!Functions()->Run(thread, fn, a)) return 0xDEADBABE;
  return thread->GetContext()->r3.u32;
}
struct Allocation {
  uint32_t p;
  explicit Allocation(uint32_t n) : p(Memory()->SystemHeapAlloc(n, 4096)) {}
  ~Allocation() {
    if (p) Memory()->SystemHeapFree(p);
  }
};
struct Service {
  AvatarToc toc;
  AotAvatarCatalog catalog{*Memory(), Call};
  Allocation callbacks{4096};
  uint32_t coordinates = 1, protocol = 4;
};
// Explicit Shutdown destroys guest resources while Runtime is still alive.
// A process exit without Shutdown leaves cleanup to the owning Runtime.
Service* service = nullptr;
bool mounted = false;
uint32_t Complete(uint32_t overlap, uint32_t hr) {
  if (!overlap) return hr;
  if (!Memory()->IsGuestRangeAccessible(overlap, sizeof(rex::kernel::XOVERLAPPED),
      rex::kernel::kMemoryProtectRead | rex::kernel::kMemoryProtectWrite)) return kAssetsInvalid;
  // XAM message APIs return an HRESULT for submission (0 when accepted).
  // XOVERLAPPED.InternalLow is Win32; ExtendedError is the operation HRESULT.
  auto* dispatcher = REX_INTERFACE(rex::kernel::IOverlappedDispatcher);
  REX_CHECK(dispatcher, "Original avatar completion service unavailable");
  dispatcher->Complete(overlap, {.result = hr ? 1627u : 0u, .extended_error = hr, .length = 0});
  return 0;
}
template <class F>
void Invoke(PPCContext& ctx, const char* name, F fn) {
  std::lock_guard lock(service_mutex);
  PPCContext saved = ctx;
  const auto hr = fn();
  ctx = saved;
  ctx.fpscr.RestoreGuestBits(saved.fpscr.csr);
  ctx.r3.u64 = hr;
  REXLOG_INFO("avatar-service: {} -> {:08X}", name, hr);
}
// Without the avatar library's static initializers (xam17559_static_init.h)
// the skeleton dequantization axis scales stayed (2, 0, 0): every bone lost its
// Y/Z translation and rotation, and Motocross Madness's animated rider broke
// apart. Run exactly that block of the original table, in order, after
// verifying each entry.
bool RunAvatarStaticInitializers() {
  for (size_t i = 0; i < kXam17559AvatarInitializers.size(); ++i) {
    const auto fn = Read(kXam17559AvatarInitializerTable + uint32_t(4 * i));
    if (fn != kXam17559AvatarInitializers[i] ||
        !Functions()->GetFunction(fn)) {
      REXLOG_ERROR("avatar-service: initializer {} is {:08X}, expected {:08X}", i,
                   fn, kXam17559AvatarInitializers[i]);
      return false;
    }
  }
  for (auto fn : kXam17559AvatarInitializers) Call(fn, {});
  return true;
}

uint32_t Initialize(uint32_t version, uint32_t coord, uint32_t processor,
                    uint32_t callbacks, uint32_t buffer, uint32_t size) {
  if (!x360n::GetLaunchSettings().avatar_service.Get()) return kAssetsFailure;
  if (service || !SupportedAvatarProtocol(version) || coord > 1 || processor > 5 || !callbacks ||
      !buffer || (buffer & 15) || size < 0x300000)
    return kAssetsInvalid;
  const auto xam = rex::string::to_path(x360n::GetLaunchSettings().avatar_xam_17559.Get());
  const auto path = rex::string::to_path(x360n::GetLaunchSettings().avatar_catalog_17559.Get());
  if (xam.empty() || path.empty() ||
      x360n::GetLaunchSettings().dashboard_version.Get() != "2.0.17559.0") {
    // No search for files and no other version's XAM: only the session
    // dashboard 17559 provides them (supervisor, preparation.toml [avatar]).
    REXLOG_ERROR(
        "avatar-service: the session did not provide the Retail 2.0.17559.0 "
        "xam.xex and AvatarAssetPack.toc (session dashboard '{}'); start the "
        "title from the dashboard 17559 session",
        x360n::GetLaunchSettings().dashboard_version.Get());
    return 0x80070002;
  }
  auto* fs = &Runtime()->GetFileSystem();
  // One original XAM image per process, as on the console. The session
  // dashboard's system UI host binds it (its own verified AOT, also used by
  // the Guide); a second copy cannot occupy 0x815F0000 next to it. Accept it
  // only if it is the very file the supervisor verified for this service.
  const auto& shared = x360n::SystemXamModulePath();
  const auto entry = fs->ResolveHostPath(shared);
  std::error_code same_error;
  if (!entry || !x360n::io::equivalent(*entry, xam, same_error)) {
    REXLOG_ERROR(
        "avatar-service: the session dashboard 17559 system UI host provides no "
        "XAM image matching {} ('{}')",
        x360n::GetLaunchSettings().avatar_xam_17559.Get(), shared);
    return 0x80070002;
  }
  if (!mounted) {
    rex::filesystem::MountEntry catalog_mount;
    catalog_mount.path = "\\Device\\X360nAvatarCatalog";
    catalog_mount.source = path.parent_path(); // Default host-directory mount is read only.
    if (!fs->Mount(catalog_mount)) return kAssetsFailure;
    mounted = true;
  }
  const auto loaded = Runtime()->GetModuleRegistry().LoadUserModule(shared, false);
  if (!loaded) return kAssetsFailure;
  {
    auto module = Runtime()->GetObjectTable().Get<rex::kernel::ModuleObject>(*loaded);
    if (!module || !module->processor_module ||
        module->processor_module->GetBaseAddress() != 0x815F0000 ||
        module->processor_module->GetImageSize() != 0x610000)
      return kAssetsFailure;
  }
  REXLOG_INFO("avatar-service: using the session XAM image {}", shared);
  if (!RunAvatarStaticInitializers()) return kAssetsFailure;
  for (uint32_t i = 0; i < 5; ++i)
    if (!Functions()->GetFunction(Read(callbacks + 4 * i))) {
      REXLOG_ERROR("avatar-service: callback {} has no AOT entry: {:08X}", i, Read(callbacks + 4 * i));
      return kAssetsInvalid;
    }
  x360n::io::ifstream in(path, std::ios::binary);
  std::string error;
  auto toc = AvatarToc::Parse({std::istreambuf_iterator<char>(in), {}}, &error);
  if (!toc) {
    REXLOG_ERROR("avatar-service: catalog: {}", error);
    return kAssetsFailure;
  }
  auto candidate = std::make_unique<Service>();
  candidate->coordinates = coord;
  candidate->protocol = version;
  candidate->toc = std::move(*toc);
  if (!candidate->callbacks.p) return kAssetsNoMemory;
  std::memcpy(Host(candidate->callbacks.p), Host(callbacks), 20);
  ScopedXamProfile profile(*Memory(), candidate->callbacks.p, coord, version);
  auto hr =
      candidate->catalog.Open("\\Device\\X360nAvatarCatalog\\" +
                              path.filename().string());
  if (hr) return hr;
  // Readiness is demonstrated by producing a complete original avatar, not by
  // changing the return value of the SDK's failed Initialize.
  std::vector<std::array<uint8_t, kMetadataSize>> metadata;
  hr = candidate->catalog.Generate(1, 1, metadata);
  if (hr) return hr;
  AotAssetsStats stats;
  AssetsRequest request(
      MakeAotMetadataAssetsBackend(*Memory(), Call, candidate->toc, metadata[0],
                                   0xFFF, candidate->callbacks.p, stats, {}, coord, version));
  while (request.status() == kAssetsPending) request.Step();
  hr = request.status();
  request.Release();
  if (hr || !stats.guards || stats.allocations != stats.frees)
    return hr ? hr : kAssetsFailure;
  service = candidate.release();
  REXLOG_INFO(
      "avatar-service: READY: original catalog, callbacks and full asset "
      "assembly available");
  return 0;
}
uint32_t MipMaps(uint32_t result, uint32_t size, uint32_t output) {
  if (!result || !output || (output & 4095) || Read(result + 4) ||
      Read(result + 8) > 13)
    return kAssetsInvalid;
  std::vector<uint32_t> textures;
  for (uint32_t i = Read(result + 8); i-- > 0;) {
    auto desc = Read(result + 16) + i * 52;
    if (Read(desc + 24) > 234) return kAssetsInvalid;
    for (uint32_t j = Read(desc + 24); j-- > 0;)
      if (!Call(0x81971060, {desc, j}))
        textures.push_back(Read(desc + 48) + j * 44);
  }
  if (textures.size() > 234) return kAssetsInvalid;
  std::stable_sort(textures.begin(), textures.end(),
                   [](uint32_t a, uint32_t b) {
                     return uint64_t(Read(a + 4)) * Read(a + 8) >
                            uint64_t(Read(b + 4)) * Read(b + 8);
                   });
  Allocation scratch(0xA0000);
  if (!scratch.p) return kAssetsNoMemory;
  uint32_t used = 0;
  for (auto texture : textures) {
    if (!Call(0x81978C90,
              {texture, 0, 0xA0000, scratch.p, size - used, output + used}))
      return kAssetsFailure;
    const auto bytes = Read(texture + 16);
    if (bytes > size - used) return kAssetsFailure;
    used += bytes;
  }
  REXLOG_INFO("avatar-service: mipmaps textures={} bytes={}", textures.size(),
              used);
  return 0;
}
uint32_t Animation(uint32_t idptr, uint32_t flags, uint32_t output) {
  if (!idptr || !output || flags) return kAssetsInvalid;
  auto id = AssetId::FromBytes(std::span<const uint8_t, 16>(Host(idptr), 16));
  std::string error;
  auto index = ResolveAsset(service->toc, id, &error);
  if (!index) {
    REXLOG_ERROR("avatar-service: animation ID: {}", error);
    return 0x80070490;
  }
  auto blob = service->toc.Blob(*index);
  if (blob.size() < 32 || std::memcmp(blob.data(), "STRB", 4) || blob[4] != 1 ||
      std::memcmp(blob.data() + 6, Host(0x81632F64), 16))
    return kAssetsInvalid;
  for (size_t p = 32; p < blob.size();) {
    if (blob.size() - p < 12) return kAssetsInvalid;
    const auto size = rex::memory::load_and_swap<uint32_t>(blob.data() + p + 1);
    const auto padded = (uint64_t(size) + 3) & ~uint64_t(3);
    if (padded > blob.size() - p - 12) return kAssetsInvalid;
    if (blob[p] == 1) {
      Allocation stream(size + 0x100);
      if (!stream.p) return kAssetsNoMemory;
      std::memcpy(Host(stream.p + 0x100), blob.data() + p + 12, size);
      Call(0x8197AC30, {stream.p, stream.p + 0x100, size, 0});
      auto ok = Call(0x81977310, {output, stream.p});
      REXLOG_INFO("avatar-service: animation record={} decoded={} payload={}",
                  *index, ok, Read(output + 22920));
      return ok ? 0 : kAssetsFailure;
    }
    p += 12 + size_t(padded);
  }
  return kAssetsInvalid;
}
}  // namespace

REX_HOOK_RAW(__imp__XamAvatarInitialize) {
  const uint32_t version = ctx.r3.u32, coord = ctx.r4.u32,
                 processor = ctx.r5.u32, callbacks = ctx.r6.u32,
                 buffer = ctx.r7.u32, size = ctx.r8.u32;
  Invoke(ctx, "Initialize", [&] {
    REXLOG_INFO("avatar-service: Initialize version={} coordinates={} processor={} callbacks={:08X} buffer={:08X} size={:X}",
                version, coord, processor, callbacks, buffer, size);
    return Initialize(version, coord, processor, callbacks, buffer, size);
  });
}
REX_HOOK_RAW(__imp__XamAvatarShutdown) {
  Invoke(ctx, "Shutdown", [&] {
    delete service;
    service = nullptr;
    return 0u;
  });
}
REX_HOOK_RAW(__imp__XamAvatarGetMetadataRandom) {
  const auto body = ctx.r3.u32, count = ctx.r4.u32, output = ctx.r5.u32,
             overlap = ctx.r6.u32;
  Invoke(ctx, "GetMetadataRandom", [&] {
    if (!service || !output) return kAssetsInvalid;
    ScopedXamProfile profile(*Memory(), service->callbacks.p, service->coordinates, service->protocol);
    std::vector<std::array<uint8_t, kMetadataSize>> metadata;
    auto hr = service->catalog.Generate(body, count, metadata);
    if (!hr)
      for (size_t i = 0; i < metadata.size(); ++i)
        std::memcpy(Host(output) + i * kMetadataSize, metadata[i].data(),
                    kMetadataSize);
    return Complete(overlap, hr);
  });
}
// GetManifestLocalUser/SetManifest: avatar_profile_manifest.cpp (shared with the MiniCreator).

REX_HOOK_RAW(__imp__XamAvatarManifestGetBodyType) {
  const auto metadata = ctx.r3.u32;
  Invoke(ctx, "ManifestGetBodyType", [&] {
    return metadata ? BodyType(std::span<const uint8_t, kMetadataSize>(
                          Host(metadata), kMetadataSize))
                    : 0u;
  });
}
REX_HOOK_RAW(__imp__XamAvatarGetAssetsResultSize) {
  const auto mask = ctx.r3.u32, result = ctx.r4.u32, gpu = ctx.r5.u32;
  Invoke(ctx, "GetAssetsResultSize", [&] {
    if (!mask || (mask & ~0x1FFFu) || !result || !gpu) return kAssetsInvalid;
    auto size = ResultSizeFor(uint16_t(mask));
    Put(result, size.result);
    Put(gpu, size.gpu_resources);
    return 0u;
  });
}
REX_HOOK_RAW(__imp__XamAvatarGetAssets) {
  const auto metadata = ctx.r3.u32, mask = ctx.r4.u32, flags = ctx.r5.u32,
             result = ctx.r6.u32, gpu = ctx.r7.u32, overlap = ctx.r8.u32;
  Invoke(ctx, "GetAssets", [&] {
    // Retail 81967858 accepts 0x30000 for caller-supplied partial previews:
    // neither insert default clothing nor require a complete dressed avatar.
    const bool partial_preview = flags == 0x30000;
    if (!service || !metadata || !mask || (mask & ~0x1FFFu) || (flags > 1 && !partial_preview) ||
        !result || !gpu) {
      REXLOG_WARN("avatar-service: rejected assets mask={:X} flags={:08X} metadata={:08X} result={:08X} gpu={:08X}",
                  mask, flags, metadata, result, gpu);
      return kAssetsInvalid;
    }
    ScopedXamProfile profile(*Memory(), service->callbacks.p, service->coordinates, service->protocol);
    auto size = ResultSizeFor(uint16_t(mask));
    AotAssetsStats stats;
    AssetsRequest request(MakeAotMetadataAssetsBackend(
        *Memory(), Call, service->toc,
        std::span<const uint8_t, kMetadataSize>(Host(metadata), kMetadataSize),
        uint16_t(mask), service->callbacks.p, stats,
        {result, size.result, gpu, size.gpu_resources}, service->coordinates, service->protocol));
    while (request.status() == kAssetsPending) request.Step();
    auto hr = request.status();
    request.Release();
    REXLOG_INFO(
        "avatar-service: assets mask={:X} flags={} decoded={} applied={} "
        "finalized={} guards={} result={:08X}",
        mask, flags, stats.decoded, stats.applied, stats.finalized,
        stats.guards, hr);
    return Complete(overlap, hr);
  });
}
REX_HOOK_RAW(__imp__XamAvatarGenerateMipMaps) {
  const auto result = ctx.r3.u32, size = ctx.r5.u32, output = ctx.r6.u32,
             overlap = ctx.r7.u32;
  Invoke(ctx, "GenerateMipMaps", [&] {
    if (!service) return kAssetsFailure;
    ScopedXamProfile profile(*Memory(), service->callbacks.p, service->coordinates, service->protocol);
    return Complete(overlap, MipMaps(result, size, output));
  });
}
REX_HOOK_RAW(__imp__XamAvatarLoadAnimation) {
  const auto id = ctx.r3.u32, flags = ctx.r4.u32, output = ctx.r5.u32,
             overlap = ctx.r6.u32;
  Invoke(ctx, "LoadAnimation", [&] {
    if (!service) return kAssetsFailure;
    ScopedXamProfile profile(*Memory(), service->callbacks.p, service->coordinates, service->protocol);
    return Complete(overlap, Animation(id, flags, output));
  });
}
REX_HOOK_RAW(__imp__XamAvatarSetCustomAsset) {
  Invoke(ctx, "SetCustomAsset", [] { return 0x80004001u; });
}

REX_HOOK_RAW(__imp__XamAvatarBeginEnumAssets) {
  const auto user = ctx.r3.u32, type = ctx.r4.u32, mask = ctx.r5.u32,
             body = ctx.r6.u32, flags = ctx.r7.u32, overlap = ctx.r8.u32;
  Invoke(ctx, "BeginEnumAssets", [&] {
    if (!service) return kAssetsInvalid;
    ScopedXamProfile profile(*Memory(), service->callbacks.p, service->coordinates, service->protocol);
    return Complete(overlap, service->catalog.BeginEnumeration(user, type, mask, uint8_t(body), flags));
  });
}
REX_HOOK_RAW(__imp__XamAvatarEnumAssets) {
  const auto output = ctx.r3.u32, count = ctx.r4.u32, overlap = ctx.r5.u32;
  Invoke(ctx, "EnumAssets", [&] {
    if (!service) return kAssetsInvalid;
    ScopedXamProfile profile(*Memory(), service->callbacks.p, service->coordinates, service->protocol);
    return Complete(overlap, service->catalog.Enumerate(output, count));
  });
}
REX_HOOK_RAW(__imp__XamAvatarEndEnumAssets) {
  const auto overlap = ctx.r3.u32;
  Invoke(ctx, "EndEnumAssets", [&] {
    if (!service) return kAssetsInvalid;
    ScopedXamProfile profile(*Memory(), service->callbacks.p, service->coordinates, service->protocol);
    return Complete(overlap, service->catalog.EndEnumeration());
  });
}
REX_HOOK_RAW(__imp__XamAvatarGetAssetIcon) {
  const auto id = ctx.r3.u32, flags = ctx.r4.u32, count = ctx.r5.u32,
             output = ctx.r6.u32, overlap = ctx.r7.u32;
  Invoke(ctx, "GetAssetIcon", [&] {
    if (!service) return kAssetsInvalid;
    ScopedXamProfile profile(*Memory(), service->callbacks.p, service->coordinates, service->protocol);
    const auto hr = service->catalog.LoadIcon(id, flags, count, output);
    REXLOG_INFO("avatar-service: icon id={:08X} output={:08X} result={:08X}", id, output, hr);
    return Complete(overlap, hr);
  });
}
