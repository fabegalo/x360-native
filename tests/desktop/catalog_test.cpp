#include "update.h"
#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>
#include "../../src/content/catalog.h"
#include "sha256.h"
#include "digest_batch.h"
#include "launch_preflight.h"
#include "session_profile.h"
#include "workspace_lease.h"
#include "../supervisor/preparation_fixture.h"
#include "../../titles/dash_17559/src/original_assets.h"
#include <chrono>
#include <fstream>
#include <cstdlib>
#include <algorithm>
#include <iostream>

namespace fs = std::filesystem;
using namespace x360n;
using namespace x360n::desktop;
static const std::string kExe = ExecutableSuffix();  // packaged program names of this system
namespace {
void Write(const fs::path& file, const std::string& value) {
  fs::create_directories(file.parent_path());
  std::ofstream out(file, std::ios::binary); out << value;
}
std::string Hash(const std::string& value) {
  return Sha256Hex({reinterpret_cast<const uint8_t*>(value.data()), value.size()});
}
struct Fixture {
  fs::path root = fs::temp_directory_path() / fs::path(u8"x360n-desktop-á-") /
    std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
  ProjectPaths paths{root};
  fs::path source = root / "original contents";
  Target target;
  Fixture() {
    fs::create_directories(source);
    target.id = "dash_test"; target.game_root = paths.inputs() / "dashboards/test";
    target.catalogued = true; target.catalog_id = "synthetic-import-record";
    target.exe = NativeTitleExecutable(paths, "dash_test");
    target.inputs = {{target.game_root / "dash.xex", "dash.xex", Hash("dashboard"), {}},
                     {target.game_root / "system/xam_ui.xex", "xam.xex", Hash("module"), {}}};
    Write(source / "dash.xex", "dashboard"); Write(source / "system/xam.xex", "module");
  }
  ~Fixture() { std::error_code ec; fs::remove_all(root, ec); }
  void Receipt() {
    target.manifest = root / "titles/dash_test/dash_test_manifest.toml";
    Write(target.manifest, "[project]\nname='dash_test'\n[entrypoint]\nfile_path='../../.local/inputs/dashboards/test/dash.xex'\n");
    WriteTestReceipt(paths, target.id, target.manifest, target.exe,
        {target.inputs[0].destination, target.inputs[1].destination});
  }
};
}

TEST_CASE("asset inventory rejects missing data and same-name files in the wrong folder") {
  Fixture f;
  f.target.inputs.push_back({f.target.game_root / "art/texture.bin", "texture.bin", Hash("texture"), "art/texture.bin"});
  Write(f.source / "other/texture.bin", "texture");
  CHECK_THROWS(Import(f.paths, f.target, f.source));
  CHECK_FALSE(fs::exists(f.target.inputs.front().destination));
  Write(f.source / "art/texture.bin", "texture");
  CHECK(Import(f.paths, f.target, f.source) == 3);
  Write(f.target.inputs.back().destination, "broken");
  CHECK_FALSE(Inspect(f.paths, f.target).inputs_ok);
}

TEST_CASE("import preserves deeply nested locator assets beyond MAX_PATH", "[catalog][import]") {
#ifdef _WIN32
  Fixture f;
  const auto rel = fs::path("data/content/global_locators") / std::string(78, 'n') / "DYRDEK_FANTASY_PLAZA_PACK/DLC_Rob_Fantasy_Plaza"
                 / "DLC_Rob_Fant_[0x2a2c7864e22311ee].loc";
  const auto source_file = f.source / rel;
  const auto destination = f.target.game_root / rel;
  fs::create_directories(LongPath(source_file.parent_path()));
  std::ofstream(LongPath(source_file), std::ios::binary) << "verified locator";
  // Build a second arbitrary nesting level to model packaged Desktop installs.
  REQUIRE(source_file.native().size() > 260);
  f.target.inputs.push_back({destination, "DLC_Rob_Fant_[0x2a2c7864e22311ee].loc",
                             Hash("verified locator"), rel});
  REQUIRE_NOTHROW(Import(f.paths, f.target, f.source));
  REQUIRE(DigestFile(LongPath(destination)));
  CHECK(DigestFile(LongPath(destination))->sha256 == Hash("verified locator"));
  CHECK(Inspect(f.paths, f.target).inputs_ok);
#endif
}

