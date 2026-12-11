// Biblioteca: barra lateral, banner do jogo, faixa de ações e detalhe do jogo.
#include "ui/app_ui_internal.hpp"

namespace sf {

using namespace ui_detail;

void SplitForgeApp::draw_sidebar() {
    ImGui::PushStyleColor(ImGuiCol_ChildBg, theme::vec(theme::kBg1));
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(s(14.0f), s(16.0f)));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(s(8.0f), s(10.0f)));
    ImGui::BeginChild("LeftSidebar", ImVec2(s(300.0f), 0.0f), ImGuiChildFlags_AlwaysUseWindowPadding, ImGuiWindowFlags_NoScrollbar);

    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 sp = ImGui::GetWindowPos();
    const ImVec2 ss = ImGui::GetWindowSize();
    dl->AddLine(ImVec2(sp.x + ss.x - 1.0f, sp.y), ImVec2(sp.x + ss.x - 1.0f, sp.y + ss.y), theme::rgb(theme::kBorder));

    // Busca com a lupa dentro do campo
    {
        const ImVec2 sp0 = ImGui::GetCursorScreenPos();
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(s(36.0f), s(9.0f)));
        ImGui::PushStyleColor(ImGuiCol_FrameBg, theme::vec(theme::kSurface));
        ImGui::SetNextItemWidth(-1.0f);
        ImGui::InputTextWithHint("##search", "Buscar na biblioteca", searchBuf_, sizeof(searchBuf_));
        ImGui::PopStyleColor();
        ImGui::PopStyleVar();
        const float fh = ImGui::GetItemRectSize().y;
        const ImVec2 is = ImGui::CalcTextSize(theme::icon::Search);
        dl->AddText(ImVec2(sp0.x + s(13.0f), sp0.y + (fh - is.y) * 0.5f), theme::rgb(theme::kText3), theme::icon::Search);
    }

    // Adicionar jogo / pasta / atualizar
    const float btnH = s(34.0f);
    const float refreshW = btnH;
    const float btnW = (ImGui::GetContentRegionAvail().x - refreshW - s(16.0f)) * 0.5f;
    if (ui::Button("Jogo", ui::ButtonKind::Secondary, ImVec2(btnW, btnH), theme::icon::Add)) {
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
    if (ImGui::IsItemHovered()) ui::HoverHint("Adicionar um executável de jogo que não apareceu na lista");
    ImGui::SameLine(0.0f, s(8.0f));
    if (ui::Button("Pasta", ui::ButtonKind::Secondary, ImVec2(btnW, btnH), theme::icon::Folder)) {
        const fs::path dir = browse_folder_dialog(L"Escolha uma pasta de jogos (Epic, GOG, jogos avulsos)");
        if (!dir.empty()) {
            settings_.customScanFolders.push_back(dir);
            library_.save_settings(settingsPath_, settings_);
            begin_async_startup(true);
        }
    }
    if (ImGui::IsItemHovered()) ui::HoverHint("Procurar jogos dentro de uma pasta (Epic, GOG, jogos avulsos)");
    ImGui::SameLine(0.0f, s(8.0f));
    ImGui::BeginDisabled(startupInProgress_.load());
    if (ui::IconButton("refresh", theme::icon::Refresh, ImVec2(refreshW, btnH),
                       startupInProgress_.load() ? "Procurando jogos…" : "Procurar jogos de novo")) {
        begin_async_startup(true);
    }
    ImGui::EndDisabled();

    // Cabeçalho da lista
    ImGui::Dummy(ImVec2(0.0f, s(2.0f)));
    {
        if (fonts_.small) ImGui::PushFont(fonts_.small);
        const ImVec2 c = ImGui::GetCursorScreenPos();
        const float w = ImGui::GetContentRegionAvail().x;
        dl->AddText(ImVec2(c.x + s(4.0f), c.y), theme::rgb(theme::kText3), "BIBLIOTECA");
        char cnt[16]{};
        std::snprintf(cnt, sizeof(cnt), "%zu", games_.size());
        const ImVec2 cs = ImGui::CalcTextSize(cnt);
        dl->AddText(ImVec2(c.x + w - cs.x - s(4.0f), c.y), theme::rgb(theme::kText3), cnt);
        ImGui::Dummy(ImVec2(w, ImGui::GetTextLineHeight()));
        if (fonts_.small) ImGui::PopFont();
    }

    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0.0f, s(2.0f)));
    ImGui::PushStyleVar(ImGuiStyleVar_ScrollbarSize, s(6.0f));
    ImGui::BeginChild("LibraryList", ImVec2(0.0f, 0.0f), false);
    ImDrawList* ldl = ImGui::GetWindowDrawList();
    const std::string filterLower = to_lower_ascii(searchBuf_);

    int hideGameIdx = -1;
    int removeManualIdx = -1;
    int shown = 0;

    for (size_t i = 0; i < games_.size(); ++i) {
        const auto& g = games_[i];
        if (!filterLower.empty() && to_lower_ascii(g.name).find(filterLower) == std::string::npos) continue;
        ++shown;

        const bool selected = (navView_ == MainNavView::Library && static_cast<int>(i) == selectedGameIdx_);
        const float rowW = ImGui::GetContentRegionAvail().x;
        const float rowH = s(54.0f);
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
            ldl->AddRectFilled(p0, p1, theme::rgb(theme::kSurface3), s(10.0f));
            ldl->AddRectFilled(ImVec2(p0.x, p0.y + s(14.0f)), ImVec2(p0.x + s(3.0f), p1.y - s(14.0f)), theme::rgb(theme::kAccent), s(2.0f));
        } else if (hovered) {
            ldl->AddRectFilled(p0, p1, theme::rgb(theme::kSurface2), s(10.0f));
        }

        const float icoSz = s(34.0f);
        const LoadedTexture ico = get_game_sidebar_icon(g);
        const ImVec2 i0(p0.x + s(12.0f), p0.y + (rowH - icoSz) * 0.5f);
        const ImVec2 i1(i0.x + icoSz, i0.y + icoSz);
        ldl->AddRectFilled(i0, i1, theme::rgb(theme::kSurface2), s(8.0f));
        if (ico.valid()) {
            const float inset = s(3.0f);
            ldl->AddImageRounded(ico.id(), ImVec2(i0.x + inset, i0.y + inset), ImVec2(i1.x - inset, i1.y - inset),
                                 ImVec2(0, 0), ImVec2(1, 1), IM_COL32_WHITE, s(6.0f));
        } else {
            char initCh[2] = {g.name.empty() ? '?' : static_cast<char>(std::toupper(static_cast<unsigned char>(g.name[0]))), '\0'};
            if (fonts_.bold) ImGui::PushFont(fonts_.bold);
            const ImVec2 isz = ImGui::CalcTextSize(initCh);
            ldl->AddText(ImVec2(i0.x + (icoSz - isz.x) * 0.5f, i0.y + (icoSz - isz.y) * 0.5f), theme::rgb(theme::kText2), initCh);
            if (fonts_.bold) ImGui::PopFont();
        }

        const float tx = i1.x + s(12.0f);
        const float textMaxX = p1.x - s(12.0f);
        const char* srcLbl = (g.source == GameSource::Steam) ? "Steam"
                             : (g.source == GameSource::Folder ? "Fora da Steam" : "Adicionado à mão");
        ldl->PushClipRect(ImVec2(tx, p0.y), ImVec2(textMaxX, p1.y), true);
        if (selected && fonts_.bold) ImGui::PushFont(fonts_.bold);
        const float nameH = ImGui::GetTextLineHeight();
        ldl->AddText(ImVec2(tx, p0.y + rowH * 0.5f - nameH + s(1.0f)),
                     selected ? theme::rgb(theme::kText) : theme::rgb(0xD5D9E0), g.name.c_str());
        if (selected && fonts_.bold) ImGui::PopFont();
        if (fonts_.small) ImGui::PushFont(fonts_.small);
        std::string sub = srcLbl;
        if (!g.matchedProfileId.empty()) sub += "  •  Perfil pronto";
        ldl->AddText(ImVec2(tx, p0.y + rowH * 0.5f + s(2.0f)), theme::rgb(theme::kText3), sub.c_str());
        if (fonts_.small) ImGui::PopFont();
        ldl->PopClipRect();
    }
    if (shown == 0) {
        ImGui::Dummy(ImVec2(0.0f, s(12.0f)));
        ImGui::PushStyleColor(ImGuiCol_Text, theme::vec(theme::kText3));
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextUnformatted(games_.empty() ? "Nenhum jogo encontrado ainda. Use \"Jogo\" ou \"Pasta\" para adicionar."
                                              : "Nenhum jogo com esse nome.");
        ImGui::PopTextWrapPos();
        ImGui::PopStyleColor();
    }
    ImGui::EndChild();
    ImGui::PopStyleVar(2);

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

    ImGui::EndChild();
    ImGui::PopStyleVar(4);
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
    const float bannerH = s(250.0f);
    const ImVec2 p0 = ImGui::GetCursorScreenPos();
    const ImVec2 p1(p0.x + bannerW, p0.y + bannerH);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImU32 bg     = theme::rgb(theme::kBg0);
    const ImU32 bgA0   = theme::rgb(theme::kBg0, 0);
    auto bgA = [](unsigned a) { return theme::rgb(theme::kBg0, a); };

    LoadedTexture heroTex{}, logoTex{};
    if (auto it = artByGameId_.find(game.id); it != artByGameId_.end()) {
        if (!it->second.heroPath.empty()) heroTex = textures_.get_or_load_image(it->second.heroPath, 1280, 720, false);
        if (!it->second.logoPath.empty()) logoTex = textures_.get_or_load_image(it->second.logoPath, 960, 480, false);
    }

    if (heroTex.valid()) {
        draw_image_cover(dl, heroTex, p0, p1);
    } else {
        // Sem arte: fundo grafite com um brilho cobre discreto no canto
        dl->AddRectFilled(p0, p1, theme::rgb(0x111318));
        const ImVec2 glow(p1.x - bannerW * 0.22f, p0.y + bannerH * 0.15f);
        for (int i = 12; i >= 1; --i) {
            dl->AddCircleFilled(glow, s(30.0f) * static_cast<float>(i), theme::rgb(theme::kAccent, 4), 64);
        }
    }

    // Esmaece a arte para o fundo: embaixo (onde fica o título) e à esquerda (leitura do texto)
    const float fadeY = p0.y + bannerH * 0.35f;
    dl->AddRectFilledMultiColor(p0, ImVec2(p1.x, fadeY), bgA(40), bgA(40), bgA(110), bgA(110));
    dl->AddRectFilledMultiColor(ImVec2(p0.x, fadeY), p1, bgA(110), bgA(110), bg, bg);
    dl->AddRectFilledMultiColor(p0, ImVec2(p0.x + bannerW * 0.6f, p1.y), bgA(170), bgA0, bgA0, bgA(170));

    const float padX = s(32.0f);
    const float baseY = p1.y - s(52.0f);
    if (logoTex.valid()) {
        const float maxLogoH = s(100.0f);
        const float maxLogoW = std::min(s(440.0f), bannerW * 0.55f);
        const float aspect   = static_cast<float>(logoTex.width) / static_cast<float>(logoTex.height);
        float drawH = maxLogoH;
        float drawW = drawH * aspect;
        if (drawW > maxLogoW) {
            drawW = maxLogoW;
            drawH = drawW / aspect;
        }
        const ImVec2 lp0(p0.x + padX, baseY - drawH);
        dl->AddImage(logoTex.id(), lp0, ImVec2(lp0.x + drawW, lp0.y + drawH));
    } else {
        float textX = p0.x + padX;
        const LoadedTexture exeIco = get_game_sidebar_icon(game);
        const float icoSz = s(56.0f);
        if (exeIco.valid()) {
            const ImVec2 ip0(textX, baseY - icoSz);
            dl->AddRectFilled(ip0, ImVec2(ip0.x + icoSz, ip0.y + icoSz), theme::rgb(theme::kSurface2, 220), s(12.0f));
            const float in = s(8.0f);
            dl->AddImage(exeIco.id(), ImVec2(ip0.x + in, ip0.y + in), ImVec2(ip0.x + icoSz - in, ip0.y + icoSz - in));
            textX += icoSz + s(16.0f);
        }
        if (fonts_.title) ImGui::PushFont(fonts_.title);
        const float th = ImGui::GetTextLineHeight();
        dl->PushClipRect(ImVec2(textX, p0.y), ImVec2(p1.x - padX, p1.y), true);
        dl->AddText(ImVec2(textX, baseY - (exeIco.valid() ? (icoSz + th) * 0.5f : th)), theme::rgb(theme::kText), game.name.c_str());
        dl->PopClipRect();
        if (fonts_.title) ImGui::PopFont();
    }

    // Etiquetas: loja, motor do jogo e modo de rede
    ImGui::SetCursorScreenPos(ImVec2(p0.x + padX, p1.y - s(38.0f)));
    const char* srcLbl = (game.source == GameSource::Steam)
                             ? "Steam"
                             : (game.source == GameSource::Folder ? "Fora da Steam" : "Adicionado à mão");
    ui::Chip(srcLbl, theme::rgb(0xB8C0CC), fonts_.small);
    if (!game.engineHint.empty()) {
        ImGui::SameLine(0.0f, s(6.0f));
        const std::string engineLbl = engine_display_name(game.engineHint);
        ui::Chip(engineLbl.c_str(), theme::rgb(0xB8C0CC), fonts_.small);
    }
    if (activeProfile_.steamEmu.enableLocalPhotonServer) {
        ImGui::SameLine(0.0f, s(6.0f));
        ui::Chip("Servidor Photon local", theme::rgb(theme::kInfo), fonts_.small);
    } else if (activeProfile_.steamEmu.enabled) {
        ImGui::SameLine(0.0f, s(6.0f));
        ui::Chip("Steam LAN", theme::rgb(theme::kInfo), fonts_.small);
    }
    if (!game.matchedProfileId.empty()) {
        ImGui::SameLine(0.0f, s(6.0f));
        ui::Chip("Perfil pronto", theme::rgb(theme::kAccent), fonts_.small);
    }

    ImGui::SetCursorScreenPos(p0);
    ImGui::Dummy(ImVec2(bannerW, bannerH));
}

