// Extraction-only process: no PPC execution or title runtime. Its only XEX keys
// are the pinned SDK loader's, used to read a title's own name and icon.
#include "extraction.h"
#include "fs_io.h"
#include "system_update.h"
#include "xex_patch.h"
#include "sha256.h"
#include "paths.h"
#include <rex/bit.h>
#include <algorithm>
#include <vector>
#include <filesystem>
#include <iostream>
#include <string_view>
#include <rex/filesystem/file_system_factory.h>
#include <rex/filesystem/stfs.h>
namespace {
// Read the original package with the same container provider used for imports.
// No extraction directory or second copy of the Arcade game is needed.
int VerifyPackage(const std::filesystem::path& path, std::string expected) {
  auto image = x360n::content::FileSystem().OpenContainer(path);
  if (!image || (*image)->GetType() != rex::filesystem::ContainerType::kSTFS) return 1;
  const auto& container = **image;
  const auto nodes = container.GetNodes();
  if (nodes.empty() || nodes.size() > 65537 || container.GetRoot().children.empty()) return 1;
  std::vector<uint8_t> buffer(1 << 18);
  bool found = false;
  for (const auto& node : nodes.subspan(1)) {
    if (!x360n::IsSafePackageEntryName(node.info.name)) return 1;
    if (rex::HasFlags(node.info.attributes, rex::filesystem::FileAttributes::kDirectory) || !node.info.size) continue;
    auto name = node.info.name;
    for (auto& c : name) if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
    const bool entry = expected != "dlc" && node.parent == 0 && name == "default.xex";
    if (expected != "dlc" && !entry) continue;
    x360n::Sha256 hash;
    for (uint64_t offset = 0; offset < node.info.size;) {
      const auto count = std::min<uint64_t>(buffer.size(), node.info.size - offset);
      const auto read = container.Read(node, offset, {buffer.data(), size_t(count)});
      if (!read || !*read || *read > count) return 1;
      if (entry) hash.Update({buffer.data(), *read});
      offset += *read;
    }
    if (entry && (found || x360n::ToHex(hash.Finish()) != expected)) return 2;
    found = true;
  }
  return found ? 0 : 1;
}
// Writes <destination>/title.txt (UTF-8) and title.png from the XEX's own SPA,
// each only when present. Exit 0 with no files when the title carries none.
int TitleArt(const std::filesystem::path& xex, const std::filesystem::path& destination) {
  if (!x360n::io::create_directory(destination)) throw std::runtime_error("destination already exists");
  const auto spa = x360n::content::ReadXexTitleResource(xex);
  const auto db = x360n::content::FileSystem().OpenXDBF(spa.data(), spa.size());
  if (!db->IsValid()) return 0;
  if (const auto name = db->GetTitle(); !name.empty())
    x360n::io::ofstream(destination / "title.txt", std::ios::binary) << name;
  if (const auto icon = db->GetIcon(); icon && icon.size)
    x360n::io::ofstream(destination / "title.png", std::ios::binary)
        .write(reinterpret_cast<const char*>(icon.buffer), std::streamsize(icon.size));
  return 0;
}
int Run(std::string_view command, const std::filesystem::path& source, const std::filesystem::path& destination) {
  if (command == "verify-package") return VerifyPackage(source, destination.string());
  if (command == "verify-update") {
    const auto version = x360n::content::VerifyTitleUpdate(source, destination);
    if (version.empty()) return 2;
    std::cout << "X360N_UPDATE " << version << '\n';
    return 0;
  }
  if (command == "title-art") return TitleArt(source, destination);
  if (command == "extract-system-update") return x360n::content::ExtractSystemUpdate(source, destination);
  if (command == "extract") return x360n::content::Extract(source, destination);
  if (command == "extract-disc") return x360n::content::ExtractDisc(source, destination);
  std::cerr << "usage: x360n-extract <extract|extract-disc|extract-system-update|title-art> <source> <destination>\n"
               "       x360n-extract verify-package <source> <dlc|default.xex-sha256>\n"
               "       x360n-extract verify-update <default.xex> <default.xexp>\n";
  return 3;
}
}  // namespace
#ifdef _WIN32
int wmain(int argc, wchar_t** argv) {
  try {
    if (argc != 4) return Run({}, {}, {});
    const std::wstring_view command(argv[1]);
    const std::string narrow(command.begin(), command.end());  // commands are ASCII
    return Run(narrow, argv[2], argv[3]);
#else
// Arguments are UTF-8 byte paths, as the supervisor passes them.
int main(int argc, char** argv) {
  try {
    if (argc != 4) return Run({}, {}, {});
    return Run(argv[1], argv[2], argv[3]);
#endif
  } catch (const std::exception& e) {
    std::cerr << "Extraction incomplete: " << e.what() << '\n';
    return 1;
  }
}
