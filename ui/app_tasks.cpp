// Tarefas em segundo plano: inicialização/rescan, arte da Steam, preflight, iniciar/parar sessão e aplicação dos resultados na UI.
#include "ui/app_ui_internal.hpp"

namespace sf {

using namespace ui_detail;

void SplitForgeApp::begin_async_startup(bool isRescan) {
    // Pedido feito enquanto outra varredura roda não é descartado: fica na fila e roda de novo ao terminar
    if (!scanQueue_.request()) {
        Logger::instance().debug("App", "Nova varredura pedida durante outra; vai rodar de novo ao terminar.");
        return;
    }
    start_startup_worker(isRescan);
}

void SplitForgeApp::start_startup_worker(bool isRescan) {
    // A varredura anterior já terminou (o resultado foi aplicado antes de chegar aqui), então o join é imediato
    if (startupThread_.joinable()) startupThread_.join();
    startupInProgress_.store(true);
    startupReadyToApply_.store(false);

    {
        std::lock_guard<std::mutex> lock(asyncMu_);
        startupStageText_ = isRescan ? "Atualizando biblioteca e dispositivos…" : "Verificando backups e configurações…";
        startupProgress_  = 0.12f;
    }

    const fs::path exeDirCopy       = exeDir_;
    const fs::path appDataDirCopy   = appDataDir_;
    const fs::path settingsPathCopy = settingsPath_;
    // Só a primeira carga lê settings.json do disco. Uma nova varredura usa as configurações que a UI já tem
    // (inclusive jogos e pastas que acabaram de ser adicionados) e o resultado NÃO sobrescreve settings_.
    const bool        loadSettingsFromDisk = !isRescan && !startupComplete_.load();
    const AppSettings settingsSnapshot     = settings_;

    startupThread_ = std::thread([this, isRescan, exeDirCopy, appDataDirCopy, settingsPathCopy,
                                  loadSettingsFromDisk, settingsSnapshot]() {
        const uint64_t tBootStart = GetTickCount64();
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        StartupPayload payload;

        auto set_progress = [&](const std::string& txt, float p) {
            std::lock_guard<std::mutex> lock(asyncMu_);
            startupStageText_ = txt;
            startupProgress_  = p;
        };

        if (!isRescan) {
            payload.recoveredBackups = BackupJournal::recover_pending_journals(appDataDirCopy / L"backups");
        }

        set_progress("Carregando perfis e biblioteca…", 0.30f);
        // Uma exceção aqui (arquivo de terceiro corrompido, disco com erro) chamaria std::terminate e fecharia o app
        // em toda abertura. Com o try, a UI abre com o que deu para carregar e o motivo fica no log.
        try {
        GameLibrary libLocal;
        if (loadSettingsFromDisk) {
            libLocal.load_settings(settingsPathCopy, payload.settings);
        } else {
            payload.settings = settingsSnapshot;
        }
        payload.settingsFromDisk = loadSettingsFromDisk;

        ProfileManager pmLocal;
        payload.profiles = pmLocal.load_all_profiles({
            exeDirCopy / L"profiles",
            appDataDirCopy / L"profiles",
        });

        set_progress("Detectando controles, monitores e rede…", 0.55f);
        payload.monitors        = WindowManager::enumerate_monitors();
        DeviceManager dmLocal;
        payload.audioDevices    = dmLocal.enumerate_audio_outputs();
        payload.hidGamepads     = dmLocal.enumerate_hid_gamepads();
        payload.xinputSlots     = dmLocal.poll_xinput_slots();
        payload.networkAdapters = LanNetwork::enumerate_ipv4_adapters();
        // Procura o RetroBat nos discos aqui, fora da thread da UI (varre todas as unidades e pode demorar em HD/USB lento)
        payload.retrobatRoots   = RetroBatSync::find_connected_retrobat_roots();

        set_progress(isRescan ? "Atualizando a biblioteca de jogos…" : "Carregando a biblioteca de jogos…", 0.78f);
        payload.games = libLocal.scan_all_games(payload.settings, {}, isRescan);
        for (auto& g : payload.games) {
            if (const auto* matched = ProfileManager::match_profile(payload.profiles, g)) {
                g.matchedProfileId = matched->id;
            }
        }

        set_progress("Carregando capas…", 0.92f);
        payload.steamCacheDirs = TextureManager::discover_steam_cache_dirs();
        int heroesFound = 0, logosFound = 0, iconsFound = 0;
        for (const auto& g : payload.games) {
            bool hasSteamIco = false;
            if (g.steamAppId != 0 && g.steamAppId != 480) {
                auto art = TextureManager::find_steam_art(g.steamAppId, payload.steamCacheDirs);
                if (!art.heroPath.empty()) ++heroesFound;
                if (!art.logoPath.empty()) ++logosFound;
                if (!art.iconPath.empty()) { ++iconsFound; hasSteamIco = true; }
                if (!art.heroPath.empty() || !art.logoPath.empty() || !art.headerPath.empty() || !art.iconPath.empty()) {
                    payload.artByGameId[g.id] = std::move(art);
                }
            }
            if (!hasSteamIco) {
                // Resolve antes o exe do ícone FORA da thread de UI para o draw_sidebar() fazer ZERO I/O de disco por frame!
                fs::path iconExe = find_preferred_icon_exe(g.installDir, g.executablePath);
                payload.sidebarIconExeByGameId[g.id] = iconExe.empty() ? g.executablePath : std::move(iconExe);
            }
        }

        Logger::instance().info(
            "App",
            std::string(isRescan ? "Nova varredura" : "Inicialização") + " concluída em " +
                std::to_string(GetTickCount64() - tBootStart) + " ms (capas: " +
                std::to_string(heroesFound) + " banners, " + std::to_string(logosFound) +
                " logos, " + std::to_string(iconsFound) + " ícones da Steam).");
        } catch (const std::exception& e) {
            Logger::instance().error("App", std::string("Falha ao carregar a biblioteca: ") + e.what());
        } catch (...) {
            Logger::instance().error("App", "Falha desconhecida ao carregar a biblioteca.");
        }

        {
            std::lock_guard<std::mutex> lock(asyncMu_);
            pendingStartup_   = std::move(payload);
            startupStageText_ = "Pronto.";
            startupProgress_  = 1.0f;
        }
        // startupInProgress_ só volta a false quando a UI aplicar o resultado (e não houver outra varredura na fila)
        startupReadyToApply_.store(true);
        CoUninitialize();
    });
}

void SplitForgeApp::begin_async_art_fetch() {
    // Cada AppID pode levar alguns segundos para baixar: esperar a busca anterior aqui (join) congelava a
    // janela depois de cada nova varredura. Fica marcado e roda de novo quando ela terminar.
    if (artFetchRunning_.load()) {
        artFetchAgain_ = true;
        return;
    }
    struct MissingArtJob {
        std::string  gameId;
        uint32_t     steamAppId = 0;
        GameArtPaths currentArt;
    };
    std::vector<MissingArtJob> jobs;
    for (const auto& g : games_) {
        if (g.steamAppId == 0 || g.steamAppId == 480) continue;
        GameArtPaths cur{};
        if (auto it = artByGameId_.find(g.id); it != artByGameId_.end()) {
            cur = it->second;
        }
        if (cur.heroPath.empty() || cur.logoPath.empty()) {
            jobs.push_back({g.id, g.steamAppId, std::move(cur)});
        }
    }
    if (jobs.empty()) return;

    if (artFetchThread_.joinable()) artFetchThread_.join();
    const fs::path cacheRoot = default_art_cache_dir();
    artFetchRunning_.store(true);
    artFetchThread_ = std::thread([this, jobs = std::move(jobs), cacheRoot]() mutable {
        std::unordered_map<std::string, GameArtPaths> updated;
        for (auto& job : jobs) {
            if (stopRequested_.load()) break;
            if (fetch_missing_steam_cdn_art(job.steamAppId, cacheRoot, job.currentArt, &stopRequested_)) {
                Logger::instance().info("Art", "Capa oficial da Steam baixada para o AppID externo " +
                                                   std::to_string(job.steamAppId) + ".");
                updated[job.gameId] = job.currentArt;
            }
        }
        if (!updated.empty() && !stopRequested_.load()) {
            std::lock_guard<std::mutex> lock(asyncMu_);
            for (auto& [k, v] : updated) pendingArtUpdates_[k] = std::move(v);
            artFetchReady_.store(true);
        }
        artFetchRunning_.store(false);
    });
}

void SplitForgeApp::on_user_activity() {
    lastActivityTick_ = GetTickCount64();
}

void SplitForgeApp::on_window_minimized(bool minimized) {
    windowMinimized_ = minimized;
    if (minimized) {
        textures_.evict_large_textures();
    } else {
        lastActivityTick_ = GetTickCount64();
    }
}

void SplitForgeApp::poll_background_tasks() {
    poll_async_tasks();
}

void SplitForgeApp::tick_background_session() {
    if (!sessionMgr_.is_running()) {
        if (sessionWasRunning_) {
            sessionWasRunning_ = false;
            if (retrobatAutoExitAfterSession_) {
                Logger::instance().info("RetroBat", "Sessão encerrada; voltando ao RetroBat.");
                wantsExit_.store(true);
            }
        }
        return;
    }
    sessionWasRunning_ = true;
    if (busyOverlayActive_.load()) return;
    const uint64_t now = GetTickCount64();
    if (now - lastSessionTick_ >= 250) {
        lastSessionTick_ = now;
        sessionMgr_.tick();
        if (sessionMgr_.natural_end_pending()) {
            // Todos os jogos fecharam: encerra em segundo plano (antes rodava aqui e congelava a janela)
            begin_async_stop();
            return;
        }
        if (!sessionMgr_.is_running() && sessionWasRunning_) {
            sessionWasRunning_ = false;
            if (retrobatAutoExitAfterSession_) {
                Logger::instance().info("RetroBat", "Todas as cópias fecharam; voltando ao RetroBat.");
                wantsExit_.store(true);
            }
        }
    }
}

bool SplitForgeApp::has_live_activity() const {
    // Coisas que mudam sozinhas na tela (ping, pacotes, telemetria, progresso, logs chegando):
    // no modo econômico continuam atualizando a ~4,5 quadros/s mesmo sem mexer no mouse
    if (sessionMgr_.is_running() || netTasksPending_.load() > 0 || directNetBusy_.load() || retrobatBusy_.load()) return true;
    if (startupInProgress_.load() || busyOverlayActive_.load() || closing_) return true;
    // Aba Logs: só conta como atividade quando chegou log novo desde o último quadro desenhado
    if (navView_ == MainNavView::Logs && Logger::instance().revision() != logRevision_) return true;
    return directTunnel_.get_status().running;
}

uint64_t SplitForgeApp::idle_signature() {
    using ui_logic::mix_signature;
    const uint64_t now = GetTickCount64();
    // Conexão/desconexão de controle: confere no máximo 1x por segundo (o render_frame faz o polling completo)
    if (!windowMinimized_ && !sessionMgr_.is_running() && now - lastIdlePadCheckTick_ >= 1000) {
        lastIdlePadCheckTick_ = now;
        const auto slots = deviceMgr_.poll_xinput_slots();
        uint64_t padMask = 0;
        for (int i = 0; i < 4; ++i) {
            if (slots[i].connected) padMask |= (1ULL << i);
        }
        idlePadMask_ = padMask;
        // Controles só HID (PS4/PS5 por Bluetooth etc.) não aparecem nos slots XInput
        idleHidSignature_ = DeviceManager::raw_device_list_signature();
    }
    uint64_t renderedPadMask = 0;
    for (int i = 0; i < 4; ++i) {
        if (xinputSlots_[i].connected) renderedPadMask |= (1ULL << i);
    }
    uint64_t h = 0;
    h = mix_signature(h, uiDirtySeq_);
    h = mix_signature(h, (!toastMessage_.empty() && now < toastUntilTick_) ? 1 : 0);  // Toast apareceu/expirou
    h = mix_signature(h, startupComplete_.load() ? 1 : 0);
    h = mix_signature(h, static_cast<uint64_t>(navView_));
    // Diferente do que está na tela = precisa desenhar (o render_frame vai repolar e atualizar)
    h = mix_signature(h, idlePadMask_ ^ renderedPadMask);
    h = mix_signature(h, (idleHidSignature_ != 0 && idleHidSignature_ != hidListSignature_) ? 1 : 0);
    h = mix_signature(h, hidListDirty_ ? 1 : 0);
    return h;
}

bool SplitForgeApp::needs_active_rendering() const {
    if (closing_) return true;  // Anima o "Fechando conexões..."
    if (windowMinimized_) return false;
    if (!startupComplete_.load() || startupInProgress_.load() || busyOverlayActive_.load()) return true;
    if (bindingPlayerIdx_ >= 0) return true;
    if (ui_logic::quick_mode_needs_full_rate(retrobatQuickMode_, GetForegroundWindow() == hostHwnd_,
                                             sessionMgr_.is_running())) {
        return true;
    }
    const uint64_t now = GetTickCount64();
    if (!toastMessage_.empty() && ui_logic::toast_needs_full_rate(now, toastShownTick_, toastUntilTick_)) return true;
    if (now - lastActivityTick_ < 1200) return true;
    return false;
}

LoadedTexture SplitForgeApp::get_game_sidebar_icon(const GameEntry& game) {
    if (auto it = artByGameId_.find(game.id); it != artByGameId_.end() && !it->second.iconPath.empty()) {
        LoadedTexture tex = textures_.get_or_load_image(it->second.iconPath, 64, 64, true);
        if (tex.valid()) return tex;
    }
    if (auto it = sidebarIconExeByGameId_.find(game.id); it != sidebarIconExeByGameId_.end() && !it->second.empty()) {
        LoadedTexture tex = textures_.get_or_load_exe_icon(it->second);
        if (tex.valid()) return tex;
    }
    return textures_.get_or_load_exe_icon(game.executablePath);
}

void SplitForgeApp::begin_async_preflight() {
    if (selectedGameIdx_ < 0 || selectedGameIdx_ >= static_cast<int>(games_.size())) {
        ++preflightGen_;  // Descarta resultado de um preflight ainda rodando para outro jogo
        preflight_ = PreflightReport{};
        preflightAppliedGen_  = preflightGen_.load();
        launchAfterPreflight_ = false;
        return;
    }

    PreflightRequest req;
    req.gen         = ++preflightGen_;
    req.game        = games_[selectedGameIdx_];
    req.profile     = activeProfile_;
    req.settings    = settings_;
    req.hookDll     = hookDllPath_;
    req.playerCount = playerCount_;

    // Uma thread de preflight por vez (guardada como membro e juntada no shutdown). Se já há uma rodando,
    // guarda só o pedido mais recente; ele começa assim que a atual terminar (ver poll_async_tasks).
    if (preflightRunning_) {
        queuedPreflight_    = std::move(req);
        hasQueuedPreflight_ = true;
        return;
    }
    start_preflight_worker(std::move(req));
}

void SplitForgeApp::start_preflight_worker(PreflightRequest req) {
    if (preflightThread_.joinable()) preflightThread_.join();  // Já terminou; join imediato
    preflightRunning_ = true;
    preflightThread_  = std::thread([this, req = std::move(req)]() {
        PreflightReport rep;
        if (!stopRequested_.load()) {
            CoInitializeEx(nullptr, COINIT_MULTITHREADED);
            rep = PreflightChecker::run_checks(req.game, req.profile, req.settings, req.hookDll, req.playerCount);
            CoUninitialize();
        }
        {
            std::lock_guard<std::mutex> lock(asyncMu_);
            pendingPreflight_  = std::move(rep);
            preflightReadyGen_ = req.gen;
        }
        preflightReady_.store(true);  // Sempre sinaliza o fim, para a UI juntar a thread e soltar a próxima da fila
    });
}

void SplitForgeApp::begin_async_launch() {
    if (busyOverlayActive_.load() || sessionMgr_.is_running()) return;
    if (selectedGameIdx_ < 0 || selectedGameIdx_ >= static_cast<int>(games_.size())) return;
    if (preflightAppliedGen_ != preflightGen_.load()) {
        // O preflight do jogo/ajuste atual ainda não voltou: preflight_ ainda é o do jogo anterior (ou vazio).
        // Inicia assim que ele chegar, se não tiver bloqueio.
        launchAfterPreflight_ = true;
        return;
    }
    if (preflight_.hasBlockers()) {
        // Também cobre o atalho do controle no modo RetroBat: com bloqueio no preflight não inicia
        show_toast("Resolva os itens em vermelho antes de iniciar.", true, 5000);
        return;
    }

    if (sessionWorker_.joinable()) sessionWorker_.join();

    // Atualiza os gamepads HID de forma síncrona (rápido, < 2ms) logo antes de criar o worker
    hidGamepads_ = deviceMgr_.enumerate_hid_gamepads();

    const GameEntry game       = games_[selectedGameIdx_];
    const GameProfile prof     = activeProfile_;
    const AppSettings set      = settings_;
    const auto allGamepads     = hidGamepads_;
    const bool coverTb         = coverTaskbar_;
    const fs::path dllPath     = hookDllPath_;
    const HWND hwndCopy        = hostHwnd_;
    std::vector<PlayerSlotConfig> activeSlots(playerSlots_.begin(), playerSlots_.begin() + playerCount_);

    {
        std::lock_guard<std::mutex> lock(asyncMu_);
        busyTitle_         = "Iniciando " + game.name;
        busyStepText_      = "Preparando as cópias do jogo…";
        busyResultErr_.clear();
        busyProgress_      = 0.05f;
        busyTaskIsLaunch_  = true;
        busyTaskSucceeded_ = false;
    }
    busyTaskFinished_.store(false);
    busyOverlayActive_.store(true);

    sessionWorker_ = std::thread([this, game, prof, set, activeSlots, allGamepads, coverTb, dllPath, hwndCopy]() {
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        std::string err;
        const bool ok = sessionMgr_.start_session(
            game, prof, set, activeSlots, allGamepads, coverTb, dllPath, hwndCopy, &err,
            [this](const std::string& step, float frac) {
                std::lock_guard<std::mutex> lock(asyncMu_);
                busyStepText_ = step;
                busyProgress_ = frac;
            });
        {
            std::lock_guard<std::mutex> lock(asyncMu_);
            busyTaskSucceeded_ = ok;
            busyResultErr_     = err;
        }
        busyTaskFinished_.store(true);
        CoUninitialize();
    });
}

void SplitForgeApp::begin_async_stop() {
    if (busyOverlayActive_.load() || !sessionMgr_.is_running()) return;
    if (sessionWorker_.joinable()) sessionWorker_.join();

    // Desconecta o WinEventHook e as hotkeys com segurança na thread de UI ANTES de o worker encerrar os processos!
    sessionMgr_.detach_ui_thread_hooks(hostHwnd_);

    {
        std::lock_guard<std::mutex> lock(asyncMu_);
        busyTitle_         = "Encerrando sessão";
        // O núcleo espera os jogos salvarem e fecharem sozinhos (até close_grace_ms, 15 s por padrão)
        busyStepText_      = "Aguardando os jogos salvarem…";
        busyResultErr_.clear();
        busyProgress_      = 0.45f;
        busyTaskIsLaunch_  = false;
        busyTaskSucceeded_ = true;
    }
    busyTaskFinished_.store(false);
    busyOverlayActive_.store(true);

    sessionWorker_ = std::thread([this]() {
        sessionMgr_.stop_session();
        {
            std::lock_guard<std::mutex> lock(asyncMu_);
            busyStepText_      = "Backups restaurados com segurança.";
            busyProgress_      = 1.0f;
            busyTaskSucceeded_ = true;
        }
        busyTaskFinished_.store(true);
    });
}

void SplitForgeApp::poll_async_tasks() {
    // 1. Aplica o resultado concluído da inicialização/nova varredura na thread de UI
    if (startupReadyToApply_.exchange(false)) {
        ++uiDirtySeq_;  // Algo visível mudou (usado pelo modo econômico)
        if (startupThread_.joinable()) startupThread_.join();
        StartupPayload p;
        {
            std::lock_guard<std::mutex> lock(asyncMu_);
            p = std::move(pendingStartup_);
        }

        const std::string prevSelectedId =
            (selectedGameIdx_ >= 0 && selectedGameIdx_ < static_cast<int>(games_.size()))
                ? games_[selectedGameIdx_].id
                : "";

        // Configurações: só a primeira carga (lida do disco) substitui settings_. Numa nova varredura a UI é a dona
        // das configurações; aplicar a cópia antiga desfaria o que o usuário mudou durante a varredura.
        const bool firstLoad = p.settingsFromDisk;
        if (firstLoad) {
            settings_ = std::move(p.settings);
        }
        profiles_       = std::move(p.profiles);
        games_          = std::move(p.games);
        if (!firstLoad) {
            // A varredura filtrou com a cópia das configurações tirada quando começou: o que foi ocultado ou
            // removido durante ela voltaria para a lista. Filtra de novo com o estado atual.
            games_.erase(std::remove_if(games_.begin(), games_.end(),
                                        [&](const GameEntry& g) {
                                            if (std::find(settings_.hiddenGameIds.begin(), settings_.hiddenGameIds.end(),
                                                          g.id) != settings_.hiddenGameIds.end()) {
                                                return true;
                                            }
                                            if (g.source != GameSource::Manual || removedManualExesLower_.empty()) return false;
                                            const std::string exeLow = to_lower_ascii(wide_to_utf8(g.executablePath.wstring()));
                                            return std::find(removedManualExesLower_.begin(), removedManualExesLower_.end(),
                                                             exeLow) != removedManualExesLower_.end();
                                        }),
                         games_.end());
        }
        monitors_       = std::move(p.monitors);
        audioDevices_   = std::move(p.audioDevices);
        hidGamepads_     = std::move(p.hidGamepads);
        xinputSlots_     = p.xinputSlots;
        networkAdapters_ = std::move(p.networkAdapters);
        steamCacheDirs_  = std::move(p.steamCacheDirs);
        artByGameId_    = std::move(p.artByGameId);
        sidebarIconExeByGameId_ = std::move(p.sidebarIconExeByGameId);
        lastActivityTick_ = GetTickCount64();

        if (firstLoad) {
            copy_to_buf(coldClientPathBuf_, sizeof(coldClientPathBuf_), wide_to_utf8(settings_.coldClientDir.wstring()));
            copy_to_buf(goldbergPathBuf_,   sizeof(goldbergPathBuf_),   wide_to_utf8(settings_.goldbergDir.wstring()));
            copy_to_buf(instanceRootBuf_,   sizeof(instanceRootBuf_),   wide_to_utf8(settings_.customInstanceRoot.wstring()));
            aspectFitMode_ = static_cast<AspectFitMode>(std::clamp(settings_.aspectFitMode, 0, 4));
        }

        if (primaryMonitorIdx_ >= static_cast<int>(monitors_.size())) primaryMonitorIdx_ = 0;
        // RetroBat encontrados na varredura (feita na thread de trabalho) + pastas escolhidas manualmente nesta execução
        {
            std::vector<fs::path> roots = std::move(p.retrobatRoots);
            for (const auto& manual : manualRetroBatRoots_) {
                if (std::find(roots.begin(), roots.end(), manual) == roots.end()) roots.push_back(manual);
            }
            detectedRetroBatRoots_ = std::move(roots);
        }

        // Se foi aberto pelo RetroBat para um jogo específico, garante que ele exista em games_ e o seleciona!
        int retrobatPick = -1;
        if (retrobatReq_.active && retrobatReq_.entry.action == "launch_game") {
            const std::string wantId  = retrobatReq_.entry.gameId;
            const std::string wantExe = to_lower_ascii(wide_to_utf8(retrobatReq_.entry.executablePath.wstring()));
            for (size_t i = 0; i < games_.size(); ++i) {
                if ((!wantId.empty() && games_[i].id == wantId) ||
                    (!wantExe.empty() && to_lower_ascii(wide_to_utf8(games_[i].executablePath.wstring())) == wantExe)) {
                    retrobatPick = static_cast<int>(i);
                    break;
                }
            }
            std::error_code ec;
            if (retrobatPick < 0 && !retrobatReq_.entry.executablePath.empty() &&
                fs::is_regular_file(retrobatReq_.entry.executablePath, ec)) {
                GameEntry directEntry = library_.build_entry_from_exe(retrobatReq_.entry.executablePath);
                if (!retrobatReq_.entry.name.empty()) directEntry.name = retrobatReq_.entry.name;
                if (retrobatReq_.entry.steamAppId != 0) directEntry.steamAppId = retrobatReq_.entry.steamAppId;
                if (const auto* matched = ProfileManager::match_profile(profiles_, directEntry)) {
                    directEntry.matchedProfileId = matched->id;
                }
                if (directEntry.steamAppId != 0 && directEntry.steamAppId != 480) {
                    artByGameId_[directEntry.id] = TextureManager::find_steam_art(directEntry.steamAppId, steamCacheDirs_);
                }
                retrobatPick = static_cast<int>(games_.size());
                games_.push_back(std::move(directEntry));
            }
        }

        auto_pair_player_controllers();
        recompute_slot_rects();

        if (!games_.empty()) {
            int pick = retrobatPick;
            if (pick < 0 && !prevSelectedId.empty()) {
                for (size_t i = 0; i < games_.size(); ++i) {
                    if (games_[i].id == prevSelectedId) { pick = static_cast<int>(i); break; }
                }
            }
            if (pick < 0) {
                pick = 0;
                for (size_t i = 0; i < games_.size(); ++i) {
                    if (!games_[i].matchedProfileId.empty()) { pick = static_cast<int>(i); break; }
                }
            }
            if (!firstLoad && !prevSelectedId.empty() && games_[pick].id == prevSelectedId) {
                // Mesmo jogo de antes: mantém o perfil em edição (inclusive o que ainda não foi salvo, como a
                // porta do anfitrião vinda de um convite de rede) e só refaz a checagem.
                selectedGameIdx_ = pick;
                begin_async_preflight();
            } else {
                select_game(pick);
            }
        } else {
            selectedGameIdx_ = -1;
        }

        if (p.recoveredBackups > 0) {
            show_toast("Recuperado(s) " + std::to_string(p.recoveredBackups) + " backup(s) pendente(s).", false, 6500);
        }
        startupComplete_.store(true);
        begin_async_art_fetch();

        // Pedido de nova varredura que chegou enquanto esta rodava: roda de novo agora com as configurações atuais
        if (scanQueue_.finish() && !stopRequested_.load()) {
            start_startup_worker(true);
        } else {
            startupInProgress_.store(false);
        }

        if (retrobatAutoLaunchPending_ && selectedGameIdx_ >= 0) {
            retrobatAutoLaunchPending_ = false;
            recompute_slot_rects();
            begin_async_launch();
        }
    }

    // 1a. Toast publicado por alguma thread de trabalho (ex.: sincronização do RetroBat)
    {
        std::lock_guard<std::mutex> lock(asyncMu_);
        if (pendingToastReady_) {
            pendingToastReady_ = false;
            show_toast(std::move(pendingToastMessage_), pendingToastIsError_, pendingToastMs_);
        }
    }

    // 1b. Aplica qualquer arte da CDN do Steam baixada em segundo plano para jogos externos (sem bloquear)
    if (artFetchReady_.exchange(false)) {
        ++uiDirtySeq_;  // Algo visível mudou (usado pelo modo econômico)
        std::unordered_map<std::string, GameArtPaths> updates;
        {
            std::lock_guard<std::mutex> lock(asyncMu_);
            updates.swap(pendingArtUpdates_);
        }
        for (auto& [gid, art] : updates) {
            artByGameId_[gid] = std::move(art);
        }
    }
    if (artFetchAgain_ && !artFetchRunning_.load() && !stopRequested_.load()) {
        artFetchAgain_ = false;
        begin_async_art_fetch();
    }

    // 2. Aplica a checagem de preflight assíncrona concluída (só se ainda for a do pedido mais recente)
    if (preflightReady_.exchange(false)) {
        ++uiDirtySeq_;  // Algo visível mudou (usado pelo modo econômico)
        if (preflightThread_.joinable()) preflightThread_.join();
        preflightRunning_ = false;
        {
            std::lock_guard<std::mutex> lock(asyncMu_);
            if (preflightReadyGen_ == preflightGen_.load()) {
                preflight_ = std::move(pendingPreflight_);
                preflightAppliedGen_ = preflightReadyGen_;
            }
        }
        if (launchAfterPreflight_ && preflightAppliedGen_ == preflightGen_.load()) {
            launchAfterPreflight_ = false;
            begin_async_launch();  // Agora com o resultado do jogo/ajuste atual
        }
        if (hasQueuedPreflight_ && !stopRequested_.load()) {
            hasQueuedPreflight_ = false;
            if (queuedPreflight_.gen == preflightGen_.load()) {
                start_preflight_worker(std::move(queuedPreflight_));
            }
        }
    }

    // 3. Finaliza na thread de UI a tarefa assíncrona de iniciar ou parar que terminou
    if (busyTaskFinished_.exchange(false)) {
        ++uiDirtySeq_;  // Algo visível mudou (usado pelo modo econômico)
        if (sessionWorker_.joinable()) sessionWorker_.join();
        bool isLaunch = false, ok = false;
        std::string err;
        {
            std::lock_guard<std::mutex> lock(asyncMu_);
            isLaunch = busyTaskIsLaunch_;
            ok       = busyTaskSucceeded_;
            err      = busyResultErr_;
        }
        busyOverlayActive_.store(false);

        if (isLaunch && closing_ && sessionMgr_.is_running()) {
            // A janela foi fechada enquanto as cópias abriam: o begin_close() não pôde encerrar naquela hora
            // (a subida estava em andamento), então encerra agora em vez de deixar os jogos abertos.
            begin_async_stop();
        } else if (isLaunch) {
            if (ok) {
                lastLaunchError_.clear();
                sessionWasRunning_ = true;
                sessionMgr_.attach_ui_thread_hooks(hostHwnd_, settings_);
                show_toast("Sessão ativa — Ctrl+Home teclado/mouse  •  Ctrl+M 16:9  •  Ctrl+R ajusta  •  Ctrl+Q encerra", false, 7500);
                if (minimizeOnLaunch_ && hostHwnd_) {
                    textures_.evict_large_textures();
                    ShowWindow(hostHwnd_, SW_MINIMIZE);
                }
            } else {
                // A mensagem do núcleo pode ser longa: o texto inteiro fica no quadro abaixo do botão de jogar
                lastLaunchError_ = ui_logic::friendly_error_text(err);
                show_toast("Não foi possível iniciar. O motivo completo está abaixo do botão de jogar.", true, 8000);
            }
        } else {
            sessionWasRunning_ = false;
            if (retrobatAutoExitAfterSession_) {
                wantsExit_.store(true);
            } else {
                if (hostHwnd_ && IsIconic(hostHwnd_)) ShowWindow(hostHwnd_, SW_RESTORE);
                show_toast("Sessão encerrada e backups restaurados.", false, 5000);
            }
        }
    }
}

}  // namespace sf
