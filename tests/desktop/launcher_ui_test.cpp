// Exercise the shared launcher controller and the one frontend headless: no
// window, Computer Use, screenshots, input injection, title executables or
// renderer validation. Frames are laid out by the real pages and, on request,
// rasterized by the launcher's own CPU renderer into PNG files.
#include <catch2/catch_test_macros.hpp>
#include <catch2/catch_message.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <cstdlib>
#include <cmath>
#include <fstream>
#include <cstring>
#include <iostream>
#include <SDL3/SDL.h>
#include <thread>
#include "app_controller.h"
#include "frontend.h"
#include "soft_raster.h"
#include "app_text.h"
#include "console_options.h"
#include "digest_batch.h"
#include "preparation.h"
#include "host_platform.h"
#include "../supervisor/preparation_fixture.h"
#include "../supervisor/scratch.h"
#include "catalog_paths.h"
#include "workspace_lease.h"
#include "../../titles/dash_17559/src/original_assets.h"
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#endif
namespace fs = std::filesystem;
using namespace x360n;
using namespace x360n::desktop;
namespace {
using Clock = std::chrono::steady_clock;
int64_t Now() { return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now().time_since_epoch()).count(); }
struct Frontend {
  fs::path root = UniqueTempPath("launcher-ui") / std::to_string(Now());
  ProjectPaths paths{root};
  App app;
  Frontend() {
    fs::create_directories(root);
    app.root = root; app.self = root / ("launcher" + ExecutableSuffix());
    app.environment.description = "synthetic environment";
    app.environment.graphics = app.environment.writable = app.environment.architecture = true;
    app.supervisor_available = true;
    fs::copy_file(X360N_LAUNCHER_CHILD, root / ("x360n" + ExecutableSuffix()));
  }
  ~Frontend() {
    app.cancel = true;
    if (app.worker.joinable()) app.worker.join();
    Pump(app);
    std::error_code ec; fs::remove_all(root, ec);
  }
  bool Until(const std::function<bool()>& done, int milliseconds = 15000) {
    const auto end = Now() + milliseconds;
    do { Pump(app); if (done()) return true; std::this_thread::sleep_for(std::chrono::milliseconds(5)); } while (Now() < end);
    return false;
  }
  Target TargetFixture() {
    const auto dir = root / "titles/dashboard";
    const auto game = paths.inputs() / "dashboard";
    const auto exe = NativeTitleExecutable(paths, "dashboard");  // build/titles/... (.exe) on Windows x64, build/<host>/titles/... elsewhere
    fs::create_directories(dir); fs::create_directories(game); fs::create_directories(exe.parent_path());
    std::ofstream(game / "dash.xex") << "synthetic input";
    // A real native image of this host (the fixture child), never executed by these tests.
    fs::copy_file(X360N_LAUNCHER_CHILD, exe, fs::copy_options::overwrite_existing);
    const auto hash = DigestFile(game / "dash.xex")->sha256;
    const auto manifest = dir / "dashboard_manifest.toml";
    std::ofstream(manifest) << "[project]\nname='dashboard'\ngame_root='../../.local/inputs/dashboard'\n"
      << "[entrypoint]\nfile_path='../../.local/inputs/dashboard/dash.xex'\n";
    std::ofstream(dir / "preparation.toml") << "label='fixture'\nlimitations='synthetic'\nkind='dashboard'\nsession=true\n"
      << "[[files]]\npath='dash.xex'\nsource_name='dash.xex'\nsha256='" << hash << "'\n";
    WriteTestReceipt(paths, "dashboard", manifest, exe, {game / "dash.xex"});
    return ReadCatalog(paths).front();
  }
  void Seed(const Target& target, bool unrelated = false) {
    app.targets = {target}; app.checked.resize(1); app.checked[0].state = Inspect(paths, target);
    app.catalog_loaded = true;
    if (unrelated) {
      Target slow; slow.id = "unrelated"; slow.aot = false;
      for (unsigned i = 0; i != 6000; ++i) slow.inputs.push_back({paths.inputs() / ("missing-" + std::to_string(i)), "missing", std::string(64, 'a')});
      app.targets.push_back(slow); app.checked.resize(2);
    }
    app.selected = 0; InspectSelected(app);
  }
};
}  // namespace
TEST_CASE("launcher fullscreen and crash capture controls do not start a session", "[launcher-options]") {
  Frontend f;
  CHECK_FALSE(f.app.renderer_settings.fullscreen);
  CHECK_FALSE(f.app.capture_crash);
  Command(f.app, kFullscreen);
  CHECK(f.app.renderer_settings.fullscreen);
  CHECK(LoadRendererSettings(f.paths).fullscreen);
  Command(f.app, kCaptureCrash);
  CHECK(f.app.capture_crash);
  CHECK_FALSE(f.app.busy);
  CHECK_FALSE(fs::exists(f.root / "child-started.txt"));
  Command(f.app, kFullscreen);
  CHECK_FALSE(LoadRendererSettings(f.paths).fullscreen);
}
TEST_CASE("launcher offers only the graphics APIs of this system and never swaps a choice silently", "[launcher-ui]") {
  Frontend f;
  const auto initial = f.app.renderer_settings;
  for (bool en : {false, true}) {
    english = en;
    CHECK(Label(f.app, kRenderer) == (en ? "Xenos · Fidelity" : "Xenos · Fidelidade"));
    CHECK(Label(f.app, kRendererNative) == (en ? "Native · Enhanced" : "Native · Aprimorado"));
    CHECK(OptionCaption(f.app, kRenderer).find("Xbox 360") != std::string::npos);
  }
  english = false;
#ifdef _WIN32
  CHECK(initial.api == GraphicsApi::D3D12);
  CHECK(Enabled(f.app, kApiD3D12));
  CHECK_FALSE(Enabled(f.app, kApiVulkan));  // Vulkan stays behind the development access on Windows
  Command(f.app, kNativeDevelopment);
  CHECK(Enabled(f.app, kApiVulkan));
  CHECK(Enabled(f.app, kRendererNative));
  Command(f.app, kApiVulkan);
  CHECK(LoadRendererSettings(f.paths).api == GraphicsApi::Vulkan);
  Command(f.app, kRendererNative);
  CHECK(Enabled(f.app, kApiVulkan));  // Native/Vulkan is selectable
  CHECK(LoadRendererSettings(f.paths).renderer == Renderer::Native);
  CHECK(LoadRendererSettings(f.paths).api == GraphicsApi::Vulkan);
#else
  CHECK(initial.api == GraphicsApi::Vulkan);
  CHECK_FALSE(Enabled(f.app, kApiD3D12));
  CHECK(Enabled(f.app, kApiVulkan));
  Command(f.app, kApiD3D12);  // unavailable here: refused, nothing saved
  CHECK(f.app.renderer_settings.api == GraphicsApi::Vulkan);
  Command(f.app, kNativeDevelopment);
  CHECK_FALSE(Enabled(f.app, kRendererNative));  // Native requires Direct3D 12
#endif
  // Leaving development access returns to this host's default renderer and API.
  Command(f.app, kNativeDevelopment);
  CHECK(f.app.renderer_settings.renderer == Renderer::Xenos);
  CHECK(f.app.renderer_settings.api == initial.api);
  CHECK(LoadRendererSettings(f.paths).api == initial.api);
}
TEST_CASE("preparation stages come from the shared supervisor pipeline in order", "[launcher-ui]") {
  const auto names = PreparationStageNames();
  REQUIRE(names.size() == 7);
  CHECK(PreparationStage("dash_17559 sdk-build") == 1);
  CHECK(PreparationStage("dash_17559 reused-shared-sdk") == 1);
  CHECK(PreparationStage("dash_17559 sdk-configure") == 1);
  CHECK(PreparationStage("dash_17559 1-configure") == 2);
  CHECK(PreparationStage("dash_17559 3-reconfigure") == 2);
  CHECK(PreparationStage("dash_17559 2-tool") == 2);
  CHECK(PreparationStage("dash_17559 2-codegen") == 3);
  CHECK(PreparationStage("dash_17559 reused-codegen") == 3);
  CHECK(PreparationStage("dash_17559 4-build") == 4);
  CHECK(PreparationStage("dash_17559 prepared") == 5);
  CHECK(PreparationStage("dash_17559 reused-preparation") == 5);
  CHECK(PreparationStage("dash_17559 something-new") == -1);  // unknown never advances progress
  const auto command = PreparationCommand("C:/x360 env", "C:/x360 env/x360n" + ExecutableSuffix(), {"--root", "C:/x360 env", "prepare", "dash_17559", "--keep-incomplete"});
#ifdef _WIN32
  REQUIRE(command.args.size() == 10);
  CHECK(command.args[2] == "call");
  CHECK(command.args[3].find("devshell.cmd") != std::string::npos);
  CHECK(command.args[7] == "prepare");
  CHECK_THROWS(PreparationCommand("C:/100%", "C:/100%/x360n.exe", {"--root", "C:/100%"}));
#else
  CHECK(command.exe == fs::path("C:/x360 env/x360n"));
  CHECK(command.args.size() == 5);
#endif
}
TEST_CASE("reopening a prepared launcher restores ready without hashing content", "[launcher-ready]") {
  Frontend f; const auto target = f.TargetFixture();
  for (int reopen = 0; reopen != 2; ++reopen) {
    f.app.targets = {target};
    f.app.checked = CheckContents(f.root, f.app.targets, InspectionMode::Preview);
    f.app.selected = 0;
    DigestBatch batch;
    StartHints(f.app);
    REQUIRE(f.Until([&] { return f.app.checked[0].state.receipt_current; }));
    CHECK(StatusOf(f.app, 0) == Row::Ready);
    InspectSelected(f.app);
    CHECK(f.app.next_action == kLaunch);
    CHECK(f.app.chip_tone == Tone::Ok);
    CHECK(batch.files == 0);
    CHECK_FALSE(fs::exists(f.root / "child-started.txt"));
  }
  f.app.checked[0].library = {"registration incomplete"};
  CHECK(StatusOf(f.app, 0) == Row::Imported);
  f.app.checked[0].library.clear();
  ApplyReceiptHint(f.app.checked[0].state, ReceiptHint::Stale);
  CHECK(StatusOf(f.app, 0) == Row::Imported);
  fs::remove(target.exe);
  f.app.checked = CheckContents(f.root, f.app.targets, InspectionMode::Preview);
  CHECK(StatusOf(f.app, 0) != Row::Ready);
}
TEST_CASE("launcher catalog loading leaves the frontend thread responsive", "[launcher-ui]") {
  Frontend f; f.TargetFixture();
  // Resolving a large inventory used to run synchronously inside Load().
  const auto inventory = f.root / "titles/dashboard/inventory.tsv";
  std::ofstream list(inventory);
  for (int i = 0; i != 5000; ++i) list << std::string(64, 'a') << '\t' << i << ".bin\n";
  list.close();
  // inventory belongs at table root, before [[files]].
  auto setup = f.root / "titles/dashboard/preparation.toml";
  std::ifstream in(setup); std::string text{std::istreambuf_iterator<char>(in), {}}; in.close();
  text.insert(0, "inventory='inventory.tsv'\n"); std::ofstream(setup) << text;
  const auto start = Now(); Load(f.app, f.root); const auto dispatch = Now() - start;
  std::cout << "catalog UI dispatch ms=" << dispatch << '\n';
  CHECK(dispatch < 200);
  REQUIRE(f.app.busy);
  const auto heartbeat = Now(); Command(f.app, kDetails);
  CHECK(Now() - heartbeat < 200);
  f.app.cancel = true;
  REQUIRE(f.Until([&] { return !f.app.busy; }));
  CHECK_FALSE(f.app.session);
}
TEST_CASE("launcher lists and removes every game through its import record", "[library-membership]") {
  const auto root = UniqueTempPath("launcher-membership");
  fs::create_directories(root);
  Target game; game.id = "recipe"; game.game_root = root;
  game.exe = root / "compiled.exe";
  std::ofstream(root / "default.xex") << "original";
  std::ofstream(game.exe) << "compiled fixture, never executed";
  game.inputs = {{root / "default.xex", "default.xex", DigestFile(root / "default.xex")->sha256, {}}};
  App app; app.targets = {game}; app.selected = 0;
  app.checked = CheckContents(root, app.targets, InspectionMode::Preview);
  CHECK_FALSE(app.checked[0].added); CHECK_FALSE(Removable(app));
  app.targets[0].catalogued = true; app.targets[0].catalog_id = "import-record";
  for (const bool generic : {false, true}) {
    app.targets[0].generic_aot = generic;
    app.checked = CheckContents(root, app.targets, InspectionMode::Preview);
    CHECK(app.checked[0].added); CHECK(Removable(app));
  }
  app.targets[0].catalogued = false;
  app.checked = CheckContents(root, app.targets, InspectionMode::Preview);
  CHECK_FALSE(app.checked[0].added); CHECK_FALSE(Removable(app));
  fs::remove_all(root);
}
TEST_CASE("launcher completes consecutive sessions without scanning unrelated content", "[launcher-ui]") {
  Frontend f; const auto target = f.TargetFixture(); f.Seed(target, true);
  f.app.checked[0].state = Inspect(f.paths, target, InspectionMode::Preview);
  InspectSelected(f.app);
  const std::string modes[]{"ok", "fail", "ok"};
  for (unsigned step = 0; step != 3; ++step) {
    const auto& mode = modes[step];
    std::ofstream(f.root / "child-mode.txt") << mode;
    fs::remove(f.root / "child-ended.txt");
    const auto launch_start = Now();
    if (step == 2) Command(f.app, kRetry);
    else if (step == 0) Command(f.app, kPrimary);
    else Start(f.app, kLaunch);
    REQUIRE(f.app.busy);
    Command(f.app, kDetails);
    Command(f.app, mode == "fail" ? kGames : kHome);
    CHECK(f.app.busy);
    CHECK_FALSE(Enabled(f.app, kPrimary));
    REQUIRE(f.Until([&] { return !f.app.busy; }));
    INFO(f.app.details);
    int64_t ended = 0; std::ifstream(f.root / "child-ended.txt") >> ended;
    REQUIRE(ended != 0);
    const auto latency = Now() - ended;
    int64_t started = 0; std::ifstream(f.root / "child-started.txt") >> started;
    REQUIRE(started != 0);
    std::cout << "session " << mode << " launch-to-child-start ms=" << started - launch_start << '\n';
    CHECK(started - launch_start < 1000);
    std::cout << "session " << mode << " exit-to-idle ms=" << latency << '\n';
    CHECK(latency < 500);
    CHECK_FALSE(f.app.session);
    CHECK(f.app.failed.load() == (mode == "fail"));
    CHECK(Enabled(f.app, kFolder));
    CHECK(Enabled(f.app, kPrimary));  // Runtime failure needs no rebuild.
  }
}
TEST_CASE("launcher refreshes game failures on session exit without replacing the library snapshot", "[launcher-ui][runtime-status]") {
  Frontend f;
  const auto dashboard = f.TargetFixture();
  f.Seed(dashboard);
  auto& a = f.app;
  const auto markers = f.paths.local() / "preparation";
  fs::create_directories(markers);
  std::ofstream(markers / "other.runtime-error") << "Previous failure";
  std::ofstream(markers / "broken.incomplete") << "Preparation still pending";
  for (const auto* id : {"first", "other", "broken"}) {
    auto game = dashboard;
    game.kind = "game"; game.session = false; game.catalogued = game.generic_aot = true;
    game.id = game.catalog_id = id;
    a.targets.push_back(game);
    auto& item = a.checked.emplace_back();
    item.added = true;
    item.state = Inspect(f.paths, game, InspectionMode::Preview);
    if (item.state.launch_candidate) ApplyReceiptHint(item.state, ReceiptHint::Current);
  }
  REQUIRE(StatusOf(a, 1) == Row::Ready);
  REQUIRE(StatusOf(a, 2) == Row::Error);
  REQUIRE(StatusOf(a, 3) == Row::Error);
  // Stand in for the supervisor's marker writes. The session's selected
  // target is the dashboard, not the game that failed and later recovered.
  std::ofstream(markers / "first.runtime-error") << "Report: failed-run/report.json";
  std::ofstream(f.root / "child-mode.txt") << "fail";
  Start(a, kLaunch);
  REQUIRE(f.Until([&] { return !a.busy; }));
  REQUIRE(a.failed.load());
  REQUIRE(StatusOf(a, 1) == Row::Error);
  Command(a, kGames);
  REQUIRE(a.selected == 1);
  CHECK(a.details.find("failed-run/report.json") != std::string::npos);
  REQUIRE(a.next_action == kStartConsole);
  fs::remove(markers / "first.runtime-error");
  std::ofstream(f.root / "child-mode.txt") << "ok";
  Command(a, kPrimary);
  REQUIRE(a.busy);
  Command(a, kGames);
  Command(a, kFilter3);
  REQUIRE(a.selected == 1);
  REQUIRE(f.Until([&] { return !a.busy; }));
  REQUIRE_FALSE(a.failed.load());
  CHECK((a.rows == std::vector<size_t>{2, 3}));
  CHECK(a.selected == 2);
  Command(a, kFilter0);
  Command(a, kGames);
  REQUIRE(a.selected == 1);
  CHECK(StatusOf(a, 1) == Row::Ready);
  CHECK(a.current.receipt_current);
  CHECK_FALSE(a.current.interrupted);
  CHECK(a.details.find("failed-run/report.json") == std::string::npos);
  CHECK(StatusOf(a, 2) == Row::Error);
  CHECK(StatusOf(a, 3) == Row::Error);
  CHECK_FALSE(a.checked[3].state.launch_candidate);
}
TEST_CASE("launcher cancels verification before creating a session process", "[launcher-ui]") {
  Frontend f; f.Seed(f.TargetFixture());
  Start(f.app, kLaunch); f.app.cancel = true;
  REQUIRE(f.Until([&] { return !f.app.busy; }));
  CHECK_FALSE(fs::exists(f.root / "child-started.txt"));
  CHECK_FALSE(f.app.session);
}
TEST_CASE("launcher lists a complete inventory without authenticating or executing it", "[launcher-ui]") {
  Frontend f; const auto target = f.TargetFixture();
  const auto setup = f.root / "titles/dashboard/preparation.toml";
  std::ifstream in(setup); std::string text{std::istreambuf_iterator<char>(in), {}}; in.close();
  std::ofstream(setup) << "inventory='inventory.tsv'\n" << text;
  std::ofstream list(f.root / "titles/dashboard/inventory.tsv");
  for (int i = 0; i != 5000; ++i) list << std::string(64, 'a') << '\t' << i << ".bin\n";
  list.close();
  {
    DigestBatch batch;
    const auto catalog = ReadCatalog(f.paths);
    REQUIRE(catalog.front().inputs.size() == 5001);
    const auto checked = CheckContents(f.root, catalog, InspectionMode::Preview);
    REQUIRE(checked.size() == 1);
    CHECK(checked[0].state.verification_pending);
    CHECK(checked[0].state.launch_candidate);
    CHECK_FALSE(checked[0].state.inputs_ok);
    CHECK_FALSE(checked[0].state.prepared);
    CHECK(batch.files == 0); CHECK(batch.bytes == 0);
  }
  const auto started = Now(); Load(f.app, f.root);
  REQUIRE(f.Until([&] { return !f.app.busy; }));
  std::cout << "complete initial listing ms=" << Now() - started << '\n';
  CHECK(Now() - started < 3000);
  REQUIRE(f.app.catalog_loaded);
  CHECK(f.app.next_action == kLaunch);
  CHECK_FALSE(f.app.current.prepared);
  Command(f.app, kGames);
  Command(f.app, kHome);
  CHECK_FALSE(f.app.busy);
  CHECK_FALSE(fs::exists(f.root / "child-started.txt"));
}
TEST_CASE("preview launch must reject changed content with preserved timestamps", "[launcher-ui]") {
  Frontend f; const auto target = f.TargetFixture(); f.Seed(target);
  f.app.checked[0].state = Inspect(f.paths, target, InspectionMode::Preview);
  const auto file = target.inputs.front().destination;
  const auto timestamp = fs::last_write_time(file);
  std::ofstream(file) << "corrupted input"; fs::last_write_time(file, timestamp);
  Command(f.app, kLaunch);
  REQUIRE(f.app.busy);
  REQUIRE(f.Until([&] { return !f.app.busy; }));
  CHECK(f.app.failed);
  CHECK_FALSE(f.app.checked[0].state.verification_pending);
  CHECK_FALSE(f.app.checked[0].state.inputs_ok);
  CHECK_FALSE(f.app.checked[0].state.prepared);
  REQUIRE_FALSE(f.app.checked[0].state.issues.empty());
  CHECK(f.app.checked[0].state.issues.back().Describe().find("dash.xex") != std::string::npos);
  CHECK_FALSE(fs::exists(f.root / "child-started.txt"));
}
TEST_CASE("a launch refused for a changed preparation offers to prepare again", "[launcher-ui]") {
  Frontend f; const auto target = f.TargetFixture();
  f.app.home = false;  // the Dashboard page, where the version is started
  f.Seed(target);
  f.app.checked[0].state = Inspect(f.paths, target, InspectionMode::Preview);
  InspectSelected(f.app);
  REQUIRE(f.app.next_action == kLaunch);
  // The preparation recipe changed after the receipt; the original files did not.
  std::ofstream(target.manifest, std::ios::app) << "# changed after preparation\n";
  Command(f.app, kLaunch);
  REQUIRE(f.Until([&] { return !f.app.busy; }));
  INFO(f.app.details);
  CHECK(f.app.failed);
  CHECK(f.app.result == 3);
  CHECK(f.app.checked[0].state.inputs_ok);
  CHECK_FALSE(f.app.checked[0].state.prepared);
  CHECK(f.app.next_action == kPrepare);  // not "add content": the files are intact
  CHECK_FALSE(fs::exists(f.root / "child-started.txt"));
}
TEST_CASE("selected verification authenticates only its preparation without launching tools", "[launcher-ui]") {
  Frontend f; auto target = f.TargetFixture(); target.session = false;
  f.Seed(target, true);
  f.app.checked[0].state = Inspect(f.paths, target, InspectionMode::Preview);
  Start(f.app, kVerifyTarget);
  REQUIRE(f.Until([&] { return !f.app.busy; }));
  CHECK_FALSE(f.app.failed);
  CHECK(f.app.checked[0].state.prepared);
  CHECK_FALSE(f.app.checked[0].state.verification_pending);
  CHECK(f.app.checked[1].state.issues.empty());
  CHECK_FALSE(fs::exists(f.root / "child-started.txt"));
  CHECK_FALSE(fs::exists(f.app.logs / "tools.log"));
}
TEST_CASE("empty catalogs finish loading once and navigation does not restart workers", "[launcher-ui]") {
  Frontend f; Load(f.app, f.root);
  REQUIRE(f.Until([&] { return !f.app.busy; }));
  CHECK(f.app.catalog_loaded); CHECK(f.app.targets.empty());
  Command(f.app, kGames);
  CHECK_FALSE(f.app.busy);
}
#ifdef _WIN32
TEST_CASE("Windows preparation requests downloads only at a missing dependency", "[launcher-ui][download-consent]") {
  Frontend f;
  auto& app = f.app;
  const auto target = f.TargetFixture();
  app.home = false;
  app.environment.toolchain = true;
  SECTION("verified preparation completes without opening a prompt") {
    f.Seed(target);
    Command(app, kPrepare);
    CHECK_FALSE(app.prompt);
    REQUIRE(f.Until([&] { return app.prompt || !app.busy; }));
    REQUIRE_FALSE(app.prompt);
    CHECK(app.result == 1);
    return;
  }
  fs::remove(PreparationReceipt(target.exe));
  f.Seed(target);
  const auto scripts = f.root / "scripts";
  fs::create_directories(scripts);
  // The child processes exercise the actual invocation, exit status and retry
  // paths without installing anything or connecting to a server.
  std::ofstream(scripts / "prepare-tools.ps1") <<
    "param([switch]$UpdateDependencies, [switch]$AllowDownloads)\n"
    "if ($AllowDownloads) { Add-Content approved.txt 'tools'; exit 0 }\n"
    "if (Test-Path missing.txt) { exit 42 }\n"
    "if (Test-Path error.txt) { exit 1 }\n"
    "exit 0\n";
  std::ofstream(scripts / "devshell.cmd", std::ios::binary) <<
    "@echo off\r\n"
    "if \"%~7\"==\"--no-downloads\" (\r\n"
    "  if exist fidelityfx.txt exit /b 42\r\n"
    "  echo local>local.txt\r\n"
    ") else (\r\n"
    "  echo native>>approved.txt\r\n"
    ")\r\n"
    "exit /b 1\r\n"; // Stop before a real build.
  auto start = [&] {
    Command(app, kPrepare);
    CHECK_FALSE(app.prompt);
    REQUIRE(app.busy);
    REQUIRE(f.Until([&] { return app.prompt || !app.busy; }));
  };
  SECTION("cached tools and native dependencies do not ask, even when the build fails") {
    start();
    REQUIRE_FALSE(app.prompt);
    CHECK(fs::exists(f.root / "local.txt"));
    CHECK_FALSE(fs::exists(f.root / "approved.txt"));
    CHECK(app.failed);
  }
  SECTION("a tool error is not a consent request") {
    std::ofstream(f.root / "error.txt") << "1";
    start();
    CHECK_FALSE(app.prompt);
    CHECK(app.failed);
  }
  SECTION("cancel and escape leave downloads disabled") {
    const int choice = GENERATE(1, -1);
    std::ofstream(f.root / "missing.txt") << "1";
    start();
    REQUIRE(app.prompt);
    CHECK_FALSE(RequestClose(app));
    Answer(app, choice);
    REQUIRE(f.Until([&] { return !app.busy; }));
    CHECK(app.result == 2);
    CHECK(app.current.inputs_ok);
    CHECK(app.next_action == kPrepare);
    CHECK_FALSE(fs::exists(f.root / "approved.txt"));
  }
  SECTION("approval covers just one preparation including its native step") {
    const bool tools = GENERATE(true, false);
    std::ofstream(f.root / (tools ? "missing.txt" : "fidelityfx.txt")) << "1";
    start();
    REQUIRE(app.prompt);
    CHECK((app.prompt->text.find("FidelityFX") == std::string::npos) == tools);
    Answer(app, 0);
    REQUIRE(f.Until([&] { return app.prompt || !app.busy; }));
    REQUIRE_FALSE(app.prompt);
    REQUIRE(fs::exists(f.root / "approved.txt"));
    std::ifstream approved(f.root / "approved.txt");
    std::string step;
    if (tools) { approved >> step; CHECK(step == "tools"); }
    approved >> step; CHECK(step == "native");
    start();
    REQUIRE(app.prompt);
    Answer(app, 1);
    REQUIRE(f.Until([&] { return !app.busy; }));
  }
}
#endif
TEST_CASE("questions wait for an answer and a declined removal changes nothing", "[launcher-ui]") {
  Frontend f; auto target = f.TargetFixture();
  target.kind = "game"; target.catalogued = true; target.catalog_id = "import-record";
  f.Seed(target);
  f.app.games = true; f.app.home = false;
  REQUIRE(Removable(f.app));
  Command(f.app, kRemove);
  REQUIRE(f.app.prompt);
  CHECK_FALSE(f.app.busy);
  CHECK(f.app.prompt->warning);
  Answer(f.app, 0);  // the default answer keeps the game
  CHECK_FALSE(f.app.prompt);
  CHECK_FALSE(f.app.busy);
  CHECK(fs::exists(target.exe));
  // Pickers are requested from the frontend; a cancelled pick does nothing.
  Command(f.app, kImportFolder);
  REQUIRE(f.app.pick);
  CHECK(f.app.pick->folder);
  Picked(f.app, f.app.pick->command, {});
  CHECK_FALSE(f.app.pick);
  CHECK_FALSE(f.app.busy);
}
#ifdef _WIN32
TEST_CASE("catalog path reuse pins directory identities for only one catalog read", "[launcher-ui]") {
  Frontend f;
  const auto parent = f.root / "content";
  const auto dir = parent / "nested";
  fs::create_directories(dir);
  std::ofstream(dir / "asset") << "asset";
  {
    CatalogPaths paths(parent);
    REQUIRE(paths.Resolve(dir / "asset"));
    CHECK(paths.Resolve(dir / "missing"));
    CHECK_FALSE(paths.Resolve(dir / "missing-parent/asset"));
    CHECK_FALSE(paths.Resolve(f.root / "outside"));
    CHECK_FALSE(MoveFileExW(dir.c_str(), (parent / "moved").c_str(), 0));
    CHECK_FALSE(MoveFileExW(parent.c_str(), (f.root / "moved").c_str(), 0));
    CHECK(paths.Resolve(dir / "asset"));
  }
  REQUIRE(MoveFileExW(dir.c_str(), (parent / "moved").c_str(), 0));
  CatalogPaths fresh(parent);
  CHECK_FALSE(fresh.Resolve(dir / "asset"));
  CHECK(fresh.Resolve(parent / "moved/asset"));
}
#endif
TEST_CASE("launcher reports native closure before supervisor diagnostic cleanup completes", "[launcher-ui]") {
  Frontend f; f.Seed(f.TargetFixture());
  std::ofstream(f.root / "child-mode.txt") << "cleanup";
  Start(f.app, kLaunch);

  const bool closed_seen = f.Until([&] { return fs::exists(f.root / "child-closed.txt") && f.app.finishing_session; });
  INFO(f.app.details);
  REQUIRE(closed_seen);
  int64_t closed = 0; std::ifstream(f.root / "child-closed.txt") >> closed;
  CHECK(Now() - closed < 200);
  CHECK_FALSE(f.app.session);
  CHECK(f.app.busy);  // Do not overlap two supervisors still holding the lease.
  CHECK_FALSE(Enabled(f.app, kPrimary));
  CHECK_FALSE(Enabled(f.app, kCancel));
  REQUIRE(f.Until([&] { return !f.app.busy; }));
  CHECK_FALSE(f.app.finishing_session);
  CHECK_FALSE(f.app.failed);
}
TEST_CASE("version label names the build channel and never calls a development build stable", "[launcher-ui]") {
  struct Case { const char* version; const char* pt; const char* en; };
  const Case cases[] = {
    {"1.0.0-dev", "v1.0.0-dev · Desenvolvimento", "v1.0.0-dev · Development"},
    {"1.0.0-rc.1", "v1.0.0-rc.1 · Release Candidate", "v1.0.0-rc.1 · Release Candidate"},
    {"1.0.0", "v1.0.0 · Estável", "v1.0.0 · Stable"},
    {"0.69.27-preview.25", "v0.69.27-preview.25 · Prévia", "v0.69.27-preview.25 · Preview"},
    {"1.0.0-rc.1-dev", "v1.0.0-rc.1-dev · Desenvolvimento", "v1.0.0-rc.1-dev · Development"},
    {"2.1.0-nightly.3", "v2.1.0-nightly.3 · Pré-lançamento", "v2.1.0-nightly.3 · Pre-release"},
    {"1.0.0-device", "v1.0.0-device · Pré-lançamento", "v1.0.0-device · Pre-release"}};
  for (const auto& c : cases) {
    INFO(c.version);
    english = false; CHECK(VersionLabel(c.version) == c.pt);
    english = true; CHECK(VersionLabel(c.version) == c.en);
  }
  english = false;
  // The running build is labelled from the version CMake configured, never a fixed prefix.
  CHECK(VersionLabel(X360N_VERSION).rfind(std::string("v") + X360N_VERSION + " · ", 0) == 0);
}

