#include "license_settings.h"
#include "scratch.h"
#include <catch2/catch_test_macros.hpp>
#include <fstream>
using namespace x360n;

TEST_CASE("license masks persist per title and an absent title keeps the default", "[license-settings]") {
  const auto root = PathFromUtf8(X360N_SOURCE_ROOT) / ".local/tmp" / UniqueTempPath("license").filename();
  ProjectPaths paths{root};
  CHECK(LoadLicenseSettings(paths) == LicenseSettings{});
  const LicenseSettings saved{{{"00000001", 0}, {"12345678", 1}, {"584108B7", 0xFFFFFFFF}}};
  SaveLicenseSettings(paths, saved);
  CHECK(LoadLicenseSettings(paths) == saved);
  CHECK(saved.For("00000001") == 0u);
  CHECK_FALSE(saved.For("AAAAAAAA"));
  for (const char* invalid : {"", "584108b7", "584108B", "584108B7 = 1\nx"})
    CHECK_THROWS(SaveLicenseSettings(paths, {{{invalid, 1}}}));
  CHECK(LoadLicenseSettings(paths) == saved);
  for (auto text : {"version=1\n", "version=2\n[license_mask]\n", "[license_mask]\n584108B7=1\n",
                    "version=1\n[license_mask]\n584108B7=-1\n", "version=1\n[license_mask]\n584108B7=4294967296\n",
                    "version=1\n[license_mask]\n584108B7='1'\n", "version=1\n[license_mask]\n584108B7=1.0\n",
                    "version=1\n[license_mask]\nother=1\n"}) {
    INFO(text);
    std::ofstream(paths.local() / "licenses.toml", std::ios::trunc) << text;
    CHECK_THROWS(LoadLicenseSettings(paths));
  }
  std::filesystem::remove_all(root);
}
TEST_CASE("license mask text is decimal or prefixed hexadecimal within 32 bits", "[license-settings]") {
  CHECK(ParseLicenseMask("0") == 0u);
  CHECK(ParseLicenseMask("10") == 10u);
  CHECK(ParseLicenseMask("0x10") == 16u);
  CHECK(ParseLicenseMask("0XFFFFFFFF") == 0xFFFFFFFFu);
  CHECK(ParseLicenseMask("4294967295") == 0xFFFFFFFFu);
  for (const char* invalid : {"", "0x", "-1", "+1", " 1", "1 ", "F", "0x1G", "0x100000000", "4294967296"}) {
    INFO(invalid);
    CHECK_FALSE(ParseLicenseMask(invalid));
  }
  for (const uint32_t mask : {0u, 1u, 0x80000001u, 0xFFFFFFFFu}) CHECK(ParseLicenseMask(FormatLicenseMask(mask)) == mask);
}
TEST_CASE("a chosen license mask replaces the manifest value and the default changes nothing", "[license-settings]") {
  const std::vector<std::string> manifest{"--license_mask=2", "--foo=bar", "--license-mask", "3", "--kernel.license_mask=4",
                                          "--kernel.license_mask", "5", "--runtime.kernel.license_mask=6"};
  CHECK(SessionLicenseArguments(manifest, std::nullopt) == manifest);
  CHECK(SessionLicenseArguments(manifest, 0) == std::vector<std::string>{"--foo=bar", "--kernel.license_mask=0"});
  CHECK(SessionLicenseArguments({}, 0xFFFFFFFF) == std::vector<std::string>{"--kernel.license_mask=4294967295"});
  CHECK_THROWS(SessionLicenseArguments({"--license_mask"}, 1));
  CHECK_THROWS(SessionLicenseArguments({"--kernel.license_mask", "--foo"}, 1));
  CHECK_THROWS(SessionLicenseArguments({"--"}, 1));
}
