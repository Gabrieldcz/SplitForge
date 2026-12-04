#include "ui/app_ui.hpp"

#include "core/diagnostics/logger.hpp"
#include "core/patcher/backup_journal.hpp"
#include "core/steam_emu/steam_emu_manager.hpp"
#include "shared/utf8_util.hpp"

#include <commdlg.h>
#include <imgui.h>
#include <shellapi.h>
#include <shlobj.h>
#include <xinput.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace sf {

namespace fs = std::filesystem;

namespace {

fs::path get_exe_dir() {
    wchar_t buf[MAX_PATH * 2]{};
    GetModuleFileNameW(nullptr, buf, MAX_PATH * 2);
    return fs::path(buf).parent_path();
}

std::string join_args(const std::vector<std::string>& args) {
    std::string out;
    for (size_t i = 0; i < args.size(); ++i) {
        if (i > 0) out += " ";
        out += args[i];
    }
    return out;
}

std::vector<std::string> split_args(const std::string& line) {
    std::vector<std::string> out;
    std::string cur;
    bool inQuotes = false;
    for (char c : line) {
        if (c == '"') {
            inQuotes = !inQuotes;
        } else if (!inQuotes && (c == ' ' || c == '\t')) {
            if (!cur.empty()) {
                out.push_back(cur);
                cur.clear();
            }
        } else {
            cur.push_back(c);
        }
    }
    if (!cur.empty()) out.push_back(cur);
    return out;
}

void copy_to_buf(char* dst, size_t dstSize, const std::string& src) {
    if (!dst || dstSize == 0) return;
    const size_t n = std::min(src.size(), dstSize - 1);
    std::memcpy(dst, src.data(), n);
    dst[n] = '\0';
}

std::string format_hotkey_label(uint32_t mod, uint32_t vk) {
    std::string s;
    if (mod & MOD_CONTROL) s += "Ctrl+";
    if (mod & MOD_ALT)     s += "Alt+";
    if (mod & MOD_SHIFT)   s += "Shift+";
    if (vk >= 'A' && vk <= 'Z') s.push_back(static_cast<char>(vk));
    else if (vk >= VK_F1 && vk <= VK_F12) s += "F" + std::to_string(vk - VK_F1 + 1);
    else s += "VK_" + std::to_string(vk);
    return s;
}

// 12 cores de identidade de jogador distintas e de alto contraste (até 6 jogadores por monitor, 12 com vários monitores)
constexpr int kPlayerPaletteSize = 12;

const ImVec4 kPlayerAccentVec[kPlayerPaletteSize] = {
    ImVec4(0.894f, 0.482f, 0.180f, 1.0f),  // P1  Cobre        #E47B2E
    ImVec4(0.290f, 0.565f, 0.851f, 1.0f),  // P2  Azul-céu     #4A90D9
    ImVec4(0.247f, 0.659f, 0.463f, 1.0f),  // P3  Esmeralda    #3FA876
    ImVec4(0.620f, 0.435f, 0.839f, 1.0f),  // P4  Violeta      #9E6FD6
    ImVec4(0.902f, 0.714f, 0.231f, 1.0f),  // P5  Dourado      #E6B63B
    ImVec4(0.878f, 0.353f, 0.478f, 1.0f),  // P6  Coral        #E05A7A
    ImVec4(0.200f, 0.710f, 0.784f, 1.0f),  // P7  Ciano        #33B5C8
    ImVec4(0.510f, 0.769f, 0.235f, 1.0f),  // P8  Lima         #82C43C
    ImVec4(0.941f, 0.541f, 0.294f, 1.0f),  // P9  Âmbar        #F08A4B
    ImVec4(0.420f, 0.486f, 0.902f, 1.0f),  // P10 Índigo       #6B7CE6
    ImVec4(0.235f, 0.769f, 0.655f, 1.0f),  // P11 Verde-água   #3CC4A7
    ImVec4(0.788f, 0.392f, 0.722f, 1.0f),  // P12 Orquídea     #C964B8
};

const ImU32 kPlayerFillU32[kPlayerPaletteSize] = {
    IM_COL32(228, 123, 46, 56),
    IM_COL32(74, 144, 217, 56),
    IM_COL32(63, 168, 118, 56),
    IM_COL32(158, 111, 214, 56),
    IM_COL32(230, 182, 59, 56),
    IM_COL32(224, 90, 122, 56),
    IM_COL32(51, 181, 200, 56),
    IM_COL32(130, 196, 60, 56),
    IM_COL32(240, 138, 75, 56),
    IM_COL32(107, 124, 230, 56),
    IM_COL32(60, 196, 167, 56),
    IM_COL32(201, 100, 184, 56),
};

const ImU32 kPlayerBorderU32[kPlayerPaletteSize] = {
    IM_COL32(228, 123, 46, 235),
    IM_COL32(74, 144, 217, 235),
    IM_COL32(63, 168, 118, 235),
    IM_COL32(158, 111, 214, 235),
    IM_COL32(230, 182, 59, 235),
    IM_COL32(224, 90, 122, 235),
    IM_COL32(51, 181, 200, 235),
    IM_COL32(130, 196, 60, 235),
    IM_COL32(240, 138, 75, 235),
    IM_COL32(107, 124, 230, 235),
    IM_COL32(60, 196, 167, 235),
    IM_COL32(201, 100, 184, 235),
};

// Desenha uma textura com recorte que preserva a proporção, como o background-size: cover do CSS (zero esticamento!)
void draw_image_cover(ImDrawList* dl, const LoadedTexture& tex, ImVec2 p0, ImVec2 p1, ImU32 tint = IM_COL32(255, 255, 255, 255)) {
    if (!tex.valid()) return;
    const float boxW = p1.x - p0.x;
    const float boxH = p1.y - p0.y;
    if (boxW <= 1.0f || boxH <= 1.0f) return;

    const float boxAspect = boxW / boxH;
    const float texAspect = static_cast<float>(tex.width) / static_cast<float>(tex.height);

    ImVec2 uv0(0.0f, 0.0f), uv1(1.0f, 1.0f);
    if (texAspect > boxAspect) {
        const float keep = boxAspect / texAspect;
        const float crop = (1.0f - keep) * 0.5f;
        uv0.x = crop;
        uv1.x = 1.0f - crop;
    } else {
        const float keep = texAspect / boxAspect;
        // Puxa o recorte vertical um pouco para o centro-superior, onde ficam os personagens da arte hero
        const float crop = (1.0f - keep) * 0.35f;
        uv0.y = crop;
        uv1.y = crop + keep;
    }
    dl->AddImage(tex.id(), p0, p1, uv0, uv1, tint);
}

void draw_monitor_layout_icon(ImDrawList* dl, ImVec2 p0, ImVec2 p1, MonitorSplitLayout layout, int countOnMonitor,
                              bool isCustom, ImU32 lineCol, ImU32 fillCol) {
    const float w = p1.x - p0.x;
    const float h = p1.y - p0.y;
    const float g = 2.0f;
    auto cell = [&](float rx, float ry, float rw, float rh) {
        ImVec2 a(p0.x + rx * w + g * 0.5f, p0.y + ry * h + g * 0.5f);
        ImVec2 b(p0.x + (rx + rw) * w - g * 0.5f, p0.y + (ry + rh) * h - g * 0.5f);
        dl->AddRectFilled(a, b, fillCol, 2.0f);
        dl->AddRect(a, b, lineCol, 2.0f, 0, 1.1f);
    };
    if (isCustom) {
        cell(0.04f, 0.06f, 0.56f, 0.62f);
        cell(0.42f, 0.30f, 0.54f, 0.62f);
        return;
    }
    const int n = std::clamp(countOnMonitor, 1, kMaxPlayersPerMonitor);
    const SharedRect unit{0, 0, 1000, 1000};
    const auto rects = compute_single_monitor_rects(unit, n, layout, 0, AspectFitMode::FillSlot);
    for (const auto& r : rects) {
        cell(static_cast<float>(r.x) / 1000.0f, static_cast<float>(r.y) / 1000.0f,
             static_cast<float>(r.width) / 1000.0f, static_cast<float>(r.height) / 1000.0f);
    }
}

}  // namespace

SplitForgeApp::~SplitForgeApp() {
    if (artFetchThread_.joinable()) artFetchThread_.join();
    if (directNetThread_.joinable()) directNetThread_.join();
    directTunnel_.stop();
    if (startupThread_.joinable()) startupThread_.join();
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
    uiScale_      = std::clamp(uiScale, 0.85f, 2.2f);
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
    Logger::instance().info("App", "SplitForge starting up (fast cached boot, uiScale=" +
                                       std::to_string(static_cast<int>(std::round(uiScale_ * 100.0f))) + "%" +
                                       (retrobatReq_.active ? (", retrobatMode=" + retrobatReq_.mode) : "") + ").");

    textures_.init(d3dDevice_);
    brandLogoTex_ = textures_.get_or_load_image(exeDir_ / L"assets" / L"splitforge_logo.png", 128, 128, true);
    if (!brandLogoTex_.valid()) {
        brandLogoTex_ = textures_.get_or_load_image(exeDir_.parent_path() / L"assets" / L"splitforge_logo.png", 128, 128, true);
    }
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

void SplitForgeApp::on_device_reset(ID3D11Device* newDevice) {
    d3dDevice_ = newDevice;
    textures_.init(d3dDevice_);
    brandLogoTex_ = textures_.get_or_load_image(exeDir_ / L"assets" / L"splitforge_logo.png", 128, 128, true);
}

void SplitForgeApp::shutdown() {
    stopRequested_.store(true);
    if (retrobatWorker_.joinable()) retrobatWorker_.join();
    if (artFetchThread_.joinable()) artFetchThread_.join();
    if (directNetThread_.joinable()) directNetThread_.join();
    directTunnel_.stop();
    if (startupThread_.joinable()) startupThread_.join();
    if (sessionWorker_.joinable()) sessionWorker_.join();
    if (sessionMgr_.is_running()) {
        sessionMgr_.detach_ui_thread_hooks(hostHwnd_);
        sessionMgr_.stop_session();
    }
    if (startupComplete_.load()) {
        library_.save_settings(settingsPath_, settings_);
    }
    textures_.shutdown();
    Logger::instance().info("App", "SplitForge exited cleanly.");
}

void SplitForgeApp::begin_async_startup(bool isRescan) {
    if (startupInProgress_.exchange(true)) return;
    if (startupThread_.joinable()) startupThread_.join();
    startupReadyToApply_.store(false);

    {
        std::lock_guard<std::mutex> lock(asyncMu_);
        startupStageText_ = isRescan ? "Atualizando biblioteca e dispositivos..." : "Verificando backups e configuracoes...";
        startupProgress_  = 0.12f;
    }

    const fs::path exeDirCopy       = exeDir_;
    const fs::path appDataDirCopy   = appDataDir_;
    const fs::path settingsPathCopy = settingsPath_;

    startupThread_ = std::thread([this, isRescan, exeDirCopy, appDataDirCopy, settingsPathCopy]() {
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

        set_progress("Carregando perfis e biblioteca...", 0.30f);
        GameLibrary libLocal;
        libLocal.load_settings(settingsPathCopy, payload.settings);

        ProfileManager pmLocal;
        payload.profiles = pmLocal.load_all_profiles({
            exeDirCopy / L"profiles",
            appDataDirCopy / L"profiles",
        });

        set_progress("Detectando controles, monitores e rede...", 0.55f);
        payload.monitors        = WindowManager::enumerate_monitors();
        DeviceManager dmLocal;
        payload.audioDevices    = dmLocal.enumerate_audio_outputs();
        payload.hidGamepads     = dmLocal.enumerate_hid_gamepads();
        payload.xinputSlots     = dmLocal.poll_xinput_slots();
        payload.networkAdapters = LanNetwork::enumerate_ipv4_adapters();

        set_progress(isRescan ? "Reescaneando biblioteca de jogos..." : "Carregando biblioteca de jogos...", 0.78f);
        payload.games = libLocal.scan_all_games(payload.settings, {}, isRescan);
        for (auto& g : payload.games) {
            if (const auto* matched = ProfileManager::match_profile(payload.profiles, g)) {
                g.matchedProfileId = matched->id;
            }
        }

        set_progress("Carregando capas...", 0.92f);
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
            std::string(isRescan ? "Rescan" : "Startup") + " finished in " +
                std::to_string(GetTickCount64() - tBootStart) + " ms (art: " +
                std::to_string(heroesFound) + " heroes, " + std::to_string(logosFound) +
                " logos, " + std::to_string(iconsFound) + " Steam icons).");

        {
            std::lock_guard<std::mutex> lock(asyncMu_);
            pendingStartup_   = std::move(payload);
            startupStageText_ = "Pronto.";
            startupProgress_  = 1.0f;
        }
        startupReadyToApply_.store(true);
        startupInProgress_.store(false);
        CoUninitialize();
    });
}

