// Núcleo do SplitForgeApp: ciclo de vida, hotkeys, controles, monitores, quadro raiz, splash e overlay de tarefa.
#include "ui/app_ui_internal.hpp"

namespace sf {

using namespace ui_detail;

SplitForgeApp::~SplitForgeApp() {
    if (artFetchThread_.joinable()) artFetchThread_.join();
    if (directNetThread_.joinable()) directNetThread_.join();
    directTunnel_.stop();
    if (startupThread_.joinable()) startupThread_.join();
    if (preflightThread_.joinable()) preflightThread_.join();
    if (sessionWorker_.joinable()) sessionWorker_.join();
    if (retrobatWorker_.joinable()) retrobatWorker_.join();
}

bool SplitForgeApp::init(HWND hostHwnd,
                         ID3D11Device* d3dDevice,
                         const UiFonts& fonts,
                         float uiScale,
                         const RetroBatLaunchRequest& retrobatReq) {
    hostHwnd_     = hostHwnd;
    d3dDevice_    = d3dDevice;
    fonts_        = fonts;
    uiScale_      = ui_logic::clamp_ui_scale(uiScale);
    exeDir_       = get_exe_dir();
    appDataDir_   = Logger::default_app_data_root();
    settingsPath_ = appDataDir_ / L"settings.json";
    hookDllPath_  = exeDir_ / L"splitforge_hook64.dll";
    sessionMgr_.set_direct_tunnel(&directTunnel_);
    retrobatReq_  = retrobatReq;

    if (retrobatReq_.active && retrobatReq_.entry.action == "launch_game") {
        const std::string m = to_lower_ascii(retrobatReq_.mode);
        if (m == "2p_auto" || m == "3p_auto" || m == "4p_auto" || m == "5p_auto" || m == "6p_auto") {
            playerCount_                  = (m[0] - '0');
            layoutPreset_                 = LayoutPreset::TwoHorizontal;
            retrobatQuickMode_            = true;
            retrobatAutoLaunchPending_    = true;
            retrobatAutoExitAfterSession_ = true;
        } else if (m != "gui") {
            retrobatQuickMode_            = true;
            retrobatAutoExitAfterSession_ = true;
        }
    }

    Logger::instance().init(appDataDir_ / L"logs");
    Logger::instance().info("App", "SplitForge iniciando (inicialização rápida com cache, escala=" +
                                       std::to_string(static_cast<int>(std::round(uiScale_ * 100.0f))) + "%" +
                                       (retrobatReq_.active ? (", modo RetroBat=" + retrobatReq_.mode) : "") + ").");

    textures_.init(d3dDevice_);
    load_brand_logo();
    lastActivityTick_ = GetTickCount64();

    DeviceManager::register_host_raw_input(hostHwnd_);

    playerSlots_.resize(kMaxTotalPlayers);
    for (int i = 0; i < kMaxTotalPlayers; ++i) {
        playerSlots_[i].playerIndex  = i;
        playerSlots_[i].monitorIndex = 0;
        playerSlots_[i].nickname     = "Player" + std::to_string(i + 1);
        playerSlots_[i].xinputSlot   = (i < 4) ? i : kInputSlotHidOnly;
    }

    // Joga TODAS as varreduras pesadas de inicialização para fora da thread de UI para o Frame #1 renderizar na hora!
    begin_async_startup(false);
    return true;
}

void SplitForgeApp::on_ui_scale_changed(const UiFonts& fonts, float uiScale) {
    fonts_   = fonts;
    uiScale_ = ui_logic::clamp_ui_scale(uiScale);
    lastActivityTick_ = GetTickCount64();
    Logger::instance().info("App", "Escala da interface agora em " +
                                       std::to_string(static_cast<int>(std::round(uiScale_ * 100.0f))) + "%.");
}

bool SplitForgeApp::consume_ui_scale_change(int* outUiScalePercent) {
    if (!uiScaleChangeRequested_) return false;
    uiScaleChangeRequested_ = false;
    if (outUiScalePercent) *outUiScalePercent = settings_.uiScalePercent;
    return true;
}

void SplitForgeApp::load_brand_logo() {
    brandLogoTex_ = textures_.get_or_load_image(exeDir_ / L"assets" / L"splitforge_logo.png", 128, 128, true);
    if (!brandLogoTex_.valid()) {
        brandLogoTex_ = textures_.get_or_load_image(exeDir_.parent_path() / L"assets" / L"splitforge_logo.png", 128, 128, true);
    }
}

void SplitForgeApp::on_device_lost() {
    // Chamado ANTES de destruir o device antigo: solta todas as texturas (inclusive capas e ícones em cache),
    // que pertencem a ele. Elas são recarregadas sob demanda no device novo.
    brandLogoTex_ = LoadedTexture{};
    textures_.shutdown();
    d3dDevice_ = nullptr;
}

void SplitForgeApp::on_device_reset(ID3D11Device* newDevice) {
    d3dDevice_ = newDevice;
    textures_.init(d3dDevice_);
    load_brand_logo();
    lastActivityTick_ = GetTickCount64();
    Logger::instance().warn("App", "Dispositivo gráfico recriado depois de perda do driver (TDR); texturas recarregadas.");
}

void SplitForgeApp::shutdown() {
    stopRequested_.store(true);
    if (retrobatWorker_.joinable()) retrobatWorker_.join();
    if (artFetchThread_.joinable()) artFetchThread_.join();
    // Normalmente begin_close() já encerrou a rede em segundo plano e este join é imediato. Se o tempo
    // estourou, main.cpp já escondeu a janela antes de chegar aqui, então a espera não parece travamento.
    if (directNetThread_.joinable()) directNetThread_.join();
    directTunnel_.stop();
    if (startupThread_.joinable()) startupThread_.join();
    if (preflightThread_.joinable()) preflightThread_.join();
    if (sessionWorker_.joinable()) sessionWorker_.join();
    if (sessionMgr_.is_running()) {
        sessionMgr_.detach_ui_thread_hooks(hostHwnd_);
        sessionMgr_.stop_session();
    }
    if (startupComplete_.load()) {
        library_.save_settings(settingsPath_, settings_);
    }
    textures_.shutdown();
    Logger::instance().info("App", "SplitForge fechado corretamente.");
}

void SplitForgeApp::on_hotkey(int hotkeyId) {
    // Atalhos mexem nas cópias; durante a subida/encerramento elas estão sendo montadas/desmontadas em outra thread
    if (busyOverlayActive_.load()) return;
    if (hotkeyId == WindowManager::kHotkeyRepositionId) {
        sessionMgr_.reposition_all();
        show_toast("Telas reposicionadas e foco reativado.", false, 4000);
    } else if (hotkeyId == WindowManager::kHotkeyToggleTopmostId) {
        sessionMgr_.toggle_topmost();
        show_toast(std::string("Barra de tarefas: ") +
                       (sessionMgr_.is_topmost_active() ? "oculta" : "visível"), false, 4000);
    } else if (hotkeyId == WindowManager::kHotkeyToggleAspectId) {
        sessionMgr_.toggle_menu_aspect_mode();
        show_toast(std::string("Proporção alternada ao vivo (Ctrl+M): ") +
                       (sessionMgr_.is_aspect_toggled() ? "modo alternativo" : "modo padrão"), false, 4500);
    } else if (hotkeyId == WindowManager::kHotkeyToggleKbmId) {
        sessionMgr_.toggle_kbm_unlock();
        show_toast(sessionMgr_.is_kbm_unlocked()
                       ? "Teclado e mouse liberados (Ctrl+Home) — clique na tela desejada e digite!"
                       : "Teclado e mouse bloqueados nas telas com controle (Ctrl+Home para liberar).", false, 5500);
    } else if (hotkeyId == WindowManager::kHotkeyToggleMinimizeId) {
        sessionMgr_.toggle_minimize_all();
        show_toast(sessionMgr_.is_minimized()
                       ? "Todas as telas minimizadas (Ctrl+Down de novo para restaurar)."
                       : "Telas restauradas no layout de tela dividida.", false, 4500);
    } else if (hotkeyId == WindowManager::kHotkeyStopAllId) {
        begin_async_stop();
    }
}

void SplitForgeApp::on_raw_input(LPARAM lParam) {
    const std::wstring hidPath = DeviceManager::extract_hid_gamepad_path_from_wm_input(lParam);
    if (hidPath.empty()) return;

    const uint64_t now = GetTickCount64();
    lastActiveHidPath_ = hidPath;
    lastActiveHidTick_ = now;

    bool known = false;
    for (auto& gp : hidGamepads_) {
        if (gp.devicePath == hidPath) {
            gp.activeNow     = true;
            gp.lastInputTick = now;
            known = true;
            break;
        }
    }
    // Controle novo (ex.: pareado por Bluetooth com o app aberto): a lista é refeita no próximo ciclo
    if (!known) hidListDirty_ = true;
}

void SplitForgeApp::auto_pair_player_controllers() {
    // Não adivinha mais qual controle físico é de qual jogador: o número IG_xx do caminho do dispositivo
    // NÃO é o índice do XInput, e a ordem da lista HID muda a cada conexão. O vínculo com o controle
    // exato só é feito pelo "Detectar" (o jogador aperta um botão e o caminho do dispositivo é gravado).
    // Aqui só garantimos que um mesmo caminho não fique com dois jogadores. Um caminho de controle
    // desconectado continua guardado: quando ele volta, o vínculo continua valendo.
    std::vector<std::wstring> claimed;
    claimed.reserve(playerSlots_.size());
    for (auto& slot : playerSlots_) {
        if (slot.hidDevicePath.empty()) continue;
        if (std::find(claimed.begin(), claimed.end(), slot.hidDevicePath) != claimed.end()) {
            slot.hidDevicePath.clear();
            slot.hidVid = slot.hidPid = 0;
            slot.hidProductName.clear();
            continue;
        }
        claimed.push_back(slot.hidDevicePath);
    }
}

int SplitForgeApp::max_allowed_players() const {
    const int monCount = std::max(1, static_cast<int>(monitors_.size()));
    return std::clamp(monCount * kMaxPlayersPerMonitor, kMaxPlayersPerMonitor, kMaxTotalPlayers);
}

int SplitForgeApp::count_players_on_monitor(int monIdx) const {
    int cnt = 0;
    for (int i = 0; i < playerCount_ && i < static_cast<int>(playerSlots_.size()); ++i) {
        if (playerSlots_[i].monitorIndex == monIdx) ++cnt;
    }
    return cnt;
}

void SplitForgeApp::ensure_monitor_state_valid() {
    const int monCount = static_cast<int>(monitors_.size());
    if (monCount <= 0) return;

    if (primaryMonitorIdx_ < 0 || primaryMonitorIdx_ >= monCount) {
        primaryMonitorIdx_ = 0;
    }
    if (perMonitorLayouts_.size() < static_cast<size_t>(monCount)) {
        perMonitorLayouts_.resize(static_cast<size_t>(monCount), MonitorSplitLayout::Auto);
    }

    const int maxP = max_allowed_players();
    playerCount_ = std::clamp(playerCount_, 1, maxP);

    std::vector<int> counts(static_cast<size_t>(monCount), 0);
    for (int i = 0; i < playerCount_ && i < static_cast<int>(playerSlots_.size()); ++i) {
        int& mi = playerSlots_[i].monitorIndex;
        if (mi < 0 || mi >= monCount) mi = primaryMonitorIdx_;
        if (counts[static_cast<size_t>(mi)] >= kMaxPlayersPerMonitor) {
            // Joga o excedente para o primeiro monitor que ainda tem espaço (< 6 jogadores)
            for (int alt = 0; alt < monCount; ++alt) {
                if (counts[static_cast<size_t>(alt)] < kMaxPlayersPerMonitor) {
                    mi = alt;
                    break;
                }
            }
        }
        ++counts[static_cast<size_t>(mi)];
    }
    // Mantém os slots inativos do fim limitados a um intervalo de monitor válido
    for (size_t i = static_cast<size_t>(playerCount_); i < playerSlots_.size(); ++i) {
        if (playerSlots_[i].monitorIndex < 0 || playerSlots_[i].monitorIndex >= monCount) {
            playerSlots_[i].monitorIndex = primaryMonitorIdx_;
        }
    }
}

void SplitForgeApp::apply_monitor_distribution(const std::vector<int>& countsPerMonitor) {
    if (monitors_.empty()) return;
    const int monCount = static_cast<int>(monitors_.size());
    int total = 0;
    for (size_t m = 0; m < countsPerMonitor.size() && static_cast<int>(m) < monCount; ++m) {
        const int take = std::clamp(countsPerMonitor[m], 0, kMaxPlayersPerMonitor);
        for (int k = 0; k < take && total < kMaxTotalPlayers; ++k) {
            playerSlots_[total].monitorIndex = static_cast<int>(m);
            ++total;
        }
    }
    if (total <= 0) return;
    playerCount_ = std::clamp(total, 1, max_allowed_players());
    if (layoutPreset_ == LayoutPreset::Custom) layoutPreset_ = LayoutPreset::MultiMonitor;
    ensure_monitor_state_valid();
    recompute_slot_rects();
    begin_async_preflight();
}

void SplitForgeApp::distribute_players_evenly() {
    if (monitors_.empty()) return;
    const int monCount = static_cast<int>(monitors_.size());
    const int basePer  = playerCount_ / monCount;
    const int extra    = playerCount_ % monCount;
    int p = 0;
    for (int m = 0; m < monCount && p < playerCount_; ++m) {
        const int take = std::min(kMaxPlayersPerMonitor, basePer + (m < extra ? 1 : 0));
        for (int k = 0; k < take && p < playerCount_; ++k) {
            playerSlots_[p++].monitorIndex = m;
        }
    }
    if (layoutPreset_ == LayoutPreset::Custom) layoutPreset_ = LayoutPreset::MultiMonitor;
    ensure_monitor_state_valid();
    recompute_slot_rects();
    begin_async_preflight();
}

void SplitForgeApp::select_game(int index) {
    if (index < 0 || index >= static_cast<int>(games_.size())) {
        selectedGameIdx_ = -1;
        return;
    }
    selectedGameIdx_ = index;
    navView_         = MainNavView::Library;
    launchAfterPreflight_ = false;  // Um "Jogar" pendente era para o jogo anterior
    const auto& game = games_[index];

    if (const auto* matched = ProfileManager::match_profile(profiles_, game)) {
        activeProfile_ = *matched;
    } else {
        activeProfile_ = ProfileManager::make_default_profile_for_game(game);
    }

    if (activeProfile_.steamEmu.steamApiRelPath.empty() && !game.steamApiRelPath.empty()) {
        activeProfile_.steamEmu.steamApiRelPath = game.steamApiRelPath;
    }
    copy_to_buf(launchArgsBuf_,  sizeof(launchArgsBuf_),  join_args(activeProfile_.launchArgs));
    copy_to_buf(steamApiRelBuf_, sizeof(steamApiRelBuf_), activeProfile_.steamEmu.steamApiRelPath);

    begin_async_preflight();
}

void SplitForgeApp::recompute_slot_rects() {
    ensure_monitor_state_valid();
    if (monitors_.empty()) return;

    if (layoutPreset_ == LayoutPreset::Custom) {
        for (int i = 0; i < playerCount_ && i < static_cast<int>(playerSlots_.size()); ++i) {
            auto& slot = playerSlots_[i];
            slot.fullSlotRect = slot.targetRect;
            slot.safeMenuRect = fit_rect_to_aspect(slot.targetRect, AspectFitMode::Fit16x9);
        }
        return;
    }

    std::vector<int> assignments;
    assignments.reserve(static_cast<size_t>(playerCount_));
    for (int i = 0; i < playerCount_ && i < static_cast<int>(playerSlots_.size()); ++i) {
        assignments.push_back(playerSlots_[i].monitorIndex);
    }

    const auto rawRects = compute_multi_monitor_layout(
        assignments, perMonitorLayouts_, monitors_, !coverTaskbar_, gapPx_, AspectFitMode::FillSlot);
    const auto fittedRects = compute_multi_monitor_layout(
        assignments, perMonitorLayouts_, monitors_, !coverTaskbar_, gapPx_, aspectFitMode_);
    for (size_t i = 0; i < fittedRects.size() && i < playerSlots_.size(); ++i) {
        playerSlots_[i].fullSlotRect = (i < rawRects.size()) ? rawRects[i] : fittedRects[i];
        playerSlots_[i].safeMenuRect = fit_rect_to_aspect(playerSlots_[i].fullSlotRect, AspectFitMode::Fit16x9);
        playerSlots_[i].targetRect   = fittedRects[i];
    }
}

void SplitForgeApp::run_net_task(std::function<void()> task) {
    netTasksPending_.fetch_add(1);
    std::thread prev = std::move(directNetThread_);
    directNetThread_ = std::thread([this, prev = std::move(prev), task = std::move(task)]() mutable {
        // Espera a tarefa de rede anterior (ex.: um "iniciar" ainda em andamento) para nunca rodarem juntas
        if (prev.joinable()) prev.join();
        task();
        netTasksPending_.fetch_sub(1);
    });
}

void SplitForgeApp::begin_async_net_stop() {
    if (directNetStopping_.exchange(true)) return;  // Já tem um encerramento na fila
    run_net_task([this]() {
        directTunnel_.stop();
        directNetStopping_.store(false);
    });
}

void SplitForgeApp::begin_close() {
    if (closing_) return;
    closing_ = true;
    stopRequested_.store(true);
    lastActivityTick_ = GetTickCount64();
    if (sessionMgr_.is_running() || busyOverlayActive_.load()) {
        // Os jogos podem levar até ~15 s para salvar e fechar: encerra a sessão em segundo plano
        // (mesmo caminho do botão Encerrar) em vez de travar a janela dentro do shutdown()
        // Espera o tempo que o perfil dá para os jogos salvarem, mais uma folga para o encerramento
        closeWaitMs_ = std::max<uint64_t>(25000, static_cast<uint64_t>(std::max(0, activeProfile_.closeGraceMs)) + 10000);
        retrobatAutoExitAfterSession_ = false;
        begin_async_stop();
    }
    if (directTunnel_.get_status().running || netTasksPending_.load() > 0) {
        Logger::instance().info("App", "Fechando conexões de rede antes de sair…");
        begin_async_net_stop();
    }
}

void SplitForgeApp::show_toast(std::string message, bool isError, uint32_t durationMs) {
    toastMessage_   = std::move(message);
    toastIsError_   = isError;
    toastShownTick_ = GetTickCount64();
    toastUntilTick_ = toastShownTick_ + durationMs;
    ++uiDirtySeq_;
}

void SplitForgeApp::post_toast_from_worker(std::string message, bool isError, uint32_t durationMs) {
    std::lock_guard<std::mutex> lock(asyncMu_);
    pendingToastMessage_ = std::move(message);
    pendingToastIsError_ = isError;
    pendingToastMs_      = durationMs;
    pendingToastReady_   = true;
}

fs::path SplitForgeApp::browse_exe_dialog() {
    wchar_t fileBuf[MAX_PATH * 2]{};
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner   = hostHwnd_;
    ofn.lpstrFilter = L"Executáveis do Windows (*.exe)\0*.exe\0Todos os arquivos (*.*)\0*.*\0";
    ofn.lpstrFile   = fileBuf;
    ofn.nMaxFile    = MAX_PATH * 2;
    ofn.Flags       = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    if (GetOpenFileNameW(&ofn)) return fs::path(fileBuf);
    return {};
}

fs::path SplitForgeApp::browse_folder_dialog(const wchar_t* title) {
    BROWSEINFOW bi{};
    bi.hwndOwner = hostHwnd_;
    bi.lpszTitle = title;
    bi.ulFlags   = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;
    PIDLIST_ABSOLUTE pidl = SHBrowseForFolderW(&bi);
    if (!pidl) return {};
    wchar_t pathBuf[MAX_PATH * 2]{};
    fs::path out;
    if (SHGetPathFromIDListW(pidl, pathBuf)) out = fs::path(pathBuf);
    CoTaskMemFree(pidl);
    return out;
}

const char* SplitForgeApp::capture_select(int step) {
    switch (step) {
        case 0: navView_ = MainNavView::Library; gameSubTab_ = GameSubTab::Session; return "01_biblioteca_sessao";
        case 1: navView_ = MainNavView::Library; gameSubTab_ = GameSubTab::Profile; return "02_biblioteca_perfil";
        case 2: navView_ = MainNavView::Network;  return "03_rede";
        case 3: navView_ = MainNavView::Settings; return "04_configuracoes";
        case 4: navView_ = MainNavView::Logs;     return "05_logs";
        default: return nullptr;
    }
}

void SplitForgeApp::render_frame() {
    poll_async_tasks();

    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(vp->WorkPos);
    ImGui::SetNextWindowSize(vp->WorkSize);

    const ImGuiWindowFlags rootFlags =
        ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
        ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoNavFocus |
        ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse;

    ImGui::Begin("SplitForgeRoot", nullptr, rootFlags);

    // Tela de carregamento escura e elegante imediata até a varredura em segundo plano terminar (0ms de flash branco!)
    if (!startupComplete_.load()) {
        draw_splash_loading_screen();
        ImGui::SetCursorScreenPos(vp->WorkPos);
        draw_title_bar(false);
        ImGui::End();
        return;
    }

    const uint64_t now = GetTickCount64();

    // Polling adaptativo de XInput: 0 Hz quando minimizado ou durante o jogo (zero consumo de CPU em PCs fracos!),
    // 15 Hz ao vincular um controle, 5 Hz quando em foco e ocioso, 2 Hz sem foco
    const bool needFastPadPoll = (bindingPlayerIdx_ >= 0);
    const bool skipPadPoll     = windowMinimized_ || (sessionMgr_.is_running() && !needFastPadPoll);
    const uint64_t pollIntervalMs = needFastPadPoll
                                        ? 66ULL
                                        : ((GetForegroundWindow() == hostHwnd_) ? 200ULL : 500ULL);
    if (!skipPadPoll && now - lastPollTick_ >= pollIntervalMs) {
        lastPollTick_ = now;
        const auto prevSlots = xinputSlots_;
        xinputSlots_ = deviceMgr_.poll_xinput_slots();

        bool connChanged = false;
        bool anyPadInput = false;
        for (int i = 0; i < 4; ++i) {
            if (prevSlots[i].connected != xinputSlots_[i].connected) { connChanged = true; }
            if (xinputSlots_[i].anyActiveNow) anyPadInput = true;
        }
        if (connChanged || anyPadInput) {
            lastActivityTick_ = now;
        }
        // Controles que não são XInput (PS4/PS5 por Bluetooth, Switch Pro, genéricos) não mudam os slots
        // XInput ao conectar: por isso a lista HID também é refeita quando a lista de dispositivos do
        // Windows muda ou quando chega entrada de um controle que ainda não está na lista.
        const uint64_t hidSig = DeviceManager::raw_device_list_signature();
        if (hidSig != 0 && hidSig != hidListSignature_) {
            hidListSignature_ = hidSig;
            connChanged = true;
        }
        if (hidListDirty_) {
            hidListDirty_ = false;
            connChanged = true;
        }
        if (connChanged) {
            hidGamepads_ = deviceMgr_.enumerate_hid_gamepads();
            auto_pair_player_controllers();
        }

        for (auto& gp : hidGamepads_) {
            if (now - gp.lastInputTick > 250) gp.activeNow = false;
        }

        if (bindingPlayerIdx_ >= 0 && bindingPlayerIdx_ < static_cast<int>(playerSlots_.size())) {
            bool boundNow = false;
            for (const auto& st : xinputSlots_) {
                if (st.connected && st.anyActiveNow) {
                    auto& slot = playerSlots_[bindingPlayerIdx_];
                    const int prevXi           = slot.xinputSlot;
                    const std::wstring prevHid = slot.hidDevicePath;
                    const uint16_t prevVid     = slot.hidVid;
                    const uint16_t prevPid     = slot.hidPid;
                    const std::string prevName = slot.hidProductName;

                    slot.xinputSlot = st.slot;

                    if (!lastActiveHidPath_.empty() && (now - lastActiveHidTick_) < 400) {
                        for (const auto& gp : hidGamepads_) {
                            if (gp.devicePath == lastActiveHidPath_) {
                                slot.hidDevicePath  = gp.devicePath;
                                slot.hidVid         = gp.vid;
                                slot.hidPid         = gp.pid;
                                slot.hidProductName = gp.productName;
                                break;
                            }
                        }
                    }

                    // Troca limpa se outro jogador estava com este controle
                    for (int j = 0; j < static_cast<int>(playerSlots_.size()); ++j) {
                        if (j == bindingPlayerIdx_) continue;
                        auto& other = playerSlots_[j];
                        if (other.xinputSlot == slot.xinputSlot) other.xinputSlot = prevXi;
                        if (!slot.hidDevicePath.empty() && other.hidDevicePath == slot.hidDevicePath) {
                            other.hidDevicePath  = prevHid;
                            other.hidVid         = prevVid;
                            other.hidPid         = prevPid;
                            other.hidProductName = prevName;
                        }
                    }

                    show_toast(slot.nickname + " usa agora o controle " +
                                   (slot.hidProductName.empty() ? ("Controle " + std::to_string(st.slot + 1)) : slot.hidProductName), false, 4500);
                    bindingPlayerIdx_ = -1;
                    lastActiveHidPath_.clear();
                    lastActiveHidTick_ = 0;
                    boundNow = true;
                    break;
                }
            }
            // Alternativa para o 5º ao 12º controle físico (DualSense, DS4, Switch Pro, gamepads só DirectInput/HID)
            if (!boundNow && !lastActiveHidPath_.empty() && (now - lastActiveHidTick_) < 400) {
                for (const auto& gp : hidGamepads_) {
                    if (gp.devicePath == lastActiveHidPath_) {
                        auto& slot = playerSlots_[bindingPlayerIdx_];
                        const int prevXi           = slot.xinputSlot;
                        const std::wstring prevHid = slot.hidDevicePath;
                        const uint16_t prevVid     = slot.hidVid;
                        const uint16_t prevPid     = slot.hidPid;
                        const std::string prevName = slot.hidProductName;

                        // Nenhum slot XInput mexeu junto: é um controle só HID/DirectInput (o IG_xx não diz o slot XInput)
                        slot.xinputSlot     = kInputSlotHidOnly;
                        slot.hidDevicePath  = gp.devicePath;
                        slot.hidVid         = gp.vid;
                        slot.hidPid         = gp.pid;
                        slot.hidProductName = gp.productName;

                        for (int j = 0; j < static_cast<int>(playerSlots_.size()); ++j) {
                            if (j == bindingPlayerIdx_) continue;
                            auto& other = playerSlots_[j];
                            if (slot.xinputSlot >= 0 && other.xinputSlot == slot.xinputSlot) other.xinputSlot = prevXi;
                            if (other.hidDevicePath == slot.hidDevicePath) {
                                other.hidDevicePath  = prevHid;
                                other.hidVid         = prevVid;
                                other.hidPid         = prevPid;
                                other.hidProductName = prevName;
                            }
                        }

                        show_toast(slot.nickname + " usa agora o controle " + gp.productName, false, 4500);
                        bindingPlayerIdx_ = -1;
                        lastActiveHidPath_.clear();
                        lastActiveHidTick_ = 0;
                        break;
                    }
                }
            }
        }
    }

    tick_background_session();

    // Modo Big-Picture / Início Rápido por Gamepad do RetroBat (sem barra lateral, 100% pensado para controle no sofá!)
    if (retrobatQuickMode_ && selectedGameIdx_ >= 0 && selectedGameIdx_ < static_cast<int>(games_.size())) {
        handle_retrobat_gamepad_nav();
        draw_retrobat_quick_launch();
        ImGui::SetCursorScreenPos(vp->WorkPos);
        draw_title_bar(false);
        const auto ov = ui_logic::overlays_for_frame(true, busyOverlayActive_.load(), closing_ && !close_ready());
        if (ov.toast) draw_toast();
        if (ov.busy) draw_busy_modal_overlay();
        if (ov.closing) draw_closing_overlay();
        ImGui::End();
        return;
    }

    // Barra de título própria em cima; embaixo, Biblioteca com a lista de jogos à esquerda ou as outras telas na largura toda
    draw_title_bar(true);

    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0.0f, 0.0f));
    if (navView_ == MainNavView::Library) {
        draw_sidebar();
        ImGui::SameLine(0.0f, 0.0f);
    }
    ImGui::PopStyleVar();

    ImGui::PushStyleColor(ImGuiCol_ChildBg, theme::vec(theme::kBg0));
    ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 0.0f);
    ImGui::BeginChild("MainContentStage", ImVec2(0.0f, 0.0f), false);
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor();

    if (navView_ == MainNavView::Library) {
        draw_game_detail_view();
    } else if (navView_ == MainNavView::Network) {
        draw_network_view();
    } else if (navView_ == MainNavView::Settings) {
        draw_settings_view();
    } else {
        draw_logs_view();
    }
    ImGui::EndChild();

    // Com a sessão encerrando, o quadro de progresso já mostra "Aguardando os jogos salvarem…"
    const auto ov = ui_logic::overlays_for_frame(false, busyOverlayActive_.load(), closing_ && !close_ready());
    if (ov.toast) draw_toast();
    if (ov.busy) draw_busy_modal_overlay();
    if (ov.closing) draw_closing_overlay();

    ImGui::End();
}

