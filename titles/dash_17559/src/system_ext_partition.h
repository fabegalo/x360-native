#pragma once
#include <rex/filesystem/file_system.h>
#include <rex/string/text.h>
#include <rex/logging/log_category.h>

#include <filesystem>
#include <algorithm>

namespace dash17559 {
// The console's hard drive system extension partition holds the installed
// system packages and their system.manifest, read by the original XAM package
// registry (docs/avatar-system.md §20). The SDK resolves the longest mount prefix;
// this child coexists with its raw-partition provider without replacing its state.
inline bool MountSystemExtPartition(rex::filesystem::IFileSystem& vfs,
                                    const std::filesystem::path& dashboard_root) {
  using namespace rex::filesystem;
  const auto mounts = vfs.GetMounts();
  const auto raw = std::ranges::find_if(mounts, [](const auto& mount) {
    return rex::string::utf8_equal_case(mount.path, "\\Device\\Harddisk0");
  });
  if (raw != mounts.end() && raw->type != ProviderType::kNull &&
      raw->type != ProviderType::kMemory) {
    REXLOG_ERROR("17559: Harddisk0 already has an external storage owner");
    return false;
  }
  const char* path = "\\Device\\Harddisk0\\SystemExtPartition";
  // The original folder stays read only; existing raw handles and data stay valid.
  if (!vfs.Mount({path, ProviderType::kHostDirectory, dashboard_root / "systemext",
                  MountFlags::kNone, {}})) {
    REXLOG_ERROR("17559: could not mount the system extension partition");
    return false;
  }
  return true;
}
}  // namespace dash17559