namespace {
// One headless ImGui context with the launcher's fonts and style.
struct Headless {
  ImGuiContext* context = ImGui::CreateContext();
  Headless() {
    auto& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures | ImGuiBackendFlags_RendererHasVtxOffset;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    ui::LoadFonts(io);
  }
  ~Headless() { ImGui::DestroyContext(context); }
  void Frame(ui::Ui& view, float w, float h) {
    auto& io = ImGui::GetIO();
    io.DisplaySize = ImVec2(w, h); io.DeltaTime = 1.0f / 60;
    ImGui::NewFrame();
    ui::DrawFrame(view);
    ImGui::Render();
    if (auto* textures = ImGui::GetDrawData()->Textures) for (auto* t : *textures) ui::UpdateSoftTexture(t);
  }
  void Capture(const fs::path& file) {
    auto* data = ImGui::GetDrawData();
    ui::Canvas canvas; canvas.Resize(int(data->DisplaySize.x), int(data->DisplaySize.y));
    std::fill(canvas.pixels.begin(), canvas.pixels.end(), IM_COL32(13, 15, 18, 255));
    ui::Rasterize(canvas, data);
    CHECK(ui::WritePng(file, canvas));
  }
};
bool Inside(const ImRect& outer, const ImRect& inner) {
  constexpr float e = 0.51f;
  return inner.Min.x >= outer.Min.x - e && inner.Min.y >= outer.Min.y - e && inner.Max.x <= outer.Max.x + e && inner.Max.y <= outer.Max.y + e;
}
bool Overlap(const ImRect& a, const ImRect& b) {
  constexpr float e = 0.51f;
  return a.Min.x < b.Max.x - e && b.Min.x < a.Max.x - e && a.Min.y < b.Max.y - e && b.Min.y < a.Max.y - e;
}
std::string Describe(const ui::Placed& p) {
  return p.kind + "#" + std::to_string(p.id) + " '" + p.text.substr(0, 60) + "' [" + std::to_string(int(p.rect.Min.x)) + "," + std::to_string(int(p.rect.Min.y)) +
         "," + std::to_string(int(p.rect.Max.x)) + "," + std::to_string(int(p.rect.Max.y)) + "]";
}
}  // namespace
TEST_CASE("visible launcher buttons have independent hover identities", "[launcher-usability]") {
  Frontend f; f.Seed(f.TargetFixture());
  Headless headless; ui::Ui view(f.app); view.record = true;
  ui::ApplyStyle(1);
  auto& io = ImGui::GetIO();
  REQUIRE(io.ConfigDebugHighlightIdConflicts);
  f.app.storage_usage.ready = true;
  for (int page : {kHome, kGames, kImportPage, kDashboards, kSettings, kDetails, kStoragePage}) {
    Command(f.app, kHome); Command(f.app, page);
    for (int frame = 0; frame != 3; ++frame) headless.Frame(view, 1220, 800);
    const auto controls = view.placed;
    std::vector<ImGuiID> hovered;
    for (const auto& control : controls) {
      if (control.kind != "button" || !Inside(view.window, control.rect)) continue;
      if (control.id && !Enabled(f.app, control.id)) continue;
      INFO("page=" << page << " " << Describe(control));
      const auto center = control.rect.GetCenter();
      io.AddMousePosEvent(center.x, center.y);
      for (int frame = 0; frame != 3; ++frame) headless.Frame(view, 1220, 800);
      CHECK(GImGui->HoveredIdPreviousFrameItemCount <= 1);
      const auto id = GImGui->HoveredId;
      if (id) {
        CHECK(std::ranges::find(hovered, id) == hovered.end());
        hovered.push_back(id);
      }
    }
  }
}
TEST_CASE("home opens the chosen library entry through stale filters without starting it", "[launcher-usability]") {
  Frontend f; f.Seed(f.TargetFixture());
  Headless headless;
  ui::Ui view(f.app); view.record = true;
  ui::ApplyStyle(1);
  auto& a = f.app;
  ApplyPreview(a, 6);
  REQUIRE(a.rows.size() == 9);
  const size_t game = a.rows.back();
  a.targets[game].library.display_name = "Exemplo de busca";
  SetQuery(a, "EXEMPLO");
  REQUIRE(a.rows == std::vector<size_t>{game});
  Command(a, kFilter1);
  REQUIRE(a.rows.empty());
  view.search = "EXEMPLO";
  auto frame = [&] { headless.Frame(view, 1600, 900); };
  auto click = [&](ImVec2 center) {
    auto& io = ImGui::GetIO();
    io.AddMousePosEvent(center.x, center.y);
    frame();
    for (bool down : {true, false}) {
      io.AddMouseButtonEvent(0, down);
      frame();
      ui::RunDeferred(view);
    }
  };
  frame();
  auto reset = std::ranges::find(view.placed, kResetFilters, &ui::Placed::id);
  REQUIRE(reset != view.placed.end());
  click(reset->rect.GetCenter());
  REQUIRE(view.search.empty());
  REQUIRE(a.rows.size() == 9);
  Command(a, kFilter1);
  view.search = "missing";
  SetQuery(a, view.search);
  Command(a, kHome);
  frame();
  auto tile = std::ranges::find(view.placed, DisplayName(a.targets[game]), &ui::Placed::text);
  REQUIRE(tile != view.placed.end());
  REQUIRE(tile->kind == "game");
  click(tile->rect.GetCenter());
  CHECK(PageOf(a) == Page::Library);
  CHECK(a.query.empty());
  CHECK(view.search.empty());
  CHECK(a.filter == 0);
  CHECK(a.selected == game);
  CHECK_FALSE(a.busy);
  CHECK_FALSE(a.pick);
  frame();
  CHECK_FALSE(view.reveal_selection);
  // The ninth entry would be below the fold without a scroll on entry.
  bool last_visible = false;
  for (auto* window : GImGui->Windows)
    if (window->Active && window->ContentSize.y == 9 * ui::T().S(76))
      last_visible = window->ScrollMax.y > 0 && window->Scroll.y == window->ScrollMax.y;
  CHECK(last_visible);
}

