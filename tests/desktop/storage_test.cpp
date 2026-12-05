#include "storage.h"
#include "sha256.h"
#include "workspace_lease.h"
#include "../supervisor/scratch.h"
#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>
#include <chrono>
#include <algorithm>

namespace fs = std::filesystem;
using namespace x360n;
using namespace x360n::desktop;
namespace {
struct Fixture {
  fs::path root = UniqueTempPath("storage") / std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
  fs::path user = root / "environment/.local/user", destination = root / "backups";
  Fixture() { io::create_directories(user); io::create_directories(destination); }
  ~Fixture() { std::error_code ec; io::remove_all(root, ec); }
  void Write(const fs::path& path, const std::string& text) {
    io::create_directories(path.parent_path()); io::ofstream out(path, std::ios::binary); out << text;
  }
};
}
TEST_CASE("storage totals classify aliases and hard links only once", "[storage]") {
  Fixture f;
  f.Write(f.user / "profile", "profile");
  f.Write(f.root / "original/game", "original");
  f.Write(f.root / "build/object", "object");
  io::create_hard_link(f.root / "original/game", f.root / "build/game-link");
  const auto result = MeasureStorage({{StorageKind::User, f.user}, {StorageKind::Content, f.root / "original"},
    {StorageKind::Content, f.root / "original/../original"}, {StorageKind::Preparation, f.root / "build"},
    {StorageKind::Application, f.root}, {StorageKind::Cache, f.root / "missing"}}, f.root);
  REQUIRE(result.ready);
  CHECK(result.total == 21);
  CHECK(result.files == 3);
  CHECK(result.bytes[size_t(StorageKind::User)] == 7);
  CHECK(result.bytes[size_t(StorageKind::Content)] == 8);
  CHECK(result.bytes[size_t(StorageKind::Preparation)] == 6);
  CHECK(result.unreadable == 0);
  CHECK(result.space_known);
  CHECK_THROWS(MeasureStorage({{StorageKind::Application, f.root}}, f.root, [] { return true; }));
}
TEST_CASE("user backup includes preserved and relocated stores without copying originals", "[storage]") {
  Fixture f;
  ProjectPaths paths{f.root / "environment"};
  f.Write(f.user / "old/profiles/profile", "old-profile");
  const auto relocated = f.root / fs::path(u8"dados-á");
  f.Write(relocated / "dashboard/saves/save", "save");
  f.Write(relocated / "orphan/profile", "preserved orphan");
  f.Write(paths.inputs() / "game.xex", "original");
  SetUserDataRoot(paths, relocated);
  const auto sources = UserDataFolders(paths, {});
  REQUIRE(sources.size() == 2);
  const auto saved = BackupUserData(sources, f.destination);
  CHECK(saved.files == 3);
  CHECK(saved.bytes == 31);
  CHECK_FALSE(io::exists(saved.directory / "game.xex"));
  CHECK(io::exists(saved.directory / "user-1/old/profiles/profile"));
  CHECK(io::exists(saved.directory / "user-2/dashboard/saves/save"));
}
TEST_CASE("backup preserves Unicode long paths empty folders binary data and verified hashes", "[storage]") {
  Fixture f;
  auto path = f.user;
  for (int i = 0; i < 8; ++i) path /= fs::path(u8"perfil-á-caminho-longo-0123456789");
  path /= "save.bin";
  const std::string data{"a\0b\xff", 4}; f.Write(path, data);
  io::create_directories(f.user / "empty");
  const auto hash = DigestFile(path)->sha256;
  const auto saved = BackupUserData({f.user, f.user / "empty"}, f.destination);
  REQUIRE(saved.files == 1); CHECK(saved.bytes == 4);
  io::ifstream in(saved.directory / "backup.json"); nlohmann::json manifest; in >> manifest;
  CHECK(manifest["format"] == "x360n-user-backup");
  CHECK(manifest["roots"].size() == 1);
  CHECK(manifest["files"][0]["sha256"] == hash);
  CHECK(manifest["files"][0]["path"].get<std::string>().find('\\') == std::string::npos);
  const auto copy = saved.directory / PathFromUtf8(manifest["files"][0]["path"].get<std::string>());
  REQUIRE(DigestFile(copy)); CHECK(DigestFile(copy)->sha256 == hash);
  CHECK(DigestFile(path)->sha256 == hash);
  CHECK(io::is_directory(saved.directory / "user-1/empty"));
  const ProjectPaths other{f.root / "other-pc"};
  const auto restored = RestoreUserData(other, {}, saved.directory, 0);
  CHECK(DigestFile(restored.directory / path.lexically_relative(f.user))->sha256 == hash);
  const auto second = BackupUserData({f.user}, f.destination);
  CHECK(second.directory != saved.directory);
  CHECK(io::exists(saved.directory / "backup.json"));
}
TEST_CASE("backup refuses recursive destinations and removes only its own partial copy", "[storage]") {
  Fixture f; f.Write(f.user / "save", "original");
  CHECK_THROWS(BackupUserData({f.user}, f.user));
  io::create_directory(f.user / "backups");
  CHECK_THROWS(BackupUserData({f.user}, f.user / "backups"));
  f.Write(f.destination / "previous/keep", "keep");
  bool cancelled = false;
  CHECK_THROWS(BackupUserData({f.user}, f.destination, [&] { return cancelled; }, [&](auto, auto) { cancelled = true; }));
  CHECK(io::is_regular_file(f.destination / "previous/keep"));
  CHECK(std::distance(io::directory_iterator(f.destination), io::directory_iterator{}) == 1);
  CHECK(DigestFile(f.user / "save")->sha256 == Sha256Hex(std::span{reinterpret_cast<const uint8_t*>("original"), size_t(8)}));
}
TEST_CASE("backup detects changes before publishing a complete result", "[storage]") {
  Fixture f; f.Write(f.user / "save", "before");
  CHECK_THROWS(BackupUserData({f.user}, f.destination, {}, [&](auto, auto) { f.Write(f.user / "save", "changed-after-copy"); }));
  CHECK(io::is_empty(f.destination));
  CHECK_THROWS(BackupUserData({f.root / "missing"}, f.destination));
}
TEST_CASE("storage reports unreadable roots instead of a complete zero total", "[storage]") {
  Fixture f; f.Write(f.root / "file", "not-a-directory");
  const auto result = MeasureStorage({{StorageKind::Application, f.root / "file"}}, f.root);
  CHECK(result.unreadable == 1);
}
TEST_CASE("selecting a broad storage parent does not include builds or originals in user backup", "[storage]") {
  Fixture f; const ProjectPaths paths{f.root / "environment"};
  SetUserDataRoot(paths, paths.local());
  Target dashboard; dashboard.user_root = UserDataRoot(paths, f.user / "dashboard");
  f.Write(dashboard.user_root / "profiles/profile", "profile");
  f.Write(paths.inputs() / "game.xex", "original");
  const auto saved = BackupUserData(UserDataFolders(paths, {dashboard}), f.destination);
  CHECK(saved.files == 1); CHECK(saved.bytes == 7);
}
#ifndef _WIN32
TEST_CASE("backup refuses nonportable filenames before publishing a result", "[storage]") {
  Fixture f; f.Write(f.user / "name:unsupported", "data");
  CHECK_THROWS(BackupUserData({f.user}, f.destination));
  CHECK(io::is_empty(f.destination));
}
TEST_CASE("storage does not recurse through internal redirects and backup refuses them", "[storage]") {
  Fixture f; f.Write(f.user / "profile", "profile");
  std::error_code ec;
  fs::create_directory_symlink(f.user, f.user / "loop", ec);
  if (ec) SKIP("This host does not permit synthetic directory symlinks.");
  const auto usage = MeasureStorage({{StorageKind::User, f.user}}, f.root);
  CHECK(usage.total == 7); CHECK(usage.redirects == 1);
  CHECK_THROWS(BackupUserData({f.user}, f.destination));
  CHECK(io::is_empty(f.destination));
}
#endif
#ifdef _WIN32
TEST_CASE("storage includes retired external builds only for the current installation", "[storage]") {
  Fixture f;
  ProjectPaths paths{f.root / "environment"};
  const auto owned = NativeBuildDirectory(paths, paths.build() / "retired-title");
  REQUIRE_FALSE(io::exists(owned));
  struct Cleanup { fs::path path; bool created = false; ~Cleanup() { if (created) { std::error_code ec; io::remove_all(path, ec); } } } cleanup{owned};
  REQUIRE(io::create_directories(owned)); cleanup.created = true;
  const auto config = owned / "x360n-ninja.json";
  { io::ofstream out(config); out << nlohmann::json{{"root", Utf8(paths.root)}}; }
  const auto locations = StorageLocations(paths, {});
  CHECK(std::any_of(locations.begin(), locations.end(), [&](const auto& location) { return location.path == owned; }));
  { io::ofstream out(config); out << nlohmann::json{{"root", Utf8(f.root / "other-environment")}}; }
  const auto unrelated = StorageLocations(paths, {});
  CHECK_FALSE(std::any_of(unrelated.begin(), unrelated.end(), [&](const auto& location) { return location.path == owned; }));
}
#endif

