#pragma once
// The console drive while a title waits for a disc (XamSwapDisc). The runtime writes `state` in
// the session's tray folder; the launcher answers with `insert`. Both files are replaced whole.
#include <algorithm>
#include <chrono>
#include <filesystem>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <vector>
#include "fs_io.h"

namespace x360n::desktop {
struct DiscRequest {
  enum class Kind { Waiting, Wrong, Returning };
  Kind kind = Kind::Waiting;
  unsigned change = 0;  // counts the runtime's reports, so a repeated wrong disc is a new one
  unsigned wanted = 0, count = 0;
  std::string title_id;
  std::vector<unsigned> available;  // discs this session verified, which can go in the drive
  bool operator==(const DiscRequest&) const = default;
  bool CanInsert(unsigned number) const { return std::find(available.begin(), available.end(), number) != available.end(); }
};
// Nothing while no title waits for a disc.
inline std::optional<DiscRequest> ParseDiscRequest(const std::string& line) {
  DiscRequest request;
  bool waits = false;
  std::istringstream fields(line);
  for (std::string field; fields >> field;) {
    const auto split = field.find('=');
    if (split == std::string::npos) return std::nullopt;
    const auto name = field.substr(0, split), value = field.substr(split + 1);
    std::vector<unsigned> numbers;
    if (name != "status" && name != "title") {
      std::istringstream list(value);
      for (std::string item; std::getline(list, item, ',');) {
        if (item.empty() || item.size() > 9 || item.find_first_not_of("0123456789") != std::string::npos) return std::nullopt;
        numbers.push_back(unsigned(std::stoul(item)));
      }
    }
    const unsigned number = numbers.empty() ? 0 : numbers.front();
    if (name == "status") {
      waits = value == "waiting" || value == "wrong" || value == "returning";
      request.kind = value == "wrong" ? DiscRequest::Kind::Wrong : value == "returning" ? DiscRequest::Kind::Returning : DiscRequest::Kind::Waiting;
    } else if (name == "title") request.title_id = value;
    else if (name == "change") request.change = number;
    else if (name == "wanted") request.wanted = number;
    else if (name == "count") request.count = number;
    else if (name == "discs") request.available = std::move(numbers);
  }
  if (!waits || !request.wanted) return std::nullopt;
  return request;
}
inline std::optional<DiscRequest> ReadDiscRequest(const std::filesystem::path& tray) {
  io::ifstream in(tray / "state", std::ios::binary);
  std::string line;
  if (!in || !std::getline(in, line)) return std::nullopt;
  return ParseDiscRequest(line);
}
// Puts a disc in the drive of the running session. False when the request could not be written.
inline bool InsertDisc(const std::filesystem::path& tray, unsigned number) {
  const auto pending = tray / "insert.new";
  {
    io::ofstream out(pending, std::ios::binary | std::ios::trunc);
    out << number;
    if (!out.flush()) return false;
  }
  // The runtime may be reading an earlier request, which Windows does not let a rename replace.
  std::error_code ec;
  for (int attempt = 0; attempt < 20; ++attempt) {
    io::rename(pending, tray / "insert", ec);
    if (!ec) return true;
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  return false;
}
}  // namespace x360n::desktop
