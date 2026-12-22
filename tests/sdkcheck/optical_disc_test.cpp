#include <catch2/catch_test_macros.hpp>
#include "kernel/kernel_fixture.h"
#include "kernel/title_fixture.h"
#include "synthetic_xex.h"
#include "sha256.h"
#include <rex/kernel/title_runtime.h>
#include <rex/kernel/title_paths.h>
#include <rex/kernel/object/object_table.h>
#include <rex/kernel/object/event_object.h>
#include <rex/kernel/types/status.h>
#include <rex/filesystem/file_system.h>
#include <rex/filesystem/file_system_error.h>
#include <rex/filesystem/file.h>
#include <rex/platform/file.h>
#include <rex/string/text.h>
#include "test_memory.h"
#include "xam/xam_state.h"
#include <toml++/toml.hpp>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <iomanip>
#include <sstream>
#include <thread>

namespace fs = std::filesystem;
using namespace rex::filesystem;
namespace {
void WriteDisc(const fs::path& root, unsigned number, unsigned title = 0x12345678,
               unsigned flags = rex::kernel::kXEXSystemMultiDiscSwap) {
  fs::create_directories(root);
  auto bytes = x360n::test::BuildXex({}, nullptr, 0, x360n::test::Entry::kReturnZero);
  auto put = [&](size_t at, uint32_t value) { rex::memory::store_and_swap<uint32_t>(bytes.data() + at, value); };
  // Six optional headers; the file format info moves out of their way.
  put(0x14, 6); put(0x24, 0x60); put(0x60, 8);
  put(0x30, 0x40006); put(0x34, 0x700);
  put(0x38, 0x30000); put(0x3C, flags);
  put(0x40, 0x406FF); put(0x44, 0x720); put(0x720, 36);
  for (unsigned disc = 1; disc <= 2; ++disc) bytes[0x724 + (disc - 1) * 16] = uint8_t(0xD0 + disc);
  bytes[0x940] = uint8_t(0xD0 + number);  // The security info's media ID.
  put(0x700, 0xABC00000 + number); put(0x704, 1); put(0x708, 1); put(0x70C, title);
  bytes[0x710] = 2; bytes[0x712] = uint8_t(number); bytes[0x713] = 2;
  std::ofstream(root / "default.xex", std::ios::binary).write(reinterpret_cast<const char*>(bytes.data()), bytes.size());
  std::ofstream(root / "disc.txt") << number;
}
std::vector<OpticalDisc> Discs(const fs::path& root) {
  std::vector<OpticalDisc> discs;
  for (unsigned number : {1, 2}) {
    const auto path = root / ("disc-" + std::to_string(number));
    const auto digest = x360n::DigestFile(rex::platform::ResolveEntryCase(path, "default.xex"));
    REQUIRE(digest);
    discs.push_back({number, path, digest->sha256});
  }
  return discs;
}
std::string Read(IFileSystem& file_system, const char* path) {
  auto opened = file_system.Open(path, {}); REQUIRE(opened);
  std::array<uint8_t, 32> bytes{};
  const auto read = opened->file->Read(bytes, 0); REQUIRE(read);
  return {reinterpret_cast<const char*>(bytes.data()), *read};
}
uint32_t EventState(rex::kernel::TitleRuntime& runtime, uint32_t address) {
  const auto event = runtime.GetObjectTable().Resolve<rex::kernel::EventObject>(address);
  REQUIRE(event);
  uint32_t state = ~0u; event->Query(nullptr, &state); return state;
}
// The host thread that waits for the player answers within its poll interval.
template <typename Ready>
bool Eventually(Ready ready) {
  for (int left = 200; left; --left) {
    if (ready()) return true;
    std::this_thread::sleep_for(std::chrono::milliseconds(25));
  }
  return ready();
}
std::string TrayFile(const fs::path& path) {
  std::ifstream in(path); std::string line; std::getline(in, line); return line;
}
void WriteGuestText(rex::test::Caller& c, uint32_t address, std::u16string_view text) {
  for (size_t i = 0; i <= text.size(); ++i)
    rex::memory::store_and_swap<uint16_t>(c.GetRuntime().GetMembase().TranslateVirtual<uint8_t*>(address) + i * 2,
                                          i < text.size() ? text[i] : u'\0');
}
void ExerciseSwap(rex::test::KernelFixture& fixture, const std::vector<OpticalDisc>& discs) {
  auto& runtime = fixture.GetRuntime();
  auto& file_system = runtime.GetFileSystem();
  const auto tray = fixture.GetRoot() / "tray";
  fs::create_directories(tray);
  const_cast<rex::xam::XAMTitle&>(rex::xam::CurrentTitle()).optical_tray = tray;
  REQUIRE(file_system.ConfigureStandardMounts({.game_root = discs[0].source, .game_flags = MountFlags::kNone}));
  REQUIRE(file_system.ConfigureOpticalDiscs(discs, discs[0].source, 0));
  fixture.RunOnGuestThread([&](rex::test::Caller& c) {
    auto& drive = rex::xam::CurrentXAM().GetDiscSwap();
    auto& system_ui = rex::xam::CurrentXAM().GetSystemUI();
    // Stands for the original message box: it stays pending until the system closes it.
    std::atomic<uint32_t> boxes{0}, box{0};
    system_ui.system_ui_request = [&](uint32_t message, uint32_t request, uint32_t size) -> uint32_t {
      CHECK(message == 0x2100D); CHECK(size == 1148);
      const auto* words = runtime.GetMembase().TranslateVirtual<rex::be_u32*>(request);
      CHECK(words[1] == 0xFF); CHECK(words[217] == 1); CHECK(words[284] == 2);
      CHECK(rex::memory::load_and_swap<uint16_t>(reinterpret_cast<const uint8_t*>(words) + 12) == u'T');
      CHECK(rex::memory::load_and_swap<uint16_t>(reinterpret_cast<const uint8_t*>(words) + 98) == u'W');
      CHECK(rex::memory::load_and_swap<uint16_t>(reinterpret_cast<const uint8_t*>(words) + 872) == u'O');
      box = words[286]; ++boxes;
      return 0;
    };
    const auto event = c.Alloc(sizeof(rex::kernel::X_KEVENT)), message = c.Alloc(12);
    for (uint32_t i = 0; i < 3; ++i) {
      const auto text = c.Alloc(16);
      WriteGuestText(c, text, i == 0 ? u"Title" : i == 1 ? u"Wrong" : u"OK");
      c.Store32(message + i * 4, text);
    }
    c.Kernel("KeInitializeEvent", {event, 0, 0});
    const auto title = file_system.ReadOpticalMedium(1); REQUIRE(title);
    const auto set = [&](unsigned disc) {
      std::ostringstream text;
      text << " title=" << std::hex << std::uppercase << std::setw(8) << std::setfill('0') << title->title_id
           << " wanted=" << disc << " count=2 discs=1,2";
      return text.str();
    };
    const auto waits_for = [&](unsigned disc) { return " status=waiting" + set(disc); };
    CHECK(c.XAM("XamLoaderGetDvdTrayState", {}) == 0);
    CHECK(c.XAM("XamSwapCancel", {}) == 0);

    // The errors, in the original order: all of them leave the disc in the drive.
    CHECK(c.XAM("XamSwapDisc", {0, event, message}) == rex::kernel::X_ERROR_INVALID_PARAMETER);
    CHECK(c.XAM("XamSwapDisc", {2, 0, message}) == rex::kernel::X_ERROR_INVALID_PARAMETER);
    CHECK(c.XAM("XamSwapDisc", {2, event, 0}) == rex::kernel::X_ERROR_INVALID_PARAMETER);
    CHECK(c.XAM("XamSwapDisc", {2, 0xDEADBEEF, message}) == rex::kernel::X_ERROR_INVALID_PARAMETER);
    CHECK(c.XAM("XamSwapDisc", {3, event, message}) == rex::kernel::X_ERROR_FUNCTION_FAILED);
    CHECK(c.XAM("XamSwapDisc", {1, event, message}) == rex::kernel::X_ERROR_INVALID_PARAMETER);
    CHECK(EventState(runtime, event) == 0);
    CHECK(file_system.GetOpticalDiscNumber() == 1);

    // The disc leaves the drive and nothing else happens until the player acts. A request
    // file left from before is not an answer.
    std::ofstream(tray / "insert") << "2";
    CHECK(c.XAM("XamSwapDisc", {2, event, message}) == 0);
    CHECK(file_system.GetOpticalDiscNumber() == 0);
    CHECK_FALSE(file_system.Open("game:\\default.xex", {}));
    CHECK_FALSE(file_system.Open("d:\\default.xex", {}));
    CHECK(TrayFile(tray / "state") == "change=1" + waits_for(2));
    CHECK(c.XAM("XamSwapDisc", {2, event, message}) == rex::kernel::X_ERROR_FUNCTION_FAILED);
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    CHECK(EventState(runtime, event) == 0);
    CHECK(file_system.GetOpticalDiscNumber() == 0);

    // The wrong disc: the title's own message in the original box, and it keeps waiting.
    drive.Insert(1);
    CHECK(Eventually([&] { return boxes == 1; }));
    CHECK(TrayFile(tray / "state") == "change=2 status=wrong" + set(2));
    CHECK(EventState(runtime, event) == 0);
    drive.Insert(1);  // Not shown twice while it is open.
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    CHECK(boxes == 1);

    // The right disc from the launcher closes the box first.
    c.Store32(box, 0);
    std::ofstream(tray / "insert") << "2";
    CHECK(Eventually([&] { return EventState(runtime, event) == 1; }));
    CHECK_FALSE(fs::exists(tray / "insert"));
    CHECK(TrayFile(tray / "state") == "change=4 status=idle");
    CHECK(file_system.GetOpticalDiscNumber() == 2);
    CHECK(c.XAM("XamLoaderGetDvdTrayState", {}) == 0);
    auto path = file_system.ResolveHostPath("game:\\default.xex"); REQUIRE(path);
    CHECK(fs::equivalent(rex::platform::HostPath(*path), rex::platform::HostPath(
        rex::platform::ResolveEntryCase(discs[1].source, "default.xex"))));

    // Cancel with the old disc still in the drive ends the swap before it returns.
    c.Kernel("KeResetEvent", {event});
    CHECK(c.XAM("XamSwapDisc", {1, event, message}) == 0);
    CHECK(c.XAM("XamSwapCancel", {}) == 1);
    CHECK(EventState(runtime, event) == 1);
    CHECK(file_system.GetOpticalDiscNumber() == 2);
    CHECK(c.XAM("XamSwapCancel", {}) == 0);

    // With another disc in the drive, cancel waits for the old one to come back.
    c.Kernel("KeResetEvent", {event});
    CHECK(c.XAM("XamSwapDisc", {1, event, message}) == 0);
    c.XAM("XamLoaderGetDvdTrayState", {});
    c.Kernel("HalOpenCloseODDTray", {1});
    CHECK(c.XAM("XamLoaderGetDvdTrayState", {}) == 2);
    CHECK(c.XAM("XamSwapCancel", {}) == 1);
    CHECK(c.XAM("XamSwapCancel", {}) == 0);
    CHECK(TrayFile(tray / "state").ends_with(" status=returning" + set(2)));
    CHECK(EventState(runtime, event) == 0);
    // The Guide's tray button: the tray closes with the disc the title asks for.
    c.Kernel("HalOpenCloseODDTray", {0});
    CHECK(Eventually([&] { return EventState(runtime, event) == 1; }));
    CHECK(file_system.GetOpticalDiscNumber() == 2);
    CHECK(c.XAM("XamLoaderGetDvdTrayState", {}) == 0);

    // Outside a swap the disc the title runs from stays in the drive.
    c.Kernel("HalOpenCloseODDTray", {1});
    CHECK(c.XAM("XamLoaderGetDvdTrayState", {}) == 0);
    CHECK(file_system.GetOpticalDiscNumber() == 2);

    // A swap can start as soon as the last one ends.
    c.Kernel("KeResetEvent", {event});
    CHECK(c.XAM("XamSwapDisc", {1, event, message}) == 0);
    drive.Insert(0);
    CHECK(Eventually([&] { return EventState(runtime, event) == 1; }));
    CHECK(file_system.GetOpticalDiscNumber() == 1);
    CHECK(boxes == 1);
    system_ui.system_ui_request = {};
  });
}
}

