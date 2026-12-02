#pragma once
#include "catalog.h"
#include <array>

namespace x360n::desktop {
enum class StorageKind { User, Content, Preparation, Tools, Cache, Application, Count };
struct StorageLocation { StorageKind kind; std::filesystem::path path; };
struct StorageUsage {
  std::array<uintmax_t, size_t(StorageKind::Count)> bytes{};
  uintmax_t total = 0, files = 0, available = 0;
  size_t unreadable = 0, redirects = 0;
  bool ready = false, space_known = false;
};
// Includes preserved default data and the currently configured stores.
std::vector<std::filesystem::path> UserDataFolders(const ProjectPaths&, const std::vector<Target>&);
std::vector<StorageLocation> StorageLocations(const ProjectPaths&, const std::vector<Target>&);
void ValidateBackupDestination(const ProjectPaths&, const std::vector<Target>&, const std::filesystem::path&);
// File sizes, counting shared directory aliases and hard links once; no content reads.
StorageUsage MeasureStorage(const std::vector<StorageLocation>&, const std::filesystem::path& volume,
                            const std::function<bool()>& cancelled = {});
struct BackupResult { std::filesystem::path directory; uintmax_t bytes = 0, files = 0; };
// Creates a new, verified directory backup. Never changes the source or replaces a backup.
// The caller holds the workspace lease until completion.
BackupResult BackupUserData(const std::vector<std::filesystem::path>& sources,
                            const std::filesystem::path& destination,
                            const std::function<bool()>& cancelled = {},
                            const std::function<void(uintmax_t, uintmax_t)>& progress = {},
                            const std::vector<Target>& targets = {});
struct BackupStore { std::string source, title, name; uintmax_t bytes = 0, files = 0; std::string signature; };
std::vector<BackupStore> InspectUserBackup(const std::filesystem::path& directory);
std::filesystem::path RestoreDestination(const ProjectPaths&, const std::vector<Target>&, const BackupStore&);
struct RestoreResult : BackupResult { std::filesystem::path previous; };
RestoreResult RestoreUserData(const ProjectPaths&, const std::vector<Target>&,
                              const std::filesystem::path& backup, size_t store,
                              const std::function<bool()>& cancelled = {}, const std::string& expected_manifest = {});
enum class StorageCleanup { Diagnostics, Preparation, UserData };
struct CleanupPlan {
  StorageCleanup kind;
  std::string target, signature;
  std::vector<std::filesystem::path> directories;
  uintmax_t bytes = 0, files = 0;
};
CleanupPlan PlanStorageCleanup(const ProjectPaths&, const std::vector<Target>&, StorageCleanup,
                                const std::string& target = {}, const std::function<bool()>& cancelled = {});
void ApplyStorageCleanup(const ProjectPaths&, const std::vector<Target>&, const CleanupPlan&,
                         const std::function<bool()>& cancelled = {});
}  // namespace x360n::desktop
