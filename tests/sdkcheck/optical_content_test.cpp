#include <catch2/catch_test_macros.hpp>
#include "kernel/kernel_fixture.h"
#include <rex/kernel/title_runtime.h>
#include <rex/kernel/types/content.h>
#include <rex/kernel/types/status.h>
#include <rex/filesystem/file.h>
#include <rex/filesystem/file_system.h>
#include "test_memory.h"
#include "xam/xam_state.h"
#include <array>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <span>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using namespace rex::filesystem;

namespace {
// The SDK's synthetic STFS package, retyped as marketplace content of the running title.
std::vector<uint8_t> InstallDiscPackage(uint32_t title) {
  const fs::path fixture = fs::path(__FILE__).parent_path().parent_path().parent_path() /
                           "external/rexglue-sdk/tests/fixtures/filesystem/stfs_con.bin";
  std::ifstream in(fixture, std::ios::binary);
  std::vector<uint8_t> bytes{std::istreambuf_iterator<char>(in), {}};
  REQUIRE(bytes.size() > 0x971A);
  const uint32_t header = rex::memory::load_and_swap<uint32_t>(bytes.data() + 0x340);
  const uint64_t aligned = (uint64_t{header} + 0xFFF) & ~uint64_t{0xFFF};
  REQUIRE(bytes.size() > aligned);
  rex::memory::store_and_swap<uint32_t>(bytes.data() + 0x344, 2);
  rex::memory::store_and_swap<uint64_t>(bytes.data() + 0x34C, bytes.size() - aligned);
  rex::memory::store_and_swap<uint32_t>(bytes.data() + 0x360, title);
  return bytes;
}
}  // namespace