TEST_CASE("absent catalog inventory is metadata and never authorizes unverified copying", "[catalog-missing-root]") {
  Fixture f;
  const auto recipe = f.root / "titles/sample";
  Write(recipe / "preparation.toml", "label='sample'\nlimitations='fixture'\ninventory='assets.tsv'\n"
      "[[files]]\npath='dash.xex'\nsource_name='dash.xex'\nsha256='" + Hash("dashboard") + "'\n");
  Write(recipe / "sample_manifest.toml", "[project]\ngame_root='../../.local/inputs/missing'\n");
  Write(recipe / "assets.tsv", Hash("module") + "\tsystem/xam.xex\n");
  const auto catalog = ReadCatalog(f.paths);
  REQUIRE(catalog.size() == 1);
  const auto& target = catalog.front();
  REQUIRE_FALSE(fs::exists(target.game_root));
  REQUIRE(target.inputs.size() == 2);
  CHECK(target.inputs[1].destination == target.game_root / "system/xam.xex");
  SECTION("traversal is still rejected for an absent root") {
    Write(recipe / "assets.tsv", Hash("module") + "\t../outside.xex\n");
    CHECK_THROWS(ReadCatalog(f.paths));
  }
  SECTION("source hashes are checked again before the first destination write") {
    const auto save = f.paths.local() / "user/save.bin";
    Write(save, "preserved save");
    Write(f.source / "system/xam.xex", "wrong version");
    CHECK_THROWS(Import(f.paths, target, f.source));
    CHECK_FALSE(fs::exists(target.inputs[0].destination));
    Write(f.source / "system/xam.xex", "module");
    CHECK(Import(f.paths, target, f.source) == 2);
    CHECK(DigestFile(save)->sha256 == Hash("preserved save"));
    const auto populated = ReadCatalog(f.paths);
    REQUIRE(populated.size() == 1);
    CHECK(populated[0].inputs[1].destination == target.inputs[1].destination);
    CHECK(DigestFile(target.inputs[1].destination)->sha256 == Hash("module"));
  }
}
TEST_CASE("supervisor launch preflight binds the complete catalog validation to its protected batch", "[launch-preflight]") {
  Fixture f;
  Write(f.target.inputs[0].destination, "dashboard");
  Write(f.target.inputs[1].destination, "module");
  Write(f.target.exe, "synthetic executable, never executed"); f.Receipt();
  {
    DigestBatch batch;
    CHECK_FALSE(CatalogLaunchVerificationActive());
    PrimeLaunchVerification(f.paths, {f.target}, f.target.id);
    CHECK(VerifyCatalogLaunch(f.paths, {f.target}, f.target.id, f.target.manifest).id == f.target.id);
    CHECK_FALSE(CatalogLaunchVerificationActive());
    const auto streamed = batch.files;
    CHECK_FALSE(CheckPreparation(f.paths, f.target.id, f.target.manifest, f.target.exe));
    CHECK(batch.files == streamed);
#ifdef _WIN32  // Protected, reusable verification handles are a Windows sharing guarantee.
    CHECK(batch.hits > 0);
#endif
    CHECK_THROWS(VerifyCatalogLaunch(f.paths, {f.target}, "unknown", f.target.manifest));
    CHECK_THROWS(VerifyCatalogLaunch(f.paths, {f.target}, f.target.id, f.root / "other.toml"));
  }
  SECTION("same timestamp changed input") {
    const auto input = f.target.inputs.front().destination;
    const auto time = fs::last_write_time(input); Write(input, "corrupted"); fs::last_write_time(input, time);
  }
  SECTION("missing dependency") { f.target.dependencies = {"missing"}; }
  SECTION("incomplete build") { Write(PreparationMarker(f.paths, f.target), "interrupted"); }
  SECTION("changed executable") { Write(f.target.exe, "corrupted"); }
  SECTION("unverified DLL") { Write(f.target.exe.parent_path() / ("extra" + ModuleSuffix()), "corrupted"); }
  DigestBatch next_launch;
  PrimeLaunchVerification(f.paths, {f.target}, f.target.id);
  CHECK_THROWS(VerifyCatalogLaunch(f.paths, {f.target}, f.target.id, f.target.manifest));
}
TEST_CASE("launch path scope preserves catalog metadata and unwinds without changing opening", "[launch-preflight]") {
  Fixture f;
  Write(f.target.inputs[0].destination, "dashboard");
  Write(f.target.inputs[1].destination, "module");
  Write(f.target.exe, "synthetic executable, never executed");
  const auto directory = f.root / "titles/dash_test";
  Write(directory / "dash_test_manifest.toml", "[project]\nname='dash_test'\ngame_root='../../.local/inputs/dashboards/test'\n");
  Write(directory / "preparation.toml", "label='test'\nlimitations='synthetic'\n[[files]]\npath='dash.xex'\nsource_name='dash.xex'\nsha256='" + Hash("dashboard") + "'\n");
  const auto ordinary = ReadCatalog(f.paths);
  REQUIRE(ordinary.size() == 1);
  {
    DigestBatch batch;
    CHECK_FALSE(HasProtectedVerificationPath(ordinary[0].inputs[0].destination));
    CatalogLaunchVerification scope;
    CHECK(CatalogLaunchVerificationActive());
    const auto launched = ReadCatalog(f.paths);
    REQUIRE(launched.size() == ordinary.size());
    CHECK(launched[0].id == ordinary[0].id);
    CHECK(launched[0].manifest == ordinary[0].manifest);
    CHECK(launched[0].game_root == ordinary[0].game_root);
    CHECK(launched[0].inputs[0].destination == ordinary[0].inputs[0].destination);
    CHECK(launched[0].inputs[0].sha256 == ordinary[0].inputs[0].sha256);
#ifdef _WIN32
    CHECK(HasProtectedVerificationPath(launched[0].inputs[0].destination));
#endif
  }
  CHECK_FALSE(CatalogLaunchVerificationActive());
  CHECK_FALSE(HasProtectedVerificationPath(ordinary[0].inputs[0].destination));
}
TEST_CASE("optional dashboard components may be absent but never differ") {
  Fixture f;
  Input catalog{f.target.game_root / "avatar/AvatarAssetPack.toc", "AvatarAssetPack.toc", Hash("catalog"), {}};
  catalog.optional = true;
  f.target.inputs.push_back(catalog);
  // Absent: the required set imports and stays usable.
  CHECK(Import(f.paths, f.target, f.source) == 2);
  CHECK(Inspect(f.paths, f.target).inputs_ok);
  CHECK_FALSE(fs::exists(catalog.destination));
  // Present elsewhere in the selected folder: imported with its verified bytes.
  Write(f.source / "storage/FFFE07DF00000002.extracted/AvatarAssetPack.toc", "catalog");
  CHECK(Import(f.paths, f.target, f.source) == 1);
  CHECK(DigestFile(catalog.destination)->sha256 == Hash("catalog"));
  CHECK(Inspect(f.paths, f.target).inputs_ok);
  // A different file in its place is reported, as for required components.
  Write(catalog.destination, "another version");
  CHECK_FALSE(Inspect(f.paths, f.target).inputs_ok);
}
TEST_CASE("individual renamed components are identified by bytes and imported incrementally") {
  Fixture f;
  auto file = f.source / "renamed.bin"; Write(file, "dashboard");
  auto identity = IdentifyContent({f.target}, file);
  REQUIRE(identity.size() == 1); CHECK(identity[0].recognized); CHECK(identity[0].target_id == f.target.id);
  CHECK(Import(f.paths, f.target, file, {}, true) == 1);
  CHECK_FALSE(Inspect(f.paths, f.target).inputs_ok);
  CHECK(Import(f.paths, f.target, f.source / "system/xam.xex", {}, true) == 1);
  CHECK(Inspect(f.paths, f.target).inputs_ok);
  CHECK(Import(f.paths, f.target, file, {}, true) == 0);
  CHECK(DigestFile(file)->sha256 == Hash("dashboard"));
}
TEST_CASE("unsupported and corrupt files are not copied or accepted as compatible") {
  Fixture f; auto file = f.source / "unknown.xex";
  Write(file, "XEX1older header");
  auto old = IdentifyContent({f.target}, file);
  REQUIRE(old.size() == 1); CHECK_FALSE(old[0].recognized); CHECK(old[0].label == "Formato antigo do Xbox 360");
  Write(file, "XEX2bad");
  auto bad = IdentifyContent({f.target}, file);
  CHECK_FALSE(bad[0].recognized); CHECK(bad[0].label == "Arquivo incompleto ou inválido");
  CHECK_FALSE(fs::exists(f.target.game_root));
}
TEST_CASE("optional games do not prevent an empty dashboard library") {
  Fixture f; Target session; session.session = true; session.launch_library = true;
  session.user_root = f.paths.local() / "user/dashboard";
  CHECK(InspectLibrary(f.paths, session, {f.target}).empty());
  CHECK_NOTHROW(PrepareLibrary(f.paths, session, {f.target}));
  CHECK_FALSE(fs::exists(session.user_root));
}
TEST_CASE("prepared recipes outside the imported library never block or populate a dashboard", "[library-membership]") {
  Fixture f; Import(f.paths, f.target, f.source);
  Write(f.target.exe, "prepared fixture"); f.Receipt();
  auto game = f.target;
  game.catalogued = false; game.catalog_id.clear();
  game.library = {"12345678", "000D0000", "fixture", "Fixture", Hash("package")};
  Target dashboard; dashboard.id = "dashboard"; dashboard.session = true;
  dashboard.kind = "dashboard"; dashboard.launch_library = true;
  dashboard.manifest = f.root / "dashboard.toml";
  dashboard.user_root = f.paths.local() / "user/dashboard";
  REQUIRE(Inspect(f.paths, game).prepared);
  CHECK(InspectLibrary(f.paths, dashboard, {game}).empty());
  CHECK_NOTHROW(PrepareLibrary(f.paths, dashboard, {game}));
  CHECK_FALSE(fs::exists(dashboard.user_root));
  CHECK_THROWS(VerifyCatalogLaunch(f.paths, {game}, game.id, game.manifest));
  SessionProfile profile; profile.manifest = dashboard.manifest;
  profile.launch_targets = {game.manifest};
  BindLibraryLaunchTargets(profile, {dashboard, game});
  CHECK(profile.launch_targets.empty());
  game.catalogued = true; game.catalog_id = "synthetic-import";
  CHECK_FALSE(InspectLibrary(f.paths, dashboard, {game}).empty());
  PrepareLibrary(f.paths, dashboard, {game});
  CHECK(InspectLibrary(f.paths, dashboard, {game}).empty());
  profile.launch_targets = {game.manifest};
  BindLibraryLaunchTargets(profile, {dashboard, game});
  REQUIRE(profile.launch_targets.size() == 1);
  game.import_error = "incomplete import";
  BindLibraryLaunchTargets(profile, {dashboard, game});
  CHECK(profile.launch_targets.empty());
}
TEST_CASE("dashboard retains only its declared internal system applications", "[system-component]") {
  Fixture f;
  auto component = f.target;
  component.kind = "system"; component.catalogued = false;
  Target dashboard; dashboard.id = "dashboard"; dashboard.session = true;
  dashboard.launch_library = true; dashboard.manifest = f.root / "dashboard.toml";
  SessionProfile profile; profile.manifest = dashboard.manifest;
  profile.launch_targets = {component.manifest};
  BindLibraryLaunchTargets(profile, {dashboard, component});
  CHECK(profile.launch_targets.empty());
  dashboard.dependencies = {component.id};
  profile.launch_targets = {component.manifest};
  BindLibraryLaunchTargets(profile, {dashboard, component});
  CHECK(profile.launch_targets == std::vector<fs::path>{component.manifest});
  component.import_error = "invalid original";
  BindLibraryLaunchTargets(profile, {dashboard, component});
  CHECK(profile.launch_targets.empty());
}
TEST_CASE("dashboard sessions without library opt-in do not require or install games", "[dashboard-library-optin]") {
  Fixture f;
  Import(f.paths, f.target, f.source);
  Write(f.target.exe, "prepared game fixture"); f.Receipt();
  auto game = f.target;
  game.library = {"12345678", "000D0000", "fixture", "Fixture game", Hash("package")};
  const auto extra = game.game_root / "game-data.bin";
  Write(extra, "game-only input");
  game.inputs.push_back({extra, "game-data.bin", Hash("game-only input"), {}});
  WriteTestReceipt(f.paths, game.id, game.manifest, game.exe,
      {game.inputs[0].destination, game.inputs[1].destination, extra});
  Target dashboard;
  dashboard.session = true;
  dashboard.user_root = f.paths.local() / "user/isolated-dashboard";
  dashboard.inputs = f.target.inputs;
  REQUIRE_FALSE(dashboard.launch_library);
  CHECK(InspectLibrary(f.paths, dashboard, {game}).empty());
  CHECK_NOTHROW(PrepareLibrary(f.paths, dashboard, {game}));
  CHECK_FALSE(fs::exists(dashboard.user_root));
  // A prepared game's readiness must not require registration in this dashboard.
  CHECK(InspectLibrary(f.paths, game, {game, dashboard}).empty());
  {
    DigestBatch batch;
    dashboard.id = "isolated";
    dashboard.kind = "dashboard";
    PrimeLaunchVerification(f.paths, {game, dashboard}, dashboard.id);
    // Verification handles deny writes. The unrelated game's unique input
    // must not have been included in this dashboard's read-ahead transaction.
    std::fstream writable(extra, std::ios::in | std::ios::out | std::ios::binary);
    CHECK(writable.is_open());
  }
  dashboard.launch_library = true;
  CHECK_FALSE(InspectLibrary(f.paths, dashboard, {game}).empty());
  PrepareLibrary(f.paths, dashboard, {game});
  CHECK(InspectLibrary(f.paths, dashboard, {game}).empty());
  CHECK(fs::exists(dashboard.user_root));
  // Disabling library participation preserves installed content and user data.
  Write(dashboard.user_root / "profiles/existing", "existing profile");
  dashboard.launch_library = false;
  CHECK_NOTHROW(PrepareLibrary(f.paths, dashboard, {game}));
  CHECK(DigestFile(dashboard.user_root / "profiles/existing")->sha256 == Hash("existing profile"));
}
TEST_CASE("catalog routing can describe an absent game but execution still rejects it") {
  Fixture f; auto manifest = f.root / "profile.toml";
  Write(manifest, "[project]\nname='sample'\ngame_root='.local/inputs/game'\n[entrypoint]\nfile_path='.local/inputs/game/default.xex'\n[x360n]\nnative_exe='.local/build/game.exe'\nuser_data_root='.local/user'\nxex_sha256='" + Hash("game") + "'\n");
  auto profile = LoadSessionProfile(f.paths, manifest, false);
  CHECK(profile.name == "sample");
  CHECK_THROWS(LoadSessionProfile(f.paths, manifest));
  LaunchRequest request; request.path = Utf8(profile.xex); CHECK_FALSE(MatchesLaunch(profile, request));
  Write(profile.xex, "game"); CHECK(MatchesLaunch(profile, request));
  CHECK_THROWS(LoadSessionProfile(f.paths, manifest));
  Write(profile.exe, "synthetic executable");
  CHECK_THROWS(LoadSessionProfile(f.paths, manifest));
  WriteTestReceipt(f.paths, "sample", manifest, profile.exe, {profile.xex});
  CHECK_NOTHROW(LoadSessionProfile(f.paths, manifest));
  Write(profile.xex, "changed game"); CHECK_THROWS(LoadSessionProfile(f.paths, manifest));
}

TEST_CASE("packaged environment is retryable and preserves existing sources and saves") {
  Fixture f; auto payload = f.root / "package/workspace"; auto destination = f.root / fs::path(u8"Dados do João 日本");
  Write(payload / "deps.lock.json", "fixture lock");
  Write(payload / "scripts/prepare.ps1", "fixture script");
  Write(payload / "payload.sha256", Hash("fixture lock") + "\tdeps.lock.json\n" + Hash("fixture script") + "\tscripts/prepare.ps1\n");
  InitializeEnvironment(payload, destination);
  Write(destination / ".local/user/save", "progress");
  CHECK_NOTHROW(InitializeEnvironment(payload, destination));
  CHECK(DigestFile(destination / ".local/user/save")->sha256 == Hash("progress"));
  Write(destination / "scripts/prepare.ps1", "preserve local change");
  CHECK_THROWS(InitializeEnvironment(payload, destination));
  CHECK(DigestFile(destination / "scripts/prepare.ps1")->sha256 == Hash("preserve local change"));
}

TEST_CASE("packaged environment rejects tampering and path traversal before writing") {
  Fixture f; auto payload = f.root / "package/workspace"; auto destination = f.root / "empty";
  Write(payload / "deps.lock.json", "different bytes");
  Write(payload / "payload.sha256", Hash("fixture lock") + "\tdeps.lock.json\n");
  CHECK_THROWS(InitializeEnvironment(payload, destination)); CHECK_FALSE(fs::exists(destination));
  Write(payload / "payload.sha256", Hash("different bytes") + "\t../outside\n");
  CHECK_THROWS(InitializeEnvironment(payload, destination)); CHECK_FALSE(fs::exists(destination));
}
TEST_CASE("interrupted source payload resumes without discarding partial bytes or saves") {
  Fixture f; auto payload = f.root / "package/workspace"; auto destination = f.root / "environment";
  Write(payload / "deps.lock.json", "fixture lock");
  Write(payload / "payload.sha256", Hash("fixture lock") + "\tdeps.lock.json\n");
  Write(destination / "deps.lock.json.x360n-tmp", "interrupted bytes");
  Write(destination / ".local/user/save", "progress");
  InitializeEnvironment(payload, destination);
  CHECK(DigestFile(destination / "deps.lock.json")->sha256 == Hash("fixture lock"));
  CHECK(DigestFile(destination / ".local/user/save")->sha256 == Hash("progress"));
  CHECK(DigestFile(destination / "deps.lock.json.x360n-tmp")->sha256 == Hash("interrupted bytes"));
}

