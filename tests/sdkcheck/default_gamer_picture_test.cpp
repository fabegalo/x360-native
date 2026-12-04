#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <rex/filesystem/file_system.h>
#include <rex/xam/user_profile.h>
#include <rex/kernel/thread_registry.h>
#include <rex/kernel/object/kernel_thread.h>
#include <rex/kernel/title_runtime.h>
#include "kernel/kernel_fixture.h"
#include "xam/xam_state.h"
#include "kernel/title_state.h"
#include <chrono>
#include <fstream>
#include <iterator>
#include <string>
#include <utility>
#include "picture_write_fixture.h"

extern "C" void __imp__XamWriteGamerTile(PPCContext&, uint8_t*);
extern "C" void __imp__XamGetDefaultSystemImage(PPCContext&, uint8_t*);
extern "C" void __imp__XamReadTile(PPCContext&, uint8_t*);

namespace {
std::vector<uint8_t> ReadBytes(const std::filesystem::path& path) {
  std::ifstream file(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(file), {}};
}
// XUIZ v1 (UTF-16BE names) / v3 (byte names): size, directory size, count,
// then {size, offset, name length, name} and the data.
std::vector<uint8_t> Xuiz(const std::vector<std::pair<std::string, std::vector<uint8_t>>>& files, uint32_t version = 3) {
  std::vector<uint8_t> directory, data;
  auto be32 = [](std::vector<uint8_t>& v, uint32_t x) { for (int s = 24; s >= 0; s -= 8) v.push_back(uint8_t(x >> s)); };
  for (const auto& [name, bytes] : files) {
    be32(directory, uint32_t(bytes.size())); be32(directory, uint32_t(data.size()));
    directory.push_back(uint8_t(name.size()));
    for (const auto c : name) { if (version == 1) directory.push_back(0); directory.push_back(uint8_t(c)); }
    data.insert(data.end(), bytes.begin(), bytes.end());
  }
  std::vector<uint8_t> out{'X', 'U', 'I', 'Z'};
  be32(out, version); be32(out, uint32_t(22 + directory.size() + data.size())); be32(out, 0);
  be32(out, uint32_t(directory.size()));
  out.push_back(uint8_t(files.size() >> 8)); out.push_back(uint8_t(files.size()));
  out.insert(out.end(), directory.begin(), directory.end());
  out.insert(out.end(), data.begin(), data.end());
  return out;
}
}  // namespace

