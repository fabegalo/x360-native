#pragma once
#include "paths.h"
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace x360n {
// The user's value of the runtime setting kernel.license_mask for single titles.
// The runtime owns its default, its meaning and every license decision; nothing
// here is derived from package metadata or written to a package.
struct LicenseSettings {
  std::map<std::string, uint32_t> titles;  // title ID, e.g. 584108B7
  // Absent: the title keeps the runtime default (or its manifest's own value).
  std::optional<uint32_t> For(const std::string& title_id) const;
  bool operator==(const LicenseSettings&) const = default;
};
// Decimal, as the runtime reads it, or hexadecimal with 0x.
std::optional<uint32_t> ParseLicenseMask(std::string_view text);
std::string FormatLicenseMask(uint32_t mask);
LicenseSettings LoadLicenseSettings(const ProjectPaths& paths);
void SaveLicenseSettings(const ProjectPaths& paths, const LicenseSettings& settings);
// Without a value the arguments are returned unchanged.
std::vector<std::string> SessionLicenseArguments(const std::vector<std::string>& args,
                                                 std::optional<uint32_t> mask);
}