TEST_CASE("payload update resumes after interruption and preserves content and original backups") {
  Fixture f; auto payload = f.root / "package/workspace", destination = f.root / "environment";
  auto publish = [&](const std::string& version) {
    Write(payload / "deps.lock.json", "fixture lock");
    Write(payload / "titles/one/source.cpp", version);
    Write(payload / "scripts/prepare.ps1", version);
    Write(payload / "payload.sha256", Hash("fixture lock") + "\tdeps.lock.json\n" + Hash(version) + "\ttitles/one/source.cpp\n" + Hash(version) + "\tscripts/prepare.ps1\n");
  };
  publish("old"); InitializeEnvironment(payload, destination);
  for (auto rel : {".local/inputs/game/default.xex", ".local/inputs/dashboards/dash.xex", ".local/user/profile", ".local/user/save"}) Write(destination / rel, "keep");
  publish("new");
  CHECK_FALSE(InspectEnvironment(payload, destination).current);
  CHECK_THROWS(InitializeEnvironment(payload, destination));
  CHECK_THROWS(InitializeEnvironment(payload, destination, true, [] { throw std::runtime_error("power loss"); }));
  CHECK(InspectEnvironment(payload, destination).interrupted);
  CHECK_FALSE(InspectEnvironment(payload, destination).current);
  CHECK_THROWS(InitializeEnvironment(payload, destination));
  CHECK_NOTHROW(InitializeEnvironment(payload, destination, true));
  CHECK(InspectEnvironment(payload, destination).current);
  CHECK(DigestFile(destination / ".local/payload-update/backup/scripts/prepare.ps1")->sha256 == Hash("old"));
  CHECK(DigestFile(destination / "titles/one/source.cpp")->sha256 == Hash("new"));
  for (auto rel : {".local/inputs/game/default.xex", ".local/inputs/dashboards/dash.xex", ".local/user/profile", ".local/user/save"}) CHECK(DigestFile(destination / rel)->sha256 == Hash("keep"));
  const auto time = fs::last_write_time(destination / "titles/one/source.cpp");
  InitializeEnvironment(payload, destination);
  CHECK((fs::last_write_time(destination / "titles/one/source.cpp") == time));
}

TEST_CASE("source update relies on C2 receipts and invalidates only affected preparations") {
  Fixture f; Import(f.paths, f.target, f.source); Write(f.target.exe, "fixture exe"); f.Receipt();
  Write(f.root / "titles/one.cpp", "old");
  WriteTestReceipt(f.paths, f.target.id, f.target.manifest, f.target.exe,
    {f.target.inputs[0].destination, f.target.inputs[1].destination, f.root / "titles/one.cpp"});
  auto other = f.target.exe.parent_path() / "other.exe", manifest = f.root / "titles/other_manifest.toml";
  Write(other, "independent exe"); Write(manifest, "[entrypoint]\nfile_path='../.local/inputs/dashboards/test/dash.xex'\n");
  WriteTestReceipt(f.paths, "other", manifest, other, {f.target.inputs[0].destination});
  auto payload = f.root / "package/workspace";
  Write(payload / "deps.lock.json", "fixture lock"); Write(payload / "titles/one.cpp", "new");
  auto manifestIndex = std::string{};
  for (const auto& file : {f.target.manifest, manifest}) {
    const auto rel = file.lexically_relative(f.root);
    fs::create_directories((payload / rel).parent_path()); fs::copy_file(file, payload / rel);
    manifestIndex += DigestFile(file)->sha256 + "\t" + rel.generic_string() + "\n";
  }
  Write(payload / "payload.sha256", Hash("fixture lock") + "\tdeps.lock.json\n" + Hash("new") + "\ttitles/one.cpp\n" + manifestIndex);
  REQUIRE(Inspect(f.paths, f.target).prepared);
  REQUIRE_FALSE(CheckPreparation(f.paths, "other", manifest, other));
  CHECK_THROWS(InitializeEnvironment(payload, f.root, true, [] { throw std::runtime_error("power loss"); }));
  CHECK_FALSE(Inspect(f.paths, f.target).prepared);
  CHECK(CheckPreparation(f.paths, "other", manifest, other)); // pending blocks even valid receipts
  InitializeEnvironment(payload, f.root, true);
  CHECK_FALSE(Inspect(f.paths, f.target).prepared);
  CHECK_FALSE(CheckPreparation(f.paths, "other", manifest, other));
  CHECK(fs::exists(PreparationReceipt(f.target.exe))); // Never delete or re-sign a stale receipt.
}

TEST_CASE("package identity rejects swapped binaries missing payload and foreign DLLs") {
  Fixture f; auto package = f.root / "distribution";
  Write(package / ("x360-native" + kExe), "frontend"); Write(package / ("app/x360n" + kExe), "supervisor");
  Write(package / ("app/x360n-extract" + kExe), "extractor");
  Write(package / "package.json", "metadata");
  Write(package / "app/workspace/deps.lock.json", "lock");
  auto payloadIndex = Hash("lock") + "\tdeps.lock.json\n";
  Write(package / "app/workspace/payload.sha256", payloadIndex);
  Write(package / "package.sha256", Hash("extractor") + "\tapp/x360n-extract" + kExe + "\n" + Hash("frontend") + "\tx360-native" + kExe + "\n" + Hash("supervisor") + "\tapp/x360n" + kExe + "\n" + Hash("metadata") + "\tpackage.json\n" + Hash(payloadIndex) + "\tapp/workspace/payload.sha256\n" + Hash("lock") + "\tapp/workspace/deps.lock.json\n");
  REQUIRE_NOTHROW(VerifyPackage(package));
  CHECK_NOTHROW(VerifyPackage(package, Hash(payloadIndex)));
  CHECK_THROWS(VerifyPackage(package, Hash("another source revision")));
  SECTION("foreign DLL") { Write(package / "app/fmt.dll", "incompatible"); CHECK_THROWS(VerifyPackage(package)); }
  SECTION("swapped supervisor") { Write(package / ("app/x360n" + kExe), "other version"); CHECK_THROWS(VerifyPackage(package)); }
  SECTION("swapped extractor") { Write(package / ("app/x360n-extract" + kExe), "other version"); CHECK_THROWS(VerifyPackage(package)); }
  SECTION("missing extractor") { fs::remove(package / ("app/x360n-extract" + kExe)); CHECK_THROWS(VerifyPackage(package)); }
  SECTION("swapped frontend") { Write(package / ("x360-native" + kExe), "other version"); CHECK_THROWS(VerifyPackage(package)); }
  SECTION("incomplete payload") { fs::remove(package / "app/workspace/deps.lock.json"); CHECK_THROWS(VerifyPackage(package)); }
  SECTION("missing index") { fs::remove(package / "package.sha256"); CHECK_THROWS(VerifyPackage(package)); }
}

TEST_CASE("retired managed files and local edits are preserved in update backups") {
  Fixture f; auto payload = f.root / "package/workspace", destination = f.root / "environment";
  Write(payload / "deps.lock.json", "lock"); Write(payload / "obsolete.cpp", "old");
  Write(payload / "payload.sha256", Hash("lock") + "\tdeps.lock.json\n" + Hash("old") + "\tobsolete.cpp\n");
  InitializeEnvironment(payload, destination);
  Write(destination / "obsolete.cpp", "local edit");
  Write(payload / "payload.sha256", Hash("lock") + "\tdeps.lock.json\n");
  CHECK_FALSE(InspectEnvironment(payload, destination).current);
  InitializeEnvironment(payload, destination, true);
  CHECK_FALSE(fs::exists(destination / "obsolete.cpp"));
  CHECK(DigestFile(destination / ".local/payload-update/backup/obsolete.cpp")->sha256 == Hash("local edit"));
  CHECK(InspectEnvironment(payload, destination).current);
}

TEST_CASE("legacy environment archives obsolete sources but keeps generated AOT and user data") {
  Fixture f; auto payload = f.root / "package/workspace", destination = f.root / "environment";
  Write(payload / "deps.lock.json", "lock"); Write(payload / "payload.sha256", Hash("lock") + "\tdeps.lock.json\n");
  Write(destination / "deps.lock.json", "lock");
  Write(destination / "src/old.cpp", "obsolete source");
  Write(destination / "titles/game/generated/game.0.cpp", "preserved AOT");
  const auto generatedTime = fs::last_write_time(destination / "titles/game/generated/game.0.cpp");
  REQUIRE_FALSE(InspectEnvironment(payload, destination).current);
  InitializeEnvironment(payload, destination, true);
  CHECK(InspectEnvironment(payload, destination).current);
  CHECK_FALSE(fs::exists(destination / "src/old.cpp"));
  CHECK(DigestFile(destination / ".local/payload-update/backup/src/old.cpp")->sha256 == Hash("obsolete source"));
  CHECK((fs::last_write_time(destination / "titles/game/generated/game.0.cpp") == generatedTime));
}

// Local package tests exercise the same folder import as the launcher.
// The game may still have a recipe in the previous payload.
static Target ImportReferenceGame(const ProjectPaths& paths, const ProjectPaths& original) {
  const auto source = original.inputs() / "games/castle_crashers/content";
  const auto id = ImportGame(paths, ReadCatalog(paths), source, source);
  const auto targets = ReadCatalog(paths);
  const auto it = std::find_if(targets.begin(), targets.end(), [&](const auto& t) { return t.id == id; });
  REQUIRE(it != targets.end());
  REQUIRE(it->title_id == "584108B7");
  REQUIRE(it->version == "0.0.1.3");
  REQUIRE(it->inputs.size() == 708);
  REQUIRE(it->catalog_id == "5126950ab93e695bdfc3a2bf59aa42d12e08b62794bb9a024b3151711fbc2b51");
  REQUIRE(it->catalogued);
  REQUIRE(Inspect(paths, *it).inputs_ok);
  REQUIRE_FALSE(Inspect(paths, *it).prepared);
  return *it;
}