TEST_CASE("home directs a configured environment without dashboards to import", "[launcher-usability]") {
  Frontend f;
  auto& a = f.app;
  a.catalog_loaded = true;
  Command(a, kHome);
  REQUIRE(Enabled(a, kPrimary));
  Command(a, kPrimary);
  CHECK(PageOf(a) == Page::Import);
  CHECK_FALSE(a.busy);
}

TEST_CASE("country options translate and sort without changing console IDs", "[launcher-usability]") {
  const bool en = GENERATE(false, true);
  english = en;
  const auto& options = CountryOptions();
  REQUIRE(options.size() == ConsoleLocales().size());
  std::vector<uint32_t> ids;
  std::string previous;
  for (const auto& option : options) {
    INFO(option.name);
    const auto key = OptionSearchKey(option.name);
    CHECK(previous <= key); previous = key;
    CHECK(std::ranges::any_of(ConsoleLocales(), [&](const auto& value) { return value.country == option.value; }));
    CHECK(std::ranges::find(ids, option.value) == ids.end());
    ids.push_back(option.value);
  }
  const auto germany = std::ranges::find_if(options, [](const auto& v) { return v.value == 24; });
  REQUIRE(germany != options.end());
  CHECK(germany->name == (en ? "Germany (DE)" : "Alemanha (DE)"));
  CHECK(OptionSearchKey("ÍNDIA (IN)").find("india") == 0);
  CHECK(OptionSearchKey("Japão (JP)").find("japao") == 0);
  CHECK(OptionSearchKey("África do Sul (ZA)").find("za") != std::string::npos);
  english = false;
}
TEST_CASE("failed items expose the recorded cause without preparing again", "[launcher-usability]") {
  Frontend f; f.Seed(f.TargetFixture());
  f.app.home = false;
  auto& inspection = f.app.checked[0].state;
  inspection.verification_pending = inspection.interrupted = true;
  inspection.prepared = inspection.launch_candidate = false;
  inspection.issues = {"compile step failed: fixture-specific diagnostic", "logs/fixture.log"};
  InspectSelected(f.app);
  CHECK(f.app.status.find(inspection.issues.front().Describe()) == std::string::npos);
  CHECK(f.app.primary_label == "Preparar");
  CHECK(Label(f.app, kViewIssue) == "Ver erro");
  const auto details = f.app.details;
  Command(f.app, kViewIssue);
  CHECK(PageOf(f.app) == Page::Diagnostics);
  CHECK(f.app.details == details);
  CHECK(f.app.details.find("logs/fixture.log") != std::string::npos);
  CHECK(DiagnosticReport(f.app, DiagnosticSection::Content).find(inspection.issues.front().Describe()) != std::string::npos);
  CHECK_FALSE(f.app.busy);
  CHECK_FALSE(fs::exists(f.root / "child-started.txt"));
}
TEST_CASE("runtime failure preserves retry status and diagnostics for a valid build", "[launcher-usability]") {
  const bool en = GENERATE(false, true);
  const bool preview = GENERATE(false, true);
  english = en;
  Frontend f;
  auto game = f.TargetFixture(); game.kind = "game"; game.session = false;
  f.Seed(game); f.app.home = false; f.app.games = true;
  auto& inspection = f.app.checked[0].state;
  inspection.verification_pending = preview;
  inspection.prepared = !preview;
  inspection.launch_candidate = inspection.interrupted = true;
  inspection.issues = {"Runtime failed", "Report: preserved-run/report.json"};
  InspectSelected(f.app);
  CHECK(StatusOf(f.app, 0) == Row::Error);
  // A valid build is retried by starting the console, whose My Games opens the game.
  CHECK(f.app.primary_label == (en ? "Start Xbox 360" : "Iniciar Xbox 360"));
  CHECK(f.app.next_action == kStartConsole);
  CHECK(f.app.status.find(en ? "last run failed" : "última execução falhou") != std::string::npos);
  CHECK(f.app.details.find("preserved-run/report.json") != std::string::npos);
  CHECK_FALSE(f.app.busy);
  english = false;
}
TEST_CASE("launcher fonts cover every console language and country label", "[launcher-fonts]") {
  Headless headless;
  auto& io = ImGui::GetIO();
  io.DisplaySize = ImVec2(1000, 700);
  ImGui::NewFrame();
  REQUIRE(io.Fonts->Fonts.Size == 2);
  CHECK(std::string(ui::T().fonts.regular->GetDebugName()) == "Noto Sans CJK JP Regular");
  CHECK(std::string(ui::T().fonts.bold->GetDebugName()) == "Noto Sans CJK JP Medium");
  for (auto* font : io.Fonts->Fonts) CHECK(font->Sources.Size == 1);
  auto check = [&](const char* label) {
    INFO(label);
    for (auto* font : {ui::T().fonts.regular, ui::T().fonts.bold}) {
      const char* at = label;
      while (*at) {
        unsigned int codepoint = 0;
        const int bytes = ImTextCharFromUtf8(&codepoint, at, nullptr);
        REQUIRE(bytes > 0);
        INFO("codepoint " << codepoint);
        REQUIRE(codepoint != 0xFFFD);
        CHECK(font->IsGlyphInFont(ImWchar(codepoint)));
        // Check the actual baked glyph too, so fallback '?' cannot pass.
        for (float size : {14.0f, 28.0f}) {
          const auto* glyph = font->GetFontBaked(size)->FindGlyphNoFallback(ImWchar(codepoint));
          CHECK(glyph != nullptr);
          if (glyph && codepoint != ' ') CHECK(glyph->Visible);
        }
        at += bytes;
      }
    }
  };
  for (const auto& language : ConsoleLanguages()) check(language.name);
  // Country names are displayed by CountryOptions in the application language.
  for (const bool en : {false, true}) {
    english = en;
    for (const auto& option : CountryOptions()) check(option.name.c_str());
  }
  english = false;
  ImGui::EndFrame();
}
TEST_CASE("closing a console selector does not also navigate back", "[launcher-usability]") {
  const ImGuiKey key = GENERATE(ImGuiKey_Escape, ImGuiKey_GamepadFaceRight);
  Frontend f; f.Seed(f.TargetFixture());
  Command(f.app, kSettings);
  Headless headless;
  ui::ApplyStyle(1);
  ui::Ui view(f.app); view.record = true;
  auto& io = ImGui::GetIO();
  io.ConfigFlags |= ImGuiConfigFlags_NavEnableGamepad;
  io.BackendFlags |= ImGuiBackendFlags_HasGamepad;
  auto frame = [&] { headless.Frame(view, 1220, 800); ui::RunDeferred(view); };
  frame(); frame();
  const auto combo = std::ranges::find_if(view.placed, [](const auto& p) { return p.id == kConsoleLanguage; });
  REQUIRE(combo != view.placed.end());
  const auto center = combo->rect.GetCenter();
  io.AddMousePosEvent(center.x, center.y); frame();
  io.AddMouseButtonEvent(0, true); frame();
  io.AddMouseButtonEvent(0, false); frame(); frame();
  REQUIRE(view.popup_was_open);
  CHECK_FALSE(io.WantTextInput);  // selectors contain only the options, no search field
  io.AddKeyEvent(key, true); frame();
  CHECK(PageOf(f.app) == Page::Settings);
  CHECK_FALSE(view.popup_was_open);
  io.AddKeyEvent(key, false); frame(); frame();
  CHECK_FALSE(view.popup_was_open);
  io.AddKeyEvent(key, true); frame();
  CHECK(PageOf(f.app) != Page::Settings);
  io.AddKeyEvent(key, false); frame();
}
TEST_CASE("diagnostic reports distinguish selected content from the operation target", "[launcher-usability]") {
  english = false;
  Frontend f; auto target = f.TargetFixture(); target.label = target.label_en = "Selected content";
  target.limitations = target.limitations_en = "Unrelated development validation notes";
  f.Seed(target);
  InspectSelected(f.app);
  CHECK(f.app.details.find("Unrelated development validation notes") == std::string::npos);
  f.app.environment.cpu = "Test CPU"; f.app.environment.gpu = "Test GPU";
  f.app.environment.missing_tools = {"clang++"}; f.app.environment.toolchain = false;
  f.app.activity_kind = Activity::Prepare; f.app.result = 3;
  f.app.operation_target = "previous-operation-target";
  f.app.result_title = "Preparation failed"; f.app.activity_text = "Required input is missing";
  f.app.logs = f.root / "operation.log"; f.app.operation_details = "exit_code=7";
  f.app.details = "Details of a different selection";
  const auto environment = DiagnosticReport(f.app, DiagnosticSection::Environment);
  CHECK(environment.find("Test CPU") != std::string::npos);
  CHECK(environment.find("Test GPU") != std::string::npos);
  CHECK(environment.find("clang++") != std::string::npos);
  const auto content = DiagnosticReport(f.app, DiagnosticSection::Content);
  CHECK(content.find("Selected content") != std::string::npos);
  CHECK(content.find("previous-operation-target") == std::string::npos);
  const auto operation = DiagnosticReport(f.app, DiagnosticSection::Operation);
  CHECK(operation.find("previous-operation-target") != std::string::npos);
  CHECK(operation.find("Required input is missing") != std::string::npos);
  CHECK(operation.find("operation.log") != std::string::npos);
  CHECK(operation.find("exit_code=7") != std::string::npos);
  CHECK(operation.find("Selected content") == std::string::npos);
  CHECK(operation.find("Details of a different selection") == std::string::npos);
  const auto full = DiagnosticReport(f.app);
  CHECK(full.find(X360N_VERSION) != std::string::npos);
  CHECK(full.find("Unrelated development validation notes") == std::string::npos);
  CHECK_FALSE(f.app.busy);
  CHECK_FALSE(fs::exists(f.root / "child-started.txt"));
  Target dependency; dependency.id = "required-profile";
  f.app.targets[0].dependencies = {dependency.id, "missing-profile"};
  f.app.targets.push_back(dependency); f.app.checked.resize(2);
  f.app.checked[1].state.issues = {"Required component hash mismatch"};
  const auto dependencies = DiagnosticReport(f.app, DiagnosticSection::Content);
  CHECK(dependencies.find("Required component hash mismatch") != std::string::npos);
  CHECK(dependencies.find("missing-profile") != std::string::npos);
  CHECK(dependencies.find("Perfil necessário não encontrado") != std::string::npos);
  OnInspected(f.app, "Environment verification failed: fixture-specific cause");
  CHECK(DiagnosticReport(f.app, DiagnosticSection::Operation).find("fixture-specific cause") != std::string::npos);
  f.app.environment = {}; f.app.targets.clear(); f.app.selected = 0;
  CHECK(DiagnosticReport(f.app, DiagnosticSection::Environment).find("Ambiente ainda não verificado") != std::string::npos);
  CHECK(DiagnosticReport(f.app, DiagnosticSection::Content).find("Nenhum conteúdo selecionado") != std::string::npos);
}
TEST_CASE("small status icons are centered and symmetric in rendered pixels", "[launcher-icons]") {
  const float density = GENERATE(1.f, 1.5f, 2.f);
  Headless headless;
  ui::ApplyStyle(1);
  auto& io = ImGui::GetIO(); io.DisplaySize = ImVec2(128, 128);
  io.DisplayFramebufferScale = ImVec2(density, density);
  const int pixels = int(128 * density);
  for (const char* name : {"warning", "error", "info", "language", "dashboard", "chip", "tools", "refresh"}) for (float size : {16.f, 20.f, 24.f, 32.f}) {
    INFO(name << " at " << size);
    ImGui::NewFrame();
    ui::Icon(ImGui::GetForegroundDrawList(), name, ImRect(44, 44, 84, 84), IM_COL32_WHITE, size);
    ImGui::Render();
    ui::Canvas canvas; canvas.Resize(pixels, pixels);
    std::fill(canvas.pixels.begin(), canvas.pixels.end(), 0);
    ui::Rasterize(canvas, ImGui::GetDrawData());
    int min_x = pixels, min_y = pixels, max_x = -1, max_y = -1;
    for (int y = 0; y < pixels; ++y) for (int x = 0; x < pixels; ++x) if ((canvas.pixels[y * pixels + x] & 255) > 8) {
      min_x = std::min(min_x, x); max_x = std::max(max_x, x);
      min_y = std::min(min_y, y); max_y = std::max(max_y, y);
    }
    REQUIRE(max_x >= min_x); REQUIRE(max_y >= min_y);
    CHECK(std::abs((min_x + max_x + 1) / 2.f - 64.f * density) <= 1.f);
    CHECK(std::abs((min_y + max_y + 1) / 2.f - 64.f * density) <= 1.f);
    CHECK(max_x - min_x + 1 <= (size + 2.f) * density);
    CHECK(max_y - min_y + 1 <= (size + 2.f) * density);
    uint64_t difference = 0, ink = 0;
    for (int y = min_y; y <= max_y; ++y) for (int x = min_x; x <= max_x; ++x) {
      const int a = canvas.pixels[y * pixels + x] & 255;
      const int b = canvas.pixels[y * pixels + min_x + max_x - x] & 255;
      difference += std::abs(a - b); ink += a + b;
    }
    REQUIRE(ink > 0);
    if (std::string_view(name) != "tools" && std::string_view(name) != "refresh")
      CHECK(double(difference) / double(ink) < 0.03);
    if (std::string_view(name) == "dashboard") {
      // Four separate tiles, not a connected cross or an eight-shaped outline.
      const int center_x = (min_x + max_x) / 2, center_y = (min_y + max_y) / 2;
      for (int y = min_y; y <= max_y; ++y) CHECK((canvas.pixels[y * pixels + center_x] & 255) <= 8);
      for (int x = min_x; x <= max_x; ++x) CHECK((canvas.pixels[center_y * pixels + x] & 255) <= 8);
    }
  }
  const char* file = std::getenv("X360N_ICON_CAPTURE");
  if (file && density == 1.f) {
    io.DisplaySize = ImVec2(1024, 360);
    const char* names[] = {"tools", "refresh", "chip", "warning", "settings", "language", "dashboard", "check"};
    ImGui::NewFrame();
    auto* dl = ImGui::GetForegroundDrawList();
    dl->AddRectFilled(ImVec2(0, 0), io.DisplaySize, ui::P.bg);
    for (int i = 0; i < 8; ++i) {
      const float x = i * 128.f;
      ui::Text(dl, ui::Font::Body, names[i], ImRect(x, 8, x + 128, 40), ui::P.text, ui::Center);
      for (int row = 0; row < 4; ++row) {
        const float sizes[] = {16, 20, 24, 32};
        const auto color = std::string_view(names[i]) == "warning" ? ui::P.warn : ui::P.text;
        ui::Icon(dl, names[i], ImRect(x, 48 + row * 72.f, x + 128, 112 + row * 72.f), color, sizes[row]);
      }
    }
    ImGui::Render();
    ui::Canvas canvas; canvas.Resize(1024, 360); ui::Rasterize(canvas, ImGui::GetDrawData());
    CHECK(ui::WritePng(file, canvas));
  }
}
TEST_CASE("launcher text stays centered and rasterizes at the current display density", "[launcher-fonts]") {
  Headless headless;
  ui::ApplyStyle(1);
  auto& io = ImGui::GetIO();
  io.DisplaySize = ImVec2(160, 80);
  // Reuse the same fonts across monitor changes; direct draw-list text must
  // update even when no ImGui widget has pushed that face in this frame.
  for (float density : {1.f, 2.f, 1.5f, 1.f}) {
    io.DisplayFramebufferScale = ImVec2(density, density);
    for (auto font : {ui::Font::Body, ui::Font::Bold, ui::Font::Caption, ui::Font::Headline}) {
      INFO("density=" << density << " font=" << int(font));
      ImGui::NewFrame();
      ui::Text(ImGui::GetForegroundDrawList(), font, "HHH", ImRect(0, 20, 160, 60), IM_COL32_WHITE, ui::Center);
      auto* face = font == ui::Font::Bold || font == ui::Font::Headline ? ui::T().fonts.bold : ui::T().fonts.regular;
      CHECK(face->GetFontBaked(ui::FontSize(font))->RasterizerDensity == density);
      ImGui::Render();
      ui::Canvas canvas; canvas.Resize(int(160 * density), int(80 * density));
      std::fill(canvas.pixels.begin(), canvas.pixels.end(), 0);
      ui::Rasterize(canvas, ImGui::GetDrawData());
      int lo = canvas.height, hi = -1;
      for (int y = 0; y < canvas.height; ++y) for (int x = 0; x < canvas.width; ++x)
        if ((canvas.pixels[y * canvas.width + x] & 255) > 32) { lo = std::min(lo, y); hi = std::max(hi, y); }
      REQUIRE(hi >= lo);
      CHECK(std::abs((lo + hi + 1) / 2.f - 40 * density) <= density);
    }
  }
}
TEST_CASE("control borders have crisp physical pixel edges", "[launcher-layout]") {
  const float density = GENERATE(1.f, 1.5f, 2.f);
  const float stroke = GENERATE(1.f, 2.f);
  INFO("density=" << density << " stroke=" << stroke);
  Headless headless;
  auto& io = ImGui::GetIO(); io.DisplaySize = ImVec2(100, 80);
  io.DisplayFramebufferScale = ImVec2(density, density);
  ImGui::NewFrame();
  ui::Round(ImGui::GetForegroundDrawList(), ImRect(20, 20, 80, 60), 8, 0, IM_COL32_WHITE, stroke);
  ImGui::Render();
  ui::Canvas canvas; canvas.Resize(int(100 * density), int(80 * density));
  std::fill(canvas.pixels.begin(), canvas.pixels.end(), 0);
  ui::Rasterize(canvas, ImGui::GetDrawData());
  const int left = int(20 * density), right = int(80 * density), width = int(std::round(stroke * density));
  for (int x = left - 2; x < right + 2; ++x) {
    const bool ink = (x >= left && x < left + width) || (x >= right - width && x < right);
    const int pixel = canvas.pixels[int(40 * density) * canvas.width + x] & 255;
    CHECK(pixel == (ink ? 255 : 0));
  }
}
// Geometry review of every page, banner state, size and scale without showing
// a window. Set X360N_LAYOUT_CAPTURE to a folder to also save PNG renders.
TEST_CASE("a disc request is read whole or not at all", "[launcher-ui][launcher-discs]") {
  const auto request = ParseDiscRequest("change=3 status=wrong title=4D53084D wanted=2 count=2 discs=1,2");
  REQUIRE(request);
  CHECK(request->kind == DiscRequest::Kind::Wrong);
  CHECK(request->change == 3); CHECK(request->wanted == 2); CHECK(request->count == 2);
  CHECK(request->title_id == "4D53084D");
  CHECK(request->CanInsert(1)); CHECK(request->CanInsert(2)); CHECK_FALSE(request->CanInsert(3));
  CHECK_FALSE(ParseDiscRequest("change=4 status=idle"));
  CHECK_FALSE(ParseDiscRequest(""));
  CHECK_FALSE(ParseDiscRequest("status=waiting wanted=two"));
  CHECK_FALSE(ParseDiscRequest("status=waiting wanted=0"));
  CHECK_FALSE(ParseDiscRequest("damaged"));
}
TEST_CASE("the launcher changes the disc of a running game", "[launcher-ui][launcher-discs]") {
  Frontend f; f.Seed(f.TargetFixture());
  Target game; game.kind = "game"; game.catalogued = true; game.id = game.catalog_id = "fm3"; game.title_id = "4D53084D";
  game.label = game.label_en = "Forza Motorsport 3"; game.disc_number = 1; game.disc_count = 2;
  f.app.targets.push_back(game); f.app.checked.resize(2);
  std::ofstream(f.root / "child-mode.txt") << "disc";
  CHECK_FALSE(Enabled(f.app, kSwapDisc + 2));
  Start(f.app, kLaunch);
  REQUIRE(f.Until([&] { return f.app.disc_request.has_value(); }));
  auto prompt = DescribeDiscRequest(f.app);
  CHECK(prompt.title == "Troque para o disco 2 de 2");
  CHECK(prompt.text.starts_with("Forza Motorsport 3 "));
  CHECK(Label(f.app, kSwapDisc + 2) == "Inserir disco 2");
  CHECK(Enabled(f.app, kSwapDisc + 1)); CHECK(Enabled(f.app, kSwapDisc + 2)); CHECK_FALSE(Enabled(f.app, kSwapDisc + 3));
  Command(f.app, kSwapDisc + 3);
  CHECK(f.app.disc_inserting == 0);
  Command(f.app, kSwapDisc + 1);
  CHECK(f.app.disc_inserting == 1);
  CHECK_FALSE(Enabled(f.app, kSwapDisc + 2));  // One disc at a time.
  REQUIRE(f.Until([&] { return f.app.disc_request && f.app.disc_request->kind == DiscRequest::Kind::Wrong; }));
  CHECK(DescribeDiscRequest(f.app).title == "Disco errado");
  // The same wrong disc again is a new answer, never a launcher stuck on "inserting".
  Command(f.app, kSwapDisc + 1);
  REQUIRE(f.Until([&] { return f.app.disc_request && f.app.disc_request->change == 3; }));
  CHECK(f.app.disc_inserting == 0);
  Command(f.app, kSwapDisc + 2);
  REQUIRE(f.Until([&] { return !f.app.disc_request; }));
  CHECK(f.app.busy);  // The game goes on.
  REQUIRE(f.Until([&] { return !f.app.busy; }));
  INFO(f.app.details);
  CHECK_FALSE(f.app.failed);
  CHECK_FALSE(Enabled(f.app, kSwapDisc + 2));
}
TEST_CASE("a game that asks for a disc nobody imported says what to do", "[launcher-ui][launcher-discs]") {
  App app; app.busy = app.session = true;
  app.disc_request = DiscRequest{DiscRequest::Kind::Waiting, 1, 3, 4, "4D5307EC", {1, 2}};
  const auto prompt = DescribeDiscRequest(app);
  CHECK(prompt.title == "Falta o disco 3 de 4");
  CHECK(prompt.tone == Tone::Err);
  CHECK(prompt.text.find("importe") != std::string::npos);
  CHECK_FALSE(Enabled(app, kSwapDisc + 3));
  CHECK(Enabled(app, kSwapDisc + 2));
}
TEST_CASE("a game is ready only when each of its discs is", "[launcher-ui][launcher-discs]") {
  Frontend f; f.Seed(f.TargetFixture());
  ApplyPreview(f.app, 8);
  const auto game = f.app.selected;
  REQUIRE(f.app.targets[game].id == "preview_4");
  const auto second = game + 1;
  REQUIRE(f.app.targets[second].id == "preview_4_2");
  CHECK(StatusOf(f.app, game) == Row::Ready);
  // A full check found the second disc out of date.
  f.app.checked[second].state.prepared = false;
  InspectSelected(f.app);
  CHECK(StatusOf(f.app, game) == Row::Imported);
  CHECK(f.app.next_action == kPrepare);
  // The same from the receipts read for the listing.
  for (const auto index : {game, second}) {
    auto& state = f.app.checked[index].state;
    state.prepared = false; state.verification_pending = state.launch_candidate = state.receipt_current = true;
  }
  CHECK(StatusOf(f.app, game) == Row::Ready);
  f.app.checked[second].state.receipt_current = false; f.app.checked[second].state.receipt_stale = true;
  InspectSelected(f.app);
  CHECK(StatusOf(f.app, game) == Row::Imported);
  CHECK(f.app.next_action == kPrepare);
  // A disc that was just imported has no build yet.
  f.app.checked[second].state.receipt_stale = f.app.checked[second].state.launch_candidate = false;
  InspectSelected(f.app);
  CHECK(StatusOf(f.app, game) == Row::Imported);
  CHECK(f.app.next_action == kPrepare);
}
TEST_CASE("opening a disc that is not prepared names it and says what to do", "[launcher-ui][launcher-discs]") {
  Frontend f; f.Seed(f.TargetFixture());
  Target disc; disc.kind = "game"; disc.catalogued = true; disc.id = disc.catalog_id = "fm3-2"; disc.title_id = "4D53084D";
  disc.label = disc.label_en = "Forza Motorsport 3"; disc.disc_number = 2; disc.disc_count = 2; disc.library.file_name = "second-disc";
  f.app.targets.push_back(disc); f.app.checked.resize(2);
  std::ofstream(f.root / "child-mode.txt") << "unprepared";
  Start(f.app, kLaunch);
  REQUIRE(f.Until([&] { return !f.app.busy; }));
  INFO(f.app.details);
  CHECK(f.app.failed);
  CHECK(f.app.result_title == "Falta preparar o jogo");
  CHECK(f.app.activity_text.find("Forza Motorsport 3, disco 2 de 2, precisa ser preparado") != std::string::npos);
}
TEST_CASE("library package actions keep the selected game and preparation", "[launcher-ui][addons]") {
  Frontend f; f.Seed(f.TargetFixture());
  auto& a = f.app;
  Target game;
  game.id = game.catalog_id = "arcade"; game.catalogued = true; game.title_id = "12345678";
  game.label = game.label_en = "Arcade"; game.library.content_type = "000D0000";
  a.targets.push_back(game); a.checked.resize(2); a.checked[1].added = true;
  a.games = true; a.home = false; a.selected = 1;
  a.console_dashboard = a.targets.front().id;
  InspectSelected(a);
  REQUIRE(Enabled(a, kGameExtras));
  Command(a, kGameExtras);
  CHECK(a.extras_game == game.id);
  CHECK_FALSE(Enabled(a, kTitleUpdate));
  a.targets[1].generic_aot = true;
  a.console_dashboard.clear();
  Command(a, kTitleUpdate);
  REQUIRE(a.pick);
  CHECK_FALSE(a.pick->folder);
  CHECK(a.pick->command == kTitleUpdate);
  Picked(a, kTitleUpdate, {});
  a.console_dashboard = a.targets.front().id;
  for (int action : {kDlcFile, kDlcFolder}) {
    Command(a, action);
    REQUIRE(a.pick);
    CHECK(a.pick->folder == (action == kDlcFolder));
    CHECK(a.pick->command == action);
    Picked(a, action, {});
    CHECK_FALSE(a.busy);
    CHECK(a.selected == 1);
  }
  Command(a, kExtrasBack);
  CHECK(a.extras_game.empty());
}
TEST_CASE("the license mask is edited, kept and restored for one game", "[launcher-ui][license-settings]") {
  Frontend f; f.Seed(f.TargetFixture());
  auto& a = f.app;
  for (const char* id : {"584108B7", "12345678"}) {
    Target game;
    game.id = game.catalog_id = id; game.catalogued = true; game.title_id = id;
    game.label = game.label_en = "Arcade"; game.library.content_type = "000D0000";
    a.targets.push_back(game);
  }
  a.checked.resize(3); a.checked[1].added = a.checked[2].added = true;
  a.games = true; a.home = false; a.selected = 1;
  InspectSelected(a);
  Command(a, kGameExtras);
  const auto edit = [&](const char* text, int button) {
    Command(a, kLicenseMask);
    REQUIRE(a.prompt);
    REQUIRE(a.prompt->input == &a.license_text);
    if (text) a.license_text = text;
    Answer(a, button);
  };
  CHECK(Label(a, kLicenseMask) == "Máscara de licença: padrão");
  edit("1", 1);   // cancelled
  edit("1", -1);  // dismissed
  CHECK_FALSE(fs::exists(f.paths.local() / "licenses.toml"));
  edit("0x80000001", 0);
  CHECK_FALSE(a.prompt);
  CHECK(LoadLicenseSettings(f.paths).For("584108B7") == 0x80000001u);
  CHECK(Label(a, kLicenseMask) == "Máscara de licença: 0x80000001");
  // Another game keeps the default; its own value does not disturb the first.
  a.selected = 2;
  CHECK(Label(a, kLicenseMask) == "Máscara de licença: padrão");
  edit("0", 0);  // an explicit zero is a choice, not the default
  CHECK(LoadLicenseSettings(f.paths) == LicenseSettings{{{"12345678", 0}, {"584108B7", 0x80000001}}});
  a.selected = 1;
  // A refused value saves nothing and asks again with the typed text.
  edit("4294967296", 0);
  REQUIRE(a.prompt);
  CHECK(a.license_text == "4294967296");
  CHECK(a.prompt->text.starts_with("Valor inválido"));
  Answer(a, 1);
  CHECK(LoadLicenseSettings(f.paths).For("584108B7") == 0x80000001u);
  Command(a, kLicenseMask);
  CHECK(a.license_text == "0x80000001");
  Answer(a, 2);  // restore the default
  CHECK(LoadLicenseSettings(f.paths) == LicenseSettings{{{"12345678", 0}}});
  CHECK(Label(a, kLicenseMask) == "Máscara de licença: padrão");
  CHECK(a.selected == 1);
  CHECK_FALSE(a.busy);
  CHECK_FALSE(a.pick);
}
TEST_CASE("the license mask question shows its field and answers", "[launcher-layout][license-settings]") {
  for (const bool en : {false, true}) for (const float scale : {1.0f, 1.5f}) {
    Frontend f; f.Seed(f.TargetFixture());
    Headless headless;
    ui::Ui view(f.app);
    view.upload = ui::UpdateSoftTexture;
    view.record = true;
    english = en;
    ui::ApplyStyle(scale);
    Command(f.app, kGames);
    ApplyPreview(f.app, 8);
    Command(f.app, kGameExtras);
    REQUIRE(Enabled(f.app, kLicenseMask));
    Command(f.app, kLicenseMask);
    REQUIRE(f.app.prompt);
    f.app.license_text = "0x80000001";
    for (int frame = 0; frame != 4; ++frame) headless.Frame(view, 1000 * scale, 700 * scale);
    CHECK(f.app.license_text == "0x80000001");
    std::vector<ui::Placed> shown;
    bool field = false;
    for (const auto& c : view.placed) {
      field = field || (c.kind == "edit" && c.text == "0x80000001");
      if ((c.kind == "edit" && c.text == "0x80000001") ||
          (c.kind == "button" && std::ranges::find(f.app.prompt->buttons, c.text) != f.app.prompt->buttons.end())) shown.push_back(c);
    }
    CHECK(field);
    CHECK(shown.size() == 4);
    for (size_t i = 0; i < shown.size(); ++i) {
      CHECK(shown[i].rect.Min.y >= 0); CHECK(shown[i].rect.Max.y <= 700 * scale);
      CHECK(shown[i].need <= shown[i].rect.GetWidth() + 0.5f);
      for (size_t j = i + 1; j < shown.size(); ++j) CHECK_FALSE(Overlap(shown[i].rect, shown[j].rect));
    }
    if (const auto* capture = std::getenv("X360N_LAYOUT_CAPTURE")) {
      fs::create_directories(capture);
      headless.Capture(fs::path(capture) / ("license-mask-" + std::to_string(int(scale * 100)) + (en ? "-en.png" : "-pt.png")));
    }
  }
  english = false;
}
TEST_CASE("launcher installs a package into the chosen dashboard through both pickers", "[.local-dlc-picker]") {
  Frontend f;
  f.Seed(f.TargetFixture());
  auto& a = f.app;
  a.self = CurrentExecutablePath();
  REQUIRE(fs::is_regular_file(Extractor(a)));
  auto& console = a.targets.front();
  console.user_root = f.root / "selected";
  a.console_dashboard = console.id;
  Target game;
  game.id = game.catalog_id = "sample"; game.catalogued = true; game.title_id = "12345678";
  game.label = game.label_en = "Example";
  a.targets.push_back(game); a.checked.resize(2); a.checked[1].added = true;
  a.games = true; a.home = false; a.selected = 1;
  InspectSelected(a);
  const auto fixture = fs::path(X360N_SOURCE_ROOT) / "external/rexglue-sdk/tests/fixtures/filesystem/stfs_con.bin";
  std::ifstream input(fixture, std::ios::binary);
  std::string bytes{std::istreambuf_iterator<char>(input), {}};
  REQUIRE(bytes.size() > 0xA000);
  const auto be = [&](size_t offset, size_t value) {
    for (int i = 0; i < 4; ++i) bytes[offset+i] = char(value >> (24-i*8));
  };
  be(0x344, 2); be(0x350, bytes.size()-0xA000); be(0x360, 0x12345678);
  bytes[0x32C] = char(0xAB);
  const auto source = f.root / "originals" / "package";
  fs::create_directories(source.parent_path());
  std::ofstream(source, std::ios::binary) << bytes;
  const auto installed = f.root / "selected/Packages/0000000000000000/12345678/00000002" / ("AB" + std::string(38, '0'));
  Command(a, kGameExtras);
  for (int action : {kDlcFile, kDlcFolder}) {
    Command(a, action);
    REQUIRE(a.pick);
    Picked(a, action, action == kDlcFile ? source : source.parent_path());
    REQUIRE(f.Until([&]{ return !a.busy; }));
    INFO(a.activity_text);
    REQUIRE_FALSE(a.failed);
    REQUIRE(fs::is_regular_file(installed));
    CHECK(DigestFile(installed)->sha256 == DigestFile(source)->sha256);
    CHECK(a.selected == 1);
  }
}
TEST_CASE("the library guides the missing disc and the tray survives a restart", "[launcher-ui][launcher-discs]") {
  Frontend f; f.Seed(f.TargetFixture());
  ApplyPreview(f.app, 8);
  REQUIRE(f.app.targets[f.app.selected].id == "preview_4");
  CHECK(f.app.status.find("Falta importar os discos 3 e 4") != std::string::npos);
  CHECK(Label(f.app, kImportDisc) == "Importar disco 3");
  Command(f.app, kImportDisc);
  REQUIRE(f.app.pick);
  CHECK(f.app.pick->command == kImport);
  CHECK(f.app.pick->title == "Selecione o disco 3 de Lost Odyssey");
  f.app.pick.reset();
  Command(f.app, kFilter4);
  CHECK(f.app.rows.size() == 2);
  f.app.preferences = f.root / "data/preferences.txt";
  const auto disc = f.app.targets[f.app.selected].id;
  Command(f.app, kInsertDisc);
  CHECK(DiscInTray(f.app, f.app.targets[f.app.selected]));
  {
    std::ifstream in(f.app.preferences); std::string line;
    for (int i = 0; i < 3; ++i) std::getline(in, line);
    CHECK(line == disc);
  }
  Command(f.app, kEjectDisc);
  CHECK(f.app.tray_disc.empty());
  // A complete set needs nothing.
  SelectRow(f.app, 0);
  CHECK(f.app.targets[f.app.selected].id == "preview_1");
  CHECK_FALSE(Enabled(f.app, kImportDisc));
  CHECK(f.app.status.find("F8") != std::string::npos);
}
TEST_CASE("launcher layout keeps controls inside the window, their cards and their labels", "[launcher-layout]") {
  const bool expanded = GENERATE(false, true);
  INFO((expanded ? "expanded experiments" : "collapsed experiments"));
  Frontend f; f.Seed(f.TargetFixture());
  // The sidebar update action takes room only while a newer release is known.
  f.app.update = AvailableUpdate{"10.100.100", "x360-native-10.100.100-" + PackagePlatform(), "", "", ""};
  f.app.restore_source = f.root / "portable-backup";
  f.app.backup_stores = {{"D:/previous-pc/users/portable-store", "", "", 12345678, 42, "synthetic"}};
  const char* capture = std::getenv("X360N_LAYOUT_CAPTURE");
  const fs::path captures = capture ? fs::path(capture) : fs::path();
  if (!captures.empty()) fs::create_directories(captures);
  const bool quick_capture = std::getenv("X360N_LAYOUT_CAPTURE_QUICK") != nullptr;
  Headless headless;
  ui::Ui view(f.app);
  view.native_expanded = expanded;
  view.diagnostic_technical = expanded;
  view.upload = ui::UpdateSoftTexture;
  view.record = true;
  struct PageCase { const char* name; int command; int preview; int diagnostic_tab = 0; };  // preview 6: game list, 7: empty library
  const PageCase pages[] = {{"home", kHome, 0}, {"home-setup", kHome, 7}, {"library", kGames, 7}, {"library-list", kGames, 6}, {"library-discs", kGames, 8}, {"import", kImportPage, 0},
                            {"library-addons", kGames, 8}, {"library-update", kGames, 6}, {"dashboard", kDashboards, 0}, {"settings", kSettings, 0}, {"diagnostics", kDetails, 0}, {"storage", kStoragePage, 0},
                            {"diagnostics-content", kDetails, 0, 1}, {"diagnostics-operation", kDetails, 0, 2}};
  struct BannerCase { const char* name; int preview; };
  const BannerCase banners[] = {{"idle", 5}, {"busy", 2}, {"error", 3}, {"imported", 4}, {"disc", 9}, {"disc-missing", 10}};
  struct SizeCase { const char* name; int w, h; };
  // Every page and banner at the minimum and default sizes; idle Settings, whose
  // card grid changes with the width, also at common window sizes and scale steps.
  const SizeCase sizes[] = {{"min", 1000, 700}, {"default", 1220, 800}, {"720p", 1280, 720}, {"900p", 1600, 900}, {"1080p", 1920, 1080}};
  for (const bool en : {false, true}) for (const float scale : {1.0f, 1.25f, 1.5f, 2.0f}) for (const auto& size : sizes) for (const auto& page : pages) for (const auto& banner : banners) {
    const bool base = (scale == 1.0f || scale == 1.5f) && size.w <= 1220;
    if (!base && ((page.command != kSettings && page.command != kHome) || banner.preview != 5)) continue;
    english = en;
    ui::ApplyStyle(scale);
    // Window pixels equal the outer size the window would have at this scale.
    const float W = float(int(size.w * scale)), H = float(int(size.h * scale));
    ApplyPreview(f.app, 5);
    f.app.storage_usage.ready = true;
    f.app.settings = f.app.show_details = false;
    Command(f.app, page.command == kSettings || page.command == kDetails ? kHome : page.command);
    if (page.command == kHome) {
      ApplyPreview(f.app, 6);
      if (page.preview == 7) for (auto& item : f.app.checked) item.added = false;
      Command(f.app, kHome);
    } else if (page.preview) ApplyPreview(f.app, page.preview);
    if (page.command == kSettings || page.command == kDetails) Command(f.app, page.command);
    if (std::string_view(page.name) == "library-addons") Command(f.app, kGameExtras);
    if (std::string_view(page.name) == "library-update") {
      for (size_t i = 0; i < f.app.targets.size(); ++i) if (f.app.targets[i].id == "preview_0") {
        f.app.selected = i;
        f.app.targets[i].catalog_id = f.app.targets[i].id;
        f.app.targets[i].generic_aot = true;
        f.app.targets[i].update_version = "0.0.2.1";
        InspectSelected(f.app);
      }
      Command(f.app, kGameExtras);
      REQUIRE(f.app.extras_game == "preview_0");
    }
    if (banner.preview != 5) ApplyPreview(f.app, banner.preview);
    f.app.tray_disc = expanded ? "preview_4" : "";
    view.settings_scroll = 0;
    view.diagnostic_tab = page.diagnostic_tab;
    for (int frame = 0; frame != 3; ++frame) headless.Frame(view, W, H);
    view.deferred.clear();
    const std::string state = std::string(page.name) + "-" + banner.name + "-" + size.name + "-" + std::to_string(int(scale * 100)) + (en ? "-en" : "-pt");
    INFO(state);
    const ImRect window(0, 0, W, H);
    const auto& placed = view.placed;
    REQUIRE_FALSE(placed.empty());
    if (std::string_view(page.name) == "library-update" && banner.preview == 5)
      CHECK(std::any_of(placed.begin(), placed.end(), [](const auto& item) { return item.id == kTitleUpdate; }));
    for (size_t i = 0; i < placed.size(); ++i) {
      const auto& c = placed[i];
      INFO(Describe(c));
      CHECK(c.rect.Min.x >= -0.5f); CHECK(c.rect.Max.x <= W + 0.5f);
      if (!c.scrolled) { CHECK(c.rect.Min.y >= -0.5f); CHECK(c.rect.Max.y <= H + 0.5f); }
      if (c.card.GetWidth() > 0) CHECK(Inside(c.card, c.rect));
      for (size_t j = i + 1; j < placed.size(); ++j) {
        INFO("overlaps " << Describe(placed[j]));
        CHECK_FALSE(Overlap(c.rect, placed[j].rect));
      }
      if ((c.kind == "button" || c.kind == "stage") && c.need > 0) CHECK(c.need <= c.rect.GetWidth() + 0.5f);
      if (c.kind == "text") CHECK(c.need <= c.rect.GetHeight() + 0.5f);
    }
    const bool save_capture = !captures.empty() && (!quick_capture ||
      (!expanded && !en && scale == 1.f && size.w == 1220));
    if (save_capture) headless.Capture(captures / (state + ".png"));
    if (page.command == kSettings) {
      // Clipped content stays reachable: the fully scrolled page shows every card above the window's bottom edge.
      view.settings_scroll = 1e9f;
      for (int frame = 0; frame != 3; ++frame) headless.Frame(view, W, H);
      view.deferred.clear();
      for (const auto& card : view.cards) CHECK(card.Max.y <= H + 0.5f);
      if (save_capture && view.settings_scroll_max > 0) headless.Capture(captures / (state + "-scrolled.png"));
      view.settings_scroll = 0;
    }
  }
  english = false;
  ApplyPreview(f.app, 5);
}
TEST_CASE("captures are valid PNG files that SDL decodes back pixel for pixel", "[launcher-layout]") {
  const auto file = UniqueTempPath("launcher-png") / "capture.png";
  fs::create_directories(file.parent_path());
  ui::Canvas canvas; canvas.Resize(3, 2);
  for (size_t i = 0; i < canvas.pixels.size(); ++i) canvas.pixels[i] = IM_COL32(16 * i, 255 - 16 * i, 7, 255);
  REQUIRE(ui::WritePng(file, canvas));
  std::ifstream in(file, std::ios::binary);
  const std::string png{std::istreambuf_iterator<char>(in), {}};
  // The same decoder the launcher uses for package icons.
  SDL_Surface* decoded = SDL_LoadPNG_IO(SDL_IOFromConstMem(png.data(), png.size()), true);
  REQUIRE(decoded);
  SDL_Surface* rgba = SDL_ConvertSurface(decoded, SDL_PIXELFORMAT_RGBA32);
  SDL_DestroySurface(decoded);
  REQUIRE(rgba);
  CHECK(rgba->w == 3); CHECK(rgba->h == 2);
  for (int y = 0; y < 2; ++y) for (int x = 0; x < 3; ++x) {
    uint32_t pixel = 0; std::memcpy(&pixel, static_cast<const unsigned char*>(rgba->pixels) + y * rgba->pitch + x * 4, 4);
    CHECK(pixel == canvas.pixels[size_t(y) * 3 + x]);
  }
  SDL_DestroySurface(rgba);
  std::error_code ec; fs::remove_all(file.parent_path(), ec);
}
TEST_CASE("every page opens from an empty environment and navigates by command", "[launcher-layout]") {
  Frontend f;
  Headless headless;
  ui::Ui view(f.app);
  view.upload = ui::UpdateSoftTexture;
  ui::ApplyStyle(1.0f);
  Load(f.app, f.root);
  REQUIRE(f.Until([&] { return !f.app.busy; }));
  for (int id : {kHome, kGames, kImportPage, kDashboards, kSettings, kDetails, kGoBack, kLanguage, kLanguage}) {
    Command(f.app, id);
    for (int frame = 0; frame != 2; ++frame) headless.Frame(view, 1220, 800);
    ui::RunDeferred(view);
    CHECK_FALSE(f.app.busy);
    CHECK(f.app.result != 3);
  }
  CHECK(PageOf(f.app) == Page::Dashboard);
  CHECK_FALSE(english);
}

