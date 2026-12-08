// Aba Sessão: painel de jogadores, prévia dos monitores, layouts e telemetria.
#include "ui/app_ui_internal.hpp"

namespace sf {

using namespace ui_detail;

void SplitForgeApp::draw_player_panel(int index) {
    auto& slot = playerSlots_[index];
    const float panelW = ImGui::GetContentRegionAvail().x;
    // Aviso quando o jogador está sem controle definido (o vínculo exato vem só do "Detectar")
    std::string padWarning;
    if (slot.xinputSlot >= 0 && slot.xinputSlot < 4) {
        if (!xinputSlots_[slot.xinputSlot].connected) {
            padWarning = "Controle " + std::to_string(slot.xinputSlot + 1) + " desconectado. Ligue o controle ou clique em Detectar.";
        } else if (slot.hidDevicePath.empty()) {
            padWarning = "Controle ainda não identificado. Clique em Detectar e aperte um botão no controle deste jogador.";
        }
    } else if (slot.xinputSlot == kInputSlotHidOnly) {
        if (slot.hidDevicePath.empty()) {
            padWarning = "Sem controle atribuído. Clique em Detectar e aperte um botão no controle deste jogador.";
        } else {
            const bool present = std::any_of(hidGamepads_.begin(), hidGamepads_.end(),
                                             [&](const HidGamepadInfo& gp) { return gp.devicePath == slot.hidDevicePath; });
            if (!present) padWarning = "O controle deste jogador está desconectado. Ligue-o de novo ou clique em Detectar.";
        }
    }
    const float panelH = ((layoutPreset_ == LayoutPreset::Custom) ? s(156.0f) : s(120.0f)) +
                         (padWarning.empty() ? 0.0f : ImGui::GetTextLineHeightWithSpacing());

    ImGui::PushID(index);
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.102f, 0.116f, 0.141f, 1.0f));  // #1A1E24
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, s(7.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(s(16.0f), s(11.0f)));

    char cid[32]{};
    std::snprintf(cid, sizeof(cid), "PlayerPanel_%d", index);
    ImGui::BeginChild(cid, ImVec2(panelW, panelH), true, ImGuiWindowFlags_NoScrollbar);

    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 wp = ImGui::GetWindowPos();
    dl->AddRectFilled(wp, ImVec2(wp.x + s(4.0f), wp.y + panelH), kPlayerBorderU32[index % kPlayerPaletteSize], s(4.0f));

    // Linha 1: selo do jogador + apelido + ponto de status ao vivo + botão Detectar
    ImGui::AlignTextToFramePadding();
    if (fonts_.bold) ImGui::PushFont(fonts_.bold);
    ImGui::TextColored(kPlayerAccentVec[index % kPlayerPaletteSize], "Jogador %d", index + 1);
    if (fonts_.bold) ImGui::PopFont();

    ImGui::SameLine(0.0f, s(12.0f));
    char nickBuf[48]{};
    copy_to_buf(nickBuf, sizeof(nickBuf), slot.nickname);
    ImGui::SetNextItemWidth(s(145.0f));
    if (ImGui::InputText("##nick", nickBuf, sizeof(nickBuf))) {
        slot.nickname = nickBuf;
    }

    if (slot.xinputSlot >= 0 && slot.xinputSlot < 4) {
        const auto& xst = xinputSlots_[slot.xinputSlot];
        ImGui::SameLine(0.0f, s(10.0f));
        const ImVec2 dp = ImGui::GetCursorScreenPos();
        const float frameH = ImGui::GetFrameHeight();
        const ImU32 dotCol = xst.connected
                                 ? (xst.anyActiveNow ? IM_COL32(245, 175, 45, 255) : IM_COL32(55, 195, 110, 255))
                                 : IM_COL32(85, 92, 105, 255);
        dl->AddCircleFilled(ImVec2(dp.x + s(5.0f), dp.y + frameH * 0.5f), s(4.5f), dotCol);
        ImGui::Dummy(ImVec2(s(12.0f), frameH));
        ImGui::SameLine(0.0f, s(4.0f));
        if (fonts_.small) ImGui::PushFont(fonts_.small);
        ImGui::AlignTextToFramePadding();
        ImGui::TextDisabled(xst.connected ? (xst.anyActiveNow ? "Ativo" : "OK") : "Desligado");
        if (fonts_.small) ImGui::PopFont();
    } else if (slot.xinputSlot == kInputSlotHidOnly) {
        const bool hasHid = !slot.hidDevicePath.empty();
        bool hidActive = false;
        if (hasHid) {
            for (const auto& gp : hidGamepads_) {
                if (gp.devicePath == slot.hidDevicePath) { hidActive = gp.activeNow; break; }
            }
        }
        ImGui::SameLine(0.0f, s(10.0f));
        const ImVec2 dp = ImGui::GetCursorScreenPos();
        const float frameH = ImGui::GetFrameHeight();
        const ImU32 dotCol = hasHid
                                 ? (hidActive ? IM_COL32(245, 175, 45, 255) : IM_COL32(74, 185, 235, 255))
                                 : IM_COL32(115, 105, 85, 255);
        dl->AddCircleFilled(ImVec2(dp.x + s(5.0f), dp.y + frameH * 0.5f), s(4.5f), dotCol);
        ImGui::Dummy(ImVec2(s(12.0f), frameH));
        ImGui::SameLine(0.0f, s(4.0f));
        if (fonts_.small) ImGui::PushFont(fonts_.small);
        ImGui::AlignTextToFramePadding();
        ImGui::TextDisabled(hasHid ? (hidActive ? "HID Ativo" : "HID OK") : "HID/DInput");
        if (fonts_.small) ImGui::PopFont();
    }

    const float detBtnW = s(112.0f);
    ImGui::SameLine(panelW - detBtnW - s(16.0f));
    if (bindingPlayerIdx_ == index) {
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.894f, 0.482f, 0.180f, 1.0f));
        if (ImGui::Button("Aperte um botão…", ImVec2(detBtnW, s(30.0f)))) bindingPlayerIdx_ = -1;
        ImGui::PopStyleColor();
    } else {
        if (ImGui::Button("Detectar", ImVec2(detBtnW, s(30.0f)))) {
            lastActiveHidPath_.clear();
            lastActiveHidTick_ = 0;
            bindingPlayerIdx_ = index;
        }
    }

    ImGui::Spacing();

    // Linha 2: controle + (seletor de monitor quando há 2+ telas conectadas) + seletor de áudio
    const bool showMonCol = (monitors_.size() >= 2);
    const float availW = ImGui::GetContentRegionAvail().x;
    const float gapRow = s(8.0f);
    const float padW   = showMonCol ? (availW - gapRow * 2.0f) * 0.44f : (availW - gapRow) * 0.50f;
    const float monW   = showMonCol ? (availW - gapRow * 2.0f) * 0.24f : 0.0f;

    std::string padPreview;
    if (slot.xinputSlot == kInputSlotKbm) {
        padPreview = "Teclado e Mouse";
    } else if (slot.xinputSlot == kInputSlotHidOnly) {
        padPreview = slot.hidProductName.empty()
                         ? "Controle extra HID/DirectInput"
                         : ("HID — " + slot.hidProductName);
    } else {
        padPreview = "Controle " + std::to_string(slot.xinputSlot + 1) +
                     (slot.hidProductName.empty() ? "" : (" — " + slot.hidProductName));
    }

    ImGui::SetNextItemWidth(padW);
    if (ImGui::BeginCombo("##pad_combo", padPreview.c_str())) {
        if (ImGui::Selectable("Teclado e Mouse (sem controle)", slot.xinputSlot == kInputSlotKbm)) {
            slot.xinputSlot = kInputSlotKbm;
            slot.hidDevicePath.clear();
            slot.hidProductName.clear();
            slot.hidVid = slot.hidPid = 0;
        }
        for (int xi = 0; xi < 4; ++xi) {
            // Só o número do XInput: qual aparelho físico é esse só se sabe pelo "Detectar"
            std::string name = "Controle " + std::to_string(xi + 1) +
                               (xinputSlots_[xi].connected ? "" : " (desconectado)");
            if (ImGui::Selectable(name.c_str(), slot.xinputSlot == xi)) {
                if (slot.xinputSlot != xi) {
                    slot.hidDevicePath.clear();
                    slot.hidVid = slot.hidPid = 0;
                    slot.hidProductName.clear();
                }
                slot.xinputSlot = xi;
            }
        }
        ImGui::TextDisabled("Para ligar ao aparelho exato, use \"Detectar\" e aperte um botão.");
        ImGui::Separator();
        ImGui::TextDisabled("Controle extra HID / DirectInput (5º ao 12º jogador):");
        if (ImGui::Selectable("HID/DirectInput automático (sem XInput)",
                              slot.xinputSlot == kInputSlotHidOnly && slot.hidDevicePath.empty())) {
            slot.xinputSlot = kInputSlotHidOnly;
            slot.hidDevicePath.clear();
            slot.hidProductName.clear();
            slot.hidVid = slot.hidPid = 0;
        }
        for (size_t gi = 0; gi < hidGamepads_.size(); ++gi) {
            const auto& gp = hidGamepads_[gi];
            std::string lbl = "HID #" + std::to_string(gi + 1) + " — " + gp.productName + "##hid_" + std::to_string(gi);
            const bool isSel = (slot.xinputSlot == kInputSlotHidOnly && gp.devicePath == slot.hidDevicePath);
            if (ImGui::Selectable(lbl.c_str(), isSel)) {
                slot.xinputSlot     = kInputSlotHidOnly;
                slot.hidDevicePath  = gp.devicePath;
                slot.hidVid         = gp.vid;
                slot.hidPid         = gp.pid;
                slot.hidProductName = gp.productName;
            }
        }
        ImGui::EndCombo();
    }

    if (showMonCol) {
        ImGui::SameLine(0.0f, gapRow);
        char monPreview[32]{};
        std::snprintf(monPreview, sizeof(monPreview), "Monitor %d", slot.monitorIndex + 1);
        ImGui::SetNextItemWidth(monW);
        if (ImGui::BeginCombo("##mon_player", monPreview)) {
            for (size_t mi = 0; mi < monitors_.size(); ++mi) {
                const int cntHere = count_players_on_monitor(static_cast<int>(mi));
                const bool isCur  = (slot.monitorIndex == static_cast<int>(mi));
                const bool full   = (!isCur && cntHere >= kMaxPlayersPerMonitor);
                char mOpt[96]{};
                std::snprintf(mOpt, sizeof(mOpt), "Monitor %zu (%d/%dP)%s",
                              mi + 1, cntHere, kMaxPlayersPerMonitor, full ? " [cheio]" : "");
                ImGui::BeginDisabled(full);
                if (ImGui::Selectable(mOpt, isCur)) {
                    slot.monitorIndex = static_cast<int>(mi);
                    if (layoutPreset_ == LayoutPreset::Custom) layoutPreset_ = LayoutPreset::MultiMonitor;
                    recompute_slot_rects();
                    begin_async_preflight();
                }
                ImGui::EndDisabled();
            }
            ImGui::EndCombo();
        }
    }

    ImGui::SameLine(0.0f, gapRow);
    std::string curAudioName = "Áudio: padrão";
    for (const auto& ad : audioDevices_) {
        if (ad.endpointId == slot.audioDeviceId) {
            curAudioName = ad.endpointId.empty() ? "Áudio: padrão" : ad.friendlyName;
            break;
        }
    }
    ImGui::SetNextItemWidth(-1.0f);
    if (ImGui::BeginCombo("##audio_combo", curAudioName.c_str())) {
        for (const auto& ad : audioDevices_) {
            if (ImGui::Selectable(ad.friendlyName.c_str(), ad.endpointId == slot.audioDeviceId)) {
                slot.audioDeviceId = ad.endpointId;
            }
        }
        ImGui::EndCombo();
    }

    if (!padWarning.empty()) {
        ImGui::TextColored(ImVec4(0.95f, 0.72f, 0.25f, 1.0f), "%s", padWarning.c_str());
    }

    if (layoutPreset_ == LayoutPreset::Custom) {
        ImGui::Spacing();
        ImGui::AlignTextToFramePadding();
        ImGui::TextDisabled("Posição:");
        ImGui::SameLine(); ImGui::SetNextItemWidth(s(66.0f)); ImGui::InputInt("X##x", &slot.targetRect.x, 0, 0);
        ImGui::SameLine(); ImGui::SetNextItemWidth(s(66.0f)); ImGui::InputInt("Y##y", &slot.targetRect.y, 0, 0);
        ImGui::SameLine(); ImGui::SetNextItemWidth(s(72.0f)); ImGui::InputInt("L##w", &slot.targetRect.width, 0, 0);
        ImGui::SameLine(); ImGui::SetNextItemWidth(s(72.0f)); ImGui::InputInt("A##h", &slot.targetRect.height, 0, 0);
    }

    // Resumo discreto de monitor + resolução em uma linha
    if (fonts_.small) ImGui::PushFont(fonts_.small);
    char foot[160]{};
    std::snprintf(foot, sizeof(foot), "Monitor %d  •  Tela %dx%d (%s)%s",
                  slot.monitorIndex + 1,
                  slot.targetRect.width, slot.targetRect.height,
                  compute_aspect_ratio_string(slot.targetRect.width, slot.targetRect.height).c_str(),
                  settings_.steamAccountOffset > 0 ? "  •  Modo convidado" : "");
    ImGui::TextDisabled("%s", foot);
    if (fonts_.small) ImGui::PopFont();

    ImGui::EndChild();
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor();
    ImGui::PopID();
}