TEST_CASE("real distribution updates a previous source payload and preserves imported sets", "[.local-update]") {
  const auto package = std::getenv("X360N_TEST_PACKAGE"), old = std::getenv("X360N_TEST_OLD_PAYLOAD"), original = std::getenv("X360N_TEST_SOURCE");
  REQUIRE(package); REQUIRE(old); REQUIRE(original);
  Fixture f; auto destination = f.root / fs::path(u8"Atualização João 日本");
  const auto payload = PathFromUtf8(package) / "app/workspace";
  VerifyPackage(PathFromUtf8(package));
  InitializeEnvironment(PathFromUtf8(old), destination);
  const auto before = ReadCatalog(ProjectPaths{destination});
  const auto originals = ReadCatalog(ProjectPaths{PathFromUtf8(original)});
  const auto game = ImportReferenceGame(ProjectPaths{destination}, ProjectPaths{PathFromUtf8(original)});
  {
    const std::string id = "dash_17559";
    auto target = std::find_if(before.begin(), before.end(), [&](const auto& t) { return t.id == id; });
    auto source = std::find_if(originals.begin(), originals.end(), [&](const auto& t) { return t.id == id; });
    REQUIRE(target != before.end()); REQUIRE(source != originals.end());
    REQUIRE(Import(ProjectPaths{destination}, *target, source->game_root) == target->inputs.size());
  }
  for (auto rel : {".local/user/profile", ".local/user/save"}) Write(destination / rel, "preserve user bytes");
  CHECK_FALSE(InspectEnvironment(payload, destination).current);
  CHECK_THROWS(InitializeEnvironment(payload, destination));
  CHECK_THROWS(InitializeEnvironment(payload, destination, true, [] { throw std::runtime_error("interrupted update"); }));
  CHECK_FALSE(InspectEnvironment(payload, destination).current);
  InitializeEnvironment(payload, destination, true);
  CHECK(InspectEnvironment(payload, destination).current);
  size_t verified = 0;
  for (const auto& t : ReadCatalog(ProjectPaths{destination})) {
    if (t.id != "dash_17559") {
      if (t.catalog_id != game.catalog_id) continue;
      CHECK(t.generic_aot);
      CHECK(fs::equivalent(t.game_root, game.game_root));
    }
    ++verified;
    CHECK(Inspect(ProjectPaths{destination}, t).inputs_ok);
    CHECK_FALSE(Inspect(ProjectPaths{destination}, t).prepared);
  }
  CHECK(verified == 2);
  for (auto rel : {".local/user/profile", ".local/user/save"}) CHECK(DigestFile(destination / rel)->sha256 == Hash("preserve user bytes"));
}
TEST_CASE("desktop opens an empty environment without inventing targets") {
  Fixture f;
  CHECK(ReadCatalog(f.paths).empty());
  auto state = Inspect(f.paths, f.target);
  CHECK_FALSE(state.inputs_ok); CHECK_FALSE(state.prepared); CHECK(state.issues.size() == 3);
}
TEST_CASE("import preserves originals and aliases only a matching module") {
  Fixture f;
  REQUIRE(Import(f.paths, f.target, f.source) == 2);
  CHECK(DigestFile(f.source / "system/xam.xex")->sha256 == Hash("module"));
  CHECK(DigestFile(f.target.inputs[1].destination)->sha256 == Hash("module"));
  CHECK(Import(f.paths, f.target, f.source) == 0);
  auto state = Inspect(f.paths, f.target);
  CHECK(state.inputs_ok); CHECK_FALSE(state.prepared);
  Write(f.target.exe, "synthetic build fixture");
  CHECK_FALSE(Inspect(f.paths, f.target).prepared);
  f.Receipt();
  CHECK(Inspect(f.paths, f.target).prepared);
}
TEST_CASE("wrong module version rejects the entire import before writing") {
  Fixture f; Write(f.source / "system/xam.xex", "other version");
  REQUIRE_THROWS(Import(f.paths, f.target, f.source));
  CHECK_FALSE(fs::exists(f.target.inputs[0].destination));
}
TEST_CASE("verified imports accept source filename case without weakening hashes", "[catalog-import-fonts]") {
  Fixture f;
  f.target.inputs.push_back({f.target.game_root / "XenonJKLatin.xtt", "xenonjklatin.xtt", Hash("complete JK font")});
  f.target.inputs.push_back({f.target.game_root / "XenonCLatin.xtt", "xenonclatin.xtt", Hash("complete C font")});
  Write(f.source / "xenonjklatin.xtt", "complete JK font");
  Write(f.source / "XENONCLATIN.XTT", "complete C font");
  REQUIRE(Import(f.paths, f.target, f.source) == 4);
  CHECK(Inspect(f.paths, f.target).inputs_ok);
  CHECK(DigestFile(f.source / "xenonjklatin.xtt")->sha256 == Hash("complete JK font"));
}
TEST_CASE("wrong bytes under an accepted name report hash mismatch instead of missing", "[catalog-import-fonts]") {
  Fixture f;
  f.target.inputs.push_back({f.target.game_root / "XenonJKLatin.xtt", "xenonjklatin.xtt", Hash("complete font")});
  Write(f.source / "xenonjklatin.xtt", "renamed patch");
  REQUIRE_THROWS_WITH(Import(f.paths, f.target, f.source), Catch::Matchers::ContainsSubstring("SHA-256 esperado"));
  CHECK_FALSE(fs::exists(f.target.inputs.front().destination));
}
TEST_CASE("inspection issues describe the same component in either language", "[catalog-diagnostics]") {
  Fixture f;
  const auto state = Inspect(f.paths, f.target);
  REQUIRE_FALSE(state.issues.empty());
  const auto& issue = state.issues.front();
  CHECK(issue.kind == InspectionIssue::MissingComponent);
  CHECK(issue.Describe().starts_with("Falta componente: "));
  CHECK(issue.Describe(true).starts_with("Missing component: "));
  CHECK(issue.Describe(true).find(Utf8(f.target.inputs.front().destination)) != std::string::npos);
  CHECK(InspectionIssue(InspectionIssue::StalePreparation).Describe(true).find("prepare again") != std::string::npos);
}
TEST_CASE("partial imports report incompatible sources and ignore them when a verified candidate exists", "[catalog-import-fonts]") {
  Fixture f;
  const auto font = f.target.game_root / "XenonJKLatin.xtt";
  f.target.inputs.push_back({font, "xenonjklatin.xtt", Hash("complete font")});
  Write(f.source / "xenonjklatin.xtt", "renamed patch");
  std::vector<ImportIssue> issues;
  CHECK(Import(f.paths, f.target, f.source, {}, true, false, &issues) == 2);
  REQUIRE(issues.size() == 1);
  CHECK(issues[0].actual_sha256 == Hash("renamed patch"));
  CHECK(issues[0].expected_sha256 == Hash("complete font"));
  CHECK(issues[0].actual_size == 13);
  CHECK(issues[0].Describe(true).find("Actual SHA-256: ") != std::string::npos);
  CHECK(issues[0].Describe(true).find("Próxima ação") == std::string::npos);
  CHECK_FALSE(fs::exists(font));
  Write(f.source / "complete/XenonJKLatin.xtt", "complete font");
  CHECK(Import(f.paths, f.target, f.source, {}, true, false, &issues) == 1);
  CHECK(issues.empty());
  CHECK(Inspect(f.paths, f.target).inputs_ok);
  Write(f.source / "complete/XenonJKLatin.xtt", "wrong source now");
  CHECK(Import(f.paths, f.target, f.source, {}, true, false, &issues) == 0);
  CHECK(issues.empty());
  CHECK(DigestFile(font)->sha256 == Hash("complete font"));
  Write(font, "installed patch");
  try { Import(f.paths, f.target, f.source); FAIL("Different installed bytes must be preserved."); }
  catch (const ImportError& error) {
    CHECK(error.issue.source == font);
    CHECK(error.issue.Describe(true).find("existing file was preserved") != std::string::npos);
  }
  CHECK(DigestFile(font)->sha256 == Hash("installed patch"));
}
TEST_CASE("local original font import distinguishes full fonts from renamed update patches", "[.local-import-fonts]") {
  const auto* source_value = std::getenv("X360N_TEST_FONT_SOURCE");
  const auto* patch_value = std::getenv("X360N_TEST_FONT_PATCH_SOURCE");
  REQUIRE(source_value); REQUIRE(patch_value);
  const auto source = PathFromUtf8(source_value), patches = PathFromUtf8(patch_value);
  Fixture f; f.target.inputs.clear(); f.target.aot = false;
  for (const auto* name : {"XenonJKLatin.xtt", "XenonCLatin.xtt"}) {
    const auto asset = std::find_if(std::begin(dash17559::kOriginalAssets), std::end(dash17559::kOriginalAssets),
                                  [&](const auto& entry) { return entry.path == name; });
    REQUIRE(asset != std::end(dash17559::kOriginalAssets));
    std::string lower = name; for (auto& c : lower) if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
    f.target.inputs.push_back({f.target.game_root / name, lower, std::string(asset->sha256)});
  }
  Write(f.paths.local() / "user/profile/save", "preserved");
  SECTION("complete lowercase fonts are accepted") {
    CHECK(Import(f.paths, f.target, source) == 2);
    CHECK(Inspect(f.paths, f.target).inputs_ok);
  }
  SECTION("patch bytes renamed to xtt remain rejected") {
    for (const auto& input : f.target.inputs) {
      const auto patch = patches / ("$flash_" + input.source_name + "p");
      fs::copy_file(patch, f.source / input.source_name);
      const auto digest = DigestFile(patch); REQUIRE(digest);
      std::cout << input.source_name << " patch bytes=" << digest->size << " SHA-256=" << digest->sha256 << '\n';
    }
    CHECK_THROWS_WITH(Import(f.paths, f.target, f.source), Catch::Matchers::ContainsSubstring("SHA-256 esperado"));
    std::vector<ImportIssue> issues;
    CHECK(Import(f.paths, f.target, f.source, {}, true, false, &issues) == 0);
    REQUIRE(issues.size() == 2);
    CHECK(issues[0].actual_sha256 == "7e9c994d3535af394d5338264690ed0df38ff0b4b7bdaa1dbce86e17e491fd6b");
    CHECK_FALSE(fs::exists(f.target.inputs.front().destination));
    CHECK(Import(f.paths, f.target, source) == 2);
    CHECK(Inspect(f.paths, f.target).inputs_ok);
  }
  for (const auto& input : f.target.inputs) CHECK(DigestFile(source / input.source_name)->sha256 == input.sha256);
  CHECK(DigestFile(f.paths.local() / "user/profile/save")->sha256 == Hash("preserved"));
}
TEST_CASE("import detects the exact target and reports a mixed folder as ambiguous") {
  Fixture f; auto older = f.target; older.id = "older"; older.inputs.front().sha256 = Hash("older dashboard");
  auto ids = DetectImportTargets({f.target, older}, f.source);
  REQUIRE(ids.size() == 1); CHECK(ids.front() == f.target.id);
  Write(f.source / "older/dash.xex", "older dashboard");
  CHECK(DetectImportTargets({f.target, older}, f.source).size() == 2);
  CHECK_FALSE(fs::exists(f.target.inputs.front().destination));
}
TEST_CASE("original system components do not become independent imports", "[system-component]") {
  Fixture f;
  f.target.kind = "dashboard";
  auto component = f.target;
  component.id = "system_component"; component.kind = "system"; component.importable = false;
  const std::vector<Target> catalog{component, f.target};
  const auto matches = DetectImportTargets(catalog, f.source);
  REQUIRE(matches.size() == 1);
  CHECK(matches.front() == f.target.id);
  const auto identity = IdentifyContent(catalog, f.source / "dash.xex");
  REQUIRE(identity.size() == 1);
  CHECK(identity.front().target_id == f.target.id);
  CHECK_FALSE(InGameLibrary(component));
  CHECK(DigestFile(f.source / "dash.xex")->sha256 == Hash("dashboard"));
}
TEST_CASE("an existing different destination is never overwritten") {
  Fixture f; Write(f.target.inputs[0].destination, "keep existing");
  REQUIRE_THROWS(Import(f.paths, f.target, f.source));
  CHECK(DigestFile(f.target.inputs[0].destination)->sha256 == Hash("keep existing"));
  CHECK_FALSE(fs::exists(f.target.inputs[1].destination));
}
TEST_CASE("import rejects paths outside inputs and leaves saves intact") {
  Fixture f; auto save = f.paths.local() / "user/save.bin"; Write(save, "progress");
  f.target.game_root = f.paths.local() / "user";
  REQUIRE_THROWS(Import(f.paths, f.target, f.source));
  CHECK(DigestFile(save)->sha256 == Hash("progress"));
}
TEST_CASE("cancelled import is retryable without changing original data") {
  Fixture f;
  REQUIRE_THROWS(Import(f.paths, f.target, f.source, [] { return true; }));
  CHECK_FALSE(fs::exists(f.target.inputs[0].destination));
  CHECK(Import(f.paths, f.target, f.source) == 2);
}
TEST_CASE("interrupted copy is preserved and import resumes with verified bytes") {
  Fixture f;
  auto staging = f.target.game_root / ".x360n-import-dash.xex";
  Write(staging / "verified.tmp", "partial bytes");
  CHECK(Import(f.paths, f.target, f.source) == 2);
  CHECK(DigestFile(f.target.inputs.front().destination)->sha256 == Hash("dashboard"));
  bool preserved = false;
  for (auto& entry : fs::directory_iterator(f.target.game_root))
    if (Utf8(entry.path().filename()).starts_with(".x360n-import-dash.xex.interrupted-"))
      preserved = DigestFile(entry.path() / "verified.tmp")->sha256 == Hash("partial bytes");
  CHECK(preserved);
}
TEST_CASE("import stages long Windows paths without exceeding the legacy path limit") {
  Fixture f;
  const auto relative = fs::path("media/audio/cars/Engines/Soundbanks/LOD1/Traffic_8D1_Duramax_EngAmb.fsb");
  // Final filenames fit MAX_PATH, while the verified staging path exceeds it.
  const auto base = f.paths.inputs() / "library";
  REQUIRE((base / "x" / relative).native().size() < 250);
  const auto padding = 250 - (base / "x" / relative).native().size();
  f.target.game_root = base / std::string(padding + 1, 'p');
  f.target.inputs = {{f.target.game_root / relative, Utf8(relative.filename()), Hash("audio"), relative}};
  Write(f.source / relative, "audio");
  REQUIRE(f.target.inputs.front().destination.native().size() == 250);
  REQUIRE(Import(f.paths, f.target, f.source) == 1);
  CHECK(DigestFile(f.target.inputs.front().destination)->sha256 == Hash("audio"));
  CHECK(Import(f.paths, f.target, f.source) == 0);
  CHECK(DigestFile(f.source / relative)->sha256 == Hash("audio"));
}
TEST_CASE("modified imported module disables prepared state") {
  Fixture f; Import(f.paths, f.target, f.source); Write(f.target.exe, "build fixture");
  f.Receipt();
  REQUIRE(Inspect(f.paths, f.target).prepared);
  Write(f.target.inputs[1].destination, "wrong module");
  CHECK_FALSE(Inspect(f.paths, f.target).prepared);
}
TEST_CASE("catalog requires the receipt and rejects replaced native artifacts") {
  Fixture f; Import(f.paths, f.target, f.source); Write(f.target.exe, "build fixture");
  CHECK_FALSE(Inspect(f.paths, f.target).prepared);
  f.Receipt();
  { const auto prepared = Inspect(f.paths, f.target); for (const auto& issue : prepared.issues) UNSCOPED_INFO(issue.Describe()); REQUIRE(prepared.prepared); }
  Write(f.target.exe, "other version");
  auto state = Inspect(f.paths, f.target);
  CHECK(state.inputs_ok); CHECK_FALSE(state.prepared);
  REQUIRE_FALSE(state.issues.empty()); CHECK(state.issues.front().Describe().find("prepare novamente") != std::string::npos);
}
TEST_CASE("local receipts keep an imported AOT game and dashboard ready", "[.preparation-local]") {
  const char* root = std::getenv("X360N_TEST_PREPARED_ROOT"); REQUIRE(root);
  ProjectPaths paths{PathFromUtf8(root)};
  auto targets = ReadCatalog(paths);
  const char* alternate = std::getenv("X360N_TEST_PREPARED_BUILDS");
  const auto builds = alternate ? PathFromUtf8(alternate) : paths.build() / "titles";
  const char* game = std::getenv("X360N_TEST_PREPARED_GAME"); REQUIRE(game);
  for (const std::string id : {game, "dash_17559"}) {
    CAPTURE(id);
    const auto target = std::find_if(targets.begin(), targets.end(), [&](const auto& t) { return t.id == id; });
    REQUIRE(target != targets.end());
    auto selected = *target;
    if (id == game) REQUIRE(selected.generic_aot);
    else selected.exe = builds / id / (id + kExe);
    for (auto& file : selected.runtime_files) file = selected.exe.parent_path() / file.filename();
    auto state = Inspect(paths, selected);
    for (const auto& issue : state.issues) INFO(issue.Describe());
    CHECK(state.inputs_ok); CHECK(state.prepared);
  }
}
TEST_CASE("catalog is per target and accepts Unicode workspace paths") {
  Fixture f;
  Write(f.root / "titles/dash_test/dash_test_manifest.toml", R"(
[project]
game_root = "../../.local/inputs/dashboards/test"
)");
  Write(f.root / "titles/dash_test/preparation.toml",
        "label = 'Test'\nlimitations = 'Synthetic fixture'\nsession = true\n"
        "[[files]]\npath = 'dash.xex'\nsource_name = 'dash.xex'\nsha256 = '" + Hash("dashboard") + "'\n");
  auto catalog = ReadCatalog(f.paths);
  REQUIRE(catalog.size() == 1);
  CHECK(catalog[0].session);
  CHECK_FALSE(catalog[0].launch_library);
  CHECK(catalog[0].game_root == fs::weakly_canonical(f.target.game_root));
  CHECK(Utf8(f.root).find("á") != std::string::npos);
  for (const bool enabled : {true, false}) {
    Write(f.root / "titles/dash_test/dash_test_manifest.toml",
          std::string("[project]\ngame_root='../../.local/inputs/dashboards/test'\n[x360n]\nlaunch_library=") +
          (enabled ? "true\n" : "false\n"));
    const auto updated = ReadCatalog(f.paths);
    REQUIRE(updated.size() == 1);
    CHECK(updated[0].session);
    CHECK(updated[0].launch_library == enabled);
  }
}

