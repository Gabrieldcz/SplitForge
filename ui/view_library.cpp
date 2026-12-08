// Biblioteca: barra lateral, banner do jogo, faixa de ações e detalhe do jogo.
#include "ui/app_ui_internal.hpp"

namespace sf {

using namespace ui_detail;

void SplitForgeApp::draw_sidebar() {
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.086f, 0.098f, 0.118f, 1.0f));  // #16191E
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(s(14.0f), s(14.0f)));
    ImGui::BeginChild("LeftSidebar", ImVec2(s(292.0f), 0.0f), false, ImGuiWindowFlags_NoScrollbar);

    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 sp = ImGui::GetWindowPos();
    const ImVec2 ss = ImGui::GetWindowSize();
    dl->AddLine(ImVec2(sp.x + ss.x - 1.0f, sp.y), ImVec2(sp.x + ss.x - 1.0f, sp.y + ss.y), IM_COL32(38, 44, 54, 255));

    // Bloco da marca
    if (brandLogoTex_.valid()) {
        ImGui::Image(brandLogoTex_.id(), ImVec2(s(30.0f), s(30.0f)));
        ImGui::SameLine(0.0f, s(10.0f));
    }
    ImGui::SetCursorPosY(ImGui::GetCursorPosY() + s(2.0f));
    if (fonts_.heading) ImGui::PushFont(fonts_.heading);
    ImGui::TextColored(ImVec4(0.95f, 0.96f, 0.98f, 1.0f), "SplitForge");
    if (fonts_.heading) ImGui::PopFont();

    ImGui::Spacing();
    ImGui::SetNextItemWidth(-1.0f);
    ImGui::InputTextWithHint("##search", "Buscar jogo…", searchBuf_, sizeof(searchBuf_));

    ImGui::Spacing();
    const float btnH = s(31.0f);
    const float btnW = (ImGui::GetContentRegionAvail().x - s(10.0f)) / 3.0f;
    if (ImGui::Button("+ Jogo", ImVec2(btnW, btnH))) {
        const fs::path exe = browse_exe_dialog();
        if (!exe.empty()) {
            settings_.manualExecutables.push_back(exe);
            {
                const std::string exeLow = to_lower_ascii(wide_to_utf8(exe.wstring()));
                removedManualExesLower_.erase(
                    std::remove(removedManualExesLower_.begin(), removedManualExesLower_.end(), exeLow),
                    removedManualExesLower_.end());
            }
            library_.save_settings(settingsPath_, settings_);
            begin_async_startup(true);
            show_toast("Adicionado: " + wide_to_utf8(exe.filename().wstring()), false, 4500);
        }
    }
    ImGui::SameLine(0.0f, s(5.0f));
    if (ImGui::Button("+ Pasta", ImVec2(btnW, btnH))) {
        const fs::path dir = browse_folder_dialog(L"Escolha uma pasta de jogos (Epic, GOG, jogos avulsos)");
        if (!dir.empty()) {
            settings_.customScanFolders.push_back(dir);
            library_.save_settings(settingsPath_, settings_);
            begin_async_startup(true);
        }
    }
    ImGui::SameLine(0.0f, s(5.0f));
    if (ImGui::Button(startupInProgress_.load() ? "…" : "Atualizar", ImVec2(-1.0f, btnH))) {
        begin_async_startup(true);
    }

    ImGui::Spacing();
    if (fonts_.small) ImGui::PushFont(fonts_.small);
    ImGui::TextDisabled("JOGOS (%zu)", games_.size());
    if (fonts_.small) ImGui::PopFont();
    ImGui::Spacing();

    const float footerReserve = s(152.0f);
    const float listH = std::max(s(140.0f), ImGui::GetContentRegionAvail().y - footerReserve);
    ImGui::BeginChild("LibraryList", ImVec2(0.0f, listH), false);
    ImDrawList* ldl = ImGui::GetWindowDrawList();
    const std::string filterLower = to_lower_ascii(searchBuf_);

    int hideGameIdx = -1;
    int removeManualIdx = -1;

    for (size_t i = 0; i < games_.size(); ++i) {
        const auto& g = games_[i];
        if (!filterLower.empty() && to_lower_ascii(g.name).find(filterLower) == std::string::npos) continue;

        const bool selected = (navView_ == MainNavView::Library && static_cast<int>(i) == selectedGameIdx_);
        const float rowW = ImGui::GetContentRegionAvail().x;
        const float rowH = s(44.0f);
        const ImVec2 p0 = ImGui::GetCursorScreenPos();
        const ImVec2 p1(p0.x + rowW, p0.y + rowH);

        ImGui::PushID(static_cast<int>(i));
        if (ImGui::InvisibleButton("##game_row", ImVec2(rowW, rowH))) {
            select_game(static_cast<int>(i));
        }
        const bool hovered = ImGui::IsItemHovered();
        if (ImGui::BeginPopupContextItem("##game_ctx")) {
            if (ImGui::MenuItem("Abrir pasta do jogo")) {
                ShellExecuteW(nullptr, L"open", g.installDir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            }
            if (g.source == GameSource::Manual) {
                if (ImGui::MenuItem("Remover da lista")) {
                    removeManualIdx = static_cast<int>(i);
                }
            } else {
                if (ImGui::MenuItem("Ocultar da lista")) {
                    hideGameIdx = static_cast<int>(i);
                }
            }
            ImGui::EndPopup();
        }
        ImGui::PopID();

        // Culling da viewport: pula decodificação de ícones e draw calls fora da tela em bibliotecas enormes
        if (!ImGui::IsRectVisible(p0, p1)) continue;

        if (selected) {
            ldl->AddRectFilled(p0, p1, IM_COL32(34, 40, 50, 255), s(6.0f));
            ldl->AddRectFilled(ImVec2(p0.x, p0.y + s(7.0f)), ImVec2(p0.x + s(3.5f), p1.y - s(7.0f)), IM_COL32(228, 123, 46, 255), 2.0f);
        } else if (hovered) {
            ldl->AddRectFilled(p0, p1, IM_COL32(28, 32, 41, 255), s(6.0f));
        }

        const float icoSz = s(26.0f);
        const LoadedTexture ico = get_game_sidebar_icon(g);
        const ImVec2 i0(p0.x + s(11.0f), p0.y + (rowH - icoSz) * 0.5f);
        const ImVec2 i1(i0.x + icoSz, i0.y + icoSz);
        if (ico.valid()) {
            ldl->AddImage(ico.id(), i0, i1);
        } else {
            ldl->AddRectFilled(i0, i1, IM_COL32(42, 48, 60, 255), 4.0f);
            char initCh[2] = {g.name.empty() ? '?' : static_cast<char>(std::toupper(static_cast<unsigned char>(g.name[0]))), '\0'};
            const ImVec2 isz = ImGui::CalcTextSize(initCh);
            ldl->AddText(ImVec2(i0.x + (icoSz - isz.x) * 0.5f, i0.y + (icoSz - isz.y) * 0.5f), IM_COL32(180, 190, 205, 255), initCh);
        }

        const float textMaxX = p1.x - (g.matchedProfileId.empty() ? s(10.0f) : s(22.0f));
        ldl->PushClipRect(ImVec2(i1.x + s(10.0f), p0.y), ImVec2(textMaxX, p1.y), true);
        if (selected && fonts_.bold) ImGui::PushFont(fonts_.bold);
        const float textH = ImGui::GetTextLineHeight();
        ldl->AddText(ImVec2(i1.x + s(10.0f), p0.y + (rowH - textH) * 0.5f),
                     selected ? IM_COL32(246, 248, 252, 255) : IM_COL32(204, 211, 222, 255),
                     g.name.c_str());
        if (selected && fonts_.bold) ImGui::PopFont();
        ldl->PopClipRect();

        if (!g.matchedProfileId.empty()) {
            ldl->AddCircleFilled(ImVec2(p1.x - s(11.0f), p0.y + rowH * 0.5f), s(3.2f), IM_COL32(228, 123, 46, 235));
        }
    }
    ImGui::EndChild();

    if (hideGameIdx >= 0 && hideGameIdx < static_cast<int>(games_.size())) {
        const std::string hidId   = games_[hideGameIdx].id;
        const std::string hidName = games_[hideGameIdx].name;
        if (std::find(settings_.hiddenGameIds.begin(), settings_.hiddenGameIds.end(), hidId) == settings_.hiddenGameIds.end()) {
            settings_.hiddenGameIds.push_back(hidId);
        }
        library_.save_settings(settingsPath_, settings_);
        remove_game_at(hideGameIdx);
        show_toast("Ocultado: " + hidName + " (restaure em Configurações)", false, 5000);
    } else if (removeManualIdx >= 0 && removeManualIdx < static_cast<int>(games_.size())) {
        const std::string rmExeLow = to_lower_ascii(wide_to_utf8(games_[removeManualIdx].executablePath.wstring()));
        const std::string rmName   = games_[removeManualIdx].name;
        settings_.manualExecutables.erase(
            std::remove_if(settings_.manualExecutables.begin(), settings_.manualExecutables.end(),
                           [&](const fs::path& p) {
                               return to_lower_ascii(wide_to_utf8(p.wstring())) == rmExeLow;
                           }),
            settings_.manualExecutables.end());
        removedManualExesLower_.push_back(rmExeLow);
        library_.save_settings(settingsPath_, settings_);
        remove_game_at(removeManualIdx);
        show_toast("Removido: " + rmName, false, 4500);
    }

    // Rodapé de navegação fixo embaixo
    ImGui::Separator();
    ImGui::Spacing();

    auto nav_footer_btn = [&](const char* label, MainNavView view) {
        const bool active = (navView_ == view);
        ImGui::PushStyleColor(ImGuiCol_Button, active ? ImVec4(0.145f, 0.169f, 0.212f, 1.0f) : ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.135f, 0.155f, 0.195f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0, 0, 0, 0));
        ImGui::PushStyleVar(ImGuiStyleVar_ButtonTextAlign, ImVec2(0.04f, 0.5f));
        if (ImGui::Button(label, ImVec2(-1.0f, s(33.0f)))) navView_ = view;
        ImGui::PopStyleVar();
        ImGui::PopStyleColor(3);
    };

    std::string netLabel = "Amigos pela internet";
    if (!settings_.remotePeerIps.empty()) {
        netLabel += " (" + std::to_string(settings_.remotePeerIps.size()) + ")";
    }
    nav_footer_btn(netLabel.c_str(), MainNavView::Network);
    nav_footer_btn("Configurações", MainNavView::Settings);
    nav_footer_btn("Logs", MainNavView::Logs);

    int connectedPads = 0;
    for (const auto& sSlot : xinputSlots_) if (sSlot.connected) ++connectedPads;
    if (fonts_.small) ImGui::PushFont(fonts_.small);
    ImGui::TextDisabled("%d controle(s)  •  %zu monitor(es)%s",
                        connectedPads, monitors_.size(),
                        sessionMgr_.is_running() ? "  •  Em jogo" : "");
    if (fonts_.small) ImGui::PopFont();

    ImGui::EndChild();
    ImGui::PopStyleVar(3);
    ImGui::PopStyleColor();
}

