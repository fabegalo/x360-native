// Operations of the launcher. Each runs on the single worker (or the update/hint
// threads), writes only pending results, and posts one event to the controller.
#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <future>
#include <memory>
#include <sstream>
#include <unordered_set>
#include "action_trace.h"
#include "app_controller.h"
#include "aot_pipeline.h"
#include "addons.h"
#include "child_process.h"
#include "digest_batch.h"
#include "host_platform.h"
#include "import_source.h"
#include "preparation.h"
#include "session_notification.h"
#include "app_text.h"
#include "workspace_lease.h"

namespace fs = std::filesystem;
namespace x360n::desktop {
// A snapshot is for presentation only. Navigation never hashes the content.
// Populate it on the worker; operations revalidate before using the files.
std::vector<App::CheckedTarget> CheckContents(const fs::path& root, const std::vector<Target>& targets, InspectionMode mode) {
  ActionTrace trace(mode == InspectionMode::Full ? "content.snapshot" : "content.list");
  std::vector<App::CheckedTarget> checked;
  for (const auto& target : targets) {
    App::CheckedTarget item;
    item.state = Inspect(ProjectPaths{root}, target, mode);
    if (mode == InspectionMode::Full && item.state.inputs_ok) item.library = InspectLibrary(ProjectPaths{root}, target, targets);
    if (target.kind == "dashboard" && !target.inputs.empty()) {
      const auto& first = target.inputs.front();
      const auto file = target.preparation_source.empty() ? first.destination :
          target.preparation_source / first.destination.lexically_relative(target.game_root);
      if (mode == InspectionMode::Preview) item.added = io::is_regular_file(file);
      else { const auto anchor = DigestFile(file); item.added = anchor && anchor->sha256 == first.sha256; }
    }
    item.added = item.added || InGameLibrary(target);
    checked.push_back(std::move(item));
  }
  return checked;
}
// The supervisor can run several games through My Games. Only its final
// markers, not the dashboard exit code, describe each game's last run.
static std::vector<std::pair<size_t, Inspection>> SessionUpdates(const App& a) {
  std::vector<std::pair<size_t, Inspection>> updates;
  if (a.last_action != kLaunch || !a.launch_verified) return updates;
  const ProjectPaths paths{a.root};
  std::unordered_set<std::string> failures;
  std::error_code ec;
  for (io::directory_iterator it(paths.local() / "preparation", ec); !ec && it != io::directory_iterator(); it.increment(ec)) {
    if (it->path().extension() == ".runtime-error") failures.insert(Utf8(it->path().stem()));
  }
  for (size_t i = 0; i < a.targets.size() && i < a.checked.size(); ++i) {
    const auto& game = a.targets[i];
    const auto& previous = a.checked[i].state;
    if (!InGameLibrary(game) || (!previous.interrupted && !failures.contains(game.id))) continue;
    auto state = previous;
    try {
      RefreshInspectionMarkers(paths, game, state);
      updates.emplace_back(i, std::move(state));
    } catch (const fs::filesystem_error&) {
      // Keep the previous warning if the marker cannot be checked.
    }
  }
  return updates;
}
void AdoptSnapshot(App& a) {
  if (!a.pending_snapshot) return;
  a.targets = std::move(a.pending_targets);
  a.checked = std::move(a.pending_checked);
  a.catalog_loaded = true;
  a.pending_snapshot = false;
  ++a.hint_generation;
}
// Second phase of a listing: built titles' receipts by file times, so a row can
// say ready or stale without delaying the list. Presentation only.
void StartHints(App& a) {
  if (a.hint_check.joinable()) a.hint_check.join();
  if (a.root.empty() || a.checked.size() != a.targets.size()) return;
  std::vector<std::pair<size_t, Target>> todo;
  for (size_t i = 0; i < a.targets.size(); ++i) {
    const auto& state = a.checked[i].state;
    if (state.verification_pending && state.launch_candidate && !state.receipt_current && !state.receipt_stale)
      todo.emplace_back(i, a.targets[i]);
  }
  if (todo.empty()) return;
  a.hint_check = std::thread([&a, root = a.root, todo = std::move(todo), generation = a.hint_generation] {
    App::Hints found{generation, {}};
    try {
      ActionTrace trace("ui.hints");
      ReceiptHints hints{ProjectPaths{root}};
      for (const auto& [index, target] : todo) {
        if (a.closing) break;
        found.items.emplace_back(index, hints.Check(target.id, target.manifest, target.exe));
      }
    } catch (const std::exception&) {}  // a hint never fails the listing
    if (!a.closing) Post(a, [found = std::move(found)](App& app) { OnHinted(app, found); });
  });
}
void CheckEnvironmentAsync(App& a, const fs::path& root, bool verify_contents) {
  if (a.busy) return;
  if (a.worker.joinable()) a.worker.join();
  a.pending_root = root; a.pending_full_check = verify_contents; a.busy = true; a.initializing = true; a.cancel = false;
  SetActivity(a, Activity::Check, Tr("Verificando ambiente", "Checking environment"), Tr("Conferindo a instalação em segundo plano.", "Verifying the installation in the background."));
  a.worker = std::thread([&a, root] {
    std::string error;
    try {
      DigestBatch batch([&a] { return a.cancel.load(); });
      VerifyDistribution(a.self.parent_path());
      a.pending_payload = InspectEnvironment(Payload(a), root);
      const auto installed = DigestFile(root / ".local/payload.sha256");
      const auto packaged = DigestFile(Payload(a) / "payload.sha256");
      a.pending_payload_current = a.pending_payload.current && installed && packaged && installed->sha256 == packaged->sha256;
    } catch (const std::exception& e) { error = e.what(); }
    Post(a, [error](App& app) { OnEnvironmentChecked(app, error); });
  });
}

void StartStorageOperation(App& a, int action, fs::path destination, size_t store, std::optional<CleanupPlan> cleanup) {
  if (a.busy || a.root.empty()) return;
  if (a.worker.joinable()) a.worker.join();
  if (a.hint_check.joinable()) a.hint_check.join();
  const bool backup = action == kBackupUserData;
  const bool inspect = action == kSelectBackup;
  const bool restore = action == kRestoreBackup;
  const bool plan = action == kCleanLogs || action == kCleanPreparation || action == kDeleteUserData;
  const bool remove = action == kApplyCleanup;
  a.busy = true; a.cancel = false; a.failed = false; a.result = 0; a.importing = false;
  a.last_action = action; a.last_source = destination; a.storage_deleting = remove;
  a.operation_target = a.selected < a.targets.size() ? a.targets[a.selected].id : std::string{};
  const auto target = a.operation_target;
  const auto signature = restore && store < a.backup_stores.size() ? a.backup_stores[store].signature : std::string{};
  if (inspect) { a.backup_stores.clear(); a.restore_source = destination; a.restore_store = 0; }
  SetActivity(a, Activity::Check, Label(a, action), remove ? Tr("Excluindo os caminhos confirmados. Aguarde a conclusão.", "Deleting the confirmed paths. Wait for completion.") :
    Tr("Conferindo os arquivos em segundo plano. Você pode cancelar.", "Checking files in the background. You can cancel."));
  const auto application = a.self.parent_path();
  a.worker = std::thread([&a, root = a.root, targets = a.targets, application, destination, backup, inspect, restore, plan, remove, action, store, signature, target, cleanup] {
    StorageUsage usage; BackupResult saved; RestoreResult restored; std::vector<BackupStore> stores;
    std::optional<CleanupPlan> proposed; std::vector<fs::path> folders; std::string error;
    try {
      const ProjectPaths paths{root};
      folders = UserDataFolders(paths, targets);
      if (backup) {
        WorkspaceLease lease(paths);
        ValidateBackupDestination(paths, targets, destination);
        auto last = App::Clock::now();
        saved = BackupUserData(folders, destination, [&a] { return a.cancel.load(); }, [&](uintmax_t done, uintmax_t total) {
          if (App::Clock::now() - last < std::chrono::milliseconds(250)) return;
          last = App::Clock::now();
          const auto text = Tr("Copiado e verificado: ", "Copied and verified: ") + FormatBytes(done) + " / " + FormatBytes(total);
          Post(a, [text](App& app) { OnProgress(app, text); });
        }, targets);
      } else if (inspect) stores = InspectUserBackup(destination);
      else if (restore) {
        WorkspaceLease lease(paths);
        restored = RestoreUserData(paths, targets, destination, store, [&a] { return a.cancel.load(); }, signature);
      } else if (plan) {
        proposed = PlanStorageCleanup(paths, targets, action == kCleanLogs ? StorageCleanup::Diagnostics :
            action == kCleanPreparation ? StorageCleanup::Preparation : StorageCleanup::UserData, target, [&a] { return a.cancel.load(); });
      } else if (remove) {
        if (!cleanup) throw std::runtime_error("Cleanup confirmation missing.");
        ApplyStorageCleanup(paths, targets, *cleanup, [&a] { return a.cancel.load(); });
      } else {
        auto locations = StorageLocations(paths, targets);
        if (!application.empty()) locations.push_back({StorageKind::Application, application});
        usage = MeasureStorage(locations, root, [&a] { return a.cancel.load(); });
      }
    } catch (const std::exception& e) { error = e.what(); }
    Post(a, [usage, saved, restored, stores = std::move(stores), proposed, cleanup, folders = std::move(folders), error, backup, inspect, restore, plan, remove](App& app) {
      if (app.worker.joinable()) app.worker.join();
      app.busy = false; app.storage_deleting = false; app.failed = !error.empty();
      app.user_folders = folders;
      app.result = error.empty() ? 1 : app.cancel ? 2 : 3;
      app.result_title = !error.empty() ? (app.cancel ? Tr("Operação cancelada", "Operation cancelled") : Tr("Não foi possível concluir", "Could not finish")) :
          backup ? Tr("Backup concluído", "Backup complete") : restore ? Tr("Backup restaurado", "Backup restored") :
          inspect ? Tr("Backup identificado", "Backup identified") : plan ? Tr("Confira a limpeza", "Review cleanup") :
          remove ? Tr("Limpeza concluída", "Cleanup complete") : Tr("Medição concluída", "Storage measured");
      if (!error.empty()) app.activity_text = error;
      else if (backup) {
        app.last_backup = saved.directory;
        app.activity_text = std::to_string(saved.files) + Tr(" arquivos verificados · ", " verified files · ") + FormatBytes(saved.bytes) + "\n" + Utf8(saved.directory);
        app.storage_usage.ready = false;
      } else if (inspect) {
        app.backup_stores = stores;
        app.activity_text = Tr("Selecione uma pasta do backup e use Restaurar pasta. Os destinos serão os deste computador.", "Select a backup folder and use Restore folder. Destinations will be on this computer.");
      } else if (restore) {
        app.activity_text = std::to_string(restored.files) + Tr(" arquivos verificados. Destino: ", " verified files. Destination: ") + Utf8(restored.directory);
        if (!restored.previous.empty()) app.activity_text += Tr("\nDados anteriores preservados em: ", "\nPrevious data preserved at: ") + Utf8(restored.previous);
        app.storage_usage.ready = false;
      } else if (plan && proposed) {
        app.result = 0;
        std::string text = std::to_string(proposed->files) + Tr(" arquivos · ", " files · ") + FormatBytes(proposed->bytes) + "\n";
        for (const auto& directory : proposed->directories) text += "\n" + Utf8(directory);
        text += proposed->kind == StorageCleanup::UserData ?
            Tr("\n\nApaga os dados completos dessa pasta, incluindo perfis, avatares, saves, caches e cópias de conteúdo. A pasta pode ser compartilhada pela dashboard e por outros conteúdos. Faça backup antes. A exclusão é permanente.",
               "\n\nDeletes this folder's complete data, including profiles, avatars, saves, caches and content copies. The folder may be shared by the dashboard and other content. Back up first. Deletion is permanent.") :
            proposed->kind == StorageCleanup::Preparation ? Tr("\n\nSerá necessário preparar este conteúdo novamente. O SDK compartilhado, os originais e os saves são mantidos.",
               "\n\nThis content must be prepared again. The shared SDK, originals and saves are kept.") :
            Tr("\n\nApaga logs e relatórios de sessões deste projeto. Caches de preparação e dados de usuário são mantidos.",
               "\n\nDeletes this project's logs and session reports. Preparation caches and user data are kept.");
        if (proposed->directories.empty()) { app.result = 1; app.activity_text = Tr("Nada para limpar nesta seleção.", "Nothing to clean in this selection."); }
        else app.prompt = Prompt{Tr("Confirmar exclusão", "Confirm deletion"), text,
            {Tr("Cancelar", "Cancel"), Tr("Excluir permanentemente", "Permanently delete")}, true,
            [confirmed = *proposed](App& next, int answer) { if (answer == 1) StartStorageOperation(next, kApplyCleanup, {}, 0, confirmed); }};
      } else if (remove) {
        app.activity_text = Tr("Os caminhos confirmados foram excluídos. Atualize o uso para medir novamente.", "The confirmed paths were deleted. Refresh usage to measure again.");
        app.storage_usage.ready = false;
        if (cleanup && cleanup->kind == StorageCleanup::Preparation) for (size_t i = 0; i < app.targets.size(); ++i)
          if (app.targets[i].id == cleanup->target && i < app.checked.size()) {
            auto& state = app.checked[i].state;
            state.prepared = state.launch_candidate = state.receipt_current = state.verification_pending = false;
          }
        InspectSelected(app);
      } else {
        app.storage_usage = usage;
        app.activity_text = usage.unreadable ? Tr("Medição parcial: alguns arquivos não puderam ser lidos.", "Partial measurement: some files could not be read.") :
            Tr("Contagem concluída. Use Atualizar uso após mudanças nos arquivos.", "Count complete. Refresh usage after file changes.");
        if (usage.unreadable) app.result = 2;
      }
      app.operation_details = app.activity_text;
    });
  });
}

// ---------- Self-update (installed packages only) ----------
namespace {
std::string Cancelled() { return Tr("Atualização cancelada. Nada foi alterado.", "Update cancelled. Nothing was changed."); }
// HTTPS only, redirects included; the system curl avoids linking a network stack.
void Download(const App& a, const std::string& url, const fs::path& file, int seconds, const std::atomic<bool>& stop) {
  ProcessSpec spec;
  spec.exe = SystemTool("curl");
  spec.args = {"-fsSL", "--proto", "=https", "--proto-redir", "=https", "--connect-timeout", "15", "--max-time", std::to_string(seconds),
               "-A", std::string("x360-native/") + X360N_VERSION, "-H", "Accept: application/vnd.github+json", "-o", Utf8(file), url};
  spec.working_dir = file.parent_path();
  spec.stdout_file = Updates(a) / "curl.log"; spec.stderr_file = Updates(a) / "curl.error.log";
  spec.no_console = true;
  spec.should_cancel = [&stop] { return stop.load(); };
  const auto result = RunProcess(spec);
  if (result.cancelled) throw std::runtime_error(Cancelled());
  if (!result.launched || result.exit_code != 0)
    throw std::runtime_error(Tr("Não foi possível baixar ", "Could not download ") + url + " (" + result.launch_error + " " + DescribeExitCode(result.exit_code) + ")");
}
int64_t Stamp() { return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count(); }
}  // namespace
// Packages ask GitHub Releases once per start; nothing else is sent.
void CheckForUpdate(App& a) {
  if (a.preferences.empty() || a.update_check.joinable()) return;
  a.update_check = std::thread([&a] {
    std::optional<AvailableUpdate> found;
    try {
      io::create_directories(Updates(a));
      const auto list = Updates(a) / "releases.json";
      Download(a, kReleasesApi, list, 30, a.closing);
      io::ifstream in(list, std::ios::binary);
      found = SelectUpdate({std::istreambuf_iterator<char>(in), {}}, X360N_VERSION, a.update_channel);
    } catch (const std::exception&) { found.reset(); }  // offline or rate limited: try again next start
    if (!a.closing) Post(a, [found](App& app) { OnUpdateChecked(app, found); });
  });
}
void StartUpdate(App& a) {
  if (a.busy || !a.update) return;
  if (a.worker.joinable()) a.worker.join();
  const auto update = *a.update;
  a.cancel = false; a.failed = false; a.busy = true; a.result = 0; a.stage = 0; a.last_action = kUpdate;
  a.show_details = false; a.settings = false;
  SetActivity(a, Activity::Import, Tr("Atualizando o aplicativo", "Updating the application"),
    Tr("Baixando a versão ", "Downloading version ") + update.version + Tr(". Seus jogos e configurações serão mantidos.", ". Your games and settings will be kept."),
    {Tr("Download", "Download"), Tr("Verificação", "Verification"), Tr("Instalação", "Installation")});
  a.worker = std::thread([&a, update] {
    std::string error;
    try {
      const auto dir = Updates(a) / update.version;
      io::remove_all(dir);
      io::create_directories(dir / "extract");
      const auto archive = dir / (update.package + PackageArchiveExtension()), checksum = dir / (update.package + PackageArchiveExtension() + ".sha256");
      if (update.archive_sha256.empty()) {
        if (update.checksum_url.empty())
          throw std::runtime_error("Atualização sem SHA-256 verificável. Nada foi alterado.");
        Download(a, update.checksum_url, checksum, 60, a.cancel);
      }
      Download(a, update.archive_url, archive, 3600, a.cancel);
      a.stage = 1;
      Post(a, [](App& app) { OnProgress(app, Tr("Verificando a atualização...", "Verifying the update...")); });
      if (update.archive_sha256.empty())
        VerifyArchive(archive, checksum);
      else
        VerifyArchiveDigest(archive, update.archive_sha256);
      ProcessSpec tar;
      tar.exe = SystemTool("tar"); tar.args = {"-xf", Utf8(archive), "-C", Utf8(dir / "extract")};
      tar.working_dir = dir; tar.stdout_file = dir / "tar.log"; tar.stderr_file = dir / "tar.error.log"; tar.no_console = true;
      tar.should_cancel = [&a] { return a.cancel.load(); };
      const auto extracted = RunProcess(tar);
      if (extracted.cancelled) throw std::runtime_error(Cancelled());
      if (!extracted.launched || extracted.exit_code != 0) throw std::runtime_error(Tr("Não foi possível extrair a atualização. Nada foi alterado.", "Could not extract the update. Nothing was changed."));
      if (a.cancel) throw std::runtime_error(Cancelled());
      a.stage = 2;
      Post(a, [](App& app) { OnProgress(app, Tr("Instalando a atualização...", "Installing the update...")); });
      const auto transaction = Updates(a) / ("txn-" + std::to_string(CurrentProcess()) + "-" + std::to_string(Stamp()));
      ApplyUpdate(a.self.parent_path(), dir / "extract" / update.package, update.version, transaction);
      std::error_code ec; io::remove_all(dir, ec);  // only this download
    } catch (const std::exception& e) { error = e.what(); }
    Post(a, [error](App& app) { OnUpdateFinished(app, error); });
  });
}

// ---------- Preparation stages ----------
std::vector<std::string> PreparationStageNames() {
  return {Tr("Ferramentas", "Tools"), "SDK", Tr("Configuração", "Configuration"), "Codegen",
          Tr("Compilação", "Compilation"), Tr("Verificação", "Verification"), Tr("Registro", "Registration")};
}
// Stages the supervisor's `x360n prepare` reports (aot_pipeline.cpp). Reused
// steps count as done; no percentage is ever derived from them.
int PreparationStage(const std::string& line) {
  const auto space = line.find_last_of(' ');
  const auto name = space == std::string::npos ? line : line.substr(space + 1);
  if (name == "reused-shared-sdk" || name == "sdk-configure" || name == "sdk-build") return 1;
  if (name == "1-configure" || name == "3-reconfigure" || name == "2-tool" || name == "safe-rebuild") return 2;
  if (name == "2-codegen" || name == "reused-codegen") return 3;
  if (name == "4-build") return 4;
  if (name == "prepared" || name == "reused-preparation") return 5;
  return -1;
}

static std::string PackageMessage(PackageResult result) {
  switch (result) {
    case PackageResult::WrongTitle:
      return Tr("O pacote pertence a outro jogo.", "The package belongs to another game.");
    case PackageResult::WrongGame:
      return Tr("O executável difere da versão importada.", "The executable differs from the imported version.");
    case PackageResult::Conflict:
      return Tr("Já existe um pacote diferente com o mesmo identificador. O arquivo foi preservado.",
                "A different package already uses this identifier. The file was preserved.");
    case PackageResult::Limit:
      return Tr("Selecione uma pasta menor com as DLCs deste jogo.", "Choose a smaller folder with DLCs for this game.");
    case PackageResult::Unavailable:
      return Tr("Confira o espaço livre, as permissões e o extrator do launcher.", "Check free space, permissions and the launcher extractor.");
    default: return Tr("Escolha um pacote Xbox 360 original e completo.", "Choose a complete original Xbox 360 package.");
  }
}
void Start(App& a, int action, fs::path source) {
  ActionTrace trace("ui.start");
  if (a.busy || (action != kImport && a.selected >= a.targets.size())) return;
  if (a.root.empty()) throw std::runtime_error("Choose an environment before importing content.");
  if (action == kLaunch && !a.targets[a.selected].session) return;
  if (a.worker.joinable()) a.worker.join();
  a.storage_usage.ready = false;
  a.logs = a.root / ".local/evidence/logs/desktop" / std::to_string(Stamp());
  a.cancel = false; a.failed = false; a.busy = true; a.session = false; a.installing = action == kInstall; a.importing = action == kImport; a.import_recognized = false; a.import_incomplete = false; a.imported_id.clear();
  a.result = 0; a.last_action = action; a.last_source = source;
  const auto target = a.selected < a.targets.size() ? a.targets[a.selected] : Target{};
  a.launch_verified = false;
  a.pending_snapshot = false;
  a.preparing_id = action == kPrepare ? target.id : std::string();
  a.stage = 0;
  if (action == kTitleUpdate)
    SetActivity(a, Activity::Check, Tr("Instalando Title Update", "Installing Title Update"),
                Tr("Conferindo a versão e os arquivos do jogo...", "Checking the game version and files..."));
  else if (PackageAction(action))
    SetActivity(a, Activity::Check, Tr("Instalando DLCs", "Installing DLCs"),
                Tr("Conferindo os pacotes do jogo selecionado...", "Checking packages for the selected game..."));
  else if (action == kImport)
    SetActivity(a, Activity::Import, Tr("Importando conteúdo", "Importing content"), Tr("Verificando o conjunto selecionado antes de copiar...", "Verifying the selected set before copying..."),
      {Tr("Extração", "Extraction"), Tr("Verificação", "Verification"), Tr("Importação", "Import")});
  else if (action == kLaunch)
    SetActivity(a, Activity::Session, Tr("Preparando sessão", "Preparing session"), Tr("Conferindo a integridade antes de abrir a dashboard.", "Verifying integrity before opening the dashboard."));
  else if (action == kVerifyTarget)
    SetActivity(a, Activity::Check, Tr("Conferindo preparação", "Checking preparation"), Tr("Conferindo os arquivos do conteúdo selecionado. Você pode cancelar.", "Checking the selected content. You can cancel."));
  else if (action == kInstall)
    SetActivity(a, Activity::Check, Tr("Instalando componentes", "Installing components"), Tr("Conclua ou cancele pelo instalador da Microsoft e aguarde o retorno.", "Finish or cancel in the Microsoft installer and wait for it to return."));
  else if (action == kRemove)
    SetActivity(a, Activity::Check, Tr("Removendo da biblioteca", "Removing from library"), Tr("Retirando o jogo da My Games e apagando a cópia importada. Saves e perfis são mantidos.", "Withdrawing the game from My Games and deleting the imported copy. Saves and profiles are kept."));
  else
    SetActivity(a, Activity::Prepare, Tr("Preparando conteúdo", "Preparing content"), Tr("Preparando para este computador. Você pode cancelar e continuar depois.", "Preparing for this computer. You can cancel and continue later."),
      PreparationStageNames());
  a.operation_target = target.id;
  a.disc_request.reset(); a.disc_inserting = 0;
  a.disc_channel = a.logs / "disc-tray";
  a.show_details = false; a.settings = false;
  const bool capture_crash = a.capture_crash;
  // A removed or changed import leaves the drive empty rather than failing the session.
  const auto tray = std::find_if(a.targets.begin(), a.targets.end(), [&](const auto& t) { return t.id == a.tray_disc; });
  const std::string tray_disc = tray != a.targets.end() && InsertableDisc(*tray) ? a.tray_disc : std::string();
  const auto console = ConsoleDashboard(a, a.targets.size());
  a.worker = std::thread([&a, target, action, source, capture_crash, tray_disc, console] {
    auto progress = [&a](std::string text) { Post(a, [text = std::move(text)](App& app) { OnProgress(app, text); }); };
    auto verify_target = [&] {
      if (!a.pending_snapshot) { a.pending_targets = a.targets; a.pending_checked = a.checked; }
      auto check = [&](const std::string& id) -> Inspection {
        auto it = std::find_if(a.pending_targets.begin(), a.pending_targets.end(), [&](const auto& t) { return t.id == id; });
        if (it == a.pending_targets.end()) {
          Inspection missing; missing.inputs_ok = false;
          missing.issues.push_back("Required preparation profile is missing: " + id); return missing;
        }
        progress(Tr("Conferindo ", "Verifying ") + (english ? it->label_en : it->label));
        auto& item = a.pending_checked.at(size_t(it - a.pending_targets.begin()));
        item.state = Inspect(ProjectPaths{a.root}, *it); item.library.clear();
        if (item.state.prepared) item.library = InspectLibrary(ProjectPaths{a.root}, *it, a.pending_targets);
        if (!item.library.empty()) item.state.prepared = false;
        return item.state;
      };
      auto state = check(target.id);
      for (const auto& dep : RequiredTargets(a.targets, target)) {
        const auto dependency = check(dep);
        state.inputs_ok = state.inputs_ok && dependency.inputs_ok;
        state.prepared = state.prepared && dependency.prepared;
        state.issues.insert(state.issues.end(), dependency.issues.begin(), dependency.issues.end());
      }
      a.pending_snapshot = true;
      return state;
    };
    auto finish = [&](const std::string& message, std::function<std::string(bool)> describe_import = {}) {
      ActionTrace trace("operation.finish");
      // Session completion must never wait for an unrelated catalog/hash scan.
      try { if (action != kLaunch && action != kVerifyTarget && (!PackageAction(action) || action == kTitleUpdate) && !a.cancel.load()) {
        DigestBatch batch([&a] { return a.cancel.load(); });
        a.pending_targets = action == kImport || action == kRemove || action == kTitleUpdate ? ReadCatalog(ProjectPaths{a.root}) : a.targets;
        a.pending_checked = CheckContents(a.root, a.pending_targets, InspectionMode::Preview);
        a.pending_snapshot = true;
        if (action == kPrepare && !a.failed) verify_target();
      } }
      catch (const std::exception& error) { a.failed = true; Post(a, [text = std::string(error.what())](App& app) { OnFinished(app, text); }); return; }
      io::ofstream(a.logs / "result.txt", std::ios::binary) << message << '\n';
      Post(a, [message, describe_import = std::move(describe_import), updates = SessionUpdates(a)](App& app) mutable {
        if (app.cancel.load()) describe_import = {};
        app.import_diagnostic = std::move(describe_import);
        for (auto& [index, state] : updates) app.checked.at(index).state = std::move(state);
        OnFinished(app, message);
        if (app.import_diagnostic) app.activity_text = app.import_diagnostic(false);
      });
    };
    try {
      io::create_directories(a.logs);
      if (!a.preferences.empty()) {
        ActionTrace trace("environment.preflight");
        VerifyDistribution(a.self.parent_path());
        if (!InspectEnvironment(Payload(a), a.root).current)
          throw std::runtime_error("Esta instalação precisa ser atualizada. Selecione novamente o ambiente em Configurações. Seus jogos e dados serão preservados.");
      }
      if (action == kTitleUpdate) {
        const auto status = InstallTitleUpdate(ProjectPaths{a.root}, target, source, Extractor(a), a.logs,
                                               [&] { return a.cancel.load(); });
        a.failed = status != PackageResult::Installed && status != PackageResult::AlreadyInstalled;
        if (status == PackageResult::Installed)
          finish(Tr("Title Update instalado. Selecione Preparar no jogo antes de abri-lo pela My Games.",
                    "Title Update installed. Select Prepare for this game before opening it in My Games."));
        else if (status == PackageResult::AlreadyInstalled)
          finish(Tr("Este Title Update já está instalado.", "This Title Update is already installed."));
        else if (status == PackageResult::UnsupportedUpdate)
          finish(Tr("Use um jogo de um único módulo e disco, com um pacote que contenha apenas default.xexp (até 256 MiB).",
                    "Use a single-module, single-disc game and a package containing only default.xexp (up to 256 MiB)."));
        else finish(PackageMessage(status));
        return;
      }
      if (PackageAction(action)) {
        const auto cancel = [&] { return a.cancel.load(); };
        if (console >= a.targets.size()) throw std::runtime_error(Tr("Escolha uma dashboard.", "Choose a dashboard."));
        const auto report = InstallAddons(ProjectPaths{a.root}, a.targets[console], target, source, Extractor(a), a.logs, cancel);
        a.failed = !report.installed && !report.existing;
        std::string message = Tr("Instaladas: ", "Installed: ") + std::to_string(report.installed) +
            Tr(" · Já instaladas: ", " · Already installed: ") + std::to_string(report.existing) +
            Tr(" · Ignoradas: ", " · Skipped: ") + std::to_string(report.skipped);
        if (report.skipped || a.failed) message += "\n" + PackageMessage(report.result);
        else message += Tr("\nAbra o jogo pela dashboard selecionada.", "\nOpen the game from the selected dashboard.");
        if (!report.names.empty()) {
          io::ofstream names(a.logs / "installed-packages.txt", std::ios::binary);
          for (const auto& name : report.names) names << name << '\n';
        }
        finish(message);
        return;
      }
      if (action == kRemove) {
        // A multi-disc game goes whole: its later discs first, so a failure keeps it listed.
        const auto members = OpticalDiscMembers(a.targets, target);
        for (auto disc = members.rbegin(); disc != members.rend(); ++disc)
          RemoveGame(ProjectPaths{a.root}, a.targets, (*disc)->id);
        finish((english ? target.label_en : target.label) + "\n" + Tr("Removido da biblioteca e da My Games. Saves, perfis e o arquivo original foram mantidos.", "Removed from the library and My Games. Saves, profiles and the original file were kept.")); return;
      }
      if (action == kPrepare && !target.aot) throw std::runtime_error("Import a valid XEX game before preparation.");
      // The selected game goes first; the other discs of its set are prepared with it.
      std::vector<Target> discs{target};
      if (action == kPrepare) for (const auto& disc : OpticalDiscMembers(a.targets, target))
        if (disc->id != target.id && disc->aot && disc->import_error.empty()) discs.push_back(*disc);
      if (action == kPrepare) for (const auto& disc : discs) if (!disc.preparation_source.empty())
        Import(ProjectPaths{a.root}, disc, disc.preparation_source, [&] { return a.cancel.load(); });
      auto complete = [&] {
        for (const auto& disc : discs)
          if (!CompleteLibraryPreparation(ProjectPaths{a.root}, disc, a.targets, [&] { return a.cancel.load(); })) return false;
        return true;
      };
      if (action == kPrepare || action == kVerifyTarget || action == kLaunch) {
        ActionTrace trace("launch.preflight");
        if (action == kPrepare || (action == kLaunch &&
            NeedsLibraryRegistration(ProjectPaths{a.root}, target, a.targets, [&] { return a.cancel.load(); }))) {
          progress(Tr("Conferindo a preparação e concluindo o registro na My Games...", "Checking preparation and completing My Games registration..."));
          if (complete()) {
            if (action == kPrepare) {
              a.stage = 7;
              finish(Tr("Preparação concluída. Conteúdo verificado e registrado na My Games.", "Preparation complete. Content verified and registered in My Games.")); return;
            }
          } else if (action == kLaunch) {
            const auto state = verify_target();
            std::string reason = Tr("A preparação mudou. Selecione Preparar para atualizar os componentes antes de iniciar.", "Preparation changed. Select Prepare to update components before starting.");
            for (const auto& issue : state.issues) reason += "\n" + issue.Describe(english);
            throw std::runtime_error(reason);
          }
        }
        if (action != kLaunch) {
          DigestBatch batch([&a] { return a.cancel.load(); });
          const auto state = verify_target();
          if (action == kVerifyTarget) {
            finish(Tr("Verificação concluída. Consulte o estado e o Diagnóstico do título.", "Verification finished. See the title's status and Diagnostics.")); return;
          }
          if (!state.inputs_ok)
            throw std::runtime_error(Tr("O conteúdo mudou desde a verificação. Confira os detalhes e prepare novamente.", "Content changed since verification. Check details and prepare again."));
        }
      }
      if (action == kImport) {
        ImportSource content(source, Extractor(a), a.logs,
          [&] { return a.cancel.load(); }, [&] {
            progress(Tr("Extraindo o conteúdo...\nIsso pode levar alguns minutos. Você pode cancelar; o arquivo original será preservado.", "Extracting content...\nThis may take a few minutes. You can cancel; the original file will be preserved."));
          }, [&](const std::string& stage) { progress(stage); });
        if (content.system_update()) {
          const auto it = std::find_if(a.targets.begin(), a.targets.end(), [](const auto& t) { return t.id == "dash_17559"; });
          if (it == a.targets.end()) throw std::runtime_error("Falta o perfil de preparação Retail 17559 nesta instalação.");
          a.stage = 2; a.imported_id = it->id;
          progress(Tr("Dashboard Xbox 360 — Retail 17559: adicionando componentes verificados...", "Xbox 360 Dashboard — Retail 17559: adding verified components..."));
          std::vector<ImportIssue> source_issues;
          Import(ProjectPaths{a.root}, *it, content.path(), [&] { return a.cancel.load(); }, true, content.extracted(), &source_issues);
          a.import_recognized = true;
          const auto state = Inspect(ProjectPaths{a.root}, *it);
          a.import_incomplete = !state.inputs_ok;
          if (!state.inputs_ok && source_issues.empty()) throw std::runtime_error(Tr("Os arquivos mudaram durante a importação. Confira os originais e importe novamente.", "Files changed during import. Check your originals and import again."));
          auto describe = [target = *it, source_issues, report = content.report()](bool technical) { return ImportReport(target, source_issues, report, technical); };
          finish(describe(true), describe); return;
        }
        a.stage = 1;
        progress(Tr("Identificando o conteúdo...\nConferindo os arquivos antes de adicionar.", "Identifying the content...\nChecking the files before adding."));
        if (io::is_directory(content.path()) && io::is_regular_file(content.path() / "default.xex")) {
          a.stage = 2;
          a.imported_id = ImportGame(ProjectPaths{a.root}, a.targets, content.path(), source, [&] { return a.cancel.load(); }, content.extracted(), Extractor(a));
          a.import_recognized = true;
          finish(Tr("Jogo adicionado à Biblioteca.", "Game added to Library.")); return;
        }
        const auto found = IdentifyContent(a.targets, content.identity_path(), [&] { return a.cancel.load(); });
        std::vector<std::string> ids;
        for (const auto& item : found) if (item.recognized && std::find(ids.begin(), ids.end(), item.target_id) == ids.end()) ids.push_back(item.target_id);
        if (ids.size() > 1) throw std::runtime_error(Tr("Há mais de uma versão nesta pasta. Escolha a subpasta da versão que deseja adicionar. Nada foi copiado.", "This folder contains multiple versions. Choose the version's subfolder. Nothing was copied."));
        if (ids.empty()) {
          std::string message = Tr("Nenhum jogo compatível foi encontrado. O original foi preservado. Selecione outra ISO, pacote Xbox 360 ou pasta extraída.", "No compatible game was found. The original was preserved. Choose another ISO, Xbox 360 package, or extracted folder.");
          if (!found.empty()) message = (english ? "Content identified" : found.front().label) + (found.front().version.empty() ? "" : " — " + found.front().version) + "\n" + (english ? "No preparation is available for this file. Select supported, complete extracted content." : found.front().problem);
          finish(message); return;
        }
        auto selected = *std::find_if(a.targets.begin(), a.targets.end(), [&](const auto& t) { return t.id == ids.front(); });
        if (selected.kind == "game") {
          a.imported_id = ImportGame(ProjectPaths{a.root}, a.targets, content.path(), source, [&] { return a.cancel.load(); }, content.extracted(), Extractor(a));
          a.import_recognized = true;
          finish(Tr("Jogo adicionado à Biblioteca.", "Game added to Library.")); return;
        }
        a.imported_id = selected.id;
        if (!selected.importable) { finish((english ? selected.label_en : selected.label) + "\n" + Tr("Esta versão foi reconhecida. Preparação ainda indisponível; consulte o Diagnóstico.", "This version was recognized. Preparation is not yet available; see Diagnostics.")); return; }
        a.stage = 2;
        progress(Tr("Conferindo e adicionando o conteúdo extraído...", "Checking and adding the extracted content..."));
        std::vector<ImportIssue> source_issues;
        Import(ProjectPaths{a.root}, selected, content.path(), [&] { return a.cancel.load(); }, !content.extracted(), content.extracted(), &source_issues);
        a.import_recognized = true;
        a.import_incomplete = !source_issues.empty();
        auto describe = [selected, source_issues](bool technical) { return ImportReport(selected, source_issues, {}, technical); };
        finish(describe(true), describe); return;
      }
#ifdef _WIN32
      // Consent belongs to this preparation, including its dependencies and
      // discs. Wait only after the offline process has released its leases.
      bool downloads_allowed = false;
      auto request_downloads = [&](bool tools) {
        auto response = std::make_shared<std::promise<bool>>();
        auto answer = response->get_future();
        Post(a, [response = std::move(response), tools](App& app) {
          if (app.cancel) { response->set_value(false); return; }
          const auto reason = tools ?
            Tr("Faltam ferramentas ou componentes do SDK para esta preparação.",
               "This preparation needs missing build tools or SDK components.") :
            Tr("Falta baixar o AMD FidelityFX para esta preparação.",
               "This preparation needs to download AMD FidelityFX.");
          app.prompt = Prompt{Tr("Download necessário", "Download required"),
            reason + Tr("\n\nPermitir que o aplicativo baixe os componentes necessários agora? Os arquivos já verificados serão reutilizados.",
                        "\n\nAllow the app to download the required components now? Verified files will be reused."),
            {Tr("Baixar e continuar", "Download and continue"), Tr("Cancelar", "Cancel")}, false,
            [response](App&, int choice) { response->set_value(choice == 0); }};
        });
        const auto cancelled = Tr("Preparação cancelada.", "Preparation cancelled.");
        while (answer.wait_for(std::chrono::milliseconds(100)) != std::future_status::ready)
          if (a.cancel) throw std::runtime_error(cancelled);
        if (a.cancel || !answer.get()) {
          a.cancel = true;
          throw std::runtime_error(cancelled);
        }
        downloads_allowed = true;
      };
#endif
      auto run = [&](fs::path exe, std::vector<std::string> args, const std::string& label, uintptr_t closed_event = 0) {
        ProcessSpec spec;
        spec.exe = exe; spec.args = args; spec.working_dir = a.root;
        spec.stdout_file = a.logs / (label + ".log"); spec.stderr_file = a.logs / (label + ".error.log");
        spec.no_console = true;
        spec.collect_metrics = action == kPrepare && (ActionTrace::Enabled() || std::getenv("X360N_PREPARATION_METRICS"));
        if (action != kInstall) spec.should_cancel = [&] { return a.cancel.load(); };
        std::optional<DiscRequest> asked;
        if (action == kLaunch) spec.on_tick = [&] {
          auto request = ReadDiscRequest(a.disc_channel);
          if (request == asked) return;
          asked = request;
          Post(a, [request](App& app) { OnDiscRequest(app, request); });
        };
        if (action == kLaunch) spec.on_started = [&] { Post(a, [](App& app) { OnSessionStarted(app); }); };
        spec.notification_event = closed_event;
        spec.on_notification = [&] { Post(a, [](App& app) { OnSessionClosed(app); }); };
        auto next_sample = std::chrono::steady_clock::now();
        std::string previous_stage;
        if (action == kPrepare) spec.on_tick = [&] {
          const auto now = std::chrono::steady_clock::now();
          if (now < next_sample) return;
          next_sample = now + std::chrono::milliseconds(500);
          // Read only the current step's bounded log tail, on the process
          // worker. Never rescan whole logs or extraction trees on the UI thread.
          io::ifstream in(spec.stdout_file, std::ios::binary | std::ios::ate);
          if (!in) return;
          const auto size = in.tellg();
          in.seekg(std::max<std::streamoff>(0, static_cast<std::streamoff>(size) - 65536));
          std::string last;
          for (std::string line; std::getline(in, line);) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line.starts_with("X360N_STAGE ")) last = line.substr(12);
          }
          if (last.empty() || last == previous_stage) return;
          previous_stage = last;
          const int mapped = label == "tools" ? 0 : PreparationStage(last);
          if (mapped > a.stage.load()) a.stage = mapped;
          if (mapped >= 0)
            progress(Tr("Preparação: ", "Preparation: ") + PreparationStageNames().at(mapped));
        };
        auto result = RunProcess(spec);
        if (spec.collect_metrics) {
          io::ofstream metrics(a.logs / "preparation-metrics.tsv", std::ios::app);
          // Whole process-tree totals, including every compiler worker.
          metrics << label << '\t' << result.duration.count() << '\t' << result.exit_code
                  << '\t' << result.cancelled << '\t' << result.timed_out;
          if (result.metrics) {
            const auto& m = *result.metrics;
            metrics << '\t' << m.cpu_us << '\t' << m.read_bytes << '\t' << m.read_operations
                    << '\t' << m.write_bytes << '\t' << m.peak_job_commit_bytes;
          } else metrics << "\tunavailable";
          metrics << '\n';
        }
        std::string launch_detail;
        if (action == kLaunch) {
          // The supervisor performs the complete preflight. Consume its bounded
          // status record only after exit; never rehash the launch closure here.
          io::ifstream verified(spec.stdout_file, std::ios::binary);
          std::string prefix(65536, '\0');
          verified.read(prefix.data(), std::streamsize(prefix.size()));
          prefix.resize(size_t(verified.gcount()));
          a.launch_verified = prefix.find("X360N_LAUNCH_VERIFIED\n") != std::string::npos ||
                              prefix.find("X360N_LAUNCH_VERIFIED\r\n") != std::string::npos;
          if (result.exit_code != 0 || !result.launched) {
            io::ifstream error(spec.stderr_file, std::ios::binary);
            launch_detail.resize(4096); error.read(launch_detail.data(), std::streamsize(launch_detail.size()));
            launch_detail.resize(size_t(error.gcount()));
          }
        }
        if (result.cancelled) throw std::runtime_error("Preparação cancelada. Os originais e dados de usuário foram preservados; tente preparar novamente para retomar as etapas válidas.");
        if (!result.launched || result.exit_code != 0) {
#ifdef _WIN32
          if (action == kPrepare && !downloads_allowed && result.launched && !result.timed_out &&
              result.exit_code == kExitDownloadRequired) {
            request_downloads(label == "tools");
            return false;
          }
#endif
          if (action == kPrepare && result.launched) {
            // Match known stages only. Git stderr can include private URLs.
            io::ifstream error(spec.stderr_file, std::ios::binary);
            std::string detail(8192, '\0');
            error.read(detail.data(), std::streamsize(detail.size()));
            detail.resize(size_t(error.gcount()));
            if (detail.find("Preparation fidelityfx-fetch failed") != std::string::npos)
              throw std::runtime_error(Tr(
                  "Não foi possível baixar o AMD FidelityFX. Verifique a conexão e tente preparar novamente. Não é preciso entrar no GitHub.",
                  "Could not download AMD FidelityFX. Check your connection and retry preparation. No GitHub sign-in is required."));
          }
          throw std::runtime_error(Tr("A etapa ", "Step ") + label + Tr(" não concluiu. ", " failed. ") + result.launch_error + " " + DescribeExitCode(result.exit_code) +
              (launch_detail.empty() ? "" : "\n" + launch_detail) + Tr("\nDiagnóstico local: ", "\nLocal diagnostics: ") + Utf8(a.logs));
        }
        return true;
      };
      if (action == kLaunch) {
        SessionNotification notification({}, true);
        io::create_directories(a.disc_channel);
        progress(Tr("Conferindo ", "Verifying ") + (english ? target.label_en : target.label));
        std::vector<std::string> args{"--root", Utf8(a.root), "session", Utf8(target.manifest), "--catalog-target", target.id, "--timeout", "0", "--closed-event", notification.name()};
        if (capture_crash) args.push_back("--crash-stack");
        if (!tray_disc.empty()) { args.push_back("--insert-disc"); args.push_back(tray_disc); }
        args.push_back("--disc-tray"); args.push_back(Utf8(a.disc_channel));
        if (!a.session_user_data.empty()) { args.push_back("--user-data-root"); args.push_back(Utf8(a.session_user_data)); }
        run(Supervisor(a), args, "session", notification.handle());
        finish(Tr("Sessão encerrada.", "Session ended."));
        return;
      }
#ifdef _WIN32
      const auto powershell = SystemTool("WindowsPowerShell/v1.0/powershell");
      // Before any tool names them: Git, CMake and Ninja need short real
      // folders for the build tools and the SDK.
      PlaceDependencyFolders(ProjectPaths{a.root});
      if (action == kInstall) {
        run(powershell, {"-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-File", Utf8(ToolPath(a.root / "scripts/setup/install-build-tools.ps1")), "-AllowInstallation"}, "msvc");
        finish(Tr("Instalador encerrado. Verifique as dependências novamente antes de preparar.", "Installer closed. Recheck dependencies before preparing.")); return;
      }
      // Pinned Git/CMake/Ninja/LLVM; the shared preparation then runs natively.
      auto tool_args = std::vector<std::string>{"-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-File", Utf8(ToolPath(a.root / "scripts/prepare-tools.ps1")), "-UpdateDependencies"};
      progress(Tr("Verificando os componentes necessários...", "Checking required components..."));
      if (!run(powershell, tool_args, "tools")) {
        tool_args.push_back("-AllowDownloads");
        run(powershell, tool_args, "tools");
      }
#else
      if (action == kInstall) throw std::runtime_error("System installers are only offered on Windows.");
      progress(Tr("Verificando os componentes necessários...", "Checking required components..."));
      std::string missing;
      for (const char* tool : {"clang", "clang++", "cmake", "ninja", "git"}) {
        try { (void)FindHostTool(tool); } catch (const std::exception&) { missing += std::string(missing.empty() ? "" : ", ") + tool; }
      }
      if (!missing.empty()) throw std::runtime_error(Tr("Ferramentas de compilação ausentes no PATH: ", "Build tools missing from PATH: ") + missing);
#endif
      a.stage = 1;
      for (const auto& disc : discs) if (disc.generic_aot) GenerateAotProject(ProjectPaths{a.root}, disc);
      auto prepare = [&](const std::string& id) {
        if (a.cancel) throw std::runtime_error("Preparação cancelada.");
        Target pending; pending.id = id;
        const auto marker = PreparationMarker(ProjectPaths{a.root}, pending);
        auto item = std::find_if(a.targets.begin(), a.targets.end(), [&](const auto& t) { return t.id == id; });
        auto label = item == a.targets.end() ? id : (english ? item->label_en : item->label);
        progress(Tr("Preparando ", "Preparing ") + label + Tr(".\nA primeira preparação pode levar vários minutos.", ".\nFirst-time preparation can take several minutes."));
        // The supervisor's shared AOT pipeline owns SDK, codegen, build, cache and receipts.
        const auto command = PreparationCommand(a.root, Supervisor(a), {"--root", Utf8(a.root), "prepare", id, "--keep-incomplete"});
#ifdef _WIN32
        if (!downloads_allowed) {
          auto offline = command.args;
          offline.push_back("--no-downloads");
          if (!run(command.exe, std::move(offline), id)) run(command.exe, command.args, id);
        } else
#endif
          run(command.exe, command.args, id);
        if (id != target.id) io::remove(marker);
      };
      for (const auto& dep : target.dependencies) prepare(dep);
      for (const auto& disc : discs) { a.stage = 1; prepare(disc.id); }
      a.stage = 6;
      progress(Tr("Registrando conteúdo verificado na biblioteca original...", "Registering verified content in the original library..."));
      io::remove(PreparationMarker(ProjectPaths{a.root}, target));
      if (!complete())
        throw std::runtime_error(Tr("A preparação não produziu componentes válidos. Consulte o Diagnóstico.", "Preparation did not produce valid components. See Diagnostics."));
      io::remove(PreparationMarker(ProjectPaths{a.root}, target));
      a.stage = 7;
      finish(Tr("Preparação concluída. Os componentes serão conferidos antes de habilitar a sessão.", "Preparation finished. Components will be checked before enabling the session."));
    } catch (const ImportError& error) {
      a.failed = true;
      auto describe = [issue = error.issue](bool technical) { return issue.Describe(english, technical); };
      finish(describe(true), describe);
    } catch (const std::exception& error) {
      // The driver records failures of builds it actually owns. Tools/import/
      // registration errors stay in this operation's logs and library inspection.
      a.failed = true;
      // The supervisor refused to start the title. Check it here once, so intact files
      // with an outdated preparation lead to Prepare instead of Add content.
      if (action == kLaunch && !a.launch_verified && !a.cancel.load()) try {
        DigestBatch batch([&a] { return a.cancel.load(); });
        verify_target();
      } catch (const std::exception&) {}  // the refusal itself is the error to show
      finish(error.what());
    }
  });
}

