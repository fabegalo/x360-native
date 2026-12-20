#include <format>
// Profile avatar metadata (setting 0x63E80044) through the real XamAvatar ABI of
// titles/common/avatar/avatar_profile_manifest.cpp and the SDK profile storage.
#include <catch2/catch_test_macros.hpp>
#include "kernel/kernel_fixture.h"
#include "temp_folder.h"
#include <rex/kernel/title_runtime.h>
#include <rex/kernel/guest_memory.h>
#include <rex/kernel/heap.h>
#include <rex/kernel/types/io.h>
#include <rex/ppc/recompiled_code.h>
#include <rex/xam/title_lifecycle.h>
#include <rex/xam/user_profile.h>
#include <chrono>
#include <cstring>
#include <filesystem>
#include "../../titles/common/avatar/xam17559_profile.h"
#include "../../titles/common/avatar/avatar_aot_catalog.h"

extern "C" REX_FUNC(__imp__XamAvatarGetManifestLocalUser);
extern "C" REX_FUNC(__imp__XamAvatarSetManifest);
extern "C" REX_FUNC(__imp__XamUserProfileSync);

TEST_CASE("combined clothing categories retain one mesh and the union allocation mask", "[sdk][avatar-combined-clothing]") {
  using namespace x360n::avatar;
  using namespace rex::kernel;
  uint32_t category = 0x208;
  uint32_t version = 4;
  SECTION("combined categories") {}
  SECTION("protocol 2") { version = 2; }
  SECTION("original outfit flag") { category |= 0x00800000; }
  std::vector<uint8_t> bytes(296, 0);
  const std::array<uint8_t, 16> guid{0x58,0x0A,0x07,0xD6,0x4B,0xCD,0x40,0xBE,
                                    0xBF,0x37,0x25,0x4B,0xE8,0x26,0xFB,0x0B};
  std::copy(guid.begin(), guid.end(), bytes.begin());
  auto put = [&](size_t offset, uint32_t value) { rex::memory::store_and_swap<uint32_t>(bytes.data() + offset, value); };
  put(0x18, 2); put(0x1C, 1); put(0x28, 1);
  put(48, category); bytes[52] = 1;
  put(48 + 0xBC, 248); put(48 + 0xC0, 252); put(48 + 0xC4, 44);
  bytes[249] = 'x';
  std::memcpy(bytes.data() + 252, "STRB", 4);
  bytes[256] = 1; bytes[274] = 1; bytes[275] = 4; bytes[278] = 4; bytes[284] = 3;
  std::string error;
  auto toc = AvatarToc::Parse(std::move(bytes), &error); INFO(error); REQUIRE(toc);
  GuestAddressSpace memory; REQUIRE(memory.Initialize());
  for (uint32_t page : {0x81A90000u, 0x81B40000u})
    REQUIRE(memory.LookupHeap(page)->AllocFixed(page, 0x10000, 0x10000,
        kMemoryAllocationReserve | kMemoryAllocationCommit, kMemoryProtectRead | kMemoryProtectWrite));
  const auto callbacks = memory.SystemHeapAlloc(4096); REQUIRE(callbacks);
  AssetSelection selection;
  selection.id = {category, 0, 0, 1, AssetStampFor(*toc)};
  unsigned allocated = 0;
  AvatarAotCall call = [&](uint32_t fn, std::initializer_list<uint64_t> arguments) {
    if (fn != 0x81967628) return 0u;
    ++allocated;
    CHECK(rex::memory::load_and_swap<uint32_t>(memory.TranslateVirtual(0x81B4B238)) == version);
    CHECK((std::vector<uint64_t>(arguments).at(1) == 0x208));
    // Stop before decoding: this fixture checks the original selection/allocation ABI.
    return kAssetsFailure;
  };
  AotAssetsStats stats;
  SECTION("unsupported metadata protocol never calls the XAM palette routine") {
    std::array<uint8_t, kMetadataSize> metadata{};
    constexpr std::array<uint8_t, 16> body{0, 0, 0, 2, 0, 0, 0, 1,
                                          0xC1, 0xC8, 0xF1, 9, 0xA1, 0x9C, 0xB2, 0xE0};
    std::copy(body.begin(), body.end(), metadata.begin() + kBodyAssetAt);
    REQUIRE(BodyType(metadata) == 1);
    AvatarAotCall unexpected = [](uint32_t, std::initializer_list<uint64_t>) -> uint32_t {
      FAIL("unexpected XAM call");
      return 0;
    };
    CHECK_FALSE(MakeAotMetadataAssetsBackend(memory, unexpected, *toc, metadata, 2,
                                             callbacks, stats, {}, 1, 3));
  }
  {
    AssetsRequest request(MakeAotAssetsBackend(memory, call, *toc, {selection}, version, 1, callbacks, stats));
    CHECK(request.Step() == kAssetsFailure); CHECK(allocated == 1);
    CHECK(request.result().result == 0);
  }
  CHECK(stats.guards); CHECK(stats.allocations == stats.frees);
  // Exercise the per-step scopes independently of the outer service. A
  // failure in Apply must still restore the session globals and free scratch.
  constexpr uint32_t protocol = 0x81B4B238;
  auto active = [&] { return rex::memory::load_and_swap<uint32_t>(memory.TranslateVirtual(protocol)); };
  rex::memory::store_and_swap<uint32_t>(memory.TranslateVirtual(protocol), 9);
  unsigned applied = 0;
  AvatarAotCall decode = [&](uint32_t fn, std::initializer_list<uint64_t> args) {
    CHECK(active() == version);
    if (fn == 0x81966FC8) {
      REQUIRE(args.size() == 5);
      *memory.TranslateVirtual(static_cast<uint32_t>(args.begin()[4])) = 1;
    }
    if (fn == 0x819672F8) { ++applied; return kAssetsFailure; }
    return 0u;
  };
  {
    AssetsRequest request(MakeAotAssetsBackend(memory, decode, *toc, {selection}, version, 1, callbacks, stats));
    REQUIRE(request.Step() == kAssetsPending);
    CHECK(active() == 9);
    REQUIRE(request.Step() == kAssetsPending);
    CHECK(active() == 9);
    CHECK(request.Step() == kAssetsFailure);
    CHECK(active() == 9);
    CHECK(applied == 1);
  }
  CHECK(stats.guards);
  CHECK(stats.allocations == stats.frees);
  allocated = 0;
  AssetsRequest unsupported(MakeAotAssetsBackend(memory, call, *toc, {selection}, 0, 1, callbacks, stats));
  CHECK(unsupported.Step() == kAssetsInvalid); CHECK(allocated == 0);
  AssetsRequest overlap(MakeAotAssetsBackend(memory, call, *toc, {selection, selection}, 4, 1, callbacks, stats));
  CHECK(overlap.Step() == kAssetsInvalid); CHECK(allocated == 0);
}