void SplitForgeApp::draw_monitor_preview() {
    const float canvasW = ImGui::GetContentRegionAvail().x;
    const float canvasH = s(206.0f);
    const ImVec2 p0 = ImGui::GetCursorScreenPos();
    const ImVec2 p1(p0.x + canvasW, p0.y + canvasH);
    ImDrawList* dl = ImGui::GetWindowDrawList();

    dl->AddRectFilled(p0, p1, IM_COL32(19, 22, 28, 255), s(7.0f));
    dl->AddRect(p0, p1, IM_COL32(42, 48, 60, 255), s(7.0f));

    if (monitors_.empty()) {
        ImGui::Dummy(ImVec2(canvasW, canvasH));
        return;
    }

    int minX = monitors_[0].fullRect.x, minY = monitors_[0].fullRect.y;
    int maxX = minX + monitors_[0].fullRect.width, maxY = minY + monitors_[0].fullRect.height;
    for (const auto& m : monitors_) {
        minX = std::min(minX, m.fullRect.x);
        minY = std::min(minY, m.fullRect.y);
        maxX = std::max(maxX, m.fullRect.x + m.fullRect.width);
        maxY = std::max(maxY, m.fullRect.y + m.fullRect.height);
    }

    const float pad    = s(18.0f);
    const float totalW = static_cast<float>(std::max(1, maxX - minX));
    const float totalH = static_cast<float>(std::max(1, maxY - minY));
    const float scale  = std::min((canvasW - pad * 2.0f) / totalW, (canvasH - pad * 2.0f - s(20.0f)) / totalH);
    const float offX   = p0.x + (canvasW - totalW * scale) * 0.5f;
    const float offY   = p0.y + (canvasH - totalH * scale) * 0.5f - s(8.0f);

    auto map_pt = [&](int x, int y) {
        return ImVec2(offX + (x - minX) * scale, offY + (y - minY) * scale);
    };

    for (size_t mi = 0; mi < monitors_.size(); ++mi) {
        const auto& m = monitors_[mi];
        const int cntHere = count_players_on_monitor(static_cast<int>(mi));
        const ImVec2 a = map_pt(m.fullRect.x, m.fullRect.y);
        const ImVec2 b = map_pt(m.fullRect.x + m.fullRect.width, m.fullRect.y + m.fullRect.height);
        dl->AddRectFilled(ImVec2(a.x - 3.0f, a.y - 3.0f), ImVec2(b.x + 3.0f, b.y + 3.0f), IM_COL32(34, 39, 49, 255), 4.0f);
        dl->AddRectFilled(a, b, IM_COL32(14, 16, 21, 255), 2.0f);
        dl->AddRect(a, b, cntHere > 0 ? IM_COL32(118, 132, 155, 255) : IM_COL32(65, 72, 86, 255), 2.0f);

        char mLbl[112]{};
        std::snprintf(mLbl, sizeof(mLbl), "Mon %d • %dx%d • %dP", m.index + 1, m.fullRect.width, m.fullRect.height, cntHere);
        if (fonts_.small) ImGui::PushFont(fonts_.small);
        dl->AddText(ImVec2(a.x, b.y + s(5.0f)), cntHere > 0 ? IM_COL32(190, 200, 216, 255) : IM_COL32(110, 120, 136, 255), mLbl);
        if (fonts_.small) ImGui::PopFont();
    }

    for (int i = 0; i < playerCount_ && i < static_cast<int>(playerSlots_.size()); ++i) {
        const auto& slot = playerSlots_[i];
        const auto& r = slot.targetRect;
        if (!r.valid()) continue;

        if (slot.fullSlotRect.valid() &&
            (slot.fullSlotRect.width != r.width || slot.fullSlotRect.height != r.height)) {
            const ImVec2 fa = map_pt(slot.fullSlotRect.x, slot.fullSlotRect.y);
            const ImVec2 fb = map_pt(slot.fullSlotRect.x + slot.fullSlotRect.width,
                                     slot.fullSlotRect.y + slot.fullSlotRect.height);
            dl->AddRectFilled(fa, fb, IM_COL32(6, 7, 10, 230), 1.0f);
            dl->AddRect(fa, fb, IM_COL32(55, 62, 76, 150), 1.0f, 0, 1.0f);
        }

        const ImVec2 a = map_pt(r.x, r.y);
        const ImVec2 b = map_pt(r.x + r.width, r.y + r.height);
        dl->AddRectFilled(a, b, kPlayerFillU32[i % kPlayerPaletteSize], 2.0f);
        dl->AddRect(a, b, kPlayerBorderU32[i % kPlayerPaletteSize], 2.0f, 0, 1.6f);

        dl->PushClipRect(ImVec2(a.x + 3.0f, a.y + 3.0f), ImVec2(b.x - 3.0f, b.y - 3.0f), true);
        if (fonts_.bold) ImGui::PushFont(fonts_.bold);
        char pTag[32]{};
        std::snprintf(pTag, sizeof(pTag), "P%d", i + 1);
        dl->AddText(ImVec2(a.x + s(6.0f), a.y + s(4.0f)), IM_COL32(246, 248, 252, 255), pTag);
        if (fonts_.bold) ImGui::PopFont();
        if (b.y - a.y >= s(38.0f)) {
            if (fonts_.small) ImGui::PushFont(fonts_.small);
            char dTag[64]{};
            std::snprintf(dTag, sizeof(dTag), "%dx%d", r.width, r.height);
            dl->AddText(ImVec2(a.x + s(6.0f), a.y + s(22.0f)), IM_COL32(204, 212, 224, 255), dTag);
            if (fonts_.small) ImGui::PopFont();
        }
        dl->PopClipRect();
    }

    ImGui::Dummy(ImVec2(canvasW, canvasH));
}