TEST_CASE("storage commands measure and back up the shared stores without launching content", "[launcher-ui][launcher-storage]") {
  Frontend f;
  f.Seed(f.TargetFixture());
  const auto profile = f.paths.local() / "user/dashboard/profiles/profile.bin";
  io::create_directories(profile.parent_path());
  { io::ofstream out(profile); out << "synthetic profile"; }
  Command(f.app, kStoragePage);
  CHECK(PageOf(f.app) == Page::Storage);
  REQUIRE(f.Until([&] { return !f.app.busy; }));
  REQUIRE(f.app.storage_usage.ready);
  CHECK(f.app.storage_usage.bytes[size_t(StorageKind::User)] == 17);
  const auto destination = f.root / "backups";
  io::create_directory(destination);
  Command(f.app, kBackupUserData);
  REQUIRE(f.app.pick);
  CHECK(f.app.pick->folder);
  Picked(f.app, kBackupUserData, destination);
  REQUIRE(f.Until([&] { return !f.app.busy; }));
  CHECK(f.app.result == 1);
  CHECK(io::is_regular_file(f.app.last_backup / "backup.json"));
  CHECK(DigestFile(profile)->sha256 == DigestFile(f.app.last_backup / "user-1/dashboard/profiles/profile.bin")->sha256);
  CHECK(PageOf(f.app) == Page::Storage);
  fs::path opened;
  f.app.open_path = [&](const auto& path) { opened = path; };
  Command(f.app, kOpenBackup); CHECK(opened == f.app.last_backup);
  Command(f.app, kGoBack); CHECK(PageOf(f.app) != Page::Storage);
}
TEST_CASE("backup refuses an active session in this or another launcher", "[launcher-ui][launcher-storage]") {
  Frontend f; f.Seed(f.TargetFixture());
  const auto destination = f.root / "backup"; io::create_directory(destination);
  f.app.busy = f.app.session = true;
  CHECK_FALSE(Enabled(f.app, kBackupUserData));
  Command(f.app, kBackupUserData); CHECK_FALSE(f.app.pick);
  Picked(f.app, kBackupUserData, destination); CHECK_FALSE(f.app.worker.joinable());
  f.app.busy = f.app.session = false;
  WorkspaceLease session(f.paths);
  Picked(f.app, kBackupUserData, destination);
  REQUIRE(f.Until([&] { return !f.app.busy; }));
  CHECK(f.app.result == 3); CHECK(f.app.last_backup.empty()); CHECK(io::is_empty(destination));
}
TEST_CASE("cleanup waits for confirmation and declining preserves every file", "[launcher-ui][launcher-storage]") {
  Frontend f; f.Seed(f.TargetFixture());
  const auto log = f.paths.local() / "evidence/logs/session/log";
  io::create_directories(log.parent_path()); { io::ofstream out(log); out << "log"; }
  Command(f.app, kCleanLogs);
  REQUIRE(f.Until([&] { return !f.app.busy; })); REQUIRE(f.app.prompt);
  CHECK(f.app.prompt->warning); CHECK(f.app.prompt->buttons.size() == 2);
  CHECK(io::exists(log)); Answer(f.app, 0); CHECK(io::exists(log));
  Command(f.app, kCleanLogs); REQUIRE(f.Until([&] { return !f.app.busy; })); REQUIRE(f.app.prompt);
  Answer(f.app, 1); REQUIRE(f.Until([&] { return !f.app.busy; }));
  CHECK(f.app.result == 1); CHECK_FALSE(io::exists(log));
  f.app.busy = f.app.storage_deleting = true; f.app.cancel = false;
  CHECK_FALSE(Enabled(f.app, kCancel)); Command(f.app, kCancel); CHECK_FALSE(f.app.cancel.load());
  f.app.busy = f.app.storage_deleting = false;
}
TEST_CASE("backup import asks before replacing current user data", "[launcher-ui][launcher-storage]") {
  Frontend f; f.Seed(f.TargetFixture());
  const auto old_store = f.root / "old-pc-user", destination = f.root / "backup";
  io::create_directories(old_store / "dashboard"); io::create_directory(destination);
  { io::ofstream out(old_store / "dashboard/profile"); out << "old-pc-profile"; }
  const auto saved = BackupUserData({old_store}, destination);
  const auto current = f.paths.local() / "user/current-profile";
  io::create_directories(current.parent_path()); { io::ofstream out(current); out << "current"; }
  Command(f.app, kSelectBackup); REQUIRE(f.app.pick);
  Picked(f.app, kSelectBackup, saved.directory); REQUIRE(f.Until([&] { return !f.app.busy; }));
  REQUIRE(f.app.backup_stores.size() == 1);
  Command(f.app, kRestoreBackup); REQUIRE(f.app.prompt); Answer(f.app, 0);
  CHECK(io::exists(current)); CHECK_FALSE(io::exists(current.parent_path() / "dashboard/profile"));
  Command(f.app, kRestoreBackup); REQUIRE(f.app.prompt); Answer(f.app, 1);
  REQUIRE(f.Until([&] { return !f.app.busy; })); CHECK(f.app.result == 1);
  CHECK(io::exists(current.parent_path() / "dashboard/profile")); CHECK_FALSE(io::exists(current));
  CHECK(f.app.activity_text.find("before-restore") != std::string::npos);
}
TEST_CASE("launcher labels partial imports and exposes source hash mismatches", "[launcher-ui][launcher-import-fonts]") {
  const bool en = GENERATE(false, true);
  struct LanguageReset { bool value = english; ~LanguageReset() { english = value; } } language_reset;
  english = en;
  Frontend f; auto target = f.TargetFixture();
  const auto setup = f.root / "titles/dashboard/preparation.toml";
  const auto expected = Sha256Hex(std::span{reinterpret_cast<const uint8_t*>("complete font"), size_t(13)});
  { io::ofstream out(setup, std::ios::app); out << "[[files]]\npath='XenonJKLatin.xtt'\nsource_name='xenonjklatin.xtt'\nsha256='" << expected << "'\n"; }
  target = ReadCatalog(f.paths).front(); f.Seed(target);
  const auto source = f.root / "source"; io::create_directory(source);
  io::copy_file(target.game_root / "dash.xex", source / "dash.xex");
  { io::ofstream out(source / "xenonjklatin.xtt"); out << "renamed patch"; }
  Start(f.app, kImport, source); REQUIRE(f.Until([&] { return !f.app.busy; }));
  CHECK_FALSE(f.app.failed.load()); CHECK(f.app.import_incomplete); CHECK(f.app.result == 2);
  CHECK(f.app.operation_details.find((en ? "Expected SHA-256: " : "SHA-256 esperado: ") + expected) != std::string::npos);
  CHECK(f.app.operation_details.find(en ? "Size found: 13 bytes" : "Tamanho encontrado: 13 bytes") != std::string::npos);
  if (en) CHECK(f.app.operation_details.find("Próxima ação") == std::string::npos);
  CHECK_FALSE(io::exists(target.game_root / "XenonJKLatin.xtt"));
  Headless headless; ui::Ui view(f.app); view.record = true; ui::ApplyStyle(1);
  headless.Frame(view, 1000, 700);
  CHECK(std::any_of(view.placed.begin(), view.placed.end(), [](const auto& item) { return item.id == kBannerDetails; }));
  Command(f.app, kBannerDetails); CHECK(PageOf(f.app) == Page::Diagnostics);
  CHECK(DiagnosticReport(f.app, DiagnosticSection::Operation).find(expected) != std::string::npos);
  Command(f.app, en ? kLangPt : kLangEn);
  CHECK(DiagnosticReport(f.app, DiagnosticSection::Operation).find(en ? "SHA-256 esperado: " : "Expected SHA-256: ") != std::string::npos);
  CHECK(f.app.activity_text.find(en ? "Componente diferente" : "Component differs") != std::string::npos);
  CHECK(f.app.activity_text.find("13 bytes") == std::string::npos);
  f.app.targets[0].preparation_source = source;
  Start(f.app, kPrepare); REQUIRE(f.Until([&] { return !f.app.busy; }));
  CHECK(f.app.failed.load());
  CHECK(f.app.operation_details.find(en ? "SHA-256 esperado: " : "Expected SHA-256: ") != std::string::npos);
  f.app.targets[0].preparation_source.clear();
  { io::ofstream out(source / "xenonjklatin.xtt"); out << "complete font"; }
  Start(f.app, kImport, source); REQUIRE(f.Until([&] { return !f.app.busy; }));
  CHECK_FALSE(f.app.failed.load()); CHECK_FALSE(f.app.import_incomplete); CHECK(f.app.result == 1);
  CHECK(Inspect(f.paths, target).inputs_ok);
}
TEST_CASE("diagnostics localize content issues and keep technical detail optional", "[launcher-ui][launcher-diagnostics]") {
  struct LanguageReset { bool value = english; ~LanguageReset() { english = value; } } reset;
  Frontend f; auto target = f.TargetFixture();
  for (int i = 0; i < 20; ++i) {
    const auto name = "font-" + std::to_string(i) + ".xtt";
    target.inputs.push_back({target.game_root / fs::path(u8"componentes-á") / name, name, std::string(64, 'a')});
  }
  f.Seed(target);
  Headless headless; ui::Ui view(f.app); view.record = true; view.upload = ui::UpdateSoftTexture;
  ui::ApplyStyle(1);
  for (bool en : {false, true}) {
    english = en; InspectSelected(f.app); Command(f.app, kHome); Command(f.app, kDetails); view.diagnostic_tab = 1;
    const auto full = DiagnosticReport(f.app, DiagnosticSection::Content);
    CHECK(full.find(en ? "Missing component: " : "Falta componente: ") != std::string::npos);
    CHECK(full.find(Utf8(target.inputs.back().destination)) != std::string::npos);
    if (en) CHECK(full.find("Falta componente:") == std::string::npos);
    const auto summary = DiagnosticReport(f.app, DiagnosticSection::Content, false);
    CHECK(summary.size() < 1200);
    CHECK(summary.find(Utf8(target.game_root)) == std::string::npos);
    CHECK(summary.find("font-0.xtt") != std::string::npos);
    CHECK(summary.find("font-19.xtt") == std::string::npos);
    CHECK(summary.find(en ? "Additional pending components: 15" : "Outros componentes pendentes: 15") != std::string::npos);
    CHECK_FALSE(view.diagnostic_technical);
    for (bool technical : {false, true}) {
      view.diagnostic_technical = technical;
      headless.Frame(view, 1220, 800);
      CHECK(std::any_of(view.placed.begin(), view.placed.end(), [&](const auto& item) { return item.kind == "edit" && item.text == (technical ? full : summary); }));
      CHECK(std::any_of(view.placed.begin(), view.placed.end(), [](const auto& item) { return item.id == kCaptureCrash; }) == technical);
      if (const auto* folder = std::getenv("X360N_LAYOUT_CAPTURE")) {
        const auto path = PathFromUtf8(folder); io::create_directories(path);
        headless.Capture(path / (std::string(en ? "en" : "pt") + (technical ? "-technical.png" : "-summary.png")));
      }
    }
    view.diagnostic_technical = false;
  }
}
TEST_CASE("System Update diagnostics explain font supplements in the selected launcher language", "[launcher-ui][launcher-import-fonts]") {
  const bool en = GENERATE(false, true);
  struct LanguageReset { bool value = english; ~LanguageReset() { english = value; } } language_reset;
  english = en;
  Target target; target.label = "Dashboard"; target.label_en = "Dashboard";
  target.inputs = {{fs::path("XenonJKLatin.xtt"), "xenonjklatin.xtt", std::string(64, 'a')}};
  const std::vector<ImportIssue> issues{{fs::path("XenonJKLatin.xtt"), {}, "xenonjklatin.xtt", std::string(64, 'a'), {}, 0}};
  const auto text = ImportReport(target, issues, "missing\tXenonJKLatin.xtt\thash\tbase original correta necessária\npatch\t$flash_xenonjklatin.xttp\tbase necessária\n");
  CHECK(text.find(en ? "Required components verified: 0 / 1" : "Componentes obrigatórios verificados: 0 / 1") != std::string::npos);
  CHECK(text.find(en ? "Available in the package: font update xenonjklatin.xttp" : "Disponível no pacote: atualização de fonte xenonjklatin.xttp") != std::string::npos);
  CHECK(text.find(en ? "Fonts draw characters; they are not translations" : "Fontes desenham os caracteres; elas não são as traduções") != std::string::npos);
  CHECK(text.find(en ? "needs the .xtt base font" : "precisa da fonte base .xtt") != std::string::npos);
  CHECK(text.find(en ? "not complete yet" : "ainda não está completo") == std::string::npos);
  CHECK(text.find("base original correta necessária") == std::string::npos);
}
TEST_CASE("launcher imports local lowercase retail fonts and diagnoses renamed official patches", "[.local-launcher-import-fonts]") {
  const auto* source_value = std::getenv("X360N_TEST_FONT_SOURCE");
  const auto* patch_value = std::getenv("X360N_TEST_FONT_PATCH_SOURCE");
  REQUIRE(source_value); REQUIRE(patch_value);
  const auto source = PathFromUtf8(source_value), patches = PathFromUtf8(patch_value);
  Frontend f;
  const auto recipe = f.root / "titles/dashboard"; io::create_directories(recipe);
  { io::ofstream out(recipe / "dashboard_manifest.toml"); out << "[project]\nname='dashboard'\ngame_root='../../.local/inputs/dashboard'\n[entrypoint]\nfile_path='../../.local/inputs/dashboard/dash.xex'\n"; }
  { io::ofstream out(recipe / "preparation.toml");
    out << "label='retail import fixture'\nlimitations='import validation only'\nkind='dashboard'\nsession=true\n";
    for (const auto& asset : dash17559::kOriginalAssets) {
      if (asset.path != "dash.xex" && asset.path != "XenonJKLatin.xtt" && asset.path != "XenonCLatin.xtt") continue;
      std::string lower(asset.path); for (auto& c : lower) if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
      out << "[[files]]\npath='" << asset.path << "'\nsource_name='" << lower << "'\nsha256='" << asset.sha256 << "'\n";
    }
  }
  const auto target = ReadCatalog(f.paths).front(); f.Seed(target);
  const auto save = f.paths.local() / "user/profile/save";
  io::create_directories(save.parent_path()); { io::ofstream out(save); out << "preserved"; }
  const auto incomplete = f.root / "renamed-patches"; io::create_directory(incomplete);
  io::copy_file(source / "dash.xex", incomplete / "dash.xex");
  for (const auto* name : {"xenonjklatin.xtt", "xenonclatin.xtt"}) io::copy_file(patches / ("$flash_" + std::string(name) + "p"), incomplete / name);
  Start(f.app, kImport, incomplete); REQUIRE(f.Until([&] { return !f.app.busy; }, 60000));
  CHECK_FALSE(f.app.failed.load()); CHECK(f.app.result == 2); CHECK(f.app.import_incomplete);
  CHECK(f.app.operation_details.find("SHA-256 esperado") != std::string::npos);
  CHECK_FALSE(Inspect(f.paths, target).inputs_ok);
  Start(f.app, kImport, source); REQUIRE(f.Until([&] { return !f.app.busy; }, 60000));
  INFO(f.app.operation_details);
  CHECK_FALSE(f.app.failed.load()); CHECK(f.app.result == 1); CHECK_FALSE(f.app.import_incomplete);
  CHECK(Inspect(f.paths, target).inputs_ok); CHECK_FALSE(Inspect(f.paths, target).prepared);
  for (const auto& input : target.inputs) CHECK(DigestFile(source / input.source_name)->sha256 == input.sha256);
  const auto digest = DigestFile(save); REQUIRE(digest);
  CHECK(digest->sha256 == Sha256Hex(std::span{reinterpret_cast<const uint8_t*>("preserved"), size_t(9)}));
}
TEST_CASE("Home starts the chosen or a ready dashboard, not a stale later one", "[launcher-ui]") {
  Target ready; ready.kind = "dashboard"; ready.session = true; ready.aot = true; ready.id = "dash_17559";
  auto stale = ready; stale.id = "dash_1888";
  App app; app.targets = {ready, stale}; app.checked.resize(2);
  app.checked[0].state.prepared = app.checked[0].state.inputs_ok = true;
  app.checked[1].state.inputs_ok = true;  // registered, but its preparation is out of date
  CHECK(StatusOf(app, 0) == Row::Ready);
  CHECK(StatusOf(app, 1) == Row::Imported);
  CHECK(ConsoleDashboard(app, 1) == 0);
  // The dashboard the user picked on the Dashboard page wins, ready or not.
  app.console_dashboard = "dash_1888";
  CHECK(ConsoleDashboard(app, 0) == 1);
}
TEST_CASE("a prepared game offers to start the console, whose My Games opens it", "[launcher-ui]") {
  const bool en = GENERATE(false, true);
  english = en;
  Frontend f;
  auto game = f.TargetFixture(); game.kind = "game"; game.session = false;
  f.Seed(game); f.app.home = false; f.app.games = true;
  auto& inspection = f.app.checked[0].state;
  inspection.verification_pending = false;
  inspection.prepared = inspection.inputs_ok = true;
  InspectSelected(f.app);
  CHECK(f.app.next_action == kStartConsole);
  CHECK(f.app.primary_label == (en ? "Start Xbox 360" : "Iniciar Xbox 360"));
  CHECK(Enabled(f.app, kPrimary));
  CHECK(f.app.status.find("My Games") != std::string::npos);
  CHECK_FALSE(fs::exists(f.root / "child-started.txt"));
  english = false;
}
TEST_CASE("a multi-disc game is one game on Home and in the library", "[launcher-ui]") {
  Target first; first.kind = "game"; first.catalogued = true; first.id = first.catalog_id = "disc-1";
  first.title_id = "4D53084D"; first.disc_number = 1; first.disc_count = 2;
  auto second = first; second.id = second.catalog_id = "disc-2"; second.disc_number = 2;
  auto other = first; other.id = other.catalog_id = "other"; other.title_id = "12345678";
  App app; app.targets = {first, second, other}; app.checked.resize(3);
  for (auto& checked : app.checked) checked.added = true;
  CHECK(ListedGame(app, 0));
  CHECK_FALSE(ListedGame(app, 1));
  CHECK(ListedGame(app, 2));
  CHECK(DiscsOf(app, first).imported == std::vector<unsigned>{1, 2});
  CHECK(DiscsOf(app, first).missing.empty());
  CHECK(DiscSummary(DiscsOf(app, first)) == "2 discos");
  CHECK(DiscSummary(DiscsOf(app, other)) == "1 de 2 discos");
  CHECK(DiscsOf(app, other).missing == std::vector<unsigned>{2});
  auto single = other; single.id = "single"; single.title_id = "11111111"; single.disc_count = 1;
  CHECK(DiscsOf(app, single).count == 0);
  // Without its first disc, the later disc is the game.
  app.checked[0].added = false; app.targets.erase(app.targets.begin()); app.checked.erase(app.checked.begin());
  CHECK(ListedGame(app, 0));
}
