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
    toastUntilTick_ = GetTickCount64() + durationMs;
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
        if (busyOverlayActive_.load()) {
            draw_busy_modal_overlay();
        }
        ImGui::End();
        return;
    }

    // Arquitetura principal do launcher em 2 painéis: trilho da Biblioteca à esquerda (274px) + área de conteúdo à direita
    draw_sidebar();
    ImGui::SameLine(0.0f, 0.0f);

    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.067f, 0.075f, 0.090f, 1.0f));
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

    // Notificação toast discreta flutuando no canto inferior direito
    if (!toastMessage_.empty() && now < toastUntilTick_) {
        ImDrawList* fg = ImGui::GetForegroundDrawList();
        // Mensagens longas quebram linha em vez de serem cortadas na borda da janela
        const float padX = 16.0f, padY = 10.0f;
        const float wrapW = std::max(200.0f, std::min(s(560.0f), vp->WorkSize.x - 40.0f - padX * 2.0f - 10.0f));
        const ImVec2 ts = ImGui::CalcTextSize(toastMessage_.c_str(), nullptr, false, wrapW);
        const float tw = ts.x + padX * 2.0f + 10.0f;
        const float th = ts.y + padY * 2.0f;
        const ImVec2 p1(vp->WorkPos.x + vp->WorkSize.x - 20.0f, vp->WorkPos.y + vp->WorkSize.y - 20.0f);
        const ImVec2 p0(p1.x - tw, p1.y - th);
        fg->AddRectFilled(p0, p1, IM_COL32(24, 28, 36, 246), 6.0f);
        fg->AddRect(p0, p1, toastIsError_ ? IM_COL32(215, 78, 78, 220) : IM_COL32(55, 65, 82, 220), 6.0f);
        fg->AddRectFilled(p0, ImVec2(p0.x + 4.0f, p1.y),
                          toastIsError_ ? IM_COL32(225, 78, 78, 255) : IM_COL32(228, 123, 46, 255), 6.0f);
        fg->AddText(ImGui::GetFont(), ImGui::GetFontSize(), ImVec2(p0.x + padX + 2.0f, p0.y + padY),
                    IM_COL32(236, 240, 246, 255), toastMessage_.c_str(), nullptr, wrapW);
    }

    if (busyOverlayActive_.load()) {
        draw_busy_modal_overlay();
    }
    if (closing_ && !close_ready() && !busyOverlayActive_.load()) {
        // Com a sessão encerrando, o quadro de progresso acima já mostra "Aguardando os jogos salvarem…"
        draw_closing_overlay();
    }

    ImGui::End();
}

void SplitForgeApp::draw_splash_loading_screen() {
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 winPos  = ImGui::GetWindowPos();
    const ImVec2 winSize = ImGui::GetWindowSize();
    const ImVec2 center(winPos.x + winSize.x * 0.5f, winPos.y + winSize.y * 0.5f);

    // Fundo com vinheta radial escura e discreta
    dl->AddRectFilled(winPos, ImVec2(winPos.x + winSize.x, winPos.y + winSize.y), IM_COL32(17, 19, 23, 255));

    const float logoSize = s(96.0f);
    const ImVec2 logoP0(center.x - logoSize * 0.5f, center.y - s(112.0f));
    const ImVec2 logoP1(logoP0.x + logoSize, logoP0.y + logoSize);
    if (brandLogoTex_.valid()) {
        dl->AddImage(brandLogoTex_.id(), logoP0, logoP1);
    } else {
        dl->AddRectFilled(logoP0, logoP1, IM_COL32(34, 39, 49, 255), s(16.0f));
    }

    // Título
    if (fonts_.title) ImGui::PushFont(fonts_.title);
    const char* brand = "SplitForge";
    const ImVec2 bSz = ImGui::CalcTextSize(brand);
    dl->AddText(ImVec2(center.x - bSz.x * 0.5f, logoP1.y + s(18.0f)), IM_COL32(238, 242, 248, 255), brand);
    if (fonts_.title) ImGui::PopFont();

    // Barra de progresso cobre animada e elegante
    float prog = 0.1f;
    std::string stage;
    {
        std::lock_guard<std::mutex> lock(asyncMu_);
        prog  = startupProgress_;
        stage = startupStageText_;
    }

    const float barW = s(310.0f);
    const float barH = s(5.0f);
    const ImVec2 barP0(center.x - barW * 0.5f, logoP1.y + s(70.0f));
    const ImVec2 barP1(barP0.x + barW, barP0.y + barH);
    dl->AddRectFilled(barP0, barP1, IM_COL32(36, 41, 51, 255), 3.0f);

    const float clamped = std::clamp(prog, 0.08f, 1.0f);
    dl->AddRectFilled(barP0, ImVec2(barP0.x + barW * clamped, barP1.y), IM_COL32(228, 123, 46, 255), 3.0f);

    // Brilho animado suave deslizando pela parte preenchida da barra de progresso
    const float t = std::fmod(static_cast<float>(ImGui::GetTime()) * 1.15f, 1.0f);
    const float shimX = barP0.x + (barW * clamped) * t;
    const float shimW = s(48.0f);
    dl->PushClipRect(barP0, ImVec2(barP0.x + barW * clamped, barP1.y), true);
    dl->AddRectFilled(ImVec2(shimX - shimW * 0.5f, barP0.y), ImVec2(shimX + shimW * 0.5f, barP1.y),
                      IM_COL32(255, 190, 120, 110), 3.0f);
    dl->PopClipRect();

    if (fonts_.small) ImGui::PushFont(fonts_.small);
    const ImVec2 stSz = ImGui::CalcTextSize(stage.c_str());
    dl->AddText(ImVec2(center.x - stSz.x * 0.5f, barP1.y + s(14.0f)), IM_COL32(150, 160, 176, 255), stage.c_str());
    if (fonts_.small) ImGui::PopFont();
}