void SplitForgeApp::draw_preset_picker() {
    ensure_monitor_state_valid();
    bool changed = false;
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const float totalW = ImGui::GetContentRegionAvail().x;
    const int monCount = static_cast<int>(monitors_.size());

    // 1. Presets de mistura rápida em 1 clique para vários monitores (visíveis sempre que há 2+ monitores conectados!)
    if (monCount >= 2) {
        if (fonts_.small) ImGui::PushFont(fonts_.small);
        ImGui::TextDisabled("Distribuição rápida entre monitores (até 6 jogadores por monitor):");
        if (fonts_.small) ImGui::PopFont();

        struct QuickMix { const char* label; std::vector<int> counts; };
        const QuickMix mixes[] = {
            {"1+1",  {1, 1}},
            {"1+2",  {1, 2}},
            {"2+1",  {2, 1}},
            {"2+2",  {2, 2}},
            {"2+3",  {2, 3}},
            {"3+3",  {3, 3}},
        };
        const float mixGap = s(5.0f);
        const float mixW   = (totalW - mixGap * 5.0f) / 6.0f;
        for (int i = 0; i < 6; ++i) {
            if (i > 0) ImGui::SameLine(0.0f, mixGap);
            const bool activeMix =
                (playerCount_ == mixes[i].counts[0] + mixes[i].counts[1]) &&
                (count_players_on_monitor(0) == mixes[i].counts[0]) &&
                (count_players_on_monitor(1) == mixes[i].counts[1]) &&
                (layoutPreset_ != LayoutPreset::Custom);
            ImGui::PushStyleColor(ImGuiCol_Button, activeMix ? ImVec4(0.894f, 0.482f, 0.180f, 1.0f) : ImVec4(0.135f, 0.153f, 0.188f, 1.0f));
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, activeMix ? ImVec4(0.945f, 0.55f, 0.25f, 1.0f) : ImVec4(0.185f, 0.210f, 0.255f, 1.0f));
            char idLbl[24]{};
            std::snprintf(idLbl, sizeof(idLbl), "%s##qmix_%d", mixes[i].label, i);
            if (ImGui::Button(idLbl, ImVec2(mixW, s(28.0f)))) {
                apply_monitor_distribution(mixes[i].counts);
            }
            ImGui::PopStyleColor(2);
        }

        const float halfBtnW = (totalW - mixGap) * 0.5f;
        if (ImGui::Button("Distribuir igual nos monitores", ImVec2(halfBtnW, s(27.0f)))) {
            distribute_players_evenly();
        }
        ImGui::SameLine(0.0f, mixGap);
        if (ImGui::Button("Todos no monitor principal", ImVec2(-1.0f, s(27.0f)))) {
            if (playerCount_ > kMaxPlayersPerMonitor) playerCount_ = kMaxPlayersPerMonitor;
            for (int p = 0; p < playerCount_; ++p) playerSlots_[p].monitorIndex = primaryMonitorIdx_;
            if (layoutPreset_ == LayoutPreset::Custom) layoutPreset_ = LayoutPreset::TwoHorizontal;
            changed = true;
        }
        ImGui::Spacing();
    }

    // Descobre quais monitores têm jogadores no momento
    int activeMonitorCount = 0;
    int singleActiveMonIdx = std::clamp(primaryMonitorIdx_, 0, std::max(0, monCount - 1));
    for (int m = 0; m < monCount; ++m) {
        if (count_players_on_monitor(m) > 0) {
            ++activeMonitorCount;
            singleActiveMonIdx = m;
        }
    }

    // 2A. Cards visuais de layout quando todos os jogadores dividem 1 monitor (1P..6P + Personalizado)
    if (monCount > 0 && activeMonitorCount <= 1) {
        const int countHere = count_players_on_monitor(singleActiveMonIdx);
        const auto validLayouts = valid_monitor_layouts_for_count(countHere);
        const MonitorSplitLayout curEff =
            resolve_effective_monitor_layout(perMonitorLayouts_[singleActiveMonIdx], countHere);

        if (fonts_.small) ImGui::PushFont(fonts_.small);
        ImGui::TextDisabled("Divisão do monitor %d (%d jogador%s — até 6 por monitor):",
                            singleActiveMonIdx + 1, countHere, countHere == 1 ? "" : "es");
        if (fonts_.small) ImGui::PopFont();

        const int totalCards = static_cast<int>(validLayouts.size()) + 1;  // +1 para o Personalizado
        const int cols = std::min(4, std::max(2, totalCards));
        const float gap = s(7.0f);
        const float cardW = (totalW - gap * (cols - 1)) / cols;
        const float cardH = s(62.0f);

        for (int i = 0; i < totalCards; ++i) {
            if (i % cols != 0) ImGui::SameLine(0.0f, gap);
            const bool isCustomCard = (i == static_cast<int>(validLayouts.size()));
            const MonitorSplitLayout cardLay = isCustomCard ? MonitorSplitLayout::Auto : validLayouts[static_cast<size_t>(i)];
            const bool sel = isCustomCard
                                 ? (layoutPreset_ == LayoutPreset::Custom)
                                 : (layoutPreset_ != LayoutPreset::Custom && curEff == cardLay);

            const ImVec2 p0 = ImGui::GetCursorScreenPos();
            const ImVec2 p1(p0.x + cardW, p0.y + cardH);

            ImGui::PushID(800 + i);
            if (ImGui::InvisibleButton("##mlay_btn", ImVec2(cardW, cardH))) {
                if (isCustomCard) {
                    layoutPreset_ = LayoutPreset::Custom;
                } else {
                    layoutPreset_ = LayoutPreset::TwoHorizontal;
                    perMonitorLayouts_[singleActiveMonIdx] = cardLay;
                }
                changed = true;
            }
            const bool hov = ImGui::IsItemHovered();
            ImGui::PopID();

            dl->AddRectFilled(p0, p1, sel ? IM_COL32(42, 34, 28, 255) : (hov ? IM_COL32(34, 39, 49, 255) : IM_COL32(24, 28, 35, 255)), s(6.0f));
            dl->AddRect(p0, p1, sel ? IM_COL32(228, 123, 46, 255) : IM_COL32(46, 52, 64, 255), s(6.0f), 0, sel ? 1.5f : 1.0f);

            draw_monitor_layout_icon(
                dl, ImVec2(p0.x + s(12.0f), p0.y + s(8.0f)), ImVec2(p1.x - s(12.0f), p0.y + s(36.0f)),
                cardLay, countHere, isCustomCard,
                sel ? IM_COL32(238, 145, 72, 255) : IM_COL32(138, 148, 165, 255),
                sel ? IM_COL32(228, 123, 46, 70) : IM_COL32(65, 75, 92, 55));

            const char* lbl = isCustomCard ? "Manual" : monitor_split_layout_short_name(cardLay, countHere);
            if (fonts_.small) ImGui::PushFont(fonts_.small);
            const ImVec2 ts = ImGui::CalcTextSize(lbl);
            dl->AddText(ImVec2(p0.x + (cardW - ts.x) * 0.5f, p1.y - s(21.0f)),
                        sel ? IM_COL32(246, 248, 252, 255) : IM_COL32(174, 184, 200, 255), lbl);
            if (fonts_.small) ImGui::PopFont();
        }
    } else if (monCount >= 2) {
        // 2B. Seletor de layout independente por monitor quando os jogadores estão divididos em 2+ monitores!
        if (fonts_.small) ImGui::PushFont(fonts_.small);
        ImGui::TextDisabled("Divisão de cada monitor:");
        if (fonts_.small) ImGui::PopFont();

        for (int m = 0; m < monCount; ++m) {
            const int cntHere = count_players_on_monitor(m);
            if (cntHere <= 0) continue;
            ImGui::PushID(850 + m);
            ImGui::AlignTextToFramePadding();
            ImGui::Text("Monitor %d (%dP):", m + 1, cntHere);
            ImGui::SameLine(s(124.0f));
            const auto validLayouts = valid_monitor_layouts_for_count(cntHere);
            const MonitorSplitLayout eff = resolve_effective_monitor_layout(perMonitorLayouts_[m], cntHere);
            if (validLayouts.size() <= 1) {
                ImGui::TextDisabled("%s", monitor_split_layout_name(eff, cntHere));
            } else {
                ImGui::SetNextItemWidth(-1.0f);
                if (ImGui::BeginCombo("##mon_lay_cb", monitor_split_layout_name(eff, cntHere))) {
                    for (MonitorSplitLayout opt : validLayouts) {
                        if (ImGui::Selectable(monitor_split_layout_name(opt, cntHere), eff == opt)) {
                            perMonitorLayouts_[m] = opt;
                            if (layoutPreset_ == LayoutPreset::Custom) layoutPreset_ = LayoutPreset::MultiMonitor;
                            changed = true;
                        }
                    }
                    ImGui::EndCombo();
                }
            }
            ImGui::PopID();
        }

        bool isCustom = (layoutPreset_ == LayoutPreset::Custom);
        if (ImGui::Checkbox("Posições manuais (X / Y / largura / altura)", &isCustom)) {
            layoutPreset_ = isCustom ? LayoutPreset::Custom : LayoutPreset::MultiMonitor;
            changed = true;
        }
    }

    ImGui::Spacing();
    if (!monitors_.empty()) {
        ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x - s(106.0f));
        if (ImGui::BeginCombo("##mon_sel", monitors_[primaryMonitorIdx_].friendlyName.c_str())) {
            for (size_t i = 0; i < monitors_.size(); ++i) {
                if (ImGui::Selectable(monitors_[i].friendlyName.c_str(), static_cast<int>(i) == primaryMonitorIdx_)) {
                    const int oldPrimary = primaryMonitorIdx_;
                    primaryMonitorIdx_ = static_cast<int>(i);
                    // Move os jogadores que estavam no monitor principal único anterior, quando só 1 monitor estava ativo
                    if (activeMonitorCount <= 1) {
                        for (int p = 0; p < playerCount_; ++p) {
                            if (playerSlots_[p].monitorIndex == oldPrimary) {
                                playerSlots_[p].monitorIndex = primaryMonitorIdx_;
                            }
                        }
                    }
                    changed = true;
                }
            }
            ImGui::EndCombo();
        }
        ImGui::SameLine(0.0f, s(6.0f));
        if (ImGui::Button("Atualizar", ImVec2(-1.0f, 0.0f))) {
            monitors_     = WindowManager::enumerate_monitors();
            audioDevices_ = deviceMgr_.enumerate_audio_outputs();
            hidGamepads_  = deviceMgr_.enumerate_hid_gamepads();
            auto_pair_player_controllers();
            ensure_monitor_state_valid();
            changed = true;
        }
    }

    if (monCount == 1) {
        if (fonts_.small) ImGui::PushFont(fonts_.small);
        ImGui::TextDisabled("Tem outro monitor? Conecte e clique em Atualizar para usar 1+1, 1+2, 2+2 ou 3+3.");
        if (fonts_.small) ImGui::PopFont();
    }

    if (changed) {
        recompute_slot_rects();
        begin_async_preflight();
    }

    ImGui::Spacing();
    ImGui::SetNextItemWidth(-1.0f);
    if (ImGui::BeginCombo("##aspect_fit", aspect_fit_mode_name(aspectFitMode_))) {
        for (int m = 0; m <= 4; ++m) {
            const auto mode = static_cast<AspectFitMode>(m);
            if (ImGui::Selectable(aspect_fit_mode_name(mode), aspectFitMode_ == mode)) {
                aspectFitMode_ = mode;
                settings_.aspectFitMode = m;
                library_.save_settings(settingsPath_, settings_);
                recompute_slot_rects();
                begin_async_preflight();
            }
        }
        ImGui::EndCombo();
    }

    bool anyRiskyAspect = false;
    for (int i = 0; i < playerCount_ && i < static_cast<int>(playerSlots_.size()); ++i) {
        if (is_aspect_menu_risky(playerSlots_[i].targetRect.width, playerSlots_[i].targetRect.height)) {
            anyRiskyAspect = true;
            break;
        }
    }
    if (anyRiskyAspect) {
        if (fonts_.small) ImGui::PushFont(fonts_.small);
        ImGui::TextColored(ImVec4(0.95f, 0.78f, 0.35f, 1.0f),
                           "Dica: tela estreita — use Ctrl+M no jogo para alternar para 16:9.");
        if (fonts_.small) ImGui::PopFont();
    }
}