TEST_CASE("avatar catalog enumeration validates guest capacity before dispatch", "[sdk][avatar-enumeration]") {
  using namespace x360n::avatar;
  rex::kernel::GuestAddressSpace memory;
  REQUIRE(memory.Initialize());
  const auto block = memory.SystemHeapAlloc(4096);
  REQUIRE(block);
  auto* data = memory.TranslateVirtual<uint8_t*>(block);
  unsigned dispatched = 0;
  AotAvatarCatalog catalog(memory, [&](uint32_t function, std::initializer_list<uint64_t> arguments) {
    ++dispatched;
    if (function == 0x8197CE48) {
      const std::vector<uint64_t> args(arguments);
      REQUIRE(args.size() == 4);
      CHECK((args[2] == block + 64 || args[1] == 0));
      CHECK(args[3] == block);
      rex::memory::store_and_swap<uint32_t>(data, args[1] ? 1u : 0u);
    }
    return 0u;
  });
  CHECK(catalog.Enumerate(block + 64, block) == kAssetsInvalid);
  REQUIRE(catalog.Open("synthetic-catalog") == 0);
  REQUIRE(catalog.BeginEnumeration(0, 0, 0xFFF, 1, 0) == 0);
  const auto before = dispatched;
  CHECK(catalog.Enumerate(block + 64, UINT32_MAX) == kAssetsInvalid);
  rex::memory::store_and_swap<uint32_t>(data, UINT32_MAX);
  CHECK(catalog.Enumerate(block + 64, block) == kAssetsInvalid);
  rex::memory::store_and_swap<uint32_t>(data, 2);
  CHECK(catalog.Enumerate(0, block) == kAssetsInvalid);
  CHECK(dispatched == before);
  REQUIRE(catalog.Enumerate(block + 64, block) == 0);
  CHECK(rex::memory::load_and_swap<uint32_t>(data) == 1);
  rex::memory::store_and_swap<uint32_t>(data, 0);
  REQUIRE(catalog.Enumerate(0, block) == 0);
  CHECK(rex::memory::load_and_swap<uint32_t>(data) == 0);
  CHECK(catalog.EndEnumeration() == 0);
}

