// ReXApp teardown after a successful setup, and after a failed one.
//
// dash_17559 with patches 0001-0003 (docs/dashboard.md §0.7 B): ReXApp::OnDestroy
// destroyed the window (window_.reset()) before the runtime. The mouse/keyboard driver,
// attached to the window after a successful setup (rex_app.cpp, AttachWindow), used
// it from ~MnkInputDriver (DetachFromWindow) during Runtime::Shutdown: access
// violation under a debugger, STATUS_HEAP_CORRUPTION without one. The SDL window is
// destroyed without OnClosing to its listeners, so the driver never learnt of it.
// patches/rexglue-sdk/0004 shuts the runtime down while the window still exists,
// after the drawers made from its graphics device are released and the presenter is
// detached from the window, and destroys the window last.
//
// The probe (tests/shutdown_probe) runs a synthetic XEX whose entry point returns at
// once; the app quits by itself, as the dashboard did. The failed-setup case keeps the
// path of patch 0002 covered through the real ReXApp.
#include <catch2/catch_test_macros.hpp>

#include <windows.h>

#include <filesystem>
#include <chrono>
#include <functional>
#include <rex/utility.h>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "synthetic_xex.h"
#include "session_window.h"
#include "child_process.h"

using namespace x360n::test;

namespace {

namespace fs = std::filesystem;

struct ProbeResult {
  bool finished = false;  // ended by itself before the timeout
  DWORD exit_code = 0;
  std::string log;
};

ProbeResult RunProbe(const Workdir& w, const std::wstring& extra_args, const fs::path& game = {},
                     const std::function<void()>& on_tick = {}) {
  const fs::path probe = fs::path(X360N_SHUTDOWN_PROBE).make_preferred();
  REQUIRE(fs::is_regular_file(probe));
  const fs::path log = w.dir / "probe.log";
  // Reuse the supervisor's debugger for native callback/teardown failures.
  x360n::ProcessSpec spec;
  spec.exe = probe; spec.working_dir = w.dir;
  spec.stdout_file = w.dir / "stdout.log"; spec.stderr_file = w.dir / "stderr.log";
  spec.timeout = std::chrono::seconds(60); spec.capture_crash = extra_args.find(L"--ui.sdl.parent_window=") != std::wstring::npos;
  spec.on_tick = on_tick;
  spec.args = {"--title.game_root=" + (game.empty() ? w.dir / "game" : game).string(),
               "--app.user_root=" + (w.dir / "user").string(),
               "--app.log_root=" + w.dir.string(), "--log.file_name=" + log.string(), "--log.level=debug", "--ui.fullscreen=false", "--app.config_file="};
  std::wistringstream extras(extra_args);
  for (std::wstring arg; extras >> arg;) spec.args.emplace_back(arg.begin(), arg.end());
  const auto child = x360n::RunProcess(spec);
  REQUIRE(child.launched);
  ProbeResult r;
  r.finished = !child.timed_out;
  r.exit_code = child.exit_code;
  std::ifstream in(log);
  std::stringstream ss;
  ss << in.rdbuf();
  r.log = ss.str();
  for (const auto& frame : child.crash.frames) r.log += "\n" + frame;
  return r;
}

bool Contains(const std::string& s, const char* what) {
  return s.find(what) != std::string::npos;
}

void PrepareGameRoot(const Workdir& w) {
  fs::create_directories(w.dir / "game");
  fs::create_directories(w.dir / "user");
  std::vector<Placed> placed;
  const auto xex = BuildXex({}, &placed, 0, Entry::kReturnZero);
  std::ofstream(w.dir / "game" / "default.xex", std::ios::binary)
      .write(reinterpret_cast<const char*>(xex.data()), std::streamsize(xex.size()));
}

}  // namespace

TEST_CASE("ReXApp shuts down cleanly when the guest returns after a successful setup",
          "[sdk][app]") {
  Workdir w("x360n_app_shutdown_test", "exit");
  PrepareGameRoot(w);

  SECTION("without a GPU plugin (window and input)") {
    const auto r = RunProbe(w, L"--gpu.driver=none");
    INFO("exit code 0x" << std::hex << r.exit_code);
    REQUIRE(r.finished);
    CHECK(Contains(r.log, "Execution complete"));  // the guest entry point ran and returned
    CHECK_FALSE(Contains(r.log, "Runtime setup failed"));
    CHECK(r.exit_code == 0);
  }

  SECTION("with the xenos GPU plugin (D3D12 device, presenter, drawers)") {
    const auto r = RunProbe(w, L"--gpu.driver=d3d12");
    INFO("exit code 0x" << std::hex << r.exit_code);
    REQUIRE(r.finished);
    CHECK(Contains(r.log, "Execution complete"));
    CHECK_FALSE(Contains(r.log, "Runtime setup failed"));
    CHECK(r.exit_code == 0);
  }
}

TEST_CASE("ReXApp shuts down cleanly after a failed Runtime::Setup", "[sdk][app]") {
  Workdir w("x360n_app_shutdown_test", "setup_failure");
  PrepareGameRoot(w);
  const auto r = RunProbe(w, L"--gpu.driver=d3d12 --x360n_probe_fail_setup=true");
  INFO("exit code 0x" << std::hex << r.exit_code);
  REQUIRE(r.finished);
  CHECK(Contains(r.log, "Runtime setup failed"));
  CHECK_FALSE(Contains(r.log, "Execution complete"));
  CHECK(r.exit_code == EXIT_FAILURE);  // OnInitialize failed; no unhandled exception
}