void SplitForgeApp::remove_game_at(int index) {
    if (index < 0 || index >= static_cast<int>(games_.size())) return;
    const int prevSelected = selectedGameIdx_;
    games_.erase(games_.begin() + index);

    const int newSelected = ui_logic::selection_after_removal(prevSelected, index, static_cast<int>(games_.size()));
    if (newSelected < 0) {
        // Lista vazia (ou nada selecionado): descarta perfil e preflight do jogo anterior para o "Jogar" não usar dados velhos
        selectedGameIdx_ = -1;
        activeProfile_   = GameProfile{};
        preflight_       = PreflightReport{};
        ++preflightGen_;  // Ignora um preflight que ainda esteja rodando para o jogo removido
        return;
    }
    if (ui_logic::selection_kept_same_game(prevSelected, index)) {
        // Continua o mesmo jogo, só mudou de posição: perfil (inclusive edições não salvas) e preflight seguem válidos
        selectedGameIdx_ = newSelected;
    } else {
        // O jogo selecionado foi o removido: carrega perfil e preflight do jogo que ficou no lugar
        select_game(newSelected);
    }
}

void SplitForgeApp::draw_hero_banner(const GameEntry& game) {
    const float bannerW = ImGui::GetContentRegionAvail().x;
    const float bannerH = s(206.0f);
    const ImVec2 p0 = ImGui::GetCursorScreenPos();
    const ImVec2 p1(p0.x + bannerW, p0.y + bannerH);
    ImDrawList* dl = ImGui::GetWindowDrawList();

    LoadedTexture heroTex{}, logoTex{};
    if (auto it = artByGameId_.find(game.id); it != artByGameId_.end()) {
        if (!it->second.heroPath.empty()) heroTex = textures_.get_or_load_image(it->second.heroPath, 1280, 720, false);
        if (!it->second.logoPath.empty()) logoTex = textures_.get_or_load_image(it->second.logoPath, 960, 480, false);
    }

    if (heroTex.valid()) {
        draw_image_cover(dl, heroTex, p0, p1);
    } else {
        dl->AddRectFilledMultiColor(
            p0, p1,
            IM_COL32(28, 32, 41, 255), IM_COL32(22, 25, 32, 255),
            IM_COL32(17, 19, 23, 255), IM_COL32(19, 22, 27, 255));
        dl->AddLine(ImVec2(p1.x - s(240.0f), p0.y), ImVec2(p1.x - s(360.0f), p1.y), IM_COL32(228, 123, 46, 38), 2.0f);
        dl->AddLine(ImVec2(p1.x - s(210.0f), p0.y), ImVec2(p1.x - s(330.0f), p1.y), IM_COL32(216, 222, 233, 22), 1.0f);
    }

    const float midY = p0.y + bannerH * 0.42f;
    dl->AddRectFilledMultiColor(
        p0, ImVec2(p1.x, midY),
        IM_COL32(17, 19, 23, 45), IM_COL32(17, 19, 23, 30),
        IM_COL32(17, 19, 23, 125), IM_COL32(17, 19, 23, 105));
    dl->AddRectFilledMultiColor(
        ImVec2(p0.x, midY), p1,
        IM_COL32(17, 19, 23, 125), IM_COL32(17, 19, 23, 105),
        IM_COL32(17, 19, 23, 255), IM_COL32(17, 19, 23, 255));
    dl->AddRectFilledMultiColor(
        p0, ImVec2(p0.x + bannerW * 0.55f, p1.y),
        IM_COL32(17, 19, 23, 130), IM_COL32(17, 19, 23, 0),
        IM_COL32(17, 19, 23, 165), IM_COL32(17, 19, 23, 0));

    const float padX = s(28.0f);
    if (logoTex.valid()) {
        const float maxLogoH = s(92.0f);
        const float maxLogoW = std::min(s(430.0f), bannerW * 0.55f);
        const float aspect   = static_cast<float>(logoTex.width) / static_cast<float>(logoTex.height);
        float drawH = maxLogoH;
        float drawW = drawH * aspect;
        if (drawW > maxLogoW) {
            drawW = maxLogoW;
            drawH = drawW / aspect;
        }
        const ImVec2 lp0(p0.x + padX, p1.y - s(38.0f) - drawH);
        dl->AddImage(logoTex.id(), lp0, ImVec2(lp0.x + drawW, lp0.y + drawH));
    } else {
        float textX = p0.x + padX;
        const LoadedTexture exeIco = get_game_sidebar_icon(game);
        if (exeIco.valid()) {
            const float icoSz = s(48.0f);
            const ImVec2 ip0(textX, p1.y - s(38.0f) - icoSz);
            dl->AddImage(exeIco.id(), ip0, ImVec2(ip0.x + icoSz, ip0.y + icoSz));
            textX += icoSz + s(14.0f);
        }
        if (fonts_.title) ImGui::PushFont(fonts_.title);
        dl->AddText(ImVec2(textX, p1.y - s(78.0f)), IM_COL32(246, 248, 252, 255), game.name.c_str());
        if (fonts_.title) ImGui::PopFont();
    }

    char meta[192]{};
    const char* srcLbl = (game.source == GameSource::Steam)
                             ? "Steam"
                             : (game.source == GameSource::Folder ? "Jogo de fora da Steam" : "Adicionado à mão");
    const char* netLbl = activeProfile_.steamEmu.enableLocalPhotonServer
                             ? "  •  Servidor Photon local"
                             : (activeProfile_.steamEmu.enabled ? "  •  Steam LAN" : "");
    std::snprintf(meta, sizeof(meta), "%s  •  %s%s", srcLbl, game.engineHint.c_str(), netLbl);
    if (fonts_.small) ImGui::PushFont(fonts_.small);
    dl->AddText(ImVec2(p0.x + padX, p1.y - s(26.0f)), IM_COL32(168, 176, 190, 255), meta);
    if (fonts_.small) ImGui::PopFont();

    ImGui::Dummy(ImVec2(bannerW, bannerH));
}