TEST_CASE("avatar icon calls validate the size reference and separate buffer", "[sdk][avatar-icon]") {
  using namespace x360n::avatar;
  rex::kernel::GuestAddressSpace memory;
  REQUIRE(memory.Initialize());
  const auto block = memory.SystemHeapAlloc(0x10000);
  REQUIRE(block);
  auto* data = memory.TranslateVirtual<uint8_t*>(block);
  std::memset(data, 0, 64);
  rex::memory::store_and_swap<uint32_t>(data + 32, 65536 - 64);
  unsigned icons = 0;
  AotAvatarCatalog catalog(memory, [&](uint32_t fn, std::initializer_list<uint64_t> arguments) {
    if (fn == 0x8196AB10) {
      ++icons;
      CHECK((std::vector<uint64_t>(arguments) ==
             std::vector<uint64_t>{block, 1, 0, block + 32, block + 64, 0}));
      return 0x80004005u;
    }
    return 0u;
  });
  CHECK(catalog.LoadIcon(block, 0, block + 32, block + 64) == kAssetsInvalid);
  REQUIRE(catalog.Open("synthetic-catalog") == 0);
  CHECK(catalog.LoadIcon(0xFFFFFFF8, 0, block + 32, block + 64) == kAssetsInvalid);
  CHECK(catalog.LoadIcon(block, 0, 0xFFFFFFF0, block + 64) == kAssetsInvalid);
  CHECK(catalog.LoadIcon(block, 0, block + 32, 0xFFFFFFF0) == kAssetsInvalid);
  CHECK(icons == 0);
  CHECK(catalog.LoadIcon(block, 0, block + 32, block + 64) == 0x80004005);
  CHECK(icons == 1);
  data[6] = 1;
  CHECK(catalog.LoadIcon(block, 0, block + 32, block + 64) == 0x80004001);
  CHECK(icons == 1);
}

TEST_CASE("avatar calls preserve both coordinate modes and nested XAM state", "[sdk][avatar-coordinates]") {
  using namespace rex::kernel;
  GuestAddressSpace memory;
  REQUIRE(memory.Initialize());
  for (uint32_t page : {0x81A90000u, 0x81B40000u})
    REQUIRE(memory.LookupHeap(page)->AllocFixed(page, 0x10000, 0x10000,
        kMemoryAllocationReserve | kMemoryAllocationCommit, kMemoryProtectRead | kMemoryProtectWrite));
  constexpr uint32_t table = 0x81A90100, callbacks = 0x81A975CC,
                     coordinates = 0x81A975E0, protocol = 0x81B4B238;
  auto put = [&](uint32_t address, uint32_t value) {
    rex::memory::store_and_swap<uint32_t>(memory.TranslateVirtual(address), value);
  };
  auto read = [&](uint32_t address) {
    return rex::memory::load_and_swap<uint32_t>(memory.TranslateVirtual(address));
  };
  std::memset(memory.TranslateVirtual(table), 0x5A, 20);
  std::memset(memory.TranslateVirtual(callbacks), 0xA5, 20);
  put(coordinates, 9); put(protocol, 2);
  for (uint32_t mode : {0u, 1u}) {
    {
      x360n::avatar::ScopedXamProfile outer(memory, table, mode);
      CHECK(read(coordinates) == mode);
      CHECK(read(protocol) == 4);
      CHECK(read(callbacks) == 0x5A5A5A5A);
      {
        x360n::avatar::ScopedXamProfile nested(memory, table, mode ^ 1, 2);
        CHECK(read(coordinates) == (mode ^ 1));
        CHECK(read(protocol) == 2);
      }
      CHECK(read(protocol) == 4);
      CHECK(read(coordinates) == mode);
    }
    CHECK(read(coordinates) == 9);
    CHECK(read(protocol) == 2);
    CHECK(read(callbacks) == 0xA5A5A5A5);
  }
}

namespace {
struct ManifestFixture {
  rex::test::TempFolder folder{"x360n_avatar_manifest_"};
  std::filesystem::path root = folder.path;
  std::unique_ptr<rex::test::KernelFixture> fixture;
  uint32_t block = 0;
  ManifestFixture() { Open(); }
  void Open() {
    fixture.reset();
    fixture = std::make_unique<rex::test::KernelFixture>(
        std::function<void(const std::filesystem::path&)>{}, std::vector<rex::IModule*>{}, "", "", "", root);
    block = fixture->GetRuntime().GetGuestHeap().SystemHeapAlloc(4096); REQUIRE(block);
    std::memset(base() + block, 0, 4096);
  }
  uint8_t* base() {
    auto bytes = fixture->GetRuntime().GetGuestMemory().GetWritableSpan(block, 4096);
    REQUIRE(bytes);
    return reinterpret_cast<uint8_t*>(bytes->data()) - block;
  }
  auto* profile() { return &REX_INTERFACE(rex::xam::IXAMTitleServices)->GetUserProfile(); }
  uint32_t Call(bool write, uint32_t user, uint32_t pointer, uint32_t overlap = 0) {
    uint32_t result = 0;
    fixture->RunOnGuestThread([&](rex::test::Caller& caller) {
      auto& ctx = caller.GetContext(); ctx.r3.u64 = user; ctx.r4.u64 = pointer; ctx.r5.u64 = overlap;
      if (write) __imp__XamAvatarSetManifest(ctx, caller.GetBase());
      else __imp__XamAvatarGetManifestLocalUser(ctx, caller.GetBase());
      result = ctx.r3.u32;
    });
    return result;
  }
  uint32_t Get(uint32_t user) { return Call(false, user, block + 2048); }
  uint32_t Set(uint32_t user) { return Call(true, user, block); }
};
}  // namespace