TEST_CASE("missing runtime and interrupted build never qualify an old exe as prepared") {
  Fixture f; REQUIRE(Import(f.paths, f.target, f.source) == 2);
  Write(f.target.exe, "old build");
  f.target.runtime_files = {f.target.exe.parent_path() / "runtime.dll"};
  CHECK_FALSE(Inspect(f.paths, f.target).prepared);
  Write(f.target.runtime_files.front(), "runtime fixture");
  f.Receipt();
  REQUIRE(Inspect(f.paths, f.target).prepared);
  Write(PreparationMarker(f.paths, f.target), "incomplete");
  CHECK_FALSE(Inspect(f.paths, f.target).prepared);
  fs::remove(PreparationMarker(f.paths, f.target));
  CHECK(Inspect(f.paths, f.target).prepared);
}

TEST_CASE("runtime failure remains visible without discarding a verified build", "[generic-aot]") {
  Fixture f; REQUIRE(Import(f.paths, f.target, f.source) == 2);
  Write(f.target.exe, "native build"); f.Receipt();
  REQUIRE(Inspect(f.paths, f.target).prepared);
  const auto error = f.paths.local()/"preparation"/(f.target.id+".runtime-error");
  Write(error, "Runtime failed\nReport: run/report.json\n");
  const auto state=Inspect(f.paths,f.target);
  CHECK(state.prepared); CHECK(state.inputs_ok); CHECK(state.interrupted);
  CHECK(std::any_of(state.issues.begin(),state.issues.end(),[](const auto& issue){return issue.Describe()=="Report: run/report.json";}));
  CHECK(fs::exists(f.target.exe));
  const auto preview = Inspect(f.paths, f.target, InspectionMode::Preview);
  CHECK(preview.launch_candidate); CHECK(preview.interrupted);
  CHECK(std::any_of(preview.issues.begin(),preview.issues.end(),[](const auto& issue){return issue.Describe()=="Report: run/report.json";}));
  CHECK_NOTHROW(VerifyCatalogLaunch(f.paths, {f.target}, f.target.id, f.target.manifest));
  CHECK(fs::exists(error));
  SECTION("changed executable remains blocked") { Write(f.target.exe, "changed since preparation"); }
  SECTION("interrupted preparation remains blocked") { Write(PreparationMarker(f.paths, f.target), "interrupted"); }
  CHECK_THROWS(VerifyCatalogLaunch(f.paths, {f.target}, f.target.id, f.target.manifest));
  CHECK(fs::exists(error));
}
TEST_CASE("dashboard retains verified generic routes after a runtime failure", "[generic-aot][session]") {
  Fixture f; REQUIRE(Import(f.paths, f.target, f.source) == 2);
  const auto project = f.paths.local() / "aot" / f.target.id;
  f.target.manifest = project / (f.target.id + "_manifest.toml");
  Write(project / "preparation.toml", "kind='game'\n[library]\ntitle_id='12345678'\ncontent_type='00004000'\nfile_name='package'\n");
  const auto fields = "\ngame_root='" + Utf8(f.target.game_root) + "'\n[entrypoint]\nfile_path='" +
      Utf8(f.target.inputs.front().destination) + "'\n[x360n]\nuser_data_root='" +
      Utf8(f.paths.local() / "user/console") + "'\nxex_sha256='" + Hash("dashboard") + "'\nnative_exe='";
  Write(f.target.manifest, "[project]\nname='" + f.target.id + "'" + fields + Utf8(f.target.exe) + "'\n");
  Write(f.target.exe, "verified generic build");
  WriteTestReceipt(f.paths, f.target.id, f.target.manifest, f.target.exe,
      {f.target.inputs[0].destination, f.target.inputs[1].destination});
  const auto console = f.root / "titles/console/console_manifest.toml";
  Write(console, "[project]\nname='console'" + fields + Utf8(NativeTitleExecutable(f.paths, "console")) + "'\nlaunch_library=true\n");
  REQUIRE(LoadSessionProfile(f.paths, console, false).launch_targets == std::vector<fs::path>{f.target.manifest});
  const auto error = f.paths.local() / "preparation" / (f.target.id + ".runtime-error");
  Write(error, "Runtime failed\nReport: run/report.json\n");
  CHECK(LoadSessionProfile(f.paths, console, false).launch_targets == std::vector<fs::path>{f.target.manifest});
  CHECK(fs::exists(error));
  SECTION("changed executable remains blocked") { Write(f.target.exe, "changed executable"); }
  SECTION("interrupted preparation remains blocked") { Write(PreparationMarker(f.paths, f.target), "interrupted"); }
  CHECK(LoadSessionProfile(f.paths, console, false).launch_targets.empty());
}
TEST_CASE("generic My Games registration leaves game assets at the import", "[launcher-flow][launch-preflight]") {
  Fixture f;
  Import(f.paths, f.target, f.source);
  Write(f.target.exe, "prepared fixture");
  f.Receipt();
  auto game = f.target;
  game.generic_aot = true;
  game.library = {"12345678", "000D0000", "package", "Synthetic fixture", Hash("package")};
  const auto xex = game.game_root / "default.xex";
  Write(xex, "entry");
  game.inputs.push_back({xex, "default.xex", Hash("entry"), "default.xex"});
  const auto asset = game.game_root / "data/level.bin";
  Write(asset, "assets");
  game.inputs.push_back({asset, "level.bin", Hash("assets"), "data/level.bin"});
  Target dashboard;
  dashboard.session = dashboard.launch_library = true;
  dashboard.user_root = f.paths.local() / "user/console";
  const auto folder = dashboard.user_root / "0000000000000000/12345678/000D0000/package";
  const auto header = dashboard.user_root / "0000000000000000/12345678/Headers/000D0000/package.header";
  CHECK_THROWS(NeedsLibraryRegistration(f.paths, dashboard, {game}, [] { return true; }));
  CHECK(NeedsLibraryRegistration(f.paths, dashboard, {game}));
  PrepareLibrary(f.paths, dashboard, {game});
  REQUIRE(fs::exists(header));
  REQUIRE(DigestFile(folder / "default.xex")->sha256 == Hash("entry"));
  CHECK_FALSE(fs::exists(folder / "data"));
  CHECK_FALSE(fs::exists(folder / "system"));
  CHECK_FALSE(NeedsLibraryRegistration(f.paths, dashboard, {game}));
  REQUIRE(InspectLibrary(f.paths, dashboard, {game}).empty());
  SECTION("each imported disc of a set keeps its own My Games install") {
    // A console installs every disc on its own; the original dashboard decides how My Games
    // presents them. The registered import becomes disc 2 once disc 1 of its set is imported.
    auto second = game; second.disc_number = 2; second.disc_count = 2;
    auto first = second; first.id = first.catalog_id = "disc-1"; first.disc_number = 1;
    first.library.file_name = "disc-1"; first.exe = f.paths.local() / "unprepared.exe";
    const std::vector<Target> set{first, second};
    CHECK_FALSE(NeedsLibraryRegistration(f.paths, dashboard, set));
    CHECK(InspectLibrary(f.paths, dashboard, set).empty());
    PrepareLibrary(f.paths, dashboard, set);
    CHECK(fs::exists(header));
    CHECK(DigestFile(folder / "default.xex")->sha256 == Hash("entry"));
  }
  SECTION("upgrade an XEX-only Arcade registration and invalidate its cached listing once") {
    const auto cache = dashboard.user_root / "0000000000000000/FFFE07DF/00040000/ContentCache.pkg/CDIs.bin";
    const std::string xml = R"(<ArcadeInfo><TitleInfo ImagePath="images\ICON.png"/></ArcadeInfo>)";
    std::string info;
    SECTION("UTF-8") { info = xml; }
    SECTION("UTF-16BE") {
      info = "\xfe\xff";
      for (char c : xml) { info += '\0'; info += c; }
    }
    SECTION("UTF-16LE") {
      info = "\xff\xfe";
      for (char c : xml) { info += c; info += '\0'; }
    }
    const auto metadata = game.game_root / "ArcadeInfo.xml";
    const auto icon = game.game_root / "images/icon.PNG";
    Write(cache, "stale");
    Write(metadata, info);
    Write(icon, "icon");
    Write(game.game_root / "map.png", "map");
    game.inputs.push_back({metadata, "ArcadeInfo.xml", Hash(info), "ArcadeInfo.xml"});
    game.inputs.push_back({icon, "icon.PNG", Hash("icon"), "images/icon.PNG"});
    game.inputs.push_back({game.game_root / "map.png", "map.png", Hash("map"), "map.png"});
    REQUIRE(NeedsLibraryRegistration(f.paths, dashboard, {game}));
    REQUIRE_FALSE(InspectLibrary(f.paths, dashboard, {game}).empty());
    PrepareLibrary(f.paths, dashboard, {game});
    CHECK(DigestFile(folder / "ArcadeInfo.xml")->sha256 == Hash(info));
    CHECK(DigestFile(folder / "images/icon.PNG")->sha256 == Hash("icon"));
    CHECK_FALSE(fs::exists(folder / "map.png"));
    CHECK_FALSE(fs::exists(folder / "data"));
    CHECK_FALSE(fs::exists(cache));
    CHECK_FALSE(NeedsLibraryRegistration(f.paths, dashboard, {game}));
    Write(cache, "fresh");
    PrepareLibrary(f.paths, dashboard, {game});
    CHECK(DigestFile(cache)->sha256 == Hash("fresh"));
    Write(folder / "ArcadeInfo.xml", "changed");
    CHECK_FALSE(InspectLibrary(f.paths, dashboard, {game}).empty());
    CHECK_THROWS(PrepareLibrary(f.paths, dashboard, {game}));
  }
  SECTION("unread assets are still mandatory at game launch") {
    CHECK(Inspect(f.paths, game).prepared);
    const auto stamp = fs::last_write_time(asset);
    Write(asset, "tamper");
    fs::last_write_time(asset, stamp);
    CHECK(InspectLibrary(f.paths, dashboard, {game}).empty());
    CHECK_FALSE(Inspect(f.paths, game).prepared);
    CHECK_THROWS(VerifyCatalogLaunch(f.paths, {game}, game.id, game.manifest));
  }
  SECTION("presence cannot authenticate a changed registration") {
    Write(folder / "default.xex", "wrong");
    CHECK_FALSE(NeedsLibraryRegistration(f.paths, dashboard, {game}));
    CHECK_FALSE(InspectLibrary(f.paths, dashboard, {game}).empty());
    CHECK_THROWS(PrepareLibrary(f.paths, dashboard, {game}));
    CHECK(DigestFile(xex)->sha256 == Hash("entry"));
  }
  SECTION("missing entry and missing header are repaired without copying the disc") {
    fs::remove(folder / "default.xex");
    CHECK(NeedsLibraryRegistration(f.paths, dashboard, {game}));
    PrepareLibrary(f.paths, dashboard, {game});
    fs::remove(header);
    CHECK(NeedsLibraryRegistration(f.paths, dashboard, {game}));
    PrepareLibrary(f.paths, dashboard, {game});
    CHECK_FALSE(NeedsLibraryRegistration(f.paths, dashboard, {game}));
    CHECK_FALSE(fs::exists(folder / "data"));
  }
  SECTION("ambiguous or absent original entry cannot be registered") {
    game.inputs.push_back({game.game_root / "DEFAULT.XEX", "DEFAULT.XEX", Hash("other"), {}});
    CHECK_THROWS(RegistrationInputs(game));
    game.inputs.resize(2);
    CHECK_THROWS(RegistrationInputs(game));
  }
}
TEST_CASE("launcher completes missing registration from a valid build without manual repair", "[launcher-flow]") {
  Fixture f; Import(f.paths, f.target, f.source);
  Write(f.target.exe, "prepared fixture"); f.Receipt();
  auto game = f.target;
  game.library = {"12345678", "000D0000", "package", "Synthetic fixture", Hash("package")};
  auto dashboard = game;
  dashboard.id = "dashboard"; dashboard.kind = "dashboard";
  dashboard.session = true; dashboard.launch_library = true;
  dashboard.user_root = f.paths.local() / "user/dashboard";
  dashboard.manifest = f.root / "titles/dashboard/dashboard_manifest.toml";
  dashboard.exe = NativeTitleExecutable(f.paths, "dashboard");
  Write(dashboard.manifest, "[project]\nname='dashboard'\n[entrypoint]\nfile_path='../../.local/inputs/dashboards/test/dash.xex'\n");
  Write(dashboard.exe, "dashboard fixture");
  WriteTestReceipt(f.paths, dashboard.id, dashboard.manifest, dashboard.exe,
      {game.inputs[0].destination, game.inputs[1].destination});
  const auto header = dashboard.user_root / "0000000000000000/12345678/Headers/000D0000/package.header";
  Write(dashboard.user_root / "profiles/account", "existing profile");
  Write(dashboard.user_root / "saves/game", "existing save");
  const auto receipt = DigestFile(fs::path(game.exe.string() + ".preparation.json"))->sha256;
  SECTION("prepare game and repeat the operation") {
    CHECK_FALSE(InspectLibrary(f.paths, game, {game, dashboard}).empty());
    REQUIRE(CompleteLibraryPreparation(f.paths, game, {game, dashboard}));
    CHECK(fs::exists(header));
    CHECK(InspectLibrary(f.paths, game, {game, dashboard}).empty());
    CHECK(CompleteLibraryPreparation(f.paths, game, {game, dashboard}));
  }
  SECTION("starting dashboard completes the imported game's registration") {
    CHECK_THROWS(VerifyCatalogLaunch(f.paths, {game, dashboard}, dashboard.id, dashboard.manifest));
    REQUIRE(CompleteLibraryPreparation(f.paths, dashboard, {game, dashboard}));
    CHECK(fs::exists(header));
    CHECK_NOTHROW(VerifyCatalogLaunch(f.paths, {game, dashboard}, dashboard.id, dashboard.manifest));
    CHECK(CompleteLibraryPreparation(f.paths, dashboard, {game, dashboard}));
  }
  SECTION("invalid dashboard does not register games") {
    Write(dashboard.exe, "changed executable");
    CHECK_FALSE(CompleteLibraryPreparation(f.paths, dashboard, {game, dashboard}));
    CHECK_FALSE(fs::exists(header));
  }
  SECTION("an unimported recipe is not a prepared library game") {
    game.catalog_id.clear();
    CHECK_FALSE(CompleteLibraryPreparation(f.paths, game, {game, dashboard}));
    CHECK_FALSE(fs::exists(header));
  }
  SECTION("an unsupported recipe never publishes a registration") {
    game.aot = false;
    CHECK_FALSE(CompleteLibraryPreparation(f.paths, game, {game, dashboard}));
    CHECK_FALSE(fs::exists(header));
  }
  SECTION("dashboard without library opt in remains untouched") {
    auto isolated = dashboard; isolated.id = "isolated";
    isolated.launch_library = false;
    isolated.user_root = f.paths.local() / "user/isolated";
    REQUIRE(CompleteLibraryPreparation(f.paths, game, {game, dashboard, isolated}));
    CHECK(fs::exists(header));
    CHECK_FALSE(fs::exists(isolated.user_root));
  }
  SECTION("missing executable never publishes registration") {
    fs::remove(game.exe);
    CHECK_FALSE(CompleteLibraryPreparation(f.paths, game, {game, dashboard}));
    CHECK_FALSE(fs::exists(header));
  }
  SECTION("missing dependency never publishes registration") {
    game.dependencies = {"absent"};
    CHECK_THROWS(CompleteLibraryPreparation(f.paths, game, {game, dashboard}));
    CHECK_FALSE(fs::exists(header));
  }
  SECTION("cancelled registration can be retried") {
    CHECK_THROWS(CompleteLibraryPreparation(f.paths, game, {game, dashboard}, [] { return true; }));
    CHECK_FALSE(fs::exists(header));
    CHECK(CompleteLibraryPreparation(f.paths, game, {game, dashboard}));
  }
  SECTION("different installed bytes are preserved") {
    const auto installed = dashboard.user_root / "0000000000000000/12345678/000D0000/package/dash.xex";
    Write(installed, "different");
    CHECK_THROWS(CompleteLibraryPreparation(f.paths, game, {game, dashboard}));
    CHECK(DigestFile(installed)->sha256 == Hash("different"));
    CHECK_FALSE(fs::exists(header));
  }
  CHECK(DigestFile(fs::path(game.exe.string() + ".preparation.json"))->sha256 == receipt);
  CHECK(DigestFile(dashboard.user_root / "profiles/account")->sha256 == Hash("existing profile"));
  CHECK(DigestFile(dashboard.user_root / "saves/game")->sha256 == Hash("existing save"));
}