TEST_CASE("Default system images retain original PNG bytes in title-owned memory",
          "[sdk][default-gamer-picture]") {
  using namespace picture_write_fixture;
  const auto version = GENERATE(1u, 3u);
  const auto root = std::filesystem::current_path() /
      ("x360n-system-picture-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  REQUIRE(std::filesystem::create_directory(root));
  {
    rex::test::KernelFixture fixture({}, {}, {}, {}, {}, root);
    auto& fs = rex::xam::CurrentTitle().file_system;
    REQUIRE(fs.Mount({.path = "\\SystemRoot", .source = root}));
    REQUIRE(fs.Link("media:", "\\SystemRoot"));
    fixture.RunOnGuestThread([&](rex::test::Caller& caller) {
      auto* base = caller.GetBase();
      const auto output = caller.Alloc(8); REQUIRE(output);
      auto invoke = [&](uint32_t image, uint32_t size) {
        PPCContext ctx{}; ctx.r3.u64 = image; ctx.r4.u64 = size;
        __imp__XamGetDefaultSystemImage(ctx, base); return ctx.r3.u32;
      };
      CHECK(invoke(0, output + 4) == 0x80070057);
      CHECK(invoke(output, 0xFFFFFFFE) == 0x80070057);
      CHECK(invoke(output, output + 4) == 0x80070002);
      CHECK(rex::memory::load_and_swap<uint32_t>(base + output) == 0);
      CHECK(rex::memory::load_and_swap<uint32_t>(base + output + 4) == 0);
      auto write_archive = [&](const std::vector<uint8_t>& png) {
        const auto archive = Xuiz({{"defaultsystemimage.png", png}}, version);
        std::ofstream out(root / "xam.xzp", std::ios::binary);
        out.write(reinterpret_cast<const char*>(archive.data()), archive.size());
      };
      auto corrupt = A64; corrupt[40] ^= 1;
      write_archive(corrupt);
      CHECK(invoke(output, output + 4) == 0x8007000D);
      write_archive(A64);
      REQUIRE(invoke(output, output + 4) == 0);
      const auto image = rex::memory::load_and_swap<uint32_t>(base + output);
      REQUIRE(image != 0);
      CHECK(rex::memory::load_and_swap<uint32_t>(base + output + 4) == A64.size());
      CHECK(std::vector<uint8_t>(base + image, base + image + A64.size()) == A64);
      // The borrowed image survives repeated calls and does not create a profile picture.
      std::filesystem::remove(root / "xam.xzp");
      CHECK(invoke(output, 0) == 0);
      CHECK(rex::memory::load_and_swap<uint32_t>(base + output) == image);
      CHECK(rex::xam::CurrentXAM().GetUserProfile().identity().signin_state == 0);
    });
  }
  std::error_code ec; std::filesystem::remove_all(root, ec);
}

// XAM 17559 serves dashboard default gamer pictures from its shrdres cache
// (8191BCB8/8191C098); CreateProfile 9010B370 writes one with
// XamWriteGamerTile(0, FFFE07D1, 0002000N, 0001000N, 0, overlapped).
TEST_CASE("Catalog gamer picture writes store the dashboard default from shrdres",
          "[sdk][default-gamer-picture]") {
  using namespace picture_write_fixture;
  const auto version = GENERATE(1u, 3u);
  INFO("XUIZ version=" << version);
  const auto root = std::filesystem::current_path() /
      ("x360n-default-picture-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  REQUIRE(std::filesystem::create_directory(root));
  const auto system_root = root / "system"; std::filesystem::create_directory(system_root);
  auto corrupt = B64; corrupt[40] ^= 1;
  const auto archive = Xuiz({{"64_fffe07d10002000300010003.png", A64}, {"32_fffe07d10002000300010003.png", A32},
                             {"64_fffe07d10002000400010004.png", corrupt}, {"32_fffe07d10002000400010004.png", B32}}, version);
  { std::ofstream out(system_root / "shrdres.xzp", std::ios::binary);
    out.write(reinterpret_cast<const char*>(archive.data()), archive.size()); }
  {
    rex::test::KernelFixture fixture({}, {}, {}, {}, {}, root);
    auto& fs = rex::xam::CurrentTitle().file_system;
    rex::filesystem::MountEntry mount;
    mount.path = "\\SystemRoot"; mount.source = system_root;
    REQUIRE(fs.Mount(mount));
    REQUIRE(fs.Link("media:", "\\SystemRoot"));
    auto* profiles = &rex::xam::CurrentXAM().GetUserProfile();
    uint64_t xuid = 0;
    REQUIRE(profiles->CreateLocal("DefaultPic", &xuid) == 0);
    REQUIRE(profiles->SetLocalSession(xuid) == 0);
    const auto package = profiles->PackagePath(xuid);
    uint32_t stored = ~0u, missing = ~0u, invalid = ~0u, other_title = ~0u, out_of_range = ~0u;
    uint32_t stored_error = 0;
    bool retained_transaction = false;
    std::string retained_stage;
    fixture.RunOnGuestThread([&](rex::test::Caller& caller) {
      auto* base = caller.GetBase();
      auto write = [&](uint32_t title, uint32_t index) {
        PPCContext ctx{};
        ctx.r3.u64 = 0; ctx.r4.u64 = title; ctx.r5.u64 = 0x20000 | index; ctx.r6.u64 = 0x10000 | index;
        __imp__XamWriteGamerTile(ctx, base);
        return ctx.r3.u32;
      };
      stored = write(0xFFFE07D1, 3);
      stored_error = caller.GetRuntime().GetThreadRegistry().GetCallingThread()->GetLastError();
      const auto output = caller.Alloc(16388); REQUIRE(output);
      for (const auto type : {4u, 5u}) {
        rex::memory::store_and_swap<uint32_t>(base + output, 16384);
        PPCContext read{}; read.r3.u64 = type; read.r4.u64 = 0xFFFE07D1;
        read.r5.u64 = 0x8001; read.r7.u64 = output + 4; read.r8.u64 = output;
        __imp__XamReadTile(read, base);
        CHECK(read.r3.u32 == 0);
        const auto& png = type == 4 ? A64 : A32;
        CHECK(rex::memory::load_and_swap<uint32_t>(base + output) == png.size());
        CHECK(std::vector<uint8_t>(base + output + 4, base + output + 4 + png.size()) == png);
        // Other titles and GPD image IDs must not resolve to this user's picture.
        read.r3.u64 = type; read.r4.u64 = 0x12345678;
        __imp__XamReadTile(read, base); CHECK(read.r3.u32 == 1168);
        read.r3.u64 = type; read.r4.u64 = 0xFFFE07D1; read.r5.u64 = 0x8000;
        __imp__XamReadTile(read, base); CHECK(read.r3.u32 == 1168);
      }
      retained_transaction = std::filesystem::exists(package / ".x360n-picture-update");
      if (stored) retained_stage = picture_write_fixture::PictureStageDescription(package);
      missing = write(0xFFFE07D1, 1);
      invalid = write(0xFFFE07D1, 4);
      other_title = write(0x12345678, 3);
      out_of_range = write(0xFFFE07D1, 13);
    });
    INFO("stored HRESULT=" << stored_error << "; retained transaction=" << retained_transaction << "; " << retained_stage);
    CHECK(stored == 0);
    CHECK(ReadBytes(package / "tile_64.png") == A64);
    CHECK(ReadBytes(package / "tile_32.png") == A32);
    CHECK_FALSE(std::filesystem::exists(package / "pp_64.png"));
    const auto* key = static_cast<rex::xam::UserProfile::UnicodeSetting*>(profiles->GetSetting(0x4064000F));
    REQUIRE(key); CHECK(key->value == u"fffe07d10002000300010003");
    // Absent, corrupt, foreign and out-of-cache pictures fail and keep the stored one.
    CHECK(missing == 1627); CHECK(invalid == 1627); CHECK(other_title == 1627); CHECK(out_of_range == 1627);
    CHECK(ReadBytes(package / "tile_64.png") == A64);
    if (version == 1) {
      auto malformed = archive; malformed[30] = 255; // UTF-16 name exceeds its directory.
      { std::ofstream out(system_root / "shrdres.xzp", std::ios::binary);
        out.write(reinterpret_cast<const char*>(malformed.data()), malformed.size()); }
      fixture.RunOnGuestThread([&](rex::test::Caller& caller) {
        PPCContext ctx{}; ctx.r3.u64 = 0; ctx.r4.u64 = 0xFFFE07D1;
        ctx.r5.u64 = 0x20003; ctx.r6.u64 = 0x10003;
        __imp__XamWriteGamerTile(ctx, caller.GetBase());
        CHECK(ctx.r3.u32 == 1627);
        CHECK(caller.GetRuntime().GetThreadRegistry().GetCallingThread()->GetLastError() == 0x80070002);
      });
      CHECK(ReadBytes(package / "tile_64.png") == A64);
      CHECK(ReadBytes(package / "tile_32.png") == A32);
    }
  }
  std::error_code ec; std::filesystem::remove_all(root, ec);
}

extern "C" void __imp__XamBuildSharedSystemResourceLocator(PPCContext&, uint8_t*);

// gamerprofile 901223E0 names each default picture and asks for its shrdres
// locator; the guest name is big-endian and must reach the locator unchanged.
TEST_CASE("Shared system resource locators keep the guest resource name",
          "[sdk][default-gamer-picture]") {
  rex::test::KernelFixture fixture;
  fixture.RunOnGuestThread([&](rex::test::Caller& caller) {
  const auto block = caller.Alloc(1024); REQUIRE(block);
  auto* base = caller.GetBase();
  const std::u16string name = u"64_fffe07d10002000300010003.png";
  for (size_t i = 0; i <= name.size(); ++i)
    rex::memory::store_and_swap<uint16_t>(base + block + 2 * i, i < name.size() ? name[i] : 0);
  PPCContext ctx{}; ctx.r3.u64 = block; ctx.r4.u64 = block + 256; ctx.r5.u64 = 128;
  __imp__XamBuildSharedSystemResourceLocator(ctx, base);
  CHECK(ctx.r3.u32 == 0);
  std::u16string locator;
  for (uint32_t i = 0; uint16_t c = rex::memory::load_and_swap<uint16_t>(base + block + 256 + 2 * i); ++i)
    locator.push_back(c);
  CHECK(locator == u"file://media:/shrdres.xzp#64_fffe07d10002000300010003.png");
  // A missing optional resource name must not dereference a null guest pointer.
  PPCContext empty{}; empty.r4.u64 = block + 256; empty.r5.u64 = 128;
  __imp__XamBuildSharedSystemResourceLocator(empty, base);
  CHECK(empty.r3.u32 == 0);
  locator.clear();
  for (uint32_t i = 0; uint16_t c = rex::memory::load_and_swap<uint16_t>(base + block + 256 + 2 * i); ++i)
    locator.push_back(c);
  CHECK(locator == u"file://media:/shrdres.xzp#");
  });
}
