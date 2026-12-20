// Verify the dashboard and imported AOT avatar service bindings.
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <filesystem>
#include <stdexcept>
#include <string>

#include "../supervisor/scratch.h"
#include "digest_batch.h"
#include "session_profile.h"
#include "preparation.h"

namespace fs = std::filesystem;
using namespace x360n;

namespace {
fs::path Root() { return fs::path(X360N_SOURCE_ROOT); }
SessionProfile Dashboard() {
  // Read the original dashboard manifest and its relative assets. This test
  // never launches its library, so don't verify every unrelated game on disk.
  const ProjectPaths empty_library{UniqueTempPath("avatar_metadata")};
  return LoadSessionProfile(empty_library, Root() / "titles/dash_17559/dash_17559_manifest.toml", false);
}
}  // namespace

TEST_CASE("dashboard 17559 receives its own verified avatar service files", "[local][avatar]") {
  const auto dashboard = Dashboard();
  REQUIRE(dashboard.avatar_service == "2.0.17559.0");
  REQUIRE(dashboard.avatar_files);
  REQUIRE(dashboard.avatar_xam_sha256 == dashboard.avatar_files->xam.sha256);
  for (const auto* file : {&dashboard.avatar_files->xam, &dashboard.avatar_files->catalog})
    if (!fs::exists(file->path)) SKIP("not present: " + file->path.string());
  const auto args = SessionPlatformArguments(dashboard, dashboard);
  SessionProfile automatic;
  automatic.automatic_avatar_17559 = true;
  const auto automatic_args = SessionPlatformArguments(dashboard, automatic);
  const auto expected_files = AvatarServiceArguments(dashboard, dashboard);
  REQUIRE(expected_files.size() == 2);
  for (const auto& file : expected_files)
    CHECK(std::find(automatic_args.begin(), automatic_args.end(), file) != automatic_args.end());
  for (const auto& expected : AvatarServiceArguments(dashboard, dashboard))
    CHECK(std::find(args.begin(), args.end(), expected) != args.end());
  auto wrong = dashboard;
  wrong.dashboard_version = "2.0.13604.0";
  CHECK_THROWS(AvatarServiceArguments(wrong, dashboard));
}

TEST_CASE("Motocross Madness receives the 17559 dashboard avatar files", "[local][avatar]") {
  const auto dashboard = Dashboard();
  const std::string id = "g38345f9ba3c9a40024ac4bf69e5b31c8706fa75e241103e376deb94a6b34781";
  const auto manifest = Root() / ".local/aot" / id / (id + "_manifest.toml");
  if (!fs::is_regular_file(manifest)) SKIP("generic AOT fixture not prepared");
  const auto game = LoadSessionProfile(ProjectPaths{Root()}, manifest, false);
  REQUIRE(dashboard.avatar_files);
  REQUIRE(game.avatar_service.empty());
  CHECK_FALSE(game.automatic_avatar_17559);
  CHECK(AvatarServiceArguments(dashboard, game).empty());
  if (!fs::is_regular_file(game.exe)) SKIP("AOT executable missing");
  DigestBatch verification;
  if (const auto error = CheckPreparation(ProjectPaths{Root()}, game.name, manifest, game.exe)) {
    CHECK_THROWS_AS(LoadSessionProfile(ProjectPaths{Root()}, manifest, true), std::runtime_error);
    SKIP(*error);
  }
  const auto prepared = LoadSessionProfile(ProjectPaths{Root()}, manifest, true);
  REQUIRE(prepared.automatic_avatar_17559);
  for (const auto* file : {&dashboard.avatar_files->xam, &dashboard.avatar_files->catalog})
    if (!fs::exists(file->path)) SKIP("not present: " + file->path.string());
  const auto args = AvatarServiceArguments(dashboard, prepared);
  REQUIRE(args.size() == 2);
  CHECK(args[0] == "--x360n_avatar_xam_17559=" + PathUtf8(dashboard.avatar_files->xam.path));
  CHECK(args[1] == "--x360n_avatar_catalog_17559=" + PathUtf8(dashboard.avatar_files->catalog.path));
}

TEST_CASE("an imported game never receives a different dashboard's XAM", "[local][avatar]") {
  SessionProfile game;
  game.automatic_avatar_17559 = true;
  auto dashboard = Dashboard();
  dashboard.dashboard_version = "2.0.6717.0";
  CHECK(AvatarServiceArguments(dashboard, game).empty());
  dashboard.avatar_files.reset();
  CHECK(AvatarServiceArguments(dashboard, game).empty());
  CHECK(AvatarServiceArguments(game, game).empty());
  dashboard.dashboard_version = "2.0.17559.0";
  CHECK_THROWS_AS(AvatarServiceArguments(dashboard, game), std::runtime_error);
}