void SplitForgeApp::begin_async_art_fetch() {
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
    artFetchThread_ = std::thread([this, jobs = std::move(jobs), cacheRoot]() mutable {
        std::unordered_map<std::string, GameArtPaths> updated;
        for (auto& job : jobs) {
            if (stopRequested_.load()) break;
            if (fetch_missing_steam_cdn_art(job.steamAppId, cacheRoot, job.currentArt, &stopRequested_)) {
                Logger::instance().info("Art", "Cached official Steam artwork for external AppID " +
                                                   std::to_string(job.steamAppId) + ".");
                updated[job.gameId] = job.currentArt;
            }
        }
        if (!updated.empty() && !stopRequested_.load()) {
            std::lock_guard<std::mutex> lock(asyncMu_);
            for (auto& [k, v] : updated) pendingArtUpdates_[k] = std::move(v);
            artFetchReady_.store(true);
        }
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
                Logger::instance().info("RetroBat", "Session ended; returning cleanly to RetroBat.");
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
        if (!sessionMgr_.is_running() && sessionWasRunning_) {
            sessionWasRunning_ = false;
            if (retrobatAutoExitAfterSession_) {
                Logger::instance().info("RetroBat", "All instances closed; returning cleanly to RetroBat.");
                wantsExit_.store(true);
            }
        }
    }
}

bool SplitForgeApp::needs_active_rendering() const {
    if (windowMinimized_) return false;
    if (!startupComplete_.load() || startupInProgress_.load() || busyOverlayActive_.load()) return true;
    if (bindingPlayerIdx_ >= 0 || retrobatQuickMode_) return true;
    const uint64_t now = GetTickCount64();
    if (!toastMessage_.empty() && now < toastUntilTick_) return true;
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
        preflight_ = PreflightReport{};
        return;
    }

    const uint64_t gen   = ++preflightGen_;
    const GameEntry game = games_[selectedGameIdx_];
    const GameProfile prof = activeProfile_;
    const AppSettings set  = settings_;
    const fs::path dll     = hookDllPath_;
    const int pCount       = playerCount_;

    std::thread([this, gen, game, prof, set, dll, pCount]() {
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        PreflightReport rep = PreflightChecker::run_checks(game, prof, set, dll, pCount);
        if (preflightGen_.load() == gen) {
            std::lock_guard<std::mutex> lock(asyncMu_);
            pendingPreflight_  = std::move(rep);
            preflightReadyGen_ = gen;
            preflightReady_.store(true);
        }
        CoUninitialize();
    }).detach();
}

void SplitForgeApp::begin_async_launch() {
    if (busyOverlayActive_.load() || sessionMgr_.is_running()) return;
    if (selectedGameIdx_ < 0 || selectedGameIdx_ >= static_cast<int>(games_.size())) return;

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
        busyStepText_      = "Preparando instancias...";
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
        busyTitle_         = "Encerrando sessao";
        busyStepText_      = "Fechando instancias e restaurando backups...";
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
            busyStepText_      = "Backups restaurados com seguranca.";
            busyProgress_      = 1.0f;
            busyTaskSucceeded_ = true;
        }
        busyTaskFinished_.store(true);
    });
}

void SplitForgeApp::poll_async_tasks() {
    // 1. Aplica o resultado concluído da inicialização/nova varredura na thread de UI
    if (startupReadyToApply_.exchange(false)) {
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

        settings_       = std::move(p.settings);
        profiles_       = std::move(p.profiles);
        games_          = std::move(p.games);
        monitors_       = std::move(p.monitors);
        audioDevices_   = std::move(p.audioDevices);
        hidGamepads_     = std::move(p.hidGamepads);
        xinputSlots_     = p.xinputSlots;
        networkAdapters_ = std::move(p.networkAdapters);
        steamCacheDirs_  = std::move(p.steamCacheDirs);
        artByGameId_    = std::move(p.artByGameId);
        sidebarIconExeByGameId_ = std::move(p.sidebarIconExeByGameId);
        lastActivityTick_ = GetTickCount64();

        copy_to_buf(coldClientPathBuf_, sizeof(coldClientPathBuf_), wide_to_utf8(settings_.coldClientDir.wstring()));
        copy_to_buf(goldbergPathBuf_,   sizeof(goldbergPathBuf_),   wide_to_utf8(settings_.goldbergDir.wstring()));
        copy_to_buf(instanceRootBuf_,   sizeof(instanceRootBuf_),   wide_to_utf8(settings_.customInstanceRoot.wstring()));
        aspectFitMode_ = static_cast<AspectFitMode>(std::clamp(settings_.aspectFitMode, 0, 4));

        if (primaryMonitorIdx_ >= static_cast<int>(monitors_.size())) primaryMonitorIdx_ = 0;
        detectedRetroBatRoots_ = RetroBatSync::find_connected_retrobat_roots();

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
            select_game(pick);
        } else {
            selectedGameIdx_ = -1;
        }

        if (p.recoveredBackups > 0) {
            toastMessage_   = "Recuperado(s) " + std::to_string(p.recoveredBackups) + " backup(s) pendente(s).";
            toastIsError_   = false;
            toastUntilTick_ = GetTickCount64() + 6500;
        }
        startupComplete_.store(true);
        begin_async_art_fetch();

        if (retrobatAutoLaunchPending_ && selectedGameIdx_ >= 0) {
            retrobatAutoLaunchPending_ = false;
            recompute_slot_rects();
            begin_async_launch();
        }
    }

    // 1b. Aplica qualquer arte da CDN do Steam baixada em segundo plano para jogos externos (sem bloquear)
    if (artFetchReady_.exchange(false)) {
        std::unordered_map<std::string, GameArtPaths> updates;
        {
            std::lock_guard<std::mutex> lock(asyncMu_);
            updates.swap(pendingArtUpdates_);
        }
        for (auto& [gid, art] : updates) {
            artByGameId_[gid] = std::move(art);
        }
    }

    // 2. Aplica a checagem de preflight assíncrona concluída
    if (preflightReady_.exchange(false)) {
        std::lock_guard<std::mutex> lock(asyncMu_);
        if (preflightReadyGen_ == preflightGen_.load()) {
            preflight_ = std::move(pendingPreflight_);
        }
    }

    // 3. Finaliza na thread de UI a tarefa assíncrona de iniciar ou parar que terminou
    if (busyTaskFinished_.exchange(false)) {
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

        if (isLaunch) {
            if (ok) {
                sessionWasRunning_ = true;
                sessionMgr_.attach_ui_thread_hooks(hostHwnd_, settings_);
                toastMessage_   = "Sessao ativa — Ctrl+Home teclado/mouse | Ctrl+M 16:9 | Ctrl+R ajusta | Ctrl+Q encerra";
                toastIsError_   = false;
                toastUntilTick_ = GetTickCount64() + 7500;
                if (minimizeOnLaunch_ && hostHwnd_) {
                    textures_.evict_large_textures();
                    ShowWindow(hostHwnd_, SW_MINIMIZE);
                }
            } else {
                toastMessage_   = "Falha ao iniciar: " + err;
                toastIsError_   = true;
                toastUntilTick_ = GetTickCount64() + 12000;
            }
        } else {
            sessionWasRunning_ = false;
            if (retrobatAutoExitAfterSession_) {
                wantsExit_.store(true);
            } else {
                if (hostHwnd_ && IsIconic(hostHwnd_)) ShowWindow(hostHwnd_, SW_RESTORE);
                toastMessage_   = "Sessao encerrada e backups restaurados.";
                toastIsError_   = false;
                toastUntilTick_ = GetTickCount64() + 5000;
            }
        }
    }
}