TEST_CASE("original library registration validates all bytes and publishes the header last") {
  Fixture f; Import(f.paths, f.target, f.source);
  Write(f.target.exe, "prepared fixture"); f.Receipt();
  auto game = f.target;
  game.library = {"584108B7", "000D0000", "F9432A7FE407A3C196C95D0FFD4A540937FD4EEC58", "Castle Crashers", Hash("package provenance")};
  Target session; session.session = true; session.launch_library = true; session.user_root = f.paths.local() / "user/dashboard";
  session.dependencies = {game.id};
  session.inputs = game.inputs;
  CHECK_FALSE(InspectLibrary(f.paths, game, {game, session}).empty());
  auto base = session.user_root / "0000000000000000/584108B7";
  auto header = base / "Headers/000D0000" / (game.library.file_name + ".header");
  auto installed = base / "000D0000" / game.library.file_name;
  CHECK_FALSE(InspectLibrary(f.paths, session, {game}).empty());
  Write(installed / "dash.xex.x360n-library-tmp", "interrupted");
  CHECK_THROWS(PrepareLibrary(f.paths, session, {game}, [] { return true; }));
  CHECK_FALSE(fs::exists(header));
  PrepareLibrary(f.paths, session, {game});
  CHECK(InspectLibrary(f.paths, session, {game}).empty());
  CHECK(InspectLibrary(f.paths, game, {game, session}).empty());
  // Exact reference generated for the original LIVE metadata in the working
  // dashboard, independent of these synthetic fixture content bytes.
  CHECK(DigestFile(header)->sha256 == "3b5f5f95911839ccd0227af47c742dac659e2542d4d141cf9854ed4d37063b7c");
  CHECK(fs::file_size(header) == 0x148); // no invented license trailer
  CHECK_NOTHROW(PrepareLibrary(f.paths, session, {game}));
  Write(installed / "dash.xex", "preserve installed data");
  CHECK_THROWS(PrepareLibrary(f.paths, session, {game}));
  CHECK(DigestFile(installed / "dash.xex")->sha256 == Hash("preserve installed data"));
  CHECK_FALSE(InspectLibrary(f.paths, session, {game}).empty());
  CHECK_FALSE(InspectLibrary(f.paths, game, {game, session}).empty());
}

