#include "../frontend.h"
#include "app_text.h"
#include <algorithm>

namespace x360n::ui {
using namespace desktop;
namespace {
float s(float v) { return T().S(v); }

// drive: the panel has room for the status and the console drive; otherwise the drive takes its place.
void ConsolePanel(Ui& ui, const ImRect& panel, bool drive, bool compact) {
  auto* dl = ui.dl;
  const auto& a = ui.a;
  const float x = panel.Min.x + s(28), y = panel.Min.y;
  const float art_w = std::min(panel.GetWidth() * .40f, s(520));
  const float text_w = panel.GetWidth() - art_w - s(40);
  const int start = dl->VtxBuffer.Size;
  Round(dl, panel, s(18), P.surface);
  ImGui::ShadeVertsLinearColorGradientKeepAlpha(dl, start, dl->VtxBuffer.Size, panel.Min, panel.Max,
                                               Rgb(17, 32, 31), Rgb(18, 91, 62));
  const ImVec2 center(panel.Max.x - art_w / 2, panel.GetCenter().y);
  dl->PushClipRect(panel.Min + ImVec2(1, 1), panel.Max - ImVec2(1, 1), true);
  for (int i = 0; i < 10; ++i) {
    const float radius = art_w * (.29f + .035f * i);
    dl->AddCircle(center, radius, Rgb(113, 240, 155, 85 - i * 8), 96, s(1));
  }
  dl->AddCircleFilled(center, art_w * .25f, Rgb(100, 232, 129, 25), 96);
  ControllerArt(dl, center, std::min(art_w * .65f, panel.GetHeight() * .98f));
  dl->PopClipRect();
  Round(dl, panel, s(18), 0, Rgb(43, 90, 72));
  if (ui.record) ui.cards.push_back(panel);
  ui.card = panel;
  Chip(ui, x, y + s(24), a.chip_text, a.chip_tone);
  const float label_x = x + ChipWidth(a.chip_text) + s(12);
  if (!a.selection_title.empty() && label_x < x + text_w)
    Text(dl, Font::Caption, a.selection_title, ImRect(label_x, y + s(24), x + text_w, y + s(50)), P.muted);
  TextBlock(ui, 0, "Xbox 360", Rect(x, y + s(62), text_w, s(42)), Font::Headline, P.text, false);
  const float by = panel.Max.y - s(74);
  // The disc left in the console drive, shown as the console's own state.
  const auto tray = std::find_if(a.targets.begin(), a.targets.end(), [&](const auto& t) { return t.id == a.tray_disc; });
  const bool disc = !a.tray_disc.empty() && tray != a.targets.end();
  const float status_bottom = drive ? by - s(56) : by - s(4);
  if (!drive || !compact) TextBlock(ui, 0, a.status, Rect(x, y + s(110), text_w, status_bottom - y - s(110)), Font::Body, P.text);
  if (drive) {
    const ImRect slot = Rect(x, by - s(52), text_w, s(40));
    const int action = disc ? kEjectDisc : kDiscGames;
    const float bw = ButtonWidth(ui, action, true);
    Round(dl, slot, s(10), Mix(P.sidebar, P.accent_text, 6), disc ? P.accent_text : P.border);
    Icon(dl, "disc", Rect(slot.Min.x + s(10), slot.Min.y, s(22), s(40)), disc ? P.accent_text : P.muted);
    std::string text = Tr("Bandeja vazia", "Disc tray is empty");
    if (disc) {
      text = DisplayName(*tray);
      if (DiscsOf(a, *tray).count) text = Tr("Disco ", "Disc ") + std::to_string(tray->disc_number) + " · " + text;
    }
    Text(dl, Font::Body, text, ImRect(slot.Min.x + s(40), slot.Min.y, slot.Max.x - bw - s(12), slot.Max.y), disc ? P.text : P.muted);
    Button(ui, action, Kind::Secondary, Rect(slot.Max.x - bw - s(4), slot.Min.y + s(4), bw, s(32)), nullptr, 2);
  }
  const float bw = std::max(s(192), ButtonWidth(ui, kPrimary, true) + s(16));
  Button(ui, kPrimary, Kind::Primary, Rect(x, by, bw, s(48)), nullptr, 2);
  const bool native = a.renderer_settings.renderer == Renderer::Native;
  Icon(dl, "chip", Rect(x + bw + s(22), by, s(22), s(48)), native ? P.warn : P.muted);
  Text(dl, Font::Body, native ? "Native" : "Xenos", ImRect(x + bw + s(52), by, x + text_w, by + s(48)), P.text);
  ui.card = {};
}

void SetupSteps(Ui& ui, const Frame& f, float top) {
  struct Step { const char* glyph; std::string title, text; int action; };
  const Step steps[] = {
    {"dashboard", Tr("1. Console", "1. Console"), Tr("Escolha e prepare sua dashboard original.", "Choose and prepare your original dashboard."), kDashboards},
    {"download", Tr("2. Importação", "2. Import"), Tr("Adicione seus jogos a partir de um arquivo ou pasta.", "Add your games from a file or folder."), kImportPage},
    {"library", Tr("3. Biblioteca", "3. Library"), Tr("Prepare seus jogos e abra-os em My Games no console.", "Prepare your games and open them in My Games on the console."), kLibrary}};
  TextBlock(ui, 0, Tr("Primeiros passos", "Getting started"), Rect(f.cx, top, f.cw, s(40)), Font::Big, P.text, false);
  const float gap = s(14), width = (f.cw - 2 * gap) / 3;
  const float height = std::min(s(226), f.bottom - top - s(54));
  for (int i = 0; i < 3; ++i) {
    const auto card = Rect(f.cx + i * (width + gap), top + s(54), width, height);
    Card(ui, card);
    ui.card = card;
    Heading(ui, card, steps[i].glyph, steps[i].title);
    TextBlock(ui, 0, steps[i].text, Rect(card.Min.x + s(22), card.Min.y + s(56), width - s(44), height - s(124)), Font::Body, P.muted);
    Button(ui, steps[i].action, Kind::Secondary, Rect(card.Min.x + s(22), card.Max.y - s(60), width - s(44), s(40)), nullptr, 2);
    ui.card = {};
  }
}

void GameTile(Ui& ui, size_t index, const ImRect& tile) {
  const auto& a = ui.a;
  const auto& target = a.targets[index];
  const auto name = DisplayName(target);
  ImGui::PushID(int(index));
  ImGui::SetCursorScreenPos(tile.Min);
  if (ImGui::InvisibleButton("game", tile.GetSize(), ImGuiButtonFlags_EnableNav)) {
    // An explicit game choice must remain visible even after an earlier search.
    ui.deferred.push_back([&ui, index] {
      auto& app = ui.a;
      ui.search.clear();
      Command(app, kResetFilters);
      Command(app, kLibrary);
      const auto it = std::find(app.rows.begin(), app.rows.end(), index);
      if (it == app.rows.end()) return;
      SelectRow(app, size_t(it - app.rows.begin()));
      ui.reveal_selection = true;
    });
  }
  const bool focus = ImGui::IsItemFocused() && GImGui->NavCursorVisible;
  const bool hot = ImGui::IsItemHovered() || focus;
  Round(ui.dl, tile, s(14), hot ? P.surface2 : P.surface, hot ? P.accent_text : P.border, focus ? 2.f : 1.f);
  const float cy = tile.GetCenter().y, x = tile.Min.x + s(92), right = tile.Max.x - s(38);
  GameBadge(ui, ui.dl, target, Rect(tile.Min.x + s(16), cy - s(30), s(60), s(60)));
  Text(ui.dl, Font::Bold, name, ImRect(x, cy - s(28), right, cy - s(2)), P.text);
  const Row row = StatusOf(a, index);
  const auto label = RowLabel(row, false);
  Chip(ui, x, cy + s(4), label, RowTone(row));
  const float version_x = x + ChipWidth(label) + s(10);
  const auto discs = DiscsOf(a, target);
  const auto detail = discs.count ? DiscSummary(discs) : target.version;
  if (!detail.empty() && version_x < right)
    Text(ui.dl, Font::Caption, detail, ImRect(version_x, cy + s(4), right, cy + s(30)), discs.missing.empty() ? P.muted : P.warn);
  Icon(ui.dl, "right", Rect(right, cy - s(12), s(24), s(24)), hot ? P.accent_text : P.faint);
  if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal) && TextWidth(Font::Bold, name) > right - x)
    ImGui::SetTooltip("%s", name.c_str());
  ui.Place(kGameList, tile, "game", name);
  ImGui::PopID();
}
}  // namespace