void SplitForgeApp::on_hotkey(int hotkeyId) {
    if (hotkeyId == WindowManager::kHotkeyRepositionId) {
        sessionMgr_.reposition_all();
        toastMessage_   = "Telas reposicionadas e Fake Focus reativado.";
        toastIsError_   = false;
        toastUntilTick_ = GetTickCount64() + 4000;
    } else if (hotkeyId == WindowManager::kHotkeyToggleTopmostId) {
        sessionMgr_.toggle_topmost();
        toastMessage_   = std::string("Barra de tarefas: ") +
                          (sessionMgr_.is_topmost_active() ? "oculta (Topmost)" : "visivel");
        toastIsError_   = false;
        toastUntilTick_ = GetTickCount64() + 4000;
    } else if (hotkeyId == WindowManager::kHotkeyToggleAspectId) {
        sessionMgr_.toggle_menu_aspect_mode();
        toastMessage_   = std::string("Proporcao alternada ao vivo (Ctrl+M): ") +
                          (sessionMgr_.is_aspect_toggled() ? "Modo Alternativo" : "Modo Padrao");
        toastIsError_   = false;
        toastUntilTick_ = GetTickCount64() + 4500;
    } else if (hotkeyId == WindowManager::kHotkeyToggleKbmId) {
        sessionMgr_.toggle_kbm_unlock();
        toastMessage_   = sessionMgr_.is_kbm_unlocked()
                              ? "Teclado e Mouse LIBERADOS (Ctrl+Home) — clique na tela desejada e digite!"
                              : "Teclado e Mouse bloqueados nos slots de controle (Ctrl+Home para liberar).";
        toastIsError_   = false;
        toastUntilTick_ = GetTickCount64() + 5500;
    } else if (hotkeyId == WindowManager::kHotkeyToggleMinimizeId) {
        sessionMgr_.toggle_minimize_all();
        toastMessage_   = sessionMgr_.is_minimized()
                              ? "Todas as telas minimizadas (Ctrl+Down novamente para restaurar)."
                              : "Telas restauradas no layout de tela dividida.";
        toastIsError_   = false;
        toastUntilTick_ = GetTickCount64() + 4500;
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

    for (auto& gp : hidGamepads_) {
        if (gp.devicePath == hidPath) {
            gp.activeNow     = true;
            gp.lastInputTick = now;
            break;
        }
    }
}

void SplitForgeApp::auto_pair_player_controllers() {
    std::vector<std::wstring> claimed;
    claimed.reserve(hidGamepads_.size());
    auto is_claimed = [&](const std::wstring& path) {
        return std::find(claimed.begin(), claimed.end(), path) != claimed.end();
    };

    // Passo 1: pareia os slots XInput (0..3) primeiro pelo índice &IG_0x exato, depois recorre aos gamepads restantes
    for (size_t i = 0; i < playerSlots_.size(); ++i) {
        auto& slot = playerSlots_[i];
        if (slot.xinputSlot < 0) continue;
        const HidGamepadInfo* pick = nullptr;
        for (const auto& gp : hidGamepads_) {
            if (gp.igIndex == slot.xinputSlot && !is_claimed(gp.devicePath)) {
                pick = &gp;
                break;
            }
        }
        if (!pick) {
            for (const auto& gp : hidGamepads_) {
                if (!is_claimed(gp.devicePath)) {
                    pick = &gp;
                    break;
                }
            }
        }
        if (pick) {
            slot.hidDevicePath  = pick->devicePath;
            slot.hidVid         = pick->vid;
            slot.hidPid         = pick->pid;
            slot.hidProductName = pick->productName;
            claimed.push_back(pick->devicePath);
        } else {
            slot.hidDevicePath.clear();
            slot.hidVid = slot.hidPid = 0;
            slot.hidProductName.clear();
        }
    }

    // Passo 2: pareia os slots só HID/DirectInput (P5..P12) com controles físicos extras além do XInput 0..3
    for (size_t i = 0; i < playerSlots_.size(); ++i) {
        auto& slot = playerSlots_[i];
        if (slot.xinputSlot != kInputSlotHidOnly) continue;
        const HidGamepadInfo* pick = nullptr;
        for (const auto& gp : hidGamepads_) {
            if (gp.igIndex < 0 && !is_claimed(gp.devicePath)) {
                pick = &gp;
                break;
            }
        }
        if (!pick) {
            for (const auto& gp : hidGamepads_) {
                if (!is_claimed(gp.devicePath)) {
                    pick = &gp;
                    break;
                }
            }
        }
        if (pick) {
            slot.hidDevicePath  = pick->devicePath;
            slot.hidVid         = pick->vid;
            slot.hidPid         = pick->pid;
            slot.hidProductName = pick->productName;
            claimed.push_back(pick->devicePath);
        } else {
            slot.hidDevicePath.clear();
            slot.hidVid = slot.hidPid = 0;
            slot.hidProductName.clear();
        }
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

fs::path SplitForgeApp::browse_exe_dialog() {
    wchar_t fileBuf[MAX_PATH * 2]{};
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner   = hostHwnd_;
    ofn.lpstrFilter = L"Executaveis Windows (*.exe)\0*.exe\0Todos os arquivos (*.*)\0*.*\0";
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

                    toastMessage_     = slot.nickname + " vinculado ao controle " +
                                        (slot.hidProductName.empty() ? ("XInput #" + std::to_string(st.slot + 1)) : slot.hidProductName);
                    toastIsError_     = false;
                    toastUntilTick_   = now + 4500;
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

                        slot.xinputSlot     = (gp.igIndex >= 0 && gp.igIndex < 4) ? gp.igIndex : kInputSlotHidOnly;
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

                        toastMessage_     = slot.nickname + " vinculado via HID/DInput: " + gp.productName;
                        toastIsError_     = false;
                        toastUntilTick_   = now + 4500;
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
        const ImVec2 ts = ImGui::CalcTextSize(toastMessage_.c_str());
        const float padX = 16.0f, padY = 10.0f;
        const float tw = std::min(ts.x + padX * 2.0f + 10.0f, vp->WorkSize.x - 40.0f);
        const float th = ts.y + padY * 2.0f;
        const ImVec2 p1(vp->WorkPos.x + vp->WorkSize.x - 20.0f, vp->WorkPos.y + vp->WorkSize.y - 20.0f);
        const ImVec2 p0(p1.x - tw, p1.y - th);
        fg->AddRectFilled(p0, p1, IM_COL32(24, 28, 36, 246), 6.0f);
        fg->AddRect(p0, p1, toastIsError_ ? IM_COL32(215, 78, 78, 220) : IM_COL32(55, 65, 82, 220), 6.0f);
        fg->AddRectFilled(p0, ImVec2(p0.x + 4.0f, p1.y),
                          toastIsError_ ? IM_COL32(225, 78, 78, 255) : IM_COL32(228, 123, 46, 255), 6.0f);
        fg->AddText(ImVec2(p0.x + padX + 2.0f, p0.y + padY), IM_COL32(236, 240, 246, 255), toastMessage_.c_str());
    }

    if (busyOverlayActive_.load()) {
        draw_busy_modal_overlay();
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

    for (DWORD i = 0; i < 4; ++i) {
        XINPUT_STATE st{};
        if (XInputGetState(i, &st) != ERROR_SUCCESS) {
            prevQuickPadButtons_[i] = 0;
            continue;
        }
        const uint16_t cur  = st.Gamepad.wButtons;
        const uint16_t prev = prevQuickPadButtons_[i];
        const uint16_t edge = static_cast<uint16_t>(cur & ~prev);
        prevQuickPadButtons_[i] = cur;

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
    dl->AddRect(c0, c1, IM_COL32(228, 123, 46, 175), s(12.0f), 0, 2.0f);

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
    dl->AddText(ImVec2(bp0.x + s(10.0f), bp0.y + s(5.0f)), IM_COL32(228, 123, 46, 255), padBadge);
    if (fonts_.small) ImGui::PopFont();

    // Linhas interativas amigáveis a gamepad
    ImGui::SetCursorScreenPos(ImVec2(c0.x + s(28.0f), h1.y + s(14.0f)));
    ImGui::BeginGroup();
    const float rowW = cardW - s(56.0f);
    const float rowH = s(48.0f);

    auto draw_option_row = [&](int rowIdx, const char* label, const char* valueTxt, auto onLeft, auto onRight) {
        const bool focused = (quickFocusRow_ == rowIdx);
        ImGui::PushStyleColor(ImGuiCol_Button, focused ? ImVec4(0.20f, 0.24f, 0.32f, 1.0f) : ImVec4(0.13f, 0.15f, 0.20f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_Border, focused ? ImVec4(0.894f, 0.482f, 0.180f, 1.0f) : ImVec4(0.22f, 0.25f, 0.31f, 0.8f));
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
        },
        [&]() {
            playerCount_ = (playerCount_ >= quickMaxP) ? 2 : (playerCount_ + 1);
            for (int i = 0; i < playerCount_; ++i) playerSlots_[i].monitorIndex = primaryMonitorIdx_;
            recompute_slot_rects();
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
        1, "Layout da Tela", layName,
        [&]() { step_quick_layout(-1); },
        [&]() { step_quick_layout(1); });

    ImGui::Spacing();
    char aspectVal[96]{};
    const auto& r0 = playerSlots_[0].targetRect;
    std::snprintf(aspectVal, sizeof(aspectVal), "%s (%dx%d por tela)",
                  (aspectFitMode_ == AspectFitMode::FillSlot) ? "Preencher Slot" : "16:9 Sem Cortes",
                  r0.width, r0.height);
    auto toggle_aspect = [&]() {
        aspectFitMode_ = (aspectFitMode_ == AspectFitMode::FillSlot)
                             ? AspectFitMode::Fit16x9
                             : AspectFitMode::FillSlot;
        settings_.aspectFitMode = static_cast<int>(aspectFitMode_);
        recompute_slot_rects();
    };
    draw_option_row(2, "Proporcao", aspectVal, toggle_aspect, toggle_aspect);

    ImGui::Spacing();
    ImGui::Spacing();

    // Linha 3: botão principal grande de iniciar, em cobre forjado
    {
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
    }

    ImGui::Spacing();

    // Linha 4: ações secundárias (GUI completa do SplitForge / Voltar ao RetroBat)
    {
        const float halfW = (rowW - s(12.0f)) * 0.5f;
        const bool focused = (quickFocusRow_ == 4);
        ImGui::PushStyleColor(ImGuiCol_Border, focused ? ImVec4(0.894f, 0.482f, 0.180f, 1.0f) : ImVec4(0.24f, 0.28f, 0.35f, 1.0f));
        if (ImGui::Button("Abrir Painel Completo (Y)", ImVec2(halfW, s(42.0f)))) {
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
    ImGui::TextDisabled("D-Pad / Analogico navega  •  A inicia  •  Ctrl+M alterna 16:9/Cheio ao vivo  •  Ctrl+Q volta ao RetroBat");
    if (fonts_.small) ImGui::PopFont();

    ImGui::EndGroup();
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
    fg->AddText(ImVec2(c0.x + s(78.0f), c0.y + s(56.0f)), IM_COL32(146, 156, 172, 255), "Preparando telas em paralelo...");
    if (fonts_.small) ImGui::PopFont();

    const ImVec2 b0(c0.x + s(22.0f), c0.y + s(104.0f));
    const ImVec2 b1(c1.x - s(22.0f), b0.y + s(6.0f));
    fg->AddRectFilled(b0, b1, IM_COL32(38, 44, 54, 255), 3.0f);
    const float fillW = (b1.x - b0.x) * std::clamp(prog, 0.08f, 1.0f);
    fg->AddRectFilled(b0, ImVec2(b0.x + fillW, b1.y), IM_COL32(228, 123, 46, 255), 3.0f);

    fg->AddText(ImVec2(c0.x + s(22.0f), b1.y + s(14.0f)), IM_COL32(204, 212, 224, 255), step.c_str());
}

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
    ImGui::InputTextWithHint("##search", "Buscar jogo...", searchBuf_, sizeof(searchBuf_));

    ImGui::Spacing();
    const float btnH = s(31.0f);
    const float btnW = (ImGui::GetContentRegionAvail().x - s(10.0f)) / 3.0f;
    if (ImGui::Button("+ Jogo", ImVec2(btnW, btnH))) {
        const fs::path exe = browse_exe_dialog();
        if (!exe.empty()) {
            settings_.manualExecutables.push_back(exe);
            library_.save_settings(settingsPath_, settings_);
            begin_async_startup(true);
            toastMessage_   = "Adicionado: " + wide_to_utf8(exe.filename().wstring());
            toastIsError_   = false;
            toastUntilTick_ = GetTickCount64() + 4500;
        }
    }
    ImGui::SameLine(0.0f, s(5.0f));
    if (ImGui::Button("+ Pasta", ImVec2(btnW, btnH))) {
        const fs::path dir = browse_folder_dialog(L"Selecionar Pasta de Jogos (Epic, GOG, Standalone)");
        if (!dir.empty()) {
            settings_.customScanFolders.push_back(dir);
            library_.save_settings(settingsPath_, settings_);
            begin_async_startup(true);
        }
    }
    ImGui::SameLine(0.0f, s(5.0f));
    if (ImGui::Button(startupInProgress_.load() ? "..." : "Atualizar", ImVec2(-1.0f, btnH))) {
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
        games_.erase(games_.begin() + hideGameIdx);
        if (games_.empty()) {
            selectedGameIdx_ = -1;
        } else if (selectedGameIdx_ >= static_cast<int>(games_.size())) {
            select_game(static_cast<int>(games_.size()) - 1);
        } else if (selectedGameIdx_ == hideGameIdx) {
            select_game(selectedGameIdx_);
        }
        toastMessage_   = "Ocultado: " + hidName + " (restaure em Configuracoes)";
        toastIsError_   = false;
        toastUntilTick_ = GetTickCount64() + 5000;
    } else if (removeManualIdx >= 0 && removeManualIdx < static_cast<int>(games_.size())) {
        const std::string rmExeLow = to_lower_ascii(wide_to_utf8(games_[removeManualIdx].executablePath.wstring()));
        const std::string rmName   = games_[removeManualIdx].name;
        settings_.manualExecutables.erase(
            std::remove_if(settings_.manualExecutables.begin(), settings_.manualExecutables.end(),
                           [&](const fs::path& p) {
                               return to_lower_ascii(wide_to_utf8(p.wstring())) == rmExeLow;
                           }),
            settings_.manualExecutables.end());
        library_.save_settings(settingsPath_, settings_);
        games_.erase(games_.begin() + removeManualIdx);
        if (games_.empty()) {
            selectedGameIdx_ = -1;
        } else if (selectedGameIdx_ >= static_cast<int>(games_.size())) {
            select_game(static_cast<int>(games_.size()) - 1);
        } else if (selectedGameIdx_ == removeManualIdx) {
            select_game(selectedGameIdx_);
        }
        toastMessage_   = "Removido: " + rmName;
        toastIsError_   = false;
        toastUntilTick_ = GetTickCount64() + 4500;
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

    std::string netLabel = "Amigos Remotos";
    if (!settings_.remotePeerIps.empty()) {
        netLabel += " (" + std::to_string(settings_.remotePeerIps.size()) + ")";
    }
    nav_footer_btn(netLabel.c_str(), MainNavView::Network);
    nav_footer_btn("Configuracoes", MainNavView::Settings);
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
                             : (game.source == GameSource::Folder ? "Jogo Externo" : "Manual");
    const char* netLbl = activeProfile_.steamEmu.enableLocalPhotonServer
                             ? "  •  Servidor Photon Local"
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
    } else {
        const bool kbmFree = sessionMgr_.is_kbm_unlocked();
        if (kbmFree) {
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.894f, 0.482f, 0.180f, 1.0f));
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.945f, 0.561f, 0.263f, 1.0f));
            ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0, 0, 0, 0));
        }
        if (ImGui::Button(kbmFree ? "Teclado: LIVRE (Ctrl+Home)" : "Teclado (Ctrl+Home)", ImVec2(s(190.0f), ctaH))) {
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
                ImGui::SetTooltip("Multi-monitor: ate %d jogadores (6 por monitor)", maxP);
            }
            ImGui::EndDisabled();
        }
    }

    // Sub-abas sublinhadas e alinhadas à direita (Sessao | Avancado)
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
        sub_btn("Sessao", GameSubTab::Session, tab1W);
        ImGui::SameLine(0.0f, s(8.0f));
        sub_btn("Avancado", GameSubTab::Profile, tab2W);
    }

    ImGui::EndChild();
    ImGui::PopStyleVar(3);
    ImGui::PopStyleColor();
}

