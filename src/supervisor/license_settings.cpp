#include "license_settings.h"
#include <algorithm>
#include <charconv>
#include <format>
#include <stdexcept>
#include <toml++/toml.hpp>
#include "toml_file.h"

namespace x360n {
namespace {
bool IsTitleId(std::string_view id) {
  return id.size() == 8 && id.find_first_not_of("0123456789ABCDEF") == std::string_view::npos;
}
}
std::optional<uint32_t> LicenseSettings::For(const std::string& title_id) const {
  const auto it = titles.find(title_id);
  return it == titles.end() ? std::nullopt : std::optional(it->second);
}
std::optional<uint32_t> ParseLicenseMask(std::string_view text) {
  const bool hex = text.starts_with("0x") || text.starts_with("0X");
  if (hex) text.remove_prefix(2);
  uint32_t mask = 0;
  const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), mask, hex ? 16 : 10);
  if (error != std::errc{} || end != text.data() + text.size()) return std::nullopt;
  return mask;
}
std::string FormatLicenseMask(uint32_t mask) { return std::format("0x{:X}", mask); }
LicenseSettings LoadLicenseSettings(const ProjectPaths& paths) {
  const auto file = paths.local() / "licenses.toml";
  if (!io::exists(file)) return {};
  const auto table = ParseTomlFile(file);
  const auto* masks = table["license_mask"].as_table();
  if (table["version"].value<int>() != 1 || !masks)
    throw std::runtime_error("Invalid license preferences: " + PathUtf8(file));
  LicenseSettings settings;
  for (const auto& [title, value] : *masks) {
    const auto mask = value.value_exact<int64_t>();
    if (!IsTitleId(title.str()) || !mask || *mask < 0 || *mask > UINT32_MAX)
      throw std::runtime_error("Invalid license preferences: " + PathUtf8(file));
    settings.titles.emplace(title.str(), uint32_t(*mask));
  }
  return settings;
}
void SaveLicenseSettings(const ProjectPaths& paths, const LicenseSettings& settings) {
  for (const auto& [title, mask] : settings.titles)
    if (!IsTitleId(title)) throw std::runtime_error("Invalid title ID for a license preference: " + title);
  const auto file = paths.local() / "licenses.toml";
  auto temp = file; temp += ".tmp";
  io::create_directories(file.parent_path());
  {
    io::ofstream out(temp, std::ios::binary | std::ios::trunc);
    out << "version = 1\n\n[license_mask]\n";
    for (const auto& [title, mask] : settings.titles) out << title << " = " << FormatLicenseMask(mask) << '\n';
    out.close();
    if (!out) throw std::runtime_error("Cannot persist license preferences");
  }
  std::error_code replaced;
  io::rename(temp, file, replaced);
  if (replaced) throw std::runtime_error("Cannot replace license preferences: " + replaced.message());
}
std::vector<std::string> SessionLicenseArguments(const std::vector<std::string>& args,
                                                 std::optional<uint32_t> mask) {
  if (!mask) return args;
  std::vector<std::string> result;
  for (size_t i = 0; i < args.size(); ++i) {
    if (args[i] == "--") throw std::runtime_error("Session manifests cannot terminate option parsing");
    auto name = args[i].substr(0, args[i].find('='));
    std::replace(name.begin(), name.end(), '-', '_');
    if (name == "__license_mask" || name == "__kernel.license_mask" || name == "__runtime.kernel.license_mask") {
      if (args[i].find('=') == std::string::npos && (++i == args.size() || args[i].starts_with("--")))
        throw std::runtime_error("Missing manifest license_mask value");
      continue;
    }
    result.push_back(args[i]);
  }
  result.push_back("--kernel.license_mask=" + std::to_string(*mask));
  return result;
}
}