TEST_CASE("original library supports long content paths without Windows policy changes") {
  Fixture f; Import(f.paths, f.target, f.source);
  Write(f.target.exe, "prepared fixture"); f.Receipt();
  auto game = f.target;
  game.library = {"584108B7", "000D0000", "F9432A7FE407A3C196C95D0FFD4A540937FD4EEC58", "Castle Crashers", Hash("package provenance")};
  Target session; session.session = true; session.launch_library = true;
  session.user_root = f.root / std::string(110, 'x');
  session.dependencies = {game.id};
#ifdef _WIN32  // beyond the classic MAX_PATH; other systems have no such limit to cross
  REQUIRE((session.user_root / "0000000000000000/584108B7/000D0000" / game.library.file_name / "system/xam_ui.xex.x360n-library-tmp").native().size() > 260);
#endif
  REQUIRE_NOTHROW(PrepareLibrary(f.paths, session, {game}));
  CHECK(InspectLibrary(f.paths, session, {game}).empty());
  CHECK_NOTHROW(PrepareLibrary(f.paths, session, {game}));
}

TEST_CASE("original library archives only verified obsolete content type registrations", "[library-content-type]") {
  Fixture f; Import(f.paths, f.target, f.source);
  Write(f.target.exe, "prepared fixture"); f.Receipt();
  auto game = f.target;
  game.library = {"12345678", "00004000", "same-package", "Synthetic title", Hash("package")};
  Target dashboard; dashboard.session = true; dashboard.launch_library = true; dashboard.user_root = f.paths.local() / "user/dashboard";
  PrepareLibrary(f.paths, dashboard, {game});
  const auto base = dashboard.user_root / "0000000000000000/12345678";
  const auto old_header = base / "Headers/00004000/same-package.header";
  REQUIRE(fs::exists(old_header));
  const auto old_hash = DigestFile(old_header)->sha256;
  const auto old_file = base / "00004000/same-package/dash.xex";
  Write(dashboard.user_root / "profiles/account", "existing account");
  Write(dashboard.user_root / "saves/progress", "existing progress");
  const auto shared_cache = dashboard.user_root / "0000000000000000/FFFE07DF/00040000/ContentCache.pkg/CDIs.bin";
  const auto account_cache = dashboard.user_root / "E000000000000001/FFFE07DF/00040000/ContentCache.pkg/CDIs.bin";
  Write(shared_cache, "shared derived list"); Write(account_cache, "account derived list");
  game.library.content_type = "000D0000";
  bool archived_content = false;
  SECTION("identical installed inventory and aggregate migrate without losing user data") {
    CHECK_FALSE(InspectLibrary(f.paths, dashboard, {game}).empty());
    PrepareLibrary(f.paths, dashboard, {game});
    archived_content = true;
    CHECK_FALSE(fs::exists(old_header));
    CHECK(fs::exists(base / "Headers/000D0000/same-package.header"));
    REQUIRE(fs::is_directory(dashboard.user_root / ".x360n-inactive-headers"));
    unsigned saved = 0;
    for (const auto& entry : fs::directory_iterator(dashboard.user_root / ".x360n-inactive-headers")) {
      CHECK(DigestFile(entry.path())->sha256 == old_hash); ++saved;
    }
    CHECK(saved == 1);
    CHECK_FALSE(fs::exists(shared_cache)); CHECK_FALSE(fs::exists(account_cache));
    unsigned caches = 0;
    for (const auto& entry : fs::recursive_directory_iterator(dashboard.user_root / ".x360n-library-cache-archive")) {
      if (!entry.is_regular_file()) continue;
      const auto hash = DigestFile(entry.path())->sha256;
      CHECK((hash == Hash("shared derived list") || hash == Hash("account derived list"))); ++caches;
    }
    CHECK(caches == 2);
    unsigned payload_files = 0;
    for (const auto& entry : fs::recursive_directory_iterator(dashboard.user_root / ".x360n-inactive-content")) {
      if (!entry.is_regular_file()) continue;
      const auto hash = DigestFile(entry.path())->sha256;
      CHECK((hash == Hash("dashboard") || hash == Hash("module"))); ++payload_files;
    }
    CHECK(payload_files == 2);
    CHECK(InspectLibrary(f.paths, dashboard, {game}).empty());
    CHECK_NOTHROW(PrepareLibrary(f.paths, dashboard, {game}));
  }
  SECTION("different metadata is preserved and refused") {
    Write(old_header, "unowned header with license data");
    CHECK_THROWS(PrepareLibrary(f.paths, dashboard, {game}));
    CHECK(DigestFile(old_header)->sha256 == Hash("unowned header with license data"));
    CHECK_FALSE(fs::exists(base / "Headers/000D0000/same-package.header"));
    CHECK(fs::exists(shared_cache)); CHECK(fs::exists(account_cache));
  }
  SECTION("different installed bytes are preserved and refused") {
    Write(old_file, "different content");
    CHECK_THROWS(PrepareLibrary(f.paths, dashboard, {game}));
    CHECK(fs::exists(old_header));
    CHECK(DigestFile(old_file)->sha256 == Hash("different content"));
  }
  SECTION("additional unrecognized files are preserved and refused") {
    const auto extra = old_file.parent_path() / "unrecognized.license";
    Write(extra, "preserve extra data");
    CHECK_THROWS(PrepareLibrary(f.paths, dashboard, {game}));
    CHECK(fs::exists(old_header));
    CHECK(DigestFile(extra)->sha256 == Hash("preserve extra data"));
  }
  SECTION("another catalogued recipe retains its own content type") {
    auto other = game; other.library.content_type = "00004000";
    other.id = "other";
    other.manifest = f.root / "titles/other/other_manifest.toml";
    other.exe = NativeTitleExecutable(f.paths, "other");
    Write(other.manifest, "[project]\nname='other'\n[entrypoint]\nfile_path='../../.local/inputs/dashboards/test/dash.xex'\n");
    Write(other.exe, "other build");
    WriteTestReceipt(f.paths, other.id, other.manifest, other.exe,
                     {other.inputs[0].destination, other.inputs[1].destination});
    PrepareLibrary(f.paths, dashboard, {game, other});
    CHECK(DigestFile(old_header)->sha256 == old_hash);
    CHECK(InspectLibrary(f.paths, dashboard, {game, other}).empty());
  }
  SECTION("cancellation preserves the old registration") {
    CHECK_THROWS(PrepareLibrary(f.paths, dashboard, {game}, [] { return true; }));
    CHECK(DigestFile(old_header)->sha256 == old_hash);
  }
  CHECK(fs::exists(old_file) == !archived_content);
  CHECK(DigestFile(dashboard.user_root / "profiles/account")->sha256 == Hash("existing account"));
  CHECK(DigestFile(dashboard.user_root / "saves/progress")->sha256 == Hash("existing progress"));
}

