#include "../frontend.h"
#include "app_text.h"
#include <cstdio>

namespace x360n::ui {
using namespace desktop;
namespace {
std::string GB(uintmax_t bytes) {
  char text[64]; std::snprintf(text, sizeof(text), "%.2f GB", double(bytes) / 1000000000.0);
  return text;
}
}
void StoragePage(Ui& ui, const Frame& f) {
  auto s = [](float v) { return T().S(v); };
  auto& a = ui.a;
  const auto& usage = a.storage_usage;
  const auto viewport = Rect(f.sb + 1, f.yc, f.W - f.sb - 1, f.bottom - f.yc);
  ImGui::SetCursorScreenPos(viewport.Min);
  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
  ImGui::BeginChild("storage", viewport.GetSize(), ImGuiChildFlags_NavFlattened, ImGuiWindowFlags_NoBackground);
  auto* page = ui.dl; ui.dl = ImGui::GetWindowDrawList(); ui.scrolled = true;
  const float x = f.cx, w = f.cw - s(12), inner = w - s(40), left = x + s(20);
  float y = ImGui::GetCursorScreenPos().y;
  const auto total = usage.ready ? GB(usage.total) : Tr("Ainda não medido", "Not measured yet");
  auto card = Rect(x, y, w, s(132)); Card(ui, card); ui.card = card;
  Heading(ui, card, "save", Tr("Total do projeto", "Project total"));
  TextBlock(ui, 0, total, Rect(left, y + s(48), inner, s(36)), Font::Headline, P.text, false);
  const auto free = usage.space_known ? Tr("Livre no disco do projeto: ", "Free on the project drive: ") + GB(usage.available) :
      Tr("Abra esta aba ou atualize para medir.", "Open this page or refresh to measure.");
  TextBlock(ui, 0, free, Rect(left, y + s(96), inner, s(24)), Font::Body, P.muted, false);
  y += s(148);
  const char* pt[] = {"Perfis, saves e dados de usuário", "Conteúdos originais e importados", "Preparações e binários AOT", "SDK e ferramentas", "Caches, logs e diagnósticos", "Aplicativo e outros arquivos"};
  const char* en[] = {"Profiles, saves and user data", "Original and imported content", "Preparations and AOT binaries", "SDK and toolchains", "Caches, logs and diagnostics", "Application and other files"};
  card = Rect(x, y, w, s(24 + 6 * 38)); Card(ui, card); ui.card = card;
  for (size_t i = 0; i < size_t(StorageKind::Count); ++i) {
    const float row = y + s(12) + i * s(38), value_w = s(150);
    TextBlock(ui, 0, english ? en[i] : pt[i], Rect(left, row, inner - value_w - s(12), s(26)), Font::Body, P.text, false);
    TextBlock(ui, 0, usage.ready ? GB(usage.bytes[i]) : "—", Rect(left + inner - value_w, row, value_w, s(26)), Font::Bold, P.text, false, Right);
  }
  y = card.Max.y + s(16);
  ui.card = {};
  std::string note = Tr("Tamanho dos arquivos (1 GB = 1 bilhão de bytes); links compartilhados são contados uma vez. Inclui as pastas externas vinculadas ao projeto. Compressão e espaço reservado pelo disco podem mudar o uso real.",
    "File sizes (1 GB = 1 billion bytes); shared links are counted once. Includes external folders associated with the project. Compression and disk allocation can change actual disk usage.");
  if (usage.ready && (usage.unreadable || usage.redirects)) note += "\n" + std::to_string(usage.unreadable) + Tr(" caminhos sem leitura; ", " unreadable paths; ") +
      std::to_string(usage.redirects) + Tr(" links internos não percorridos. Pastas vinculadas conhecidas são medidas diretamente.", " internal links not traversed. Known linked folders are measured directly.");
  const float note_h = WrappedHeight(Font::Caption, note, inner);
  TextBlock(ui, 0, note, Rect(left, y, inner, note_h), Font::Caption, usage.unreadable ? P.warn : P.muted);
  ui.card = {}; y += note_h + s(20);
  const auto backup_note = Tr("Copia as pastas completas de usuário: perfis, avatares, saves e os caches ou conteúdos que elas contêm. Não copia as pastas separadas de originais e builds. Encerre a sessão antes de copiar; cada arquivo é verificado por SHA-256.",
    "Copies complete user folders: profiles, avatars, saves and any caches or content they contain. Separate original-content and build folders are excluded. End the session before copying; every file is verified with SHA-256.");
  const float backup_h = WrappedHeight(Font::Body, backup_note, inner);
  const int ids[] = {kMeasureStorage, kBackupUserData, kSelectBackup, kOpenBackup};
  float need = 0; for (int id : ids) need = std::max(need, ButtonWidth(ui, id, true));
  const int columns = 2 * need + s(8) <= inner ? 2 : 1;
  const float row_h = s((4 / columns) * 48 - 8);
  std::string folders;
  for (const auto& path : a.user_folders) { if (!folders.empty()) folders += '\n'; folders += Utf8(path); }
  if (folders.empty()) folders = Tr("As pastas de usuário serão listadas após a medição.", "User folders will be listed after measurement.");
  const auto folder_h = WrappedHeight(Font::Caption, folders, inner);
  const auto last = a.last_backup.empty() ? std::string{} : Tr("Último backup: ", "Last backup: ") + Utf8(a.last_backup);
  const float last_h = last.empty() ? 0 : WrappedHeight(Font::Caption, last, inner) + s(12);
  card = Rect(x, y, w, s(56) + backup_h + s(16) + row_h + s(16) + folder_h + s(20) + last_h);
  Card(ui, card); ui.card = card;
  Heading(ui, card, "folder", Tr("Backup de dados de usuário", "User data backup"));
  TextBlock(ui, 0, backup_note, Rect(left, y + s(56), inner, backup_h), Font::Body, P.muted);
  const float by = y + s(56) + backup_h + s(16);
  int slot = 0;
  for (int id : ids) {
    const auto bw = (inner - (columns - 1) * s(8)) / columns;
    Button(ui, id, id == kBackupUserData ? Kind::Primary : Kind::Secondary,
      Rect(left + (slot % columns) * (bw + s(8)), by + (slot / columns) * s(48), bw, s(40)), id == kMeasureStorage ? "refresh" : "folder", 2);
    ++slot;
  }
  const float fy = y + s(56) + backup_h + s(16) + row_h + s(16);
  TextBlock(ui, 0, folders, Rect(left, fy, inner, folder_h), Font::Caption, P.muted);
  if (!last.empty()) TextBlock(ui, 0, last, Rect(left, fy + folder_h + s(12), inner, last_h - s(12)), Font::Caption, P.muted);

  auto combo = [&](const char* id, const std::string& preview, float cy, const std::vector<std::string>& labels, size_t selected,
                   const std::function<void(size_t)>& choose) {
    const auto r = Rect(left, cy, inner, s(40));
    ImGui::SetCursorScreenPos(r.Min); ImGui::SetNextItemWidth(inner);
    ImGui::PushStyleColor(ImGuiCol_FrameBg, ImGui::ColorConvertU32ToFloat4(P.surface2));
    ImGui::PushStyleColor(ImGuiCol_PopupBg, ImGui::ColorConvertU32ToFloat4(P.surface));
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(s(10), (s(40) - FontSize(Font::Body)) / 2));
    ImGui::BeginDisabled(a.busy || labels.empty()); Push(Font::Body);
    if (ImGui::BeginCombo(id, preview.c_str(), ImGuiComboFlags_HeightLarge)) {
      for (size_t i = 0; i < labels.size(); ++i) {
        ImGui::PushID(int(i));
        if (ImGui::Selectable(labels[i].c_str(), i == selected)) ui.deferred.push_back([choose, i] { choose(i); });
        if (i == selected) ImGui::SetItemDefaultFocus();
        ImGui::PopID();
      }
      ImGui::EndCombo();
    }
    Pop(); ImGui::EndDisabled(); ImGui::PopStyleVar(); ImGui::PopStyleColor(2);
    ui.Place(0, r, "combo", preview);
  };
  y = card.Max.y + s(16);
  if (!a.backup_stores.empty()) {
    std::vector<std::string> labels;
    for (size_t i = 0; i < a.backup_stores.size(); ++i) labels.push_back(Tr("Pasta ", "Folder ") + std::to_string(i + 1) + " · " + GB(a.backup_stores[i].bytes));
    const size_t selected = std::min(a.restore_store, a.backup_stores.size() - 1);
    const auto info = Tr("Backup: ", "Backup: ") + Utf8(a.restore_source) + "\n" + Tr("Origem no PC anterior: ", "Source on the previous PC: ") + a.backup_stores[selected].source;
    const float info_h = WrappedHeight(Font::Caption, info, inner);
    card = Rect(x, y, w, s(56 + 40 + 12 + 16 + 40 + 20) + info_h); Card(ui, card); ui.card = card;
    Heading(ui, card, "save", Tr("Restaurar backup", "Restore backup"));
    combo("##backup-store", labels[selected], y + s(56), labels, selected, [&a](size_t i) { if (!a.busy) a.restore_store = i; });
    TextBlock(ui, 0, info, Rect(left, y + s(108), inner, info_h), Font::Caption, P.muted);
    Button(ui, kRestoreBackup, Kind::Secondary, Rect(left, y + s(124) + info_h, inner, s(40)), "save", 2);
    y = card.Max.y + s(16);
  }
  const auto clean_note = Tr("Selecione o conteúdo para excluir sua preparação ou seus dados de usuário. Cada ação mostra os caminhos e pede confirmação. Para remover jogos importados, use a Biblioteca.",
    "Select content to delete its preparation or user data. Every action shows paths and asks for confirmation. Use the Library to remove imported games.");
  const float clean_h = WrappedHeight(Font::Body, clean_note, inner);
  const int cleanup_ids[] = {kCleanLogs, kCleanPreparation, kDeleteUserData, kGames};
  float cleanup_need = 0; for (int id : cleanup_ids) cleanup_need = std::max(cleanup_need, ButtonWidth(ui, id, true));
  const int cleanup_columns = 2 * cleanup_need + s(8) <= inner ? 2 : 1;
  const float cleanup_rows = s((4 / cleanup_columns) * 48 - 8);
  card = Rect(x, y, w, s(56 + 16 + 40 + 16 + 20) + clean_h + cleanup_rows); Card(ui, card); ui.card = card;
  Heading(ui, card, "tools", Tr("Gerenciar arquivos", "Manage files"));
  TextBlock(ui, 0, clean_note, Rect(left, y + s(56), inner, clean_h), Font::Body, P.muted);
  std::vector<std::string> titles; for (const auto& target : a.targets) titles.push_back(DisplayName(target));
  combo("##storage-target", a.selected < titles.size() ? titles[a.selected] : Tr("Nenhum conteúdo", "No content"),
    y + s(72) + clean_h, titles, a.selected, [&a](size_t i) { if (!a.busy) { a.selected = i; InspectSelected(a); } });
  slot = 0;
  for (int id : cleanup_ids) {
    const auto bw = (inner - (cleanup_columns - 1) * s(8)) / cleanup_columns;
    Button(ui, id, Kind::Secondary, Rect(left + (slot % cleanup_columns) * (bw + s(8)), y + s(128) + clean_h + (slot / cleanup_columns) * s(48), bw, s(40)), id == kGames ? "library" : "warning", 2);
    ++slot;
  }
  ImGui::SetCursorScreenPos(ImVec2(x, card.Max.y + s(12))); ImGui::Dummy(ImVec2(1, 1));
  ui.card = {}; ui.scrolled = false; ui.dl = page;
  ImGui::EndChild(); ImGui::PopStyleVar();
}
}  // namespace x360n::ui
