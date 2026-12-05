#include "storage.h"
#include "sha256.h"
#include "workspace_lease.h"
#include <nlohmann/json.hpp>
#include <algorithm>
#include <chrono>
#include <cwctype>
#include <set>
#include <map>
#include <limits>
#include <stdexcept>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#else
#include <sys/stat.h>
#endif

namespace fs = std::filesystem;
namespace x360n::desktop {
namespace {
fs::path Normal(const fs::path& path) {
  auto value = io::weakly_canonical(path).lexically_normal();
#ifdef _WIN32
  auto name = value.native();
  std::transform(name.begin(), name.end(), name.begin(), [](wchar_t c) { return std::towlower(c); });
  return fs::path(name);
#else
  return value;
#endif
}
bool Under(const fs::path& path, const fs::path& base) {
  const auto rel = path.lexically_relative(base);
  return !rel.empty() && !rel.is_absolute() && *rel.begin() != "..";
}
void Stop(const std::function<bool()>& cancelled) {
  if (cancelled && cancelled()) throw std::runtime_error("Operação cancelada / Operation cancelled.");
}
std::vector<fs::path> DistinctFolders(const std::vector<fs::path>& paths) {
  std::vector<fs::path> result;
  for (const auto& path : paths) {
    if (path.empty()) continue;
    const auto normal = Normal(path);
    if (std::any_of(result.begin(), result.end(), [&](const auto& parent) { return Under(normal, parent); })) continue;
    std::erase_if(result, [&](const auto& child) { return Under(child, normal); });
    result.push_back(normal);
  }
  return result;
}
// A file identity is needed only for files with more than one directory entry.
std::pair<uintmax_t, std::string> FileSize(const fs::path& path) {
#ifdef _WIN32
  const auto h = CreateFileW(io::Host(path).c_str(), FILE_READ_ATTRIBUTES,
      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (h == INVALID_HANDLE_VALUE) throw std::runtime_error("Cannot inspect file");
  BY_HANDLE_FILE_INFORMATION info{};
  const bool ok = GetFileInformationByHandle(h, &info); CloseHandle(h);
  if (!ok) throw std::runtime_error("Cannot inspect file identity");
  const uintmax_t size = (uintmax_t(info.nFileSizeHigh) << 32) | info.nFileSizeLow;
  const auto id = info.nNumberOfLinks > 1 ? std::to_string(info.dwVolumeSerialNumber) + ":" +
      std::to_string(info.nFileIndexHigh) + ":" + std::to_string(info.nFileIndexLow) : std::string{};
#else
  struct stat info{};
  if (stat(path.c_str(), &info)) throw std::runtime_error("Cannot inspect file");
  const uintmax_t size = info.st_size;
  const auto id = info.st_nlink > 1 ? std::to_string(info.st_dev) + ":" + std::to_string(info.st_ino) : std::string{};
#endif
  return {size, id};
}
std::string CopyVerified(const fs::path& source, const fs::path& destination, const std::function<bool()>& cancelled) {
  std::array<uint8_t, 64 * 1024> buffer;
  Sha256 original, saved;
  io::ifstream in(source, std::ios::binary);
  io::ofstream out(destination, std::ios::binary);
  if (!in || !out) throw std::runtime_error("Cannot open backup file: " + Utf8(source));
  while (in) {
    Stop(cancelled);
    in.read(reinterpret_cast<char*>(buffer.data()), buffer.size());
    const auto count = size_t(in.gcount());
    original.Update(std::span{buffer.data(), count});
    out.write(reinterpret_cast<const char*>(buffer.data()), count);
    if (!out) throw std::runtime_error("Backup write failed: " + Utf8(destination));
  }
  if (!in.eof()) throw std::runtime_error("Backup read failed: " + Utf8(source));
  out.close(); if (!out) throw std::runtime_error("Backup flush failed: " + Utf8(destination));
  in.close(); in.open(destination, std::ios::binary);
  if (!in) throw std::runtime_error("Cannot verify backup file.");
  while (in) {
    Stop(cancelled);
    in.read(reinterpret_cast<char*>(buffer.data()), buffer.size());
    saved.Update(std::span{buffer.data(), size_t(in.gcount())});
  }
  const auto hash = ToHex(original.Finish());
  if (!in.eof() || ToHex(saved.Finish()) != hash) throw std::runtime_error("Backup SHA-256 verification failed.");
  return hash;
}
struct SavedEntry {
  size_t root;
  fs::path relative;
  uintmax_t size;
  fs::file_time_type modified;
  bool directory;
  bool operator==(const SavedEntry&) const = default;
};
std::vector<SavedEntry> Inventory(const std::vector<fs::path>& roots, const std::function<bool()>& cancelled) {
  std::vector<SavedEntry> entries;
  for (size_t i = 0; i < roots.size(); ++i) {
    Stop(cancelled);
    if (!io::is_directory(roots[i])) throw std::runtime_error("Pasta de usuário indisponível / User folder unavailable: " + Utf8(roots[i]));
    for (const auto& file : io::recursive_directory_iterator(roots[i])) {
      Stop(cancelled);
      const auto path = file.path();
      if (io::is_redirect(file.symlink_status()))
        throw std::runtime_error("Backup não segue links internos / Backup does not follow internal links: " + Utf8(path));
      const bool directory = file.is_directory();
      if (!directory && !file.is_regular_file()) throw std::runtime_error("Unsupported user data file: " + Utf8(path));
      entries.push_back({i, path.lexically_relative(roots[i]), directory ? 0 : file.file_size(),
                         directory ? fs::file_time_type{} : file.last_write_time(), directory});
    }
  }
  std::sort(entries.begin(), entries.end(), [](const auto& a, const auto& b) {
    return a.root != b.root ? a.root < b.root : a.relative < b.relative;
  });
  return entries;
}
}  // namespace

std::vector<fs::path> UserDataFolders(const ProjectPaths& paths, const std::vector<Target>& targets) {
  std::vector<fs::path> roots{paths.local() / "user"};
  const auto configured = UserDataRoot(paths, paths.local() / "user" / "unused").parent_path();
  // A selected parent may also contain originals/builds. Include only its title stores then.
  bool contains_project = false;
  for (const auto& protected_root : {paths.root, paths.inputs(), paths.build(), paths.sdk(),
                                   paths.local() / "toolchains", paths.local() / "deps"})
    contains_project |= Under(Normal(protected_root), Normal(configured));
  if (!contains_project) roots.push_back(configured);
  for (const auto& target : targets) if (!target.user_root.empty()) roots.push_back(target.user_root);
  return DistinctFolders(roots);
}
std::vector<StorageLocation> StorageLocations(const ProjectPaths& paths, const std::vector<Target>& targets) {
  std::vector<StorageLocation> roots;
  for (const auto& path : UserDataFolders(paths, targets)) roots.push_back({StorageKind::User, path});
  roots.push_back({StorageKind::Content, paths.inputs()});
  for (const auto& target : targets) {
    if (!target.game_root.empty()) roots.push_back({StorageKind::Content, target.game_root});
    if (!target.preparation_source.empty()) roots.push_back({StorageKind::Content, target.preparation_source});
    if (!target.exe.empty()) roots.push_back({StorageKind::Preparation, NativeBuildDirectory(paths, target.exe.parent_path())});
  }
  roots.push_back({StorageKind::Preparation, paths.build()});
  roots.push_back({StorageKind::Preparation, paths.sdk_out()});
#ifdef _WIN32
  // Retired titles may still own a short build tree outside the installation.
  const auto native = NativeBuildRoot(paths);
  if (io::is_directory(native)) for (const auto& entry : io::directory_iterator(native)) {
    if (io::is_redirect(entry.symlink_status()) || !entry.is_directory()) continue;
    const auto config = entry.path() / "x360n-ninja.json";
    if (!io::is_regular_file(config) || io::file_size(config) > 65536) continue;
    io::ifstream in(config, std::ios::binary);
    const auto owner = nlohmann::json::parse(in, nullptr, false);
    if (owner.is_discarded() || !owner.contains("root") || !owner["root"].is_string()) continue;
    const auto installation = PathFromUtf8(owner["root"].get<std::string>());
    if (installation.is_absolute() && Normal(installation) == Normal(paths.root))
      roots.push_back({StorageKind::Preparation, entry.path()});
  }
#endif
  roots.push_back({StorageKind::Tools, SharedSdkBuildRoot(paths)});
  roots.push_back({StorageKind::Tools, paths.root / "external"});
  roots.push_back({StorageKind::Tools, paths.local() / "toolchains"});
  roots.push_back({StorageKind::Tools, paths.local() / "deps"});
  roots.push_back({StorageKind::Cache, paths.local() / "evidence"});
  roots.push_back({StorageKind::Cache, paths.local() / "tmp"});
  roots.push_back({StorageKind::Cache, paths.local() / "cache"});
  roots.push_back({StorageKind::Application, paths.root});
  return roots;
}
void ValidateBackupDestination(const ProjectPaths& paths, const std::vector<Target>& targets, const fs::path& destination) {
  const auto normal = Normal(destination);
  for (const auto& location : StorageLocations(paths, targets)) {
    if (location.kind == StorageKind::Application || location.kind == StorageKind::User) continue;
    if (Under(normal, Normal(location.path))) throw std::runtime_error("Escolha o backup fora de originais, builds, ferramentas, logs e temporários / Choose a backup destination outside originals, builds, tools, logs and temporary folders.");
  }
}
StorageUsage MeasureStorage(const std::vector<StorageLocation>& roots, const fs::path& volume, const std::function<bool()>& cancelled) {
  StorageUsage usage;
  std::set<fs::path> directories;
  std::set<std::string> identities;
  std::error_code ec;
  const auto space = io::space(volume, ec);
  usage.space_known = !ec; if (!ec) usage.available = space.available;
  for (const auto& location : roots) {
    Stop(cancelled);
    if (!io::exists(location.path, ec)) { if (ec) ++usage.unreadable; continue; }
    std::vector<fs::path> todo{location.path};
    while (!todo.empty()) {
      Stop(cancelled);
      const auto path = std::move(todo.back()); todo.pop_back();
      try {
        const auto canonical = Normal(path);
        if (!directories.insert(canonical).second) continue;
        for (const auto& entry : io::directory_iterator(canonical)) {
          Stop(cancelled);
          try {
            // Explicit roots resolve installation junctions. Do not wander through arbitrary links.
            if (io::is_redirect(entry.symlink_status())) { ++usage.redirects; continue; }
            if (entry.is_directory()) todo.push_back(entry.path());
            else if (entry.is_regular_file()) {
              const auto [size, id] = FileSize(entry.path());
              if (!id.empty() && !identities.insert(id).second) continue;
              usage.bytes[size_t(location.kind)] += size; usage.total += size; ++usage.files;
            }
          } catch (const std::exception&) { Stop(cancelled); ++usage.unreadable; }
        }
      } catch (const std::exception&) { Stop(cancelled); ++usage.unreadable; }
    }
  }
  usage.ready = true;
  return usage;
}
BackupResult BackupUserData(const std::vector<fs::path>& sources, const fs::path& destination,
                            const std::function<bool()>& cancelled,
                            const std::function<void(uintmax_t, uintmax_t)>& progress, const std::vector<Target>& targets) {
  Stop(cancelled);
  if (!destination.is_absolute() || !io::is_directory(destination)) throw std::runtime_error("Selecione uma pasta de destino existente / Select an existing destination folder.");
  auto roots = DistinctFolders(sources);
  const auto parent = Normal(destination);
  std::erase_if(roots, [](const auto& root) { return !io::exists(root); });
  if (roots.empty()) throw std::runtime_error("Nenhum dado de usuário para copiar / No user data to back up.");
  for (const auto& root : roots) if (Under(parent, root))
    throw std::runtime_error("Escolha o destino fora das pastas de usuário / Choose a destination outside user folders.");
  const auto entries = Inventory(roots, cancelled);
  uintmax_t total = 0;
  for (const auto& entry : entries) {
    for (const auto& part : entry.relative) if (!IsSafePackageEntryName(Utf8(part)))
      throw std::runtime_error("Nome de arquivo não portável no backup / Nonportable backup filename: " + Utf8(entry.relative));
    total += entry.size;
  }
  if (io::space(parent).available < total) throw std::runtime_error("Espaço insuficiente para o backup / Not enough space for the backup.");
  const auto stamp = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
  const auto name = "x360n-backup-" + std::to_string(stamp) + "-" + std::to_string(CurrentProcessId());
  const auto staging = parent / ("." + name + ".partial"), final = parent / name;
  if (!io::create_directory(staging)) throw std::runtime_error("Backup staging folder already exists.");
  BackupResult result{final};
  try {
    nlohmann::json manifest{{"format", "x360n-user-backup"}, {"version", 1}, {"roots", nlohmann::json::array()}, {"files", nlohmann::json::array()}};
    for (size_t i = 0; i < roots.size(); ++i) {
      const auto folder = "user-" + std::to_string(i + 1);
      io::create_directory(staging / folder);
      std::string title, name;
      for (const auto& target : targets) if (!target.user_root.empty() && Normal(target.user_root) == roots[i]) {
        title = target.id; name = Utf8(target.user_root.filename()); break;
      }
      if (!name.empty() && !IsSafePackageEntryName(name)) throw std::runtime_error("Nonportable user folder name.");
      manifest["roots"].push_back({{"source", Utf8(roots[i])}, {"folder", folder}, {"title", title}, {"name", name}});
    }
    for (const auto& entry : entries) {
      Stop(cancelled);
      const auto source = roots[entry.root] / entry.relative;
      const auto relative = fs::path("user-" + std::to_string(entry.root + 1)) / entry.relative;
      const auto copy = staging / relative;
      if (entry.directory) { io::create_directories(copy); continue; }
      if (!io::redirected_component(source).empty()) throw std::runtime_error("User data path changed during backup.");
      io::create_directories(copy.parent_path());
      const auto hash = CopyVerified(source, copy, cancelled);
      if (io::file_size(source) != entry.size || io::file_size(copy) != entry.size ||
          io::last_write_time(source) != entry.modified) throw std::runtime_error("Dados alterados ou cópia inválida / User data changed or backup verification failed: " + Utf8(source));
      io::last_write_time(copy, entry.modified);
      const auto portable = relative.generic_u8string();
      manifest["files"].push_back({{"path", std::string(portable.begin(), portable.end())}, {"size", entry.size}, {"sha256", hash}});
      result.bytes += entry.size; ++result.files;
      if (progress) progress(result.bytes, total);
    }
    Stop(cancelled);
    if (Inventory(roots, cancelled) != entries) throw std::runtime_error("Dados alterados durante o backup / User data changed during backup.");
    const auto serialized = manifest.dump(2);
    if (serialized.size() > 64 * 1024 * 1024) throw std::runtime_error("Backup manifest exceeds the supported 64 MiB limit.");
    { io::ofstream out(staging / "backup.json", std::ios::binary); out << serialized << '\n'; out.close();
      if (!out) throw std::runtime_error("Could not write backup manifest."); }
    if (io::exists(final)) throw std::runtime_error("Backup destination already exists.");
#ifdef _WIN32
    io::rename(staging, final, io::if_exists::fail);
#else
    io::rename(staging, final);
#endif
  } catch (...) {
    // Only the directory exclusively created by this operation is disposable.
    std::error_code ec; io::remove_all(staging, ec);
    throw;
  }
  return result;
}

namespace {
using Json = nlohmann::json;
fs::path BackupRelative(const std::string& text) {
  const auto path = PathFromUtf8(text);
  if (text.empty() || path.is_absolute() || path.has_root_name()) throw std::runtime_error("Invalid backup path.");
  for (const auto& part : path) if (!IsSafePackageEntryName(Utf8(part))) throw std::runtime_error("Unsafe backup path.");
  return path;
}
struct ManifestSnapshot { Json data; std::string signature; };
ManifestSnapshot BackupManifest(const fs::path& backup) {
  const auto file = backup / "backup.json";
  if (!io::redirected_component(file).empty() || !io::is_regular_file(file))
    throw std::runtime_error("Backup manifest missing, redirected or too large.");
  const auto size = io::file_size(file);
  if (size > 64 * 1024 * 1024) throw std::runtime_error("Backup manifest exceeds 64 MiB.");
  std::string bytes(size, '\0');
  io::ifstream in(file, std::ios::binary); in.read(bytes.data(), bytes.size());
  if (size_t(in.gcount()) != bytes.size() || in.peek() != std::char_traits<char>::eof()) throw std::runtime_error("Backup manifest changed while reading.");
  auto data = Json::parse(bytes);
  if (data.value("format", std::string{}) != "x360n-user-backup" || data.value("version", 0) != 1 ||
      !data.contains("roots") || !data["roots"].is_array() || data["roots"].empty() || !data.contains("files") || !data["files"].is_array())
    throw std::runtime_error("Formato de backup não suportado / Unsupported backup format.");
  std::set<fs::path> roots, files;
  for (const auto& root : data["roots"]) {
    const auto path = BackupRelative(root.at("folder").get<std::string>());
    if (std::distance(path.begin(), path.end()) != 1 || !roots.insert(path).second)
      throw std::runtime_error("Invalid or duplicate backup store.");
    const auto name = root.value("name", std::string{});
    if (!name.empty() && !IsSafePackageEntryName(name)) throw std::runtime_error("Invalid backup store name.");
  }
  for (const auto& file : data["files"]) {
    const auto path = BackupRelative(file.at("path").get<std::string>());
    const auto hash = file.at("sha256").get<std::string>();
    if (std::distance(path.begin(), path.end()) < 2 || !roots.contains(*path.begin()) || !files.insert(path).second ||
        !file.at("size").is_number_unsigned() || hash.size() != 64 || hash.find_first_not_of("0123456789abcdef") != std::string::npos)
      throw std::runtime_error("Invalid backup file inventory.");
  }
  return {std::move(data), Sha256Hex(std::span{reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size()})};
}
void SafeUserDirectory(const ProjectPaths& paths, const std::vector<Target>& targets, const fs::path& directory) {
  if (directory.empty() || !directory.is_absolute() || Normal(directory) == Normal(directory.root_path()))
    throw std::runtime_error("Unsafe user data directory.");
  std::vector<fs::path> protected_paths{paths.root, paths.inputs(), paths.build(), paths.sdk(),
    paths.local() / "toolchains", paths.local() / "deps", SharedSdkBuildRoot(paths), NativeBuildRoot(paths)};
  for (const auto& target : targets) {
    if (!target.game_root.empty()) protected_paths.push_back(target.game_root);
    if (!target.preparation_source.empty()) protected_paths.push_back(target.preparation_source);
  }
  const auto normal = Normal(directory);
  for (const auto& protected_path : protected_paths) {
    const auto other = Normal(protected_path);
    // A user folder may be inside the installation, never inside its originals/builds.
    if (Under(other, normal) || (other != Normal(paths.root) && Under(normal, other)))
      throw std::runtime_error("Pasta de usuário sobreposta a originais ou builds; selecione uma pasta exclusiva / User folder overlaps originals or builds; choose a dedicated folder.");
  }
}
void RenameNew(const fs::path& from, const fs::path& to) {
  if (io::exists(to)) throw std::runtime_error("Destination already exists: " + Utf8(to));
#ifdef _WIN32
  io::rename(from, to, io::if_exists::fail);
#else
  io::rename(from, to);
#endif
}
}
namespace {
std::vector<BackupStore> DescribeStores(const ManifestSnapshot& snapshot) {
  const auto& data = snapshot.data;
  std::vector<BackupStore> result;
  for (const auto& root : data["roots"]) {
    BackupStore store{root.at("source").get<std::string>(), root.value("title", std::string{}), root.value("name", std::string{}), 0, 0, snapshot.signature};
    for (const auto& file : data["files"]) if (*BackupRelative(file["path"].get<std::string>()).begin() == BackupRelative(root["folder"].get<std::string>())) {
      const auto size = file["size"].get<uintmax_t>();
      if (size > std::numeric_limits<uintmax_t>::max() - store.bytes) throw std::runtime_error("Backup size overflow.");
      store.bytes += size; ++store.files;
    }
    result.push_back(std::move(store));
  }
  return result;
}
}
std::vector<BackupStore> InspectUserBackup(const fs::path& directory) { return DescribeStores(BackupManifest(directory)); }
fs::path RestoreDestination(const ProjectPaths& paths, const std::vector<Target>& targets, const BackupStore& store) {
  fs::path destination = UserDataRoot(paths, paths.local() / "user" / "unused").parent_path();
  if (!store.title.empty()) {
    const auto found = std::find_if(targets.begin(), targets.end(), [&](const auto& target) { return target.id == store.title; });
    if (found != targets.end() && !found->user_root.empty()) destination = found->user_root;
    else destination /= BackupRelative(store.name);
  }
  SafeUserDirectory(paths, targets, destination);
  return destination;
}
RestoreResult RestoreUserData(const ProjectPaths& paths, const std::vector<Target>& targets,
                              const fs::path& backup, size_t store, const std::function<bool()>& cancelled, const std::string& expected_manifest) {
  Stop(cancelled);
  const auto snapshot = BackupManifest(backup);
  const auto stores = DescribeStores(snapshot);
  if (store >= stores.size()) throw std::runtime_error("Backup store not found.");
  if (!expected_manifest.empty() && stores[store].signature != expected_manifest) throw std::runtime_error("Backup changed; select it again.");
  const auto& data = snapshot.data;
  const auto& root = data["roots"][store];
  const auto payload = backup / BackupRelative(root["folder"].get<std::string>());
  const auto destination = RestoreDestination(paths, targets, stores[store]);
  if (!io::redirected_component(destination).empty() || Under(Normal(backup), Normal(destination)) || Under(Normal(destination), Normal(backup)))
    throw std::runtime_error("Backup and restore destination overlap or redirect.");
  if (io::exists(destination) && !io::is_directory(destination)) throw std::runtime_error("Restore destination is not a folder.");
  if (!io::redirected_component(payload).empty()) throw std::runtime_error("Redirected backup store.");
  const auto entries = Inventory({payload}, cancelled);
  struct Expected { uintmax_t size; std::string hash; };
  std::map<fs::path, Expected> expected;
  uintmax_t total = 0;
  for (const auto& file : data["files"]) {
    const auto relative = BackupRelative(file["path"].get<std::string>()).lexically_relative(BackupRelative(root["folder"].get<std::string>()));
    if (relative.empty() || *relative.begin() == "..") continue;
    expected.emplace(relative, Expected{file["size"].get<uintmax_t>(), file["sha256"].get<std::string>()});
    total += file["size"].get<uintmax_t>();
  }
  size_t files = 0;
  for (const auto& entry : entries) if (!entry.directory) {
    ++files;
    const auto found = expected.find(entry.relative);
    if (found == expected.end() || found->second.size != entry.size) throw std::runtime_error("Backup inventory differs from its files.");
  }
  if (files != expected.size()) throw std::runtime_error("Backup files are missing.");
  io::create_directories(destination.parent_path());
  if (io::space(destination.parent_path()).available < total) throw std::runtime_error("Not enough space to restore the backup.");
  const auto stamp = std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
  const auto staging = destination.parent_path() / ("." + Utf8(destination.filename()) + ".restore-" + stamp);
  RestoreResult result; result.directory = destination;
  if (!io::create_directory(staging)) throw std::runtime_error("Restore staging already exists.");
  try {
    for (const auto& entry : entries) {
      Stop(cancelled);
      const auto copy = staging / entry.relative;
      if (entry.directory) { io::create_directories(copy); continue; }
      io::create_directories(copy.parent_path());
      if (!io::redirected_component(payload / entry.relative).empty() ||
          CopyVerified(payload / entry.relative, copy, cancelled) != expected.at(entry.relative).hash)
        throw std::runtime_error("Backup SHA-256 verification failed. Existing data was preserved.");
      io::last_write_time(copy, entry.modified); result.bytes += entry.size; ++result.files;
    }
    Stop(cancelled);
    if (io::exists(destination)) {
      result.previous = destination.parent_path() / ("." + Utf8(destination.filename()) + ".before-restore-" + stamp);
      RenameNew(destination, result.previous);
    }
    try { RenameNew(staging, destination); }
    catch (...) { if (!result.previous.empty()) RenameNew(result.previous, destination); throw; }
  } catch (...) { std::error_code ec; io::remove_all(staging, ec); throw; }
  return result;
}
CleanupPlan PlanStorageCleanup(const ProjectPaths& paths, const std::vector<Target>& targets, StorageCleanup kind,
                                const std::string& id, const std::function<bool()>& cancelled) {
  CleanupPlan plan{kind, id, {}, {}, 0, 0};
  if (kind == StorageCleanup::Diagnostics) plan.directories = {paths.local() / "evidence/logs", paths.runs()};
  else {
    const auto found = std::find_if(targets.begin(), targets.end(), [&](const auto& target) { return target.id == id; });
    if (found == targets.end()) throw std::runtime_error("Select content from the current catalog.");
    if (kind == StorageCleanup::UserData) {
      SafeUserDirectory(paths, targets, found->user_root);
      plan.directories = {found->user_root};
    } else {
      const auto published = found->exe.parent_path();
      if (!Under(Normal(published), Normal(paths.build())) || Normal(published) == Normal(paths.build()))
        throw std::runtime_error("Build directory is outside this installation.");
      if (io::exists(published)) {
        const auto owner_file = published / ".x360n-aot-owner";
        if (!io::is_regular_file(owner_file) || io::file_size(owner_file) > 8192) throw std::runtime_error("Build owner missing or invalid.");
        io::ifstream in(published / ".x360n-aot-owner"); std::string owner; std::getline(in, owner);
        if (!owner.empty() && owner.back() == '\r') owner.pop_back();
        if (owner != id) throw std::runtime_error("Build ownership could not be verified; preserved.");
      }
      plan.directories.push_back(published);
      const auto native = NativeBuildDirectory(paths, published);
      if (native != published) {
        if (io::exists(native)) {
          const auto config = native / "x360n-ninja.json";
          if (!io::is_regular_file(config) || io::file_size(config) > 65536) throw std::runtime_error("Native build owner missing or invalid.");
          io::ifstream in(config); const auto owner = Json::parse(in);
          const auto installation = PathFromUtf8(owner.at("root").get<std::string>()), tree = PathFromUtf8(owner.at("build").get<std::string>());
          if (!installation.is_absolute() || !tree.is_absolute() || Normal(installation) != Normal(paths.root) || Normal(tree) != Normal(native))
            throw std::runtime_error("Native build belongs to another installation; preserved.");
        }
        plan.directories.push_back(native);
      }
    }
  }
  for (auto& directory : plan.directories) {
    if (!io::redirected_component(directory).empty()) throw std::runtime_error("Cleanup refuses redirected directories: " + Utf8(directory));
    directory = Normal(directory);
  }
  plan.directories = DistinctFolders(plan.directories);
  std::vector<fs::path> protected_paths{paths.inputs(), paths.sdk(), paths.local() / "toolchains", paths.local() / "deps", SharedSdkBuildRoot(paths)};
  if (kind != StorageCleanup::UserData) for (const auto& user : UserDataFolders(paths, targets)) protected_paths.push_back(user);
  for (const auto& target : targets) {
    if (!target.game_root.empty()) protected_paths.push_back(target.game_root);
    if (!target.preparation_source.empty()) protected_paths.push_back(target.preparation_source);
  }
  for (const auto& directory : plan.directories) for (const auto& protected_path : protected_paths) {
    const auto normal = Normal(protected_path);
    if (Under(directory, normal) || Under(normal, directory)) throw std::runtime_error("Cleanup overlaps originals, SDK or user data; preserved.");
  }
  std::erase_if(plan.directories, [](const auto& directory) { return !io::exists(directory); });
  const auto entries = Inventory(plan.directories, cancelled);
  Sha256 fingerprint;
  for (const auto& entry : entries) {
    const auto text = std::to_string(entry.root) + ":" + Utf8(entry.relative) + ":" + std::to_string(entry.size) +
        (entry.directory ? ":d\n" : ":f\n");
    fingerprint.Update(std::span{reinterpret_cast<const uint8_t*>(text.data()), text.size()});
    // Plans are transient; preserve every timestamp bit, including libc++'s 128-bit clock.
    const auto ticks = entry.modified.time_since_epoch().count();
    fingerprint.Update(std::span{reinterpret_cast<const uint8_t*>(&ticks), sizeof(ticks)});
    if (!entry.directory) { plan.bytes += entry.size; ++plan.files; }
  }
  plan.signature = ToHex(fingerprint.Finish());
  return plan;
}
void ApplyStorageCleanup(const ProjectPaths& paths, const std::vector<Target>& targets, const CleanupPlan& plan,
                         const std::function<bool()>& cancelled) {
  WorkspaceLease lease(paths);
  const auto fresh = PlanStorageCleanup(paths, targets, plan.kind, plan.target, cancelled);
  if (fresh.directories != plan.directories || fresh.signature != plan.signature)
    throw std::runtime_error("Os arquivos mudaram. Confira e confirme a limpeza novamente / Files changed; review and confirm cleanup again.");
  Stop(cancelled);
  // All paths and ownership have been checked before the first irreversible write.
  for (const auto& directory : fresh.directories) io::remove_all(directory);
}
}  // namespace x360n::desktop