bool SplitForgeApp::is_caption_at(int x, int y) const {
    if (titleBarH_ <= 0.0f || static_cast<float>(y) >= titleBarH_) return false;
    for (const auto& r : titleHotRects_) {
        if (x >= r.x0 && x < r.x1 && y >= r.y0 && y < r.y1) return false;
    }
    return true;
}

void SplitForgeApp::draw_title_bar(bool showNav) {
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const float h = std::round(s(46.0f));
    const ImVec2 p0 = vp->WorkPos;
    const ImVec2 p1(p0.x + vp->WorkSize.x, p0.y + h);
    titleBarH_ = h;
    titleHotRects_.clear();
    auto hot = [&](ImVec2 a, ImVec2 b) { titleHotRects_.push_back({a.x - p0.x, a.y - p0.y, b.x - p0.x, b.y - p0.y}); };

    dl->AddRectFilled(p0, p1, theme::rgb(theme::kBg1));
    dl->AddLine(ImVec2(p0.x, p1.y - 1.0f), ImVec2(p1.x, p1.y - 1.0f), theme::rgb(theme::kBorder));

    // Marca
    float x = p0.x + s(16.0f);
    const float logo = s(22.0f);
    if (brandLogoTex_.valid()) {
        dl->AddImage(brandLogoTex_.id(), ImVec2(x, p0.y + (h - logo) * 0.5f), ImVec2(x + logo, p0.y + (h + logo) * 0.5f));
        x += logo + s(10.0f);
    }
    if (fonts_.bold) ImGui::PushFont(fonts_.bold);
    const ImVec2 bsz = ImGui::CalcTextSize("SplitForge");
    dl->AddText(ImVec2(x, p0.y + (h - bsz.y) * 0.5f), theme::rgb(theme::kText), "SplitForge");
    if (fonts_.bold) ImGui::PopFont();
    x += bsz.x + s(28.0f);

    // Abas principais
    if (showNav) {
        struct Tab { const char* icon; const char* label; MainNavView view; };
        const Tab tabs[] = {
            {theme::icon::Library, "Biblioteca", MainNavView::Library},
            {theme::icon::Globe, "Online", MainNavView::Network},
            {theme::icon::Settings, "Configurações", MainNavView::Settings},
            {theme::icon::List, "Registro", MainNavView::Logs},
        };
        const DirectTunnelStatus dt = directTunnel_.get_status();
        const float tabH = s(32.0f);
        for (const auto& t : tabs) {
            const ImVec2 isz = ImGui::CalcTextSize(t.icon);
            const ImVec2 lsz = ImGui::CalcTextSize(t.label);
            const bool badge = (t.view == MainNavView::Network && dt.running);
            const float w = s(14.0f) + isz.x + s(8.0f) + lsz.x + (badge ? s(16.0f) : 0.0f) + s(14.0f);
            const ImVec2 a(x, p0.y + (h - tabH) * 0.5f);
            const ImVec2 b(a.x + w, a.y + tabH);
            ImGui::SetCursorScreenPos(a);
            ImGui::PushID(t.label);
            if (ImGui::InvisibleButton("##tab", ImVec2(w, tabH))) navView_ = t.view;
            const bool hov = ImGui::IsItemHovered();
            ImGui::PopID();
            const bool active = (navView_ == t.view);
            if (active) {
                dl->AddRectFilled(a, b, theme::rgb(theme::kSurface3), s(8.0f));
            } else if (hov) {
                dl->AddRectFilled(a, b, theme::rgb(theme::kSurface2), s(8.0f));
            }
            const ImU32 icol = active ? theme::rgb(theme::kAccent) : (hov ? theme::rgb(theme::kText) : theme::rgb(theme::kText2));
            const ImU32 tcol = (active || hov) ? theme::rgb(theme::kText) : theme::rgb(theme::kText2);
            float tx = a.x + s(14.0f);
            dl->AddText(ImVec2(tx, a.y + (tabH - isz.y) * 0.5f), icol, t.icon);
            tx += isz.x + s(8.0f);
            dl->AddText(ImVec2(tx, a.y + (tabH - lsz.y) * 0.5f), tcol, t.label);
            if (badge) {
                dl->AddCircleFilled(ImVec2(tx + lsz.x + s(10.0f), a.y + tabH * 0.5f), s(3.5f), theme::rgb(theme::kSuccess));
            }
            hot(a, b);
            x = b.x + s(4.0f);
        }
    }

    // Botões da janela (minimizar, maximizar/restaurar, fechar)
    const float bw = std::round(s(46.0f));
    float bx = p1.x - bw * 3.0f;
    const bool zoomed = hostHwnd_ && IsZoomed(hostHwnd_);
    struct WinBtn { const char* icon; int action; };
    const WinBtn btns[] = {{theme::icon::Minimize, 0}, {zoomed ? theme::icon::Restore : theme::icon::Maximize, 1}, {theme::icon::Close, 2}};
    if (fonts_.small) ImGui::PushFont(fonts_.small);
    for (const auto& wbtn : btns) {
        const ImVec2 a(bx, p0.y);
        const ImVec2 b(bx + bw, p1.y - 1.0f);
        ImGui::SetCursorScreenPos(a);
        ImGui::PushID(wbtn.action);
        const bool clicked = ImGui::InvisibleButton("##winbtn", ImVec2(bw, b.y - a.y));
        const bool hov = ImGui::IsItemHovered();
        const bool held = ImGui::IsItemActive();
        ImGui::PopID();
        if (hov) {
            const ImU32 bg = (wbtn.action == 2) ? (held ? IM_COL32(196, 43, 28, 255) : IM_COL32(232, 17, 35, 255))
                                                : theme::rgb(held ? theme::kSurface3 : theme::kSurface2);
            dl->AddRectFilled(a, b, bg);
        }
        const ImVec2 isz = ImGui::CalcTextSize(wbtn.icon);
        const ImU32 col = (hov && wbtn.action == 2) ? IM_COL32(255, 255, 255, 255)
                                                    : (hov ? theme::rgb(theme::kText) : theme::rgb(theme::kText2));
        dl->AddText(ImVec2(std::round(a.x + (bw - isz.x) * 0.5f), std::round(a.y + (b.y - a.y - isz.y) * 0.5f)), col, wbtn.icon);
        if (clicked && hostHwnd_) {
            if (wbtn.action == 0) ShowWindow(hostHwnd_, SW_MINIMIZE);
            else if (wbtn.action == 1) ShowWindow(hostHwnd_, zoomed ? SW_RESTORE : SW_MAXIMIZE);
            else PostMessageW(hostHwnd_, WM_CLOSE, 0, 0);
        }
        hot(a, b);
        bx += bw;
    }
    if (fonts_.small) ImGui::PopFont();

    // Situação à direita: em jogo, ou controles e monitores conectados (só informação; arrasta a janela)
    if (showNav && startupComplete_.load()) {
        if (fonts_.small) ImGui::PushFont(fonts_.small);
        float rx = p1.x - bw * 3.0f - s(16.0f);
        auto pill = [&](const char* icon, const std::string& text, ImU32 col, bool dot) {
            const ImVec2 isz = icon ? ImGui::CalcTextSize(icon) : ImVec2(0, 0);
            const ImVec2 tsz = ImGui::CalcTextSize(text.c_str());
            const float w = s(12.0f) + (dot ? s(12.0f) : 0.0f) + (icon ? isz.x + s(6.0f) : 0.0f) + tsz.x + s(12.0f);
            const float ph = s(26.0f);
            const ImVec2 a(rx - w, p0.y + (h - ph) * 0.5f);
            const ImVec2 b(rx, a.y + ph);
            if (a.x < x + s(12.0f)) return;  // janela estreita: não cobre as abas
            dl->AddRectFilled(a, b, theme::rgb(theme::kSurface), ph * 0.5f);
            dl->AddRect(a, b, theme::rgb(theme::kBorder), ph * 0.5f, 0, 1.0f);
            float cx = a.x + s(12.0f);
            if (dot) {
                dl->AddCircleFilled(ImVec2(cx + s(3.5f), a.y + ph * 0.5f), s(3.5f), col);
                cx += s(12.0f);
            }
            if (icon) {
                dl->AddText(ImVec2(cx, a.y + (ph - isz.y) * 0.5f), col, icon);
                cx += isz.x + s(6.0f);
            }
            dl->AddText(ImVec2(cx, a.y + (ph - tsz.y) * 0.5f), theme::rgb(theme::kText2), text.c_str());
            rx = a.x - s(8.0f);
        };
        if (sessionMgr_.is_running()) {
            pill(nullptr, "Em jogo", theme::rgb(theme::kSuccess), true);
        } else {
            int pads = 0;
            for (const auto& sl : xinputSlots_) if (sl.connected) ++pads;
            pads += static_cast<int>(std::count_if(hidGamepads_.begin(), hidGamepads_.end(),
                                                   [](const HidGamepadInfo& g) { return g.igIndex < 0; }));
            pill(theme::icon::Monitor, std::to_string(monitors_.size()), theme::rgb(theme::kText2), false);
            pill(theme::icon::Gamepad, std::to_string(pads), pads > 0 ? theme::rgb(theme::kSuccess) : theme::rgb(theme::kText3), false);
        }
        if (fonts_.small) ImGui::PopFont();
    }

    ImGui::SetCursorScreenPos(ImVec2(p0.x, p1.y));
}