TEST_CASE("Optical swap completes the guest event and preserves console storage", "[sdk][optical-disc]") {
  rex::test::KernelFixture fixture([](const auto& root) {
    WriteDisc(root / "disc-1", 1); WriteDisc(root / "disc-2", 2);
  });
  const auto discs = Discs(fixture.GetRoot());
  ExerciseSwap(fixture, discs);
  auto& file_system = fixture.GetRuntime().GetFileSystem();
  fs::create_directory(fixture.GetRoot() / "saves");
  REQUIRE(file_system.Mount({"\\Device\\SavedData", ProviderType::kHostDirectory,
      fixture.GetRoot() / "saves", MountFlags::kWritable, {}}));
  REQUIRE(file_system.Link("save:", "\\Device\\SavedData"));
  auto save = file_system.Open("save:\\progress", {.disposition = Disposition::kCreate,
      .access = Access::kReadAccess | Access::kWriteAccess}); REQUIRE(save);
  const std::array<uint8_t, 3> progress{1, 2, 3}; REQUIRE(save->file->Write(progress, 0));
  auto old = file_system.Open("game:\\disc.txt", {}); REQUIRE(old);
  auto old_directory = file_system.Open("game:\\", {}); REQUIRE(old_directory);
  REQUIRE(file_system.SwapOpticalDisc(2));
  CHECK(Read(file_system, "game:\\disc.txt") == "2");
  CHECK(Read(file_system, "d:\\disc.txt") == "2");
  CHECK(Read(file_system, "\\Device\\Cdrom0\\disc.txt") == "2");
  std::array<uint8_t, 3> bytes{};
  CHECK_FALSE(old->file->Read(bytes, 0));
  CHECK_FALSE(file_system.OpenRelative(*old_directory->file, "default.xex", {}));
  CHECK_FALSE(old->file->Write(progress, 0));
  REQUIRE(save->file->Read(bytes, 0)); CHECK(bytes == progress);
  auto current = file_system.Open("game:\\disc.txt", {.access = Access::kReadAccess | Access::kWriteAccess}); REQUIRE(current);
  CHECK_FALSE(current->file->Write(progress, 0));
  // A missing or changed candidate never revokes the mounted disc or its files.
  fs::rename(discs[0].source / "default.xex", discs[0].source / "held.xex");
  CHECK_FALSE(file_system.SwapOpticalDisc(1));
  CHECK(Read(file_system, "game:\\disc.txt") == "2");
  CHECK(current->file->Read(bytes, 0));
  fs::rename(discs[0].source / "held.xex", discs[0].source / "default.xex");
  std::ofstream(discs[0].source / "default.xex", std::ios::binary | std::ios::app) << 'x';
  fixture.RunOnGuestThread([&](rex::test::Caller& c) {
    const auto event = c.Alloc(16), message = c.Alloc(12);
    c.Kernel("KeInitializeEvent", {event, 0, 0});
    CHECK(c.XAM("XamSwapDisc", {1, event, message}) == 0);
    rex::xam::CurrentXAM().GetDiscSwap().Insert(1);  // Changed bytes: not the disc of the set.
    CHECK(Eventually([&] { return c.XAM("XamLoaderGetDvdTrayState", {}) == 0; }));
    CHECK(file_system.GetOpticalDiscNumber() == 0);
    CHECK(EventState(fixture.GetRuntime(), event) == 0);
    rex::xam::CurrentXAM().GetDiscSwap().Insert(1);
    CHECK(c.XAM("XamSwapCancel", {}) == 1);
    rex::xam::CurrentXAM().GetDiscSwap().Insert(2);
    CHECK(Eventually([&] { return EventState(fixture.GetRuntime(), event) == 1; }));
  });
  CHECK(file_system.GetOpticalDiscNumber() == 2);
  REQUIRE(file_system.Unmount("\\Device\\Cdrom0"));
  CHECK(file_system.GetOpticalDiscNumber() == 0);
  CHECK_FALSE(file_system.SwapOpticalDisc(2));
}