void SplitForgeApp::draw_action_strip(const GameEntry& /*game*/) {
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0, 0, 0, 0));
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(s(32.0f), s(12.0f)));
    ImGui::BeginChild("ActionStrip", ImVec2(0.0f, s(72.0f)), ImGuiChildFlags_AlwaysUseWindowPadding, ImGuiWindowFlags_NoScrollbar);

    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 ap = ImGui::GetWindowPos();
    const ImVec2 as = ImGui::GetWindowSize();
    dl->AddLine(ImVec2(ap.x + s(32.0f), ap.y + as.y - 1.0f), ImVec2(ap.x + as.x - s(32.0f), ap.y + as.y - 1.0f), theme::rgb(theme::kBorder));

    const bool running = sessionMgr_.is_running();
    const bool blocked = preflight_.hasBlockers();
    const float ctaH = s(44.0f);
    const float rowY = ImGui::GetCursorPosY();

    if (!running) {
        ImGui::BeginDisabled(blocked || busyOverlayActive_.load());
        if (fonts_.bold) ImGui::PushFont(fonts_.bold);
        if (ui::Button("Jogar em tela dividida", ui::ButtonKind::Primary, ImVec2(s(250.0f), ctaH), theme::icon::Play)) {
            begin_async_launch();
        }
        if (fonts_.bold) ImGui::PopFont();
        ImGui::EndDisabled();
        if (blocked && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
            ui::HoverHint("Resolva os avisos em vermelho logo abaixo antes de iniciar.");
        }
    } else {
        // Enquanto a sessão está subindo ou encerrando numa thread, a lista de cópias muda por baixo:
        // os botões que mexem nas janelas ficam desligados até terminar.
        ImGui::BeginDisabled(busyOverlayActive_.load());
        const bool kbmFree = sessionMgr_.is_kbm_unlocked();
        if (ui::Button(kbmFree ? "Teclado livre" : "Teclado", kbmFree ? ui::ButtonKind::Primary : ui::ButtonKind::Secondary,
                       ImVec2(s(150.0f), ctaH), theme::icon::Keyboard)) {
            sessionMgr_.toggle_kbm_unlock();
        }
        if (ImGui::IsItemHovered()) ui::HoverHint("Liberar o teclado e o mouse para a janela em foco (Ctrl+Home)");
        ImGui::SameLine(0.0f, s(8.0f));
        if (ui::Button("16:9", ui::ButtonKind::Secondary, ImVec2(s(92.0f), ctaH), theme::icon::Monitor)) {
            sessionMgr_.toggle_menu_aspect_mode();
        }
        if (ImGui::IsItemHovered()) ui::HoverHint("Alternar a proporção 16:9 nos menus (Ctrl+M)");
        ImGui::SameLine(0.0f, s(8.0f));
        const bool isMin = sessionMgr_.is_minimized();
        if (ui::Button(isMin ? "Restaurar" : "Minimizar", isMin ? ui::ButtonKind::Primary : ui::ButtonKind::Secondary,
                       ImVec2(s(130.0f), ctaH), isMin ? theme::icon::Maximize : theme::icon::Minimize)) {
            sessionMgr_.toggle_minimize_all();
        }
        if (ImGui::IsItemHovered()) ui::HoverHint("Minimizar ou trazer de volta todas as janelas dos jogos (Ctrl+Down)");
        ImGui::SameLine(0.0f, s(8.0f));
        if (ui::Button("Ajustar", ui::ButtonKind::Secondary, ImVec2(s(112.0f), ctaH), theme::icon::Fit)) {
            sessionMgr_.reposition_all();
        }
        if (ImGui::IsItemHovered()) ui::HoverHint("Recolocar cada janela no seu pedaço da tela (Ctrl+R)");
        ImGui::SameLine(0.0f, s(8.0f));
        if (ui::Button("Encerrar", ui::ButtonKind::Danger, ImVec2(s(120.0f), ctaH), theme::icon::Stop)) {
            begin_async_stop();
        }
        if (ImGui::IsItemHovered()) ui::HoverHint("Fechar todos os jogos desta sessão (Ctrl+Q)");
        ImGui::EndDisabled();
    }

    // Quantidade de jogadores (1 a 6 num monitor; com vários monitores, + e - vão até 12)
    if (!running) {
        const int maxP = max_allowed_players();
        ImGui::SameLine(0.0f, s(20.0f));
        const float segH = s(38.0f);
        ImGui::SetCursorPosY(rowY + (ctaH - segH) * 0.5f);
        static const char* const kPlayerLbls[kMaxPlayersPerMonitor] = {"1P", "2P", "3P", "4P", "5P", "6P"};
        const int sel = playerCount_ <= kMaxPlayersPerMonitor ? playerCount_ - 1 : -1;
        const int clicked = ui::Segmented("players", kPlayerLbls, kMaxPlayersPerMonitor, sel, s(40.0f), segH);
        if (clicked >= 0 && clicked + 1 != playerCount_) {
            playerCount_ = clicked + 1;
            if (inviteOffsetChoice_ < playerCount_) inviteOffsetChoice_ = playerCount_;
            ensure_monitor_state_valid();
            recompute_slot_rects();
            begin_async_preflight();
        }
        if (maxP > kMaxPlayersPerMonitor) {
            ImGui::SameLine(0.0f, s(8.0f));
            ImGui::SetCursorPosY(rowY + (ctaH - segH) * 0.5f);
            if (playerCount_ > kMaxPlayersPerMonitor) {
                if (ui::Button("-##pdec", ui::ButtonKind::Secondary, ImVec2(segH, segH))) {
                    playerCount_ = std::max(1, playerCount_ - 1);
                    ensure_monitor_state_valid();
                    recompute_slot_rects();
                    begin_async_preflight();
                }
                ImGui::SameLine(0.0f, s(4.0f));
                char bigLbl[16]{};
                std::snprintf(bigLbl, sizeof(bigLbl), "%dP##pcur", playerCount_);
                ui::Button(bigLbl, ui::ButtonKind::Primary, ImVec2(s(48.0f), segH));
                ImGui::SameLine(0.0f, s(4.0f));
            }
            ImGui::BeginDisabled(playerCount_ >= maxP);
            if (ui::Button("+##pinc", ui::ButtonKind::Secondary, ImVec2(segH, segH))) {
                playerCount_ = std::min(maxP, std::max(playerCount_ + 1, kMaxPlayersPerMonitor + 1));
                if (inviteOffsetChoice_ < playerCount_) inviteOffsetChoice_ = playerCount_;
                ensure_monitor_state_valid();
                recompute_slot_rects();
                begin_async_preflight();
            }
            ImGui::EndDisabled();
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
                char hint[96]{};
                std::snprintf(hint, sizeof(hint), "Vários monitores: até %d jogadores (6 por monitor)", maxP);
                ui::HoverHint(hint);
            }
        }
    }

    // Sessão | Avançado, à direita
    const float segItemW = s(104.0f);
    const float segW = segItemW * 2.0f + s(6.0f);
    if (ImGui::GetWindowWidth() > s(820.0f)) {
        const float segH = s(38.0f);
        ImGui::SameLine(ImGui::GetWindowWidth() - segW - s(32.0f));
        ImGui::SetCursorPosY(rowY + (ctaH - segH) * 0.5f);
        static const char* const kSubLbls[2] = {"Sessão", "Avançado"};
        const int cur = (gameSubTab_ == GameSubTab::Session) ? 0 : 1;
        const int c = ui::Segmented("subtabs", kSubLbls, 2, cur, segItemW, segH);
        if (c == 0) gameSubTab_ = GameSubTab::Session;
        if (c == 1) gameSubTab_ = GameSubTab::Profile;
    }

    ImGui::EndChild();
    ImGui::PopStyleVar(3);
    ImGui::PopStyleColor();
}