TEST_CASE("backup imports on another PC using current storage and preserves previous data", "[storage]") {
  Fixture f; f.Write(f.user / "dashboard/profiles/profile", "avatar-and-profile");
  f.Write(f.user / "game/saves/save", "save");
  const auto backup = BackupUserData({f.user}, f.destination);
  const ProjectPaths other{f.root / "new-pc"};
  f.Write(other.local() / "user/old/profile", "previous");
  auto stores = InspectUserBackup(backup.directory);
  REQUIRE(stores.size() == 1);
  REQUIRE(stores[0].files == 2);
  const auto restored = RestoreUserData(other, {}, backup.directory, 0, {}, stores[0].signature);
  CHECK(restored.directory == other.local() / "user");
  CHECK(restored.files == 2);
  CHECK(io::exists(restored.previous / "old/profile"));
  CHECK(DigestFile(restored.directory / "game/saves/save")->sha256 == DigestFile(f.user / "game/saves/save")->sha256);
  CHECK_FALSE(io::exists(restored.directory / "old/profile"));
  CHECK(io::exists(backup.directory / "backup.json"));
}
TEST_CASE("restore maps an individual title to its current user folder", "[storage]") {
  Fixture f; const auto specific = f.root / "isolated-store";
  f.Write(specific / "save", "save");
  Target original; original.id = "shared-title"; original.user_root = specific;
  const auto saved = BackupUserData({specific}, f.destination, {}, {}, {original});
  ProjectPaths other{f.root / "new-pc"}; Target current = original; current.user_root = other.local() / "user/different-name";
  const auto restored = RestoreUserData(other, {current}, saved.directory, 0);
  CHECK(restored.directory == current.user_root);
  CHECK(io::exists(current.user_root / "save"));
}
TEST_CASE("restore rejects tampered bytes manifests and traversal before replacing data", "[storage]") {
  Fixture f; f.Write(f.user / "profile", "profile");
  const auto saved = BackupUserData({f.user}, f.destination);
  ProjectPaths other{f.root / "new-pc"}; f.Write(other.local() / "user/keep", "keep");
  const auto stores = InspectUserBackup(saved.directory);
  f.Write(saved.directory / "user-1/profile", "changed");
  CHECK_THROWS(RestoreUserData(other, {}, saved.directory, 0));
  CHECK(io::exists(other.local() / "user/keep"));
  io::ifstream in(saved.directory / "backup.json"); nlohmann::json manifest; in >> manifest; in.close();
  manifest["files"][0]["path"] = "user-1/../../escape";
  f.Write(saved.directory / "backup.json", manifest.dump());
  CHECK_THROWS(InspectUserBackup(saved.directory));
  CHECK_THROWS(RestoreUserData(other, {}, saved.directory, 0, {}, stores[0].signature));
  CHECK(io::exists(other.local() / "user/keep"));
}
TEST_CASE("cleanup previews detect changes and limit deletion to the selected category", "[storage]") {
  Fixture f; ProjectPaths paths{f.root / "environment"};
  f.Write(paths.local() / "evidence/logs/session/log", "log");
  f.Write(f.user / "dashboard/save", "save");
  f.Write(paths.inputs() / "game", "original");
  auto plan = PlanStorageCleanup(paths, {}, StorageCleanup::Diagnostics);
  CHECK(plan.files == 1); CHECK(plan.bytes == 3);
  CHECK(PlanStorageCleanup(paths, {}, StorageCleanup::Diagnostics).signature == plan.signature);
  const auto log = paths.local() / "evidence/logs/session/log";
  const auto modified = io::last_write_time(log);
  io::last_write_time(log, modified + std::chrono::seconds(1));
  REQUIRE((io::last_write_time(log) != modified));
  CHECK_THROWS(ApplyStorageCleanup(paths, {}, plan));
  CHECK(io::exists(log));
  plan = PlanStorageCleanup(paths, {}, StorageCleanup::Diagnostics);
  f.Write(paths.local() / "evidence/logs/new", "new");
  CHECK_THROWS(ApplyStorageCleanup(paths, {}, plan));
  CHECK(io::exists(paths.local() / "evidence/logs/session/log"));
  plan = PlanStorageCleanup(paths, {}, StorageCleanup::Diagnostics);
  ApplyStorageCleanup(paths, {}, plan);
  CHECK_FALSE(io::exists(paths.local() / "evidence/logs"));
  CHECK(io::exists(f.user / "dashboard/save")); CHECK(io::exists(paths.inputs() / "game"));
}
TEST_CASE("user cleanup preserves originals and requires an idle environment", "[storage]") {
  Fixture f; ProjectPaths paths{f.root / "environment"}; Target target;
  target.id = "dashboard"; target.user_root = f.user / "dashboard";
  f.Write(target.user_root / "profiles/profile", "profile");
  f.Write(paths.inputs() / "game", "original");
  auto plan = PlanStorageCleanup(paths, {target}, StorageCleanup::UserData, target.id);
  { WorkspaceLease session(paths); CHECK_THROWS(ApplyStorageCleanup(paths, {target}, plan)); }
  ApplyStorageCleanup(paths, {target}, plan);
  CHECK_FALSE(io::exists(target.user_root)); CHECK(io::exists(paths.inputs() / "game"));
  target.user_root = paths.local();
  CHECK_THROWS(PlanStorageCleanup(paths, {target}, StorageCleanup::UserData, target.id));
  target.user_root = paths.inputs() / "game";
  CHECK_THROWS(PlanStorageCleanup(paths, {target}, StorageCleanup::UserData, target.id));
}
TEST_CASE("preparation cleanup invalidates only the owned title and preserves the SDK", "[storage]") {
  Fixture f; ProjectPaths paths{f.root / "environment"}; Target target;
  target.id = "title"; target.exe = paths.build() / "titles/title/game.exe";
  f.Write(target.exe, "native"); f.Write(target.exe.parent_path() / ".x360n-aot-owner", "title\nproject\nhost\n");
  f.Write(paths.build() / "shared-sdk/keep", "sdk");
  f.Write(f.user / "title/save", "save");
  const auto native = NativeBuildDirectory(paths, target.exe.parent_path());
  struct Cleanup { fs::path path; bool owned = false; ~Cleanup() { if (owned) { std::error_code ec; io::remove_all(path, ec); } } } cleanup{native};
  if (native != target.exe.parent_path()) {
    REQUIRE_FALSE(io::exists(native)); REQUIRE(io::create_directories(native)); cleanup.owned = true;
    f.Write(native / "x360n-ninja.json", nlohmann::json{{"root", Utf8(paths.root)}, {"build", Utf8(native)}}.dump());
    f.Write(native / "object", "object");
  }
  const auto plan = PlanStorageCleanup(paths, {target}, StorageCleanup::Preparation, target.id);
  ApplyStorageCleanup(paths, {target}, plan);
  CHECK_FALSE(io::exists(target.exe)); CHECK_FALSE(io::exists(native));
  CHECK(io::exists(paths.build() / "shared-sdk/keep")); CHECK(io::exists(f.user / "title/save"));
}
TEST_CASE("backup destinations cannot write into originals or disposable caches", "[storage]") {
  Fixture f; ProjectPaths paths{f.root / "environment"};
  CHECK_NOTHROW(ValidateBackupDestination(paths, {}, f.destination));
  CHECK_THROWS(ValidateBackupDestination(paths, {}, paths.inputs() / "game"));
  CHECK_THROWS(ValidateBackupDestination(paths, {}, paths.build() / "title"));
  CHECK_THROWS(ValidateBackupDestination(paths, {}, paths.local() / "evidence/logs"));
  Target target; target.id = "shared-store"; target.user_root = paths.local() / "evidence/logs/user";
  f.Write(target.user_root / "profile", "profile");
  CHECK_THROWS(PlanStorageCleanup(paths, {target}, StorageCleanup::Diagnostics));
}
TEST_CASE("restoration cancellation preserves current data and removes its staging folder", "[storage]") {
  Fixture f; f.Write(f.user / "save", std::string(1024 * 1024, 's'));
  const auto saved = BackupUserData({f.user}, f.destination);
  ProjectPaths other{f.root / "new-pc"}; f.Write(other.local() / "user/keep", "keep");
  int checks = 0;
  CHECK_THROWS(RestoreUserData(other, {}, saved.directory, 0, [&] { return ++checks > 8; }));
  CHECK(io::exists(other.local() / "user/keep"));
  CHECK(std::distance(io::directory_iterator(other.local()), io::directory_iterator{}) == 1);
}