void SplitForgeApp::draw_preflight_and_telemetry() {
    ImGui::Spacing();

    if (sessionMgr_.is_running()) {
        // Card limpo de atalhos ativos
        ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.094f, 0.125f, 0.114f, 1.0f));
        ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, s(7.0f));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(s(14.0f), s(10.0f)));
        ImGui::BeginChild("ActiveHotkeysBox", ImVec2(0.0f, s(74.0f)), true, ImGuiWindowFlags_NoScrollbar);
        if (fonts_.bold) ImGui::PushFont(fonts_.bold);
        ImGui::TextColored(ImVec4(0.32f, 0.86f, 0.56f, 1.0f), "Sessão ativa");
        if (fonts_.bold) ImGui::PopFont();
        ImGui::SameLine(0.0f, s(12.0f));
        if (fonts_.small) ImGui::PushFont(fonts_.small);
        ImGui::TextColored(sessionMgr_.is_kbm_unlocked() ? ImVec4(0.96f, 0.65f, 0.28f, 1.0f) : ImVec4(0.68f, 0.74f, 0.82f, 1.0f),
                           sessionMgr_.is_kbm_unlocked() ? "Teclado e mouse liberados para digitar" : "Cada jogador com o seu controle");
        ImGui::TextDisabled("Ctrl+Home Teclado   •   Ctrl+M 16:9   •   Ctrl+R Ajustar   •   Ctrl+T Barra   •   Ctrl+Q Encerrar");
        if (fonts_.small) ImGui::PopFont();
        ImGui::EndChild();
        ImGui::PopStyleVar(2);
        ImGui::PopStyleColor();

        ImGui::Spacing();
        // Telemetria técnica de hook/Photon recolhida por padrão para a UI de jogo continuar limpa!
        // Durante a subida/encerramento a lista de cópias e a memória compartilhada mudam em outra thread
        if (ImGui::CollapsingHeader("Detalhes técnicos (hooks e Photon)") && !busyOverlayActive_.load()) {
            const auto pStats = sessionMgr_.get_photon_stats();
            if (pStats.running) {
                if (fonts_.small) ImGui::PushFont(fonts_.small);
                ImGui::TextColored(ImVec4(0.40f, 0.86f, 0.96f, 1.0f),
                                   "Photon local (UDP %u/%u/%u): %u conexão(ões) • %u sala(s) • %llu autenticações • %llu eventos",
                                   pStats.namePort, pStats.masterPort, pStats.gamePort,
                                   pStats.connectedPeers, pStats.activeRooms,
                                   static_cast<unsigned long long>(pStats.authAccepted),
                                   static_cast<unsigned long long>(pStats.eventsRelayed));
                if (fonts_.small) ImGui::PopFont();
                ImGui::Spacing();
            }

            const auto tel = sessionMgr_.get_telemetry();
            if (ImGui::BeginTable("LiveTelTable", 11, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp)) {
                ImGui::TableSetupColumn("Jogador");
                ImGui::TableSetupColumn("PID");
                ImGui::TableSetupColumn("Janela");
                ImGui::TableSetupColumn("XInput");
                ImGui::TableSetupColumn("HID");
                ImGui::TableSetupColumn("Foco");
                ImGui::TableSetupColumn("Mutex");
                ImGui::TableSetupColumn("Registro");
                ImGui::TableSetupColumn("DXGI");
                ImGui::TableSetupColumn("LAN");
                ImGui::TableSetupColumn("Photon");
                ImGui::TableHeadersRow();
                for (const auto& t : tel) {
                    ImGui::TableNextRow();
                    ImGui::TableSetColumnIndex(0);  ImGui::Text("%s", t.nickname.c_str());
                    ImGui::TableSetColumnIndex(1);  ImGui::Text("%lu", static_cast<unsigned long>(t.pid));
                    ImGui::TableSetColumnIndex(2);  ImGui::Text("%s", t.windowFound ? "OK" : "…");
                    ImGui::TableSetColumnIndex(3);  ImGui::Text("%ld", t.xinputCalls);
                    ImGui::TableSetColumnIndex(4);  ImGui::Text("%ld", t.rawInputDrops);
                    ImGui::TableSetColumnIndex(5);  ImGui::Text("%ld", t.wndProcBlocks);
                    ImGui::TableSetColumnIndex(6);  ImGui::Text("%ld", t.mutexIsolations);
                    ImGui::TableSetColumnIndex(7);  ImGui::Text("%ld", t.gameRegRedirects);
                    ImGui::TableSetColumnIndex(8);  ImGui::Text("%ld", t.dxgiFullscreenBlocks);
                    ImGui::TableSetColumnIndex(9);  ImGui::Text("%ld/%ld", t.lanReuseAddrFixes, t.lanBroadcastRelays);
                    ImGui::TableSetColumnIndex(10); ImGui::Text("%ld", t.photonDnsRedirects);
                }
                ImGui::EndTable();
            }
        }
        return;
    }

    // Estado ocioso: mostra SÓ avisos/bloqueios reais — ou uma única pílula verde "Pronto para jogar"!
    int blockers = 0, warnings = 0;
    for (const auto& item : preflight_.items) {
        if (item.severity == CheckSeverity::Blocker) ++blockers;
        else if (item.severity == CheckSeverity::Warning) ++warnings;
    }

    if (blockers == 0 && warnings == 0) {
        ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.086f, 0.114f, 0.104f, 1.0f));
        ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, s(7.0f));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(s(14.0f), s(10.0f)));
        ImGui::BeginChild("ReadyPill", ImVec2(0.0f, s(46.0f)), true, ImGuiWindowFlags_NoScrollbar);
        ImDrawList* dl = ImGui::GetWindowDrawList();
        const ImVec2 cp = ImGui::GetCursorScreenPos();
        const float lh = ImGui::GetTextLineHeight();
        dl->AddCircleFilled(ImVec2(cp.x + s(6.0f), cp.y + lh * 0.5f), s(5.0f), IM_COL32(60, 195, 118, 255));
        ImGui::Dummy(ImVec2(s(16.0f), lh));
        ImGui::SameLine(0.0f, s(6.0f));
        if (fonts_.bold) ImGui::PushFont(fonts_.bold);
        ImGui::TextColored(ImVec4(0.42f, 0.88f, 0.60f, 1.0f), "Pronto para jogar");
        if (fonts_.bold) ImGui::PopFont();
        ImGui::SameLine(0.0f, s(12.0f));
        if (fonts_.small) ImGui::PushFont(fonts_.small);
        ImGui::TextDisabled("Ctrl+Home libera teclado   •   Ctrl+M alterna 16:9");
        if (fonts_.small) ImGui::PopFont();
        ImGui::EndChild();
        ImGui::PopStyleVar(2);
        ImGui::PopStyleColor();
    }
    // Com avisos ou bloqueios, a lista aparece em draw_launch_issues (logo abaixo do botão de jogar)
}

