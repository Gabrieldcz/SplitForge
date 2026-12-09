// Telas de Configurações e de Logs.
#include "ui/app_ui_internal.hpp"

namespace sf {

using namespace ui_detail;

void SplitForgeApp::draw_settings_view() {
    ImGui::BeginChild("SettingsScroll", ImVec2(0.0f, 0.0f), false);
    ImGui::SetCursorPos(ImVec2(s(32.0f), s(26.0f)));
    const float maxW = std::min(s(880.0f), ImGui::GetContentRegionAvail().x - s(64.0f));
    ImGui::BeginChild("SettingsInner", ImVec2(maxW, 0.0f), ImGuiChildFlags_AutoResizeY, ImGuiWindowFlags_NoScrollbar);

    if (fonts_.title) ImGui::PushFont(fonts_.title);
    ImGui::Text("Configurações");
    if (fonts_.title) ImGui::PopFont();
    ImGui::TextDisabled("Salvo neste PC em %s — nada é mudado nas configurações do Windows.",
                        wide_to_utf8(settingsPath_.wstring()).c_str());
    ImGui::Spacing();
    ImGui::Separator();
    ImGui::Spacing();

    bool dirty = false;

    if (fonts_.bold) ImGui::PushFont(fonts_.bold);
    ImGui::Text("Aparência e desempenho");
    if (fonts_.bold) ImGui::PopFont();
    ImGui::Spacing();

    static const int kScaleVals[] = {0, 100, 115, 125, 140, 150};
    static const char* kScaleLabels[] = {
        "Automático (recomendado para 1080p / 1440p / 4K)",
        "100% (padrão)",
        "115% (médio)",
        "125% (grande)",
        "140% (extra grande)",
        "150% (máximo)",
    };
    int curScaleIdx = 0;
    for (int i = 0; i < 6; ++i) {
        if (settings_.uiScalePercent == kScaleVals[i]) { curScaleIdx = i; break; }
    }
    ImGui::SetNextItemWidth(s(380.0f));
    if (ui::Combo("Tamanho da interface", &curScaleIdx, kScaleLabels, 6)) {
        settings_.uiScalePercent = kScaleVals[curScaleIdx];
        dirty = true;
        uiScaleChangeRequested_ = true;  // main.cpp reconstrói fontes e escala antes do próximo quadro
        show_toast("Tamanho da interface aplicado.", false, 3500);
    }

    if (ui::Toggle("Abrir todos os jogos ao mesmo tempo (preparação em paralelo)", &settings_.simultaneousLaunch)) {
        dirty = true;
    }
    if (ui::Toggle("Modo econômico (PC fraco: 0% de GPU parado ou minimizado e no máximo 16 MB de memória de vídeo)",
                        &settings_.lowPowerMode)) {
        dirty = true;
    }
    if (ui::Toggle("Detectar jogos externos automaticamente (Epic, GOG, Ubisoft, Xbox e downloads fora da Steam)",
                        &settings_.autoScanExternalGames)) {
        library_.save_settings(settingsPath_, settings_);
        begin_async_startup(true);
    }

    ImGui::Spacing();
    ImGui::Separator();
    ImGui::Spacing();

    if (fonts_.bold) ImGui::PushFont(fonts_.bold);
    ImGui::Text("Arquivos de multijogador (já vêm com o SplitForge)");
    if (fonts_.bold) ImGui::PopFont();
    {
        const auto rtVal = SteamEmuManager::validate_coldclient_files_cached(settings_.coldClientDir, settings_.goldbergDir,
                                                                           GetTickCount64());
        if (rtVal.ok) {
            ImGui::TextColored(ImVec4(0.32f, 0.85f, 0.50f, 1.0f), "Pronto: %s", rtVal.message.c_str());
        } else {
            ImGui::TextColored(ImVec4(0.95f, 0.38f, 0.38f, 1.0f), "Ausente: %s", rtVal.message.c_str());
        }
        ImGui::TextDisabled("Servidor Photon, ponte de rede local e emulador Steam LAN já vêm prontos — basta copiar a pasta do SplitForge para outro PC.");
    }

    if (ImGui::TreeNode("Usar outros arquivos de multijogador (avançado, opcional)")) {
        ImGui::TextDisabled("Pasta com a steamclient64.dll (deixe o padrão para usar a que vem em runtime\\steam):");
        ImGui::SetNextItemWidth(-s(260.0f));
        if (ImGui::InputText("##coldclient", coldClientPathBuf_, sizeof(coldClientPathBuf_))) {
            settings_.coldClientDir = utf8_to_wide(coldClientPathBuf_);
            dirty = true;
        }
        ImGui::SameLine();
        if (ImGui::Button("Procurar##cc", ImVec2(s(108.0f), 0.0f))) {
            const fs::path dir = browse_folder_dialog(L"Escolha a pasta com a steamclient64.dll");
            if (!dir.empty()) {
                settings_.coldClientDir = dir;
                copy_to_buf(coldClientPathBuf_, sizeof(coldClientPathBuf_), wide_to_utf8(dir.wstring()));
                dirty = true;
            }
        }
        ImGui::SameLine();
        if (ImGui::Button("Usar o que vem junto", ImVec2(-1.0f, 0.0f))) {
            settings_.coldClientDir = GameLibrary::autodetect_coldclient_dir();
            copy_to_buf(coldClientPathBuf_, sizeof(coldClientPathBuf_), wide_to_utf8(settings_.coldClientDir.wstring()));
            dirty = true;
        }

        ImGui::Spacing();
        ImGui::TextDisabled("Pasta alternativa da steam_api64.dll (só se algum jogo usar o modo replace_api):");
        ImGui::SetNextItemWidth(-s(130.0f));
        if (ImGui::InputText("##goldberg", goldbergPathBuf_, sizeof(goldbergPathBuf_))) {
            settings_.goldbergDir = utf8_to_wide(goldbergPathBuf_);
            dirty = true;
        }
        ImGui::SameLine();
        if (ImGui::Button("Procurar##gb", ImVec2(-1.0f, 0.0f))) {
            const fs::path dir = browse_folder_dialog(L"Escolha a pasta alternativa da steam_api64.dll");
            if (!dir.empty()) {
                settings_.goldbergDir = dir;
                copy_to_buf(goldbergPathBuf_, sizeof(goldbergPathBuf_), wide_to_utf8(dir.wstring()));
                dirty = true;
            }
        }
        ImGui::TreePop();
    }

    ImGui::Spacing();
    ImGui::Separator();
    ImGui::Spacing();

    if (fonts_.bold) ImGui::PushFont(fonts_.bold);
    ImGui::Text("Onde ficam as cópias do jogo e os saves");
    if (fonts_.bold) ImGui::PopFont();
    ImGui::TextDisabled("Pasta principal (deixe vazio para usar o mesmo disco do jogo, sem precisar de administrador):");
    ImGui::SetNextItemWidth(-s(130.0f));
    if (ImGui::InputText("##instroot", instanceRootBuf_, sizeof(instanceRootBuf_))) {
        settings_.customInstanceRoot = utf8_to_wide(instanceRootBuf_);
        dirty = true;
    }
    ImGui::SameLine();
    if (ImGui::Button("Procurar##ir", ImVec2(-1.0f, 0.0f))) {
        const fs::path dir = browse_folder_dialog(L"Escolha a pasta principal das cópias do jogo");
        if (!dir.empty()) {
            settings_.customInstanceRoot = dir;
            copy_to_buf(instanceRootBuf_, sizeof(instanceRootBuf_), wide_to_utf8(dir.wstring()));
            dirty = true;
        }
    }

    ImGui::Spacing();
    if (ui::Toggle("Guardar os saves e configurações de cada jogador ao encerrar", &settings_.keepPlayerSaves)) {
        dirty = true;
    }

    ImGui::Spacing();
    ImGui::Separator();
    ImGui::Spacing();

    if (fonts_.bold) ImGui::PushFont(fonts_.bold);
    ImGui::Text("Integração com o RetroBat (console próprio no carrossel)");
    if (fonts_.bold) ImGui::PopFont();
    ImGui::TextDisabled("Cria o sistema \"SplitForge Co-op\" no RetroBat e sincroniza sozinho os jogos compatíveis deste PC.");

    if (detectedRetroBatRoots_.empty()) {
        ImGui::TextDisabled("Nenhum RetroBat encontrado nos discos agora.");
    } else {
        for (size_t ri = 0; ri < detectedRetroBatRoots_.size(); ++ri) {
            const fs::path rbRoot = detectedRetroBatRoots_[ri];
            const std::string rootStr = wide_to_utf8(rbRoot.wstring());
            ImGui::TextColored(ImVec4(0.32f, 0.85f, 0.50f, 1.0f), "RetroBat conectado: %s", rootStr.c_str());
            ImGui::SameLine();
            ImGui::BeginDisabled(retrobatBusy_.load());
            std::string btnLbl = (retrobatBusy_.load() ? "Sincronizando…##rb" : "Instalar / sincronizar no RetroBat##rb") + std::to_string(ri);
            if (ImGui::Button(btnLbl.c_str())) {
                if (retrobatWorker_.joinable()) retrobatWorker_.join();
                retrobatBusy_.store(true);
                const fs::path binDir = exeDir_;
                const AppSettings setCopy = settings_;
                retrobatWorker_ = std::thread([this, rbRoot, binDir, setCopy]() {
                    const auto res = RetroBatSync::install_integration(rbRoot, binDir, setCopy, true);
                    post_toast_from_worker(res.ok
                                               ? ("RetroBat sincronizado em " + wide_to_utf8(rbRoot.wstring()) + " (" +
                                                  std::to_string(res.syncReport.gamesSynced) + " jogos prontos no console SplitForge).")
                                               : ("Não foi possível sincronizar o RetroBat: " + ui_logic::friendly_error_text(res.error)),
                                           !res.ok, 7000);
                    retrobatBusy_.store(false);
                });
            }
            ImGui::EndDisabled();
        }
    }
    if (ImGui::Button("Escolher a pasta do RetroBat…")) {
        const fs::path chosen = browse_folder_dialog(L"Escolha a pasta principal do RetroBat (ex.: E:\\)");
        if (!chosen.empty() && RetroBatSync::is_valid_retrobat_root(chosen)) {
            if (std::find(detectedRetroBatRoots_.begin(), detectedRetroBatRoots_.end(), chosen) == detectedRetroBatRoots_.end()) {
                detectedRetroBatRoots_.push_back(chosen);
            }
            if (std::find(manualRetroBatRoots_.begin(), manualRetroBatRoots_.end(), chosen) == manualRetroBatRoots_.end()) {
                manualRetroBatRoots_.push_back(chosen);
            }
        } else if (!chosen.empty()) {
            show_toast("Essa pasta não tem o RetroBat / EmulationStation.", true, 5000);
        }
    }

    ImGui::Spacing();
    ImGui::Separator();
    ImGui::Spacing();

    if (fonts_.bold) ImGui::PushFont(fonts_.bold);
    ImGui::Text("Atalhos (funcionam só durante a sessão)");
    if (fonts_.bold) ImGui::PopFont();
    ImGui::BulletText("Ctrl+Home — Liberar / bloquear teclado e mouse (para digitar códigos de sala)");
    ImGui::BulletText("Ctrl+Down — Minimizar / restaurar todas as telas do jogo de uma vez");
    ImGui::BulletText("Ctrl+M — Alternar entre 16:9 sem cortes e tela cheia de cada jogador");
    ImGui::BulletText("%s — Reposicionar janelas e reativar foco", format_hotkey_label(settings_.repositionMod, settings_.repositionVk).c_str());
    ImGui::BulletText("Ctrl+T — Ocultar / mostrar a barra de tarefas");
    ImGui::BulletText("%s — Fechar todas as cópias do jogo e restaurar backups", format_hotkey_label(settings_.stopAllMod, settings_.stopAllVk).c_str());

    ImGui::Spacing();
    if (dirty) {
        library_.save_settings(settingsPath_, settings_);
        begin_async_preflight();
    }
    if (ImGui::Button("Atualizar a biblioteca", ImVec2(s(225.0f), s(36.0f)))) {
        begin_async_startup(true);
    }
    if (!settings_.hiddenGameIds.empty()) {
        ImGui::SameLine();
        char restLbl[64]{};
        std::snprintf(restLbl, sizeof(restLbl), "Restaurar jogos ocultos (%zu)", settings_.hiddenGameIds.size());
        if (ImGui::Button(restLbl, ImVec2(s(235.0f), s(36.0f)))) {
            settings_.hiddenGameIds.clear();
            library_.save_settings(settingsPath_, settings_);
            begin_async_startup(true);
        }
    }
    ImGui::SameLine(0.0f, s(10.0f));
    if (ImGui::Button("Recuperar backups pendentes", ImVec2(s(220.0f), s(36.0f)))) {
        const int n = BackupJournal::recover_pending_journals(appDataDir_ / L"backups");
        show_toast("Recuperado(s) " + std::to_string(n) + " backup(s) pendente(s).", false, 5000);
    }
    ImGui::SameLine(0.0f, s(10.0f));
    if (ImGui::Button("Abrir pasta de dados", ImVec2(s(185.0f), s(36.0f)))) {
        ShellExecuteW(nullptr, L"open", appDataDir_.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    }

    ImGui::EndChild();
    ImGui::Dummy(ImVec2(0.0f, s(28.0f)));
    ImGui::EndChild();
}

void SplitForgeApp::draw_logs_view() {
    ImGui::SetCursorPos(ImVec2(s(28.0f), s(24.0f)));
    ImGui::BeginChild("LogsContainer", ImVec2(ImGui::GetContentRegionAvail().x - s(28.0f), ImGui::GetContentRegionAvail().y - s(24.0f)), false);

    if (fonts_.title) ImGui::PushFont(fonts_.title);
    ImGui::Text("Logs e diagnóstico");
    if (fonts_.title) ImGui::PopFont();
    ImGui::TextDisabled("%s", wide_to_utf8(Logger::instance().current_log_file().wstring()).c_str());
    ImGui::Spacing();

    if (ImGui::Button("Abrir pasta de logs", ImVec2(s(175.0f), s(34.0f)))) {
        ShellExecuteW(nullptr, L"open", Logger::instance().logs_root().c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    }
    ImGui::SameLine();
    if (ImGui::Button("Exportar diagnóstico", ImVec2(s(185.0f), s(34.0f)))) {
        std::error_code ec;
        const fs::path bundleDir = appDataDir_ / L"diagnostics" / utf8_to_wide("diag_" + Logger::now_timestamp_compact());
        fs::create_directories(bundleDir, ec);
        const fs::path curLog = Logger::instance().current_log_file();
        if (fs::exists(curLog, ec)) {
            fs::copy_file(curLog, bundleDir / curLog.filename(), fs::copy_options::overwrite_existing, ec);
        }
        // Copia a pasta de logs de hook session_* mais recente, se existir
        fs::path latestSession;
        fs::file_time_type latestTime{};
        for (const auto& e : fs::directory_iterator(Logger::instance().logs_root(), ec)) {
            if (!e.is_directory(ec)) continue;
            const std::string nm = to_lower_ascii(wide_to_utf8(e.path().filename().wstring()));
            if (nm.rfind("session_", 0) == 0) {
                const auto wt = e.last_write_time(ec);
                if (!ec && (latestSession.empty() || wt > latestTime)) {
                    latestSession = e.path();
                    latestTime = wt;
                }
            }
        }
        if (!latestSession.empty()) {
            fs::copy(latestSession, bundleDir / latestSession.filename(),
                     fs::copy_options::recursive | fs::copy_options::overwrite_existing, ec);
        }
        ShellExecuteW(nullptr, L"open", bundleDir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        show_toast("Pacote de diagnóstico exportado!", false, 5000);
    }
    ImGui::SameLine();
    if (ImGui::Button("Limpar", ImVec2(s(110.0f), s(34.0f)))) {
        Logger::instance().clear_memory();
    }
    ImGui::SameLine(0.0f, s(16.0f));
    ui::Toggle("Rolar sozinho", &logAutoScroll_);
    ImGui::SameLine(0.0f, s(16.0f));
    static const char* kLogLevelLabels[] = {"Tudo (depuração)", "Informações e acima", "Avisos e erros", "Somente erros"};
    ImGui::SetNextItemWidth(s(170.0f));
    ui::Combo("##log_min_level", &logMinLevel_, kLogLevelLabels, IM_ARRAYSIZE(kLogLevelLabels));
    logMinLevel_ = std::clamp(logMinLevel_, 0, 3);

    ImGui::Spacing();
    ImGui::PushStyleColor(ImGuiCol_ChildBg, theme::vec(0x0E0F13));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(s(16.0f), s(12.0f)));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(s(8.0f), s(4.0f)));
    ImGui::BeginChild("LogScrollRegion", ImVec2(0.0f, 0.0f), ImGuiChildFlags_Borders | ImGuiChildFlags_AlwaysUseWindowPadding,
                      ImGuiWindowFlags_HorizontalScrollbar);
    ImGui::PopStyleVar(2);
    const bool novos = Logger::instance().snapshot_if_changed(logRevision_, logCache_);
    if (novos || logShownLevel_ != logMinLevel_) {
        logShownLevel_ = logMinLevel_;
        logFiltered_.clear();
        for (const auto& e : logCache_) {
            if (static_cast<int>(e.level) >= logMinLevel_) logFiltered_.push_back(e);
        }
    }
    // Só desenha as linhas visíveis
    ImGuiListClipper clipper;
    clipper.Begin(static_cast<int>(logFiltered_.size()));
    while (clipper.Step()) {
        for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) {
            const auto& e = logFiltered_[static_cast<size_t>(i)];
            ImVec4 col(0.80f, 0.84f, 0.89f, 1.0f);
            if (e.level == LogLevel::Warn)  col = ImVec4(0.95f, 0.78f, 0.34f, 1.0f);
            if (e.level == LogLevel::Error) col = ImVec4(0.95f, 0.42f, 0.42f, 1.0f);
            if (e.level == LogLevel::Debug) col = ImVec4(0.54f, 0.58f, 0.65f, 1.0f);
            ImGui::TextColored(col, "[%s] [%s] %s", e.timestamp.c_str(), e.category.c_str(), e.message.c_str());
        }
    }
    if (logAutoScroll_ && ImGui::GetScrollY() >= ImGui::GetScrollMaxY()) {
        ImGui::SetScrollHereY(1.0f);
    }
    ImGui::EndChild();
    ImGui::PopStyleColor();

    ImGui::EndChild();
}

}  // namespace sf
