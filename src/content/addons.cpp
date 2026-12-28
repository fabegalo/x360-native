#include "addons.h"
#include "import_source.h"
#include "session_profile.h"
#include "child_process.h"
#include "sha256.h"
#include "workspace_lease.h"
#include <rex/filesystem/stfs.h>
#include <algorithm>
#include <format>
#include <cstring>
#include <fstream>
#include <memory>

namespace fs = std::filesystem;
namespace x360n::desktop {
namespace {
using Header = rex::filesystem::XContentPackageHeader;
using Result = PackageResult;
using Cancelled = std::function<bool()>;
void CheckCancel(const Cancelled& cancelled) {
  if (cancelled && cancelled()) throw std::runtime_error("Cancelled");
}

enum class PackageType : uint32_t { Arcade = 0xD0000, Dlc = 2, Update = 0xB0000 };
Result ReadHeader(const fs::path& path, const Target& game, PackageType type, Header& header) {
  using namespace rex::filesystem;
  if (!io::is_regular_file(path) || io::is_redirect(path)) return Result::Invalid;
  io::ifstream in(path, std::ios::binary);
  if (!in.read(reinterpret_cast<char*>(&header), sizeof(header)) || !header.header.IsMagicValid())
    return Result::Invalid;
  const auto& md = header.metadata;
  if (uint32_t(md.content_type.Get()) != uint32_t(type))
    return type == PackageType::Arcade ? Result::NotArcade : Result::Invalid;
  const auto title = uint32_t(md.execution_info.title_id);
  if (!title || std::format("{:08X}", title) != game.title_id) return Result::WrongTitle;
  const uint64_t size = io::file_size(path);
  const uint64_t offset = (uint64_t(header.header.header_size) + 4095) & ~uint64_t{4095};
  if (offset < sizeof(header) || offset >= size || uint64_t(md.content_size) != size - offset ||
      md.volume_type != XContentVolumeType::kSTFS || !md.volume_descriptor.stfs.IsValid())
    return Result::Invalid;
  return Result::Valid;
}

Result Verify(const fs::path& file, const fs::path& extractor, const fs::path& logs,
              const std::string& expected, const Cancelled& cancelled) {
  if (extractor.empty() || !io::is_regular_file(extractor)) return Result::Unavailable;
  ProcessSpec spec;
  spec.exe = extractor;
  spec.args = {"verify-package", Utf8(fs::absolute(file)), expected};
  spec.working_dir = logs;
  spec.stdout_file = logs / "package.log";
  spec.stderr_file = logs / "package-error.log";
  spec.no_console = true;
  spec.timeout = std::chrono::minutes(5);
  spec.should_cancel = cancelled;
  const auto status = RunProcess(spec);
  CheckCancel(cancelled);
  if (!status.launched || status.cancelled || status.timed_out) return Result::Unavailable;
  if (status.exit_code == 2) return Result::WrongGame;
  return status.exit_code == 0 ? Result::Valid : Result::Invalid;
}
}  // namespace

PackageResult CheckArcadePackage(const Target& game, const fs::path& source, const fs::path& extractor,
                                 const fs::path& logs, const Cancelled& cancelled) {
  auto header = std::make_unique<Header>();
  const auto result = ReadHeader(source, game, PackageType::Arcade, *header);
  if (result != Result::Valid) return result;
  const auto entry = std::find_if(game.inputs.begin(), game.inputs.end(), [&](const auto& input) {
    auto name = Utf8(input.destination.filename());
    for (auto& c : name) if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
    return input.destination.parent_path() == game.game_root && name == "default.xex";
  });
  if (entry == game.inputs.end() || entry->sha256.size() != 64) return Result::WrongGame;
  const auto verified = Verify(source, extractor, logs, entry->sha256, cancelled);
  if (verified != Result::Valid) return verified;
  // Same active entries as ReXGlue BuildPackageInfo. A flag is not proof of
  // ownership. Never turn unverified metadata into a global kernel setting.
  for (const auto& license : header->header.licenses)
    if (license.license_flags && license.license_bits) return Result::LicensePresent;
  return Result::NoLicense;
}

PackageResult InstallTitleUpdate(const ProjectPaths& paths, const Target& game, const fs::path& source,
                                 const fs::path& extractor, const fs::path& logs, const Cancelled& cancelled) {
  if (!game.generic_aot || !IsSafeLabel(game.id) || !game.import_error.empty() || game.disc_count > 1)
    return Result::UnsupportedUpdate;
  auto header = std::make_unique<Header>();
  const auto status = ReadHeader(source, game, PackageType::Update, *header);
  if (status != Result::Valid) return status;
  if (std::format("{:08X}", uint32_t(header->metadata.execution_info.media_id)) != game.media_id)
    return Result::WrongGame;
  const auto base = game.game_root / "default.xex";
  const auto entry = std::find_if(game.inputs.begin(), game.inputs.end(),
      [&](const auto& input) { return input.destination == base; });
  if (entry == game.inputs.end() || io::is_redirect(base) || io::exists(game.game_root / "default.xexp"))
    return Result::Conflict;
  if (io::file_size(source) > (256u << 20) || io::file_size(base) > (256u << 20))
    return Result::UnsupportedUpdate;
  WorkspaceLease lease(paths);
  const auto project = paths.local() / "aot" / game.id;
  const auto stage = project / "title-update.incoming";
  const auto dest = project / "title-update";
  for (const auto& path : {paths.local(), project.parent_path(), project, stage, dest})
    if (io::is_redirect(path)) return Result::Conflict;
  CheckCancel(cancelled);
  ImportSource extracted(source, extractor, logs, cancelled);
  if (!extracted.extracted() || extracted.system_update()) return Result::Invalid;
  const auto patch = extracted.path() / "default.xexp";
  for (const auto& item : io::directory_iterator(extracted.path()))
    if (item.is_redirect() || !item.is_regular_file() || item.path() != patch)
      return Result::UnsupportedUpdate;
  if (!io::is_regular_file(patch) || io::file_size(patch) > (256u << 20)) return Result::Invalid;
  const auto hash = DigestFile(patch);
  if (!hash) return Result::Invalid;
  const auto existing = ReadTitleUpdate(project, entry->sha256, game.game_root, true);
  if (!existing.version.empty())
    return existing.patch_sha256 == hash->sha256 ? Result::AlreadyInstalled : Result::Conflict;
  if (!DiscoverAotModules(game).empty()) return Result::UnsupportedUpdate;
  CheckCancel(cancelled);
  io::create_directories(project);
  if (!io::create_directory(stage)) return Result::Conflict;
  struct Cleanup {
    fs::path path;
    ~Cleanup() { std::error_code ec; if (!path.empty()) io::remove_all(path, ec); }
  } cleanup{stage};
  // The SDK tool mounts a single game tree. Only the executable and delta
  // belong here. Gameplay mounts this pair over the original assets.
  // Keep the original revision folder name for the generic AOT owner check.
  const auto overlay = stage / "game" / game.game_root.filename();
  io::create_directories(overlay);
  io::copy_file(base, overlay / "default.xex");
  io::copy_file(patch, overlay / "default.xexp");
  auto check = DigestFile(overlay / "default.xex");
  auto delta = DigestFile(overlay / "default.xexp");
  if (!check || check->sha256 != entry->sha256 || !delta || delta->sha256 != hash->sha256)
    return Result::WrongGame;
  ProcessSpec spec;
  spec.exe = extractor;
  spec.args = {"verify-update", Utf8(overlay / "default.xex"), Utf8(overlay / "default.xexp")};
  spec.working_dir = logs;
  spec.stdout_file = logs / "update.log";
  spec.stderr_file = logs / "update-error.log";
  spec.no_console = true;
  spec.timeout = std::chrono::minutes(5);
  spec.should_cancel = cancelled;
  const auto run = RunProcess(spec);
  CheckCancel(cancelled);
  if (!run.launched || run.cancelled || run.timed_out) return Result::Unavailable;
  if (run.exit_code != 0) return Result::WrongGame;
  io::ifstream report(spec.stdout_file);
  std::string version;
  for (std::string line; std::getline(report, line);)
    if (line.starts_with("X360N_UPDATE ")) version = line.substr(13);
  if (version.empty() || version.size() > 16 || version.find_first_not_of("0123456789.") != std::string::npos)
    return Result::Invalid;
  io::ofstream record(stage / "update.toml", std::ios::binary);
  record << "version = '" << version << "'\nbase = '" << check->sha256 << "'\nsha256 = '" << delta->sha256 << "'\n";
  record.close();
  if (!record) return Result::Unavailable;
  const auto marker = PreparationMarker(paths, game);
  io::create_directories(marker.parent_path());
  if (io::is_redirect(marker)) return Result::Conflict;
  if (!io::exists(marker)) {
    io::ofstream pending(marker);
    pending << "Title Update " << version << '\n';
    pending.close();
    if (!pending) return Result::Unavailable;
  }
#ifdef _WIN32
  io::rename(stage, dest, io::if_exists::fail);
#else
  // The workspace lease serializes directory publication. POSIX rename
  // cannot replace an existing nonempty update directory.
  if (io::exists(dest) || io::is_redirect(dest)) return Result::Conflict;
  io::rename(stage, dest);
#endif
  cleanup.path.clear();
  return Result::Installed;
}

AddonReport InstallAddons(const ProjectPaths& paths, const Target& dashboard, const Target& game,
                          const fs::path& source, const fs::path& extractor, const fs::path& logs,
                          const Cancelled& cancelled) {
  AddonReport report;
  if (!InGameLibrary(game) || game.title_id.size() != 8 || !game.import_error.empty() ||
      game.title_id.find_first_not_of("0123456789ABCDEF") != std::string::npos ||
      !dashboard.session || dashboard.kind != "dashboard" || !dashboard.user_root.is_absolute() ||
      io::is_redirect(source)) return report;
  WorkspaceLease lease(paths);
  const auto store = dashboard.user_root / "Packages";
  const auto folder = store / "0000000000000000" / game.title_id / "00000002";
  auto safe = [&] {
    for (auto p = folder; ; p = p.parent_path()) {
      if (io::is_redirect(p)) throw std::runtime_error("Redirected package store");
      if (p == dashboard.user_root || p == p.root_path()) break;
    }
  };
  safe();
  std::vector<fs::path> files;
  if (io::is_directory(source)) {
    unsigned visited = 0;
    for (io::recursive_directory_iterator it(source), end; it != end; ++it) {
      CheckCancel(cancelled);
      if (++visited > 8192 || it.depth() > 12 || files.size() >= 512) {
        report.result = Result::Limit;
        return report;
      }
      if (it->is_redirect()) { it.disable_recursion_pending(); ++report.skipped; continue; }
      if (it->is_regular_file()) files.push_back(it->path());
    }
  } else files.push_back(source);
  auto header = std::make_unique<Header>();
  // Only complete packages reach the directory watched by ReXGlue. Keep
  // staging above the owner/title/type hierarchy on the same filesystem.
  const auto install = [&](const fs::path& file) -> Result {
    const auto status = ReadHeader(file, game, PackageType::Dlc, *header);
    if (status != Result::Valid) return status;
    auto name = ToHex(header->header.content_id);
    if (name.find_first_not_of('0') == std::string::npos) return Result::Invalid;
    for (auto& c : name) if (c >= 'a' && c <= 'f') c -= 'a' - 'A';
    const auto final = folder / name;
    const auto staging = store / (name + ".incoming");
    safe();
    if (io::is_redirect(final) || io::is_redirect(staging) || io::exists(staging)) return Result::Conflict;
    if (io::exists(final)) {
      const auto existing = DigestFile(final), incoming = DigestFile(file);
      if (!existing || !incoming || existing->sha256 != incoming->sha256) return Result::Conflict;
      const auto verified = Verify(final, extractor, logs, "dlc", cancelled);
      return verified == Result::Valid ? Result::AlreadyInstalled : verified;
    }
    io::create_directories(folder);
    safe();
    io::ifstream input(file, std::ios::binary);
    io::ofstream output(staging, std::ios::binary | std::ios::noreplace);
    if (!output) return Result::Unavailable;
    struct Cleanup {
      fs::path path;
      io::ofstream& stream;
      ~Cleanup() { if (stream.is_open()) stream.close(); std::error_code ec; io::remove(path, ec); }
    } cleanup{staging, output};
    std::vector<uint8_t> buffer(1 << 20);
    Sha256 hash;
    while (input) {
      CheckCancel(cancelled);
      input.read(reinterpret_cast<char*>(buffer.data()), buffer.size());
      const auto count = input.gcount();
      if (count <= 0) break;
      if (!output.write(reinterpret_cast<const char*>(buffer.data()), count)) return Result::Unavailable;
      hash.Update({buffer.data(), size_t(count)});
    }
    output.close();
    if (!input.eof() || input.bad() || !output) return Result::Unavailable;
    const auto copy = DigestFile(staging);
    if (!copy || copy->sha256 != ToHex(hash.Finish())) return Result::Unavailable;
    auto staged = std::make_unique<Header>();
    if (ReadHeader(staging, game, PackageType::Dlc, *staged) != Result::Valid ||
        std::memcmp(header.get(), staged.get(), sizeof(Header)) != 0) return Result::Invalid;
    const auto verified = Verify(staging, extractor, logs, "dlc", cancelled);
    if (verified != Result::Valid) return verified;
    CheckCancel(cancelled);
    safe();
#ifdef _WIN32
    io::rename(staging, final, io::if_exists::fail);
#else
    io::create_hard_link(staging, final);
#endif
    return Result::Installed;
  };
  for (const auto& file : files) {
    CheckCancel(cancelled);
    const auto result = install(file);
    if (result == Result::Installed) ++report.installed;
    else if (result == Result::AlreadyInstalled) ++report.existing;
    else {
      ++report.skipped;
      if (result != Result::Invalid || report.result == Result::Invalid) report.result = result;
      continue;
    }
    report.names.push_back(Utf8(file.filename()));
  }
  if (!report.skipped && (report.installed || report.existing))
    report.result = report.installed ? Result::Installed : Result::AlreadyInstalled;
  return report;
}
}  // namespace x360n::desktop
