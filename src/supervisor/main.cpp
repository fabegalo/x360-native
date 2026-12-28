#include <print>
// x360n: development supervisor for x360-native.
//
// This is a developer tool, not a dashboard and not a game launcher UI.
//   doctor    verify toolchain, pinned SDK revision and SDK tools
//   identify  hash a file and read XEX2 header identity
//   run       launch a build output with timeout, logs and a JSON report
#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <memory>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>
#include <csignal>

#include <CLI/CLI.hpp>
#include <chrono>
#include <format>
#include <nlohmann/json.hpp>

#include "paths.h"
#include "preparation.h"
#include "child_process.h"
#include "report.h"
#include "sha256.h"
#include "xex_identity.h"
#include "session_profile.h"
#include "renderer_settings.h"
#include "console_settings.h"
#include "license_settings.h"
#include "session_progress.h"
#include "session_window.h"
#include "action_trace.h"
#include "digest_batch.h"
#include "launch_preflight.h"
#include "catalog.h"
#include "update.h"
#include "session_notification.h"
#include "workspace_lease.h"
#include "host_platform.h"
#include "aot_pipeline.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#endif

namespace fs = std::filesystem;
using namespace x360n;

namespace {
volatile std::sig_atomic_t stop_requested=0;
void StopSignal(int) { stop_requested=1; }

// Exit codes (documented in README.md).
constexpr int kExitOk = 0;
constexpr int kExitFailed = 1;
constexpr int kExitTimeout = 2;
constexpr int kExitUsage = 3;

fs::path SelfPath() {
  return CurrentExecutablePath();
}

std::optional<fs::path> FindOnPath(const std::wstring& name) {
  auto tool = std::string(name.begin(), name.end());
  if (tool.ends_with(".exe")) tool.resize(tool.size() - 4);
  try { return FindHostTool(tool); } catch (...) { return std::nullopt; }
}

std::string ReadText(const fs::path& p) {
  io::ifstream in(p, std::ios::binary);
  std::stringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

std::string FirstLine(const std::string& s) {
  std::string line = s.substr(0, s.find('\n'));
  while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
  return line;
}

std::string Trim(std::string s) {
  while (!s.empty() && (s.back() == '\r' || s.back() == '\n' || s.back() == ' ')) s.pop_back();
  return s;
}

struct Captured {
  bool ok = false;  // launched and exited 0
  uint32_t exit_code = 0;
  std::string out, err, error;
};

uint32_t ProcessId() {
  return CurrentProcessId();
}

// Runs a short helper command and captures its output (doctor, git queries).
// Per-process directory: concurrent x360n invocations must not share files.
Captured Capture(const ProjectPaths& p, const fs::path& exe, std::vector<std::string> args) {
  fs::path tmp = p.local() / "tmp" / std::format("capture-{}", ProcessId());
  std::error_code ec;
  io::create_directories(tmp, ec);
  ProcessSpec spec{exe, std::move(args), {}, tmp / "out.txt", tmp / "err.txt",
                   std::chrono::seconds(60)};
  spec.no_console = true;  // Helper output is captured; no auxiliary console.
  auto r = RunProcess(spec);
  Captured c;
  if (!r.launched) {
    c.error = r.launch_error;
    return c;
  }
  c.exit_code = r.exit_code;
  c.ok = !r.timed_out && r.exit_code == 0;
  c.out = ReadText(spec.stdout_file);
  c.err = ReadText(spec.stderr_file);
  if (r.timed_out) c.error = "timed out";
  io::remove_all(tmp, ec);
  return c;
}

std::string ConfigPostfix(const std::string& config) {
  // Mirrors CMAKE_DEBUG_POSTFIX / CMAKE_RELWITHDEBINFO_POSTFIX in the SDK.
  if (config == "Debug") return "d";
  if (config == "RelWithDebInfo") return "rd";
  return "";
}

fs::path RexglueExe(const ProjectPaths& p, const std::string& config) {
#ifdef _WIN32
  const std::string os="win";
#elif defined(__APPLE__)
  const std::string os="mac";
#else
  const std::string os="linux";
#endif
  const auto sdk_host=os+(HostPlatform().ends_with("-x64") ? "-amd64" : "-arm64");
  const auto directory=HostPlatform()=="windows-x64" ? "win-amd64" : HostPlatform();
  return p.build()/directory/"rexglue-sdk/out"/sdk_host/config/("rexglue"+ConfigPostfix(config)+ExecutableSuffix());
}

std::optional<std::string> GitHead(const ProjectPaths& p, const fs::path& repo) {
  auto git = FindOnPath(L"git.exe");
  if (!git) return std::nullopt;
  auto c = Capture(p, *git, {"-C", PathUtf8(repo), "rev-parse", "HEAD"});
  if (!c.ok) return std::nullopt;
  return Trim(c.out);
}

//---------------------------------------------------------------------------
// doctor
//---------------------------------------------------------------------------

int Doctor(const ProjectPaths& p, const std::string& config, const fs::path& sdk_override={},
           const fs::path& compiler_override={}, const fs::path& tool_override={}) {
  int fails = 0, warns = 0;
  auto ok = [](const std::string& m) { std::print("[ OK ] {}\n", m); };
  auto warn = [&](const std::string& m) { ++warns; std::print("[WARN] {}\n", m); };
  auto fail = [&](const std::string& m) { ++fails; std::print("[FAIL] {}\n", m); };

  std::print("x360n doctor  (root: {}, config: {})\n", PathUtf8(p.root), config);
  const auto sdk=sdk_override.empty() ? p.sdk() : fs::absolute(sdk_override);

  // Pinned SDK revision.
  auto git = FindOnPath(L"git.exe");
  if (!git) {
    fail("git not found on PATH");
  } else {
    auto head = GitHead(p, sdk);
    if (!head) {
      fail("cannot read external/rexglue-sdk HEAD (run: git submodule update --init --recursive)");
    } else if (*head != X360N_SDK_COMMIT_LOCKED) {
      fail(std::format("ReXGlue SDK at {} but deps.lock.json pins {} ({})", *head,
                       X360N_SDK_COMMIT_LOCKED, X360N_SDK_TAG_LOCKED));
    } else {
      ok(std::format("ReXGlue SDK at pinned {} ({})", *head, X360N_SDK_TAG_LOCKED));
    }
    auto st = Capture(p, *git, {"-C", PathUtf8(sdk), "status", "--porcelain", "--ignore-submodules=none"});
    if (st.ok) {
      std::istringstream lines(st.out);
      std::string line;
      bool clean = true;
      while (std::getline(lines, line)) {
        line = Trim(line);
        if (line.empty()) continue;
        clean = false;
        if (line.find("thirdparty/libmspack") != std::string::npos) {
          warn("SDK working tree: " + line +
               " (expected: symlinks materialized by scripts/setup/materialize-symlinks.ps1)");
        } else {
          warn("SDK working tree modified: " + line);
        }
      }
      if (clean) ok("SDK working tree clean");
    }
  }

  // Toolchain.
  fs::path clang=compiler_override;
  if (clang.empty()) {
#ifdef _WIN32
    // windows-x64 keeps its historical directory; other hosts name their platform.
    clang=p.local()/"toolchains"/(HostPlatform()=="windows-x64" ? std::string("llvm-" X360N_LLVM_VERSION_LOCKED)
                                                                : "llvm-" X360N_LLVM_VERSION_LOCKED "-"+HostPlatform())/"bin/clang++.exe";
#else
    clang=p.local()/"toolchains"/("llvm-" X360N_LLVM_VERSION_LOCKED "-"+HostPlatform())/"bin/clang++";
    if (!io::is_regular_file(clang)) { try { clang=FindHostTool("clang++"); } catch (...) {} }
#endif
  }
  if (!io::exists(clang)) {
    fail("pinned native clang++ missing at " + PathUtf8(clang) + " (provide --cxx or install the pinned toolchain)");
  } else {
    auto c = Capture(p, clang, {"--version"});
    std::string want = "clang version " X360N_LLVM_VERSION_LOCKED;
    if (c.ok && FirstLine(c.out).find(want) != std::string::npos) {
      ok(FirstLine(c.out));
    } else {
      fail(std::format("clang++ --version did not report '{}': {}", want, FirstLine(c.out + c.error)));
    }
  }
#ifdef _WIN32
  fs::path vswhere = fs::path(L"C:\\Program Files (x86)\\Microsoft Visual Studio\\Installer\\vswhere.exe");
  wchar_t pf[MAX_PATH];
  DWORD pf_len = GetEnvironmentVariableW(L"ProgramFiles(x86)", pf, MAX_PATH);
  if (pf_len > 0 && pf_len < MAX_PATH) {
    vswhere = fs::path(pf) / "Microsoft Visual Studio" / "Installer" / "vswhere.exe";
  }
  if (!io::exists(vswhere)) {
    fail("vswhere.exe not found: install Visual Studio 2022 Build Tools with the C++ workload");
  } else {
    // The same native MSVC component as scripts/devshell.cmd.
    const bool arm64 = HostPlatform() == "windows-arm64";
    const std::string tools = arm64 ? "ARM64" : "x64";
    auto c = Capture(p, vswhere, {"-latest", "-products", "*", "-requires",
                                  arm64 ? "Microsoft.VisualStudio.Component.VC.Tools.ARM64"
                                        : "Microsoft.VisualStudio.Component.VC.Tools.x86.x64",
                                  "-property", "catalog_productDisplayVersion"});
    if (c.ok && !Trim(c.out).empty()) {
      ok("MSVC " + tools + " tools present (Visual Studio " + Trim(c.out) + ")");
    } else {
      fail("no Visual Studio instance with MSVC " + tools + " tools");
    }
  }
#endif

  // SDK tools built from the pinned revision.
  fs::path rexglue = tool_override.empty() ? RexglueExe(p, config) : tool_override;
  if (!io::exists(rexglue)) {
    fail("rexglue CLI not built: " + PathUtf8(rexglue) + "; provide --rexglue for a verified SDK preparation generation");
  } else {
    auto c = Capture(p, rexglue, {"--version"});
    std::string v = FirstLine(c.out + c.err);
    if (!c.ok) {
      fail(std::format("rexglue --version failed ({}): {}", DescribeExitCode(c.exit_code), v));
    } else if (v.find("dev.unknown") != std::string::npos) {
      warn("rexglue --version reports '" + v +
           "': the SDK checkout has no reachable release tag (a clone without tags); the "
           "real pin is " X360N_SDK_TAG_LOCKED);
    } else {
      ok("rexglue --version: " + v);
    }
  }
  fs::path as = sdk / "tools" / "binutils" / ("powerpc-none-elf-as"+ExecutableSuffix());
  if (!io::exists(as)) {
    fail("PowerPC assembler missing: " + PathUtf8(as));
  } else {
    auto c = Capture(p, as, {"--version"});
    if (c.ok) ok("PowerPC binutils: " + FirstLine(c.out));
    else fail("powerpc-none-elf-as --version failed: " + FirstLine(c.out + c.err + c.error));
  }

#ifdef _WIN32
  // Symlink capability decides whether submodule symlinks need materializing.
  fs::path probe_dir = p.local() / "tmp" / std::format("symlink-probe-{}", ProcessId());
  std::error_code ec;
  io::create_directories(probe_dir, ec);
  fs::path link = probe_dir / "link";
  fs::path target = probe_dir / "target";
  { io::ofstream(target) << "x"; }
  io::remove(link, ec);
  if (CreateSymbolicLinkW(link.c_str(), target.c_str(), SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE)) {
    ok("this account can create symlinks");
    io::remove(link, ec);
  } else {
    warn("this account cannot create symlinks (Developer Mode off, not elevated): git checks "
         "symlinks out as text files");
  }
  io::remove_all(probe_dir, ec);
#endif

  // Local directories.
  for (auto& [name, dir] : {std::pair{"inputs", p.inputs()}, std::pair{"runs", p.runs()}}) {
    if (io::is_directory(dir)) ok(std::format(".local/{} exists", name));
    else warn(std::format(".local/{} does not exist yet ({})", name, PathUtf8(dir)));
  }

  std::print("\n{} failure(s), {} warning(s)\n", fails, warns);
  return fails ? kExitFailed : kExitOk;
}

//---------------------------------------------------------------------------
// identify
//---------------------------------------------------------------------------

int Identify(const fs::path& file, bool json) {
  std::error_code ec;
  if (!io::is_regular_file(file, ec)) {
    std::print(stderr, "identify: not a regular file: {}\n", PathUtf8(file));
    return kExitUsage;
  }
  auto digest = DigestFile(file);
  if (!digest) {
    std::print(stderr, "identify: cannot read {}\n", PathUtf8(file));
    return kExitFailed;
  }

  // Read just the header block. 64 MiB is far above any real XEX header.
  constexpr uint64_t kMaxHeader = 64ull << 20;
  io::ifstream in(file, std::ios::binary);
  std::vector<uint8_t> head(size_t(std::min<uint64_t>(digest->size, 0x18)));
  in.read(reinterpret_cast<char*>(head.data()), std::streamsize(head.size()));
  bool is_xex = head.size() >= 4 && head[0] == 'X' && head[1] == 'E' && head[2] == 'X' && head[3] == '2';
  XexParseResult parsed;
  if (is_xex && head.size() >= 0x18) {
    uint64_t hsize = (uint64_t(head[8]) << 24) | (uint64_t(head[9]) << 16) | (uint64_t(head[10]) << 8) | head[11];
    uint64_t want = std::min({hsize, digest->size, kMaxHeader});
    head.resize(size_t(std::max<uint64_t>(want, 0x18)));
    in.seekg(0);
    in.read(reinterpret_cast<char*>(head.data()), std::streamsize(head.size()));
    head.resize(size_t(in.gcount()));
  }
  // Every file is classified (XEX2 / XEX1 / other XEX variant / invalid); only
  // XEX2 is read.
  parsed = ParseXexIdentity(head);
  const XexIdentity* id = parsed.identity ? &*parsed.identity : nullptr;

  if (json) {
    JsonWriter w;
    w.BeginObject();
    w.Number("schema_version", 1);
    w.String("path", PathUtf8(fs::absolute(file)));
    w.Number("size", int64_t(digest->size));
    w.String("sha256", digest->sha256);
    // "xex2" | "xex1" | "xex-variant" | "invalid"
    w.String("format", parsed.format == XexFormat::kXex2   ? "xex2"
                       : parsed.format == XexFormat::kXex1 ? "xex1"
                       : parsed.format == XexFormat::kXexOtherVariant ? "xex-variant"
                                                                      : "invalid");
    w.String("signature", parsed.signature);
    if (!id) w.String("error", parsed.error);
    if (id) {
      w.BeginObject("xex");
      w.String("module_flags", std::format("0x{:08X}", id->module_flags));
      std::string flags;
      for (auto& f : DescribeModuleFlags(id->module_flags)) flags += (flags.empty() ? "" : ",") + f;
      w.String("module_flag_names", flags);
      if (id->has_execution_info) {
        w.String("title_id", std::format("{:08X}", id->title_id));
        w.String("media_id", std::format("{:08X}", id->media_id));
        w.String("version", id->version.ToString());
        w.String("base_version", id->base_version.ToString());
        w.Number("disc_number", id->disc_number);
        w.Number("disc_count", id->disc_count);
        w.String("savegame_id", std::format("{:08X}", id->savegame_id));
        w.Bool("is_dashboard_title_id", IsDashboardTitleId(id->title_id));
      } else {
        w.Null("title_id");
      }
      if (id->original_pe_name) w.String("original_pe_name", *id->original_pe_name);
      if (id->entry_point) w.String("entry_point", std::format("0x{:08X}", *id->entry_point));
      if (id->image_base) w.String("image_base", std::format("0x{:08X}", *id->image_base));
      if (id->encryption_type) w.Number("encryption_type", *id->encryption_type);
      if (id->compression_type) w.Number("compression_type", *id->compression_type);
      if (id->image_size) w.String("image_size", std::format("0x{:X}", *id->image_size));
      if (id->load_address) w.String("load_address", std::format("0x{:08X}", *id->load_address));
      if (id->region) w.String("region", std::format("0x{:08X}", *id->region));
      w.BeginArray("imports");
      for (auto& lib : id->imports) {
        w.BeginObject();
        w.String("name", lib.name);
        w.String("version", lib.version.ToString());
        w.String("version_min", lib.version_min.ToString());
        w.Number("table_entries", lib.table_entries);
        w.EndObject();
      }
      w.EndArray();
      w.BeginArray("warnings");
      for (auto& msg : id->warnings) w.String({}, msg);
      w.EndArray();
      w.EndObject();
    }
    w.EndObject();
    std::cout << w.Take();
  } else {
    std::print("file          {}\nsize          {} bytes\nsha256        {}\nformat        {}\n",
               PathUtf8(fs::absolute(file)), digest->size, digest->sha256,
               XexFormatName(parsed.format));
    if (!id) std::print("error         {}\n", parsed.error);
    if (id) {
      std::string flags;
      for (auto& f : DescribeModuleFlags(id->module_flags)) flags += (flags.empty() ? "" : ", ") + f;
      std::print("module_flags  0x{:08X} ({})\n", id->module_flags, flags);
      if (id->has_execution_info) {
        std::print("title_id      {:08X}{}\n", id->title_id,
                   IsDashboardTitleId(id->title_id) ? "  (dashboard title id)" : "");
        std::print("media_id      {:08X}\nversion       {} (base {})\ndisc          {}/{}\n",
                   id->media_id, id->version.ToString(), id->base_version.ToString(),
                   id->disc_number, id->disc_count);
      } else {
        std::print("title_id      (no execution info header)\n");
      }
      if (id->original_pe_name) std::print("original_pe   {}\n", *id->original_pe_name);
      if (id->entry_point) std::print("entry_point   0x{:08X}\n", *id->entry_point);
      if (id->image_base) std::print("image_base    0x{:08X}\n", *id->image_base);
      if (id->encryption_type)
        std::print("file_format   encryption={} compression={}\n", *id->encryption_type,
                   id->compression_type.value_or(0));
      for (auto& lib : id->imports)
        std::print("import        {} {} (min {}), {} table entries\n", lib.name,
                   lib.version.ToString(), lib.version_min.ToString(), lib.table_entries);
      for (auto& w : id->warnings) std::print("warning       {}\n", w);
    }
  }
  return (is_xex && !id) ? kExitFailed : kExitOk;
}

//---------------------------------------------------------------------------
// run
//---------------------------------------------------------------------------

std::string UtcStamp() {
  auto now = std::chrono::system_clock::now();
  return std::format("{:%Y%m%dT%H%M%SZ}", std::chrono::floor<std::chrono::seconds>(now));
}

int Run(const ProjectPaths& p, const fs::path& exe_in, std::vector<std::string> args,
        std::string label, int timeout_s, bool rex_log, bool crash_stack,
        fs::path* handoff = nullptr, SessionWindow* window = nullptr,
        ProcessResult* session_child = nullptr,
        std::unique_ptr<DigestBatch> verification = {},
        ReceiptScope receipt = ReceiptScope::Full) {
  ActionTrace trace("supervisor.run");
  if (!verification) verification = std::make_unique<DigestBatch>();
  fs::path exe = fs::absolute(exe_in);
  if (auto why = CheckPreparedLaunch(p, exe, receipt)) {
    std::print(stderr, "run: {}\n", *why);
    return kExitUsage;
  }
  if (auto why = CheckLaunchable(p, exe)) {
    std::print(stderr, "run: {}\n", *why);
    return kExitUsage;
  }
  if (label.empty()) {
    label = PathUtf8(exe.stem());
    for (char& c : label)
      if (!std::isalnum(static_cast<unsigned char>(c)) && c != '-' && c != '_') c = '_';
  }
  if (!IsSafeLabel(label)) {
    std::print(stderr, "run: label must be 1-64 chars of [A-Za-z0-9._-]\n");
    return kExitUsage;
  }

  std::string started = UtcStamp();
  std::error_code ec;
  const fs::path dir = CreateRunDirectory(p.runs(), started, label, ec);
  if (ec) {
    std::print(stderr, "run: cannot create run in {}: {}\n", PathUtf8(p.runs()), ec.message());
    return kExitUsage;
  }

  // ReXGlue apps built as WIN32 GUI programs log to a file, not to stdout:
  // --rex-log points log.file_name into the run directory so it is kept
  // and scanned like the captured streams.
  fs::path rex_log_file = dir / "rex.log";
  if (rex_log) args.insert(args.begin(), "--log.file_name=" + PathUtf8(rex_log_file));
  // Manual startup diagnostics only; no title is launched by enabling this.
  // Reuse the pinned runtime's first-swap CSV, in this transition's own run dir.
  const char* startup_metrics = std::getenv("X360N_STARTUP_METRICS");
  if (startup_metrics && std::string_view(startup_metrics) == "1") {
    std::erase_if(args, [](const auto& arg) { return arg.starts_with("--perf_counters=") || arg.starts_with("--perf_log_csv=") ||
          arg.starts_with("--perf.counters=") || arg.starts_with("--perf.log_csv="); });
    args.push_back("--perf.counters=true");
    args.push_back("--perf.log_csv=" + PathUtf8(dir / "startup.csv"));
  }
  if (handoff) {
    *handoff = dir / "handoff.bin";
    // Refuse stale records, including a same-second reused run label.
    if (io::exists(*handoff)) return kExitUsage;
    args.push_back("--x360n_handoff_out=" + PathUtf8(*handoff));
  }
  if (window) args.push_back(window->parent_argument());
  // Legacy wrapping keys are local user material, excluded from source payloads.
  // Use the same explicit local file as apply-patch; never embed its contents.
  const char* selected_keys = std::getenv("X360N_XEX_KEYS");
  if ((!selected_keys || !*selected_keys) &&
      io::is_regular_file(p.root / ".local/keys/xex-keys.txt") &&
      std::none_of(args.begin(), args.end(), [](const auto& arg) { return arg.starts_with("--xex.keys_file"); }))
    args.push_back("--xex.keys_file=" + PathUtf8(p.root / ".local/keys/xex-keys.txt"));
  // Kernel RSA public keys (XeKeysVerifyRSASignature) are local user material too.
  const char* selected_rsa = std::getenv("X360N_RSA_KEYS");
  if ((!selected_rsa || !*selected_rsa) &&
      io::is_regular_file(p.root / ".local/keys/rsa-public-keys.txt") &&
      std::none_of(args.begin(), args.end(), [](const auto& arg) { return arg.starts_with("--runtime.xekeys_rsa_public_file"); }))
    args.push_back("--runtime.xekeys_rsa_public_file=" + PathUtf8(p.root / ".local/keys/rsa-public-keys.txt"));

  auto exe_digest = DigestFile(exe);
  std::vector<std::pair<fs::path, std::optional<FileDigest>>> dll_digests;
  {
    std::error_code ec;
    for (const auto& file : io::directory_iterator(exe.parent_path(), ec)) {
      if (file.is_regular_file() && IsNativeModule(file.path())) dll_digests.emplace_back(file.path(), DigestFile(file.path()));
    }
    std::sort(dll_digests.begin(), dll_digests.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
  }
  // Retain identities for reporting, but release verification handles before
  // runtime. Every subsequent title transition authenticates a fresh batch.
  verification.reset();
  // The child runs in its executable's directory: relative paths in its
  // arguments resolve there, not in the caller's directory.
  ProcessSpec spec{exe, args, exe.parent_path(), dir / "stdout.log", dir / "stderr.log",
                   std::chrono::seconds(timeout_s)};
  spec.capture_crash = crash_stack;
  spec.no_console = true;  // Keep the title GUI, with logs in the run directory.
#ifndef _WIN32
  spec.should_cancel=[] { return stop_requested!=0; };
#endif
  if (window) spec.cancel_event = window->close_event();
  std::print("run: {} (working dir {}) -> {}\n", PathUtf8(exe), PathUtf8(spec.working_dir),
             PathUtf8(dir));
  ProcessResult standalone;
  auto& r = session_child ? *session_child : standalone;
  r = RunProcess(spec);
  ActionTrace::Event("session.child.exited");

  LogScan scan;
  if (r.launched) {
    std::vector<fs::path> scanned{spec.stdout_file, spec.stderr_file};
    if (rex_log) scanned.push_back(rex_log_file);
    for (const auto& f : scanned) scan.Merge(ScanLog(f));
  }
  auto sdk_head = GitHead(p, p.sdk());
  auto repo_head = GitHead(p, p.root);

  JsonWriter w;
  w.BeginObject();
  w.Number("schema_version", 1);
  w.String("note", "Process-level record only. It does not establish title or dashboard compatibility.");
  w.BeginObject("supervisor");
  w.String("version", X360N_VERSION);
  w.String("build_config", X360N_BUILD_CONFIG);
  w.EndObject();
  w.BeginObject("revisions");
  if (repo_head) w.String("project_commit", *repo_head); else w.Null("project_commit");
  w.String("sdk_commit_locked", X360N_SDK_COMMIT_LOCKED);
  if (sdk_head) w.String("sdk_commit", *sdk_head); else w.Null("sdk_commit");
  w.String("sdk_tag_locked", X360N_SDK_TAG_LOCKED);
  w.EndObject();
  w.BeginObject("target");
  w.String("label", label);
  w.String("exe", PathUtf8(exe));
  if (exe_digest) {
    w.String("exe_sha256", exe_digest->sha256);
    w.Number("exe_size", int64_t(exe_digest->size));
  }
  // DLLs next to the executable (the runtime and GPU plugin a ReXGlue title
  // loads first): which build of them this run actually used.
  w.BeginArray("dlls");
  {
    for (const auto& [d, dg] : dll_digests) {
      w.BeginObject();
      w.String("name", PathUtf8(d.filename()));
      if (dg) {
        w.Number("size", int64_t(dg->size));
        w.String("sha256", dg->sha256);
      }
      w.EndObject();
    }
  }
  w.EndArray();
  std::string joined;
  for (auto& a : args) joined += (joined.empty() ? "" : " ") + a;
  w.String("args", joined);
  w.String("working_dir", PathUtf8(spec.working_dir));
  w.Number("timeout_s", timeout_s);
  w.EndObject();
  w.BeginObject("result");
  w.String("started_utc", started);
  w.Bool("launched", r.launched);
  if (!r.launch_error.empty()) w.String("launch_error", r.launch_error);
  w.Bool("timed_out", r.timed_out);
  w.Bool("cancelled", r.cancelled);
  w.Number("exit_code", int64_t(int32_t(r.exit_code)));
  w.Number("termination_signal", r.termination_signal);
  w.String("exit_code_hex", std::format("0x{:08X}", r.exit_code));
  w.String("exit_description", !r.launched ? "not launched"
                                 : r.cancelled ? "session window closed by user"
                                 : r.timed_out ? "terminated by the supervisor after the timeout"
                                               : DescribeExitCode(r.exit_code));
  w.Number("duration_ms", r.duration.count());
  w.EndObject();
  w.BeginObject("logs");
  w.String("stdout", PathUtf8(spec.stdout_file));
  w.String("stderr", PathUtf8(spec.stderr_file));
  if (rex_log) w.String("rex_log", PathUtf8(rex_log_file));
  w.EndObject();
  w.BeginObject("diagnostics");
  w.Number("stub_lines", int64_t(scan.stub_lines));
  w.BeginObject("compatibility_experiments");
  for (auto& [k, v] : scan.compatibility_experiments) w.Number(k, int64_t(v));
  w.EndObject();
  w.BeginObject("stubs_by_name");
  for (auto& [k, v] : scan.stubs_by_name) w.Number(k, int64_t(v));
  w.EndObject();
  w.BeginObject("unimplemented_messages");
  for (auto& [k, v] : scan.unimplemented_messages) w.Number(k, int64_t(v));
  w.EndObject();
  w.Number("critical_lines", int64_t(scan.critical_lines));
  w.BeginObject("failed_opens");
  for (auto& [k, v] : scan.failed_opens) w.Number(k, int64_t(v));
  w.EndObject();
  w.BeginObject("unregistered_calls");
  for (auto& [k, v] : scan.unregistered_calls) w.Number(k, int64_t(v));
  w.EndObject();
  w.BeginObject("unimplemented_variables");
  for (auto& [k, v] : scan.unimplemented_variables) w.Number(k, int64_t(v));
  w.EndObject();
  w.Number("error_lines", int64_t(scan.error_lines));
  w.BeginArray("first_errors");
  for (const auto& e : scan.first_errors) w.String({}, e);
  w.EndArray();
  w.EndObject();
  if (crash_stack) {
    w.BeginObject("crash");
    w.Bool("captured", r.crash.captured);
    if (r.crash.captured) {
      w.String("exception_code", std::format("0x{:08X}", r.crash.code));
      w.String("exception", DescribeExitCode(r.crash.code));
      w.String("address", std::format("0x{:016X}", r.crash.address));
      if (!r.crash.access.empty()) w.String("access", r.crash.access);
      w.Number("thread_id", r.crash.thread_id);
      w.BeginArray("frames");
      for (const auto& f : r.crash.frames) w.String({}, f);
      w.EndArray();
    }
    w.EndObject();
  } else {
    w.Null("crash");
  }
  w.EndObject();
  io::ofstream(dir / "report.json", std::ios::binary) << w.Take();
  if (r.crash.captured) {
    io::ofstream txt(dir / "crash.txt", std::ios::binary);
    txt << std::format("exception 0x{:08X} ({}) at 0x{:016X}, thread {}\n", r.crash.code,
                       DescribeExitCode(r.crash.code), r.crash.address, r.crash.thread_id);
    if (!r.crash.access.empty()) txt << "access: " << r.crash.access << "\n";
    for (const auto& f : r.crash.frames) txt << f << "\n";
  }

  if (!r.launched) {
    std::print(stderr, "run: launch failed: {}\n", r.launch_error);
    return kExitUsage;
  }
  size_t unimpl = 0;
  for (auto& [k, v] : scan.unimplemented_messages) unimpl += v;
  // The summary line stays last: callers take the report path from its end.
  for (const auto& e : scan.first_errors) std::print("run:   error: {}\n", e);
  if (r.crash.captured) {
    std::print("run:   crash: 0x{:08X} at 0x{:016X}{}{}; stack in crash.txt\n", r.crash.code,
               r.crash.address, r.crash.access.empty() ? "" : ", ", r.crash.access);
    for (size_t i = 0; i < r.crash.frames.size() && i < 8; ++i)
      std::print("run:   {}\n", r.crash.frames[i]);
  } else if (crash_stack) {
    std::print("run:   crash: none captured (no unhandled exception)\n");
  }
  std::print(
      "run: {} after {} ms; {} stub line(s), {} unimplemented message(s), {} error(s), {} critical; "
      "report {}\n",
      r.cancelled ? std::string("CANCELLED, session window closed")
      : r.timed_out ? std::string("TIMEOUT, terminated by the supervisor")
                  : DescribeExitCode(r.exit_code),
      r.duration.count(), scan.stub_lines, unimpl, scan.error_lines, scan.critical_lines,
      PathUtf8((dir / "report.json")));
  if (r.timed_out) return kExitTimeout;
  return r.exit_code == 0 ? kExitOk : kExitFailed;
}

int Session(const ProjectPaths& paths, const fs::path& manifest, int timeout, bool separate_windows, bool skip_boot_intro, bool crash_stack, const fs::path& user_data_root, const std::string& closed_event, const std::string& catalog_target, const std::string& inserted_disc, const fs::path& disc_tray, bool diagnostic_xenos) {
  ActionTrace trace("session.total");
  try {
    WorkspaceLease lease(paths);
    if (!user_data_root.empty()) {
      if (!user_data_root.is_absolute() || !io::is_directory(user_data_root))
        throw std::runtime_error("Session user data root must be an existing absolute directory.");
      for (const auto& protected_root : {paths.inputs(), paths.build(), paths.root / "titles", paths.sdk()})
        if (io::exists(protected_root) && IsWithin(user_data_root, protected_root))
          throw std::runtime_error("Session user data cannot share content, source or build directories.");
    }
    auto load_profile = [&](const fs::path& file, bool validate_execution = true,
                            ReceiptScope receipt = ReceiptScope::Full) {
      auto profile = LoadSessionProfile(paths, file, validate_execution, receipt);
      if (!user_data_root.empty()) profile.user_root = user_data_root / profile.user_root.filename();
      return profile;
    };
    if (!disc_tray.empty() && (!disc_tray.is_absolute() || !io::is_directory(disc_tray)))
      throw std::runtime_error("Session disc tray must be an existing absolute directory.");
    // A disc change belongs to the title that asked for it and ends with its process.
    const auto clear_tray = [&] {
      std::error_code ec;
      if (!disc_tray.empty()) for (const char* name : {"state", "insert"}) io::remove(disc_tray / name, ec);
    };
    // The console powers on into its system software: the session root is a
    // registered original dashboard, which gives every title its dashboard
    // version, console hard drive, profiles and (where that version has one)
    // the Guide. A game as the root would run without them, so it is refused
    // before any window opens; games start from the dashboard's My Games.
    if (const auto root = LoadSessionProfile(paths, manifest, false); root.dashboard_version.empty())
      throw std::runtime_error("A session starts from an original dashboard (preparation.toml dashboard_version); " +
                               root.name + " is not one. Start the game from the dashboard instead.");
    // Immutable for this session, including Guide and all title transitions.
    const auto renderer_settings = diagnostic_xenos ? RendererSettings{} : LoadRendererSettings(paths);
    const auto console_settings = LoadConsoleSettings(paths);
    const auto license_settings = LoadLicenseSettings(paths);
    SessionNotification notification(closed_event);
#ifndef _WIN32
    // Native SDL title windows own presentation/focus on X11, Wayland and
    // Darwin. Keep the same session/handoff loop, never cross-process embed.
    separate_windows = true;
    struct NotifyEnd { SessionNotification& event; ~NotifyEnd() { event.Signal(); } } notify_end{notification};
    std::print("session: native title windows ({})\n", HostPlatform());
#endif
    std::unique_ptr<SessionWindow> window;
    // Discovery of generated AOT routes also inspects receipts. Keep it in the
    // same protected transaction as the first selected launch, rather than
    // streaming every shared dependency again before the frame even exists.
    auto verification = std::make_unique<DigestBatch>([&] { return window && window->closed(); });
    const auto catalog = [&] {
      desktop::CatalogLaunchVerification launch_paths;
      return desktop::ReadCatalog(paths);
    }();
    // The console drive holds one disc for the whole session, as a tray does:
    // the dashboard sees it and every title may read \Device\Cdrom0.
    desktop::OpticalDiscSet tray;
    if (!inserted_disc.empty()) {
      desktop::CatalogLaunchVerification launch_paths;
      const auto disc = std::find_if(catalog.begin(), catalog.end(), [&](const auto& item) {
        return item.catalog_id == inserted_disc || item.id == inserted_disc;
      });
      if (disc == catalog.end() || !desktop::InsertableDisc(*disc))
        throw std::runtime_error("Only an imported game disc can be inserted: " + inserted_disc);
      tray = desktop::VerifiedOpticalDiscSet(catalog, *disc);
      std::print("session: disc in drive {} (disc {} of {})\n", disc->label, disc->disc_number, disc->disc_count);
    }
    if (!catalog_target.empty()) {
      desktop::CatalogLaunchVerification launch_paths;
      PrimeLaunchVerification(paths, catalog, catalog_target);
      desktop::VerifyCatalogLaunch(paths, catalog, catalog_target, manifest);
      std::print("X360N_LAUNCH_VERIFIED\n");
      std::fflush(stdout);
    }
    if (!separate_windows) {
      window = std::make_unique<SessionWindow>(true, notification.handle(), renderer_settings.fullscreen);
      std::print("session: persistent window {}\n", window->handle());
    }
    std::print("session: console language={} country={} (snapshot until restart)\n",
               console_settings.language, console_settings.country);
    auto dashboard = load_profile(manifest);
    BindLibraryLaunchTargets(dashboard, catalog);
    CheckSessionRenderer(dashboard.exe, renderer_settings);
    std::print("session: {}renderer {}{}\n",
        diagnostic_xenos ? "diagnostic " : "global ",
        renderer_settings.renderer == Renderer::Native ? "Native" : "Xenos",
        renderer_settings.experimental ? " (explicit experimental development access)" : "");
    std::vector<SessionProfile> targets;
    for (const auto& target : dashboard.launch_targets)
      targets.push_back(load_profile(target, false));
    auto active = dashboard;
    fs::path incoming;
    SessionProgress progress;
    for (uint64_t step = 0; ; ++step) {
      if ((window && window->closed()) || stop_requested) return kExitOk;
      if (!verification) verification = std::make_unique<DigestBatch>([&] { return window && window->closed(); });
      // Step zero already authenticated the dashboard in this same protected
      // transaction. Every later title transition re-hashes what runs (XEX,
      // native artifacts, manifest, registration); the build closure, ~1.3 GB
      // and 4 s per receipt, cannot change the running product.
      if (step != 0) {
        active = load_profile(active.manifest, true, ReceiptScope::Artifacts);
        // My Games only opens the registered XEX. Before the selected game
        // gets its game_root, authenticate the complete import in this same
        // protected transaction, including assets never read by the dashboard.
        const auto game = std::find_if(catalog.begin(), catalog.end(), [&](const auto& item) {
          return item.generic_aot && desktop::InGameLibrary(item) &&
              io::weakly_canonical(item.manifest) == active.manifest;
        });
        if (game != catalog.end()) {
          desktop::CatalogLaunchVerification launch_paths;
          if (io::weakly_canonical(game->game_root) != active.game_root)
            throw std::runtime_error("Game root differs from the imported catalog");
          PrimeLaunchVerification(paths, catalog, game->id);
          const auto state = desktop::Inspect(paths, *game);
          if (!state.prepared || !state.inputs_ok)
            throw std::runtime_error("Game content or preparation changed: " + game->id);
        }
      }
      // The Vulkan preflight runs from the title's directory before Run checks
      // the receipt, so the receipt (which binds the preflight) comes first.
      if (step != 0 && renderer_settings.api == GraphicsApi::Vulkan)
        if (auto why = CheckPreparedLaunch(paths, active.exe, ReceiptScope::Artifacts)) throw std::runtime_error(*why);
      CheckSessionRenderer(active.exe, renderer_settings);
      auto args = SessionConsoleArguments(SessionRendererArguments(
          SessionProfileArguments(active, skip_boot_intro && active.manifest == dashboard.manifest),
          renderer_settings), console_settings);
      // The user's license_mask belongs to one game title, never to the dashboard.
      const auto licensed = license_settings.titles.empty() ? catalog.end() :
          std::find_if(catalog.begin(), catalog.end(), [&](const auto& item) {
        return item.kind != "dashboard" && io::weakly_canonical(item.manifest) == active.manifest;
      });
      if (licensed != catalog.end()) {
        const auto& title_id = licensed->title_id.empty() ? licensed->library.title_id : licensed->title_id;
        if (const auto mask = license_settings.For(title_id)) {
          args = SessionLicenseArguments(args, mask);
          std::print("session: license_mask={} for title {} (user setting)\n", FormatLicenseMask(*mask), title_id);
        }
      }
      args.push_back("--title.game_root=" + PathUtf8(active.game_root));
      args.push_back("--app.user_root=" + PathUtf8(active.user_root));
      if (const auto discs = desktop::OpticalDiscArgument(catalog, active.game_root, tray); !discs.empty())
        args.push_back(discs);
      if (!disc_tray.empty()) args.push_back("--title.optical_tray=" + PathUtf8(disc_tray));
      // Identity and the console hard drive (XContent: saves, DLC, installs)
      // follow the platform session; caches stay in each title's own root.
      // Every title presents through VdSwap, where the session dashboard's own
      // host composes its original Guide. A dashboard version without a host
      // offers no Guide; its titles never receive another version's modules.
      if (active.manifest != dashboard.manifest && !dashboard.system_ui_host.empty()) {
        // Recheck the dashboard receipt that owns this native host and modules.
        load_profile(dashboard.manifest, true, ReceiptScope::Artifacts);
      }
      // A title's original avatar service uses only the session dashboard's own
      // verified files; a missing or different one refuses the title here.
      for (auto& arg : SessionPlatformArguments(dashboard, active)) args.push_back(std::move(arg));
      if (!incoming.empty()) args.push_back("--x360n_handoff_in=" + PathUtf8(incoming));
      fs::path handoff;
      ProcessResult child;
      const auto run_prefix = std::format("session-{}-", step);
      // Content-derived project IDs may already occupy the complete safe-label
      // budget. Shorten only the diagnostic label, never the routed identity.
      const auto run_label = run_prefix + active.name.substr(0, 64 - run_prefix.size());
      clear_tray();
      const auto attachments = window ? window->attached_count() : 0;
      const auto result = Run(paths, active.exe, args,
          run_label, timeout, true, crash_stack, &handoff, window.get(), &child, std::move(verification),
          step == 0 ? ReceiptScope::Full : ReceiptScope::Artifacts);
      clear_tray();
      // The badge describes the last attempt at this title, independent of
      // renderer. Keep the original reports and all preparation state.
      const auto runtime_error = paths.local() / "preparation" / (active.name + ".runtime-error");
      const auto clear_failure = [&] {
        if (!IsWithin(active.manifest, paths.local() / "aot")) return;
        std::error_code ec;
        if (fs::is_regular_file(io::symlink_status(runtime_error, ec)) && !io::remove(runtime_error, ec) && ec)
          std::print(stderr, "session: cannot clear {}: {}\n", PathUtf8(runtime_error), ec.message());
      };
      if (window && window->closed()) {
        if (CleanTitleWindowClose(child, window->attached_count() != attachments)) clear_failure();
        return kExitOk;
      }
      if (result != kExitOk) {
        // A successful compilation is not a compatibility verdict. Preserve a
        // real failed run for the imported game's next desktop inspection.
        if (result != kExitTimeout && IsWithin(active.manifest, paths.local() / "aot")) {
          io::create_directories(paths.local() / "preparation");
          io::ofstream(runtime_error)
              << "Runtime failed; supervisor result " << result << "\nReport: " << PathUtf8(handoff.parent_path() / "report.json") << '\n';
        }
        return result;  // never relaunch after timeout/crash
      }
      LaunchRequest request;
      if (!ReadLaunchRequest(handoff, request)) {
        std::print(stderr, "session: missing or invalid handoff: {}\n", PathUtf8(handoff));
        return kExitFailed;
      }
      const auto can_continue = [&] {
        if (progress.CanContinue(child.duration)) return true;
        std::print(stderr, "session: repeated transitions without sustained execution; request preserved in {}\n",
                   PathUtf8(handoff));
        return false;
      };
      if (request.kind != LaunchRequest::Image) {
        // Closing a host window exits the platform, never impersonates Xbox Home.
        if (request.kind == LaunchRequest::WindowClose) {
          clear_failure();
          return kExitOk;
        }
        if (request.kind == LaunchRequest::FirmwareExit) {
          clear_failure();
          std::print("session: {} requested firmware exit (routine {}); closing platform\n", active.name, request.flags);
          return kExitOk;
        }
        // A dashboard can request a dashboard route too (for example Retail
        // 17559 reason 23). Preserve its packed context and relaunch the same
        // verified profile; only an ordinary exit from it ends the session.
        if (active.manifest == dashboard.manifest && request.kind != LaunchRequest::Dashboard) return kExitOk;
        if (request.kind == LaunchRequest::Dashboard &&
            std::find(dashboard.dashboard_return_flags.begin(), dashboard.dashboard_return_flags.end(),
                      request.flags) == dashboard.dashboard_return_flags.end()) {
          std::print(stderr, "session: dashboard return flags {:08X} are not implemented; request preserved in {}\n",
                     request.flags, PathUtf8(handoff));
          return kExitFailed;
        }
        std::print("session: {} {}; returning to {}\n", active.name,
            request.kind == LaunchRequest::Dashboard ? "requested dashboard" :
            request.kind == LaunchRequest::TitleTerminate ? "requested title termination" :
            "main thread returned (no explicit return request)",
            dashboard.name);
        if (!can_continue()) return kExitFailed;
        clear_failure();
        active = dashboard; incoming = handoff;
        continue;
      }
      auto target = std::find_if(targets.begin(), targets.end(),
          [&](const auto& profile) { return MatchesLaunch(profile, request, dashboard.user_root); });
      if (target == targets.end()) {
        std::print(stderr, "session: no verified AOT profile for {} (flags {:08X})\n",
                   request.path, request.flags);
        return kExitFailed;
      }
      std::print("session: original request matched {} ({})\n", target->name, target->sha256);
      if (!can_continue()) return kExitFailed;
      clear_failure();
      incoming = handoff; active = *target;
    }
  } catch (const VerificationCancelled&) {
    return kExitOk;
  } catch (const std::exception& e) {
    std::print(stderr, "session: {}\n", e.what());
    return kExitUsage;
  }
}

}  // namespace

int main(int argc, char** argv) {
  std::signal(SIGINT,StopSignal);
  std::signal(SIGTERM,StopSignal);
  CLI::App app{"x360n - x360-native development supervisor", "x360n"};
  argv = app.ensure_utf8(argv);
  if (CurrentExecutablePath().filename().native().find(PathFromUtf8("x360n-ninja").native())==0) {
    try {
      std::vector<std::string> arguments; for (int i=1;i<argc;++i) arguments.emplace_back(argv[i]);
      return GuardNinja(CurrentExecutablePath().parent_path()/"x360n-ninja.json",arguments,[] { return stop_requested!=0; });
    } catch (const std::exception& error) { std::print(stderr,"ninja guard: {}\n",error.what()); return 73; }
  }
  app.set_version_flag("--version", X360N_VERSION);
  app.require_subcommand(1);
  std::string root_opt;
  app.add_option("--root", root_opt, "Project root (default: search upward from the executable)");
  auto* recover = app.add_subcommand("recover-update", "Restore an interrupted application update from its persistent journal");
  std::string recovery_package, recovery_transaction;
  recover->add_option("--package", recovery_package)->required();
  recover->add_option("--transaction", recovery_transaction)->required();

  auto* doctor = app.add_subcommand("doctor", "Verify toolchain, pinned SDK and SDK tools");
  auto* prepare = app.add_subcommand("prepare", "Prepare native AOT with verified SDK, codegen, incremental products and receipts");
  std::string prepare_title, prepare_build, prepare_sdk, prepare_cc, prepare_cxx, prepare_cmake, prepare_ninja;
  bool keep_incomplete=false, no_shared_sdk=false, no_downloads=false;
  std::vector<std::string> preparation_variables;
  int prepare_timeout=1800;
  prepare->add_option("title",prepare_title)->required();
  prepare->add_option("--build-dir",prepare_build);
  prepare->add_option("--sdk",prepare_sdk);
  prepare->add_option("--cc",prepare_cc); prepare->add_option("--cxx",prepare_cxx);
  prepare->add_option("--cmake",prepare_cmake); prepare->add_option("--ninja",prepare_ninja);
  prepare->add_option("--define",preparation_variables,"Additional CMake NAME=VALUE");
  prepare->add_flag("--keep-incomplete",keep_incomplete);
  prepare->add_flag("--no-downloads",no_downloads,"Use local dependencies only; return 42 if a download is required");
  prepare->add_flag("--no-shared-sdk",no_shared_sdk);
  prepare->add_option("--timeout",prepare_timeout,"Timeout per preparation tool (seconds)")->check(CLI::PositiveNumber);
  std::string config = X360N_BUILD_CONFIG;
  std::string doctor_sdk,doctor_compiler,doctor_tool;
  doctor->add_option("--sdk",doctor_sdk,"Explicit pinned SDK sources to diagnose");
  doctor->add_option("--cxx",doctor_compiler,"Native pinned clang++ to diagnose");
  doctor->add_option("--rexglue",doctor_tool,"Explicit native codegen producer to diagnose");
  doctor->add_option("--config", config, "SDK build configuration to check")
      ->check(CLI::IsMember({"Debug", "Release", "RelWithDebInfo"}));

  auto* identify = app.add_subcommand(
      "identify",
      "Hash a file, classify it (XEX2 / XEX1 / other XEX variant / invalid) and read its XEX2 "
      "identity; exit 1 only for a malformed XEX2");
  std::string file;
  bool json = false;
  identify->add_option("file", file, "File to identify")->required();
  identify->add_flag("--json", json, "Emit JSON");

  auto* run = app.add_subcommand("run", "Launch a build output under supervision");
  auto* session = app.add_subcommand("session", "Follow original title requests using a dashboard manifest");
  std::string session_manifest;
  int session_timeout = 600;
  bool skip_boot_intro = false;
  bool separate_windows = false;
  bool session_crash_stack = false;
  bool diagnostic_xenos = false;
  std::string session_user_data_root;
  std::string session_closed_event;
  std::string catalog_target;
  session->add_option("--catalog-target", catalog_target, "Verify selected catalog title and library in this launch transaction");
  session->add_option("--closed-event", session_closed_event, "Internal desktop frame-close notification");
  std::string inserted_disc;
  session->add_option("--insert-disc", inserted_disc,
                      "Imported game disc (catalog id) left in the console drive for this session");
  std::string session_disc_tray;
  session->add_option("--disc-tray", session_disc_tray,
                      "Existing absolute directory where a title that waits for a disc reports it and the launcher answers");
  session->add_option("manifest", session_manifest)->required();
  session->add_flag("--separate-windows", separate_windows, "Diagnostic mode: one window per title");
  session->add_flag("--skip-boot-intro", skip_boot_intro, "Diagnostic mode: skip the optional dashboard boot animation");
  session->add_flag("--diagnostic-xenos", diagnostic_xenos,
                   "Diagnostic mode: Xenos with the platform default API for this session; preserves saved graphics settings");
  session->add_flag("--crash-stack", session_crash_stack,
                   "Diagnostic mode: record unhandled exception stacks for each session child; slower");
  session->add_option("--user-data-root", session_user_data_root,
                      "Session-only storage parent (absolute existing directory); preserves each title folder name");
  session->add_option("--timeout", session_timeout, "Timeout per title; 0 disables it")
      ->check(CLI::NonNegativeNumber);
  std::string exe, label;
  int timeout_s = 600;
  std::vector<std::string> child_args;
  run->add_option("exe", exe, "Executable (must be under .local/build or the SDK out/ dir)")->required();
  run->add_option("--label", label, "Run label used in the run directory name");
  run->add_option("--timeout", timeout_s, "Timeout in seconds (0 = none)")->check(CLI::NonNegativeNumber);
  bool crash_stack = false;
  run->add_flag("--crash-stack", crash_stack,
                "Run the child under the debug API and record the stack of an unhandled "
                "exception (crash.txt, report.json); slower");
  bool rex_log = false;
  run->add_flag("--rex-log", rex_log,
                "ReXGlue app: pass --log.file_name=<run dir>/rex.log to the child and scan it for stubs");
  run->add_option("args", child_args,
                  "Arguments passed to the child (after --); it runs in the executable's "
                  "directory, so pass absolute paths");

  try {
    app.parse(argc, argv);
  } catch (const CLI::ParseError& e) {
    int rc = app.exit(e);
    return rc == 0 ? kExitOk : kExitUsage;
  }

  if (identify->parsed()) return Identify(PathFromUtf8(file), json);
  if (recover->parsed()) {
    try {
      x360n::desktop::RecoverUpdate(PathFromUtf8(recovery_package), PathFromUtf8(recovery_transaction));
      std::print("Previous application restored and verified. User data preserved.\n");
      return kExitOk;
    } catch (const std::exception& e) {
      std::print(stderr, "Recovery incomplete: {}\n", e.what());
      return kExitFailed;
    }
  }

  auto paths = FindProjectRoot(root_opt.empty() ? SelfPath() : PathFromUtf8(root_opt));
  if (!paths) {
    std::print(stderr, "x360n: project root (deps.lock.json) not found; pass --root\n");
    return kExitUsage;
  }
  if (doctor->parsed()) return Doctor(*paths, config,PathFromUtf8(doctor_sdk),PathFromUtf8(doctor_compiler),PathFromUtf8(doctor_tool));
  if (prepare->parsed()) {
    try {
      UseBuildSearchPath();
      AotOptions options; options.paths=*paths; options.title=prepare_title;
      options.build=PathFromUtf8(prepare_build); options.sdk=PathFromUtf8(prepare_sdk);
      options.cc=PathFromUtf8(prepare_cc); options.cxx=PathFromUtf8(prepare_cxx);
      options.cmake=PathFromUtf8(prepare_cmake); options.ninja=PathFromUtf8(prepare_ninja);
      options.keep_incomplete=keep_incomplete; options.shared_sdk=!no_shared_sdk;
      options.allow_downloads = !no_downloads;
      options.timeout=std::chrono::seconds(prepare_timeout);
      options.cancelled=[] { return stop_requested!=0; };
      for (const auto& variable : preparation_variables) {
        const auto equals=variable.find('='); if (equals==std::string::npos) throw std::runtime_error("CMake definition requires NAME=VALUE");
        options.variables[variable.substr(0,equals)]=variable.substr(equals+1);
      }
      options.progress=[](const auto& stage) { std::print("{}\n",stage); std::fflush(stdout); };
      const auto result=PrepareAot(std::move(options));
      std::print("{}: {}\n",result.reused ? "reused verified preparation" : "built",PathUtf8(result.executable));
      return kExitOk;
    } catch (const DownloadRequired& error) {
      std::print(stderr,"prepare: {}\n",error.what());
      return kExitDownloadRequired;
    } catch (const std::exception& error) { std::print(stderr,"prepare: {}\n",error.what()); return kExitFailed; }
  }
  if (session->parsed()) return Session(*paths, PathFromUtf8(session_manifest), session_timeout, separate_windows, skip_boot_intro, session_crash_stack, PathFromUtf8(session_user_data_root), session_closed_event, catalog_target, inserted_disc, PathFromUtf8(session_disc_tray), diagnostic_xenos);
  if (run->parsed()) {
    try {
      // Session already owns this lease. Standalone prepared-title launches
      // need the same exclusion, through validation and child lifetime.
      const auto native = fs::absolute(PathFromUtf8(exe));
      std::optional<WorkspaceLease> lease;
      if (io::exists(PreparationReceipt(native)) || IsWithin(native, paths->build() / "titles"))
        lease.emplace(*paths);
      return Run(*paths, PathFromUtf8(exe), child_args, label, timeout_s, rex_log, crash_stack);
    } catch (const std::exception& e) {
      std::print(stderr, "run: {}\n", e.what());
      return kExitUsage;
    }
  }
  return kExitUsage;
}