TEST_CASE("A swap to a disc nobody imported waits and can be cancelled", "[sdk][optical-disc]") {
  rex::test::KernelFixture fixture([](const auto& root) {
    WriteDisc(root / "disc-1", 1); WriteDisc(root / "disc-2", 2);
  });
  auto discs = Discs(fixture.GetRoot());
  discs.pop_back();
  auto& file_system = fixture.GetRuntime().GetFileSystem();
  REQUIRE(file_system.ConfigureStandardMounts({.game_root = discs[0].source, .game_flags = MountFlags::kNone}));
  REQUIRE(file_system.ConfigureOpticalDiscs(discs, discs[0].source, 0));
  const auto tray = fixture.GetRoot() / "tray";
  fs::create_directories(tray);
  const_cast<rex::xam::XAMTitle&>(rex::xam::CurrentTitle()).optical_tray = tray;
  fixture.RunOnGuestThread([&](rex::test::Caller& c) {
    const auto event = c.Alloc(16), message = c.Alloc(12);
    c.Kernel("KeInitializeEvent", {event, 0, 0});
    CHECK(c.XAM("XamSwapDisc", {2, event, message}) == 0);
    CHECK(TrayFile(tray / "state") == "change=1 status=waiting title=12345678 wanted=2 count=2 discs=1");
    std::ofstream(tray / "insert") << "0";
    CHECK(Eventually([&] { return !fs::exists(tray / "insert"); }));
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    CHECK(TrayFile(tray / "state").starts_with("change=1 "));  // Not a wrong disc: no disc at all.
    CHECK(EventState(fixture.GetRuntime(), event) == 0);
    CHECK(c.XAM("XamSwapCancel", {}) == 1);
    CHECK(EventState(fixture.GetRuntime(), event) == 1);
  });
  CHECK(file_system.GetOpticalDiscNumber() == 1);
}