// Review states for layout checks and captures; never used by the package.
void ApplyPreview(App& a, int state) {
#ifndef X360N_DISTRIBUTION
  using namespace std::chrono_literals;
  switch (state) {
    case 1: a.busy = true; a.importing = true; a.session = false; a.initializing = false; a.stage = 0;
      SetActivity(a, Activity::Import, Tr("Importando conteúdo", "Importing content"), Tr("Extraindo o jogo...\nIsso pode levar alguns minutos. Você pode cancelar; o arquivo original será preservado.", "Extracting the game...\nThis may take a few minutes. You can cancel; the original file will be preserved."),
        {Tr("Extração", "Extraction"), Tr("Verificação", "Verification"), Tr("Importação", "Import")});
      a.started = App::Clock::now() - 75s; a.extracted_bytes = 1503238553ull; break;
    case 2: a.busy = true; a.importing = false; a.session = false; a.initializing = false; a.stage = 4;
      SetActivity(a, Activity::Prepare, Tr("Preparando conteúdo", "Preparing content"), Tr("Preparando para este computador…\nVocê pode cancelar e continuar depois.", "Preparing for this computer…\nYou can cancel and continue later."),
        PreparationStageNames());
      a.started = App::Clock::now() - 421s; break;
    case 3: a.busy = false; a.result = 3; a.importing = false; a.result_title = Tr("Não foi possível concluir", "Could not finish");
      a.activity_text = Tr("Consulte o Diagnóstico para ver o motivo e tente novamente.", "Check Diagnostics for the cause and try again.");
      a.operation_details = "codegen failed; exit_code=1"; break;
    case 4: a.busy = false; a.result = 1; a.importing = true; a.result_title = Tr("Importação concluída", "Import finished");
      a.activity_text = Tr("Forza Horizon 0.0.0.10\nConteúdo verificado e adicionado. Seus originais foram preservados.", "Forza Horizon 0.0.0.10\nContent verified and added. Your originals are preserved."); break;
    case 9: case 10: a.busy = true; a.session = true; a.importing = false; a.initializing = false; a.last_action = kLaunch; a.result = 0;
      SetActivity(a, Activity::Session, Tr("Sessão em andamento", "Session running"), {});
      a.disc_request = state == 9 ? DiscRequest{DiscRequest::Kind::Waiting, 1, 2, 2, "4D53084D", {1, 2}} :
                                    DiscRequest{DiscRequest::Kind::Wrong, 1, 3, 4, "4D5307EC", {1, 2}};
      a.started = App::Clock::now() - 912s; break;
    case 5: a.session = false; a.disc_request.reset(); a.disc_inserting = 0; a.busy = false; a.result = 0; a.importing = false; a.preview_empty = false; a.preparing_id.clear(); break;
    case 6: {
      a.preview_empty = false;
      const char* names[] = {"Castle Crashers", "Forza Motorsport 3", "Halo 3", "Gears of War 3", "Lost Odyssey", "Fable III", "Minecraft: Xbox 360 Edition", "Red Dead Redemption: Game of the Year Edition with a very long title", "Crimson Skies: High Road to Revenge"};
      const char* ids[] = {"584111F7", "4D53084D", "4D5307E6", "4D5308AB", "4D5307EC", "4D5308CC", "584111F7", "5454082B", "4D53004C"};
      std::vector<Target> targets; std::vector<App::CheckedTarget> checked;
      for (size_t i = 0; i < a.targets.size(); ++i) if (a.targets[i].id.rfind("preview_", 0) != 0) {
        targets.push_back(a.targets[i]); checked.push_back(i < a.checked.size() ? a.checked[i] : App::CheckedTarget{});
      }
      a.targets = std::move(targets); a.checked = std::move(checked);
      for (int i = 0; i < 9; ++i) {
        Target t; t.id = "preview_" + std::to_string(i); t.label = t.label_en = names[i]; t.title_id = ids[i];
        t.version = std::string("0.0.") + std::to_string(i + 1) + ".0"; t.catalogued = true; t.aot = i != 5 && i != 7; t.kind = "game";
        App::CheckedTarget c; c.added = true; c.state.inputs_ok = i != 3; c.state.prepared = i % 3 == 0 || i == 4; c.state.interrupted = i == 8;
        if (i == 2) c.library.push_back("missing");
        // One game with every disc and one with half of them; the later discs are not listed.
        const unsigned count = i == 1 ? 2 : i == 4 ? 4 : 0;
        if (count) {
          t.disc_number = 1; t.disc_count = count; t.catalog_id = t.id; t.generic_aot = true;
          t.library.content_type = "00004000"; t.inputs.push_back({});
        }
        a.targets.push_back(t); a.checked.push_back(c);
        if (count) { t.disc_number = 2; t.id = t.catalog_id += "_2"; a.targets.push_back(t); a.checked.push_back(c); }
      }
      a.home = false; a.import_view = false; a.games = true; a.settings = a.show_details = false;
      a.dashboard_indices.clear();
      for (size_t i = 0; i < a.targets.size(); ++i) if (ListedGame(a, i)) a.dashboard_indices.push_back(i);
      RebuildRows(a); if (!a.rows.empty()) a.selected = a.rows.front(); break;
    }
    case 8:
      ApplyPreview(a, 6);
      for (size_t i = 0; i < a.targets.size(); ++i) if (a.targets[i].id == "preview_4") a.selected = i;
      break;
    case 7: a.preview_empty = true; a.games = true; a.home = false; a.import_view = false; a.settings = a.show_details = false; a.selected = a.targets.size(); RebuildRows(a); break;
  }
  if (state == 7) a.selected = a.targets.size();
  InspectSelected(a);
#else
  (void)a; (void)state;
#endif
}
}  // namespace x360n::desktop