void SplitForgeApp::draw_closing_overlay() {
    ImDrawList* fg = ImGui::GetForegroundDrawList();
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    const ImVec2 p0 = vp->WorkPos;
    const ImVec2 p1(p0.x + vp->WorkSize.x, p0.y + vp->WorkSize.y);
    fg->AddRectFilled(p0, p1, IM_COL32(10, 12, 16, 205));

    const float cardW = s(380.0f), cardH = s(96.0f);
    const ImVec2 c0(p0.x + (vp->WorkSize.x - cardW) * 0.5f, p0.y + (vp->WorkSize.y - cardH) * 0.5f);
    const ImVec2 c1(c0.x + cardW, c0.y + cardH);
    fg->AddRectFilled(c0, c1, IM_COL32(24, 27, 34, 255), s(8.0f));
    fg->AddRect(c0, c1, IM_COL32(52, 60, 74, 255), s(8.0f));

    if (fonts_.heading) ImGui::PushFont(fonts_.heading);
    const char* title = "Fechando conexões…";
    const ImVec2 tsz = ImGui::CalcTextSize(title);
    fg->AddText(ImVec2(c0.x + (cardW - tsz.x) * 0.5f, c0.y + s(22.0f)), IM_COL32(238, 242, 248, 255), title);
    if (fonts_.heading) ImGui::PopFont();

    // Barra indeterminada simples
    const ImVec2 b0(c0.x + s(28.0f), c1.y - s(26.0f));
    const ImVec2 b1(c1.x - s(28.0f), b0.y + s(5.0f));
    fg->AddRectFilled(b0, b1, IM_COL32(38, 44, 54, 255), 3.0f);
    const float t = std::fmod(static_cast<float>(ImGui::GetTime()) * 0.8f, 1.0f);
    const float segW = (b1.x - b0.x) * 0.3f;
    const float x0 = b0.x + (b1.x - b0.x - segW) * t;
    fg->AddRectFilled(ImVec2(x0, b0.y), ImVec2(x0 + segW, b1.y), IM_COL32(228, 123, 46, 255), 3.0f);
}

void SplitForgeApp::draw_busy_modal_overlay() {
    ImDrawList* fg = ImGui::GetForegroundDrawList();
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    const ImVec2 p0 = vp->WorkPos;
    const ImVec2 p1(p0.x + vp->WorkSize.x, p0.y + vp->WorkSize.y);

    fg->AddRectFilled(p0, p1, IM_COL32(10, 12, 16, 195));

    std::string title, step;
    float prog = 0.2f;
    {
        std::lock_guard<std::mutex> lock(asyncMu_);
        title = busyTitle_;
        step  = busyStepText_;
        prog  = busyProgress_;
    }

    const float cardW = s(480.0f), cardH = s(174.0f);
    const ImVec2 c0(p0.x + (vp->WorkSize.x - cardW) * 0.5f, p0.y + (vp->WorkSize.y - cardH) * 0.5f);
    const ImVec2 c1(c0.x + cardW, c0.y + cardH);

    fg->AddRectFilled(c0, c1, IM_COL32(24, 27, 34, 255), s(8.0f));
    fg->AddRect(c0, c1, IM_COL32(52, 60, 74, 255), s(8.0f));

    if (brandLogoTex_.valid()) {
        fg->AddImage(brandLogoTex_.id(), ImVec2(c0.x + s(22.0f), c0.y + s(22.0f)), ImVec2(c0.x + s(64.0f), c0.y + s(64.0f)));
    }

    if (fonts_.heading) ImGui::PushFont(fonts_.heading);
    fg->AddText(ImVec2(c0.x + s(78.0f), c0.y + s(26.0f)), IM_COL32(238, 242, 248, 255), title.c_str());
    if (fonts_.heading) ImGui::PopFont();

    if (fonts_.small) ImGui::PushFont(fonts_.small);
    fg->AddText(ImVec2(c0.x + s(78.0f), c0.y + s(56.0f)), IM_COL32(146, 156, 172, 255), "Preparando as telas…");
    if (fonts_.small) ImGui::PopFont();

    const ImVec2 b0(c0.x + s(22.0f), c0.y + s(104.0f));
    const ImVec2 b1(c1.x - s(22.0f), b0.y + s(6.0f));
    fg->AddRectFilled(b0, b1, IM_COL32(38, 44, 54, 255), 3.0f);
    const float fillW = (b1.x - b0.x) * std::clamp(prog, 0.08f, 1.0f);
    fg->AddRectFilled(b0, ImVec2(b0.x + fillW, b1.y), IM_COL32(228, 123, 46, 255), 3.0f);

    fg->AddText(ImVec2(c0.x + s(22.0f), b1.y + s(14.0f)), IM_COL32(204, 212, 224, 255), step.c_str());
}

}  // namespace sf