TEST_CASE("Only a title with the original disc swap privilege swaps discs", "[sdk][optical-disc]") {
  rex::test::KernelFixture fixture([](const auto& root) {
    WriteDisc(root / "disc-1", 1, 0x12345678, 0); WriteDisc(root / "disc-2", 2, 0x12345678, 0);
  });
  const auto discs = Discs(fixture.GetRoot());
  auto& file_system = fixture.GetRuntime().GetFileSystem();
  REQUIRE(file_system.ConfigureStandardMounts({.game_root = discs[0].source, .game_flags = MountFlags::kNone}));
  fixture.RunOnGuestThread([&](rex::test::Caller& c) {
    const auto event = c.Alloc(16), message = c.Alloc(12);
    c.Kernel("KeInitializeEvent", {event, 0, 0});
    // Nothing in the drive names the requested disc.
    CHECK(c.XAM("XamSwapDisc", {2, event, message}) == rex::kernel::X_ERROR_FUNCTION_FAILED);
    REQUIRE(file_system.ConfigureOpticalDiscs(discs, discs[0].source, 0));
    CHECK(c.XAM("XamSwapDisc", {2, event, message}) == rex::kernel::X_ERROR_ACCESS_DENIED);
  });
  CHECK(file_system.GetOpticalDiscNumber() == 1);
}