void SplitForgeApp::draw_toast() {
    const uint64_t now = GetTickCount64();
    if (toastMessage_.empty() || now >= toastUntilTick_) return;
    static uint64_t shownUntil = 0;
    static double   shownAt    = 0.0;
    if (shownUntil != toastUntilTick_) {
        shownUntil = toastUntilTick_;
        shownAt    = ImGui::GetTime();
    }
    const float in  = std::clamp(static_cast<float>((ImGui::GetTime() - shownAt) / 0.22), 0.0f, 1.0f);
    const float out = std::clamp(static_cast<float>(toastUntilTick_ - now) / 250.0f, 0.0f, 1.0f);
    const float k   = std::min(in, out);
    const float ease = 1.0f - (1.0f - k) * (1.0f - k);

    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImDrawList* fg = ImGui::GetForegroundDrawList();
    const float padX = s(16.0f), padY = s(13.0f);
    const float iconW = s(28.0f);
    const float wrapW = std::max(s(200.0f), std::min(s(460.0f), vp->WorkSize.x - s(120.0f)));
    const ImVec2 ts = ImGui::CalcTextSize(toastMessage_.c_str(), nullptr, false, wrapW);
    const float tw = padX + iconW + s(4.0f) + ts.x + padX;
    const float th = std::max(ts.y, s(22.0f)) + padY * 2.0f;
    const float slide = (1.0f - ease) * s(24.0f);
    const ImVec2 p1(vp->WorkPos.x + vp->WorkSize.x - s(24.0f) + slide, vp->WorkPos.y + vp->WorkSize.y - s(24.0f));
    const ImVec2 p0(p1.x - tw, p1.y - th);
    const unsigned a = static_cast<unsigned>(255 * ease);

    ui::SoftShadow(fg, p0, p1, s(12.0f), s(18.0f), IM_COL32(0, 0, 0, static_cast<int>(150 * ease)));
    fg->AddRectFilled(p0, p1, theme::rgb(0x1A1D24, a), s(12.0f));
    fg->AddRect(p0, p1, theme::rgb(theme::kBorder2, a), s(12.0f), 0, 1.0f);

    const unsigned accent = toastIsError_ ? theme::kDanger : theme::kSuccess;
    const ImVec2 ic(p0.x + padX + s(11.0f), p0.y + th * 0.5f);
    fg->AddCircleFilled(ic, s(11.0f), theme::rgb(accent, static_cast<unsigned>(48 * ease)), 24);
    const char* glyph = toastIsError_ ? theme::icon::Warning : theme::icon::Check;
    if (fonts_.small) ImGui::PushFont(fonts_.small);
    const ImVec2 gs = ImGui::CalcTextSize(glyph);
    fg->AddText(ImGui::GetFont(), ImGui::GetFontSize(), ImVec2(std::round(ic.x - gs.x * 0.5f), std::round(ic.y - gs.y * 0.5f)),
                theme::rgb(accent, a), glyph);
    if (fonts_.small) ImGui::PopFont();
    fg->AddText(ImGui::GetFont(), ImGui::GetFontSize(), ImVec2(p0.x + padX + iconW + s(4.0f), p0.y + (th - ts.y) * 0.5f),
                theme::rgb(theme::kText, a), toastMessage_.c_str(), nullptr, wrapW);
}