void SplitForgeApp::draw_launch_issues() {
    if (sessionMgr_.is_running()) return;
    const bool hasItems = std::any_of(preflight_.items.begin(), preflight_.items.end(),
                                      [](const PreflightItem& i) { return i.severity != CheckSeverity::Ok; });
    if (!hasItems && lastLaunchError_.empty()) return;

    ImGui::SetCursorPosX(s(28.0f));
    ImGui::BeginGroup();
    const float w = ImGui::GetContentRegionAvail().x - s(28.0f);
    ImGui::Dummy(ImVec2(w, s(10.0f)));

    if (!lastLaunchError_.empty()) {
        // Erro ao iniciar: texto inteiro com quebra de linha; acima de ~8 linhas vira área rolável
        ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.16f, 0.07f, 0.08f, 1.0f));
        ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, s(7.0f));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(s(14.0f), s(10.0f)));
        const float textH = ImGui::CalcTextSize(lastLaunchError_.c_str(), nullptr, false, w - s(40.0f)).y;
        const float boxH  = std::min(textH, ImGui::GetTextLineHeightWithSpacing() * 8.0f) +
                            ImGui::GetFrameHeightWithSpacing() + ImGui::GetTextLineHeightWithSpacing() + s(24.0f);
        ImGui::BeginChild("LaunchErrorBox", ImVec2(w, boxH), true);
        ImGui::TextColored(ImVec4(0.96f, 0.45f, 0.45f, 1.0f), "Não foi possível iniciar");
        ImGui::BeginChild("LaunchErrorText", ImVec2(0.0f, boxH - ImGui::GetFrameHeightWithSpacing() -
                                                              ImGui::GetTextLineHeightWithSpacing() - s(22.0f)), false);
        ImGui::TextWrapped("%s", lastLaunchError_.c_str());
        ImGui::EndChild();
        if (ImGui::SmallButton("Copiar mensagem")) ImGui::SetClipboardText(lastLaunchError_.c_str());
        ImGui::SameLine();
        if (ImGui::SmallButton("Fechar")) lastLaunchError_.clear();
        ImGui::EndChild();
        ImGui::PopStyleVar(2);
        ImGui::PopStyleColor();
        ImGui::Spacing();
    }

    if (hasItems) {
        if (preflight_.hasBlockers()) {
            if (fonts_.bold) ImGui::PushFont(fonts_.bold);
            ImGui::TextColored(ImVec4(0.96f, 0.45f, 0.45f, 1.0f), "Antes de jogar, resolva os itens em vermelho:");
            if (fonts_.bold) ImGui::PopFont();
        }
        ImDrawList* dl = ImGui::GetWindowDrawList();
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + w);
        // Bloqueios primeiro, depois avisos
        for (int pass = 0; pass < 2; ++pass) {
            const CheckSeverity want = pass == 0 ? CheckSeverity::Blocker : CheckSeverity::Warning;
            for (const auto& item : preflight_.items) {
                if (item.severity != want) continue;
                const ImVec2 cp = ImGui::GetCursorScreenPos();
                const ImU32 dotCol = (item.severity == CheckSeverity::Blocker)
                                         ? IM_COL32(225, 80, 80, 255)
                                         : IM_COL32(235, 175, 50, 255);
                dl->AddCircleFilled(ImVec2(cp.x + s(5.0f), cp.y + s(9.0f)), s(4.5f), dotCol);
                ImGui::Dummy(ImVec2(s(15.0f), s(18.0f)));
                ImGui::SameLine(0.0f, s(5.0f));
                ImGui::PushStyleColor(ImGuiCol_Text,
                                      item.severity == CheckSeverity::Blocker ? ImVec4(0.96f, 0.45f, 0.45f, 1.0f)
                                                                              : ImVec4(0.96f, 0.79f, 0.36f, 1.0f));
                ImGui::TextWrapped("%s — %s", item.title.c_str(), item.detail.c_str());
                ImGui::PopStyleColor();
            }
        }
        ImGui::PopTextWrapPos();
    }
    ImGui::EndGroup();
}