TEST_CASE("Host paths follow the winning VFS layer without exposing lower sources", "[sdk][optical-disc][vfs]") {
  rex::test::KernelFixture fixture([](const auto& root) {
    fs::create_directories(root / "base");
    fs::create_directories(root / "overlay");
    std::ofstream(root / "base/asset.bin") << 'b';
    std::ofstream(root / "overlay/ASSET.BIN") << 'o';
  });
  auto& system = fixture.GetRuntime().GetFileSystem();
  MountEntry entry;
  entry.path = "\\Device\\Layered";
  entry.source = fixture.GetRoot() / "base";
  entry.vfs_overlays.push_back({fixture.GetRoot() / "overlay", {}});
  REQUIRE(system.Mount(entry));
  auto path = system.ResolveHostPath("\\Device\\Layered\\asset.bin");
  REQUIRE(path);
  CHECK(fs::equivalent(rex::platform::HostPath(*path), fixture.GetRoot() / "overlay/ASSET.BIN"));
  MountEntry memory_entry;
  memory_entry.path = "\\Device\\Memory";
  memory_entry.type = ProviderType::kMemory;
  REQUIRE(system.Mount(memory_entry));
  auto memory = system.ResolveHostPath("\\Device\\Memory");
  REQUIRE_FALSE(memory);
  CHECK(CodeOf(memory.error()) == FileSystemError::kUnsupported);
}