void SplitForgeApp::draw_splash_loading_screen() {
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 winPos  = ImGui::GetWindowPos();
    const ImVec2 winSize = ImGui::GetWindowSize();
    const ImVec2 center(winPos.x + winSize.x * 0.5f, winPos.y + winSize.y * 0.5f);

    // Fundo com um brilho cobre bem suave atrás da marca
    dl->AddRectFilled(winPos, ImVec2(winPos.x + winSize.x, winPos.y + winSize.y), theme::rgb(theme::kBg0));
    for (int i = 10; i >= 1; --i) {
        const float r = s(36.0f) * static_cast<float>(i);
        dl->AddCircleFilled(ImVec2(center.x, center.y - s(60.0f)), r, theme::rgb(theme::kAccent, static_cast<unsigned>(3)), 64);
    }

    const float logoSize = s(84.0f);
    const ImVec2 logoP0(center.x - logoSize * 0.5f, center.y - s(118.0f));
    const ImVec2 logoP1(logoP0.x + logoSize, logoP0.y + logoSize);
    if (brandLogoTex_.valid()) {
        dl->AddImage(brandLogoTex_.id(), logoP0, logoP1);
    } else {
        dl->AddRectFilled(logoP0, logoP1, theme::rgb(theme::kSurface2), s(18.0f));
    }

    if (fonts_.title) ImGui::PushFont(fonts_.title);
    const char* brand = "SplitForge";
    const ImVec2 bSz = ImGui::CalcTextSize(brand);
    dl->AddText(ImVec2(center.x - bSz.x * 0.5f, logoP1.y + s(18.0f)), theme::rgb(theme::kText), brand);
    if (fonts_.title) ImGui::PopFont();

    if (fonts_.small) ImGui::PushFont(fonts_.small);
    const char* tagline = "Tela dividida e multijogador local para qualquer jogo de PC";
    const ImVec2 tgSz = ImGui::CalcTextSize(tagline);
    dl->AddText(ImVec2(center.x - tgSz.x * 0.5f, logoP1.y + s(58.0f)), theme::rgb(theme::kText3), tagline);
    if (fonts_.small) ImGui::PopFont();

    float prog = 0.1f;
    std::string stage;
    {
        std::lock_guard<std::mutex> lock(asyncMu_);
        prog  = startupProgress_;
        stage = startupStageText_;
    }

    const float barW = s(280.0f);
    const float barH = s(4.0f);
    const ImVec2 barP0(center.x - barW * 0.5f, logoP1.y + s(100.0f));
    const ImVec2 barP1(barP0.x + barW, barP0.y + barH);
    dl->AddRectFilled(barP0, barP1, theme::rgb(theme::kSurface3), barH * 0.5f);
    const float clamped = std::clamp(prog, 0.08f, 1.0f);
    dl->AddRectFilled(barP0, ImVec2(barP0.x + barW * clamped, barP1.y), theme::rgb(theme::kAccent), barH * 0.5f);
    const float t = std::fmod(static_cast<float>(ImGui::GetTime()) * 1.1f, 1.0f);
    const float shimX = barP0.x + (barW * clamped) * t;
    const float shimW = s(44.0f);
    dl->PushClipRect(barP0, ImVec2(barP0.x + barW * clamped, barP1.y), true);
    dl->AddRectFilledMultiColor(ImVec2(shimX - shimW, barP0.y), ImVec2(shimX, barP1.y),
                                IM_COL32(255, 210, 160, 0), IM_COL32(255, 210, 160, 120), IM_COL32(255, 210, 160, 120), IM_COL32(255, 210, 160, 0));
    dl->PopClipRect();

    if (fonts_.small) ImGui::PushFont(fonts_.small);
    const ImVec2 stSz = ImGui::CalcTextSize(stage.c_str());
    dl->AddText(ImVec2(center.x - stSz.x * 0.5f, barP1.y + s(14.0f)), theme::rgb(theme::kText2), stage.c_str());
    if (fonts_.small) ImGui::PopFont();
}