void HomePage(Ui& ui, const Frame& f) {
  const auto& a = ui.a;
  // What is in the tray for the next session; a running one asks for its discs in the banner.
  const bool drive = !a.session && (!a.tray_disc.empty() || HasDiscGames(a));
  const float height = std::clamp(f.H * .33f, s(252), s(294)) + (drive && !f.banner ? s(44) : 0);
  const auto panel = Rect(f.cx, f.yc, f.cw, height);
  ConsolePanel(ui, panel, drive, f.banner);
  const float top = panel.Max.y + s(24);
  const float available = f.bottom - top - s(56);
  if (available < s(84) || a.checked.size() != a.targets.size()) return;
  const int columns = f.cw >= s(1100) ? 3 : 2;
  const float gap = s(12), width = (f.cw - (columns - 1) * gap) / columns;
  const int rows = std::clamp(int((available + gap) / (s(86) + gap)), 1, 4);
  const float tile_h = std::min(s(108), (available - (rows - 1) * gap) / rows);
  size_t count = 0, ready = 0;
  for (size_t i = 0; i < a.targets.size(); ++i) {
    if (!ListedGame(a, i)) continue;
    if (StatusOf(a, i) == Row::Ready) ++ready;
    ++count;
  }
  if (!count) {
    if (!f.banner) SetupSteps(ui, f, top);
    return;
  }
  const auto heading = Tr("Seus jogos", "Your games");
  const float title_w = TextWidth(Font::Big, heading) + s(16);
  TextBlock(ui, 0, heading, Rect(f.cx, top, title_w, s(40)), Font::Big, P.text, false);
  const float bw = ButtonWidth(ui, kLibrary, true);
  const auto summary = Tr("Preparados", "Prepared") + "  " + std::to_string(ready) + " / " + std::to_string(count);
  TextBlock(ui, 0, summary, Rect(f.cx + title_w, top, f.cw - title_w - bw, s(40)), Font::Caption, P.muted, false);
  Button(ui, kLibrary, Kind::Ghost, Rect(f.cx + f.cw - bw, top, bw, s(40)), "library");
  int slot = 0;
  for (size_t i = 0; i < a.targets.size() && slot < rows * columns; ++i) {
    if (!ListedGame(a, i)) continue;
    GameTile(ui, i, Rect(f.cx + (slot % columns) * (width + gap), top + s(56) + (slot / columns) * (tile_h + gap), width, tile_h));
    ++slot;
  }
}
}  // namespace x360n::ui