TEST_CASE("A content install disc's packages copy to the console hard drive and register there",
          "[sdk][optical-content]") {
  const fs::path root = fs::temp_directory_path() /
      ("x360n-optical-content-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  struct Cleanup { fs::path path; ~Cleanup() { std::error_code ec; fs::remove_all(path, ec); } } cleanup{root};
  fs::create_directories(root / "hdd");
  rex::test::KernelFixture fixture({}, {}, {}, {}, {}, root / "hdd");
  auto& runtime = fixture.GetRuntime();
  auto& files = runtime.GetFileSystem();
  const uint32_t title = rex::xam::CurrentXAM().GetContentManager().GetTitleID();
  const std::string relative = std::format("0000000000000000\\{:08X}\\00000002", title);
  const auto package = InstallDiscPackage(title);
  const fs::path disc_folder = root / "disc/Content/0000000000000000" / std::format("{:08X}", title) / "00000002";
  fs::create_directories(disc_folder);
  std::ofstream(disc_folder / "PACK0001", std::ios::binary)
      .write(reinterpret_cast<const char*>(package.data()), std::streamsize(package.size()));
  // A file that is not a package is no content.
  std::ofstream(disc_folder / "notes.txt") << "not a package";
  REQUIRE(files.Mount({"\\Device\\Cdrom0", ProviderType::kHostDirectory, root / "disc", MountFlags::kNone, {}}));

  uint8_t* const base = runtime.GetMembase().GetBase();
  constexpr uint32_t kItem = sizeof(rex::kernel::XCONTENT_DATA);
  // Lists marketplace content of every device, as the title's installer asks (device 0, type 2).
  const auto enumerate = [&](rex::test::Caller& c, uint32_t buffer) {
    const uint32_t size = c.Alloc(4), handle = c.Alloc(4), count = c.Alloc(4);
    REQUIRE(c.XAM("XamContentCreateEnumerator", {0, 0, 2, 0, 8, size, handle}) == 0);
    REQUIRE(c.Load32(size) == 8 * kItem);
    const uint32_t result = c.XAM("XamEnumerate", {c.Load32(handle), 0, buffer, 8 * kItem, count, 0});
    c.Kernel("NtClose", {c.Load32(handle)});
    return result == 0 ? c.Load32(count) : 0;
  };
  const auto resolve = [&](rex::test::Caller& c, uint32_t data, uint32_t create, uint32_t size = 260) {
    const uint32_t path = c.Alloc(260);
    std::memset(base + path, 0xA5, 260);
    const uint32_t result = c.XAM("XamContentResolve", {0, data, path, size, create, 0, 0});
    return std::pair{result, result == 0 ? std::string(reinterpret_cast<const char*>(base + path)) : std::string{}};
  };

  fixture.RunOnGuestThread([&](rex::test::Caller& c) {
    const uint32_t items = c.Alloc(8 * kItem);
    REQUIRE(enumerate(c, items) == 1);
    const auto& disc_item = *reinterpret_cast<const rex::kernel::XCONTENT_DATA*>(base + items);
    CHECK(disc_item.device_id == 2);
    CHECK(disc_item.GetFileName() == "PACK0001");

    // The disc package reads from the drive and refuses writes.
    const auto [read_result, source] = resolve(c, items, 0);
    REQUIRE(read_result == 0);
    CHECK(source == "\\Device\\Cdrom0\\Content\\" + relative + "\\PACK0001");
    CHECK(resolve(c, items, 1).first == rex::kernel::X_ERROR_ACCESS_DENIED);
    CHECK(resolve(c, items, 0, uint32_t(source.size())).first == rex::kernel::X_ERROR_INSUFFICIENT_BUFFER);
    auto from = files.Open(source, {}); REQUIRE(from);

    // The same item on the console hard drive resolves to a path the title writes the copy to.
    const uint32_t hdd_item = c.Alloc(kItem);
    std::memcpy(base + hdd_item, base + items, kItem);
    rex::memory::store_and_swap<uint32_t>(base + hdd_item, 1);
    const auto [write_result, target] = resolve(c, hdd_item, 1);
    REQUIRE(write_result == 0);
    CHECK(target == "\\Device\\Harddisk0\\Content\\" + relative + "\\PACK0001");
    auto to = files.Open(target, {.disposition = Disposition::kOverwriteIf,
                                  .access = Access::kReadAccess | Access::kWriteAccess});
    REQUIRE(to);
    std::vector<uint8_t> bytes(package.size());
    const auto read = from->file->Read(bytes, 0); REQUIRE(read); REQUIRE(*read == package.size());
    const size_t half = package.size() / 2;
    REQUIRE(to->file->Write(std::span(bytes).first(half), 0));
    CHECK(enumerate(c, items) == 1);
    REQUIRE(to->file->Write(std::span(bytes).subspan(half), half));
    // Complete but still open: the title has not finished the copy.
    CHECK(enumerate(c, items) == 1);
    to->file.reset();

    // A closed incomplete copy stays off the hard drive.
    const auto [partial_result, partial] = resolve(c, [&] {
      const uint32_t other = c.Alloc(kItem);
      std::memcpy(base + other, base + hdd_item, kItem);
      std::memcpy(base + other + 264, "PACK0002", 9);
      return other;
    }(), 1);
    REQUIRE(partial_result == 0);
    {
      auto cut = files.Open(partial, {.disposition = Disposition::kOverwriteIf,
                                      .access = Access::kReadAccess | Access::kWriteAccess});
      REQUIRE(cut); REQUIRE(cut->file->Write(std::span(bytes).first(half), 0));
    }

    REQUIRE(enumerate(c, items) == 2);
    const auto* listed = reinterpret_cast<const rex::kernel::XCONTENT_DATA*>(base + items);
    const auto installed = listed[0].device_id == 1 ? listed[0] : listed[1];
    CHECK(installed.device_id == 1);
    CHECK(installed.GetFileName() == "PACK0001");
    // Registration persists: enumerating again adds nothing twice.
    CHECK(enumerate(c, items) == 2);

    // The registered copy opens as content, in place.
    const uint32_t root_name = c.Alloc(16), data = c.Alloc(kItem);
    std::memcpy(base + root_name, "dlc", 4);
    std::memcpy(base + data, &installed, kItem);
    CHECK(c.XAM("XamContentCreate", {0, root_name, data, 3, 0, 0, 0}) == 0);
    CHECK(c.XAM("XamContentClose", {root_name, 0}) == 0);
  });
}