// Cartão central sobre a tela escurecida (fechamento e progresso de iniciar/encerrar)
namespace {
void draw_modal_card(ImDrawList* fg, ImVec2 c0, ImVec2 c1, float rounding) {
    sf::ui::SoftShadow(fg, c0, c1, rounding, sf::ui::S(28.0f), IM_COL32(0, 0, 0, 190));
    fg->AddRectFilled(c0, c1, sf::theme::rgb(0x16181E), rounding);
    fg->AddRect(c0, c1, sf::theme::rgb(sf::theme::kBorder2), rounding, 0, 1.0f);
}
}  // namespace

void SplitForgeApp::draw_closing_overlay() {
    ImDrawList* fg = ImGui::GetForegroundDrawList();
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    const ImVec2 p0 = vp->WorkPos;
    const ImVec2 p1(p0.x + vp->WorkSize.x, p0.y + vp->WorkSize.y);
    fg->AddRectFilled(p0, p1, IM_COL32(5, 6, 8, 190));

    const float cardW = s(400.0f), cardH = s(112.0f);
    const ImVec2 c0(p0.x + (vp->WorkSize.x - cardW) * 0.5f, p0.y + (vp->WorkSize.y - cardH) * 0.5f);
    const ImVec2 c1(c0.x + cardW, c0.y + cardH);
    draw_modal_card(fg, c0, c1, s(14.0f));

    if (fonts_.heading) ImGui::PushFont(fonts_.heading);
    const char* title = "Fechando conexões…";
    const ImVec2 tsz = ImGui::CalcTextSize(title);
    fg->AddText(ImVec2(c0.x + (cardW - tsz.x) * 0.5f, c0.y + s(26.0f)), theme::rgb(theme::kText), title);
    if (fonts_.heading) ImGui::PopFont();

    const ImVec2 b0(c0.x + s(32.0f), c1.y - s(30.0f));
    const ImVec2 b1(c1.x - s(32.0f), b0.y + s(4.0f));
    fg->AddRectFilled(b0, b1, theme::rgb(theme::kSurface3), s(2.0f));
    const float t = std::fmod(static_cast<float>(ImGui::GetTime()) * 0.8f, 1.0f);
    const float segW = (b1.x - b0.x) * 0.3f;
    const float x0 = b0.x + (b1.x - b0.x - segW) * t;
    fg->AddRectFilled(ImVec2(x0, b0.y), ImVec2(x0 + segW, b1.y), theme::rgb(theme::kAccent), s(2.0f));
}

