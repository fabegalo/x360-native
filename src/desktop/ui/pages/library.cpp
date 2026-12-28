#include <algorithm>
#include <cstdio>
#include "../frontend.h"
#include "app_text.h"

namespace x360n::ui {
using namespace desktop;
void GameBadge(Ui& ui, ImDrawList* dl, const Target& target, const ImRect& box) {
  const float radius = box.GetWidth() * 0.22f;
  if (auto* image = Thumbnail(ui, target)) {
    dl->AddImageRounded(image->GetTexRef(), box.Min, box.Max, ImVec2(0, 0), ImVec2(1, 1), IM_COL32_WHITE, radius);
    return;
  }
  // Give games without embedded artwork a stable color across pages and filters.
  constexpr Color colors[] = {Rgb(98, 165, 255), Rgb(106, 218, 191), Rgb(185, 147, 255),
                              Rgb(255, 164, 112), Rgb(239, 135, 182), Rgb(165, 213, 98)};
  unsigned key = 0;
  for (unsigned char ch : target.id) key = key * 31 + ch;
  const auto ink = colors[key % IM_ARRAYSIZE(colors)];
  const int start = dl->VtxBuffer.Size;
  Round(dl, box, radius, P.surface);
  ImGui::ShadeVertsLinearColorGradientKeepAlpha(dl, start, dl->VtxBuffer.Size, box.Min, box.Max,
                                               Mix(P.surface, ink, 50), Mix(P.sidebar, ink, 15));
  Icon(dl, "disc", box, Mix(ink, P.text, 30), box.GetWidth() * 0.54f / T().scale);
}
namespace {
float s(float v) { return T().S(v); }
void DrawRow(Ui& ui, size_t row, size_t index, const ImRect& item) {
  auto& a = ui.a;
  const auto& t = a.targets[index];
  const bool dashboard = t.kind == "dashboard", sel = index == a.selected;
  const ImGuiID gid = ImGui::GetID(int(index) + 100000);
  ImGui::SetCursorScreenPos(item.Min);
  ImGui::ItemSize(item);
  ImGui::PushItemFlag(ImGuiItemFlags_Disabled, !Enabled(a, kGameList));
  const bool visible = ImGui::ItemAdd(item, gid);
  ImGui::PopItemFlag();
  if (!visible) return;
  bool hot = false, held = false;
  if (ImGui::ButtonBehavior(item, gid, &hot, &held, ImGuiButtonFlags_PressedOnClick | ImGuiButtonFlags_PressedOnDoubleClick)) {
    if (ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left) || ImGui::IsKeyPressed(ImGuiKey_Enter) || ImGui::IsKeyPressed(ImGuiKey_KeypadEnter) ||
        ImGui::IsKeyPressed(ImGuiKey_GamepadFaceDown)) {
      ui.deferred.push_back([&a, row] { SelectRow(a, row); if (Enabled(a, kPrimary)) Command(a, kPrimary); });
    } else ui.deferred.push_back([&a, row] { SelectRow(a, row); });
  }
  // Keyboard and gamepad selection follows the focused row.
  if (GImGui->NavJustMovedToId == gid && !sel) ui.deferred.push_back([&a, row] { SelectRow(a, row); });
  const bool focus = ImGui::GetFocusID() == gid && GImGui->NavCursorVisible;
  const Row state = StatusOf(a, index); const Tone tone = RowTone(state);
  const ImRect card(item.Min.x, item.Min.y + s(4), item.Max.x, item.Max.y - s(4));
  auto* dl = ImGui::GetWindowDrawList();
  Round(dl, card, s(12), sel ? Mix(P.surface, P.accent, 18) : hot ? Mix(P.surface2, Rgb(255, 255, 255), 4) : P.surface2, sel ? P.accent_text : P.border, sel && focus ? 2.0f : 1.0f);
  const ImRect badge = Rect(card.Min.x + s(14), card.Min.y + s(10), s(44), s(44));
  if (!dashboard) GameBadge(ui, dl, t, badge);
  else {
    const auto color = ToneColor(tone == Tone::Neutral ? Tone::Info : tone);
    Round(dl, badge, s(10), Mix(P.surface2, color, 18));
    Icon(dl, dashboard ? "dashboard" : "gamepad", badge, color);
  }
  const auto status = RowLabel(state, dashboard);
  const float bw = ChipWidth(status);
  const float chip_x = card.Max.x - s(16) - bw, chip_y = card.GetCenter().y - s(13);
  auto* page = ui.dl; ui.dl = dl;
  Chip(ui, chip_x, chip_y, status, tone);
  float text_right = chip_x - s(12);
  if (const auto discs = DiscsOf(a, t); discs.count) {
    const auto summary = DiscSummary(discs);
    text_right -= ChipWidth(summary);
    Chip(ui, text_right, chip_y, summary, discs.missing.empty() ? Tone::Info : Tone::Warn);
    text_right -= s(12);
  }
  ui.dl = page;
  const float tx = badge.Max.x + s(16);
  Text(dl, Font::Bold, DisplayName(t), ImRect(tx, card.Min.y + s(10), text_right, card.Min.y + s(32)), P.text);
  const std::string line = dashboard ? Tr("Dashboard Xbox 360", "Xbox 360 dashboard") :
    (DiscInTray(a, t) ? Tr("Na bandeja  ·  ", "In the tray  ·  ") : std::string()) +
    (t.update_version.empty() ? Tr("Versão: ", "Version: ") + (t.version.empty() ? std::string("—") : t.version)
                              : "Title Update " + t.update_version);
  Text(dl, Font::Caption, line, ImRect(tx, card.Min.y + s(34), text_right, card.Min.y + s(56)), DiscInTray(a, t) ? P.accent_text : P.muted);
}
}  // namespace
namespace {
// One mark per disc of the selected game; a missing one is a warning, not a disc.
void DiscStrip(Ui& ui, const Target& t, const GameDiscs& discs, const ImRect& r) {
  const auto& a = ui.a;
  struct Mark { std::string name, state; Tone tone; };
  std::vector<Mark> marks;
  for (unsigned number = 1; number <= discs.count; ++number) {
    const bool missing = std::find(discs.missing.begin(), discs.missing.end(), number) != discs.missing.end();
    const bool tray = !missing && DiscInTray(a, t) && number == t.disc_number;
    marks.push_back({Tr("Disco ", "Disc ") + std::to_string(number),
      missing ? Tr("falta importar", "not imported") : tray ? Tr("na bandeja", "in the tray") : Tr("importado", "imported"),
      missing ? Tone::Warn : tray ? Tone::Info : Tone::Ok});
  }
  const auto full = [](const Mark& mark) { return mark.name + ": " + mark.state; };
  float width = -s(8);
  for (const auto& mark : marks) width += ChipWidth(full(mark)) + s(8);
  float x = r.Min.x;
  for (const auto& mark : marks) {
    const auto text = width <= r.GetWidth() ? full(mark) : mark.name;
    const float w = ChipWidth(text);
    if (x + w > r.Max.x + 0.5f) break;
    Chip(ui, x, r.Min.y, text, mark.tone);
    ui.Place(0, Rect(x, r.Min.y, w, s(26)), "disc", text);
    x += w + s(8);
  }
}
}  // namespace
void ListPage(Ui& ui, const Frame& f, bool dashboard) {
  auto& a = ui.a;
  const float cx = f.cx, cw = f.cw;
  float top = f.yc;
  if (!dashboard) {
    constexpr int filters = 5;
    float filters_w = 0;
    for (int i = 0; i < filters; ++i) filters_w += TextWidth(Font::Body, Label(a, kFilter0 + i)) + s(32) + s(8);
    const float sw = std::clamp(cw - filters_w - s(8), s(160), s(300));
    const ImRect search = Rect(cx, top, sw, s(40));
    Round(ui.dl, search, s(10), P.surface2, P.border);
    Icon(ui.dl, "search", ImRect(search.Min.x + s(12), search.Min.y, search.Min.x + s(34), search.Max.y), P.muted);
    const float eh = FontSize(Font::Body) + s(4);
    ImGui::SetCursorScreenPos(ImVec2(cx + s(38), top + (s(40) - eh) / 2));
    ImGui::PushStyleColor(ImGuiCol_FrameBg, ImVec4(0, 0, 0, 0));
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(0, s(2)));
    ImGui::SetNextItemWidth(sw - s(38) - s(12));
    if (ui.focus_search) { ImGui::SetKeyboardFocusHere(); ui.focus_search = false; }
    Push(Font::Body);
    ImGui::BeginDisabled(!Enabled(a, kSearch));
    char buffer[256]{};
    std::snprintf(buffer, sizeof(buffer), "%s", ui.search.c_str());
    if (ImGui::InputTextWithHint("##search", Tr("Buscar jogos    Ctrl+F", "Search games    Ctrl+F").c_str(), buffer, sizeof(buffer))) {
      ui.search = buffer;
      ui.deferred.push_back([&ui] { SetQuery(ui.a, ui.search); });
    }
    if (ImGui::IsItemActive()) Round(ui.dl, search, s(10), 0, P.accent_text, 2.0f);
    ImGui::EndDisabled();
    Pop();
    ImGui::PopStyleVar(); ImGui::PopStyleColor();
    ui.Place(kSearch, Rect(cx + s(38), top + (s(40) - eh) / 2, sw - s(38) - s(12), eh), "edit");
    float fx = cx + sw + s(16);
    for (int i = 0; i < filters; ++i) {
      const float w = TextWidth(Font::Body, Label(a, kFilter0 + i)) + s(32);
      Button(ui, kFilter0 + i, Kind::Chip, Rect(fx, top, w, s(40)));
      fx += w + s(8);
    }
    top += s(52);
  }
  if (a.rows.empty()) {
    const ImRect empty = Rect(cx, top, cw, std::max(s(160), f.bottom - top));
    Card(ui, empty); ui.card = empty;
    const bool filtered = !dashboard && (a.filter != 0 || !a.query.empty());
    const float mid = empty.GetCenter().x;
    const ImRect disc(mid - s(32), empty.Min.y + s(28), mid + s(32), empty.Min.y + s(92));
    Circle(ui.dl, disc, Mix(P.surface, P.accent_text, 14));
    Icon(ui.dl, filtered ? "search" : !dashboard ? "gamepad" : "dashboard", disc, P.accent_text, 26);
    Text(ui.dl, Font::Big, filtered ? Tr("Nada encontrado", "Nothing found") : !dashboard ? Tr("Sua biblioteca começa aqui", "Your library starts here") : Tr("Nenhuma dashboard disponível", "No dashboard available"),
         ImRect(empty.Min.x + s(24), empty.Min.y + s(92), empty.Max.x - s(24), empty.Min.y + s(124)), P.text, Center);
    const auto text = filtered ? Tr("Nenhum jogo corresponde à busca ou ao filtro atual.", "No game matches the current search or filter.") : a.status;
    TextBlock(ui, 0, text, Rect(cx + s(40), empty.Min.y + s(126), cw - s(80), s(56)), Font::Body, P.text, true, Center);
    Button(ui, filtered ? kResetFilters : kPrimary, filtered ? Kind::Secondary : Kind::Primary,
           Rect(cx + (cw - s(248)) / 2, empty.Min.y + s(196), s(248), s(46)), filtered ? "refresh" : nullptr, 2);
    ui.card = {};
    return;
  }
  const bool removable = !dashboard && Removable(a);
  // A ready game's primary action starts the console, whose My Games opens it.
  std::vector<int> actions{kPrimary, kViewIssue};
  if (!a.current.inputs_ok && !a.current.verification_pending) actions.push_back(kAddContent);
  // The console drive: a disc game goes in the tray; the dashboard sees it.
  if (!dashboard && a.selected < a.targets.size() && InsertableDisc(a.targets[a.selected]))
    actions.push_back(DiscInTray(a, a.targets[a.selected]) ? kEjectDisc : kInsertDisc);
  const auto discs = !dashboard && a.selected < a.targets.size() ? DiscsOf(a, a.targets[a.selected]) : GameDiscs{};
  if (!discs.missing.empty()) actions.insert(actions.begin() + 1, kImportDisc);
  const bool extras = !dashboard && a.selected < a.targets.size() &&
      InGameLibrary(a.targets[a.selected]) && !a.targets[a.selected].title_id.empty();
  const bool opened = extras && a.extras_game == a.targets[a.selected].id;
  if (extras) actions.push_back(kGameExtras);
  if (removable) actions.push_back(kRemove);
  if (opened) {
    actions = {kDlcFile, kDlcFolder, kLicenseMask, kExtrasBack};
    if (a.targets[a.selected].generic_aot && a.targets[a.selected].disc_count <= 1)
      actions.insert(actions.begin() + 2, kTitleUpdate);
  }
  const bool compact = actions.size() > 5;
  const float step = s(compact ? 38 : 44);
  const float dh = std::max(s(dashboard ? 204 : 178), s(compact ? 32 : 44) + actions.size() * step);
  const float row_h = s(76), content_h = float(a.rows.size()) * row_h;
  const float list_h = std::min(content_h + s(8), std::max(row_h, f.bottom - dh - s(12) - top));
  const ImRect list = Rect(cx, top, cw, list_h);
  const ImRect detail = Rect(cx, list.Max.y + s(12), cw, dh);
  // Rows scroll inside the list; wheel, arrows and the gamepad move through them.
  // ImGui normally derives the scroll limit from the preceding frame, which
  // may have had an empty list or a different filter.
  ImGui::SetNextWindowContentSize(ImVec2(0, content_h));
  if (ui.reveal_selection && !dashboard) {
    const auto selected = std::find(a.rows.begin(), a.rows.end(), a.selected);
    if (selected != a.rows.end())
      ImGui::SetNextWindowScroll(ImVec2(0, std::max(0.f, float(selected - a.rows.begin() + 1) * row_h - list_h)));
    ui.reveal_selection = false;
  }
  ImGui::SetCursorScreenPos(list.Min);
  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
  ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0, 0));
  ImGui::BeginChild("rows", list.GetSize(), ImGuiChildFlags_NavFlattened, ImGuiWindowFlags_NoBackground);
  const ImVec2 origin = ImGui::GetCursorScreenPos();
  const float row_w = ImGui::GetContentRegionAvail().x;
  for (size_t r = 0; r < a.rows.size(); ++r) {
    ImGui::PushID(int(r));
    DrawRow(ui, r, a.rows[r], Rect(origin.x, origin.y + r * row_h, row_w, row_h));
    ImGui::PopID();
  }
  ImGui::EndChild();
  ImGui::PopStyleVar(2);
  ui.Place(kGameList, list, "list");
  Card(ui, detail); ui.card = detail;
  float aw = s(220);
  for (const int id : actions) aw = std::max(aw, ButtonWidth(ui, id, true));
  aw = std::min(cw / 2, aw);
  const float message_w = cw - s(48) - aw - s(24);
  Text(ui.dl, Font::Bold, a.selection_title, Rect(cx + s(24), detail.Min.y + s(16), message_w, s(26)), P.text);
  Chip(ui, detail.Min.x + s(24), detail.Min.y + s(46), a.chip_text, a.chip_tone);
  if (discs.count) DiscStrip(ui, a.targets[a.selected], discs, Rect(cx + s(24), detail.Min.y + s(80), message_w, s(26)));
  const float strip = discs.count ? s(32) : 0;
  const ImRect message = Rect(cx + s(24), detail.Min.y + s(84) + strip, message_w, dashboard ? s(64) : dh - s(104) - strip);
  ImGui::SetCursorScreenPos(message.Min);
  ImGui::BeginChild("selection-status", message.GetSize(), ImGuiChildFlags_None, ImGuiWindowFlags_NoBackground);
  Push(Font::Body);
  ImGui::PushTextWrapPos(0);
  auto description = a.status;
  if (opened) {
    const auto index = ConsoleDashboard(a, a.targets.size());
    description = index < a.targets.size() ?
        Tr("Destino das DLCs — ", "DLC destination — ") + DisplayName(a.targets[index]) :
        Tr("Escolha uma dashboard antes de instalar DLCs.", "Choose a dashboard before installing DLCs.");
    if (Enabled(a, kTitleUpdate))
      description += Tr("\nApós instalar um Title Update, prepare o jogo novamente.",
                        "\nPrepare the game again after installing a Title Update.");
    description += Tr("\nUse pacotes originais. A máscara de licença vale só para este jogo e não altera o pacote.",
                      "\nUse original packages. The license mask applies to this game only and does not change its package.");
  }
  ImGui::TextUnformatted(description.c_str());
  ImGui::PopTextWrapPos(); Pop();
  ImGui::EndChild();
  ui.Place(0, message, "scroll-text", description);
  for (size_t i = 0; i < actions.size(); ++i) {
    const int id = actions[i];
    Button(ui, id, i == 0 ? Kind::Primary : Kind::Secondary,
      Rect(cx + cw - s(24) - aw, detail.Min.y + s(compact ? 16 : 20) + i * step, aw, step - s(6)),
      id == kDashboards ? "dashboard" : id == kViewIssue ? "info" : id == kRemove ? "remove" : id == kAddContent || id == kImportDisc ? "add" :
      id == kGameExtras || id == kDlcFile || id == kTitleUpdate ? "add" : id == kDlcFolder ? "folder" : id == kLicenseMask ? "settings" :
      id == kInsertDisc || id == kEjectDisc ? "disc" : nullptr, 2);
  }
  if (dashboard) DashboardNeeds(ui, detail);
  ui.card = {};
}
}  // namespace x360n::ui