void SplitForgeApp::draw_game_detail_view() {
    if (selectedGameIdx_ < 0 || selectedGameIdx_ >= static_cast<int>(games_.size())) {
        ImGui::SetCursorPos(ImVec2(s(40.0f), s(40.0f)));
        ImGui::TextDisabled("Nenhum jogo encontrado. Use '+ Jogo' na barra lateral para adicionar qualquer executavel.");
        return;
    }

    const auto& game = games_[selectedGameIdx_];
    ImGui::BeginChild("GameDetailScroll", ImVec2(0.0f, 0.0f), false);

    draw_hero_banner(game);
    draw_action_strip(game);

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

void SplitForgeApp::draw_player_panel(int index) {
    auto& slot = playerSlots_[index];
    const float panelW = ImGui::GetContentRegionAvail().x;
    const float panelH = (layoutPreset_ == LayoutPreset::Custom) ? s(156.0f) : s(120.0f);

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
        ImGui::TextDisabled(xst.connected ? (xst.anyActiveNow ? "Ativo" : "OK") : "Offline");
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
        if (ImGui::Button("Aperte botao...", ImVec2(detBtnW, s(30.0f)))) bindingPlayerIdx_ = -1;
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
                         ? "Controle HID/DInput (P5+)"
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
            std::string name = "Controle " + std::to_string(xi + 1);
            const HidGamepadInfo* matchedHid = nullptr;
            for (const auto& gp : hidGamepads_) {
                if (gp.igIndex == xi) { matchedHid = &gp; break; }
            }
            if (!matchedHid && static_cast<size_t>(xi) < hidGamepads_.size()) {
                matchedHid = &hidGamepads_[static_cast<size_t>(xi)];
            }
            if (matchedHid) name += " — " + matchedHid->productName;
            if (ImGui::Selectable(name.c_str(), slot.xinputSlot == xi)) {
                slot.xinputSlot = xi;
                if (matchedHid) {
                    slot.hidDevicePath  = matchedHid->devicePath;
                    slot.hidVid         = matchedHid->vid;
                    slot.hidPid         = matchedHid->pid;
                    slot.hidProductName = matchedHid->productName;
                }
            }
        }
        ImGui::Separator();
        ImGui::TextDisabled("Controle Extra HID / DirectInput (5P..12P):");
        if (ImGui::Selectable("HID/DirectInput Automatico (sem XInput)",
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
                              mi + 1, cntHere, kMaxPlayersPerMonitor, full ? " [Cheio]" : "");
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
    std::string curAudioName = "Audio: Padrao";
    for (const auto& ad : audioDevices_) {
        if (ad.endpointId == slot.audioDeviceId) {
            curAudioName = ad.endpointId.empty() ? "Audio: Padrao" : ad.friendlyName;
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

    if (layoutPreset_ == LayoutPreset::Custom) {
        ImGui::Spacing();
        ImGui::AlignTextToFramePadding();
        ImGui::TextDisabled("Posicao:");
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
                  settings_.steamAccountOffset > 0 ? "  •  Modo Convidado" : "");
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
        ImGui::TextDisabled("Distribuicao rapida entre monitores (ate 6P por monitor):");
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
        if (ImGui::Button("Distribuir Igual nos Monitores", ImVec2(halfBtnW, s(27.0f)))) {
            distribute_players_evenly();
        }
        ImGui::SameLine(0.0f, mixGap);
        if (ImGui::Button("Todos no Monitor Principal", ImVec2(-1.0f, s(27.0f)))) {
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
        ImGui::TextDisabled("Layout no Monitor %d (%d jogador%s — ate 6 por monitor):",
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

            const char* lbl = isCustomCard ? "Custom" : monitor_split_layout_short_name(cardLay, countHere);
            if (fonts_.small) ImGui::PushFont(fonts_.small);
            const ImVec2 ts = ImGui::CalcTextSize(lbl);
            dl->AddText(ImVec2(p0.x + (cardW - ts.x) * 0.5f, p1.y - s(21.0f)),
                        sel ? IM_COL32(246, 248, 252, 255) : IM_COL32(174, 184, 200, 255), lbl);
            if (fonts_.small) ImGui::PopFont();
        }
    } else if (monCount >= 2) {
        // 2B. Seletor de layout independente por monitor quando os jogadores estão divididos em 2+ monitores!
        if (fonts_.small) ImGui::PushFont(fonts_.small);
        ImGui::TextDisabled("Layout individual de cada monitor:");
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
        if (ImGui::Checkbox("Modo Custom (posicoes manuais X/Y/L/A)", &isCustom)) {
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
        ImGui::TextDisabled("Multi-monitor pronto: conecte um 2o monitor e clique em Atualizar para modos 1+1, 1+2, 2+2, 3+3.");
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
                           "Dica: proporcao estreita — use Ctrl+M no jogo para 16:9.");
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
        ImGui::TextColored(ImVec4(0.32f, 0.86f, 0.56f, 1.0f), "Sessao Ativa");
        if (fonts_.bold) ImGui::PopFont();
        ImGui::SameLine(0.0f, s(12.0f));
        if (fonts_.small) ImGui::PushFont(fonts_.small);
        ImGui::TextColored(sessionMgr_.is_kbm_unlocked() ? ImVec4(0.96f, 0.65f, 0.28f, 1.0f) : ImVec4(0.68f, 0.74f, 0.82f, 1.0f),
                           sessionMgr_.is_kbm_unlocked() ? "Teclado/Mouse LIBERADOS para digitar" : "Controles isolados");
        ImGui::TextDisabled("Ctrl+Home Teclado   •   Ctrl+M 16:9   •   Ctrl+R Ajustar   •   Ctrl+T Barra   •   Ctrl+Q Encerrar");
        if (fonts_.small) ImGui::PopFont();
        ImGui::EndChild();
        ImGui::PopStyleVar(2);
        ImGui::PopStyleColor();

        ImGui::Spacing();
        // Telemetria técnica de hook/Photon recolhida por padrão para a UI de jogo continuar limpa!
        if (ImGui::CollapsingHeader("Detalhes tecnicos (Hooks & Photon)")) {
            const auto pStats = sessionMgr_.get_photon_stats();
            if (pStats.running) {
                if (fonts_.small) ImGui::PushFont(fonts_.small);
                ImGui::TextColored(ImVec4(0.40f, 0.86f, 0.96f, 1.0f),
                                   "Photon Local (UDP %u/%u/%u): %u peer(s) • %u sala(s) • %llu auth • %llu eventos",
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
                ImGui::TableSetupColumn("Reg");
                ImGui::TableSetupColumn("DXGI");
                ImGui::TableSetupColumn("LAN");
                ImGui::TableSetupColumn("Photon");
                ImGui::TableHeadersRow();
                for (const auto& t : tel) {
                    ImGui::TableNextRow();
                    ImGui::TableSetColumnIndex(0);  ImGui::Text("%s", t.nickname.c_str());
                    ImGui::TableSetColumnIndex(1);  ImGui::Text("%lu", static_cast<unsigned long>(t.pid));
                    ImGui::TableSetColumnIndex(2);  ImGui::Text("%s", t.windowFound ? "OK" : "...");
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
    } else {
        ImDrawList* dl = ImGui::GetWindowDrawList();
        for (const auto& item : preflight_.items) {
            if (item.severity == CheckSeverity::Ok) continue;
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

    ImGui::BeginChild("PlayersColumn", ImVec2(leftW, 0.0f), false, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoScrollbar);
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
    ImGui::BeginChild("RightColumn", ImVec2(rightW, 0.0f), false, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoScrollbar);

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
    if (ImGui::Button("Amigos Remotos (Outro PC / Estado)", ImVec2(-1.0f, s(36.0f)))) {
        navView_ = MainNavView::Network;
    }

    ImGui::EndChild();
}

void SplitForgeApp::draw_profile_subtab(const GameEntry& game) {
    const float maxW = std::min(s(920.0f), ImGui::GetContentRegionAvail().x - s(28.0f));
    ImGui::BeginChild("ProfileForm", ImVec2(maxW, 0.0f), false, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoScrollbar);

    if (fonts_.heading) ImGui::PushFont(fonts_.heading);
    ImGui::Text("Avancado — %s", activeProfile_.name.c_str());
    if (fonts_.heading) ImGui::PopFont();
    ImGui::TextDisabled("%s", activeProfile_.sourcePath.empty()
                                  ? "Configuracao automatica (salve em JSON se personalizar algo)"
                                  : wide_to_utf8(activeProfile_.sourcePath.wstring()).c_str());
    ImGui::Spacing();
    ImGui::Separator();
    ImGui::Spacing();

    if (fonts_.bold) ImGui::PushFont(fonts_.bold);
    ImGui::Text("Hooks Universais de Compatibilidade");
    if (fonts_.bold) ImGui::PopFont();
    ImGui::Spacing();

    ImGui::Columns(2, nullptr, false);
    ImGui::Checkbox("Isolar Controles (XInput + HID + WinRT + DInput + WinMM)", &activeProfile_.hooks.enableXInputIsolation);
    ImGui::Checkbox("Fake Focus simultaneo (WndProc)",                          &activeProfile_.hooks.enableFakeFocus);
    ImGui::Checkbox("Prender Janela no Slot + Display Virtual",                 &activeProfile_.hooks.enableWindowClamp);
    ImGui::Checkbox("Bloquear Fullscreen Exclusivo (DXGI)",                     &activeProfile_.hooks.enableDxgiNoFullscreen);
    ImGui::Checkbox("Isolar Mutex / Multi-Instancia",                           &activeProfile_.hooks.enableMutexIsolate);
    ImGui::Checkbox("Isolar Registro HKCU por Jogador",                         &activeProfile_.hooks.enableGameRegIsolate);
    ImGui::Checkbox("Ponte LAN/VPN Universal (SO_REUSEADDR + Broadcast)",       &activeProfile_.hooks.enableLanSocketBridge);
    ImGui::Checkbox("IP Local Unico 127.0.0.1..12 por Jogador (ForceBindIP)",   &activeProfile_.hooks.enableVirtualLoopbackIp);
    ImGui::Checkbox("Isolar Nome de Usuario/PC por Jogador (Unreal/LAN ID)",    &activeProfile_.hooks.enableIdentityIsolate);
    ImGui::Checkbox("Remover Bordas (Borderless)",                              &activeProfile_.hooks.stripBorders);
    ImGui::NextColumn();
    ImGui::Checkbox("Bloquear Teclado/Mouse em Slots de Controle",              &activeProfile_.hooks.blockKbmForGamepadSlots);
    ImGui::Checkbox("Confinar ClipCursor no Slot",                              &activeProfile_.hooks.enableCursorClipClamp);
    ImGui::Checkbox("Isolar Saves por Jogador (AppData/LocalLow)",              &activeProfile_.hooks.enablePathRedirect);
    ImGui::Checkbox("Roteamento de Audio WASAPI por Instancia",                 &activeProfile_.hooks.enableAudioRoute);
    ImGui::Checkbox("Window Guardian (SetWinEventHook)",                        &activeProfile_.hooks.windowGuardian);
    ImGui::Checkbox("Captura de Crash (MiniDump)",                              &activeProfile_.hooks.enableCrashHandler);
    ImGui::Checkbox("Verificacao Read-Only de Firewall",                        &activeProfile_.checkFirewall);
    ImGui::Columns(1);

    ImGui::Spacing();
    ImGui::Separator();
    ImGui::Spacing();

    if (fonts_.bold) ImGui::PushFont(fonts_.bold);
    ImGui::Text("Lancamento, Steam LAN e Photon Local");
    if (fonts_.bold) ImGui::PopFont();
    ImGui::Spacing();

    ImGui::SetNextItemWidth(-1.0f);
    if (ImGui::InputText("Argumentos ({WIDTH} {HEIGHT} {X} {Y} {ASPECT} {PLAYER_NUM})",
                         launchArgsBuf_, sizeof(launchArgsBuf_))) {
        activeProfile_.launchArgs = split_args(launchArgsBuf_);
    }
    ImGui::SetNextItemWidth(s(170.0f));
    ImGui::InputInt("Atraso manual entre instancias (ms, 0 = simultaneo)", &activeProfile_.launchDelayMs, 250, 1000);
    activeProfile_.launchDelayMs = std::clamp(activeProfile_.launchDelayMs, 0, 20000);

    bool emuChanged = false;
    emuChanged |= ImGui::Checkbox("Ativar Emulador Steam LAN", &activeProfile_.steamEmu.enabled);
    int modeIdx = (to_lower_ascii(activeProfile_.steamEmu.mode) == "replace_api") ? 1 : 0;
    const char* modes[] = {
        "ColdClient Virtualizado (gbe_fork steamclient64.dll — Recomendado)",
        "Substituir steam_api64.dll (Goldberg classico)",
    };
    ImGui::SetNextItemWidth(-1.0f);
    if (ImGui::Combo("Modo Steam LAN", &modeIdx, modes, IM_ARRAYSIZE(modes))) {
        activeProfile_.steamEmu.mode = (modeIdx == 1) ? "replace_api" : "coldclient";
        emuChanged = true;
    }
    emuChanged |= ImGui::Checkbox("Servidor Photon Local Embutido (UDP 5058/5055/5056 — corrige erro 32755)",
                                  &activeProfile_.steamEmu.enableLocalPhotonServer);
    emuChanged |= ImGui::Checkbox("Permitir internet externa (disable_lan_only=1 — Photon/EOS/VPN)",
                                  &activeProfile_.steamEmu.allowExternalInternet);
    emuChanged |= ImGui::Checkbox("Avisar se a Steam estiver aberta", &activeProfile_.steamEmu.requireSteamClosed);
    emuChanged |= ImGui::Checkbox("Executar na pasta original (in-place — evita erro Steam 3:0000065432 em jogos SteamStub .bind)",
                                  &activeProfile_.workspace.launchInPlace);
    if (activeProfile_.engine == "unreal") {
        auto find_null_oss = [&]() {
            return std::find_if(activeProfile_.launchArgs.begin(), activeProfile_.launchArgs.end(),
                                [](const std::string& a) { return to_lower_ascii(a) == "-onlinesubsystem=null"; });
        };
        bool useUnrealNullOss = (find_null_oss() != activeProfile_.launchArgs.end());
        if (ImGui::Checkbox("Usar subsistema LAN nativo da Unreal (-OnlineSubsystem=Null)", &useUnrealNullOss)) {
            if (useUnrealNullOss) {
                activeProfile_.launchArgs.push_back("-OnlineSubsystem=Null");
            } else {
                activeProfile_.launchArgs.erase(
                    std::remove_if(activeProfile_.launchArgs.begin(), activeProfile_.launchArgs.end(),
                                   [](const std::string& a) { return to_lower_ascii(a) == "-onlinesubsystem=null"; }),
                    activeProfile_.launchArgs.end());
            }
            copy_to_buf(launchArgsBuf_, sizeof(launchArgsBuf_), join_args(activeProfile_.launchArgs));
        }
    }
    ImGui::Checkbox("Isolar/ignorar OnlineFix na instancia", &activeProfile_.workspace.excludeOnlineFix);
    ImGui::Checkbox("Modo LAN Offline", &activeProfile_.steamEmu.offline);

    int portInt = static_cast<int>(activeProfile_.steamEmu.listenPortBase);
    ImGui::SetNextItemWidth(s(170.0f));
    if (ImGui::InputInt("Porta UDP LAN Compartilhada", &portInt, 1, 10)) {
        activeProfile_.steamEmu.listenPortBase = static_cast<uint16_t>(std::clamp(portInt, 1024, 65000));
    }

    ImGui::SetNextItemWidth(-s(150.0f));
    if (ImGui::InputText("Caminho relativo da steam_api64.dll", steamApiRelBuf_, sizeof(steamApiRelBuf_))) {
        activeProfile_.steamEmu.steamApiRelPath = steamApiRelBuf_;
        emuChanged = true;
    }
    ImGui::SameLine();
    if (ImGui::Button("Auto-Detectar", ImVec2(-1.0f, 0.0f))) {
        const auto rel = find_steam_api_relative(game.installDir);
        if (!rel.empty()) {
            activeProfile_.steamEmu.steamApiRelPath = rel;
            copy_to_buf(steamApiRelBuf_, sizeof(steamApiRelBuf_), rel);
            emuChanged = true;
        }
    }
    if (emuChanged) begin_async_preflight();

    ImGui::Spacing();
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.894f, 0.482f, 0.180f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.945f, 0.561f, 0.263f, 1.0f));
    if (ImGui::Button("Salvar Perfil JSON", ImVec2(s(200.0f), s(38.0f)))) {
        const fs::path dst = appDataDir_ / L"profiles" / utf8_to_wide(activeProfile_.id + ".json");
        std::string err;
        if (ProfileManager::save_profile_file(dst, activeProfile_, &err)) {
            activeProfile_.sourcePath = dst;
            begin_async_startup(true);
            toastMessage_   = "Perfil salvo em " + wide_to_utf8(dst.filename().wstring());
            toastIsError_   = false;
            toastUntilTick_ = GetTickCount64() + 5000;
        } else {
            toastMessage_   = "Erro ao salvar perfil: " + err;
            toastIsError_   = true;
            toastUntilTick_ = GetTickCount64() + 8000;
        }
    }
    ImGui::PopStyleColor(2);

    ImGui::EndChild();
}

void SplitForgeApp::draw_network_view() {
    ImGui::BeginChild("NetworkScroll", ImVec2(0.0f, 0.0f), false);
    ImGui::SetCursorPos(ImVec2(s(32.0f), s(26.0f)));
    const float maxW = std::min(s(940.0f), ImGui::GetContentRegionAvail().x - s(64.0f));
    ImGui::BeginChild("NetworkInner", ImVec2(maxW, 0.0f), false, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoScrollbar);

    if (fonts_.title) ImGui::PushFont(fonts_.title);
    ImGui::Text("Amigos Remotos (Direto P2P — Sem Radmin e Sem ZeroTier)");
    if (fonts_.title) ImGui::PopFont();
    ImGui::TextWrapped(
        "Seu proprio PC vira o servidor criptografado (IPv6 direto + STUN + UPnP automatico em 1 porta UDP): "
        "jogue com ate 6 pessoas por monitor enquanto amigos em outro estado entram direto no seu PC, sem pagar servidor e sem instalar VPN.");
    ImGui::Spacing();
    ImGui::Separator();
    ImGui::Spacing();

    const DirectTunnelStatus dt = directTunnel_.get_status();
    const bool dtBusy = directNetBusy_.load();
    const uint16_t sharePort = activeProfile_.steamEmu.listenPortBase ? activeProfile_.steamEmu.listenPortBase : 47584;

    // === SEÇÃO A: PC HOST = SERVIDOR (ZERO VPN!) ===
    if (fonts_.heading) ImGui::PushFont(fonts_.heading);
    ImGui::Text("1. Hospedar no Meu PC (Modo Servidor Direto)");
    if (fonts_.heading) ImGui::PopFont();
    ImGui::Spacing();

    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.102f, 0.116f, 0.141f, 1.0f));
    ImGui::BeginChild("DirectHostCard", ImVec2(0.0f, 0.0f), true, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoScrollbar);

    if (!dt.running) {
        ImGui::AlignTextToFramePadding();
        ImGui::TextDisabled("Porta direta do jogo (opcional — 0 = automatico Steam/Photon, 2456 = Valheim):");
        ImGui::SameLine();
        ImGui::SetNextItemWidth(s(110.0f));
        ImGui::InputInt("##d_gport", &directGamePort_, 0, 0);
        directGamePort_ = std::clamp(directGamePort_, 0, 65530);

        ImGui::AlignTextToFramePadding();
        ImGui::TextDisabled("Offset Steam do amigo no convite:");
        ImGui::SameLine();
        ImGui::SetNextItemWidth(s(110.0f));
        ImGui::InputInt("##d_off", &inviteOffsetChoice_, 4, 4);
        inviteOffsetChoice_ = std::clamp(inviteOffsetChoice_, 4, 200);
        ImGui::Spacing();

        ImGui::BeginDisabled(dtBusy);
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.176f, 0.643f, 0.306f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.224f, 0.725f, 0.365f, 1.0f));
        if (ImGui::Button(dtBusy ? "Iniciando Servidor Direto (STUN/UPnP)..." : "Hospedar Servidor Direto no Meu PC (Sem VPN)",
                          ImVec2(s(390.0f), s(40.0f)))) {
            if (directNetThread_.joinable()) directNetThread_.join();
            directNetBusy_.store(true);
            directNetLastErr_.clear();
            DirectTunnelConfig dcfg;
            dcfg.tunnelPort   = 47590;
            dcfg.steamPort    = sharePort;
            dcfg.gamePort     = static_cast<uint16_t>(directGamePort_);
            dcfg.inviteOffset = inviteOffsetChoice_;
            directNetThread_ = std::thread([this, dcfg]() {
                std::string err;
                if (!directTunnel_.start_host(dcfg, &err)) {
                    std::lock_guard<std::mutex> lk(asyncMu_);
                    directNetLastErr_ = err;
                }
                directNetBusy_.store(false);
            });
        }
        ImGui::PopStyleColor(2);
        ImGui::EndDisabled();
    } else if (dt.mode == DirectTunnelMode::Host) {
        ImGui::TextColored(ImVec4(0.32f, 0.88f, 0.56f, 1.0f),
                           "SERVIDOR DIRETO ATIVO (AES-256 + HMAC) • UDP %u • %zu amigo(s) conectado(s)",
                           static_cast<unsigned>(dt.boundV6Port ? dt.boundV6Port : dt.boundV4Port),
                           dt.peers.size());
        ImGui::TextDisabled("Diagnostico real: %s", dt.natProbe.summary.c_str());
        if (dt.natProbe.upnp.found) {
            ImGui::TextDisabled("Roteador UPnP: %s • Porta mapeada: %s%s",
                                dt.natProbe.upnp.gatewayName.c_str(),
                                dt.natProbe.upnp.mapped ? "SIM" : "NAO",
                                dt.natProbe.routerBehindCgnat ? " (IPv4 em CGNAT — usando IPv6 direto/Hole Punch)" : "");
        }
        ImGui::Spacing();

        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.894f, 0.482f, 0.180f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.945f, 0.561f, 0.263f, 1.0f));
        if (ImGui::Button("Copiar Convite Direto (SF2)", ImVec2(s(240.0f), s(38.0f)))) {
            ImGui::SetClipboardText(dt.inviteCode.c_str());
            toastMessage_   = "Convite Direto SF2 copiado! Envie para seu amigo colar no SplitForge dele.";
            toastIsError_   = false;
            toastUntilTick_ = GetTickCount64() + 5500;
        }
        ImGui::PopStyleColor(2);
        ImGui::SameLine(0.0f, s(10.0f));
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.68f, 0.20f, 0.22f, 1.0f));
        if (ImGui::Button("Encerrar Servidor Direto", ImVec2(s(200.0f), s(38.0f)))) {
            if (directNetThread_.joinable()) directNetThread_.join();
            directTunnel_.stop();
        }
        ImGui::PopStyleColor();

        ImGui::Spacing();
        ImGui::TextDisabled("Se o roteador/CGNAT bloquear entrada direta, peca o codigo SFP do amigo e cole abaixo (Hole Punch simultaneo):");
        ImGui::SetNextItemWidth(-s(200.0f));
        ImGui::InputTextWithHint("##sfp_in", "SFP|2804:...|177.x.x.x|...|...|...", directPunchInBuf_, sizeof(directPunchInBuf_));
        ImGui::SameLine();
        if (ImGui::Button("Perfurar NAT (SFP)", ImVec2(-1.0f, 0.0f))) {
            PunchReturnCode pr{};
            if (DirectNat::decode_punch_return(directPunchInBuf_, pr) && directTunnel_.add_guest_punch_return(pr)) {
                directPunchInBuf_[0] = '\0';
                toastMessage_   = "Hole Punch simultaneo enviado! O amigo deve conectar em segundos.";
                toastIsError_   = false;
                toastUntilTick_ = GetTickCount64() + 5000;
            } else {
                toastMessage_   = "Codigo SFP invalido.";
                toastIsError_   = true;
                toastUntilTick_ = GetTickCount64() + 4500;
            }
        }

        if (!dt.peers.empty()) {
            ImGui::Spacing();
            if (ImGui::BeginTable("DirectPeersTbl", 4, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp)) {
                ImGui::TableSetupColumn("IP Virtual", ImGuiTableColumnFlags_WidthFixed, s(120.0f));
                ImGui::TableSetupColumn("Endereco Remoto", ImGuiTableColumnFlags_WidthStretch);
                ImGui::TableSetupColumn("Ping", ImGuiTableColumnFlags_WidthFixed, s(80.0f));
                ImGui::TableSetupColumn("Pacotes", ImGuiTableColumnFlags_WidthFixed, s(140.0f));
                ImGui::TableHeadersRow();
                for (const auto& p : dt.peers) {
                    ImGui::TableNextRow();
                    ImGui::TableSetColumnIndex(0); ImGui::TextColored(ImVec4(0.32f, 0.88f, 0.56f, 1.0f), "%s", p.virtualIp.c_str());
                    ImGui::TableSetColumnIndex(1); ImGui::Text("%s", p.remoteEndpoint.c_str());
                    ImGui::TableSetColumnIndex(2);
                    if (p.rttMs >= 0) ImGui::Text("%d ms", p.rttMs); else ImGui::TextDisabled("...");
                    ImGui::TableSetColumnIndex(3); ImGui::Text("%llu rx / %llu tx", (unsigned long long)p.rxPackets, (unsigned long long)p.txPackets);
                }
                ImGui::EndTable();
            }
        }
    } else {
        ImGui::TextDisabled("Voce esta conectado como Convidado em outro servidor. Desconecte abaixo para hospedar.");
    }

    ImGui::EndChild();
    ImGui::PopStyleColor();
    ImGui::Spacing();

    // === SEÇÃO B: ENTRAR DIRETO NO PC DO AMIGO (ZERO VPN!) ===
    if (fonts_.heading) ImGui::PushFont(fonts_.heading);
    ImGui::Text("2. Entrar no Servidor de Outro PC (Direto Sem VPN)");
    if (fonts_.heading) ImGui::PopFont();
    ImGui::Spacing();

    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.102f, 0.116f, 0.141f, 1.0f));
    ImGui::BeginChild("DirectGuestCard", ImVec2(0.0f, 0.0f), true, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoScrollbar);

    if (dt.mode != DirectTunnelMode::Guest) {
        ImGui::TextDisabled("Cole aqui o Convite Direto (SF2|...) recebido do seu amigo:");
        ImGui::SetNextItemWidth(-s(240.0f));
        ImGui::InputTextWithHint("##sf2_in", "SF2|2804:...|177.x.x.x|47590|...", directInviteInBuf_, sizeof(directInviteInBuf_));
        ImGui::SameLine();
        ImGui::BeginDisabled(dtBusy || dt.running);
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.894f, 0.482f, 0.180f, 1.0f));
        if (ImGui::Button(dtBusy ? "Conectando..." : "Conectar Direto (Sem VPN)", ImVec2(-1.0f, 0.0f))) {
            DirectInvite inv{};
            if (DirectNat::decode_direct_invite(directInviteInBuf_, inv)) {
                settings_.steamAccountOffset = inv.accountOffset;
                activeProfile_.steamEmu.listenPortBase = inv.steamPort;
                activeProfile_.steamEmu.allowExternalInternet = true;
                library_.save_settings(settingsPath_, settings_);
                begin_async_preflight();

                if (directNetThread_.joinable()) directNetThread_.join();
                directNetBusy_.store(true);
                directNetLastErr_.clear();
                DirectTunnelConfig gcfg;
                gcfg.steamPort = inv.steamPort;
                gcfg.gamePort  = inv.gamePort;
                directNetThread_ = std::thread([this, inv, gcfg]() {
                    std::string err;
                    if (!directTunnel_.start_guest(inv, gcfg, &err)) {
                        std::lock_guard<std::mutex> lk(asyncMu_);
                        directNetLastErr_ = err;
                    }
                    directNetBusy_.store(false);
                });
                toastMessage_   = "Conectando direto ao PC do Host (criptografado, sem VPN)...";
                toastIsError_   = false;
                toastUntilTick_ = GetTickCount64() + 5000;
            } else {
                toastMessage_   = "Codigo SF2 invalido. Peca ao Host para clicar em 'Copiar Convite Direto (SF2)'.";
                toastIsError_   = true;
                toastUntilTick_ = GetTickCount64() + 5500;
            }
        }
        ImGui::PopStyleColor();
        ImGui::EndDisabled();
    } else {
        if (dt.connected) {
            ImGui::TextColored(ImVec4(0.32f, 0.88f, 0.56f, 1.0f),
                               "CONECTADO AO HOST • %s • Ping: %d ms • Slot Virtual 127.10.0.%u",
                               dt.activeTransport.c_str(), dt.rttMs >= 0 ? dt.rttMs : 0,
                               static_cast<unsigned>(dt.localSlot));
            ImGui::TextDisabled("Volte na Biblioteca e clique em 'Jogar em Tela Dividida' — Steam LAN, Photon e LAN direta ja trafegam pelo tunel.");
            ImGui::TextDisabled("Trafego criptografado: %llu UDP • %llu streams TCP • %llu KB",
                                (unsigned long long)dt.udpRelayed,
                                (unsigned long long)dt.tcpStreamsOpened,
                                (unsigned long long)(dt.tcpBytesRelayed / 1024));
        } else {
            ImGui::TextColored(ImVec4(0.95f, 0.72f, 0.25f, 1.0f),
                               "Tentando conexao direta (IPv6 + IPv4)... Se demorar mais de 5s, envie o codigo SFP abaixo para o Host.");
        }
        ImGui::Spacing();
        if (!dt.punchReturnCode.empty()) {
            if (ImGui::Button("Copiar Codigo de Retorno (SFP - Hole Punch)", ImVec2(s(320.0f), s(36.0f)))) {
                ImGui::SetClipboardText(dt.punchReturnCode.c_str());
                toastMessage_   = "Codigo SFP copiado! Envie ao Host para perfurar o NAT simultaneamente.";
                toastIsError_   = false;
                toastUntilTick_ = GetTickCount64() + 5500;
            }
            ImGui::SameLine(0.0f, s(10.0f));
        }
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.68f, 0.20f, 0.22f, 1.0f));
        if (ImGui::Button("Desconectar", ImVec2(s(140.0f), s(36.0f)))) {
            if (directNetThread_.joinable()) directNetThread_.join();
            directTunnel_.stop();
            settings_.steamAccountOffset = 0;
            library_.save_settings(settingsPath_, settings_);
        }
        ImGui::PopStyleColor();
    }

    {
        std::lock_guard<std::mutex> lk(asyncMu_);
        if (!directNetLastErr_.empty()) {
            ImGui::TextColored(ImVec4(0.95f, 0.38f, 0.38f, 1.0f), "Erro DirectNet: %s", directNetLastErr_.c_str());
        }
    }
    ImGui::EndChild();
    ImGui::PopStyleColor();

    ImGui::Spacing();
    ImGui::Separator();
    ImGui::Spacing();

    // === SEÇÃO C: MODO OPCIONAL LEGADO DE VPN / LAN MANUAL ===
    if (ImGui::TreeNode("Modo Alternativo: VPN Externa ou LAN Manual (Radmin / Tailscale / SF1)")) {
        ImGui::Spacing();
        if (ImGui::SmallButton("Atualizar Interfaces")) {
            networkAdapters_ = LanNetwork::enumerate_ipv4_adapters();
        }
        ImGui::Spacing();

        if (ImGui::BeginTable("AdaptersTbl", 4, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp)) {
            ImGui::TableSetupColumn("Tipo", ImGuiTableColumnFlags_WidthFixed, s(120.0f));
            ImGui::TableSetupColumn("Interface", ImGuiTableColumnFlags_WidthStretch);
            ImGui::TableSetupColumn("IPv4", ImGuiTableColumnFlags_WidthFixed, s(155.0f));
            ImGui::TableSetupColumn("Acoes", ImGuiTableColumnFlags_WidthFixed, s(265.0f));
            ImGui::TableHeadersRow();

            for (size_t i = 0; i < networkAdapters_.size(); ++i) {
                const auto& a = networkAdapters_[i];
                ImGui::PushID(static_cast<int>(i));
                ImGui::TableNextRow();
                ImGui::TableSetColumnIndex(0);
                ImGui::TextColored(a.isVirtualLan ? ImVec4(0.32f, 0.88f, 0.56f, 1.0f) : ImVec4(0.76f, 0.80f, 0.86f, 1.0f),
                                   "%s", a.kind.c_str());
                ImGui::TableSetColumnIndex(1);
                ImGui::Text("%s", a.friendlyName.c_str());
                ImGui::TableSetColumnIndex(2);
                ImGui::Text("%s", a.ipv4.c_str());
                ImGui::TableSetColumnIndex(3);
                if (ImGui::SmallButton("Copiar IP")) {
                    ImGui::SetClipboardText(a.ipv4.c_str());
                    toastMessage_   = "IP copiado: " + a.ipv4;
                    toastIsError_   = false;
                    toastUntilTick_ = GetTickCount64() + 4000;
                }
                ImGui::SameLine(0.0f, s(6.0f));
                if (ImGui::SmallButton("Convite SF1")) {
                    const std::string code = LanNetwork::encode_invite_code({a.ipv4, sharePort, inviteOffsetChoice_});
                    ImGui::SetClipboardText(code.c_str());
                    toastMessage_   = "Convite SF1 copiado (" + code + ")!";
                    toastIsError_   = false;
                    toastUntilTick_ = GetTickCount64() + 6000;
                }
                ImGui::PopID();
            }
            ImGui::EndTable();
        }

        ImGui::Spacing();
        ImGui::TextDisabled("Aplicar convite SF1 (VPN/LAN manual):");
        ImGui::SetNextItemWidth(-s(290.0f));
        ImGui::InputTextWithHint("##inv_in", "SF1|26.15.80.12|47584|4", inviteCodeBuf_, sizeof(inviteCodeBuf_));
        ImGui::SameLine();
        if (ImGui::Button("Aplicar SF1", ImVec2(s(145.0f), 0.0f))) {
            InviteCode inv{};
            if (LanNetwork::decode_invite_code(inviteCodeBuf_, inv)) {
                if (std::find(settings_.remotePeerIps.begin(), settings_.remotePeerIps.end(), inv.hostIp) == settings_.remotePeerIps.end()) {
                    settings_.remotePeerIps.push_back(inv.hostIp);
                }
                settings_.steamAccountOffset = inv.accountOffset;
                activeProfile_.steamEmu.listenPortBase = inv.port;
                activeProfile_.steamEmu.allowExternalInternet = true;
                playerCount_ = 1;
                recompute_slot_rects();
                library_.save_settings(settingsPath_, settings_);
                begin_async_preflight();
                toastMessage_   = "Convite SF1 aplicado! Host " + inv.hostIp;
                toastIsError_   = false;
                toastUntilTick_ = GetTickCount64() + 5000;
            } else {
                toastMessage_   = "Codigo SF1 invalido.";
                toastIsError_   = true;
                toastUntilTick_ = GetTickCount64() + 5000;
            }
        }
        ImGui::SameLine();
        if (ImGui::Button("Modo Host (+0)", ImVec2(-1.0f, 0.0f))) {
            settings_.steamAccountOffset = 0;
            library_.save_settings(settingsPath_, settings_);
            begin_async_preflight();
        }

        bool dirty = false;
        ImGui::Spacing();
        ImGui::SetNextItemWidth(s(280.0f));
        ImGui::InputTextWithHint("##peer_ip", "Adicionar IPv4 manual", newPeerIpBuf_, sizeof(newPeerIpBuf_));
        ImGui::SameLine();
        if (ImGui::Button("Adicionar IP", ImVec2(s(135.0f), 0.0f))) {
            const std::string ip(newPeerIpBuf_);
            if (LanNetwork::is_valid_ipv4(ip)) {
                if (std::find(settings_.remotePeerIps.begin(), settings_.remotePeerIps.end(), ip) == settings_.remotePeerIps.end()) {
                    settings_.remotePeerIps.push_back(ip);
                    dirty = true;
                }
                newPeerIpBuf_[0] = '\0';
            }
        }

        if (!settings_.remotePeerIps.empty()) {
            for (size_t i = 0; i < settings_.remotePeerIps.size(); ++i) {
                ImGui::PushID(900 + static_cast<int>(i));
                ImGui::BulletText("%s", settings_.remotePeerIps[i].c_str());
                ImGui::SameLine(s(220.0f));
                if (ImGui::SmallButton("Remover")) {
                    settings_.remotePeerIps.erase(settings_.remotePeerIps.begin() + static_cast<ptrdiff_t>(i));
                    dirty = true;
                    ImGui::PopID();
                    break;
                }
                ImGui::PopID();
            }
        }

        if (ImGui::Checkbox("Broadcast automatico nas sub-redes LAN ativas", &settings_.autoBroadcastLocalSubnets)) {
            dirty = true;
        }
        ImGui::SetNextItemWidth(s(160.0f));
        if (ImGui::InputInt("Offset de Conta Steam (0=Host, 4=Amigo 1, 8=Amigo 2)", &settings_.steamAccountOffset, 4, 4)) {
            settings_.steamAccountOffset = std::clamp(settings_.steamAccountOffset, 0, 1000);
            dirty = true;
        }
        if (dirty) {
            library_.save_settings(settingsPath_, settings_);
            begin_async_preflight();
        }
        ImGui::TreePop();
    }

    ImGui::EndChild();
    ImGui::Dummy(ImVec2(0.0f, s(28.0f)));
    ImGui::EndChild();
}