void SplitForgeApp::draw_game_detail_view() {
    if (selectedGameIdx_ < 0 || selectedGameIdx_ >= static_cast<int>(games_.size())) {
        // Biblioteca vazia: estado vazio centralizado com o próximo passo
        const ImVec2 avail = ImGui::GetContentRegionAvail();
        const ImVec2 o = ImGui::GetCursorScreenPos();
        ImDrawList* dl = ImGui::GetWindowDrawList();
        const ImVec2 c(o.x + avail.x * 0.5f, o.y + avail.y * 0.42f);
        dl->AddCircleFilled(c, s(34.0f), theme::rgb(theme::kSurface2), 48);
        if (fonts_.title) ImGui::PushFont(fonts_.title);
        const ImVec2 gs = ImGui::CalcTextSize(theme::icon::Gamepad);
        dl->AddText(ImVec2(c.x - gs.x * 0.5f, c.y - gs.y * 0.5f), theme::rgb(theme::kText2), theme::icon::Gamepad);
        if (fonts_.title) ImGui::PopFont();
        if (fonts_.heading) ImGui::PushFont(fonts_.heading);
        const char* t1 = "Nenhum jogo na biblioteca";
        const ImVec2 s1 = ImGui::CalcTextSize(t1);
        dl->AddText(ImVec2(c.x - s1.x * 0.5f, c.y + s(52.0f)), theme::rgb(theme::kText), t1);
        if (fonts_.heading) ImGui::PopFont();
        const char* t2 = "Use \"Jogo\" ou \"Pasta\" na barra lateral para adicionar qualquer executável.";
        const ImVec2 s2 = ImGui::CalcTextSize(t2);
        dl->AddText(ImVec2(c.x - s2.x * 0.5f, c.y + s(84.0f)), theme::rgb(theme::kText2), t2);
        return;
    }

    const auto& game = games_[selectedGameIdx_];
    ImGui::BeginChild("GameDetailScroll", ImVec2(0.0f, 0.0f), false);

    draw_hero_banner(game);
    draw_action_strip(game);
    draw_launch_issues();

    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(s(32.0f), s(20.0f)));
    ImGui::SetCursorPos(ImVec2(s(32.0f), ImGui::GetCursorPosY() + s(22.0f)));
    ImGui::BeginGroup();
    if (gameSubTab_ == GameSubTab::Session) {
        draw_session_workspace();
    } else {
        draw_profile_subtab(game);
    }
    ImGui::EndGroup();
    ImGui::PopStyleVar();

    ImGui::Dummy(ImVec2(0.0f, s(32.0f)));
    ImGui::EndChild();
}

}  // namespace sf
