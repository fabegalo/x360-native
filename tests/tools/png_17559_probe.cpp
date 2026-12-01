#include "tool_sdk.h"
// CPU contract probe of the verified original 17559 PNG encoder. No UI,
// entrypoint, GPU, user storage or achievements; all buffers are disposable.
#include "../supervisor/scratch.h"
#include "../../titles/common/system_ui_context.h"
#include "../../titles/common/guest_fault_context.h"
#include "../../titles/dash_17559/src/original_assets.h"
#include <rex/xam/task_context.h>
#include <rex/ui/image_decode.h>
#include <array>
#include <cstring>
#include <iostream>
#include <windows.h>

extern "C" REX_FUNC(__imp__XamPngEncode);
extern "C" REX_FUNC(__imp__XamPngEncodeEx);
extern "C" REX_FUNC(__imp__XamPngDecode);
extern "C" REX_FUNC(__imp__XamWriteGamerTileEx);

int main(int argc, char** argv) {
  const bool public_api = argc == 4 && std::string(argv[3]) == "--public-api";
  if (argc != 3 && !public_api) return 2;
  SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
  for (const auto& asset : dash17559::kOriginalAssets) {
    if (asset.path != "system/xam_ui.xex") continue;
    const auto error = x360n::VerifyDashboardAssets(argv[1], "17559", {&asset, 1});
    if (!error.empty()) { std::cerr << error << '\n'; return 8; }
  }
  const auto work = UniqueTempPath("png17559");
  if (!std::filesystem::create_directory(work)) return 9;
  struct Cleanup {
    std::filesystem::path path;
    ~Cleanup() {
      std::error_code ec;
      const auto resolved = std::filesystem::weakly_canonical(path, ec);
      if (!ec && resolved.parent_path() == std::filesystem::weakly_canonical(std::filesystem::temp_directory_path()) &&
          resolved.filename().string().starts_with("x360n_png17559_")) std::filesystem::remove_all(resolved, ec);
    }
  } cleanup{work};
  x360n::DiagnosticToolApp app("png_17559_probe",work);
  if(!app.Start())return 5;
  auto tool=app.Open(std::filesystem::absolute(argv[1]));if(!tool)return 5;
  auto& rt=tool->GetRuntime();
  const auto dll = std::filesystem::absolute(argv[2]).replace_extension().string();
  rt.GetModuleRegistry().RegisterRecompiledModule("xam_ui.xex", "game:\\system\\xam_ui.xex", dll.c_str());
  auto module = rt.GetModuleRegistry().LoadUserModule("game:\\system\\xam_ui.xex", false);
  if (!module) return 4;
  x360n::GuestFaultContext fault;
  if (!fault.Start(rt, work / "fault.ppc.txt")) return 10;
  std::cout << "diagnostic=" << work.string() << std::endl;
  bool passed = true;
  auto caller = rt.GetThreadRegistry().LaunchHostThread("png_17559 probe",512*1024,[&] {
    x360n::SystemUiContext context(*(&rex::kernel::GetAddressSpace(rt)));
    const auto block = (&rex::kernel::GetAddressSpace(rt))->SystemHeapAlloc(65536);
    if (!block) { passed = false; return 0; }
    auto* base = (&rex::kernel::GetAddressSpace(rt))->GetVirtualMembase();
    auto put = [&](uint32_t offset, uint32_t value) {
      rex::memory::store_and_swap<uint32_t>(base + block + offset, value);
    };
    auto get = [&](uint32_t offset) { return rex::memory::load_and_swap<uint32_t>(base + block + offset); };
    for (unsigned test = 0; test < 3; ++test) {
      const uint32_t flags = test == 1 ? 1 : 0;
      const uint32_t capacity = test == 2 ? 16 : 32768;
      std::memset(base + block, 0xCD, 65536);
      // Original API consumes a pitch, not necessarily tightly packed rows.
      for (uint32_t y = 0; y < 8; ++y)
        for (uint32_t x = 0; x < 8; ++x)
          put(256 + y * 48 + x * 4, 0x11223344);
      put(0, block + 256); put(4, 8); put(8, 8); put(12, 48);
      put(16, block + 4096); put(20, block + 64); put(24, flags); put(28, 0);
      put(64, capacity); put(68, 0);
      uint64_t args[]{block, block + 68};
      uint32_t result;
      if (public_api) {
        auto* ctx = context.thread_state()->GetContext();
        ctx->r3.u64 = block + 256; ctx->r4.u64 = 8; ctx->r5.u64 = 8; ctx->r6.u64 = 48;
        ctx->r7.u64 = block + 4096; ctx->r8.u64 = block + 64; ctx->r9.u64 = flags; ctx->r10.u64 = 0;
        if (flags) __imp__XamPngEncodeEx(*ctx, base); else __imp__XamPngEncode(*ctx, base);
        result = ctx->r3.u32;
        put(68, get(64)); // Public API exposes its byte count through size*.
      } else {
        result = rex::xam::RunSystemTask([&] {
          return uint32_t((&rex::kernel::GetFunctionDispatcher(rt))->ExecuteTrap(context.thread_state(), 0x816B0BA8, args, 2));
        });
      }
      int width = 0, height = 0;
      const auto size = get(64);
      std::vector<uint8_t> pixels;
      if (size <= 32768) pixels = rex::ui::DecodeImageRGBA(base + block + 4096, size, width, height);
      bool valid = size == get(68) && size <= capacity && base[block + 4095] == 0xCD &&
          base[block + 4096 + capacity] == 0xCD;
      if (test == 2) valid &= int32_t(result) < 0;
      else {
        valid &= result == 0 && width == 8 && height == 8 && pixels.size() == 256;
        const std::array<uint8_t, 4> expected = flags
            ? std::array<uint8_t, 4>{17,34,51,68} : std::array<uint8_t, 4>{34,51,68,255};
        for (size_t i = 0; i < pixels.size(); ++i) valid &= pixels[i] == expected[i % 4];
        if (public_api) {
          auto* ctx = context.thread_state()->GetContext();
          ctx->r3.u64 = block + 4096; ctx->r4.u64 = size;
          ctx->r5.u64 = block + 40000; ctx->r6.u64 = 256;
          ctx->r7.u64 = 0; ctx->r8.u64 = 0; ctx->r9.u64 = 0;
          __imp__XamPngDecode(*ctx, base);
          std::cout << "raw_decode result=" << std::hex << ctx->r3.u32 << std::dec << " ARGB=";
          for (unsigned c = 0; c < 4; ++c)
            std::cout << (c ? "," : "") << unsigned(base[block + 40000 + c]);
          std::cout << std::endl;
          // The original system API writes ARGB; the editor rotates each word
          // before consuming RGBA. Compare independently decoded source pixels.
          valid &= ctx->r3.u32 == 0 && base[block + 39999] == 0xCD && base[block + 40256] == 0xCD;
          for (size_t i = 0; i < 256; ++i)
            valid &= base[block + 40000 + i] == expected[(i + 3) % 4];
          ctx->r3.u64 = block + 4096; ctx->r4.u64 = size;
          ctx->r5.u64 = block + 40000; ctx->r6.u64 = 255;
          ctx->r7.u64 = 0; ctx->r8.u64 = 0; ctx->r9.u64 = 0;
          __imp__XamPngDecode(*ctx, base);
          valid &= int32_t(ctx->r3.u32) < 0;
        }
      }
      passed &= valid;
      std::cout << "flags=" << flags << " capacity=" << capacity << " result=" << std::hex << result << std::dec
                << " bytes=" << size << " size=" << width << 'x' << height;
      if (pixels.size() >= 4) std::cout << " RGBA=" << unsigned(pixels[0]) << ',' << unsigned(pixels[1])
                                     << ',' << unsigned(pixels[2]) << ',' << unsigned(pixels[3]);
      std::cout << " valid=" << valid << std::endl;
    }
    (&rex::kernel::GetAddressSpace(rt))->SystemHeapFree(block);
    if (public_api) {
      // Exercise the actual original encoder -> native profile-write boundary
      // with both sizes supplied by the original capture path. Private runtime
      // profile only; no dashboard entrypoint or achievement award is invoked.
      auto* profiles = (&REX_INTERFACE(rex::xam::IXAMTitleServices)->GetUserProfile());
      uint64_t xuid = 0;
      if (profiles->CreateLocal("PngProbe", &xuid) || profiles->SetLocalSession(xuid)) {
        passed = false; return 0;
      }
      const auto image = (&rex::kernel::GetAddressSpace(rt))->SystemHeapAlloc(131072);
      if (!image) { passed = false; return 0; }
      std::array<std::vector<uint8_t>, 2> pngs;
      for (unsigned i = 0; i < 2; ++i) {
        const uint32_t side = i ? 32 : 64, pitch = side * 4 + 16;
        for (uint32_t y = 0; y < side; ++y) for (uint32_t x = 0; x < side; ++x)
          rex::memory::store_and_swap<uint32_t>(base + image + 256 + y * pitch + x * 4, 0x11223344);
        rex::memory::store_and_swap<uint32_t>(base + image + 64, 32768);
        auto* ctx = context.thread_state()->GetContext();
        ctx->r3.u64 = image + 256; ctx->r4.u64 = side; ctx->r5.u64 = side; ctx->r6.u64 = pitch;
        ctx->r7.u64 = image + 32768; ctx->r8.u64 = image + 64; ctx->r9.u64 = 1; ctx->r10.u64 = 0;
        __imp__XamPngEncodeEx(*ctx, base);
        const auto size = rex::memory::load_and_swap<uint32_t>(base + image + 64);
        if (ctx->r3.u32 || !size || size > 32768) { passed = false; break; }
        pngs[i].assign(base + image + 32768, base + image + 32768 + size);
      }
      if (!pngs[0].empty() && !pngs[1].empty()) {
        std::memcpy(base + image + 32768, pngs[0].data(), pngs[0].size());
        std::memcpy(base + image + 65536, pngs[1].data(), pngs[1].size());
        PPCContext writer{}; writer.r1.u64 = image + 98304;
        writer.r3.u64 = 0; writer.r4.u64 = 0x32; writer.r5.u64 = 0xFFFE07D1;
        writer.r6.u64 = 1; writer.r7.u64 = 2;
        writer.r9.u64 = image + 32768; writer.r10.u64 = image + 65536;
        rex::memory::store_and_swap<uint32_t>(base + writer.r1.u32 + 0x54, uint32_t(pngs[0].size()));
        rex::memory::store_and_swap<uint32_t>(base + writer.r1.u32 + 0x5C, uint32_t(pngs[1].size()));
        rex::memory::store_and_swap<uint32_t>(base + writer.r1.u32 + 0x64, 0);
        __imp__XamWriteGamerTileEx(writer, base);
        bool valid = writer.r3.u32 == 0;
        for (bool personal : {false, true}) for (unsigned i = 0; i < 2; ++i) {
          std::vector<uint8_t> stored;
          valid &= profiles->ReadPicture(xuid, personal, i != 0, stored) == 0 && stored == pngs[i];
          int width = 0, height = 0;
          const auto pixels = rex::ui::DecodeImageRGBA(stored.data(), stored.size(), width, height);
          const int side = i ? 32 : 64;
          valid &= width == side && height == side && pixels.size() == size_t(side * side * 4);
          constexpr std::array<uint8_t, 4> expected{17,34,51,68};
          for (size_t byte = 0; byte < pixels.size(); ++byte) valid &= pixels[byte] == expected[byte % 4];
        }
        passed &= valid;
        std::cout << "original_encode_profile_write_64_32 result=" << writer.r3.u32 << " valid=" << valid << std::endl;
      }
      (&rex::kernel::GetAddressSpace(rt))->SystemHeapFree(image);
    }
    return 0;
  });
  if (!caller) return 5;
  uint64_t timeout = uint64_t(-100'000'000ll);
  if (rt.GetThreadRegistry().GetObjectWaiter().WaitGuestObject(*caller, 0, 0, 0, &timeout)) ExitProcess(6);
    rex::kernel::CloseOwned(rt.GetObjectTable(),*caller);
  return passed ? 0 : 7;
}