void SplitForgeApp::draw_settings_view() {
    ImGui::BeginChild("SettingsScroll", ImVec2(0.0f, 0.0f), false);
    ImGui::SetCursorPos(ImVec2(s(32.0f), s(26.0f)));
    const float maxW = std::min(s(880.0f), ImGui::GetContentRegionAvail().x - s(64.0f));
    ImGui::BeginChild("SettingsInner", ImVec2(maxW, 0.0f), false, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoScrollbar);

    if (fonts_.title) ImGui::PushFont(fonts_.title);
    ImGui::Text("Configuracoes");
    if (fonts_.title) ImGui::PopFont();
    ImGui::TextDisabled("Salvo localmente em %s — zero alteracoes globais no Windows.",
                        wide_to_utf8(settingsPath_.wstring()).c_str());
    ImGui::Spacing();
    ImGui::Separator();
    ImGui::Spacing();

    bool dirty = false;

    if (fonts_.bold) ImGui::PushFont(fonts_.bold);
    ImGui::Text("Aparencia e Desempenho");
    if (fonts_.bold) ImGui::PopFont();
    ImGui::Spacing();

    static const int kScaleVals[] = {0, 100, 115, 125, 140, 150};
    static const char* kScaleLabels[] = {
        "Automatico (Recomendado p/ 1080p / 1440p / 4K)",
        "100% (Padrao)",
        "115% (Medio)",
        "125% (Grande)",
        "140% (Extra Grande)",
        "150% (Maximo)",
    };
    int curScaleIdx = 0;
    for (int i = 0; i < 6; ++i) {
        if (settings_.uiScalePercent == kScaleVals[i]) { curScaleIdx = i; break; }
    }
    ImGui::SetNextItemWidth(s(380.0f));
    if (ImGui::Combo("Tamanho da Interface (reabra o app para aplicar)", &curScaleIdx, kScaleLabels, 6)) {
        settings_.uiScalePercent = kScaleVals[curScaleIdx];
        dirty = true;
        toastMessage_   = "Tamanho da interface salvo — reabra o SplitForge para aplicar.";
        toastIsError_   = false;
        toastUntilTick_ = GetTickCount64() + 5500;
    }

    if (ImGui::Checkbox("Abrir todos os jogos simultaneamente (preparacao em paralelo)", &settings_.simultaneousLaunch)) {
        dirty = true;
    }
    if (ImGui::Checkbox("Modo Ultra-Leve (PC Fraco: 0% GPU em espera/minimizado + limite de 16 MB VRAM)",
                        &settings_.lowPowerMode)) {
        dirty = true;
    }
    if (ImGui::Checkbox("Detectar jogos externos automaticamente (Epic, GOG, Ubisoft, Xbox e downloads fora da Steam)",
                        &settings_.autoScanExternalGames)) {
        library_.save_settings(settingsPath_, settings_);
        begin_async_startup(true);
    }

    ImGui::Spacing();
    ImGui::Separator();
    ImGui::Spacing();

    if (fonts_.bold) ImGui::PushFont(fonts_.bold);
    ImGui::Text("Runtime Multiplayer Portatil (Embutido no SplitForge)");
    if (fonts_.bold) ImGui::PopFont();
    {
        const auto rtVal = SteamEmuManager::validate_coldclient_files(settings_.coldClientDir, settings_.goldbergDir);
        if (rtVal.ok) {
            ImGui::TextColored(ImVec4(0.32f, 0.85f, 0.50f, 1.0f), "Pronto: %s", rtVal.message.c_str());
        } else {
            ImGui::TextColored(ImVec4(0.95f, 0.38f, 0.38f, 1.0f), "Ausente: %s", rtVal.message.c_str());
        }
        ImGui::TextDisabled("Servidor Photon (UDP + TCP), Ponte LAN/VPN e Runtime Steam LAN ja estao integrados — basta copiar a pasta do SplitForge para qualquer PC.");
    }

    if (ImGui::TreeNode("Substituir runtime manualmente (Avancado / Opcional)")) {
        ImGui::TextDisabled("Pasta customizada contendo steamclient64.dll (deixe padrao para usar runtime\\steam embutido):");
        ImGui::SetNextItemWidth(-s(260.0f));
        if (ImGui::InputText("##coldclient", coldClientPathBuf_, sizeof(coldClientPathBuf_))) {
            settings_.coldClientDir = utf8_to_wide(coldClientPathBuf_);
            dirty = true;
        }
        ImGui::SameLine();
        if (ImGui::Button("Procurar##cc", ImVec2(s(108.0f), 0.0f))) {
            const fs::path dir = browse_folder_dialog(L"Selecionar Pasta Runtime Steam LAN (steamclient64.dll)");
            if (!dir.empty()) {
                settings_.coldClientDir = dir;
                copy_to_buf(coldClientPathBuf_, sizeof(coldClientPathBuf_), wide_to_utf8(dir.wstring()));
                dirty = true;
            }
        }
        ImGui::SameLine();
        if (ImGui::Button("Usar Embutido", ImVec2(-1.0f, 0.0f))) {
            settings_.coldClientDir = GameLibrary::autodetect_coldclient_dir();
            copy_to_buf(coldClientPathBuf_, sizeof(coldClientPathBuf_), wide_to_utf8(settings_.coldClientDir.wstring()));
            dirty = true;
        }

        ImGui::Spacing();
        ImGui::TextDisabled("Pasta steam_api64.dll alternativa (apenas se um jogo usar modo replace_api):");
        ImGui::SetNextItemWidth(-s(130.0f));
        if (ImGui::InputText("##goldberg", goldbergPathBuf_, sizeof(goldbergPathBuf_))) {
            settings_.goldbergDir = utf8_to_wide(goldbergPathBuf_);
            dirty = true;
        }
        ImGui::SameLine();
        if (ImGui::Button("Procurar##gb", ImVec2(-1.0f, 0.0f))) {
            const fs::path dir = browse_folder_dialog(L"Selecionar Pasta Alternativa steam_api64.dll");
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
    ImGui::Text("Armazenamento das Instancias e Saves");
    if (fonts_.bold) ImGui::PopFont();
    ImGui::TextDisabled("Pasta raiz (deixe vazio para usar o mesmo disco do jogo com hardlinks sem admin):");
    ImGui::SetNextItemWidth(-s(130.0f));
    if (ImGui::InputText("##instroot", instanceRootBuf_, sizeof(instanceRootBuf_))) {
        settings_.customInstanceRoot = utf8_to_wide(instanceRootBuf_);
        dirty = true;
    }
    ImGui::SameLine();
    if (ImGui::Button("Procurar##ir", ImVec2(-1.0f, 0.0f))) {
        const fs::path dir = browse_folder_dialog(L"Selecionar Pasta Raiz de Instancias");
        if (!dir.empty()) {
            settings_.customInstanceRoot = dir;
            copy_to_buf(instanceRootBuf_, sizeof(instanceRootBuf_), wide_to_utf8(dir.wstring()));
            dirty = true;
        }
    }

    ImGui::Spacing();
    if (ImGui::Checkbox("Preservar saves e configuracoes de cada jogador (_profile) ao encerrar", &settings_.keepPlayerSaves)) {
        dirty = true;
    }

    ImGui::Spacing();
    ImGui::Separator();
    ImGui::Spacing();

    if (fonts_.bold) ImGui::PushFont(fonts_.bold);
    ImGui::Text("Integracao com RetroBat (Console Proprio no Carrossel)");
    if (fonts_.bold) ImGui::PopFont();
    ImGui::TextDisabled("Cria o sistema 'SplitForge Co-op' no RetroBat e sincroniza automaticamente os jogos suportados do PC Windows conectado.");

    if (detectedRetroBatRoots_.empty()) {
        ImGui::TextDisabled("Nenhum disco RetroBat detectado automaticamente neste momento.");
    } else {
        for (size_t ri = 0; ri < detectedRetroBatRoots_.size(); ++ri) {
            const fs::path rbRoot = detectedRetroBatRoots_[ri];
            const std::string rootStr = wide_to_utf8(rbRoot.wstring());
            ImGui::TextColored(ImVec4(0.32f, 0.85f, 0.50f, 1.0f), "RetroBat conectado: %s", rootStr.c_str());
            ImGui::SameLine();
            ImGui::BeginDisabled(retrobatBusy_.load());
            std::string btnLbl = (retrobatBusy_.load() ? "Sincronizando...##rb" : "Instalar / Sincronizar no RetroBat##rb") + std::to_string(ri);
            if (ImGui::Button(btnLbl.c_str())) {
                if (retrobatWorker_.joinable()) retrobatWorker_.join();
                retrobatBusy_.store(true);
                const fs::path binDir = exeDir_;
                const AppSettings setCopy = settings_;
                retrobatWorker_ = std::thread([this, rbRoot, binDir, setCopy]() {
                    const auto res = RetroBatSync::install_integration(rbRoot, binDir, setCopy, true);
                    std::lock_guard<std::mutex> lock(asyncMu_);
                    toastIsError_ = !res.ok;
                    toastMessage_ = res.ok
                                        ? ("RetroBat sincronizado em " + wide_to_utf8(rbRoot.wstring()) + " (" +
                                           std::to_string(res.syncReport.gamesSynced) + " jogos prontos no console SplitForge).")
                                        : ("Falha RetroBat: " + res.error);
                    toastUntilTick_ = GetTickCount64() + 7000;
                    retrobatBusy_.store(false);
                });
            }
            ImGui::EndDisabled();
        }
    }
    if (ImGui::Button("Escolher Pasta do RetroBat Manualmente...")) {
        const fs::path chosen = browse_folder_dialog(L"Selecionar Raiz do RetroBat (ex: E:\\)");
        if (!chosen.empty() && RetroBatSync::is_valid_retrobat_root(chosen)) {
            if (std::find(detectedRetroBatRoots_.begin(), detectedRetroBatRoots_.end(), chosen) == detectedRetroBatRoots_.end()) {
                detectedRetroBatRoots_.push_back(chosen);
            }
        } else if (!chosen.empty()) {
            toastMessage_   = "Pasta selecionada nao contem RetroBat / EmulationStation.";
            toastIsError_   = true;
            toastUntilTick_ = GetTickCount64() + 5000;
        }
    }

    ImGui::Spacing();
    ImGui::Separator();
    ImGui::Spacing();

    if (fonts_.bold) ImGui::PushFont(fonts_.bold);
    ImGui::Text("Atalhos Globais (ativos somente durante a sessao)");
    if (fonts_.bold) ImGui::PopFont();
    ImGui::BulletText("Ctrl+Home — Liberar / bloquear teclado e mouse (para digitar codigos de sala)");
    ImGui::BulletText("Ctrl+Down — Minimizar / restaurar todas as telas do jogo de uma vez");
    ImGui::BulletText("Ctrl+M — Alternar proporcao 16:9 sem cortes / tela cheia do slot");
    ImGui::BulletText("%s — Reposicionar janelas e reativar foco", format_hotkey_label(settings_.repositionMod, settings_.repositionVk).c_str());
    ImGui::BulletText("Ctrl+T — Alternar ocultar/mostrar barra de tarefas");
    ImGui::BulletText("%s — Encerrar todas as instancias e restaurar backups", format_hotkey_label(settings_.stopAllMod, settings_.stopAllVk).c_str());

    ImGui::Spacing();
    if (dirty) {
        library_.save_settings(settingsPath_, settings_);
        begin_async_preflight();
    }
    if (ImGui::Button("Reescanear Biblioteca (Cache)", ImVec2(s(225.0f), s(36.0f)))) {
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
    if (ImGui::Button("Recuperar Backups Pendentes", ImVec2(s(220.0f), s(36.0f)))) {
        const int n = BackupJournal::recover_pending_journals(appDataDir_ / L"backups");
        toastMessage_   = "Recuperado(s) " + std::to_string(n) + " backup(s) pendente(s).";
        toastIsError_   = false;
        toastUntilTick_ = GetTickCount64() + 5000;
    }
    ImGui::SameLine(0.0f, s(10.0f));
    if (ImGui::Button("Abrir Pasta de Dados", ImVec2(s(185.0f), s(36.0f)))) {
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
    ImGui::Text("Logs e Diagnostico");
    if (fonts_.title) ImGui::PopFont();
    ImGui::TextDisabled("%s", wide_to_utf8(Logger::instance().current_log_file().wstring()).c_str());
    ImGui::Spacing();

    if (ImGui::Button("Abrir Pasta de Logs", ImVec2(s(175.0f), s(34.0f)))) {
        ShellExecuteW(nullptr, L"open", Logger::instance().logs_root().c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    }
    ImGui::SameLine();
    if (ImGui::Button("Exportar Diagnostico", ImVec2(s(185.0f), s(34.0f)))) {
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
        toastMessage_   = "Pacote de diagnostico exportado!";
        toastIsError_   = false;
        toastUntilTick_ = GetTickCount64() + 5000;
    }
    ImGui::SameLine();
    if (ImGui::Button("Limpar", ImVec2(s(110.0f), s(34.0f)))) {
        Logger::instance().clear_memory();
    }
    ImGui::SameLine(0.0f, s(16.0f));
    ImGui::Checkbox("Auto-scroll", &logAutoScroll_);

    ImGui::Spacing();
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.055f, 0.062f, 0.075f, 1.0f));
    ImGui::BeginChild("LogScrollRegion", ImVec2(0.0f, 0.0f), true, ImGuiWindowFlags_HorizontalScrollbar);
    const auto entries = Logger::instance().snapshot();
    for (const auto& e : entries) {
        if (static_cast<int>(e.level) < logMinLevel_) continue;
        ImVec4 col(0.80f, 0.84f, 0.89f, 1.0f);
        if (e.level == LogLevel::Warn)  col = ImVec4(0.95f, 0.78f, 0.34f, 1.0f);
        if (e.level == LogLevel::Error) col = ImVec4(0.95f, 0.42f, 0.42f, 1.0f);
        if (e.level == LogLevel::Debug) col = ImVec4(0.54f, 0.58f, 0.65f, 1.0f);
        ImGui::TextColored(col, "[%s] [%s] %s", e.timestamp.c_str(), e.category.c_str(), e.message.c_str());
    }
    if (logAutoScroll_ && ImGui::GetScrollY() >= ImGui::GetScrollMaxY()) {
        ImGui::SetScrollHereY(1.0f);
    }
    ImGui::EndChild();
    ImGui::PopStyleColor();

    ImGui::EndChild();
}

}  // namespace sf