TEST_CASE("original library withdraws stale builds and discovers additional recipes") {
  Fixture f; Import(f.paths, f.target, f.source);
  Write(f.target.exe, "prepared fixture"); f.Receipt();
  auto game = f.target;
  game.library = {"12345678", "000D0000", "first", "First game", Hash("package")};
  auto second = game; second.id = "second";
  second.library = {"87654321", "000D0000", "second", "Second game", Hash("package2")};
  second.manifest = f.root / "titles/second/second_manifest.toml";
  second.exe = NativeTitleExecutable(f.paths, "second");
  Write(second.manifest, "[project]\nname='second'\n[entrypoint]\nfile_path='../../.local/inputs/dashboards/test/dash.xex'\n");
  Write(second.exe,"second build");
  WriteTestReceipt(f.paths,second.id,second.manifest,second.exe,{second.inputs[0].destination,second.inputs[1].destination});
  Target dashboard; dashboard.session=true; dashboard.launch_library=true; dashboard.user_root=f.paths.local()/"user/dashboard";
  const auto first_header=dashboard.user_root/"0000000000000000/12345678/Headers/000D0000/first.header";
  const auto second_header=dashboard.user_root/"0000000000000000/87654321/Headers/000D0000/second.header";
  PrepareLibrary(f.paths,dashboard,{game,second});
  CHECK(fs::exists(first_header)); CHECK(fs::exists(second_header));
  Write(PreparationMarker(f.paths,second),"interrupted");
  PrepareLibrary(f.paths,dashboard,{game,second});
  CHECK(fs::exists(first_header)); CHECK_FALSE(fs::exists(second_header));
  CHECK(fs::exists(dashboard.user_root/"0000000000000000/87654321/000D0000/second/dash.xex"));
  fs::remove(PreparationMarker(f.paths,second));
  PrepareLibrary(f.paths,dashboard,{game,second}); CHECK(fs::exists(second_header));
}

TEST_CASE("local packaged payload imports the complete validated sets into a fresh Unicode environment", "[.local-package]") {
  const char* package = std::getenv("X360N_TEST_PACKAGE");
  const char* original = std::getenv("X360N_TEST_SOURCE");
  REQUIRE(package); REQUIRE(original);
  Fixture f; auto root = f.root / fs::path(u8"Ambiente João 日本");
  InitializeEnvironment(PathFromUtf8(package) / "app/workspace", root);
  const auto game = ImportReferenceGame(ProjectPaths{root}, ProjectPaths{PathFromUtf8(original)});
  REQUIRE(game.generic_aot);
  auto targets = ReadCatalog(ProjectPaths{root});
  CHECK(ImportReferenceGame(ProjectPaths{root}, ProjectPaths{PathFromUtf8(original)}).id == game.id);
  auto source_targets = ReadCatalog(ProjectPaths{PathFromUtf8(original)});
  REQUIRE(targets.size() >= 3);
  for (const auto& t : targets) {
    if (t.id != "dash_17559") continue;
    auto it = std::find_if(source_targets.begin(), source_targets.end(), [&](const auto& s) { return s.id == t.id; });
    REQUIRE(it != source_targets.end());
    INFO(t.id);
    CHECK(Import(ProjectPaths{root}, t, it->game_root) == t.inputs.size());
    const auto state = Inspect(ProjectPaths{root}, t);
    CHECK(state.inputs_ok);
    CHECK_FALSE(state.prepared);
    CHECK(Import(ProjectPaths{root}, t, it->game_root) == 0);
    CHECK(Inspect(ProjectPaths{PathFromUtf8(original)}, *it).inputs_ok);
    // The menu needs its language typeface as well as SegoeXbox-Light.
    // A missing typeface must prevent a false "content complete" result.
    REQUIRE(fs::remove(t.game_root / "XenonJKLatin.xtt"));
    CHECK_FALSE(Inspect(ProjectPaths{root}, t).inputs_ok);
    CHECK(Import(ProjectPaths{root}, t, it->game_root) == 1);
    CHECK(Inspect(ProjectPaths{root}, t).inputs_ok);
  }
  auto dash = std::find_if(targets.begin(), targets.end(), [](const auto& t) { return t.id == "dash_17559"; });
  REQUIRE(dash != targets.end());
  // Imported games without a native build must not block the dashboard or be
  // advertised as launchable content in its original library.
  REQUIRE(InspectLibrary(ProjectPaths{root}, *dash, targets).empty());
  PrepareLibrary(ProjectPaths{root}, *dash, targets);
  CHECK(InspectLibrary(ProjectPaths{root}, *dash, targets).empty());
  CHECK_NOTHROW(PrepareLibrary(ProjectPaths{root}, *dash, targets));
}

namespace {
void CheckLocalLibrary(bool require_prepared_dashboard) {
  const char* root = std::getenv("X360N_TEST_PREPARED_ROOT"); REQUIRE(root);
  if (!require_prepared_dashboard) REQUIRE(std::getenv("X360N_TEST_PREPARED_GAME"));
  ProjectPaths paths{PathFromUtf8(root)};
  const auto targets = ReadCatalog(paths);
  const auto dash = std::find_if(targets.begin(), targets.end(), [](const auto& t) { return t.id == "dash_17559"; });
  REQUIRE(dash != targets.end());
  const auto dashboard_state = Inspect(paths, *dash);
  CAPTURE(dashboard_state.issues);
  if (require_prepared_dashboard) REQUIRE(dashboard_state.prepared);
  else REQUIRE(dashboard_state.inputs_ok);
  const Target* selected_game = nullptr;
  if (const char* required_game = std::getenv("X360N_TEST_PREPARED_GAME")) {
    auto game = std::find_if(targets.begin(), targets.end(), [&](const auto& t) { return t.id == required_game; });
    REQUIRE(game != targets.end());
    const auto inspection = Inspect(paths, *game);
    CAPTURE(inspection.issues);
    REQUIRE(inspection.prepared);
    REQUIRE_FALSE(game->library.title_id.empty());
    selected_game = &*game;
  }
  for (const auto& id : dash->dependencies) {
    auto game = std::find_if(targets.begin(), targets.end(), [&](const auto& t) { return t.id == id; });
    REQUIRE(game != targets.end()); REQUIRE(Inspect(paths, *game).prepared);
  }
  const auto dashboard_receipt = DigestFile(PreparationReceipt(dash->exe));
  REQUIRE(dashboard_receipt);
  const auto game_receipt = selected_game ? DigestFile(PreparationReceipt(selected_game->exe)) : std::nullopt;
  if (selected_game) REQUIRE(game_receipt);
  // An explicit game scopes writes to that entry, preserving unrelated headers.
  const auto installed_targets = selected_game ? std::vector<Target>{*selected_game} : targets;
  auto session = *dash;
  if (const char* copy = std::getenv("X360N_TEST_LIBRARY_USER_ROOT")) {
    const auto directory = fs::canonical(PathFromUtf8(copy));
    REQUIRE(IsWithin(directory, paths.local() / "evidence"));
    REQUIRE(directory != fs::weakly_canonical(dash->user_root));
    session.user_root = directory;
  }
  PrepareLibrary(paths, session, installed_targets);
  // Registration and routing only: never spawn the dashboard or the game.
  WorkspaceLease lease(paths);
  CHECK(InspectLibrary(paths, session, installed_targets).empty());
  const auto dashboard_receipt_after = DigestFile(PreparationReceipt(dash->exe));
  REQUIRE(dashboard_receipt_after);
  CHECK(dashboard_receipt_after->sha256 == dashboard_receipt->sha256);
  if (selected_game) {
    const auto game_receipt_after = DigestFile(PreparationReceipt(selected_game->exe));
    REQUIRE(game_receipt_after);
    CHECK(game_receipt_after->sha256 == game_receipt->sha256);
    // Catalog metadata is sufficient for registration, as in the desktop's
    // game preparation path. Only the full check certifies dashboard execution.
    auto dashboard = LoadSessionProfile(paths, dash->manifest, require_prepared_dashboard);
    dashboard.user_root = session.user_root;
    REQUIRE(std::find(dashboard.launch_targets.begin(), dashboard.launch_targets.end(),
                      fs::canonical(selected_game->manifest)) != dashboard.launch_targets.end());
    const auto game = LoadSessionProfile(paths, selected_game->manifest);
    if (require_prepared_dashboard && game.automatic_avatar_17559 && dashboard.dashboard_version == "2.0.17559.0") {
      const auto args = SessionPlatformArguments(dashboard, game);
      const auto expected = AvatarServiceArguments(dashboard, game);
      REQUIRE(expected.size() == 2);
      for (const auto& arg : expected)
        CHECK(std::count(args.begin(), args.end(), arg) == 1);
    }
    REQUIRE_FALSE(game.library_relative_xex.empty());
    const auto installed = dashboard.user_root / game.library_relative_xex;
    REQUIRE(fs::is_regular_file(installed));
    LaunchRequest request; request.kind = LaunchRequest::Image;
    request.path = PathUtf8(installed);
    CHECK(MatchesLaunch(game, request, dashboard.user_root));
    // Historical verified junction installs are also the original XEX itself;
    // that direct source route remains valid independently of a library root.
    if (!fs::equivalent(game.xex, installed))
      CHECK_FALSE(MatchesLaunch(game, request, dashboard.user_root / "other-dashboard"));
    auto wrong_dashboard = request;
    wrong_dashboard.path = PathUtf8(dashboard.user_root / "other-dashboard" / game.library_relative_xex);
    CHECK_FALSE(MatchesLaunch(game, wrong_dashboard, dashboard.user_root));
    request.flags = 1;
    CHECK_FALSE(MatchesLaunch(game, request, dashboard.user_root));
    request.flags = 0; request.kind = LaunchRequest::WindowClose;
    CHECK_FALSE(MatchesLaunch(game, request, dashboard.user_root));
    const auto header = dashboard.user_root / "0000000000000000" /
        selected_game->library.title_id / "Headers" / selected_game->library.content_type /
        (selected_game->library.file_name + ".header");
    CHECK(fs::file_size(header) == 0x148);
    if (require_prepared_dashboard)
      SUCCEED("Verified receipts, installed content/header and dashboard routing; no title executed.");
    else
      SUCCEED("Verified game receipt, registration and catalog routing only; dashboard execution not certified.");
  }
}
}
TEST_CASE("local isolated prepared environment installs original library dependencies", "[.local-prepared]") {
  CheckLocalLibrary(true);
}
TEST_CASE("local prepared game registers into an imported dashboard without execution", "[.local-game-registration]") {
  CheckLocalLibrary(false);
}