TEST_CASE("title surfaces reuse a persistent host window across guest exits", "[sdk][app][parent-window]") {
  x360n::SessionWindow host(false);
  const auto handle = host.handle();
  for (unsigned i = 0; i < 2; ++i) {
    Workdir w("x360n_parent_window", std::to_string(i).c_str());
    PrepareGameRoot(w);
    const auto parent = host.parent_argument();
    const auto r = RunProbe(w, L"--gpu.driver=d3d12 " + std::wstring(parent.begin(), parent.end()));
    INFO(r.log);
    REQUIRE(r.finished);
    CHECK(r.exit_code == 0);
    CHECK(Contains(r.log, "parent_window attached:"));
    CHECK(Contains(r.log, "Execution complete"));
    CHECK(IsWindow(reinterpret_cast<HWND>(handle)));
    CHECK_FALSE(host.closed());
    CHECK(host.attached_count() == i + 1);
  }
}

TEST_CASE("embedded SDL surface recognizes actual keyboard focus and releases it", "[sdk][app][child-focus]") {
  x360n::SessionWindow host;
  Workdir w("x360n_child_focus", "native");
  PrepareGameRoot(w);
  const auto r = RunProbe(w, L"--x360n_probe_child_focus=true --ui.sdl.parent_window=" +
                            std::to_wstring(host.handle()));
  INFO(r.log);
  REQUIRE(r.finished);
  CHECK(r.exit_code == 0);
  if (Contains(r.log, "child-focus foreground root=false")) {
    SKIP("Windows denied foreground activation; focus integration requires an interactive foreground session");
  }
  CHECK(Contains(r.log, "child-focus gain: native=true, sdk=true"));
  CHECK(Contains(r.log, "child-focus loss: native=true, sdk=true"));
  CHECK(Contains(r.log, "child-focus regain: native=true, sdk=true"));
}

TEST_CASE("embedded title focus never blocks the platform while the title UI is busy",
          "[sdk][app][parent-focus-responsive]") {
  x360n::SessionWindow host(false);
  Workdir w("x360n_focus_busy", "native");
  PrepareGameRoot(w);
  const auto name = L"x360n-focus-" + std::to_wstring(GetCurrentProcessId()) + L"-" +
                    std::to_wstring(std::chrono::steady_clock::now().time_since_epoch().count());
  const auto ready = CreateEventW(nullptr, TRUE, FALSE, (name + L"-ready").c_str());
  const auto release = CreateEventW(nullptr, TRUE, FALSE, (name + L"-release").c_str());
  rex::ScopeGuard close([&] { if (ready) CloseHandle(ready); if (release) { SetEvent(release); CloseHandle(release); } });
  REQUIRE(ready);
  REQUIRE(release);
  const auto parent = host.parent_argument();
  bool tested = false, foreground = false, responsive = false;
  std::chrono::milliseconds elapsed{};
  const auto r = RunProbe(w, L"--gpu.driver=none " + std::wstring(parent.begin(), parent.end()) +
      L" --x360n_probe_focus_ready=" + name + L"-ready --x360n_probe_focus_release=" + name + L"-release", {}, [&] {
    if (tested || WaitForSingleObject(ready, 0) != WAIT_OBJECT_0) return;
    tested = true;
    const auto window = reinterpret_cast<HWND>(host.handle());
    const auto start = std::chrono::steady_clock::now();
    ShowWindowAsync(window, SW_SHOW);
    SetForegroundWindow(window);
    foreground = GetForegroundWindow() == window;
    if (foreground) {
      DWORD_PTR result = 0;
      responsive = SendMessageTimeoutW(window, WM_APP + 0x361, 0, 0,
          SMTO_ABORTIFHUNG | SMTO_BLOCK, 250, &result) != 0;
    }
    elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start);
    SetEvent(release);
  });
  INFO(r.log);
  REQUIRE(tested);
  if (!foreground) SKIP("Windows denied foreground activation; focus integration requires an interactive foreground session");
  CHECK(responsive);
  CHECK(elapsed < std::chrono::seconds(1));
  CHECK(r.finished);
  CHECK(r.exit_code == 0);
}

// Patch 0255: ReXApp checked --game_data_root and the entry XEX by their
// ordinary names before the runtime (patch 0252) took the host form. From an
// installation deep enough for x360n's alias, the 17559 dashboard stopped at
// "--game_data_root does not exist" behind a modal message box.
TEST_CASE("ReXApp starts a guest whose game root is beyond MAX_PATH", "[sdk][app][long-path]") {
  Workdir w("x360n_app_shutdown_test", "long_game_root");
  const auto host = [](const fs::path& path) { return fs::path(L"\\\\?\\" + fs::absolute(path).native()); };
  auto game = w.dir;
  while (game.native().size() < 300) REQUIRE(fs::create_directory(host(game /= std::string(40, 'g'))));
  fs::create_directories(w.dir / "user");
  std::vector<Placed> placed;
  const auto xex = BuildXex({}, &placed, 0, Entry::kReturnZero);
  std::ofstream(host(game / "default.xex"), std::ios::binary)
      .write(reinterpret_cast<const char*>(xex.data()), std::streamsize(xex.size()));
  const auto r = RunProbe(w, L"--gpu.driver=none", game);
  std::error_code ec;
  fs::remove_all(host(w.dir / std::string(40, 'g')), ec);
  INFO(r.log);
  REQUIRE(r.finished);
  CHECK_FALSE(Contains(r.log, "--game_data_root does not exist"));
  CHECK_FALSE(Contains(r.log, "Entrypoint XEX not found"));
  CHECK(Contains(r.log, "Execution complete"));
  CHECK(r.exit_code == 0);
}