void SplitForgeApp::draw_busy_modal_overlay() {
    ImDrawList* fg = ImGui::GetForegroundDrawList();
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    const ImVec2 p0 = vp->WorkPos;
    const ImVec2 p1(p0.x + vp->WorkSize.x, p0.y + vp->WorkSize.y);
    fg->AddRectFilled(p0, p1, IM_COL32(5, 6, 8, 185));

    std::string title, step;
    float prog = 0.2f;
    {
        std::lock_guard<std::mutex> lock(asyncMu_);
        title = busyTitle_;
        step  = busyStepText_;
        prog  = busyProgress_;
    }

    const float cardW = s(500.0f), cardH = s(186.0f);
    const ImVec2 c0(p0.x + (vp->WorkSize.x - cardW) * 0.5f, p0.y + (vp->WorkSize.y - cardH) * 0.5f);
    const ImVec2 c1(c0.x + cardW, c0.y + cardH);
    draw_modal_card(fg, c0, c1, s(16.0f));

    const float pad = s(26.0f);
    if (brandLogoTex_.valid()) {
        fg->AddImage(brandLogoTex_.id(), ImVec2(c0.x + pad, c0.y + pad), ImVec2(c0.x + pad + s(40.0f), c0.y + pad + s(40.0f)));
    }
    if (fonts_.heading) ImGui::PushFont(fonts_.heading);
    fg->AddText(ImVec2(c0.x + pad + s(54.0f), c0.y + pad - s(1.0f)), theme::rgb(theme::kText), title.c_str());
    if (fonts_.heading) ImGui::PopFont();
    if (fonts_.small) ImGui::PushFont(fonts_.small);
    fg->AddText(ImVec2(c0.x + pad + s(54.0f), c0.y + pad + s(26.0f)), theme::rgb(theme::kText3), "Preparando as telas de cada jogador");
    if (fonts_.small) ImGui::PopFont();

    const float clamped = std::clamp(prog, 0.04f, 1.0f);
    const ImVec2 b0(c0.x + pad, c0.y + s(104.0f));
    const ImVec2 b1(c1.x - pad, b0.y + s(6.0f));
    fg->AddRectFilled(b0, b1, theme::rgb(theme::kSurface3), s(3.0f));
    fg->AddRectFilled(b0, ImVec2(b0.x + (b1.x - b0.x) * clamped, b1.y), theme::rgb(theme::kAccent), s(3.0f));

    char pct[16]{};
    std::snprintf(pct, sizeof(pct), "%d%%", static_cast<int>(clamped * 100.0f + 0.5f));
    if (fonts_.small) ImGui::PushFont(fonts_.small);
    const ImVec2 psz = ImGui::CalcTextSize(pct);
    fg->AddText(ImVec2(b1.x - psz.x, b1.y + s(14.0f)), theme::rgb(theme::kText3), pct);
    if (fonts_.small) ImGui::PopFont();
    fg->PushClipRect(ImVec2(b0.x, b1.y), ImVec2(b1.x - psz.x - s(12.0f), c1.y), true);
    fg->AddText(ImVec2(b0.x, b1.y + s(12.0f)), theme::rgb(theme::kText2), step.c_str());
    fg->PopClipRect();
}

}  // namespace sf