TEST_CASE("Optical configuration rejects ambiguous and incompatible media transactionally", "[sdk][optical-disc]") {
  rex::test::KernelFixture fixture([](const auto& root) {
    WriteDisc(root / "disc-1", 1); WriteDisc(root / "disc-2", 2);
  });
  auto discs = Discs(fixture.GetRoot());
  auto& file_system = fixture.GetRuntime().GetFileSystem();
  REQUIRE(file_system.ConfigureStandardMounts({.game_root = discs[0].source, .game_flags = MountFlags::kNone}));
  SECTION("duplicate number") { discs.push_back(discs[1]); }
  SECTION("wrong title") { WriteDisc(discs[1].source, 2, 0x87654321); discs = Discs(fixture.GetRoot()); }
  SECTION("wrong hash") { discs[1].xex_sha256.assign(64, 'a'); }
  SECTION("wrong declared disc") { discs[1].number = 3; }
  SECTION("absent active root") { discs.erase(discs.begin()); }
  CHECK_FALSE(file_system.ConfigureOpticalDiscs(discs, fixture.GetRoot() / "disc-1", 0));
  CHECK(file_system.GetOpticalDiscNumber() == 0);
  CHECK(Read(file_system, "game:\\disc.txt") == "1");
}

TEST_CASE("A disc left in the tray stays beside the running title's own game mount", "[sdk][optical-disc]") {
  rex::test::KernelFixture fixture([](const auto& root) {
    WriteDisc(root / "disc-1", 1); WriteDisc(root / "disc-2", 2);
    fs::create_directories(root / "dash");
    std::ofstream(root / "dash/disc.txt") << "dash";
  });
  const auto discs = Discs(fixture.GetRoot());
  const auto dash = fixture.GetRoot() / "dash";
  auto& file_system = fixture.GetRuntime().GetFileSystem();
  REQUIRE(file_system.ConfigureStandardMounts({.game_root = dash, .game_flags = MountFlags::kNone}));
  // No tray disc named, a number outside the set, or a running disc that is not
  // the inserted one: all refused without touching the mounts.
  CHECK_FALSE(file_system.ConfigureOpticalDiscs(discs, dash, 0));
  CHECK_FALSE(file_system.ConfigureOpticalDiscs(discs, dash, 3));
  CHECK_FALSE(file_system.ConfigureOpticalDiscs(discs, dash, 256));
  CHECK(file_system.GetOpticalDiscNumber() == 0);
  CHECK(file_system.GetOpticalDiscTitleId() == 0);
  fixture.RunOnGuestThread([&](rex::test::Caller& c) {
    const auto type = c.Alloc(4), title = c.Alloc(4);
    c.Store32(type, 0xAABBCCDD); c.Store32(title, 0xAABBCCDD);
    c.XAM("XamLoaderGetMediaInfo", {type, title});
    CHECK(c.Load32(type) == 0);
    CHECK(c.Load32(title) == 0);
  });
  REQUIRE(file_system.ConfigureOpticalDiscs(discs, dash, 2));
  CHECK(file_system.GetOpticalDiscNumber() == 2);
  CHECK(file_system.GetOpticalDiscTitleId() == 0x12345678);
  CHECK(Read(file_system, "game:\\disc.txt") == "dash");
  CHECK(Read(file_system, "d:\\disc.txt") == "dash");
  CHECK(Read(file_system, "\\Device\\Cdrom0\\disc.txt") == "2");
  // The dashboard launches the tray disc through the drive; the supervisor
  // receives the host executable of that disc.
  auto launched = file_system.ResolveHostPath("\\Device\\Cdrom0\\default.xex"); REQUIRE(launched);
  CHECK(fs::equivalent(rex::platform::HostPath(*launched), rex::platform::HostPath(
      rex::platform::ResolveEntryCase(discs[1].source, "default.xex"))));
  auto write = file_system.Open("\\Device\\Cdrom0\\disc.txt", {.access = Access::kReadAccess | Access::kWriteAccess});
  if (write) { const std::array<uint8_t, 1> byte{'x'}; CHECK_FALSE(write->file->Write(byte, 0)); }
  fixture.RunOnGuestThread([&](rex::test::Caller& c) {
    const auto type = c.Alloc(4), title = c.Alloc(4);
    c.XAM("XamLoaderGetMediaInfo", {type, title});
    CHECK(c.Load32(type) == 1);
    CHECK(c.Load32(title) == 0x12345678);
    c.XAM("XamLoaderGetMediaInfo", {0, 0});
    // The dashboard's own tray button takes the disc out and puts it back.
    CHECK(c.XAM("XamLoaderGetDvdTrayState", {}) == 0);
    c.Kernel("HalOpenCloseODDTray", {1});
    CHECK(c.XAM("XamLoaderGetDvdTrayState", {}) == 2);
    c.XAM("XamLoaderGetMediaInfo", {type, title});
    CHECK(c.Load32(type) == 0);
    c.Kernel("HalOpenCloseODDTray", {0});
    CHECK(c.XAM("XamLoaderGetDvdTrayState", {}) == 0);
    c.XAM("XamLoaderGetMediaInfo", {type, title});
    CHECK(c.Load32(type) == 1);
  });
  CHECK_FALSE(file_system.ConfigureOpticalDiscs(discs, dash, 2));
  REQUIRE(file_system.SwapOpticalDisc(1));
  CHECK(Read(file_system, "\\Device\\Cdrom0\\disc.txt") == "1");
  CHECK(Read(file_system, "game:\\disc.txt") == "dash");
  REQUIRE(file_system.Unmount("\\Device\\Cdrom0"));
  CHECK(file_system.GetOpticalDiscNumber() == 0);
  CHECK(file_system.GetOpticalDiscTitleId() == 0);
  CHECK(Read(file_system, "game:\\disc.txt") == "dash");
}

