#include "catalog.h"
#include "action_trace.h"
#include "sha256.h"
#include "workspace_lease.h"
#include "digest_batch.h"
#include <algorithm>
#include <array>
#include <chrono>
#include <fstream>
#include <set>
#include <stdexcept>

namespace fs = std::filesystem;
namespace x360n::desktop {
std::vector<Input> RegistrationInputs(const Target& game) {
  if (!game.generic_aot || !InGameLibrary(game)) return game.inputs;
  const Input* entry = nullptr;
  const Input* arcade = nullptr;
  const auto lower = [](std::string text) {
    for (char& c : text) if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
    return text;
  };
  for (const auto& input : game.inputs) {
    const auto name = lower(Utf8(input.destination.lexically_relative(game.game_root)));
    if (name == "default.xex") {
      if (entry) throw std::runtime_error("Ambiguous library entry executable");
      entry = &input;
    } else if (game.library.content_type == "000D0000" && name == "arcadeinfo.xml") {
      if (arcade) throw std::runtime_error("Ambiguous Arcade metadata");
      arcade = &input;
    }
  }
  if (!entry) throw std::runtime_error("Missing library entry executable");
  std::vector<Input> result{*entry};
  if (!arcade) return result;
  // The original dashboard opens ArcadeInfo.xml in the mounted package.
  // Never construct a path from XML. Only select images in the import's
  // verified inventory, with a bounded read for the optional artwork.
  result.push_back(*arcade);
  const auto source = game.preparation_source.empty() ? arcade->destination :
      game.preparation_source / arcade->destination.filename();
  const auto& root = game.preparation_source.empty() ? game.game_root : game.preparation_source;
  if (!io::is_regular_file(source) || !IsWithin(source, root)) return result;
  const auto size = io::file_size(source);
  if (size > 1024 * 1024) return result;
  io::ifstream xml(source, std::ios::binary);
  std::string text(static_cast<size_t>(size), '\0');
  if (!xml.read(text.data(), text.size())) return result;
  // Original packages use UTF-16 (including big endian). Match quoted
  // names in the original encoding; do not interpret XML entities or paths.
  const bool be = text.starts_with("\xfe\xff");
  const bool le = text.starts_with("\xff\xfe");
  std::u16string wide;
  if (be || le) {
    for (size_t i = 2; i + 1 < text.size(); i += 2) {
      const auto hi = static_cast<unsigned char>(text[i + le]);
      const auto lo = static_cast<unsigned char>(text[i + be]);
      wide.push_back(static_cast<char16_t>((hi << 8) | lo));
    }
  }
  const auto normalize = [](auto& value) {
    for (auto& c : value) {
      if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
      if (c == '\\') c = '/';
    }
  };
  const auto quoted = [&](const auto& document, auto path) {
    normalize(path);
    using Char = typename decltype(path)::value_type;
    for (Char quote : {Char('"'), Char('\'')})
      if (document.find(quote + path + quote) != document.npos) return true;
    return false;
  };
  if (be || le) normalize(wide);
  else normalize(text);
  for (const auto& input : game.inputs) {
    if (lower(Utf8(input.destination.extension())) != ".png") continue;
    const auto path = input.destination.lexically_relative(game.game_root);
    if ((be || le) ? quoted(wide, path.u16string()) : quoted(text, Utf8(path))) result.push_back(input);
  }
  return result;
}
namespace {
bool WithinNew(const fs::path& file, const fs::path& root) {
  auto relative = CatalogLaunchVerificationActive()
      ? CatalogVerificationPath(file).lexically_relative(CatalogVerificationPath(root))
      : io::weakly_canonical(file).lexically_relative(io::weakly_canonical(root));
  return !relative.empty() && !relative.is_absolute() && *relative.begin() != "..";
}
const Target& Dependency(const std::vector<Target>& catalog, const std::string& id) {
  auto it = std::find_if(catalog.begin(), catalog.end(), [&](const auto& t) { return t.id == id; });
  if (it == catalog.end()) throw std::runtime_error("Perfil de dependência ausente: " + id);
  return *it;
}
struct Entry { fs::path folder, header; std::string bytes; };
Entry Describe(const Target& session, const Target& game) {
  const auto& c = game.library;
  for (const auto& s : {c.title_id, c.content_type})
    if (s.size() != 8 || s.find_first_not_of("0123456789ABCDEF") != std::string::npos)
      throw std::runtime_error("Identidade de biblioteca inválida.");
  if (session.user_root.empty() || !IsSafePackageEntryName(c.file_name) || c.file_name.size() > 42)
    throw std::runtime_error("Destino de biblioteca inválido.");
  // ReXGlue's XCONTENT_AGGREGATE_DATA ABI (content_manager.h): BE fields,
  // 128 UTF-16 units at 8, 42 filename bytes at 0x108, aligned XUID at 0x138,
  // title ID at 0x140; total 0x148. Zero XUID means shared installed content.
  // No license-mask trailer is created: extraction does not grant a license.
  std::string bytes(0x148, '\0');
  auto be32 = [&](size_t offset, uint32_t v) {
    for (int i = 0; i < 4; ++i) bytes[offset + i] = char(v >> (24 - i * 8));
  };
  be32(0, 1); // SDK DummyDeviceId::HDD
  be32(4, uint32_t(std::stoul(c.content_type, nullptr, 16)));
  be32(0x140, uint32_t(std::stoul(c.title_id, nullptr, 16)));
  const auto name = PathFromUtf8(c.display_name).u16string();
  if (name.empty() || name.size() >= 128) throw std::runtime_error("Nome de conteúdo inválido.");
  for (size_t i = 0; i < name.size(); ++i) {
    bytes[8 + 2 * i] = char(name[i] >> 8); bytes[9 + 2 * i] = char(name[i]);
  }
  bytes.replace(0x108, c.file_name.size(), c.file_name);
  auto base = session.user_root / "0000000000000000" / c.title_id;
  return {base / c.content_type / c.file_name,
          base / "Headers" / c.content_type / (c.file_name + ".header"), bytes};
}
bool Same(const fs::path& file, const std::string& hash) {
  auto d = DigestFile(file); return d && d->sha256 == hash;
}
std::string Hash(const std::string& bytes) {
  return Sha256Hex({reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size()});
}
// A legacy registration may advertise the same package under a content type
// no longer declared by its verified recipe. Never route that path as an alias:
// reconcile enumeration in this dashboard's own store, retaining all payloads.
std::vector<Entry> OtherRegistrations(const Target& session, const Target& game,
                                      const std::vector<Target>& catalog) {
  std::vector<Entry> entries;
  const auto headers = Describe(session, game).header.parent_path().parent_path();
  if (!io::is_directory(headers)) return entries;
  for (const auto& dir : io::directory_iterator(headers)) {
    const auto type = Utf8(dir.path().filename());
    if (!dir.is_directory() || type == game.library.content_type || type.size() != 8 ||
        type.find_first_not_of("0123456789ABCDEF") != std::string::npos) continue;
    const auto& c = game.library;
    if (std::any_of(catalog.begin(), catalog.end(), [&](const auto& other) {
          return other.library.title_id == c.title_id && other.library.file_name == c.file_name &&
                 other.library.content_type == type;
        })) continue;
    auto legacy = game;
    legacy.library.content_type = type;
    auto entry = Describe(session, legacy);
    if (io::exists(entry.header)) entries.push_back(std::move(entry));
  }
  return entries;
}
void CheckObsoleteRegistration(const Target& session, const Target& game, const Entry& entry) {
  if (!WithinNew(entry.header, session.user_root) || !Same(entry.header, Hash(entry.bytes)))
    throw std::runtime_error("Conflicting library metadata differs; preserved: " + Utf8(entry.header));
  std::set<fs::path> expected;
  if (!WithinNew(entry.folder, session.user_root) || io::is_redirect(entry.folder))
    throw std::runtime_error("Redirected obsolete library content; preserved: " + Utf8(entry.folder));
  const auto registered = RegistrationInputs(game);
  for (const auto& input : game.inputs) {
    const auto file = entry.folder / input.destination.lexically_relative(game.game_root);
    // Both historic full installs and entry-only registrations may exist.
    if (game.generic_aot && input.destination != registered.front().destination && !io::exists(file)) continue;
    if (!WithinNew(file, session.user_root) || !Same(file, input.sha256))
      throw std::runtime_error("Conflicting library content differs or is incomplete; preserved: " + Utf8(file));
    expected.insert(file.lexically_normal());
  }
  for (const auto& file : io::recursive_directory_iterator(entry.folder)) {
    if (file.is_redirect() || !WithinNew(file.path(), session.user_root) ||
        (file.is_regular_file() && !expected.contains(file.path().lexically_normal())))
      throw std::runtime_error("Unidentified obsolete library data; preserved: " + Utf8(file.path()));
  }
}
void ArchiveLibraryCaches(const Target& session) {
  // The original dashboard persists its derived enumeration in this system
  // content package, for the shared store and local accounts. Removing a
  // header alone leaves the retired item visible until CDIs is regenerated.
  // Preserve each cache byte-for-byte, only in this dashboard's own storage.
  std::vector<fs::path> caches;
  for (const auto& account : io::directory_iterator(session.user_root)) {
    const auto name = Utf8(account.path().filename());
    if (name.size() != 16 || name.find_first_not_of("0123456789ABCDEF") != std::string::npos) continue;
    // Extended-length Windows paths do not normalize forward slashes.
    const auto cache = (account.path() / "FFFE07DF/00040000/ContentCache.pkg/CDIs.bin").make_preferred();
    if (!io::exists(cache)) continue;
    if (!WithinNew(cache, session.user_root) || io::is_redirect(cache) || !io::is_regular_file(cache))
      throw std::runtime_error("Redirected or invalid dashboard library cache; preserved: " + Utf8(cache));
    caches.push_back(cache);
  }
  const auto archive = session.user_root / ".x360n-library-cache-archive" /
      std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
  for (const auto& cache : caches) {
    const auto saved = archive / cache.lexically_relative(session.user_root);
    if (!WithinNew(saved, session.user_root)) throw std::runtime_error("Redirected library cache archive");
    io::create_directories(saved.parent_path()); io::rename(cache, saved);
  }
}
void ArchiveHeader(const Target& session, const Target& game, const Entry& entry) {
  const auto saved = session.user_root / ".x360n-inactive-headers" /
      (game.id + "-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".header");
  if (!WithinNew(saved, session.user_root)) throw std::runtime_error("Redirected library archive");
  ArchiveLibraryCaches(session);
  io::create_directories(saved.parent_path()); io::rename(entry.header, saved);
}
void CheckSource(const Target& game) {
  if (game.inputs.empty()) throw std::runtime_error("Conteúdo sem inventário verificado.");
  for (const auto& input : RegistrationInputs(game))
    if (!IsWithin(input.destination, game.game_root) || !Same(input.destination, input.sha256))
      throw std::runtime_error("Importe o conjunto completo antes de registrar na biblioteca: " + Utf8(input.destination));
}
std::vector<std::string> InstalledGames(const ProjectPaths& paths, const std::vector<Target>& catalog) {
  std::vector<std::string> ids;
  for (const auto& game : catalog) {
    if (!InGameLibrary(game) || !game.aot || game.library.title_id.empty() || game.inputs.empty()) continue;
    // Most imported games have never been built. Do not rehash their multi-GB
    // inventories for each dashboard while discovering executable entries.
    if (!io::is_regular_file(game.exe) || io::exists(PreparationMarker(paths, game))) continue;
    if (Inspect(paths, game, InspectionMode::Registration).prepared) ids.push_back(game.id);
  }
  return ids;
}
}
// A presence check only decides whether setup has work to do. It never
// authorizes execution. The supervisor always authenticates the registration,
// dependencies and dashboard before publishing X360N_LAUNCH_VERIFIED.
bool NeedsLibraryRegistration(const ProjectPaths& paths, const Target& dashboard,
    const std::vector<Target>& catalog, const std::function<bool()>& cancelled) {
  if (!dashboard.session || !dashboard.launch_library) return false;
  for (const auto& game : catalog) {
    if (cancelled && cancelled()) throw VerificationCancelled();
    if (!InGameLibrary(game) || !game.aot || game.library.title_id.empty() || game.inputs.empty() ||
        !io::is_regular_file(game.exe) || io::exists(PreparationMarker(paths, game))) continue;
    const auto entry = Describe(dashboard, game);
    if (!io::is_regular_file(entry.header) || !OtherRegistrations(dashboard, game, catalog).empty()) return true;
    for (const auto& input : RegistrationInputs(game))
      if (!io::is_regular_file(entry.folder / input.destination.lexically_relative(game.game_root))) return true;
  }
  return false;
}
bool CompleteLibraryPreparation(const ProjectPaths& paths, const Target& target,
    const std::vector<Target>& catalog, const std::function<bool()>& cancelled) {
  ActionTrace trace("preparation.library");
  if (!target.aot || (!target.session && !InGameLibrary(target))) return false;
  std::vector<Target> pending;
  {
    DigestBatch batch(cancelled);
    const auto ready = [&](const Target& item) {
      if (cancelled && cancelled()) throw std::runtime_error("Preparação cancelada.");
      const auto state = Inspect(paths, item);
      return item.aot && state.inputs_ok && state.prepared;
    };
    if (!ready(target)) return false;
    for (const auto& id : target.dependencies)
      if (!ready(Dependency(catalog, id))) return false;
    if (target.session) {
      if (!InspectLibrary(paths, target, catalog).empty())
        pending.push_back(target);
    } else {
      for (const auto& dashboard : catalog) {
        if (!dashboard.session || !dashboard.launch_library || dashboard.inputs.empty() ||
            !io::is_regular_file(dashboard.inputs.front().destination)) continue;
        if (!InspectLibrary(paths, dashboard, {target}).empty())
          pending.push_back(dashboard);
      }
    }
    if (pending.empty()) return true;
  }
  // Release verification handles before publishing/renaming copied files.
  for (const auto& dashboard : pending)
    PrepareLibrary(paths, dashboard, catalog, cancelled);
  DigestBatch verification(cancelled);
  const auto issues = InspectLibrary(paths, target, catalog);
  if (!issues.empty()) throw std::runtime_error(issues.front());
  return true;
}
std::vector<std::string> InspectLibrary(const ProjectPaths& paths, const Target& session, const std::vector<Target>& catalog) {
  std::vector<std::string> issues;
  if (session.session && !session.launch_library) return issues;
  if (!session.session) {
    if (!InGameLibrary(session)) return issues;
    if (!io::is_regular_file(session.exe) || io::exists(PreparationMarker(paths, session))) return issues;
    // A compiled game can still have an interrupted registration. Check only
    // this game in dashboards already imported, without making unrelated games
    // dependencies of its ready state.
    for (const auto& dashboard : catalog) {
      if (!dashboard.session || !dashboard.launch_library || dashboard.inputs.empty() || !io::is_regular_file(dashboard.inputs.front().destination)) continue;
      auto missing = InspectLibrary(paths, dashboard, {session});
      issues.insert(issues.end(), missing.begin(), missing.end());
    }
    return issues;
  }
  for (const auto& id : InstalledGames(paths, catalog)) {
    const auto& game = Dependency(catalog, id);
    if (game.library.title_id.empty()) continue;
    const auto entry = Describe(session, game);
    bool valid = Same(entry.header, Hash(entry.bytes));
    for (const auto& input : RegistrationInputs(game)) {
      auto destination = entry.folder / input.destination.lexically_relative(game.game_root);
      valid = valid && Same(destination, input.sha256);
    }
    if (!valid) issues.push_back("Prepare para registrar o conteúdo verificado na My Games: " + id);
    for (const auto& legacy : OtherRegistrations(session, game, catalog))
      issues.push_back("Conflicting My Games content type; prepare to reconcile verified metadata: " + Utf8(legacy.header));
  }
  return issues;
}
void WithdrawLibrary(const Target& session, const Target& game, const std::vector<Target>& catalog) {
  if (!session.session || session.user_root.empty() || game.library.title_id.empty() || game.inputs.empty() ||
      !io::is_directory(session.user_root)) return;
  auto entries = OtherRegistrations(session, game, catalog);
  entries.insert(entries.begin(), Describe(session, game));
  std::set<fs::path> expected;
  for (const auto& input : game.inputs) expected.insert(input.destination.lexically_relative(game.game_root).lexically_normal());
  // Identify everything before the first write; unknown data is preserved.
  const auto staged = [](fs::path header) { header += ".x360n-library-tmp"; return header; };
  for (const auto& entry : entries) {
    for (const auto& header : {entry.header, staged(entry.header)}) {
      if (!io::exists(header)) continue;
      if (!WithinNew(header, session.user_root) || io::is_redirect(header) || !Same(header, Hash(entry.bytes)))
        throw std::runtime_error("Registro da biblioteca diferente; preservado: " + Utf8(header));
    }
    if (!io::exists(entry.folder)) continue;
    if (!WithinNew(entry.folder, session.user_root) || io::is_redirect(entry.folder) || !io::is_directory(entry.folder))
      throw std::runtime_error("Conteúdo da biblioteca redirecionado; preservado: " + Utf8(entry.folder));
    for (const auto& file : io::recursive_directory_iterator(entry.folder)) {
      const auto type = file.symlink_status().type();
      if (type == fs::file_type::directory) continue;
      // PrepareLibrary leaves interrupted copies beside their destination.
      auto name = Utf8(file.path().lexically_relative(entry.folder).lexically_normal());
      if (const auto at = name.find(".x360n-library-tmp"); at != std::string::npos) name.resize(at);
      if (type != fs::file_type::regular || !expected.contains(PathFromUtf8(name)))
        throw std::runtime_error("Dados não identificados na biblioteca; preservados: " + Utf8(file.path()));
    }
  }
  for (const auto& entry : entries) {
    // Enumeration goes first: the dashboard never lists a partially removed copy.
    if (io::exists(entry.header)) ArchiveHeader(session, game, entry);
    else if (io::exists(entry.folder)) ArchiveLibraryCaches(session);
    io::remove(staged(entry.header));
    io::remove_all(entry.folder);
  }
}
void PrepareLibrary(const ProjectPaths& paths, const Target& session, const std::vector<Target>& catalog,
                    const std::function<bool()>& cancelled) {
  if (!session.session || !session.launch_library) return;
  WorkspaceLease lease(paths);
  auto stop = [&] { if (cancelled && cancelled()) throw std::runtime_error("Registro cancelado. Conteúdo e saves existentes foram preservados."); };
  const auto installed = [&] {
    DigestBatch verification(cancelled);
    CatalogLaunchVerification launch_paths;
    return InstalledGames(paths, catalog);
  }();
  // Withdraw only headers owned by our exact recipe. Keep the game files,
  // profiles and saves intact when a preparation becomes stale or interrupted.
  for (const auto& game : catalog) {
    stop();
    if (!InGameLibrary(game) || !game.aot || game.library.title_id.empty() ||
        std::find(installed.begin(), installed.end(), game.id) != installed.end()) continue;
    const auto entry = Describe(session, game);
    if (!io::exists(entry.header)) continue;
    if (!Same(entry.header, Hash(entry.bytes)) || !WithinNew(entry.header, session.user_root))
      throw std::runtime_error("Existing library header differs; preserved. Repair the registration before launching.");
    ArchiveHeader(session, game, entry);
  }
  for (const auto& id : installed) {
    stop();
    const auto& game = Dependency(catalog, id);
    if (game.library.title_id.empty()) continue;
    CheckSource(game);
    const auto entry = Describe(session, game);
    const auto obsolete = OtherRegistrations(session, game, catalog);
    for (const auto& legacy : obsolete) CheckObsoleteRegistration(session, game, legacy);
    // Preflight the complete installed set before writing. An existing junction
    // from the historical manual install is accepted only for identical bytes;
    // never write through it. New installs use ordinary files, without elevation.
    uintmax_t required = entry.bytes.size();
    if (!WithinNew(entry.header, session.user_root)) throw std::runtime_error("Catálogo fora da pasta de dados selecionada.");
    if (io::exists(entry.header) && !Same(entry.header, Hash(entry.bytes)))
      throw std::runtime_error("Registro existente diferente; preservado: " + Utf8(entry.header));
    const auto registered = RegistrationInputs(game);
    for (const auto& input : registered) {
      auto dest = entry.folder / input.destination.lexically_relative(game.game_root);
      if (io::exists(dest)) {
        if (!Same(dest, input.sha256)) throw std::runtime_error("Conteúdo instalado diferente; preservado: " + Utf8(dest));
      } else {
        if (!WithinNew(dest, session.user_root)) throw std::runtime_error("Destino redirecionado; importação preservada.");
        required += io::file_size(input.destination);
      }
    }
    io::create_directories(session.user_root);
    if (io::space(session.user_root).available < required) throw std::runtime_error("Espaço insuficiente na pasta de dados para a biblioteca.");
    // Withdraw stale derived entries before repairing an older XEX-only registration.
    if (required > entry.bytes.size() && io::exists(entry.header)) ArchiveLibraryCaches(session);
    for (const auto& input : registered) {
      stop();
      auto dest = entry.folder / input.destination.lexically_relative(game.game_root);
      if (io::exists(dest)) continue;
      io::create_directories(dest.parent_path());
      auto tmp = dest; tmp += ".x360n-library-tmp";
      if (io::exists(tmp) && !Same(tmp, input.sha256)) {
        if (!IsWithin(tmp, session.user_root) || io::is_redirect(tmp)) throw std::runtime_error("Cópia temporária redirecionada; preservada.");
        auto interrupted = tmp; interrupted += ".interrupted-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
        io::rename(tmp, interrupted);
      }
      if (!io::exists(tmp)) io::copy_file(input.destination, tmp, fs::copy_options::none);
      if (!Same(tmp, input.sha256)) throw std::runtime_error("Falha na verificação da cópia da biblioteca.");
      io::rename(tmp, dest);
    }
    stop();
    // Publish the enumeration header last: interrupted copies aren't advertised.
    if (!io::exists(entry.header)) {
      io::create_directories(entry.header.parent_path());
      auto tmp = entry.header; tmp += ".x360n-library-tmp";
      if (io::exists(tmp) && !Same(tmp, Hash(entry.bytes))) throw std::runtime_error("Registro temporário diferente; preservado.");
      if (!io::exists(tmp)) {
        io::ofstream out(tmp, std::ios::binary); out.write(entry.bytes.data(), entry.bytes.size());
        out.close(); if (!out) throw std::runtime_error("Não foi possível gravar o catálogo.");
      }
      io::rename(tmp, entry.header);
    }
    for (const auto& legacy : obsolete) {
      stop();
      // Recheck immediately before withdrawing enumeration, retaining the exact
      // header in the existing archive. Unknown metadata/licenses fail closed.
      CheckObsoleteRegistration(session, game, legacy);
      // The SDK also enumerates extracted folders without a header, displaying
      // their package ID. Retain the complete obsolete copy outside that tree.
      const auto saved = session.user_root / ".x360n-inactive-content" /
          (game.id + "-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
      if (!WithinNew(saved, session.user_root)) throw std::runtime_error("Redirected content archive");
      ArchiveLibraryCaches(session);
      io::create_directories(saved.parent_path());
      io::rename(legacy.folder, saved);
      try { ArchiveHeader(session, game, legacy); }
      catch (...) { io::rename(saved, legacy.folder); throw; }
    }
  }
}
}