void SplitForgeApp::draw_session_workspace() {
    const float fullW  = std::max(s(620.0f), ImGui::GetContentRegionAvail().x - s(28.0f));
    const float gapW   = s(24.0f);
    const float leftW  = (fullW - gapW) * 0.56f;
    const float rightW = (fullW - gapW) - leftW;

    // COLUNA ESQUERDA: jogadores e status compacto
    ImGui::BeginGroup();
    ImGui::PushItemWidth(leftW);

    if (fonts_.heading) ImGui::PushFont(fonts_.heading);
    ImGui::Text("Jogadores");
    if (fonts_.heading) ImGui::PopFont();
    ImGui::Spacing();

    ImGui::BeginChild("PlayersColumn", ImVec2(leftW, 0.0f), ImGuiChildFlags_AutoResizeY, ImGuiWindowFlags_NoScrollbar);
    for (int i = 0; i < playerCount_; ++i) {
        draw_player_panel(i);
        if (i + 1 < playerCount_) ImGui::Spacing();
    }
    draw_preflight_and_telemetry();
    ImGui::EndChild();

    ImGui::PopItemWidth();
    ImGui::EndGroup();

    ImGui::SameLine(0.0f, gapW);

    // COLUNA DIREITA: layout de tela + só 3 opções essenciais
    ImGui::BeginChild("RightColumn", ImVec2(rightW, 0.0f), ImGuiChildFlags_AutoResizeY, ImGuiWindowFlags_NoScrollbar);

    if (fonts_.heading) ImGui::PushFont(fonts_.heading);
    ImGui::Text("Tela");
    if (fonts_.heading) ImGui::PopFont();
    ImGui::Spacing();

    draw_monitor_preview();
    ImGui::Spacing();
    draw_preset_picker();

    ImGui::Spacing();
    ImGui::Separator();
    ImGui::Spacing();

    if (ImGui::Checkbox("Abrir todos os jogos ao mesmo tempo", &settings_.simultaneousLaunch)) {
        library_.save_settings(settingsPath_, settings_);
    }
    if (ImGui::Checkbox("Ocultar barra de tarefas durante o jogo", &coverTaskbar_)) {
        recompute_slot_rects();
        begin_async_preflight();
    }
    ImGui::Checkbox("Minimizar SplitForge ao iniciar", &minimizeOnLaunch_);

    ImGui::Spacing();
    if (ImGui::Button("Jogar com amigos pela internet", ImVec2(-1.0f, s(36.0f)))) {
        navView_ = MainNavView::Network;
    }

    ImGui::EndChild();
}

}  // namespace sf
