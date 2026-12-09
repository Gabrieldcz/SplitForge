// Tela de Início Rápido do RetroBat (navegação por controle).
#include "ui/app_ui_internal.hpp"

namespace sf {

using namespace ui_detail;

void SplitForgeApp::handle_retrobat_gamepad_nav() {
    if (busyOverlayActive_.load() || sessionMgr_.is_running()) return;

    const uint64_t now = GetTickCount64();
    bool goUp = ImGui::IsKeyPressed(ImGuiKey_UpArrow) || ImGui::IsKeyPressed(ImGuiKey_W);
    bool goDown = ImGui::IsKeyPressed(ImGuiKey_DownArrow) || ImGui::IsKeyPressed(ImGuiKey_S);
    bool goLeft = ImGui::IsKeyPressed(ImGuiKey_LeftArrow) || ImGui::IsKeyPressed(ImGuiKey_A);
    bool goRight = ImGui::IsKeyPressed(ImGuiKey_RightArrow) || ImGui::IsKeyPressed(ImGuiKey_D);
    bool confirm = ImGui::IsKeyPressed(ImGuiKey_Enter) || ImGui::IsKeyPressed(ImGuiKey_Space);
    bool back = ImGui::IsKeyPressed(ImGuiKey_Escape);
    bool fullGui = ImGui::IsKeyPressed(ImGuiKey_Tab);

    const bool appFocused = GetForegroundWindow() == hostHwnd_;
    for (DWORD i = 0; i < 4; ++i) {
        XINPUT_STATE st{};
        if (XInputGetState(i, &st) != ERROR_SUCCESS) {
            prevQuickPadButtons_[i] = 0;
            continue;
        }
        const uint16_t cur  = st.Gamepad.wButtons;
        const uint16_t edge = ui_logic::quick_pad_edges(appFocused, cur, prevQuickPadButtons_[i]);
        if (!appFocused) continue;  // analógico também não navega com outro programa na frente

        if (edge & XINPUT_GAMEPAD_DPAD_UP)    goUp    = true;
        if (edge & XINPUT_GAMEPAD_DPAD_DOWN)  goDown  = true;
        if (edge & XINPUT_GAMEPAD_DPAD_LEFT)  goLeft  = true;
        if (edge & XINPUT_GAMEPAD_DPAD_RIGHT) goRight = true;
        if (edge & (XINPUT_GAMEPAD_A | XINPUT_GAMEPAD_START)) confirm = true;
        if (edge & XINPUT_GAMEPAD_B) back = true;
        if (edge & XINPUT_GAMEPAD_Y) fullGui = true;

        if (now - lastQuickNavTick_ >= 200) {
            if (st.Gamepad.sThumbLY > 18000)      { goUp    = true; lastQuickNavTick_ = now; }
            else if (st.Gamepad.sThumbLY < -18000){ goDown  = true; lastQuickNavTick_ = now; }
            else if (st.Gamepad.sThumbLX < -18000){ goLeft  = true; lastQuickNavTick_ = now; }
            else if (st.Gamepad.sThumbLX > 18000) { goRight = true; lastQuickNavTick_ = now; }
        }
    }

    if (back) {
        wantsExit_.store(true);
        return;
    }
    if (fullGui) {
        retrobatQuickMode_            = false;
        retrobatAutoExitAfterSession_ = false;
        return;
    }
    if (goUp)   quickFocusRow_ = (quickFocusRow_ + 4) % 5;
    if (goDown) quickFocusRow_ = (quickFocusRow_ + 1) % 5;

    const int quickMaxP = std::min(max_allowed_players(), kMaxPlayersPerMonitor);
    auto cycle_quick_layout = [&](int dir) {
        ensure_monitor_state_valid();
        if (monitors_.empty()) return;
        const int mIdx = std::clamp(primaryMonitorIdx_, 0, static_cast<int>(monitors_.size()) - 1);
        const auto valid = valid_monitor_layouts_for_count(playerCount_);
        if (valid.empty()) return;
        const MonitorSplitLayout cur = resolve_effective_monitor_layout(perMonitorLayouts_[mIdx], playerCount_);
        size_t pos = 0;
        for (size_t k = 0; k < valid.size(); ++k) {
            if (valid[k] == cur) { pos = k; break; }
        }
        const size_t next = (pos + valid.size() + static_cast<size_t>(dir > 0 ? 1 : -1)) % valid.size();
        perMonitorLayouts_[mIdx] = valid[next];
        if (layoutPreset_ == LayoutPreset::Custom) layoutPreset_ = LayoutPreset::TwoHorizontal;
        recompute_slot_rects();
    };

    if (quickFocusRow_ == 0 && (goLeft || goRight)) {
        const int delta = goRight ? 1 : -1;
        playerCount_ = std::clamp(playerCount_ + delta, 2, quickMaxP);
        for (int i = 0; i < playerCount_; ++i) playerSlots_[i].monitorIndex = primaryMonitorIdx_;
        if (layoutPreset_ == LayoutPreset::Custom) layoutPreset_ = LayoutPreset::TwoHorizontal;
        recompute_slot_rects();
        begin_async_preflight();  // Os bloqueios dependem da quantidade de jogadores
    } else if (quickFocusRow_ == 1 && (goLeft || goRight)) {
        cycle_quick_layout(goRight ? 1 : -1);
    } else if (quickFocusRow_ == 2 && (goLeft || goRight)) {
        aspectFitMode_ = (aspectFitMode_ == AspectFitMode::FillSlot)
                             ? AspectFitMode::Fit16x9
                             : AspectFitMode::FillSlot;
        settings_.aspectFitMode = static_cast<int>(aspectFitMode_);
        recompute_slot_rects();
    } else if (confirm) {
        if (quickFocusRow_ == 3) {
            recompute_slot_rects();
            begin_async_launch();
        } else if (quickFocusRow_ == 4) {
            retrobatQuickMode_            = false;
            retrobatAutoExitAfterSession_ = false;
        } else {
            quickFocusRow_ = 3;
        }
    }
}

void SplitForgeApp::draw_retrobat_quick_launch() {
    const GameEntry& game = games_[selectedGameIdx_];
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 winPos  = vp->WorkPos;
    const ImVec2 winSize = vp->WorkSize;

    // Fundo escuro em tela cheia com banner hero do jogo discreto no topo
    dl->AddRectFilled(winPos, ImVec2(winPos.x + winSize.x, winPos.y + winSize.y), IM_COL32(14, 16, 21, 255));

    const float cardW = std::min(s(780.0f), winSize.x - s(48.0f));
    const float cardH = std::min(s(630.0f), winSize.y - s(40.0f));
    const ImVec2 c0(winPos.x + (winSize.x - cardW) * 0.5f, winPos.y + (winSize.y - cardH) * 0.5f);
    const ImVec2 c1(c0.x + cardW, c0.y + cardH);

    dl->AddRectFilled(c0, c1, IM_COL32(22, 26, 34, 255), s(12.0f));
    dl->AddRect(c0, c1, IM_COL32(240, 118, 44, 175), s(12.0f), 0, 2.0f);

    // Banner hero no topo, dentro do card
    const float heroH = s(190.0f);
    const ImVec2 h0(c0.x + 2.0f, c0.y + 2.0f);
    const ImVec2 h1(c1.x - 2.0f, c0.y + heroH);
    LoadedTexture heroTex{}, logoTex{};
    if (auto it = artByGameId_.find(game.id); it != artByGameId_.end()) {
        if (!it->second.heroPath.empty()) heroTex = textures_.get_or_load_image(it->second.heroPath, 1280, 720, false);
        if (!it->second.logoPath.empty()) logoTex = textures_.get_or_load_image(it->second.logoPath, 960, 480, false);
    }
    if (heroTex.valid()) {
        dl->PushClipRect(h0, h1, true);
        draw_image_cover(dl, heroTex, h0, h1);
        dl->PopClipRect();
    } else {
        dl->AddRectFilledMultiColor(h0, h1, IM_COL32(34, 40, 52, 255), IM_COL32(24, 28, 36, 255),
                                    IM_COL32(22, 26, 34, 255), IM_COL32(22, 26, 34, 255));
    }
    dl->AddRectFilledMultiColor(
        ImVec2(h0.x, h0.y + heroH * 0.35f), h1,
        IM_COL32(22, 26, 34, 30), IM_COL32(22, 26, 34, 30),
        IM_COL32(22, 26, 34, 255), IM_COL32(22, 26, 34, 255));

    if (logoTex.valid()) {
        const float maxH = s(84.0f), maxW = cardW * 0.56f;
        const float asp  = static_cast<float>(logoTex.width) / static_cast<float>(logoTex.height);
        float dw = maxH * asp, dh = maxH;
        if (dw > maxW) { dw = maxW; dh = dw / asp; }
        const ImVec2 lp0(c0.x + s(28.0f), h1.y - s(16.0f) - dh);
        dl->AddImage(logoTex.id(), lp0, ImVec2(lp0.x + dw, lp0.y + dh));
    } else {
        if (fonts_.title) ImGui::PushFont(fonts_.title);
        dl->AddText(ImVec2(c0.x + s(28.0f), h1.y - s(54.0f)), IM_COL32(244, 247, 252, 255), game.name.c_str());
        if (fonts_.title) ImGui::PopFont();
    }

    // Pílula de gamepads conectados no canto superior direito
    int padsConnected = 0;
    for (const auto& sl : xinputSlots_) if (sl.connected) ++padsConnected;
    char padBadge[96]{};
    std::snprintf(padBadge, sizeof(padBadge), "SplitForge  •  %d controle(s) conectado(s)", padsConnected);
    if (fonts_.small) ImGui::PushFont(fonts_.small);
    const ImVec2 pbSz = ImGui::CalcTextSize(padBadge);
    const ImVec2 bp1(c1.x - s(20.0f), c0.y + s(18.0f) + pbSz.y + s(10.0f));
    const ImVec2 bp0(bp1.x - pbSz.x - s(20.0f), c0.y + s(18.0f));
    dl->AddRectFilled(bp0, bp1, IM_COL32(15, 18, 24, 215), s(6.0f));
    dl->AddText(ImVec2(bp0.x + s(10.0f), bp0.y + s(5.0f)), IM_COL32(240, 118, 44, 255), padBadge);
    if (fonts_.small) ImGui::PopFont();

    // Linhas interativas amigáveis a gamepad
    ImGui::SetCursorScreenPos(ImVec2(c0.x + s(28.0f), h1.y + s(14.0f)));
    ImGui::BeginGroup();
    const float rowW = cardW - s(56.0f);
    const float rowH = s(48.0f);

    auto draw_option_row = [&](int rowIdx, const char* label, const char* valueTxt, auto onLeft, auto onRight) {
        const bool focused = (quickFocusRow_ == rowIdx);
        ImGui::PushStyleColor(ImGuiCol_Button, focused ? ImVec4(0.20f, 0.24f, 0.32f, 1.0f) : ImVec4(0.13f, 0.15f, 0.20f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_Border, focused ? theme::vec(theme::kAccent) : ImVec4(0.22f, 0.25f, 0.31f, 0.8f));
        char buf[180]{};
        std::snprintf(buf, sizeof(buf), "%s:   <  %s  >##qb_%d", label, valueTxt, rowIdx);
        if (ImGui::Button(buf, ImVec2(rowW, rowH))) {
            quickFocusRow_ = rowIdx;
            onRight();
        }
        if (ImGui::IsItemHovered() && ImGui::IsMouseClicked(ImGuiMouseButton_Right)) {
            quickFocusRow_ = rowIdx;
            onLeft();
        }
        ImGui::PopStyleColor(2);
    };

    char pVal[48]{};
    std::snprintf(pVal, sizeof(pVal), "%d Jogadores", playerCount_);
    const int quickMaxP = std::min(max_allowed_players(), kMaxPlayersPerMonitor);
    draw_option_row(
        0, "Jogadores", pVal,
        [&]() {
            playerCount_ = (playerCount_ <= 2) ? quickMaxP : (playerCount_ - 1);
            for (int i = 0; i < playerCount_; ++i) playerSlots_[i].monitorIndex = primaryMonitorIdx_;
            recompute_slot_rects();
            begin_async_preflight();
        },
        [&]() {
            playerCount_ = (playerCount_ >= quickMaxP) ? 2 : (playerCount_ + 1);
            for (int i = 0; i < playerCount_; ++i) playerSlots_[i].monitorIndex = primaryMonitorIdx_;
            recompute_slot_rects();
            begin_async_preflight();
        });

    ImGui::Spacing();
    ensure_monitor_state_valid();
    const int qMonIdx = monitors_.empty() ? 0 : std::clamp(primaryMonitorIdx_, 0, static_cast<int>(monitors_.size()) - 1);
    const MonitorSplitLayout qCurLay =
        (static_cast<size_t>(qMonIdx) < perMonitorLayouts_.size()) ? perMonitorLayouts_[qMonIdx] : MonitorSplitLayout::Auto;
    const char* layName = monitor_split_layout_name(qCurLay, playerCount_);
    auto step_quick_layout = [&](int dir) {
        if (monitors_.empty()) return;
        const auto valid = valid_monitor_layouts_for_count(playerCount_);
        if (valid.empty()) return;
        const MonitorSplitLayout eff = resolve_effective_monitor_layout(perMonitorLayouts_[qMonIdx], playerCount_);
        size_t pos = 0;
        for (size_t k = 0; k < valid.size(); ++k) {
            if (valid[k] == eff) { pos = k; break; }
        }
        perMonitorLayouts_[qMonIdx] = valid[(pos + valid.size() + static_cast<size_t>(dir > 0 ? 1 : -1)) % valid.size()];
        recompute_slot_rects();
    };
    draw_option_row(
        1, "Divisão da tela", layName,
        [&]() { step_quick_layout(-1); },
        [&]() { step_quick_layout(1); });

    ImGui::Spacing();
    char aspectVal[96]{};
    const auto& r0 = playerSlots_[0].targetRect;
    std::snprintf(aspectVal, sizeof(aspectVal), "%s (%dx%d por tela)",
                  (aspectFitMode_ == AspectFitMode::FillSlot) ? "Preencher a tela" : "16:9 sem cortes",
                  r0.width, r0.height);
    auto toggle_aspect = [&]() {
        aspectFitMode_ = (aspectFitMode_ == AspectFitMode::FillSlot)
                             ? AspectFitMode::Fit16x9
                             : AspectFitMode::FillSlot;
        settings_.aspectFitMode = static_cast<int>(aspectFitMode_);
        recompute_slot_rects();
    };
    draw_option_row(2, "Proporção", aspectVal, toggle_aspect, toggle_aspect);

    ImGui::Spacing();
    ImGui::Spacing();

    // Linha 3: botão principal grande de iniciar, em cobre forjado
    {
        const bool blocked = preflight_.hasBlockers();
        if (blocked) {
            for (const auto& item : preflight_.items) {
                if (item.severity != CheckSeverity::Blocker) continue;
                ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + rowW);
                ImGui::TextColored(ImVec4(0.96f, 0.45f, 0.45f, 1.0f), "Não dá para iniciar: %s — %s",
                                   item.title.c_str(), item.detail.c_str());
                ImGui::PopTextWrapPos();
            }
            ImGui::Spacing();
        }
        ImGui::BeginDisabled(blocked);
        const bool focused = (quickFocusRow_ == 3);
        ImGui::PushStyleColor(ImGuiCol_Button, focused ? ImVec4(0.92f, 0.51f, 0.20f, 1.0f) : ImVec4(0.76f, 0.40f, 0.14f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.96f, 0.57f, 0.26f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.06f, 0.07f, 0.09f, 1.0f));
        if (fonts_.heading) ImGui::PushFont(fonts_.heading);
        if (ImGui::Button("INICIAR TELA DIVIDIDA   (A / Enter)", ImVec2(rowW, s(56.0f)))) {
            quickFocusRow_ = 3;
            recompute_slot_rects();
            begin_async_launch();
        }
        if (fonts_.heading) ImGui::PopFont();
        ImGui::PopStyleColor(3);
        ImGui::EndDisabled();
    }

    ImGui::Spacing();

    // Linha 4: ações secundárias (GUI completa do SplitForge / Voltar ao RetroBat)
    {
        const float halfW = (rowW - s(12.0f)) * 0.5f;
        const bool focused = (quickFocusRow_ == 4);
        ImGui::PushStyleColor(ImGuiCol_Border, focused ? theme::vec(theme::kAccent) : ImVec4(0.24f, 0.28f, 0.35f, 1.0f));
        if (ImGui::Button("Abrir painel completo (Y)", ImVec2(halfW, s(42.0f)))) {
            retrobatQuickMode_            = false;
            retrobatAutoExitAfterSession_ = false;
        }
        ImGui::SameLine(0.0f, s(12.0f));
        if (ImGui::Button("Voltar ao RetroBat (B / Esc)", ImVec2(halfW, s(42.0f)))) {
            wantsExit_.store(true);
        }
        ImGui::PopStyleColor();
    }

    ImGui::Spacing();
    if (fonts_.small) ImGui::PushFont(fonts_.small);
    ImGui::TextDisabled("Direcional / analógico navega  •  A inicia  •  Ctrl+M alterna 16:9 / tela cheia ao vivo  •  Ctrl+Q volta ao RetroBat");
    if (fonts_.small) ImGui::PopFont();

    ImGui::EndGroup();
}

}  // namespace sf
