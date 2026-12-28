#include <cstdio>
#include "app_controller.h"
#include <algorithm>
#include <fstream>
#include "action_trace.h"
#include "digest_batch.h"
#include "host_platform.h"
#include "app_text.h"
#include "workspace_lease.h"

namespace fs = std::filesystem;
namespace x360n::desktop {
static std::string ImportResultTitle(const App& a) {
  if (a.failed) return a.cancel ? Tr("Operação cancelada", "Operation cancelled") : Tr("Não foi possível concluir", "Could not finish");
  return a.import_incomplete ? Tr("Importação parcial", "Partial import") : Tr("Importação concluída", "Import finished");
}
std::string ImportReport(const Target& target, const std::vector<ImportIssue>& issues, const std::string& system_update_report, bool technical) {
  const auto required = size_t(std::count_if(target.inputs.begin(), target.inputs.end(), [](const auto& input) { return !input.optional; }));
  const auto pending = issues.size();
  std::string text = (english ? target.label_en : target.label) + "\n";
  text += Tr("Componentes obrigatórios verificados: ", "Required components verified: ") + std::to_string(required - std::min(required, pending)) + " / " + std::to_string(required);
  if (issues.empty()) return text + "\n" + Tr("Conteúdo adicionado. Selecione Preparar para continuar. Seus originais foram preservados.", "Content added. Select Prepare to continue. Your originals are preserved.");
  if (!technical) {
    text += "\n" + Tr("Importe os componentes originais abaixo para continuar:\n", "Import the original components below to continue:\n");
    for (size_t i = 0; i < std::min(issues.size(), size_t(5)); ++i) text += "\n" + issues[i].Describe(english, false);
    if (issues.size() > 5) text += "\n" + Tr("Outros componentes pendentes: ", "Additional pending components: ") + std::to_string(issues.size() - 5);
    return text;
  }
  text += "\n" + Tr("Pendentes: ", "Pending: ") + std::to_string(pending) + "\n" +
      Tr("Importação parcial. Abra o Diagnóstico para resolver os componentes abaixo. Seus originais foram preservados.\n", "Partial import. Open Diagnostics to resolve the components below. Your originals are preserved.\n");
  const auto report = Lower(system_update_report);
  bool font = false, font_update = false;
  for (size_t i = 0; i < issues.size(); ++i) {
    const auto& issue = issues[i];
    text += "\n" + std::to_string(i + 1) + ". " + issue.Describe(english) + "\n";
    if (Lower(Utf8(issue.destination.extension())) == ".xtt") {
      font = true;
      if (report.find(Lower(issue.source_name) + "p") != std::string::npos) {
        font_update = true;
        text += Tr("Disponível no pacote: atualização de fonte ", "Available in the package: font update ") + issue.source_name + "p\n";
      }
    }
  }
  if (font_update) text += "\n" + Tr("O complemento .xttp é importado no slot de atualização original. Ele precisa da fonte base .xtt indicada acima, que permanece no console entre atualizações. Importe essa base dos seus originais; renomear o complemento não a substitui.",
      "The .xttp supplement is imported into the original update slot. It needs the .xtt base font listed above, which stays on the console between updates. Import that base from your originals; renaming the supplement does not replace it.");
  if (font) text += "\n" + Tr("Fontes desenham os caracteres; elas não são as traduções. Os textos da dashboard vêm dos recursos originais. A língua do launcher é independente do idioma do console.",
      "Fonts draw characters; they are not translations. Dashboard text comes from the original resources. Launcher language is independent of console language.");
  return text;
}
fs::path Payload(const App& a) { return a.self.parent_path() / "app/workspace"; }
fs::path Supervisor(const App& a) {
  const auto name = PathFromUtf8("x360n" + ExecutableSuffix());
  const auto packaged = a.self.parent_path() / "app" / name;
  return io::is_regular_file(packaged) ? packaged : a.self.parent_path() / name;
}
fs::path Extractor(const App& a) { return Supervisor(a).parent_path() / PathFromUtf8("x360n-extract" + ExecutableSuffix()); }
fs::path Updates(const App& a) { return a.preferences.parent_path() / "updates"; }
void VerifyDistribution(const fs::path& directory) {
#ifdef X360N_DISTRIBUTION
  VerifyPackage(directory, X360N_PACKAGE_PAYLOAD);
#else
  VerifyPackage(directory);
#endif
}
void Post(App& a, std::function<void(App&)> event) {
  { std::lock_guard lock(a.events_mutex); a.events.push_back(std::move(event)); }
  if (a.wake) a.wake();
}
namespace {
void Fail(App& a, const std::string& what) {
  if (!a.worker.joinable()) { a.busy = false; a.session = false; }
  a.result = 3; a.result_title = Tr("Não foi possível concluir", "Could not finish");
  a.activity_text = Tr("Verifique o Diagnóstico e tente novamente. Seus arquivos foram preservados.", "Check Diagnostics and try again. Your files were preserved.");
  a.details = what;
  a.operation_details = what;
}
template <class F> void Guard(App& a, F&& f) {
  try { f(); } catch (const std::exception& error) { Fail(a, error.what()); }
}
size_t IndexOf(const App& a, const std::string& id) {
  const auto it = std::find_if(a.targets.begin(), a.targets.end(), [&](const auto& t) { return t.id == id; });
  return size_t(it - a.targets.begin());
}
}  // namespace
void Pump(App& a) {
  for (;;) {
    std::function<void(App&)> event;
    {
      std::lock_guard lock(a.events_mutex);
      if (a.events.empty()) return;
      event = std::move(a.events.front()); a.events.pop_front();
    }
    Guard(a, [&] { event(a); });
  }
}
Page PageOf(const App& a) {
  if (a.settings) return Page::Settings;
  if (a.show_details) return Page::Diagnostics;
  if (a.storage_view) return Page::Storage;
  if (a.home) return Page::Home;
  if (a.import_view) return Page::Import;
  return a.games ? Page::Library : Page::Dashboard;
}
PageText PageTexts(const App& a) {
  switch (PageOf(a)) {
    case Page::Home: return {Tr("Início", "Home"), {}};
    case Page::Library: return {Tr("Biblioteca", "Library"),
      Tr("Gerencie seus jogos. Os títulos preparados ficam disponíveis na My Games.", "Manage your games. Prepared titles are available in My Games.")};
    case Page::Import: return {Tr("Importar", "Import"),
      Tr("Adicione jogos ou os arquivos originais da dashboard.", "Add games or original dashboard files.")};
    case Page::Dashboard: return {"Dashboard",
      Tr("Selecione uma versão para preparar ou iniciar o Xbox 360.", "Select a version to prepare or start Xbox 360.")};
    case Page::Settings: return {Tr("Configurações", "Settings"),
      Tr("Idioma, armazenamento e opções gráficas.", "Language, storage and graphics options.")};
    case Page::Storage: return {Tr("Armazenamento", "Storage"),
      Tr("Espaço usado pelo projeto e backup dos seus dados.", "Project disk usage and backups of your data.")};
    case Page::Diagnostics: return {Tr("Diagnóstico", "Diagnostics"),
      Tr("Ambiente, conteúdo selecionado e registros da última operação.", "Environment, selected content and the latest operation.")};
  }
  return {};
}
std::string DropText() {
  return Tr("ISO, pacote Xbox 360, System Update 17559 (ZIP/PIRS) ou pasta extraída.\nOs arquivos originais são preservados.", "ISO, Xbox 360 package, System Update 17559 (ZIP/PIRS) or extracted folder.\nOriginal files are preserved.");
}
std::string DisplayName(const Target& target) {
  if (target.kind != "dashboard" && !target.library.display_name.empty()) return target.library.display_name;
  std::string name = english ? target.label_en : target.label;
  // Recipe annotations belong in diagnostics, not in the content's display name.
  for (const std::string_view suffix : {" (diagnóstico)", " (diagnostic)", " (preparação)", " (preparation)"})
    if (name.ends_with(suffix)) { name.resize(name.size() - suffix.size()); break; }
  return name;
}
std::string DiagnosticReport(const App& a, DiagnosticSection section, bool technical) {
  if (!technical) {
    std::string text;
    if (section == DiagnosticSection::Environment || section == DiagnosticSection::All) {
      if (a.environment.description.empty()) text += Tr("Selecione Verificar para conferir este computador.\n", "Select Check to inspect this computer.\n");
      else if (a.environment.architecture && a.environment.graphics && a.environment.toolchain && a.environment.writable)
        text += Tr("Ambiente pronto para preparar conteúdo.\n", "Environment ready to prepare content.\n");
      else {
        if (!a.environment.architecture) text += Tr("Confira se esta versão é compatível com a CPU do computador.\n", "Check that this build supports the computer's CPU.\n");
        if (!a.environment.graphics) text += Tr("Confira o suporte gráfico e o driver da GPU.\n", "Check graphics support and the GPU driver.\n");
        if (!a.environment.toolchain) text += Tr("As ferramentas serão conferidas ao selecionar Preparar.\n", "Preparation tools will be checked when you select Prepare.\n");
        if (!a.environment.writable) text += Tr("Escolha uma pasta com permissão de gravação em Configurações.\n", "Choose a writable folder in Settings.\n");
      }
    }
    if (section == DiagnosticSection::Content || section == DiagnosticSection::All) {
      if (a.selected >= a.targets.size()) text += Tr("Selecione ou importe um conteúdo para conferir seu estado.\n", "Select or import content to check its status.\n");
      else {
        const auto row = a.selected < a.checked.size() ? StatusOf(a, a.selected) : Row::Unchecked;
        text += DisplayName(a.targets[a.selected]) + "\n" + RowLabel(row, a.targets[a.selected].kind == "dashboard") + "\n";
        if (row == Row::Pending || (row == Row::Error && !a.current.inputs_ok)) text += Tr("Importe os componentes originais indicados abaixo.\n", "Import the original components listed below.\n");
        else if (row == Row::Imported || row == Row::Unchecked) text += Tr("Selecione Preparar para conferir e preparar este conteúdo.\n", "Select Prepare to check and prepare this content.\n");
        size_t pending = 0;
        for (const auto& issue : a.current.issues) {
          if (issue.kind != InspectionIssue::MissingComponent && issue.kind != InspectionIssue::ChangedComponent) continue;
          if (pending++ < 5) text += "\n" + Tr(issue.kind == InspectionIssue::MissingComponent ? "Falta componente: " : "Confira o componente: ", issue.kind == InspectionIssue::MissingComponent ? "Missing component: " : "Check component: ") + Utf8(PathFromUtf8(issue.detail).filename());
        }
        if (pending > 5) text += "\n" + Tr("Outros componentes pendentes: ", "Additional pending components: ") + std::to_string(pending - 5);
      }
    }
    if (section == DiagnosticSection::Operation || section == DiagnosticSection::All) {
      if (a.import_diagnostic) text += a.import_diagnostic(false);
      else if (a.busy) text += Tr("Operação em andamento. Acompanhe o progresso na barra superior.\n", "Operation in progress. Follow the progress bar above.\n");
      else if (a.cancel && a.result) text += Tr("Operação cancelada. Você pode tentar novamente.\n", "Operation cancelled. You can try again.\n");
      else if (a.failed || a.result == 3) text += Tr("A operação não foi concluída. Abra os detalhes técnicos ou os registros para consultar o motivo.\n", "The operation could not finish. Open technical details or logs for the cause.\n");
      else text += a.result ? Tr("Operação encerrada. Consulte o conteúdo para continuar.\n", "Operation ended. Check the content to continue.\n") : Tr("Nenhuma operação nesta sessão.\n", "No operation in this session.\n");
    }
    return text;
  }
  std::string out = "x360-native " + VersionLabel(X360N_VERSION) + " · " + kPlatform + "\n";
  auto value = [&](const std::string& label, const std::string& text) {
    out += label + ": " + (text.empty() ? Tr("Não informado", "Not reported") : text) + "\n";
  };
  const auto yes = Tr("OK", "OK"), no = Tr("Pendente", "Pending");
  if (section == DiagnosticSection::Environment || section == DiagnosticSection::All) {
    out += Tr("\nAMBIENTE\n", "\nENVIRONMENT\n");
    const auto& e = a.environment;
    if (e.description.empty()) out += Tr("Ambiente ainda não verificado.\n", "Environment has not been checked.\n");
    else {
      value("CPU", e.cpu); value("GPU", e.gpu); value(Tr("Memória", "Memory"), e.memory);
      value(Tr("Arquitetura", "Architecture"), e.architecture ? yes : no);
      value("Direct3D 12", e.d3d12 ? yes : no); value("Vulkan", e.vulkan ? yes : no);
      value(Tr("Permissão de gravação", "Write permission"), e.writable ? yes : no);
      value(Tr("Espaço livre", "Free space"), FormatBytes(e.available));
      value("Toolchain", e.toolchain ? yes : no);
      for (const auto& tool : e.missing_tools) value(Tr("Ferramenta ausente", "Missing tool"), tool);
    }
    value("Renderer", a.renderer_settings.renderer == Renderer::Native ? "Native" : "Xenos");
    value("API", a.renderer_settings.api == GraphicsApi::D3D12 ? "Direct3D 12" : "Vulkan");
    value("Supervisor", a.supervisor_available ? yes : no);
    value(Tr("Pasta do ambiente", "Environment folder"), Utf8(a.root));
    value(Tr("Executável", "Executable"), Utf8(a.self));
  }
  if (section == DiagnosticSection::Content || section == DiagnosticSection::All) {
    out += Tr("\nCONTEÚDO SELECIONADO\n", "\nSELECTED CONTENT\n");
    if (a.selected >= a.targets.size()) out += Tr("Nenhum conteúdo selecionado.\n", "No content selected.\n");
    else {
      const auto& t = a.targets[a.selected];
      value(Tr("Nome", "Name"), english ? t.label_en : t.label);
      value(Tr("Perfil", "Profile"), t.id); value("Title ID", t.title_id);
      value(Tr("Versão", "Version"), t.version); value("Media ID", t.media_id);
      value(Tr("Origem", "Source"), Utf8(t.game_root));
      value(Tr("Executável preparado", "Prepared executable"), Utf8(t.exe));
      value(Tr("Dados do usuário", "User data"), Utf8(t.user_root));
      value(Tr("Estado", "Status"), a.selected < a.checked.size() ? RowLabel(StatusOf(a, a.selected), t.kind == "dashboard") : Tr("Não verificado", "Not checked"));
      if (a.current.verification_pending) out += Tr("Verificação completa pendente.\n", "Full verification pending.\n");
      for (const auto& issue : a.current.issues) out += "\n" + issue.Describe(english) + "\n";
      if (a.selected < a.checked.size()) for (const auto& issue : a.checked[a.selected].library) out += "\n" + issue + "\n";
      for (const auto& dependency : RequiredTargets(a.targets, t)) {
        value(Tr("Dependência", "Dependency"), dependency);
        const auto index = IndexOf(a, dependency);
        if (index >= a.targets.size() || index >= a.checked.size()) {
          out += Tr("Perfil necessário não encontrado.\n", "Required profile was not found.\n");
          continue;
        }
        const auto& checked = a.checked[index];
        value(Tr("Arquivos", "Files"), checked.state.inputs_ok ? yes : no);
        value(Tr("Preparação", "Preparation"), checked.state.prepared ? yes : no);
        for (const auto& issue : checked.state.issues) out += issue.Describe(english) + "\n";
        for (const auto& issue : checked.library) out += issue + "\n";
      }
    }
  }
  if (section == DiagnosticSection::Operation || section == DiagnosticSection::All) {
    out += Tr("\nÚLTIMA OPERAÇÃO\n", "\nLATEST OPERATION\n");
    if (!a.last_action && !a.result && a.logs.empty() && !a.busy)
      out += Tr("Nenhuma operação nesta sessão. Use Abrir registros para consultar sessões anteriores.\n", "No operation in this session. Use Open logs to inspect previous sessions.\n");
    else {
      value(Tr("Operação", "Operation"), a.import_diagnostic ? ImportResultTitle(a) : a.busy || a.result_title.empty() ? a.activity_title : a.result_title);
      if (!a.operation_target.empty()) value(Tr("Alvo da operação", "Operation target"), a.operation_target);
      if (a.busy && a.started != App::Clock::time_point{}) value(Tr("Tempo decorrido", "Elapsed time"), Elapsed(a));
      const int stage = a.stage.load();
      if (a.busy && stage >= 0 && stage < int(a.stage_names.size())) value(Tr("Etapa", "Stage"), a.stage_names[size_t(stage)]);
      if (a.import_diagnostic) out += "\n" + a.import_diagnostic(true) + "\n";
      else if (!a.activity_text.empty()) out += "\n" + a.activity_text + "\n";
      if (!a.logs.empty()) value("Logs", Utf8(a.logs));
      if (!a.import_diagnostic && !a.operation_details.empty() && a.operation_details != a.activity_text)
        out += Tr("\nDETALHES\n", "\nDETAILS\n") + a.operation_details + "\n";
    }
  }
  out.erase(std::remove(out.begin(), out.end(), '\r'), out.end());
  return out;
}
void SetActivity(App& a, Activity kind, const std::string& title, const std::string& text, std::vector<std::string> stages) {
  a.import_diagnostic = {};
  a.activity_kind = kind; a.activity_title = title; a.stage_names = std::move(stages);
  a.operation_target.clear(); a.operation_details = text;
  a.started = App::Clock::now(); a.extracted_bytes = 0;
  a.activity_text = text;
}
std::string Elapsed(const App& a) {
  const auto seconds = std::chrono::duration_cast<std::chrono::seconds>(App::Clock::now() - a.started).count();
  char text[32]; std::snprintf(text, sizeof(text), "%02lld:%02lld", (long long)(seconds / 60), (long long)(seconds % 60)); return text;
}
std::string FormatBytes(uintmax_t bytes) {
  char text[64];
  if (bytes >= (1ull << 30)) std::snprintf(text, sizeof(text), "%.2f GB", double(bytes) / (1024.0 * 1024.0 * 1024.0));
  else if (bytes >= (1ull << 20)) std::snprintf(text, sizeof(text), "%.0f MB", double(bytes) / (1024.0 * 1024.0));
  else std::snprintf(text, sizeof(text), "%.0f KB", double(bytes) / 1024.0);
  return text;
}
// Lowercase for search: ASCII and the Latin-1 letters used by Portuguese.
std::string Lower(const std::string& s) {
  std::string out; out.reserve(s.size());
  for (size_t i = 0; i < s.size(); ++i) {
    const auto c = static_cast<unsigned char>(s[i]);
    if (c >= 'A' && c <= 'Z') out += char(c + 32);
    else if (c == 0xC3 && i + 1 < s.size()) {
      auto n = static_cast<unsigned char>(s[i + 1]);
      if (n >= 0x80 && n <= 0x9E && n != 0x97) n = static_cast<unsigned char>(n + 0x20);
      out += char(c); out += char(n); ++i;
    } else out += char(c);
  }
  return out;
}

// ---------- State of listed items ----------
Row StatusOf(const App& a, size_t i) {
  const auto& t = a.targets[i];
  const auto& c = a.checked.at(i);
  if (a.busy && !a.session && !a.preparing_id.empty() && a.preparing_id == t.id) return Row::Preparing;
  if (c.state.verification_pending) {
    // Listing hints only; the full check still runs before preparing or starting.
    if (!t.aot) return Row::Unsupported;
    if (c.state.interrupted) return Row::Error;
    if (!c.state.launch_candidate) return Row::Imported;
    if (!c.state.receipt_current) return c.state.receipt_stale ? Row::Imported : Row::Unchecked;
    for (const auto& dep : RequiredTargets(a.targets, t)) {
      const auto it = std::find_if(a.targets.begin(), a.targets.end(), [&](const auto& d) { return d.id == dep; });
      if (it == a.targets.end()) return Row::Error;
      const auto& state = a.checked.at(size_t(it - a.targets.begin())).state;
      if (!state.receipt_current && !state.prepared)
        return state.receipt_stale || !state.launch_candidate ? Row::Imported : Row::Unchecked;
    }
    // Reuse the preparation receipt for presentation. Starting still completes
    // any pending registration and performs the supervisor's independent check.
    // Do not hash game inventories just to display an already prepared title.
    return c.library.empty() ? Row::Ready : Row::Imported;
  }
  if (!c.state.inputs_ok || c.state.interrupted) return t.kind == "dashboard" && !c.state.interrupted ? Row::Pending : Row::Error;
  if (!t.aot) return Row::Unsupported;
  if (!c.state.prepared || !c.library.empty()) return Row::Imported;
  for (const auto* disc : OpticalDiscMembers(a.targets, t)) {
    const auto& state = a.checked.at(size_t(disc - a.targets.data())).state;
    if (disc->aot && disc->import_error.empty() && !state.prepared && !state.receipt_current) return Row::Imported;
  }
  return Row::Ready;
}
std::string RowLabel(Row row, bool dashboard) {
  switch (row) {
    case Row::Ready: return Tr(dashboard ? "Pronta" : "Pronto", "Ready");
    case Row::Preparing: return Tr("Preparando", "Preparing");
    case Row::Imported: return Tr("Preparar", "Prepare");
    case Row::Unsupported: return Tr("Não suportado", "Not supported");
    case Row::Pending: return Tr("Pendente", "Pending");
    case Row::Unchecked: return Tr("Conferir", "Check");
    default: return Tr("Erro", "Error");
  }
}
Tone RowTone(Row row) {
  switch (row) {
    case Row::Ready: return Tone::Ok;
    case Row::Preparing: case Row::Unchecked: return Tone::Info;
    case Row::Imported: return Tone::Neutral;
    case Row::Unsupported: case Row::Pending: return Tone::Warn;
    default: return Tone::Err;
  }
}
bool Matches(const App& a, size_t i) {
  if (!a.games) return true;
  if (a.filter != 0) {
    const auto row = StatusOf(a, i);
    const bool ok = a.filter == 1 ? row == Row::Ready :
      a.filter == 2 ? (row == Row::Imported || row == Row::Preparing || row == Row::Unchecked) :
      a.filter == 4 ? InsertableDisc(a.targets[i]) :
      (row == Row::Error || row == Row::Unsupported || row == Row::Pending);
    if (!ok) return false;
  }
  if (a.query.empty()) return true;
  const auto& t = a.targets[i];
  return Lower(t.library.display_name + " " + t.label + " " + t.label_en + " " + t.title_id + " " + t.version).find(a.query) != std::string::npos;
}
void RebuildRows(App& a) {
  a.rows.clear();
  const bool pool = a.checked.size() == a.targets.size() && !a.preview_empty;
  if (pool) for (auto i : a.dashboard_indices) if (Matches(a, i)) a.rows.push_back(i);
}
void KeepSelectionVisible(App& a) {
  if (std::find(a.rows.begin(), a.rows.end(), a.selected) == a.rows.end()) a.selected = a.rows.empty() ? a.targets.size() : a.rows.front();
}
size_t ConsoleDashboard(const App& a, size_t fallback) {
  // The one last chosen on the Dashboard page, else one that is ready: a stale version
  // registered later must not hide a ready console.
  if (a.checked.size() != a.targets.size()) return fallback;
  const auto session = [&](size_t i) { return i < a.targets.size() && a.targets[i].kind == "dashboard" && a.targets[i].session; };
  for (size_t i = 0; i < a.targets.size(); ++i)
    if (session(i) && !a.console_dashboard.empty() && a.targets[i].id == a.console_dashboard) return i;
  if (session(fallback) && StatusOf(a, fallback) == Row::Ready) return fallback;
  for (size_t i = 0; i < a.targets.size(); ++i)
    if (session(i) && StatusOf(a, i) == Row::Ready) return i;
  return fallback;
}
bool ListedGame(const App& a, size_t i) {
  return i < a.targets.size() && i < a.checked.size() && a.targets[i].kind != "dashboard" &&
      a.checked[i].added && !SecondaryDisc(a.targets, a.targets[i]);
}
// All games use the same persistent import/removal lifecycle.
bool Removable(const App& a) {
  if (a.selected >= a.targets.size() || a.checked.size() != a.targets.size()) return false;
  return InGameLibrary(a.targets[a.selected]);
}

void UpdateRendererControls(App& a) {
  a.fps_text = std::to_string(a.renderer_settings.framerate);
  a.present_text = std::to_string(a.renderer_settings.present_rate);
  a.sharpness_text = std::to_string(a.renderer_settings.present_effect == "cas" ? a.renderer_settings.cas_sharpness : 100 - a.renderer_settings.fsr_sharpness_reduction / 2);
}

// A game on several discs is one entry: say so where its state is explained.
GameDiscs DiscsOf(const App& a, const Target& t) {
  GameDiscs discs;
  if (!InGameLibrary(t) || !t.disc_number || t.disc_count < 2) return discs;
  discs.count = t.disc_count;
  std::vector<bool> found(t.disc_count + 1);
  for (const auto* disc : OpticalDiscMembers(a.targets, t))
    if (disc->import_error.empty() && disc->disc_number <= t.disc_count) found[disc->disc_number] = true;
  for (unsigned number = 1; number <= t.disc_count; ++number) (found[number] ? discs.imported : discs.missing).push_back(number);
  return discs;
}
static std::string DiscNumbers(const std::vector<unsigned>& numbers) {
  std::string text = numbers.size() == 1 ? Tr("o disco ", "disc ") : Tr("os discos ", "discs ");
  for (size_t i = 0; i < numbers.size(); ++i)
    text += (i == 0 ? "" : i + 1 == numbers.size() ? Tr(" e ", " and ") : ", ") + std::to_string(numbers[i]);
  return text;
}
std::string DiscSummary(const GameDiscs& discs) {
  const auto count = std::to_string(discs.count) + Tr(" discos", " discs");
  return discs.missing.empty() ? count : std::to_string(discs.imported.size()) + Tr(" de ", " of ") + count;
}
bool DiscInTray(const App& a, const Target& t) { return !a.tray_disc.empty() && t.id == a.tray_disc; }
bool HasDiscGames(const App& a) {
  for (size_t i = 0; i < a.targets.size(); ++i) if (ListedGame(a, i) && InsertableDisc(a.targets[i])) return true;
  return false;
}
static std::string DiscNote(const App& a, const Target& t) {
  const auto discs = DiscsOf(a, t);
  if (!discs.count) return {};
  if (!discs.missing.empty())
    return "\n" + Tr("Falta importar ", "Still to import: ") + DiscNumbers(discs.missing) +
        Tr(". Sem isso, o jogo fica parado quando pedir a troca.", ". Until then the game stays stopped when it asks for the change.");
  return "\n" + Tr("Quando o jogo pedir outro disco, insira-o pelo aplicativo ou com F8 na janela do jogo.",
                   "When the game asks for another disc, insert it here or with F8 in the game window.");
}
DiscPrompt DescribeDiscRequest(const App& a) {
  if (!a.disc_request) return {};
  const auto& request = *a.disc_request;
  std::string game = Tr("O jogo", "The game");
  for (const auto& t : a.targets)
    if (InGameLibrary(t) && t.title_id == request.title_id && t.disc_count == request.count && !SecondaryDisc(a.targets, t)) { game = DisplayName(t); break; }
  const auto wanted = std::to_string(request.wanted), of = Tr(" de ", " of ") + std::to_string(request.count);
  if (!request.CanInsert(request.wanted))
    return {Tr("Falta o disco ", "Missing disc ") + wanted + of,
      game + Tr(" pediu um disco que não está na biblioteca. Desista da troca no próprio jogo, se ele permitir, ou feche a janela. Depois importe o disco e inicie o console de novo.",
                " asked for a disc that is not in the library. Give up the change in the game, if it offers that, or close its window. Then import the disc and start the console again."), Tone::Err};
  if (a.disc_inserting)
    return {Tr("Inserindo o disco ", "Inserting disc ") + std::to_string(a.disc_inserting), Tr("O console está lendo o disco.", "The console is reading the disc."), Tone::Info};
  if (request.kind == DiscRequest::Kind::Wrong)
    return {Tr("Disco errado", "Wrong disc"),
      game + Tr(" ainda espera o disco ", " is still waiting for disc ") + wanted + of + ".", Tone::Err};
  if (request.kind == DiscRequest::Kind::Returning)
    return {Tr("Coloque de volta o disco ", "Put back disc ") + wanted,
      game + Tr(" desistiu da troca e espera o disco ", " gave up the change and is waiting for disc ") + wanted + of + ".", Tone::Warn};
  return {Tr("Troque para o disco ", "Change to disc ") + wanted + of,
    game + Tr(" está parado até o disco entrar. Insira por aqui ou aperte F8 na janela do jogo.",
              " is stopped until the disc goes in. Insert it here or press F8 in the game window."), Tone::Warn};
}
void InspectSelected(App& a) {
  a.current = {};
  a.current.inputs_ok = false;
  const Page page = PageOf(a);
  a.selection_title.clear();
  auto chip = [&](const std::string& text, Tone tone) { a.chip_text = text; a.chip_tone = tone; };
  auto primary = [&](const std::string& text) { a.primary_label = text; };
  if (a.selected >= a.targets.size() || a.checked.size() != a.targets.size()) {
    if (!a.root.empty() && (page == Page::Home || page == Page::Dashboard)) {
      a.next_action = kImportPage;
      chip(Tr("Sem dashboard", "No dashboard"), Tone::Warn);
      a.status = Tr("Importe os arquivos originais da dashboard para configurar o console.",
                    "Import the original dashboard files to set up your console.");
      primary(Tr("Importar dashboard", "Import dashboard"));
    } else if (!a.root.empty() && (a.games || page == Page::Import)) {
      a.next_action = kImportPage;
      chip(Tr("Biblioteca vazia", "Library is empty"), Tone::Neutral);
      a.status = Tr("Adicione seus jogos para começar.", "Add your games to get started.");
      primary(Tr("Adicionar conteúdo", "Add content"));
    } else {
      a.next_action = kFolder;
      chip(Tr("Ambiente não configurado", "Environment not set up"), Tone::Warn);
      a.status = Tr("Escolha onde guardar seus arquivos. Depois, adicione suas dashboards e jogos.", "Choose where to keep your files, then add dashboards and games.");
      primary(Tr("Escolher pasta", "Choose folder"));
    }
    if (page == Page::Import) { a.next_action = kImport; primary(Tr("Escolher arquivo", "Choose file")); }
    return;
  }
  const auto& t = a.targets[a.selected];
  a.selection_title = DisplayName(t);
  a.current = a.checked.at(a.selected).state;
  const auto retry_message = Tr("A última execução falhou. O conteúdo continua preparado; tente novamente pela My Games. Consulte o Diagnóstico.",
      "The last run failed. The content is still prepared; retry through My Games. See Diagnostics.");
  if (a.games && !a.import_view && !a.home && !t.aot) {
    a.next_action = kImportPage;
    const bool identified = a.current.inputs_ok || a.current.verification_pending;
    chip(identified ? Tr("Não suportado", "Not supported") : Tr("Erro", "Error"), identified ? Tone::Warn : Tone::Err);
    a.status = Tr("Este jogo foi adicionado à biblioteca. Ainda não é possível prepará-lo.", "This game was added to your library. It cannot be prepared yet.");
    primary(Tr("Adicionar conteúdo", "Add content"));
    std::string details;
    details += "\nTitle ID: " + (t.title_id.empty() ? "—" : t.title_id) + "\nVersion: " + (t.version.empty() ? "—" : t.version);
    details += "\nMedia ID: " + t.media_id + "\nOriginal PE: " + t.original_name + "\n" + Utf8(t.game_root);
    for (const auto& issue : a.current.issues) details += "\n" + issue.Describe(english);
    a.details = details; return;
  }
  if (a.current.verification_pending) {
    std::string detail = a.environment.description;
    a.current.launch_candidate &= a.supervisor_available;
    for (const auto& dep : RequiredTargets(a.targets, t)) {
      const auto found = std::find_if(a.targets.begin(), a.targets.end(), [&](const auto& candidate) { return candidate.id == dep; });
      if (found == a.targets.end()) { a.current.launch_candidate = false; detail += "\n" + Tr("Perfil necessário ausente: ", "Required profile missing: ") + dep; }
      else {
        const auto& state = a.checked.at(size_t(found - a.targets.begin())).state;
        a.current.launch_candidate &= state.prepared || state.launch_candidate;
        a.current.receipt_stale |= state.receipt_stale;
      }
    }
    a.next_action = a.current.launch_candidate && t.session ? kLaunch : kPrepare;
    primary(a.next_action == kLaunch ? Tr("Iniciar Xbox 360", "Start Xbox 360") : Tr("Preparar", "Prepare"));
    // The row's listing hint, explained; the full check runs before any action.
    const auto row = StatusOf(a, a.selected);
    if (row == Row::Error) {
      chip(Tr("Falha na última tentativa", "Last attempt failed"), Tone::Err);
      a.status = a.current.launch_candidate ? retry_message :
          Tr("A última tentativa falhou. Selecione Ver erro para consultar o motivo.", "The last attempt failed. Select View error to see the cause.");
      // The build is valid: the next try starts the console again.
      if (a.current.launch_candidate && !t.session) {
        a.next_action = kStartConsole;
        primary(Tr("Iniciar Xbox 360", "Start Xbox 360"));
      }
    } else if (row == Row::Imported) {
      chip(a.current.receipt_stale ? Tr("Precisa preparar de novo", "Needs preparing again") : Tr("Não preparado", "Not prepared"), Tone::Warn);
      a.status = a.current.receipt_stale ?
          Tr("É necessário preparar esta versão novamente antes de iniciar.",
             "Prepare this version again before starting.") :
          Tr("Selecione Preparar para usar este conteúdo no computador.",
             "Select Prepare to use this content on your computer.");
    } else if (row == Row::Ready) {
      chip(t.session ? Tr("Pronta para iniciar", "Ready to start") : Tr("Pronto", "Ready"), Tone::Ok);
      primary(Tr("Iniciar Xbox 360", "Start Xbox 360"));
      if (!t.session) a.next_action = kStartConsole;
      a.status = t.session ? Tr("Preparação em dia. Inicie seus jogos pela My Games da dashboard.",
                                "Preparation up to date. Start your games through the dashboard's My Games.") :
          Tr("Pronto para jogar. Inicie o Xbox 360 e abra o jogo em My Games.",
             "Ready to play. Start the Xbox 360 and open the game in My Games.") + DiscNote(a, t);
    } else {
      chip(Tr("Verificação pendente", "Verification pending"), Tone::Info);
      a.status = Tr("Selecione Preparar para verificar os arquivos e deixar o conteúdo pronto.",
                    "Select Prepare to check the files and get the content ready.");
    }
    for (const auto& issue : a.current.issues) detail += "\n" + issue.Describe(english);
    if (page == Page::Home && !a.current.launch_candidate) { a.next_action = kDashboards; primary(Tr("Escolher dashboard", "Choose dashboard")); }
    if (page == Page::Import) { a.next_action = kImport; primary(Tr("Escolher arquivo", "Choose file")); }
    if (!t.importable && !t.generic_aot && !a.current.launch_candidate) { a.next_action = kDashboards; primary(Tr("Escolher dashboard", "Choose dashboard")); }
    a.details = detail; return;
  }
  std::string missing = a.current.inputs_ok ? "" : (english ? t.label_en : t.label);
  std::string detail;
  detail += a.environment.description + "\n";
  for (const auto& issue : a.current.issues) detail += issue.Describe(english) + "\n";
  for (const auto& dep : RequiredTargets(a.targets, t)) {
    auto it = std::find_if(a.targets.begin(), a.targets.end(), [&](const auto& candidate) { return candidate.id == dep; });
    if (it == a.targets.end()) {
      a.current.prepared = false; a.current.inputs_ok = false;
      detail += "Perfil necessário não encontrado: " + dep + "\n";
      continue;
    }
    auto r = a.checked.at(size_t(it - a.targets.begin())).state;
    if (missing.empty() && !r.inputs_ok) missing = english ? it->label_en : it->label;
    a.current.inputs_ok = a.current.inputs_ok && r.inputs_ok;
    a.current.prepared = a.current.prepared && r.prepared;
    for (const auto& issue : r.issues) detail += dep + ": " + issue.Describe(english) + "\n";
  }
  if (a.current.inputs_ok) {
    for (const auto& issue : a.checked.at(a.selected).library) { a.current.prepared = false; detail += issue + "\n"; }
  }
  if (!a.supervisor_available) {
    a.current.prepared = false;
    detail += Tr("Falta o supervisor ao lado do aplicativo.\n", "The supervisor is missing next to the application.\n");
  }
  a.next_action = !a.current.inputs_ok ? kImport : !a.current.prepared ? kPrepare : t.session ? kLaunch : kPrepare;
  primary(a.next_action == kImport ? Tr("Selecionar arquivos", "Choose files") :
          a.next_action == kPrepare ? Tr("Preparar", "Prepare") : Tr("Iniciar Xbox 360", "Start Xbox 360"));
  std::string state = !missing.empty() ? Tr("Próximo conjunto: ", "Next set: ") + missing :
    a.current.prepared ? Tr("Conteúdo verificado. Inicie seus jogos pela My Games da dashboard.\nO menu do próprio jogo permite retornar à dashboard.", "Content verified. Launch games through the dashboard's My Games.\nReturn to the dashboard from the game's own menu.") :
    Tr("Conteúdo verificado. A preparação será feita nesta pasta.\nDownloads e instalações serão informados antes de começar.", "Content verified. Preparation will use this folder.\nDownloads and installations will be explained before they start.");
  if (!a.current.inputs_ok) {
    const bool added = a.checked.at(a.selected).added;
    state = (added ? Tr("Conteúdo incompleto", "Content incomplete") : Tr("Aguardando seus arquivos", "Waiting for your files")) + "\n" +
      Tr("Adicione seus arquivos originais para continuar. Os componentes necessários estão listados no Diagnóstico.", "Add your original files to continue. Required components are listed in Diagnostics.");
    if (!missing.empty()) state += "\n" + Tr("Próximo conjunto: ", "Next set: ") + missing;
    chip(added ? Tr("Conteúdo incompleto", "Content incomplete") : Tr("Aguardando arquivos", "Waiting for files"), added ? Tone::Err : Tone::Warn);
  } else if (!a.current.prepared) chip(Tr("Pronto para preparar", "Ready to prepare"), Tone::Info);
  else chip(t.session ? Tr("Pronta para iniciar", "Ready to start") : Tr("Pronto", "Ready"), Tone::Ok);
  if (!t.importable && !t.generic_aot) {
    state = Tr("Preparação ainda indisponível para esta versão.\nConsulte a pendência no Diagnóstico; seus arquivos serão preservados.", "Preparation is not yet available for this version.\nSee Diagnostics for its requirements; your files are preserved.");
    chip(Tr("Indisponível", "Unavailable"), Tone::Warn);
  }
  if (t.session && !t.launch_library && a.current.inputs_ok && a.current.prepared)
    state = Tr("Dashboard pronta para iniciar.",
               "Dashboard ready to start.");
  if (t.generic_aot) state = a.current.prepared ? Tr("Pronto para jogar. Inicie o Xbox 360 e abra o jogo em My Games.", "Ready to play. Start the Xbox 360 and open the game in My Games.") :
      Tr("Selecione Preparar para adicionar este jogo à My Games.", "Select Prepare to add this game to My Games.");
  if (a.games && a.current.prepared) { a.next_action = kStartConsole; primary(Tr("Iniciar Xbox 360", "Start Xbox 360")); }
  if (a.games) state += DiscNote(a, t);
  if (t.catalogued) {
    detail += "\nTitle ID: " + (t.title_id.empty() ? "—" : t.title_id) +
      "\nVersion: " + (t.version.empty() ? "—" : t.version) +
      "\nMedia ID: " + (t.media_id.empty() ? "—" : t.media_id) + "\nOriginal PE: " + t.original_name;
    // A multi-disc game is one entry; its other discs go in the drive when the game asks.
    if (const auto discs = DiscsOf(a, t); discs.count) {
      std::string numbers;
      for (const auto number : discs.imported) numbers += (numbers.empty() ? "" : ", ") + std::to_string(number);
      detail += Tr("\nDiscos importados: ", "\nImported discs: ") + numbers + Tr(" de ", " of ") + std::to_string(discs.count);
    }
  }
  if (!t.user_root.empty()) detail += "\nData: " + Utf8(t.user_root);
  if (a.current.prepared && a.current.interrupted) state = retry_message;
  a.status = state;
  a.details = detail.empty() ? "Verificação concluída. Nenhum dado é enviado automaticamente.\nLogs de execução: " + Utf8(a.root / ".local/evidence/runs") : detail;
  if (page == Page::Home) {
    a.next_action = a.current.prepared ? kLaunch : kDashboards;
    primary(a.current.prepared ? Tr("Iniciar Xbox 360", "Start Xbox 360") : Tr("Escolher dashboard", "Choose dashboard"));
    if (a.current.prepared) {
      chip(Tr("Pronta para iniciar", "Ready to start"), Tone::Ok);
      a.status = Tr("Inicie o console e abra seus jogos em My Games na dashboard original.",
                    "Start the console and open your games in My Games on the original dashboard.");
    } else {
      chip(Tr("Configuração pendente", "Setup pending"), Tone::Warn);
      a.status = Tr("Escolha e prepare uma dashboard original para iniciar o console.",
                    "Choose and prepare an original dashboard to start the console.");
    }
  } else if (page == Page::Import) {
    a.next_action = kImport; primary(Tr("Escolher arquivo", "Choose file"));
  } else if (a.next_action == kImport) {
    a.next_action = kImportPage; primary(Tr("Adicionar conteúdo", "Add content"));
  }
}
void Load(App& a, const fs::path& root, InspectionMode mode) {
  ActionTrace trace("ui.load");
  if (a.busy && a.initializing) return;
  if (a.root != root) { a.targets.clear(); a.checked.clear(); a.catalog_loaded = false; a.storage_usage = {}; a.user_folders.clear(); a.last_backup.clear(); a.restore_source.clear(); a.backup_stores.clear(); }
  a.dashboard_indices.clear(); a.rows.clear(); a.selected = 0;
  // Hardware probing is independent of navigation between pages.
  const bool probe = a.environment.description.empty() || a.root != root;
  a.root = root;
  if (!a.busy && (mode == InspectionMode::Full || probe || !a.catalog_loaded || a.checked.size() != a.targets.size())) {
    if (a.worker.joinable()) a.worker.join();
    a.busy = true; a.initializing = true; a.cancel = false;
    SetActivity(a, Activity::Check, mode == InspectionMode::Full ? Tr("Conferindo integridade", "Checking integrity") : Tr("Carregando biblioteca", "Loading library"),
      mode == InspectionMode::Full ? Tr("Conferindo arquivos e recibos. Você pode cancelar.", "Verifying files and receipts. You can cancel.") :
      Tr("Listando seu conteúdo. A integridade completa é conferida ao preparar ou iniciar.", "Listing your content. Full integrity is checked when preparing or launching."));
    a.worker = std::thread([&a, root, mode] {
      std::string error;
      try {
        DigestBatch batch([&a] { return a.cancel.load(); });
        a.pending_environment = CheckEnvironment(root);
        a.pending_renderer = root.empty() ? RendererSettings{} : LoadRendererSettings(ProjectPaths{root});
        a.pending_console = root.empty() ? ConsoleSettings{} : LoadConsoleSettings(ProjectPaths{root});
        a.pending_license = root.empty() ? LicenseSettings{} : LoadLicenseSettings(ProjectPaths{root});
        a.pending_supervisor_available = io::is_regular_file(Supervisor(a));
        a.pending_targets = root.empty() ? std::vector<Target>{} : ReadCatalog(ProjectPaths{root});
        a.pending_checked = CheckContents(root, a.pending_targets, mode);
        a.pending_snapshot = true;
      } catch (const std::exception& e) { error = e.what(); }
      Post(a, [error](App& app) { OnInspected(app, error); });
    });
    return;
  }
  UpdateRendererControls(a);
  a.selected = a.targets.size();
  for (size_t i = 0; i < a.targets.size(); ++i) {
    if ((a.targets[i].kind != "dashboard") != a.games) continue;
    if (a.games && !ListedGame(a, i)) continue;
    a.dashboard_indices.push_back(i);
    if (!a.games && (a.dashboard_indices.size() == 1 || a.targets[i].session)) a.selected = i;
  }
  if (!a.games) a.selected = ConsoleDashboard(a, a.selected);
  if (a.games && !a.dashboard_indices.empty()) a.selected = a.dashboard_indices.front();
  RebuildRows(a);
  if (a.games && !a.rows.empty() && std::find(a.rows.begin(), a.rows.end(), a.selected) == a.rows.end()) a.selected = a.rows.front();
  InspectSelected(a);
}
void SavePreferences(const App& a) {
  if (a.preferences.empty()) return;
  io::create_directories(a.preferences.parent_path());
  io::ofstream out(a.preferences, std::ios::binary);
  const bool portable = a.root == a.preferences.parent_path() / "environment";
  // The disc stays in the tray when the application closes, as it does in a console.
  out << (english ? "en" : "pt") << '\n' << (portable ? "." : Utf8(a.root)) << '\n' << a.tray_disc << '\n';
}
void Navigate(App& a, int id) {
  a.extras_game.clear();
  a.result = 0;
  a.home = id == kHome; a.games = id == kGames || id == kLibrary;
  a.import_view = id == kImportPage || id == kAddContent;
  a.storage_view = id == kStoragePage;
  a.settings = a.show_details = false;
}
void GoBack(App& a) { if (a.settings || a.show_details || a.storage_view) { a.settings = a.show_details = a.storage_view = false; InspectSelected(a); } }

// ---------- Worker results ----------
void OnInspected(App& a, const std::string& error) {
  if (a.worker.joinable()) a.worker.join();
  a.busy = false; a.initializing = false;
  if (error.empty()) {
    AdoptSnapshot(a);
    a.environment = std::move(a.pending_environment);
    a.renderer_settings = a.pending_renderer;
    a.console_settings = a.pending_console;
    a.license_settings = a.pending_license;
    a.supervisor_available = a.pending_supervisor_available;
    Load(a, a.root);
    StartHints(a);
    if (!a.auto_import.empty() && !a.busy) {
      const auto source = std::move(a.auto_import); a.auto_import.clear();
      Navigate(a, kImportPage); Load(a, a.root); Start(a, kImport, source);
    }
  } else {
    a.current = {}; a.current.inputs_ok = false; a.next_action = kFolder;
    a.result = 3; a.result_title = Tr("Não foi possível conferir o conteúdo", "Could not check content");
    a.activity_text = Tr("Consulte o Diagnóstico para o motivo. Seus arquivos não foram alterados.", "See Diagnostics for the reason. Your files were not changed.");
    a.details = error;
    a.operation_details = error;
  }
}
void OnInitialized(App& a, const std::string& error) {
  if (a.worker.joinable()) a.worker.join();
  a.busy = false; a.initializing = false;
  if (!error.empty()) { a.root.clear(); a.startup_error = error; }
  Load(a, a.root, a.pending_full_check ? InspectionMode::Full : InspectionMode::Preview);
  if (error.empty()) SavePreferences(a);
  else {
    a.result = 3; a.result_title = Tr("Não foi possível organizar esta pasta", "Could not prepare this folder");
    a.activity_text = Tr("Escolha outra pasta em Configurações. Seus arquivos não foram alterados.", "Choose another folder in Settings. Your files were not changed.");
    a.details = error;
    a.operation_details = error;
  }
}
void InitializeRoot(App& a, const fs::path& root) {
  a.root = root; a.targets.clear(); a.checked.clear(); a.catalog_loaded = false;
  a.busy = true; a.initializing = true;
  SetActivity(a, Activity::Check, Tr("Organizando ambiente", "Preparing environment"), Tr("Aguarde a atualização dos componentes do aplicativo.", "Updating application components."));
  a.worker = std::thread([&a, root] {
    std::string error;
    try { InitializeEnvironment(Payload(a), root, true, [&a] { if (a.cancel.load()) throw std::runtime_error("Environment update cancelled; reopen to resume."); }); }
    catch (const std::exception& e) { error = e.what(); }
    Post(a, [error](App& app) { OnInitialized(app, error); });
  });
}
void OnEnvironmentChecked(App& a, const std::string& error) {
  if (a.worker.joinable()) a.worker.join();
  a.busy = false; a.initializing = false;
  if (!error.empty()) throw std::runtime_error(error);
  const auto root = a.pending_root;
  if (a.pending_payload_current) {
    a.targets.clear(); a.checked.clear(); a.catalog_loaded = false;
    Load(a, root, a.pending_full_check ? InspectionMode::Full : InspectionMode::Preview); SavePreferences(a); return;
  }
  if (io::exists(root / "deps.lock.json")) {
    std::string message = Tr("Esta instalação precisa ser atualizada. Jogos, perfis e saves serão preservados.\n\nComponentes:", "This installation needs an update. Games, profiles and saves will be preserved.\n\nComponents:");
    for (const auto& item : a.pending_payload.components) message += "\n" + item;
    a.prompt = Prompt{"x360-native", message + Tr("\n\nAtualizar agora?", "\n\nUpdate now?"), {Tr("Atualizar", "Update"), Tr("Agora não", "Not now")}, false,
                      [root](App& app, int answer) { if (answer == 0) InitializeRoot(app, root); }};
    return;
  }
  InitializeRoot(a, root);
}
// The game the dashboard opened when the supervisor found no preparation for it.
static const Target* UnpreparedTitle(const App& a, const std::string& failure) {
  if (failure.find("no verified AOT profile for ") == std::string::npos) return nullptr;
  for (const auto& t : a.targets)
    if (InGameLibrary(t) && !t.library.file_name.empty() && failure.find(t.library.file_name) != std::string::npos) return &t;
  return nullptr;
}
void OnFinished(App& a, std::string text) {
  ActionTrace trace("ui.finished");
  if (a.worker.joinable()) a.worker.join();
  a.busy = false; a.session = false; a.finishing_session = false; a.installing = false; a.preparing_id.clear();
  a.disc_request.reset(); a.disc_inserting = 0;
  // A launch refused after the worker verified the title (a changed preparation)
  // adopts that verified state, so intact files lead to Prepare again.
  // Preparing verifies the originals before invoking either downloader.
  // Declining a download must leave Prepare available without a reimport.
  const bool verified = a.pending_snapshot && (a.last_action == kPrepare || !a.cancel.load());
  AdoptSnapshot(a);
  if ((a.last_action == kLaunch && a.failed && !a.launch_verified) || (a.cancel.load() && !PackageAction(a.last_action))) {
    const auto index = IndexOf(a, a.operation_target);
    if (index < a.targets.size()) {
      auto& state = a.checked.at(index).state;
      state.verification_pending = false;
      if (!verified) state.inputs_ok = false;
      state.prepared = false; state.issues.push_back(text);
    }
  }
  if (a.last_action == kRemove) Load(a, a.root);
  if (a.importing) {
    Load(a, a.root);
    const auto index = IndexOf(a, a.imported_id);
    if (index < a.targets.size()) {
      a.selected = index;
      // A later disc belongs to the game the library lists through its first one.
      if (!a.failed && a.import_recognized) {
        const auto& disc = a.targets[index];
        if (const auto discs = DiscsOf(a, disc); discs.count) {
          text = DisplayName(disc) + "\n" + Tr("Disco ", "Disc ") + std::to_string(disc.disc_number) + Tr(" de ", " of ") + std::to_string(discs.count) +
              Tr(" adicionado. ", " added. ") + (discs.missing.empty() ? Tr("Todos os discos estão na biblioteca.", "Every disc is in the library.") :
              Tr("Falta importar ", "Still to import: ") + DiscNumbers(discs.missing) + ".");
          a.selected = IndexOf(a, OpticalDiscMembers(a.targets, disc).front()->id);
        }
      }
    }
  }
  if (a.last_action == kLaunch && a.games && a.filter != 0) { RebuildRows(a); KeepSelectionVisible(a); }
  InspectSelected(a);
  a.details = text + "\n\nLogs: " + Utf8(a.logs) + "\n\n" + a.details;
  a.operation_details = text;
  const bool cancelled = a.cancel.load();
  if (a.failed) {
    a.result = cancelled ? 2 : 3;
    a.result_title = cancelled ? Tr("Operação cancelada", "Operation cancelled") : Tr("Não foi possível concluir", "Could not finish");
  } else if (a.importing && !a.import_recognized) {
    a.result = 2; a.result_title = Tr("Nenhum conteúdo importado", "Nothing was imported");
  } else if (a.importing && a.import_incomplete) {
    a.result = 2; a.result_title = Tr("Importação parcial", "Partial import");
  } else {
    a.result = 1;
    a.result_title = a.importing ? Tr("Importação concluída", "Import finished") :
      a.last_action == kLaunch ? Tr("Sessão encerrada", "Session ended") :
      a.last_action == kTitleUpdate ? Tr("Atualização do jogo", "Title Update") :
      PackageAction(a.last_action) ? Tr("DLCs do jogo", "Game add-ons") :
      a.last_action == kVerifyTarget ? Tr("Verificação concluída", "Verification finished") :
      a.last_action == kRemove ? Tr("Jogo removido", "Game removed") :
      a.last_action == kInstall ? Tr("Instalador encerrado", "Installer closed") : Tr("Preparação concluída", "Preparation finished");
  }
  a.activity_text = cancelled ? Tr("A operação foi cancelada. Você pode tentar novamente.", "The operation was cancelled. You can try again.") :
    a.failed && !PackageAction(a.last_action) ? Tr("Consulte o Diagnóstico para ver o motivo e tente novamente.", "Check Diagnostics for the cause and try again.") : text;
  if (const auto* title = a.failed && !cancelled && a.last_action == kLaunch ? UnpreparedTitle(a, text) : nullptr) {
    a.result_title = Tr("Falta preparar o jogo", "The game is not prepared");
    a.activity_text = DisplayName(*title) +
        (title->disc_count > 1 ? Tr(", disco ", ", disc ") + std::to_string(title->disc_number) + Tr(" de ", " of ") + std::to_string(title->disc_count) + "," : "") +
        Tr(" precisa ser preparado. Selecione o jogo na Biblioteca, escolha Preparar e inicie o console de novo.",
           " must be prepared. Select the game in the Library, choose Prepare and start the console again.");
  }
  StartHints(a);
}
void OnProgress(App& a, const std::string& text) {
  a.details = text;
  a.operation_details = text;
  if (!a.cancel) a.activity_text = text;
}
void OnHinted(App& a, const App::Hints& found) {
  if (a.busy || found.generation != a.hint_generation || a.checked.size() != a.targets.size()) return;
  for (const auto& [index, hint] : found.items)
    if (index < a.checked.size()) ApplyReceiptHint(a.checked[index].state, hint);
  // Rows draw their state; only a status filter changes which rows exist.
  if (a.filter != 0) { RebuildRows(a); KeepSelectionVisible(a); }
  if (!a.show_details && !a.settings) InspectSelected(a);
}
void OnSessionStarted(App& a) {
  if (a.busy && a.last_action == kLaunch) {
    a.session = true;
    a.activity_title = Tr("Sessão em andamento", "Session running");
    a.activity_text = Tr("Feche a janela da dashboard para encerrar a sessão.", "Close the dashboard window to end the session.");
  }
}
void OnDiscRequest(App& a, std::optional<DiscRequest> request) {
  if (!a.busy || !a.session || a.last_action != kLaunch) return;
  if (request) ActionTrace::Event("ui.disc.request");
  a.disc_request = std::move(request);
  a.disc_inserting = 0;
}
void OnSessionClosed(App& a) {
  if (a.busy && a.last_action == kLaunch) {
    a.session = false; a.finishing_session = true;
    a.disc_request.reset(); a.disc_inserting = 0;
    a.activity_title = Tr("Sessão encerrada", "Session ended");
    a.activity_text = Tr("Finalizando a sessão…", "Finishing the session…");
    ActionTrace::Event("ui.session.closed");
  }
}
void OnUpdateChecked(App& a, std::optional<AvailableUpdate> found) {
  if (a.update_check.joinable()) a.update_check.join();
  a.update = std::move(found);
}
void OnUpdateFinished(App& a, std::string error) {
  if (a.worker.joinable()) a.worker.join();
  a.busy = false;
  if (error.empty()) {
    // The new files are in place; the old launcher image was only renamed.
    if (StartDetached(a.self)) { if (a.quit) a.quit(); return; }
    error = Tr("A nova versão não iniciou. Feche o aplicativo e execute recover-update para restaurar a anterior.",
               "The new version could not start. Close the application and run recover-update to restore the previous version.");
  }
  a.result = a.cancel ? 2 : 3;
  a.result_title = Tr("Atualização não instalada", "Update not installed");
  a.operation_details = error;
  a.activity_text = a.cancel ? Tr("A atualização foi cancelada.", "The update was cancelled.") :
    Tr("Consulte o Diagnóstico para ver o motivo e tente novamente.", "Check Diagnostics for the cause and try again.");
  a.details = error + "\n" + Utf8(Updates(a));
}

// ---------- Startup ----------
void ConfigureFromPreferences(App& a) {
  if (!io::is_directory(Payload(a))) {
    if (a.root.empty()) if (auto root = FindProjectRoot(a.self)) a.root = root->root;
    return;
  }
  a.preferences = a.self.parent_path() / "data/preferences.txt";
  {
    io::ifstream in(a.preferences); std::string language, root;
    std::getline(in, language); std::getline(in, root); std::getline(in, a.tray_disc);
    if (!language.empty()) english = language == "en";
    auto saved = root == "." ? a.preferences.parent_path() / "environment" : PathFromUtf8(root);
    if (a.root.empty() && !root.empty() && io::is_regular_file(saved / "deps.lock.json")) a.root = saved;
  }
  io::ifstream channel(a.preferences.parent_path() / "update-channel.txt");
  std::string selected; std::getline(channel, selected);
  if (selected == "preview") a.update_channel = UpdateChannel::Preview;
  // A first-time user shouldn't need to choose a source repository. The package
  // prepares its own verified source payload in the user's normal data folder.
  // An existing installation is preserved; its location can be changed in Settings.
  if (a.root.empty()) a.root = a.preferences.parent_path() / "environment";
  a.initializing = true;
}
void Open(App& a) {
  a.initializing = false;
  if (!a.preferences.empty()) CheckEnvironmentAsync(a, a.root);
  else Load(a, a.root);
  CheckForUpdate(a);
}
bool RequestClose(App& a) {
  if (!a.busy) return true;
  if (a.prompt) return false;  // Keep the pending operation's answer callback.
  a.prompt = Prompt{Tr("Operação em andamento", "Operation running"),
    a.storage_deleting ? Tr("A exclusão já foi confirmada. Aguarde a conclusão.", "Deletion has been confirmed. Wait for completion.") :
    a.installing ? Tr("Conclua ou cancele pelo instalador Microsoft e aguarde o retorno.", "Finish or cancel in the Microsoft installer and wait for it to return.") :
    a.session ? Tr("Encerre pela janela da plataforma. Voltar pelo menu do jogo retorna à dashboard.", "End it from the platform window. Returning through the game's menu goes back to the dashboard.") :
    a.finishing_session ? Tr("A sessão já encerrou. Aguarde a conclusão dos registros locais.", "The session has ended. Wait for local diagnostics to finish.") :
    Tr("Cancele a operação e aguarde sua conclusão antes de fechar.", "Cancel the operation and wait for it to finish before closing."),
    {"OK"}, false, {}};
  return false;
}

// ---------- Availability, selection and labels ----------
bool Enabled(const App& a, int id) {
  const bool has = a.selected < a.targets.size();
  const bool native = a.renderer_settings.experimental;
  const bool configured = !a.busy && !a.root.empty();
#ifdef _WIN32
  constexpr bool windows = true;
#else
  constexpr bool windows = false;
#endif
  if (id > kSwapDisc && id <= kSwapDiscLast)
    return a.session && a.disc_request && !a.disc_inserting && a.disc_request->CanInsert(unsigned(id - kSwapDisc));
  switch (id) {
    case kHome: case kDashboards: case kGames: case kImportPage: case kLibrary: case kSearch:
    case kFilter0: case kFilter1: case kFilter2: case kFilter3: case kFilter4: case kResetFilters:
    case kDiscGames: return !a.initializing;
    case kGameList: return !a.initializing && a.checked.size() == a.targets.size();
    case kDetails: case kDismiss: case kGoBack: case kViewIssue: return true;
    case kData: case kOpenLogs: return !a.root.empty();
    case kCancel: return a.busy && !a.session && !a.finishing_session && !a.installing && !a.storage_deleting;
    case kStoragePage: return !a.initializing;
    case kMeasureStorage: case kBackupUserData: case kSelectBackup: case kCleanLogs: return configured;
    case kRestoreBackup: return configured && a.restore_store < a.backup_stores.size();
    case kCleanPreparation: return configured && has && !a.targets[a.selected].exe.empty();
    case kDeleteUserData: return configured && has && !a.targets[a.selected].user_root.empty();
    case kOpenBackup: return !a.last_backup.empty();
    case kStorage: case kRenderer: case kNativeDevelopment: case kFullscreen: case kConsoleLanguage: case kConsoleCountry: return configured;
    case kRendererNative: return configured && native && windows;
    case kApiD3D12: return configured && windows;
    // Windows: Vulkan is an experimental API (Xenos or Native); Linux/macOS: the default.
    case kApiVulkan: return configured && (!windows || native);
    case kRemove: return !a.busy && !a.initializing && Removable(a);
    case kExtrasBack: return !a.busy;
    case kTitleUpdate:
      return has && a.targets[a.selected].generic_aot && a.targets[a.selected].disc_count <= 1 && Enabled(a, kGameExtras);
    case kGameExtras: case kDlcFile: case kDlcFolder: case kLicenseMask:
      return configured && !a.initializing && has && InGameLibrary(a.targets[a.selected]) &&
          a.targets[a.selected].import_error.empty() && !a.targets[a.selected].title_id.empty();
    case kInsertDisc: return !a.busy && !a.initializing && has && InsertableDisc(a.targets[a.selected]) &&
                             a.targets[a.selected].id != a.tray_disc;
    case kEjectDisc: return !a.busy && !a.tray_disc.empty();
    case kImportDisc: return configured && !a.initializing && has && !DiscsOf(a, a.targets[a.selected]).missing.empty();
    case kPrimary: {
      const bool preparable = has && (a.targets[a.selected].importable || a.targets[a.selected].generic_aot);
      const bool ok = a.next_action == kFolder || a.next_action == kDashboards || a.next_action == kImportPage ||
        (a.next_action == kImport && !a.root.empty()) ||
        (a.next_action == kPrepare && preparable && !a.current.prepared && (a.current.inputs_ok || a.current.verification_pending) && a.environment.writable && a.environment.architecture) ||
        (a.next_action == kVerifyTarget && a.current.verification_pending && a.current.launch_candidate) ||
        (a.next_action == kLaunch && (a.current.prepared || a.current.launch_candidate) && a.environment.graphics) ||
        (a.next_action == kStartConsole && a.environment.graphics);
      return !a.busy && ok;
    }
    case kEnhanced: return configured && native && a.renderer_settings.renderer == Renderer::Native;
    case kSharpness:
      return Enabled(a, kEnhanced) && a.renderer_settings.enhanced && a.renderer_settings.present_effect != "bilinear";
    case kFps30: case kFps60: case kFps120: case kFps144: case kFpsCustom: case kPresentRate: case kTimingApply:
    case kEffectBilinear: case kEffectCas: case kEffectFsr: case kScale1: case kScale2: case kScale3: case kScale4:
    case kAnisoGuest: case kAniso2: case kAniso4: case kAniso8: case kAniso16: case kAaNone: case kAaFxaa: case kAaExtreme: case kUltrawide:
    case kFpsLabel: case kPresentLabel: case kSharpnessLabel: case kScaleLabel: case kAnisoLabel: case kAaLabel:
      return Enabled(a, kEnhanced) && a.renderer_settings.enhanced;
    default: return !a.busy;
  }
}
bool Selected(const App& a, int id) {
  const Page page = PageOf(a);
  const auto& r = a.renderer_settings;
  switch (id) {
    case kHome: return page == Page::Home;
    case kGames: return page == Page::Library;
    case kImportPage: return page == Page::Import;
    case kDashboards: return page == Page::Dashboard;
    case kSettings: return page == Page::Settings;
    case kStoragePage: return page == Page::Storage;
    case kDetails: return page == Page::Diagnostics;
    case kFilter0: case kFilter1: case kFilter2: case kFilter3: case kFilter4: return a.filter == id - kFilter0;
    case kLangPt: return !english;
    case kLangEn: return english;
    case kRenderer: return r.renderer == Renderer::Xenos;
    case kRendererNative: return r.renderer == Renderer::Native;
    case kApiD3D12: return r.api == GraphicsApi::D3D12;
    case kApiVulkan: return r.api == GraphicsApi::Vulkan;
    case kNativeDevelopment: return r.experimental;
    case kEnhanced: return r.enhanced;
    case kFps30: return r.framerate == 30;
    case kFps60: return r.framerate == 60;
    case kFps120: return r.framerate == 120;
    case kFps144: return r.framerate == 144;
    case kEffectBilinear: return r.present_effect == "bilinear";
    case kEffectCas: return r.present_effect == "cas";
    case kEffectFsr: return r.present_effect == "fsr";
    case kScale1: case kScale2: case kScale3: case kScale4: return r.scale_x == uint32_t(id - kScale1 + 1) && r.scale_y == r.scale_x;
    case kAnisoGuest: return r.anisotropy == 0;
    case kAniso2: return r.anisotropy == 2;
    case kAniso4: return r.anisotropy == 4;
    case kAniso8: return r.anisotropy == 8;
    case kAniso16: return r.anisotropy == 16;
    case kAaNone: return r.swap_post_effect == "none";
    case kAaFxaa: return r.swap_post_effect == "fxaa";
    case kAaExtreme: return r.swap_post_effect == "fxaa_extreme";
    case kUltrawide: return r.ultrawide;
    case kFullscreen: return r.fullscreen;
    case kCaptureCrash: return a.capture_crash;
    default: return false;
  }
}
std::string Label(const App& a, int id) {
  struct Text { int id; const char* pt; const char* en; };
  static const Text texts[] = {{kFolder, "Pasta do aplicativo", "Application folder"},
       {kCheck, "Verificar computador", "Check computer"},
       {kDetails, "Diagnóstico", "Diagnostics"}, {kData, "Abrir dados locais", "Open local data"},
       {kCancel, "Cancelar", "Cancel"}, {kStorage, "Pasta de saves", "Save data folder"},
       {kStoragePage, "Armazenamento", "Storage"}, {kMeasureStorage, "Atualizar uso", "Refresh usage"},
       {kBackupUserData, "Fazer backup", "Back up user data"}, {kOpenBackup, "Abrir backup", "Open backup"},
       {kSelectBackup, "Importar backup", "Import backup"}, {kRestoreBackup, "Restaurar pasta", "Restore folder"},
       {kCleanLogs, "Limpar logs", "Clear logs"}, {kCleanPreparation, "Excluir preparação", "Delete preparation"},
       {kDeleteUserData, "Excluir perfis e saves", "Delete profiles and saves"}, {kApplyCleanup, "Excluindo arquivos", "Deleting files"},
       {kSettings, "Configurações", "Settings"}, {kImportFolder, "Escolher pasta", "Choose folder"},
       {kGameExtras, "DLCs e atualizações", "DLCs & updates"}, {kExtrasBack, "Voltar ao jogo", "Back to game"},
       {kTitleUpdate, "Instalar Title Update", "Install Title Update"},
       {kDlcFile, "Instalar DLC", "Install DLC"}, {kDlcFolder, "Instalar pasta de DLCs", "Install DLC folder"},
       {kDashboards, "Dashboard", "Dashboard"}, {kGames, "Biblioteca", "Library"}, {kHome, "Início", "Home"},
       {kImportPage, "Importar", "Import"}, {kAddContent, "Adicionar conteúdo", "Add content"}, {kLibrary, "Ver biblioteca", "View library"},
       {kFilter0, "Todos", "All"}, {kFilter1, "Prontos", "Ready"}, {kFilter2, "Preparar", "To prepare"}, {kFilter3, "Atenção", "Attention"}, {kFilter4, "Discos", "Discs"},
       {kResetFilters, "Limpar busca e filtros", "Clear search and filters"},
       {kLangPt, "Português (BR)", "Portuguese (BR)"}, {kLangEn, "English", "English"},
       {kRenderer, "Xenos · Fidelidade", "Xenos · Fidelity"}, {kRendererNative, "Native · Aprimorado", "Native · Enhanced"},
       {kApiD3D12, "Direct3D 12", "Direct3D 12"}, {kApiVulkan, "Vulkan", "Vulkan"},
       {kNativeDevelopment, "Habilitar opções avançadas", "Enable advanced options"},
       {kEnhanced, "Ativar no próximo início", "Enable on next launch"},
       {kAaLabel, "Antisserrilhamento", "Anti-aliasing"},
       {kFps30, "30", "30"}, {kFps60, "60", "60"}, {kFps120, "120", "120"}, {kFps144, "144", "144"},
       {kFpsLabel, "FPS · 30–240", "FPS · 30–240"}, {kPresentLabel, "Limite visual · 0 livre", "Display cap · 0 uncapped"},
       {kTimingApply, "Aplicar ajustes", "Apply changes"},
       {kEffectBilinear, "Bilinear", "Bilinear"}, {kEffectCas, "CAS", "CAS"}, {kEffectFsr, "FSR 1", "FSR 1"},
       {kSharpnessLabel, "Nitidez · 0–100%", "Sharpness · 0–100%"},
       {kScaleLabel, "Resolução interna", "Internal resolution"},
       {kScale1, "1×", "1×"}, {kScale2, "2×", "2×"}, {kScale3, "3×", "3×"}, {kScale4, "4×", "4×"},
       {kAnisoLabel, "Filtragem anisotrópica", "Anisotropic filtering"},
       {kAnisoGuest, "Jogo", "Game"}, {kAniso2, "2×", "2×"}, {kAniso4, "4×", "4×"}, {kAniso8, "8×", "8×"}, {kAniso16, "16×", "16×"},
       {kAaNone, "AA: jogo", "AA: game"}, {kAaFxaa, "FXAA", "FXAA"}, {kAaExtreme, "FXAA+", "FXAA+"},
       {kUltrawide, "Tela ultrawide", "Ultrawide display"},
       {kFullscreen, "Iniciar sessão em tela cheia", "Start session in fullscreen"},
       {kCaptureCrash, "Salvar relatório em caso de falha", "Save a report if a session fails"},
       {kRetry, "Tentar novamente", "Try again"}, {kBannerDetails, "Diagnóstico", "Diagnostics"}, {kBannerLibrary, "Ver biblioteca", "View library"},
       {kDismiss, "Fechar", "Dismiss"}, {kRemove, "Remover da biblioteca", "Remove from library"},
       {kInsertDisc, "Inserir na bandeja", "Insert in disc tray"}, {kEjectDisc, "Ejetar disco", "Eject disc"}, {kDiscGames, "Inserir disco", "Insert disc"},
       {kOpenLogs, "Abrir registros", "Open logs"}};
  if (id == kPrimary) return a.primary_label;
  if (id > kSwapDisc && id <= kSwapDiscLast) return Tr("Inserir disco ", "Insert disc ") + std::to_string(id - kSwapDisc);
  if (id == kImportDisc && a.selected < a.targets.size()) {
    const auto missing = DiscsOf(a, a.targets[a.selected]).missing;
    return Tr("Importar disco", "Import disc") + (missing.empty() ? std::string() : " " + std::to_string(missing.front()));
  }
  if (id == kViewIssue) return a.chip_tone == Tone::Err ? Tr("Ver erro", "View error") : Tr("Ver detalhes", "View details");
  if (id == kLicenseMask) {
    const auto mask = a.selected < a.targets.size() ? a.license_settings.For(a.targets[a.selected].title_id) : std::nullopt;
    return Tr("Máscara de licença: ", "License mask: ") + (mask ? FormatLicenseMask(*mask) : Tr("padrão", "default"));
  }
  if (id == kLanguage) return english ? "Language: English" : "Idioma: Português";
  if (id == kUpdate) return a.update ? Tr("Instalar ", "Install ") + a.update->version : std::string();
  for (const auto& t : texts) if (t.id == id) return Tr(t.pt, t.en);
  return {};
}
std::string OptionCaption(const App& a, int id) {
  if (id == kRenderer) return Tr("Prioriza o visual original do Xbox 360", "Prioritizes the original Xbox 360 look");
  if (id == kRendererNative) return Enabled(a, kRendererNative) || a.busy ?
    Tr("Ajuste resolução, filtros e fluidez", "Adjust resolution, filters and frame rate") :
#ifdef _WIN32
    Tr("Habilite as opções avançadas abaixo", "Enable advanced options below");
#else
    Tr("Não disponível neste sistema", "Not available on this system");
#endif
  if (id == kApiD3D12) return Tr("Padrão do Windows", "Windows default");
  if (id == kApiVulkan) return Tr("Alternativa de compatibilidade gráfica", "Alternative graphics compatibility mode");
  return Tr("Configuração padrão", "Default configuration");
}
const char* PrimaryGlyph(const App& a) {
  if (a.next_action == kDashboards) return "dashboard";
  return a.next_action == kLaunch || a.next_action == kStartConsole ? "play" : a.next_action == kPrepare ? "tools" : a.next_action == kImport ? "file" :
         a.next_action == kImportPage ? "add" : a.next_action == kFolder ? "folder" : "settings";
}

// ---------- Commands ----------
namespace {
void ChangeRenderer(App& a, const RendererSettings& settings) {
  SaveRendererSettings(ProjectPaths{a.root}, settings);
  a.renderer_settings = settings; UpdateRendererControls(a);
}
uint32_t Number(const std::string& text) {
  if (text.empty() || text.size() > 3 || text.find_first_not_of("0123456789") != std::string::npos) return UINT32_MAX;
  return uint32_t(std::stoul(text));
}
// Edits kernel.license_mask of one title. Only the runtime interprets the value.
void AskLicenseMask(App& a, const std::string& title_id, const std::string& name, const std::string& error = {}) {
  a.prompt = Prompt{Tr("Máscara de licença", "License mask"),
    (error.empty() ? std::string() : error + "\n\n") + name + " (" + title_id + ")\n\n" +
    Tr("Valor de license_mask que o runtime informa ao jogo quando ele consulta suas licenças. Use um número decimal ou hexadecimal, de 0 a 0xFFFFFFFF, só com as licenças que você possui.\n\n"
       "O pacote do jogo e a licença gravada nele não são alterados. A mudança vale para este título a partir da próxima sessão.",
       "The license_mask value the runtime reports when the game asks for its licenses. Enter a decimal or hexadecimal number from 0 to 0xFFFFFFFF, only for licenses you own.\n\n"
       "The game package and the license stored in it are not changed. The change applies to this title from the next session."),
    {Tr("Salvar", "Save"), Tr("Cancelar", "Cancel"), Tr("Usar padrão", "Use default")}, false,
    [title_id, name](App& app, int choice) {
      if ((choice != 0 && choice != 2) || app.busy || app.root.empty()) return;
      auto settings = app.license_settings;
      if (choice == 2) settings.titles.erase(title_id);
      else if (const auto mask = ParseLicenseMask(app.license_text)) settings.titles[title_id] = *mask;
      else {
        AskLicenseMask(app, title_id, name, Tr("Valor inválido. Exemplos: 0, 1 ou 0x1.", "Invalid value. Examples: 0, 1 or 0x1."));
        return;
      }
      WorkspaceLease lease(ProjectPaths{app.root});
      SaveLicenseSettings(ProjectPaths{app.root}, settings);
      app.license_settings = std::move(settings);
    }, &a.license_text};
}
void Prepare(App& a) {
  if (!a.environment.toolchain) {
#ifdef _WIN32
    a.prompt = Prompt{"Microsoft Build Tools 2022", Tr("Falta o componente C++ do Microsoft Build Tools 2022. Abrir o instalador oficial com os componentes necessários selecionados?\n\nEsta é uma instalação no sistema: o Windows pode pedir permissão de administrador. O instalador mostra espaço, downloads e termos antes da instalação. Use o próprio instalador para cancelar. Jogos e dados serão preservados.", "Microsoft Build Tools 2022 C++ is missing. Open the official installer with the required components preselected?\n\nThis changes the system: Windows may request administrator permission. The installer shows space, downloads and terms before installation. Cancel using the installer itself. Games and data are preserved."),
                      {Tr("Abrir instalador", "Open installer"), Tr("Cancelar", "Cancel")}, false, [](App& app, int answer) { if (answer == 0) Start(app, kInstall); }};
#else
    a.prompt = Prompt{Tr("Componentes necessários", "Required components"),
      Tr("Faltam componentes para preparar este conteúdo. Consulte a lista no Diagnóstico. Depois de instalá-los, selecione Verificar computador.",
         "Components needed to prepare this content are missing. See the list in Diagnostics. After installing them, select Check computer."),
      {"OK"}, true, {}};
#endif
    return;
  }
#ifdef _WIN32
  // Start offline. The worker checks receipts, archives and SDK pins before
  // asking for permission at the first step that actually needs the network.
  InspectSelected(a);
  if (a.current.inputs_ok || a.current.verification_pending) Start(a, kPrepare);
#else
  a.prompt = Prompt{"x360-native", Tr("Este conteúdo será preparado para o seu computador. Isso pode levar alguns minutos. Recomendamos 30 GiB de espaço livre. Os arquivos ficam na pasta do aplicativo.\n\nContinuar?", "This content will be prepared for your computer. This can take a few minutes. We recommend 30 GiB of free space. Files stay in the application folder.\n\nContinue?"),
                    {Tr("Preparar", "Prepare"), Tr("Cancelar", "Cancel")}, false,
                    [](App& app, int answer) {
                      if (answer != 0) return;
                      InspectSelected(app);
                      if (app.current.inputs_ok || app.current.verification_pending) Start(app, kPrepare);
                    }};
#endif
}
}  // namespace
void Command(App& a, int id) {
  Guard(a, [&] {
    ActionTrace trace("ui.command." + std::to_string(id));
    if (id == kPrimary) id = a.next_action;
    if (id == kViewIssue) { a.show_details = true; a.settings = false; return; }
    if (id == kGoBack) { GoBack(a); return; }
    if (id == kDismiss) { a.result = 0; return; }
    if (id == kBannerDetails) id = kDetails;
    if (id == kBannerLibrary) id = kLibrary;
    if (a.busy && id != kDetails && id != kData && id != kOpenLogs && id != kCancel && id != kDismiss &&
        id != kHome && id != kDashboards && id != kGames && id != kImportPage && id != kLibrary && id != kStoragePage &&
        id != kSearch && id != kResetFilters && id != kGameList && id != kDiscGames && !(id >= kFilter0 && id <= kFilter4) &&
        !(id > kSwapDisc && id <= kSwapDiscLast)) return;
    if (id > kSwapDisc && id <= kSwapDiscLast) {
      // The console reads whatever disc is put in; the game itself refuses a wrong one.
      if (Enabled(a, id) && InsertDisc(a.disc_channel, unsigned(id - kSwapDisc))) a.disc_inserting = unsigned(id - kSwapDisc);
      return;
    }
    if (id == kDetails || id == kSettings) {
      if (id == kDetails) { a.show_details = !a.show_details; a.settings = false; }
      else { if (a.busy) return; a.settings = !a.settings; a.show_details = false; }
      if (!a.show_details && !a.settings && !a.busy) InspectSelected(a);
      return;
    }
    if (id == kStoragePage) {
      if (a.initializing) return;
      Navigate(a, id);
      if (!a.busy && !a.root.empty() && !a.storage_usage.ready) StartStorageOperation(a);
      return;
    }
    if (id == kMeasureStorage) { if (Enabled(a, id)) StartStorageOperation(a); return; }
    if (id == kBackupUserData) {
      if (Enabled(a, id)) a.pick = PickRequest{id, true, Tr("Escolha onde guardar o backup de perfis e saves", "Choose where to store the profiles and saves backup")};
      return;
    }
    if (id == kSelectBackup) {
      if (Enabled(a, id)) a.pick = PickRequest{id, true, Tr("Escolha a pasta que contém backup.json", "Choose the folder containing backup.json")};
      return;
    }
    if (id == kRestoreBackup) {
      if (!Enabled(a, id)) return;
      const auto& store = a.backup_stores[a.restore_store];
      const auto destination = RestoreDestination(ProjectPaths{a.root}, a.targets, store);
      a.prompt = Prompt{Tr("Restaurar dados de usuário", "Restore user data"),
        Tr("Origem no backup: ", "Backup source: ") + store.source + "\n" +
        Tr("Destino neste computador: ", "Destination on this computer: ") + Utf8(destination) + "\n\n" +
        std::to_string(store.files) + Tr(" arquivos · ", " files · ") + FormatBytes(store.bytes) + "\n\n" +
        Tr("A pasta selecionada substituirá os dados desse destino. Os dados atuais serão preservados ao lado em uma pasta before-restore. Encerre todas as sessões que usam esses dados. Os hashes serão verificados antes da troca.",
           "The selected folder will replace data at this destination. Current data will be preserved beside it in a before-restore folder. End all sessions using these data. Hashes will be verified before the swap."),
        {Tr("Cancelar", "Cancel"), Tr("Restaurar", "Restore")}, true,
        [source = a.restore_source, index = a.restore_store](App& app, int answer) { if (answer == 1) StartStorageOperation(app, kRestoreBackup, source, index); }};
      return;
    }
    if (id == kCleanLogs || id == kCleanPreparation || id == kDeleteUserData) {
      if (Enabled(a, id)) StartStorageOperation(a, id);
      return;
    }
    if (id == kOpenBackup) { if (a.open_path && !a.last_backup.empty()) a.open_path(a.last_backup); return; }
    if ((id == kData || id == kOpenLogs) && !a.root.empty()) {
      auto p = id == kOpenLogs && !a.logs.empty() && io::is_directory(a.logs) ? a.logs : a.root / ".local";
      io::create_directories(p);
      if (a.open_path) a.open_path(p);
      return;
    }
    if (id == kCancel) { if (Enabled(a, id)) { a.cancel = true; a.activity_text = Tr("Cancelando... Aguarde a etapa atual terminar com segurança.", "Cancelling... Wait for the current step to finish safely."); } return; }
    if (id == kCaptureCrash) { a.capture_crash = !a.capture_crash; return; }
    if (id == kEnhanced || (id >= kFps30 && id <= kFps144) || id == kTimingApply || (id >= kEffectBilinear && id <= kEffectFsr) ||
        (id >= kScale1 && id <= kScale4) || (id >= kAnisoGuest && id <= kAniso16) || (id >= kAaNone && id <= kAaExtreme) || id == kUltrawide) {
      if (a.root.empty() || !a.renderer_settings.experimental || a.renderer_settings.renderer != Renderer::Native) return;
      auto settings = a.renderer_settings;
      if (id == kEnhanced) settings.enhanced = !settings.enhanced;
      else if (id == kUltrawide) settings.ultrawide = !settings.ultrawide;
      else if (id >= kScale1 && id <= kScale4) settings.scale_x = settings.scale_y = uint32_t(id - kScale1 + 1);
      else if (id >= kAnisoGuest && id <= kAniso16) { const uint32_t values[] = {0, 2, 4, 8, 16}; settings.anisotropy = values[id - kAnisoGuest]; }
      else if (id >= kAaNone && id <= kAaExtreme) { const char* effects[] = {"none", "fxaa", "fxaa_extreme"}; settings.swap_post_effect = effects[id - kAaNone]; }
      else if (id >= kEffectBilinear && id <= kEffectFsr) { const char* effects[] = {"bilinear", "cas", "fsr"}; settings.present_effect = effects[id - kEffectBilinear]; }
      else if (id == kTimingApply) {
        const auto fps = Number(a.fps_text), present = Number(a.present_text);
        if (fps == UINT32_MAX || present == UINT32_MAX) throw std::runtime_error(Tr("Informe FPS e limite visual (0 = livre).", "Enter FPS and display cap (0 = uncapped)."));
        settings.framerate = fps; settings.present_rate = present;
        if (settings.present_effect != "bilinear") {
          const auto strength = Number(a.sharpness_text);
          if (strength > 100) throw std::runtime_error(Tr("Nitidez deve estar entre 0 e 100%.", "Sharpness must be between 0 and 100%."));
          if (settings.present_effect == "cas") settings.cas_sharpness = strength;
          else settings.fsr_sharpness_reduction = (100 - strength) * 2;
        }
      } else { const uint32_t presets[] = {30, 60, 120, 144}; settings.framerate = presets[id - kFps30]; }
      ChangeRenderer(a, settings); return;
    }
    if (id == kRenderer || id == kRendererNative || id == kNativeDevelopment || id == kFullscreen || id == kApiD3D12 || id == kApiVulkan) {
      if (a.root.empty() || (id != kFullscreen && id != kNativeDevelopment && !Enabled(a, id))) return;
      auto settings = a.renderer_settings;
      if (id == kFullscreen) settings.fullscreen = !settings.fullscreen;
      else if (id == kNativeDevelopment) {
        settings.experimental = !settings.experimental;
        // Without development access only the default renderer/API of this host remains.
        if (!settings.experimental) { settings.renderer = Renderer::Xenos; settings.api = RendererSettings{}.api; }
      } else if (id == kRendererNative) settings.renderer = Renderer::Native;
      else if (id == kApiD3D12) settings.api = GraphicsApi::D3D12;
      else if (id == kApiVulkan) settings.api = GraphicsApi::Vulkan;
      else settings.renderer = Renderer::Xenos;
      ChangeRenderer(a, settings); return;
    }
    if (id == kHome || id == kDashboards || id == kGames || id == kImportPage || id == kAddContent || id == kLibrary) {
      Navigate(a, id); Load(a, a.root); return;
    }
    if (id == kResetFilters) { a.filter = 0; SetQuery(a, {}); return; }
    if (id == kDiscGames) { Navigate(a, kLibrary); a.query.clear(); a.filter = kFilter4 - kFilter0; Load(a, a.root); return; }
    if (id == kExtrasBack || id == kGameExtras) {
      if (Enabled(a, id)) a.extras_game = id == kExtrasBack ? std::string{} : a.targets[a.selected].id;
      return;
    }
    if (id == kLicenseMask) {
      if (!Enabled(a, id)) return;
      const auto& game = a.targets[a.selected];
      const auto mask = a.license_settings.For(game.title_id);
      a.license_text = mask ? FormatLicenseMask(*mask) : std::string();
      AskLicenseMask(a, game.title_id, DisplayName(game));
      return;
    }
    if (PackageAction(id)) {
      if (!Enabled(a, id)) return;
      if (id != kTitleUpdate && ConsoleDashboard(a, a.targets.size()) >= a.targets.size()) {
        a.prompt = Prompt{"x360-native", Tr("Selecione uma dashboard para definir onde instalar as DLCs.", "Select a dashboard to choose where to install DLCs."),
          {Tr("Escolher dashboard", "Choose dashboard"), Tr("Cancelar", "Cancel")}, false,
          [](App& app, int choice) { if (!choice) Command(app, kDashboards); }};
        return;
      }
      a.pick = PickRequest{id, id == kDlcFolder,
        id == kTitleUpdate ? Tr("Escolha o Title Update original deste jogo", "Choose the original Title Update for this game") :
        id == kDlcFolder ? Tr("Escolha a pasta com pacotes de DLC", "Choose the folder with DLC packages") :
                           Tr("Escolha o pacote original da DLC", "Choose the original DLC package")};
      return;
    }
    if (id == kImportDisc) {
      if (!Enabled(a, id)) return;
      const auto& t = a.targets[a.selected];
      a.pick = PickRequest{kImport, false, Tr("Selecione o disco ", "Select disc ") + std::to_string(DiscsOf(a, t).missing.front()) +
          Tr(" de ", " of ") + DisplayName(t)};
      return;
    }
    if (id >= kFilter0 && id <= kFilter4) { a.filter = id - kFilter0; RebuildRows(a); KeepSelectionVisible(a); InspectSelected(a); return; }
    if (id == kStorage) { a.pick = PickRequest{kStorage, true, Tr("Selecione a pasta de saves e perfis", "Select the saves and profiles folder")}; return; }
    if (id == kFolder) { a.pick = PickRequest{kFolder, true, Tr("Escolha uma pasta vazia para o ambiente ou uma existente do x360-native", "Choose an empty environment folder or an existing x360-native environment")}; return; }
    if (id == kImport || id == kImportFolder) {
      a.pick = PickRequest{kImport, id == kImportFolder, id == kImport ? Tr("Selecione um arquivo original", "Select an original file") : Tr("Selecione a pasta com seus arquivos originais", "Select the folder with your original files")};
      return;
    }
    if (id == kLanguage || id == kLangPt || id == kLangEn) {
      english = id == kLanguage ? !english : id == kLangEn;
      auto selected = a.selected; Load(a, a.root); a.selected = selected; InspectSelected(a);
      if (!a.busy && a.import_diagnostic) {
        a.activity_text = a.import_diagnostic(false); a.operation_details = a.import_diagnostic(true); a.result_title = ImportResultTitle(a);
      }
      SavePreferences(a); return;
    }
    if (id == kUpdate && a.update) {
      const auto question = Tr("Instalar a versão ", "Install version ") + a.update->version + Tr(" (atual: ", " (current: ") + X360N_VERSION + ")?\n\n" +
        Tr("A atualização será baixada e verificada. Seus jogos, perfis, saves e configurações serão mantidos. "
           "O aplicativo será reiniciado ao terminar.",
           "The update will be downloaded and verified. Your games, profiles, saves and settings will be kept. "
           "The application will restart when finished.");
      a.prompt = Prompt{"x360-native", question, {Tr("Instalar", "Install"), Tr("Cancelar", "Cancel")}, false, [](App& app, int answer) { if (answer == 0) StartUpdate(app); }};
      return;
    }
    if (id == kInsertDisc || id == kEjectDisc) {
      // Console hardware state for the next session; a running session keeps
      // the disc it started with, as the supervisor verified it.
      if (!Enabled(a, id)) return;
      a.tray_disc = id == kInsertDisc ? a.targets[a.selected].id : std::string();
      SavePreferences(a);
      InspectSelected(a);
      return;
    }
    if (id == kRemove) {
      if (!Removable(a)) return;
      const auto& t = a.targets[a.selected];
      const auto question = Tr("Remover \"", "Remove \"") + DisplayName(t) + Tr("\" da biblioteca?\n\n", "\" from the library?\n\n") +
        Tr("Serão apagados deste ambiente: a cópia importada do jogo, sua cópia na My Games das dashboards e os arquivos preparados para este computador. "
           "Saves, perfis e o arquivo original que você importou são mantidos. Uma pasta importada no próprio local não é apagada.\n\n"
           "Para jogar de novo, importe e prepare o jogo outra vez.",
           "This deletes from the environment: the game's imported copy, its copy in the dashboards' My Games and its prepared files for this computer. "
           "Saves, profiles and the original file you imported are kept. A folder imported in place is not deleted.\n\n"
           "To play again, import and prepare the game again.");
      // The safe answer is the default one.
      a.prompt = Prompt{"x360-native", question, {Tr("Cancelar", "Cancel"), Tr("Remover", "Remove")}, true, [](App& app, int answer) { if (answer == 1) Start(app, kRemove); }};
      return;
    }
    if (id == kRetry) {
      a.result = 0;
      if (a.last_action == kMeasureStorage || a.last_action == kBackupUserData || a.last_action == kSelectBackup)
        StartStorageOperation(a, a.last_action, a.last_source);
      else if (a.last_action == kRestoreBackup) Command(a, kRestoreBackup);
      else if (a.last_action == kUpdate) StartUpdate(a);
      else if (PackageAction(a.last_action)) {
        const auto index = IndexOf(a, a.operation_target);
        if (index >= a.targets.size()) return;
        Navigate(a, kGames);
        a.selected = index;
        a.extras_game = a.operation_target;
        InspectSelected(a);
        Command(a, a.last_action);
      }
      else if (a.last_action == kImport && !a.last_source.empty()) Start(a, kImport, a.last_source);
      else if (a.last_action == kPrepare || a.last_action == kLaunch || a.last_action == kVerifyTarget) {
        const auto index = IndexOf(a, a.operation_target);
        if (index >= a.targets.size()) throw std::runtime_error("O alvo da operação não está mais neste catálogo. Verifique o ambiente.");
        Navigate(a, a.targets[index].kind == "dashboard" ? kDashboards : kGames);
        Load(a, a.root); a.selected = index; InspectSelected(a);
        Command(a, a.last_action);
      }
      return;
    }
    if (id == kCheck) {
      if (!a.preferences.empty()) { CheckEnvironmentAsync(a, a.root, true); return; }
      Load(a, a.root, InspectionMode::Full); return;
    }
    if (id == kPrepare) { Prepare(a); return; }
    // A game starts through the console: Home's dashboard opens, and the game is in its My Games.
    if (id == kStartConsole) {
      Navigate(a, kHome); Load(a, a.root);
      if (a.next_action == kLaunch && (a.current.prepared || a.current.launch_candidate)) Start(a, kLaunch);
      return;
    }
    if (id == kLaunch || id == kVerifyTarget) {
      InspectSelected(a);
      if ((id == kLaunch && (a.current.prepared || a.current.launch_candidate)) ||
          (id == kVerifyTarget && a.current.verification_pending)) Start(a, id);
    }
  });
}
void SelectRow(App& a, size_t row) {
  if (row < a.rows.size()) {
    if (a.selected != a.rows[row]) a.extras_game.clear();
    a.selected = a.rows[row];
    if (!a.games && a.targets[a.selected].session) a.console_dashboard = a.targets[a.selected].id;
    Guard(a, [&] { InspectSelected(a); });
  }
}
void SetQuery(App& a, const std::string& text) {
  a.query = Lower(text);
  RebuildRows(a); KeepSelectionVisible(a);
  Guard(a, [&] { InspectSelected(a); });
}
void SetConsoleValue(App& a, int id, uint32_t value) {
  Guard(a, [&] {
    if (a.root.empty() || a.busy) return;
    auto settings = a.console_settings;
    if (id == kConsoleLanguage) settings.language = value; else settings.country = value;
    WorkspaceLease lease(ProjectPaths{a.root});
    SaveConsoleSettings(ProjectPaths{a.root}, settings);
    a.console_settings = settings;
  });
}
void Picked(App& a, int command, const fs::path& path) {
  a.pick.reset();
  if (path.empty()) return;
  Guard(a, [&] {
    if (PackageAction(command)) {
      if (Enabled(a, command) && a.extras_game == a.targets[a.selected].id) Start(a, command, path);
      return;
    }
    if (command == kImport) { Start(a, kImport, path); return; }
    if (command == kBackupUserData || command == kSelectBackup) { if (Enabled(a, command)) StartStorageOperation(a, command, path); return; }
    if (command == kStorage) {
      a.prompt = Prompt{"x360-native", Tr("Usar esta pasta nas próximas sessões? Os dados anteriores permanecem na pasta original e não serão movidos ou apagados. Para reutilizar saves existentes, escolha a pasta que contém os diretórios dos títulos.", "Use this folder in future sessions? Previous data stays in its original folder and will not be moved or deleted. To reuse existing saves, choose the folder containing the title directories."),
                        {Tr("Usar pasta", "Use folder"), Tr("Cancelar", "Cancel")}, false,
                        [path](App& app, int answer) {
                          if (answer != 0) return;
                          WorkspaceLease lease(ProjectPaths{app.root}); SetUserDataRoot(ProjectPaths{app.root}, path);
                          app.targets.clear(); app.catalog_loaded = false; Load(app, app.root);
                          app.storage_usage = {}; app.user_folders.clear();
                        }};
      return;
    }
    if (command == kFolder) {
      if (!a.preferences.empty()) { CheckEnvironmentAsync(a, path); return; }
      a.targets.clear(); a.checked.clear(); a.catalog_loaded = false;
      Load(a, path); SavePreferences(a);
    }
  });
}
void Drop(App& a, const fs::path& path) {
  if (a.busy || path.empty()) return;
  Guard(a, [&] { Navigate(a, kImportPage); Load(a, a.root); Start(a, kImport, path); });
}
void Answer(App& a, int button) {
  if (!a.prompt) return;
  auto prompt = std::move(*a.prompt); a.prompt.reset();
  if (prompt.answer) Guard(a, [&] { prompt.answer(a, button); });
}
}  // namespace x360n::desktop