TEST_CASE("A running disc must be the disc named as inserted", "[sdk][optical-disc]") {
  rex::test::KernelFixture fixture([](const auto& root) {
    WriteDisc(root / "disc-1", 1); WriteDisc(root / "disc-2", 2);
  });
  const auto discs = Discs(fixture.GetRoot());
  auto& file_system = fixture.GetRuntime().GetFileSystem();
  REQUIRE(file_system.ConfigureStandardMounts({.game_root = discs[0].source, .game_flags = MountFlags::kNone}));
  CHECK_FALSE(file_system.ConfigureOpticalDiscs(discs, discs[0].source, 2));
  CHECK(file_system.GetOpticalDiscNumber() == 0);
  REQUIRE(file_system.ConfigureOpticalDiscs(discs, discs[0].source, 1));
  CHECK(Read(file_system, "game:\\disc.txt") == "1");
  CHECK(Read(file_system, "\\Device\\Cdrom0\\disc.txt") == "1");
}

TEST_CASE("Runtime parses the supervisor optical descriptor before loading the executable", "[sdk][optical-disc]") {
  x360n::test::Workdir work("x360n_optical", "descriptor");
  const auto media = work.dir / rex::string::to_path("mídia ' 漢字");
  WriteDisc(media / "disc-1", 1); WriteDisc(media / "disc-2", 2);
  fs::rename(media / "disc-2/default.xex", media / "disc-2/rename.xex");
  fs::rename(media / "disc-2/rename.xex", media / "disc-2/DEFAULT.XEX");
  rex::test::ReleaseTestMemory();
  rex::test::KernelHostApp app("optical_descriptor", work.dir / "host");
  REQUIRE(app.Init(rex::CLIArgList::Parse(std::vector<std::string>{"--app.config_file="})));
  rex::kernel::TitleRuntime runtime(rex::ppc::PPCImage{});
  auto& settings = runtime.GetTitlePaths();
  rex::ScopeGuard cleanup([&] { runtime.Unload(rex::kernel::TitleUnloadReason::kAppStop); CHECK(settings.optical_discs.Reset()); CHECK(settings.game_root.Reset()); CHECK(settings.entry.Reset()); });
  REQUIRE(settings.game_root.Set(media / "disc-1")); REQUIRE(settings.entry.Set("default.xex"));
  toml::array array;
  for (const auto& disc : Discs(media)) array.push_back(toml::table{{"number", disc.number},
      {"root", rex::string::PathToUTF8(disc.source)}, {"sha256", disc.xex_sha256}});
  std::ostringstream text; text << toml::toml_formatter(toml::table{{"discs", std::move(array)}});
  REQUIRE(settings.optical_discs.Set(text.str()));
  REQUIRE(runtime.Load()); CHECK(runtime.GetFileSystem().GetOpticalDiscNumber() == 1);
  REQUIRE(runtime.GetTitleID() == 0x12345678);
  const auto resident = runtime.GetGuestHeap().SystemHeapAlloc(4); REQUIRE(resident);
  runtime.GetMembase().TranslateVirtual<uint8_t*>(resident)[0] = 0x5A;
  REQUIRE(runtime.GetFileSystem().SwapOpticalDisc(2));
  CHECK(runtime.GetTitleID() == 0x12345678);
  CHECK(runtime.GetMembase().TranslateVirtual<uint8_t*>(resident)[0] == 0x5A);
  runtime.Unload(rex::kernel::TitleUnloadReason::kAppStop);
  REQUIRE(settings.optical_discs.Set("discs = [invalid"));
  CHECK_FALSE(runtime.Load());
}

// Opt-in, read-only integration with user-provided discs. No proprietary bytes
// are generated or retained; it tests media/HLE, not execution of the game.
TEST_CASE("Local original optical discs pass the shared swap contract", "[.][local][optical-disc]") {
  const auto* value = std::getenv("X360N_OPTICAL_TEST_ROOT");
  REQUIRE(value);
  const std::string utf8(value);
  const fs::path root = rex::string::to_path(utf8);
  rex::test::KernelFixture fixture;
  ExerciseSwap(fixture, Discs(root));
}
