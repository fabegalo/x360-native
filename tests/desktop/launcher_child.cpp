// A supervised fixture, never a title. The frontend launches it as x360n.exe.
#include <chrono>
#include <filesystem>
#include <fstream>
#include <thread>
#include <string>
#include <iostream>
#include "catalog.h"
#include "digest_batch.h"
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif
#include "session_notification.h"
int main(int argc, char** argv) {
  // The frontend now delegates validation to its supervised process. Exercise
  // that same model before recording synthetic title creation in this fixture.
  try {
    std::string root, id, manifest;
    for (int i = 1; i + 1 < argc; ++i) {
      if (std::string(argv[i]) == "--root") root = argv[i + 1];
      if (std::string(argv[i]) == "--catalog-target") id = argv[i + 1];
      if (std::string(argv[i]) == "session") manifest = argv[i + 1];
    }
    if (!id.empty()) {
      x360n::DigestBatch batch;
      const x360n::ProjectPaths paths{x360n::PathFromUtf8(root)};
      x360n::desktop::VerifyCatalogLaunch(paths, x360n::desktop::ReadCatalog(paths), id, x360n::PathFromUtf8(manifest));
    }
  } catch (const std::exception& error) { std::cerr << error.what(); return 3; }
  std::cout << "X360N_LAUNCH_VERIFIED\n" << std::flush;
  std::string mode; std::ifstream("child-mode.txt") >> mode;
  std::ofstream("child-started.txt") << std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now().time_since_epoch()).count();
  std::this_thread::sleep_for(std::chrono::milliseconds(mode == "wait" ? 2000 : 80));
  if (mode == "disc") {
    // A title that waits for disc 2: a wrong disc first, then the right one.
    std::string tray;
    for (int i = 1; i + 1 < argc; ++i) if (std::string(argv[i]) == "--disc-tray") tray = argv[i + 1];
    const auto folder = x360n::PathFromUtf8(tray);
    unsigned change = 0;
    const auto report = [&](const char* status) {
      std::ofstream(folder / "state") << "change=" << ++change << " status=" << status << " title=4D53084D wanted=2 count=2 discs=1,2\n";
    };
    report("waiting");
    for (int left = 1000; left; --left) {
      std::string number;
      { std::ifstream in(folder / "insert"); in >> number; }
      if (!number.empty()) {
        std::error_code ec; std::filesystem::remove(folder / "insert", ec);
        if (number == "2") { std::ofstream(folder / "state") << "change=9 status=idle\n"; break; }
        report("wrong");
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(400));
  }
  if (mode == "unprepared")
    std::cerr << "session: no verified AOT profile for D:\\user\\4D53084D\\00004000\\second-disc\\default.xex (flags 00000000)\n";
  if (mode == "cleanup") {
    std::string event;
    for (int i = 1; i + 1 < argc; ++i) if (std::string(argv[i]) == "--closed-event") event = argv[i + 1];
    // The supervisor's own frame-close channel (event on Windows, FIFO elsewhere).
    try { if (!x360n::SessionNotification(event).Signal()) return 8; } catch (const std::exception&) { return 8; }
    std::ofstream("child-closed.txt") << std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
  }
  std::ofstream("child-ended.txt") << std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now().time_since_epoch()).count();
  return mode == "fail" ? 7 : mode == "unprepared" ? 1 : 0;
}
