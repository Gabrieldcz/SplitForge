#include "ui/ui_widgets.hpp"

#include <imgui_internal.h>

#include <algorithm>
#include <cmath>
#include <cstring>

namespace sf::ui {

namespace {
float g_scale = 1.0f;

ImU32 mix(ImU32 a, ImU32 b, float t) {
    t = std::clamp(t, 0.0f, 1.0f);
    auto ch = [&](int shift) {
        const float x = static_cast<float>((a >> shift) & 0xFF);
        const float y = static_cast<float>((b >> shift) & 0xFF);
        return static_cast<ImU32>(x + (y - x) * t + 0.5f) << shift;
    };
    return ch(0) | ch(8) | ch(16) | ch(24);
}

// Aplica a transparência de BeginDisabled (style.Alpha) a uma cor desenhada à mão
ImU32 al(ImU32 c) {
    const float a = ImGui::GetStyle().Alpha;
    if (a >= 0.999f) return c;
    const ImU32 ca = static_cast<ImU32>(static_cast<float>((c >> 24) & 0xFF) * a);
    return (c & 0x00FFFFFF) | (ca << 24);
}

// Valor animado por item (0..1), guardado no armazenamento da janela atual
float animate(ImGuiID id, float target, float speed = 14.0f) {
    ImGuiStorage* st = ImGui::GetStateStorage();
    float* v = st->GetFloatRef(id, target);
    const float dt = ImGui::GetIO().DeltaTime;
    if (std::fabs(*v - target) > 0.001f) {
        *v += (target - *v) * std::min(1.0f, dt * speed);
        if (std::fabs(*v - target) < 0.01f) *v = target;
    }
    return *v;
}
}  // namespace

void SetScale(float scale) { g_scale = scale > 0.1f ? scale : 1.0f; }
float S(float px) { return px * g_scale; }

bool Toggle(const char* label, bool* v) {
    ImGuiWindow* window = ImGui::GetCurrentWindow();
    if (window->SkipItems) return false;
    const ImGuiStyle& style = ImGui::GetStyle();
    const ImGuiID id = window->GetID(label);
    const ImVec2 labelSize = ImGui::CalcTextSize(label, nullptr, true);

    const float rowH   = ImGui::GetFrameHeight();
    const float trackH = std::round(rowH * 0.62f);
    const float trackW = std::round(trackH * 1.85f);
    const ImVec2 pos   = window->DC.CursorPos;
    const float labelGap = labelSize.x > 0.0f ? S(10.0f) : 0.0f;
    const ImRect bb(pos, ImVec2(pos.x + trackW + labelGap + labelSize.x, pos.y + rowH));
    ImGui::ItemSize(bb, style.FramePadding.y);
    if (!ImGui::ItemAdd(bb, id)) return false;

    bool hovered = false, held = false;
    const bool pressed = ImGui::ButtonBehavior(bb, id, &hovered, &held);
    if (pressed) {
        *v = !*v;
        ImGui::MarkItemEdited(id);
    }

    const float t = animate(id, *v ? 1.0f : 0.0f);
    ImDrawList* dl = window->DrawList;
    const ImVec2 t0(pos.x, pos.y + (rowH - trackH) * 0.5f);
    const ImVec2 t1(t0.x + trackW, t0.y + trackH);
    const ImU32 offFill = hovered ? theme::rgb(theme::kSurface3) : theme::rgb(theme::kSurface2);
    const ImU32 onFill  = hovered ? theme::rgb(theme::kAccentHover) : theme::rgb(theme::kAccent);
    dl->AddRectFilled(t0, t1, al(mix(offFill, onFill, t)), trackH * 0.5f);
    if (t < 0.99f) dl->AddRect(t0, t1, al(mix(theme::rgb(theme::kBorder2), onFill, t)), trackH * 0.5f, 0, 1.0f);

    const float knobR = trackH * 0.5f - S(3.0f) + (held ? S(0.6f) : 0.0f);
    const float kx = t0.x + trackH * 0.5f + (trackW - trackH) * t;
    dl->AddCircleFilled(ImVec2(kx, t0.y + trackH * 0.5f), knobR,
                        al(mix(theme::rgb(theme::kText2), IM_COL32(255, 255, 255, 255), t)), 20);

    if (labelSize.x > 0.0f) {
        ImGui::RenderText(ImVec2(t1.x + labelGap, pos.y + style.FramePadding.y), label);
    }
    return pressed;
}

bool Button(const char* label, ButtonKind kind, ImVec2 size, const char* icon) {
    ImGuiWindow* window = ImGui::GetCurrentWindow();
    if (window->SkipItems) return false;
    const ImGuiStyle& style = ImGui::GetStyle();
    const ImGuiID id = window->GetID(label);

    const ImVec2 textSize = ImGui::CalcTextSize(label, nullptr, true);
    const ImVec2 iconSize = icon ? ImGui::CalcTextSize(icon) : ImVec2(0, 0);
    const float iconGap = (icon && textSize.x > 0.0f) ? S(8.0f) : 0.0f;
    const float contentW = iconSize.x + iconGap + textSize.x;
    ImVec2 sz = ImGui::CalcItemSize(size, contentW + style.FramePadding.x * 2.0f + S(6.0f),
                                    textSize.y + style.FramePadding.y * 2.0f);
    const ImVec2 pos = window->DC.CursorPos;
    const ImRect bb(pos, ImVec2(pos.x + sz.x, pos.y + sz.y));
    ImGui::ItemSize(sz, style.FramePadding.y);
    if (!ImGui::ItemAdd(bb, id)) return false;

    bool hovered = false, held = false;
    const bool pressed = ImGui::ButtonBehavior(bb, id, &hovered, &held);
    const float hv = animate(id, hovered ? 1.0f : 0.0f, 18.0f);

    ImU32 fill = 0, border = 0, text = theme::rgb(theme::kText);
    switch (kind) {
        case ButtonKind::Primary:
            fill   = held ? theme::rgb(theme::kAccentPress) : mix(theme::rgb(theme::kAccent), theme::rgb(theme::kAccentHover), hv);
            text   = IM_COL32(255, 255, 255, 255);
            break;
        case ButtonKind::Danger:
            fill   = mix(theme::rgb(theme::kDanger, 30), theme::rgb(theme::kDanger, 60), held ? 1.0f : hv);
            border = theme::rgb(theme::kDanger, 150);
            text   = theme::rgb(0xFF8A8A);
            break;
        case ButtonKind::Ghost:
            fill   = theme::rgb(theme::kSurface3, static_cast<unsigned>(255 * (held ? 1.0f : hv * 0.85f)));
            text   = mix(theme::rgb(theme::kText2), theme::rgb(theme::kText), hv);
            break;
        default:
            fill   = held ? theme::rgb(theme::kSurface3) : mix(theme::rgb(theme::kSurface2), theme::rgb(theme::kSurface3), hv);
            border = mix(theme::rgb(theme::kBorder2), theme::rgb(0x3C414B), hv);
            break;
    }
    const float rounding = S(8.0f);
    ImDrawList* dl = window->DrawList;
    if ((fill >> 24) != 0) dl->AddRectFilled(bb.Min, bb.Max, al(fill), rounding);
    if (border != 0) dl->AddRect(bb.Min, bb.Max, al(border), rounding, 0, 1.0f);
    if (g_scale > 0.0f && ImGui::GetFocusID() == id && ImGui::GetIO().NavVisible) {
        dl->AddRect(ImVec2(bb.Min.x - 2, bb.Min.y - 2), ImVec2(bb.Max.x + 2, bb.Max.y + 2), theme::rgb(theme::kAccent, 160), rounding + 2.0f, 0, 1.5f);
    }

    float x = bb.Min.x + (sz.x - contentW) * 0.5f;
    const float cy = bb.Min.y + sz.y * 0.5f;
    if (icon) {
        dl->AddText(ImVec2(std::round(x), std::round(cy - iconSize.y * 0.5f)), al(text), icon);
        x += iconSize.x + iconGap;
    }
    if (textSize.x > 0.0f) {
        const char* end = ImGui::FindRenderedTextEnd(label);
        dl->PushClipRect(bb.Min, bb.Max, true);
        dl->AddText(ImVec2(std::round(x), std::round(cy - textSize.y * 0.5f)), al(text), label, end);
        dl->PopClipRect();
    }
    return pressed;
}

bool IconButton(const char* id, const char* icon, ImVec2 size, const char* tooltip, bool active) {
    ImGui::PushID(id);
    const ImVec2 pos = ImGui::GetCursorScreenPos();
    const bool pressed = ImGui::InvisibleButton("##ib", size);
    const bool hovered = ImGui::IsItemHovered();
    const bool held    = ImGui::IsItemActive();
    const float hv = animate(ImGui::GetItemID(), hovered ? 1.0f : 0.0f, 18.0f);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 p1(pos.x + size.x, pos.y + size.y);
    const ImU32 fill = active ? theme::rgb(theme::kSurface3)
                              : theme::rgb(theme::kSurface3, static_cast<unsigned>(255 * (held ? 1.0f : hv * 0.85f)));
    if ((fill >> 24) != 0) dl->AddRectFilled(pos, p1, al(fill), S(8.0f));
    const ImVec2 is = ImGui::CalcTextSize(icon);
    const ImU32 col = (active || hovered) ? theme::rgb(theme::kText) : theme::rgb(theme::kText2);
    dl->AddText(ImVec2(std::round(pos.x + (size.x - is.x) * 0.5f), std::round(pos.y + (size.y - is.y) * 0.5f)), al(col), icon);
    if (tooltip && hovered) HoverHint(tooltip);
    ImGui::PopID();
    return pressed;
}

void BeginCard(const char* id, float width, ImVec2 padding) {
    if (padding.x < 0.0f) padding = ImVec2(S(18.0f), S(16.0f));
    ImGui::PushStyleColor(ImGuiCol_ChildBg, theme::vec(theme::kSurface));
    ImGui::PushStyleColor(ImGuiCol_Border, theme::vec(theme::kBorder));
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, S(12.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, 1.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, padding);
    ImGui::BeginChild(id, ImVec2(width, 0.0f),
                      ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_AlwaysUseWindowPadding,
                      ImGuiWindowFlags_NoScrollbar);
}

void EndCard() {
    ImGui::EndChild();
    ImGui::PopStyleVar(3);
    ImGui::PopStyleColor(2);
}

void SectionTitle(ImFont* font, const char* title, const char* subtitle) {
    if (font) ImGui::PushFont(font);
    ImGui::TextUnformatted(title);
    if (font) ImGui::PopFont();
    if (subtitle && *subtitle) {
        ImGui::PushStyleColor(ImGuiCol_Text, theme::vec(theme::kText2));
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextUnformatted(subtitle);
        ImGui::PopTextWrapPos();
        ImGui::PopStyleColor();
    }
    ImGui::Dummy(ImVec2(0.0f, S(4.0f)));
}

void Overline(ImFont* font, const char* text) {
    if (font) ImGui::PushFont(font);
    ImGui::PushStyleColor(ImGuiCol_Text, theme::vec(theme::kText3));
    ImGui::TextUnformatted(text);
    ImGui::PopStyleColor();
    if (font) ImGui::PopFont();
}

void Chip(const char* text, ImU32 color, ImFont* font) {
    if (font) ImGui::PushFont(font);
    const ImVec2 ts = ImGui::CalcTextSize(text);
    const ImVec2 pad(S(9.0f), S(3.0f));
    const ImVec2 p0 = ImGui::GetCursorScreenPos();
    const ImVec2 p1(p0.x + ts.x + pad.x * 2.0f, p0.y + ts.y + pad.y * 2.0f);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImU32 bg = (color & 0x00FFFFFF) | (static_cast<ImU32>(38) << 24);
    const ImU32 bd = (color & 0x00FFFFFF) | (static_cast<ImU32>(70) << 24);
    dl->AddRectFilled(p0, p1, bg, (p1.y - p0.y) * 0.5f);
    dl->AddRect(p0, p1, bd, (p1.y - p0.y) * 0.5f, 0, 1.0f);
    dl->AddText(ImVec2(p0.x + pad.x, p0.y + pad.y), mix(color, IM_COL32(255, 255, 255, 255), 0.35f), text);
    ImGui::Dummy(ImVec2(p1.x - p0.x, p1.y - p0.y));
    if (font) ImGui::PopFont();
}

void StatusDot(const char* text, ImU32 color) {
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const float h = ImGui::GetFrameHeight();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 c(p.x + S(5.0f), p.y + h * 0.5f);
    dl->AddCircleFilled(c, S(7.0f), (color & 0x00FFFFFF) | (static_cast<ImU32>(40) << 24), 16);
    dl->AddCircleFilled(c, S(3.6f), color, 16);
    ImGui::Dummy(ImVec2(S(14.0f), h));
    ImGui::SameLine(0.0f, S(6.0f));
    ImGui::AlignTextToFramePadding();
    ImGui::PushStyleColor(ImGuiCol_Text, theme::vec(theme::kText2));
    ImGui::TextUnformatted(text);
    ImGui::PopStyleColor();
}

int Segmented(const char* id, const char* const* labels, int count, int selected, float itemWidth, float height) {
    ImGui::PushID(id);
    const ImVec2 p0 = ImGui::GetCursorScreenPos();
    const float inset = S(3.0f);
    const float totalW = itemWidth * count + inset * 2.0f;
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(p0, ImVec2(p0.x + totalW, p0.y + height), theme::rgb(theme::kSurface), S(9.0f));
    dl->AddRect(p0, ImVec2(p0.x + totalW, p0.y + height), theme::rgb(theme::kBorder), S(9.0f), 0, 1.0f);

    // Indicador deslizante até a opção escolhida
    const float target = static_cast<float>(std::max(0, selected));
    const float pos = animate(ImGui::GetID("##seg_anim"), target, 16.0f);
    if (selected >= 0) {
        const ImVec2 s0(p0.x + inset + itemWidth * pos, p0.y + inset);
        dl->AddRectFilled(s0, ImVec2(s0.x + itemWidth, p0.y + height - inset), theme::rgb(theme::kAccent), S(7.0f));
    }

    int clicked = -1;
    for (int i = 0; i < count; ++i) {
        ImGui::SetCursorScreenPos(ImVec2(p0.x + inset + itemWidth * i, p0.y));
        ImGui::PushID(i);
        if (ImGui::InvisibleButton("##seg", ImVec2(itemWidth, height))) clicked = i;
        const bool hov = ImGui::IsItemHovered();
        ImGui::PopID();
        const ImVec2 ts = ImGui::CalcTextSize(labels[i], nullptr, true);
        const bool sel = (i == selected);
        const ImU32 col = sel ? IM_COL32(255, 255, 255, 255) : (hov ? theme::rgb(theme::kText) : theme::rgb(theme::kText2));
        dl->AddText(ImVec2(std::round(p0.x + inset + itemWidth * i + (itemWidth - ts.x) * 0.5f),
                           std::round(p0.y + (height - ts.y) * 0.5f)),
                    col, labels[i], ImGui::FindRenderedTextEnd(labels[i]));
    }
    ImGui::SetCursorScreenPos(p0);
    ImGui::Dummy(ImVec2(totalW, height));
    ImGui::PopID();
    return clicked;
}

void SoftShadow(ImDrawList* dl, ImVec2 p0, ImVec2 p1, float rounding, float spread, ImU32 color) {
    const int layers = 8;
    const float baseA = static_cast<float>((color >> 24) & 0xFF);
    for (int i = layers; i >= 1; --i) {
        const float f = static_cast<float>(i) / layers;
        const float grow = spread * f;
        const ImU32 c = (color & 0x00FFFFFF) | (static_cast<ImU32>(baseA * (1.0f - f) * (1.0f - f) / 2.2f) << 24);
        dl->AddRectFilled(ImVec2(p0.x - grow, p0.y - grow + spread * 0.25f), ImVec2(p1.x + grow, p1.y + grow + spread * 0.25f),
                          c, rounding + grow);
    }
}

bool BeginCombo(const char* label, const char* preview, ImGuiComboFlags flags) {
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 p0 = ImGui::GetCursorScreenPos();
    const float w = ImGui::CalcItemWidth();
    const float h = ImGui::GetFrameHeight();
    const bool open = ImGui::BeginCombo(label, preview, flags | ImGuiComboFlags_NoArrowButton);
    // Desenha na lista da janela de origem (a atual pode ser o popup), por cima do campo já desenhado
    if (!(flags & ImGuiComboFlags_NoPreview)) {
        const ImVec2 cs = ImGui::CalcTextSize(theme::icon::ChevronD);
        dl->AddText(ImVec2(std::round(p0.x + w - cs.x - S(12.0f)), std::round(p0.y + (h - cs.y) * 0.5f)),
                    al(open ? theme::rgb(theme::kAccent) : theme::rgb(theme::kText2)), theme::icon::ChevronD);
    }
    return open;
}

bool Combo(const char* label, int* current, const char* const items[], int count) {
    const char* preview = (*current >= 0 && *current < count) ? items[*current] : "";
    bool changed = false;
    if (BeginCombo(label, preview)) {
        for (int i = 0; i < count; ++i) {
            ImGui::PushID(i);
            const bool sel = (i == *current);
            if (ImGui::Selectable(items[i], sel)) {
                if (*current != i) changed = true;
                *current = i;
            }
            if (sel) ImGui::SetItemDefaultFocus();
            ImGui::PopID();
        }
        ImGui::EndCombo();
    }
    if (changed) ImGui::MarkItemEdited(ImGui::GetItemID());
    return changed;
}

void HoverHint(const char* text) {
    if (ImGui::BeginTooltip()) {
        ImGui::PushTextWrapPos(S(420.0f));
        ImGui::TextUnformatted(text);
        ImGui::PopTextWrapPos();
        ImGui::EndTooltip();
    }
}

}  // namespace sf::ui
