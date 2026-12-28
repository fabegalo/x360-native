#pragma once
#include "paths.h"
#include <cstdint>
#include <functional>
#include <span>
#include <stdexcept>
#include <utility>
#include <vector>

namespace x360n { class ReceiptHints; enum class ReceiptHint; }
namespace x360n::desktop {
struct LibraryContent {
  std::string title_id, content_type, file_name, display_name, source_sha256;
};
struct Input {
  std::filesystem::path destination;
  std::string source_name, sha256;
  std::filesystem::path source_relative;
  bool optional = false;  // may be absent; when present it must match
};
struct Target {
  std::string id, label, limitations, label_en, limitations_en;
  std::string kind = "game";
  std::filesystem::path manifest, game_root, user_root, exe;
  std::filesystem::path preparation_source;
  std::vector<Input> inputs;
  std::vector<std::string> dependencies;
  std::vector<std::filesystem::path> runtime_files;
  LibraryContent library;
  bool session = false;
  bool launch_library = false;  // explicit manifest opt-in, independent of opening a dashboard
  bool importable = true;
  bool aot = true, catalogued = false, generic_aot = false;
  std::string title_id, version, media_id, original_name, import_error;
  std::string base_version, region;
  unsigned disc_number = 0, disc_count = 0;
  std::string catalog_id;  // full content identity of the imported record, if any
  // Package icon recorded at import (content-addressed in .local/catalog/thumbnails).
  std::filesystem::path thumbnail;
  std::string thumbnail_sha256;
  std::filesystem::path arcade_package;  // Original location, for explicit read-only package checks.
  std::string update_version;  // Installed delta, separate from the imported base identity.
};
struct InspectionIssue {
  enum Kind { Detail, MissingComponent, ChangedComponent, PrepareRequired, MissingRuntime, Interrupted, StalePreparation, MarkerDetail };
  Kind kind = Detail;
  std::string detail;
  InspectionIssue(const char* text) : detail(text) {}
  InspectionIssue(std::string text) : detail(std::move(text)) {}
  InspectionIssue(Kind code, std::string value = {}) : kind(code), detail(std::move(value)) {}
  std::string Describe(bool english = false) const;
};
struct Inspection {
  bool inputs_ok = true, prepared = false, interrupted = false;
  // Presentation metadata never authenticates content or grants launchability.
  bool verification_pending = false, launch_candidate = false;
  // Preview hint from file times; never a substitute for the full check.
  bool receipt_current = false, receipt_stale = false;
  std::vector<InspectionIssue> issues;
};
// The persistent import record is the only game-library membership authority.
// Compatibility recipes and leftover build outputs never add a game.
inline bool InGameLibrary(const Target& target) {
  return target.kind == "game" && target.catalogued && !target.catalog_id.empty();
}
enum class InspectionMode { Full, Preview, Registration };
// Generic AOT launches from the authenticated import. My Games needs the
// original entry XEX and, for Arcade, the package description and artwork.
std::vector<Input> RegistrationInputs(const Target& game);
bool NeedsLibraryRegistration(const ProjectPaths& paths, const Target& dashboard,
    const std::vector<Target>& catalog, const std::function<bool()>& cancelled = {});
struct ContentIdentity {
  std::filesystem::path file;
  std::string target_id, label, version, kind, problem;
  bool recognized = false;
  bool valid = false;
  std::string sha256, title_id, media_id, original_name;
  std::string base_version, region;
  unsigned disc_number = 0, disc_count = 0;
  uint32_t module_flags = 0, entry_point = 0, image_base = 0, image_size = 0;
  bool resource_only = false;
  std::vector<std::string> imports;
};
// Read-only inspection; recognizing a format is never a compatibility claim.
std::vector<ContentIdentity> IdentifyContent(const std::vector<Target>& targets,
    const std::filesystem::path& source, const std::function<bool()>& cancelled = {});
std::string Utf8(const std::filesystem::path& path);
// Enables protected path reuse only for the launch operation. Ordinary catalog
// opening, imports and preparation retain their existing resolution path.
class CatalogLaunchVerification {
 public:
  CatalogLaunchVerification();
  ~CatalogLaunchVerification();
  CatalogLaunchVerification(const CatalogLaunchVerification&) = delete;
  CatalogLaunchVerification& operator=(const CatalogLaunchVerification&) = delete;
 private:
  bool previous_;
};
bool CatalogLaunchVerificationActive();
std::filesystem::path CatalogVerificationPath(const std::filesystem::path& path);
std::vector<Target> ReadCatalog(const ProjectPaths& paths);
// Durable local game inventory, independent of the AOT recipe catalog.
void ReadImportedGames(const ProjectPaths& paths, std::vector<Target>& targets);
struct OpticalDisc {
  unsigned number = 0;
  std::filesystem::path root;
  std::string xex_sha256;
};
// A verified disc set; inserted is the disc in the drive, zero for none.
struct OpticalDiscSet {
  std::vector<OpticalDisc> discs;
  unsigned inserted = 0;
};
// An imported disc (not a package) that can be placed in the console drive.
bool InsertableDisc(const Target& target);
// The imported discs of member's multi-disc set, lowest number first; just member when it
// is not a disc. The set is one game: its first imported disc stands for it in the launcher.
std::vector<const Target*> OpticalDiscMembers(const std::vector<Target>& catalog, const Target& member);
// A later disc of a set whose earlier disc is imported too.
bool SecondaryDisc(const std::vector<Target>& catalog, const Target& target);
// What target needs prepared besides itself: its dependencies and the other discs of its set,
// whose own executables a console starts too (for example an install disc).
std::vector<std::string> RequiredTargets(const std::vector<Target>& catalog, const Target& target);
// Hashes every input of each disc of member's set; member becomes the inserted disc.
// Ambiguous revisions fail explicitly.
OpticalDiscSet VerifiedOpticalDiscSet(const std::vector<Target>& catalog, const Target& member);
// Read-only, verified media for a running catalog title; no executable preparation
// is needed for a data/installation disc. tray is the session's inserted disc set,
// verified once at session start; a multi-disc title displaces it with its own set.
std::string OpticalDiscArgument(const std::vector<Target>& catalog,
                                const std::filesystem::path& active_root,
                                const OpticalDiscSet& tray = {});
// Generate a deterministic local project from verified content and the pinned SDK.
void GenerateAotProject(const ProjectPaths& paths, const Target& target);
std::vector<ContentIdentity> DiscoverAotModules(const Target& target);
std::string ImportGame(const ProjectPaths& paths, const std::vector<Target>& targets,
    const std::filesystem::path& source, const std::filesystem::path& original,
    const std::function<bool()>& cancelled = {}, bool consume_source = false,
    const std::filesystem::path& extractor = {});
// Presentation only: the recorded icon bytes, or empty when absent or changed.
std::vector<uint8_t> ReadThumbnail(const Target& target);
std::vector<std::string> DetectImportTargets(const std::vector<Target>& targets,
                                            const std::filesystem::path& source,
                                            const std::function<bool()>& cancelled = {});
// Records a listing hint on a Preview inspection (stale withdraws the candidate).
void ApplyReceiptHint(Inspection& state, ReceiptHint hint);
// Refresh failure diagnostics without granting readiness or rechecking inputs.
void RefreshInspectionMarkers(const ProjectPaths& paths, const Target& target, Inspection& state);
// Preview never hashes. With `hints`, a built title's receipt is compared by
// file times (presentation only); sharing one instance examines each file once.
Inspection Inspect(const ProjectPaths& paths, const Target& target, InspectionMode mode = InspectionMode::Full,
                   ReceiptHints* hints = nullptr);
// Complete launch preflight. Caller keeps its DigestBatch alive through the
// supervisor's remaining checks; metadata alone never authorizes execution.
Target VerifyCatalogLaunch(const ProjectPaths& paths, const std::vector<Target>& catalog,
    const std::string& id, const std::filesystem::path& manifest);
// Installs verified dependencies into the selected dashboard's SDK content store.
// The original dashboard still enumerates and launches them through XAM.
std::vector<std::string> InspectLibrary(const ProjectPaths& paths, const Target& session, const std::vector<Target>& catalog);
void PrepareLibrary(const ProjectPaths& paths, const Target& session, const std::vector<Target>& catalog,
                    const std::function<bool()>& cancelled = {});
// Complete registration without rebuilding when the selected build and its
// dependencies are valid. False means compilation/import is still required.
// Never executes a title; the supervisor must still perform launch validation.
bool CompleteLibraryPreparation(const ProjectPaths& paths, const Target& target,
    const std::vector<Target>& catalog, const std::function<bool()>& cancelled = {});
// Withdraws a game's registration and verified copy from one dashboard's store.
// Unidentified data fails closed before any change. The caller holds the lease.
void WithdrawLibrary(const Target& session, const Target& game, const std::vector<Target>& catalog);
// Removes an imported game from the library: its My Games registrations, the
// environment's imported copy and its generated AOT project/build, then the
// catalog record (last, so an interrupted removal can be retried). Saves,
// profiles and the original source are kept; a folder adopted in place is not
// deleted. Never applies to dashboards or catalogue-only recipes.
void RemoveGame(const ProjectPaths& paths, const std::vector<Target>& catalog, const std::string& id);
std::filesystem::path PreparationMarker(const ProjectPaths& paths, const Target& target);
// Validates the entire selected set before any write. Copies only verified missing
// files; existing different bytes are an error. Cancellation leaves valid copies
// reusable, never changes sources or user data. No arbitrary XEX execution.
// `consume_source`: `source` is this import's own extraction (ImportSource),
// deleted afterwards; its verified files become the imported ones by hard link
// where the volume allows, never by a second copy. Never for user originals.
// `source_issues` receives required components not supplied by a partial import,
// distinguishing absent sources from matching names with incompatible bytes.
struct ImportIssue {
  std::filesystem::path destination, source;
  std::string source_name, expected_sha256, actual_sha256;
  uintmax_t actual_size = 0;
  std::string Describe(bool english = false, bool technical = true) const;
};
class ImportError : public std::runtime_error {
 public:
  explicit ImportError(ImportIssue issue);
  ImportIssue issue;
};
size_t Import(const ProjectPaths& paths, const Target& target,
              const std::filesystem::path& source,
              const std::function<bool()>& cancelled = {}, bool allow_partial = false,
              bool consume_source = false, std::vector<ImportIssue>* source_issues = nullptr);

}