void SplitForgeApp::draw_action_strip(const GameEntry& /*game*/) {
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.082f, 0.094f, 0.114f, 1.0f));  // #15181D
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(s(28.0f), s(13.0f)));
    ImGui::BeginChild("ActionStrip", ImVec2(0.0f, s(70.0f)), false, ImGuiWindowFlags_NoScrollbar);

    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 ap = ImGui::GetWindowPos();
    const ImVec2 as = ImGui::GetWindowSize();
    dl->AddLine(ImVec2(ap.x, ap.y + as.y - 1.0f), ImVec2(ap.x + as.x, ap.y + as.y - 1.0f), IM_COL32(38, 44, 54, 255));

    const bool running = sessionMgr_.is_running();
    const bool blocked = preflight_.hasBlockers();
    const float ctaH = s(42.0f);

    if (!running) {
        ImGui::BeginDisabled(blocked || busyOverlayActive_.load());
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.176f, 0.643f, 0.306f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.224f, 0.725f, 0.365f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.145f, 0.545f, 0.255f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0, 0, 0, 0));
        if (fonts_.bold) ImGui::PushFont(fonts_.bold);
        if (ImGui::Button("Jogar em Tela Dividida", ImVec2(s(236.0f), ctaH))) {
            begin_async_launch();
        }
        if (fonts_.bold) ImGui::PopFont();
        ImGui::PopStyleColor(4);
        ImGui::EndDisabled();
        if (blocked && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
            ImGui::SetTooltip("Resolva os itens em vermelho logo abaixo antes de iniciar.");
        }
    } else {
        // Enquanto a sessão está subindo ou encerrando numa thread, a lista de cópias muda por baixo:
        // os botões que mexem nas janelas ficam desligados até terminar.
        ImGui::BeginDisabled(busyOverlayActive_.load());
        const bool kbmFree = sessionMgr_.is_kbm_unlocked();
        if (kbmFree) {
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.894f, 0.482f, 0.180f, 1.0f));
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.945f, 0.561f, 0.263f, 1.0f));
            ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0, 0, 0, 0));
        }
        if (ImGui::Button(kbmFree ? "Teclado: livre (Ctrl+Home)" : "Teclado (Ctrl+Home)", ImVec2(s(190.0f), ctaH))) {
            sessionMgr_.toggle_kbm_unlock();
        }
        if (kbmFree) ImGui::PopStyleColor(3);
        ImGui::SameLine(0.0f, s(6.0f));
        if (ImGui::Button("16:9 (Ctrl+M)", ImVec2(s(112.0f), ctaH))) {
            sessionMgr_.toggle_menu_aspect_mode();
        }
        ImGui::SameLine(0.0f, s(6.0f));
        const bool isMin = sessionMgr_.is_minimized();
        if (isMin) {
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.20f, 0.48f, 0.80f, 1.0f));
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.26f, 0.56f, 0.88f, 1.0f));
            ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0, 0, 0, 0));
        }
        if (ImGui::Button(isMin ? "Restaurar (Ctrl+Down)" : "Minimizar (Ctrl+Down)", ImVec2(s(164.0f), ctaH))) {
            sessionMgr_.toggle_minimize_all();
        }
        if (isMin) ImGui::PopStyleColor(3);
        ImGui::SameLine(0.0f, s(6.0f));
        if (ImGui::Button("Ajustar (Ctrl+R)", ImVec2(s(124.0f), ctaH))) {
            sessionMgr_.reposition_all();
        }
        ImGui::SameLine(0.0f, s(6.0f));
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.68f, 0.20f, 0.22f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.80f, 0.25f, 0.27f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0, 0, 0, 0));
        if (ImGui::Button("Encerrar (Ctrl+Q)", ImVec2(s(140.0f), ctaH))) {
            begin_async_stop();
        }
        ImGui::PopStyleColor(3);
        ImGui::EndDisabled();
    }

    // Seletor segmentado limpo de quantidade de jogadores (1P..6P em 1 monitor, mais até 12P com vários monitores)
    if (!running) {
        const int maxP = max_allowed_players();
        ImGui::SameLine(0.0f, s(18.0f));
        ImGui::SetCursorPosY(ImGui::GetCursorPosY() + s(4.0f));
        for (int n = 1; n <= kMaxPlayersPerMonitor; ++n) {
            if (n > 1) ImGui::SameLine(0.0f, s(4.0f));
            const bool sel = (playerCount_ == n);
            ImGui::PushStyleColor(ImGuiCol_Button, sel ? ImVec4(0.894f, 0.482f, 0.180f, 1.0f) : ImVec4(0.135f, 0.153f, 0.188f, 1.0f));
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, sel ? ImVec4(0.94f, 0.55f, 0.25f, 1.0f) : ImVec4(0.185f, 0.210f, 0.255f, 1.0f));
            char lbl[8]{};
            std::snprintf(lbl, sizeof(lbl), "%dP", n);
            if (ImGui::Button(lbl, ImVec2(s(36.0f), s(34.0f)))) {
                playerCount_ = n;
                if (inviteOffsetChoice_ < n) inviteOffsetChoice_ = n;
                ensure_monitor_state_valid();
                recompute_slot_rects();
                begin_async_preflight();
            }
            ImGui::PopStyleColor(2);
        }
        if (maxP > kMaxPlayersPerMonitor) {
            ImGui::SameLine(0.0f, s(6.0f));
            if (playerCount_ > kMaxPlayersPerMonitor) {
                if (ImGui::Button("-##pdec", ImVec2(s(26.0f), s(34.0f)))) {
                    playerCount_ = std::max(1, playerCount_ - 1);
                    ensure_monitor_state_valid();
                    recompute_slot_rects();
                    begin_async_preflight();
                }
                ImGui::SameLine(0.0f, s(3.0f));
                ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.894f, 0.482f, 0.180f, 1.0f));
                char bigLbl[12]{};
                std::snprintf(bigLbl, sizeof(bigLbl), "%dP##pcur", playerCount_);
                ImGui::Button(bigLbl, ImVec2(s(42.0f), s(34.0f)));
                ImGui::PopStyleColor();
                ImGui::SameLine(0.0f, s(3.0f));
            }
            ImGui::BeginDisabled(playerCount_ >= maxP);
            if (ImGui::Button("+##pinc", ImVec2(s(28.0f), s(34.0f)))) {
                playerCount_ = std::min(maxP, std::max(playerCount_ + 1, kMaxPlayersPerMonitor + 1));
                if (inviteOffsetChoice_ < playerCount_) inviteOffsetChoice_ = playerCount_;
                ensure_monitor_state_valid();
                recompute_slot_rects();
                begin_async_preflight();
            }
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
                ImGui::SetTooltip("Vários monitores: até %d jogadores (6 por monitor)", maxP);
            }
            ImGui::EndDisabled();
        }
    }

    // Sub-abas sublinhadas e alinhadas à direita (Sessão | Avançado)
    const float tab1W = s(92.0f);
    const float tab2W = s(108.0f);
    const float subTabW = tab1W + tab2W + s(8.0f);
    if (ImGui::GetWindowWidth() > s(760.0f)) {
        ImGui::SameLine(ImGui::GetWindowWidth() - subTabW - s(28.0f));
        auto sub_btn = [&](const char* label, GameSubTab tab, float w) {
            const bool active = (gameSubTab_ == tab);
            const ImVec2 bp = ImGui::GetCursorScreenPos();
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0, 0, 0, 0));
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.14f, 0.16f, 0.20f, 0.6f));
            ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0, 0, 0, 0));
            ImGui::PushStyleColor(ImGuiCol_Text, active ? ImVec4(0.96f, 0.97f, 0.99f, 1.0f) : ImVec4(0.56f, 0.60f, 0.67f, 1.0f));
            if (active && fonts_.bold) ImGui::PushFont(fonts_.bold);
            if (ImGui::Button(label, ImVec2(w, s(38.0f)))) gameSubTab_ = tab;
            if (active && fonts_.bold) ImGui::PopFont();
            ImGui::PopStyleColor(4);
            if (active) {
                dl->AddRectFilled(ImVec2(bp.x + s(8.0f), bp.y + s(35.0f)), ImVec2(bp.x + w - s(8.0f), bp.y + s(38.0f)),
                                  IM_COL32(228, 123, 46, 255), 1.0f);
            }
        };
        sub_btn("Sessão", GameSubTab::Session, tab1W);
        ImGui::SameLine(0.0f, s(8.0f));
        sub_btn("Avançado", GameSubTab::Profile, tab2W);
    }

    ImGui::EndChild();
    ImGui::PopStyleVar(3);
    ImGui::PopStyleColor();
}

void SplitForgeApp::draw_game_detail_view() {
    if (selectedGameIdx_ < 0 || selectedGameIdx_ >= static_cast<int>(games_.size())) {
        ImGui::SetCursorPos(ImVec2(s(40.0f), s(40.0f)));
        ImGui::TextDisabled("Nenhum jogo encontrado. Use \"+ Jogo\" na barra lateral para adicionar qualquer executável.");
        return;
    }

    const auto& game = games_[selectedGameIdx_];
    ImGui::BeginChild("GameDetailScroll", ImVec2(0.0f, 0.0f), false);

    draw_hero_banner(game);
    draw_action_strip(game);
    draw_launch_issues();

    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(s(28.0f), s(20.0f)));
    ImGui::SetCursorPos(ImVec2(s(28.0f), ImGui::GetCursorPosY() + s(20.0f)));
    ImGui::BeginGroup();
    if (gameSubTab_ == GameSubTab::Session) {
        draw_session_workspace();
    } else {
        draw_profile_subtab(game);
    }
    ImGui::EndGroup();
    ImGui::PopStyleVar();

    ImGui::Dummy(ImVec2(0.0f, s(28.0f)));
    ImGui::EndChild();
}

}  // namespace sf
