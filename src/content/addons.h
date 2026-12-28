#pragma once
#include "catalog.h"

namespace x360n::desktop {
enum class PackageResult {
  Valid, Installed, AlreadyInstalled, WrongTitle, Invalid, Conflict, NoLicense, LicensePresent,
  WrongGame, NotArcade, Unavailable, Limit
};
struct AddonReport {
  unsigned installed = 0, existing = 0, skipped = 0;
  PackageResult result = PackageResult::Invalid;
  std::vector<std::string> names;
};
AddonReport InstallAddons(const ProjectPaths& paths, const Target& dashboard, const Target& game,
    const std::filesystem::path& source, const std::filesystem::path& extractor, const std::filesystem::path& logs,
    const std::function<bool()>& cancelled = {});
PackageResult CheckArcadePackage(const Target& game, const std::filesystem::path& source,
    const std::filesystem::path& extractor, const std::filesystem::path& logs, const std::function<bool()>& cancelled = {});
}  // namespace x360n::desktop