TEST_CASE("Profile avatar metadata persists in the signed-in profile", "[sdk][avatar-profile]") {
  ManifestFixture f;
  CHECK(f.Get(0) == 0x80070525);  // no signed-in user
  REQUIRE(f.profile()->CreateLocal("Avatar") == 0);
  REQUIRE(f.profile()->SetLocalSession(f.profile()->GetXUID()) == 0);
  const auto xuid = f.profile()->GetXUID();
  CHECK(f.Get(0) == 0x80070490);  // no saved avatar; nothing is invented
  CHECK(f.Get(1) == 0x80070525);
  CHECK(f.Set(1) == 0x80070525);
  for (uint32_t i = 0; i < 1000; ++i) f.base()[f.block + i] = uint8_t(i * 7 + 3);
  CHECK(f.Call(true, 0, 0xFFFFFFF0) == 0x80070057);
  CHECK(f.Call(true, 0, f.block, 0xFFFFFFF0) == 0x80070057);
  CHECK(f.Call(false, 0, 0xFFFFFFF0) == 0x80070057);
  REQUIRE(f.Set(0) == 0);
  REQUIRE(f.Get(0) == 0);
  CHECK(std::memcmp(f.base() + f.block, f.base() + f.block + 2048, 1000) == 0);
  const auto stored = f.root / std::format("{:016X}", xuid) / "FFFE07D1" / "00010000" /
      std::format("{:016X}", xuid) / "settings-v1" / "63E80044.dat";
  CHECK(std::filesystem::exists(stored));

  f.Open();
  REQUIRE(f.profile()->SetLocalSession(xuid) == 0);
  for (uint32_t i = 0; i < 1000; ++i) f.base()[f.block + i] = uint8_t(i * 7 + 3);
  REQUIRE(f.Get(0) == 0);
  CHECK(std::memcmp(f.base() + f.block, f.base() + f.block + 2048, 1000) == 0);
}

TEST_CASE("profile sync commits local settings and reports durable write failure", "[sdk][profile-sync]") {
  ManifestFixture f;
  auto sync = [&](uint32_t mask, uint32_t overlap = 0) {
    uint32_t result = 0;
    f.fixture->RunOnGuestThread([&](rex::test::Caller& caller) {
      auto& ctx = caller.GetContext(); ctx.r3.u64 = mask; ctx.r4.u64 = overlap;
      __imp__XamUserProfileSync(ctx, caller.GetBase()); result = ctx.r3.u32;
    });
    return result;
  };
  CHECK(sync(0x10) == 87);
  CHECK(sync(1) == 1627);
  REQUIRE(f.profile()->CreateLocal("Sync") == 0);
  REQUIRE(f.profile()->SetLocalSession(f.profile()->GetXUID()) == 0);
  const auto xuid = f.profile()->GetXUID();
  for (uint32_t i = 0; i < 1000; ++i) f.base()[f.block + i] = uint8_t(i * 3 + 7);
  REQUIRE(f.Set(0) == 0);
  CHECK(sync(1, 0xFFFFFFF0) == 87);
  REQUIRE(sync(1) == 0);
  const auto overlap = f.block + 3072;
  std::memset(f.base() + overlap, 0, sizeof(rex::kernel::XOVERLAPPED));
  REQUIRE(sync(1, overlap) == 997);
  auto* io = reinterpret_cast<rex::kernel::XOVERLAPPED*>(f.base() + overlap);
  CHECK(io->result == 0); CHECK(io->extended_error == 0);
  const auto package = f.profile()->PackagePath(xuid);
  REQUIRE(std::filesystem::create_directory(package / "account.dat.tmp"));
  REQUIRE(sync(1, overlap) == 997);
  CHECK(io->result == 1627); CHECK(io->extended_error != 0);
  CHECK(sync(1) == 1627);
  REQUIRE(std::filesystem::remove(package / "account.dat.tmp"));
  f.Open(); REQUIRE(f.profile()->SetLocalSession(xuid) == 0);
  REQUIRE(f.Get(0) == 0);
  for (uint32_t i = 0; i < 1000; ++i) CHECK(f.base()[f.block + 2048 + i] == uint8_t(i * 3 + 7));
}
