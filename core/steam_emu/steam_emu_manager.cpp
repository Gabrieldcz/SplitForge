#include "core/steam_emu/steam_emu_manager.hpp"

#include "core/diagnostics/logger.hpp"
#include "core/library/game_library.hpp"
#include "core/network/lan_network.hpp"
#include "shared/utf8_util.hpp"

#include <windows.h>

#include <atomic>
#include <fstream>
#include <mutex>
#include <vector>

namespace sf {

namespace fs = std::filesystem;

namespace {

// Grava num arquivo temporário e troca no lugar: se o destino for um hardlink para a instalação real
// do jogo, só a entrada da cópia é substituída e o arquivo original fica intacto.
bool write_text(const fs::path& p, const std::string& content) {
    std::error_code ec;
    fs::create_directories(p.parent_path(), ec);
    fs::path tmp = p;
    tmp += L".sf_tmp";
    {
        std::ofstream ofs(tmp, std::ios::binary | std::ios::trunc);
        if (!ofs) return false;
        ofs << content;
        if (!ofs.good()) return false;
    }
    if (!MoveFileExW(tmp.c_str(), p.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        fs::remove(tmp, ec);
        return false;
    }
    return true;
}

void write_steam_settings_bundle(const fs::path& settingsDir,
                                 const fs::path& emuSaveDir,
                                 const AppSettings& settings,
                                 const GameProfile& profile,
                                 const std::string& playerName,
                                 uint64_t steamId) {
    std::error_code ec;
    // Cópias montadas por versões antigas podem ter steam_settings como junção para a pasta real do jogo:
    // RemoveDirectoryW numa junção apaga só o link, nunca o conteúdo do destino.
    const DWORD attrs = GetFileAttributesW(settingsDir.c_str());
    if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_REPARSE_POINT) && (attrs & FILE_ATTRIBUTE_DIRECTORY)) {
        RemoveDirectoryW(settingsDir.c_str());
    }
    fs::create_directories(settingsDir, ec);
    fs::create_directories(emuSaveDir, ec);

    // Toda instância local e remota PRECISA usar a MESMA listen_port (47584) para a descoberta de lobby por UDP conectar!
    const uint16_t sharedPort = profile.steamEmu.listenPortBase ? profile.steamEmu.listenPortBase : 47584;

    write_text(settingsDir / L"account_name.txt", playerName + "\n");
    write_text(settingsDir / L"user_steam_id.txt", std::to_string(steamId) + "\n");
    write_text(settingsDir / L"local_save.txt", wide_to_utf8(emuSaveDir.wstring()) + "\n");
    write_text(settingsDir / L"force_listen_port.txt", std::to_string(sharedPort) + "\n");
    if (profile.steamEmu.offline) {
        write_text(settingsDir / L"offline.txt", "1\n");
    }

    // Monta broadcasts para vários destinos: 127.0.0.1 (tela dividida local) + sub-redes LAN/VPN ativas + IPs de amigos remotos!
    const auto adapters = settings.autoBroadcastLocalSubnets
                              ? LanNetwork::enumerate_ipv4_adapters()
                              : std::vector<NetworkAdapterInfo>{};
    const auto targets = LanNetwork::build_broadcast_targets(
        profile.steamEmu.customBroadcasts, settings.remotePeerIps,
        settings.autoBroadcastLocalSubnets, adapters);
    std::string bcast;
    for (const auto& ip : targets) bcast += ip + "\n";
    write_text(settingsDir / L"custom_broadcasts.txt", bcast);

    const std::string userIni =
        "[user::general]\n"
        "account_name=" + playerName + "\n"
        "account_steamid=" + std::to_string(steamId) + "\n"
        "language=english\n"
        "ip_country=US\n"
        "\n"
        "[user::saves]\n"
        "local_save_path=" + wide_to_utf8(emuSaveDir.wstring()) + "\n";
    write_text(settingsDir / L"configs.user.ini", userIni);

    // CRÍTICO: disable_lan_only=1 impede que o gbe_fork faça hook no WinSock e bloqueie IPs externos
    // (Photon Cloud, EOS, Tailscale 100.x, Radmin VPN 26.x, ZeroTier e IPs WAN de amigos remotos)!
    const std::string disableLanOnlyVal = profile.steamEmu.allowExternalInternet ? "1" : "0";
    const std::string mainIni =
        "[main::general]\n"
        "new_app_ticket=1\n"
        "gc_token=1\n"
        "steam_deck=0\n"
        "enable_account_avatar=0\n"
        "disable_leaderboards_create_unknown=0\n"
        "allow_unknown_stats=0\n"
        "stat_achievement_progress_functionality=1\n"
        "save_only_higher_stat_achievement_progress=1\n"
        "immediate_gameserver_stats=0\n"
        "\n"
        "[main::connectivity]\n"
        "disable_lan_only=" + disableLanOnlyVal + "\n"
        "disable_networking=0\n"
        "listen_port=" + std::to_string(sharedPort) + "\n"
        "offline=" + std::string(profile.steamEmu.offline ? "1" : "0") + "\n"
        "disable_sharing_stats_with_gameserver=0\n"
        "disable_source_query=0\n"
        "share_leaderboards_over_network=0\n"
        "disable_lobby_creation=0\n"
        "download_steamhttp_requests=0\n"
        "\n"
        "[main::misc]\n"
        "achievements_bypass=0\n"
        "force_steamhttp_success=0\n"
        "disable_steamoverlaygameid_env_var=0\n"
        "enable_steam_preowned_ids=0\n";
    write_text(settingsDir / L"configs.main.ini", mainIni);

    const std::string appIni =
        "[app::general]\n"
        "is_beta_branch=0\n"
        "branch_name=public\n"
        "\n"
        "[app::dlcs]\n"
        "unlock_all=1\n";
    write_text(settingsDir / L"configs.app.ini", appIni);

    const std::string overlayIni =
        "[overlay::general]\n"
        "enable_experimental_overlay=0\n";
    write_text(settingsDir / L"configs.overlay.ini", overlayIni);
}

}  // namespace

bool SteamEmuManager::pe_exports_symbol(const fs::path& dllPath, const char* symbolName) {
    if (!symbolName || symbolName[0] == '\0') return false;
    HMODULE mod = LoadLibraryExW(dllPath.c_str(), nullptr, DONT_RESOLVE_DLL_REFERENCES);
    if (!mod) return false;
    FARPROC proc = GetProcAddress(mod, symbolName);
    FreeLibrary(mod);
    return proc != nullptr;
}

static std::atomic<uint64_t> g_coldScanCount{0};

uint64_t SteamEmuManager::coldclient_scan_count() { return g_coldScanCount.load(); }

SteamEmuValidation SteamEmuManager::validate_coldclient_files_cached(const fs::path& coldClientDir,
                                                                     const fs::path& goldbergDir, uint64_t nowMs,
                                                                     uint64_t ttlMs) {
    static std::mutex         mu;
    static bool               have = false;
    static fs::path           lastCold, lastGold;
    static uint64_t           lastMs = 0;
    static SteamEmuValidation last;
    std::lock_guard<std::mutex> lock(mu);
    if (have && lastCold == coldClientDir && lastGold == goldbergDir && nowMs >= lastMs && nowMs - lastMs < ttlMs) {
        return last;
    }
    last     = validate_coldclient_files(coldClientDir, goldbergDir);
    lastCold = coldClientDir;
    lastGold = goldbergDir;
    lastMs   = nowMs;
    have     = true;
    return last;
}

SteamEmuValidation SteamEmuManager::validate_coldclient_files(const fs::path& coldClientDir,
                                                              const fs::path& goldbergDir) {
    g_coldScanCount.fetch_add(1);
    SteamEmuValidation res;
    res.isColdClient = true;
    std::error_code ec;

    wchar_t exeBuf[MAX_PATH * 2]{};
    GetModuleFileNameW(nullptr, exeBuf, MAX_PATH * 2);
    const fs::path exeDir = fs::path(exeBuf).parent_path();

    // Prioridade 1: a própria pasta de runtime portátil e autocontida do SplitForge
    std::vector<fs::path> ownDirs;
    std::vector<fs::path> extraDirs;
    auto push_if = [&](std::vector<fs::path>& target, const fs::path& d) {
        if (!d.empty() && fs::exists(d, ec)) target.push_back(d);
    };

    push_if(ownDirs, exeDir / L"runtime" / L"steam");
    push_if(ownDirs, exeDir / L"runtime" / L"coldclient");
    push_if(ownDirs, Logger::default_app_data_root() / L"runtime" / L"steam");

    push_if(extraDirs, coldClientDir);
    push_if(extraDirs, coldClientDir / L"experimental_steamclient");
    push_if(extraDirs, coldClientDir / L"steamclient_experimental");
    push_if(extraDirs, goldbergDir);
    push_if(extraDirs, goldbergDir / L"experimental_steamclient");
    push_if(extraDirs, goldbergDir / L"steamclient_experimental");

    auto scan_best = [&](const std::vector<fs::path>& list, fs::path& outDll, uint64_t& outSize) {
        outDll.clear();
        outSize = 0;
        for (const auto& d : list) {
            const fs::path p64 = d / L"steamclient64.dll";
            if (!fs::exists(p64, ec)) continue;
            if (detect_pe_arch(p64) != PeArch::X64) continue;
            if (!pe_exports_symbol(p64, "CreateInterface")) continue;
            const uint64_t sz = fs::file_size(p64, ec);
            if (!ec && sz > outSize) {
                outSize = sz;
                outDll  = p64;
            }
        }
    };

    fs::path best64;
    uint64_t bestSize = 0;
    bool fromBuiltInRuntime = false;

    // Se o usuário configurou explicitamente um diretório personalizado fora de ownDirs (e válido), respeita-o SÓ se ownDirs não tiver um
    // Atenção: se coldClientDir estiver definido explicitamente, NÃO vazio e NÃO dentro de ownDirs, confere ownDirs primeiro para que instalações portáteis
    // sempre funcionem de cara sem serem sequestradas por caminhos antigos de outra máquina!
    scan_best(ownDirs, best64, bestSize);
    if (!best64.empty() && bestSize >= 4 * 1024 * 1024) {
        fromBuiltInRuntime = true;
    } else {
        fs::path extDll;
        uint64_t extSize = 0;
        scan_best(extraDirs, extDll, extSize);
        if (!extDll.empty() && extSize > bestSize) {
            best64   = extDll;
            bestSize = extSize;
        }
    }

    if (best64.empty()) {
        res.message = "Runtime Steam LAN (runtime\\steam\\steamclient64.dll) nao encontrado. Verifique a pasta runtime\\steam junto ao SplitForge.exe.";
        return res;
    }

    res.ok            = true;
    res.resolvedDll64 = best64;
    const fs::path sibling32 = best64.parent_path() / L"steamclient.dll";
    if (fs::exists(sibling32, ec)) {
        res.resolvedDll32 = sibling32;
    }

    // O steamclient64.dll moderno do gbe_fork tem ~10-20 MB; o steamclient64.dll antigo do Goldberg (2023) tem ~3 MB
    if (bestSize < 4 * 1024 * 1024) {
        res.exportMismatchWarn = true;
        res.message = "Runtime Steam LAN antigo (" + wide_to_utf8(best64.wstring()) + ", " +
                      std::to_string(bestSize / 1024) + " KB). Jogos modernos SDK 1.58+ preferem runtime\\steam atualizado.";
    } else if (fromBuiltInRuntime) {
        res.message = "Runtime Steam LAN embutido pronto (" + std::to_string(bestSize / (1024 * 1024)) +
                      " MB, x64" + (res.resolvedDll32.empty() ? "" : "+x86") +
                      ", zero dependencia externa e zero alteracao no Registro).";
    } else {
        res.message = "Runtime Steam LAN pronto (" + std::to_string(bestSize / (1024 * 1024)) +
                      " MB): " + wide_to_utf8(best64.wstring()) + ".";
    }
    return res;
}

SteamEmuValidation SteamEmuManager::validate_emulator_files(const fs::path& goldbergDir,
                                                            const fs::path& originalSteamApiDll) {
    SteamEmuValidation res;
    res.isColdClient = false;
    std::error_code ec;
    if (goldbergDir.empty() || !fs::exists(goldbergDir, ec)) {
        res.message = "Goldberg / gbe_fork folder is not configured or missing.";
        return res;
    }

    const PeArch targetArch = detect_pe_arch(originalSteamApiDll);
    const std::wstring dllName = (targetArch == PeArch::X86) ? L"steam_api.dll" : L"steam_api64.dll";
    const bool needsSdk158Init = fs::exists(originalSteamApiDll, ec) &&
                                 pe_exports_symbol(originalSteamApiDll, "SteamInternal_SteamAPI_Init");

    const std::vector<fs::path> candidates = {
        goldbergDir / dllName,
        goldbergDir / L"experimental" / dllName,
        goldbergDir / L"release" / dllName,
        goldbergDir / L"release" / L"experimental_x64" / dllName,
        goldbergDir / L"experimental_x64" / dllName,
        goldbergDir / L"regular_x64" / dllName,
    };

    fs::path fallbackMatch;
    for (const auto& c : candidates) {
        if (!fs::exists(c, ec)) continue;
        const PeArch emuArch = detect_pe_arch(c);
        if (targetArch != PeArch::Unknown && emuArch != targetArch) continue;

        if (!needsSdk158Init || pe_exports_symbol(c, "SteamInternal_SteamAPI_Init")) {
            res.ok            = true;
            res.resolvedDll64 = c;
            res.message       = "Matched DLL: " + wide_to_utf8(c.wstring());
            return res;
        }
        if (fallbackMatch.empty()) fallbackMatch = c;
    }

    if (!fallbackMatch.empty()) {
        res.ok                 = true;
        res.exportMismatchWarn = true;
        res.resolvedDll64      = fallbackMatch;
        res.message = "Warning: " + wide_to_utf8(fallbackMatch.wstring()) +
                      " is an older Goldberg build missing 'SteamInternal_SteamAPI_Init'. Switch Steam LAN mode to ColdClient or point to gbe_fork.";
        return res;
    }

    res.message = "Could not find architecture-matched " + wide_to_utf8(dllName) +
                  " in " + wide_to_utf8(goldbergDir.wstring());
    return res;
}

SteamEmuDeployResult SteamEmuManager::deploy_for_instance(const AppSettings& settings,
                                                          const GameProfile& profile,
                                                          const InstanceWorkspace& ws,
                                                          uint32_t effectiveAppId,
                                                          int playerIndex,
                                                          const std::string& playerName,
                                                          uint64_t steamId) {
    SteamEmuDeployResult out;
    out.effectiveAppId = (effectiveAppId != 0) ? effectiveAppId : profile.steamAppId;

    if (!profile.steamEmu.enabled) {
        out.ok = true;
        return out;
    }

    std::error_code ec;
    const fs::path emuSaveDir = ws.profileDir / L"steam_emu_saves";
    const bool useColdClient  = (to_lower_ascii(profile.steamEmu.mode) != "replace_api");

    if (useColdClient) {
        const auto val = validate_coldclient_files(settings.coldClientDir, settings.goldbergDir);
        if (!val.ok) {
            out.error = val.message;
            return out;
        }

        // Implanta o steamclient64.dll (e o steamclient.dll de 32 bits opcional) na raiz isolada da instância
        const fs::path dst64 = ws.gameLinkDir / L"steamclient64.dll";
        if (fs::exists(dst64, ec)) fs::remove(dst64, ec);
        fs::copy_file(val.resolvedDll64, dst64, fs::copy_options::overwrite_existing, ec);
        if (ec) {
            out.error = "Failed copying steamclient64.dll into instance: " + ec.message();
            return out;
        }

        fs::path dst32;
        if (!val.resolvedDll32.empty()) {
            dst32 = ws.gameLinkDir / L"steamclient.dll";
            if (fs::exists(dst32, ec)) fs::remove(dst32, ec);
            fs::copy_file(val.resolvedDll32, dst32, fs::copy_options::overwrite_existing, ec);
        }

        // Grava steam_appid.txt ao lado da raiz do jogo, do executável e da pasta do steam_api64.dll (mantém o steam_api64.dll original intacto!)
        if (out.effectiveAppId != 0) {
            const std::string appTxt = std::to_string(out.effectiveAppId) + "\n";
            write_text(ws.gameLinkDir / L"steam_appid.txt", appTxt);
            write_text(ws.executablePath.parent_path() / L"steam_appid.txt", appTxt);
            if (!profile.steamEmu.steamApiRelPath.empty()) {
                const fs::path apiParent = (ws.gameLinkDir / utf8_to_wide(profile.steamEmu.steamApiRelPath)).parent_path();
                if (fs::exists(apiParent, ec) && apiParent != ws.gameLinkDir && apiParent != ws.executablePath.parent_path()) {
                    write_text(apiParent / L"steam_appid.txt", appTxt);
                }
            }
        }

        // Grava steam_settings logo ao lado do steamclient64.dll (onde o gbe_fork lê configs.user.ini e configs.main.ini)
        write_steam_settings_bundle(ws.gameLinkDir / L"steam_settings", emuSaveDir, settings, profile, playerName, steamId);

        out.ok               = true;
        out.usedColdClient   = true;
        out.deployedClient64 = dst64;
        out.deployedClient32 = dst32;

        Logger::instance().info(
            "SteamEmu",
            "Deployed ColdClient LAN for " + playerName +
                " (SteamID=" + std::to_string(steamId) +
                ", sharedPort=" + std::to_string(profile.steamEmu.listenPortBase) +
                ", AppID=" + std::to_string(out.effectiveAppId) +
                ", src=" + wide_to_utf8(val.resolvedDll64.wstring()) + ")");
        return out;
    }

    // Modo alternativo: replace_api (substituição clássica do steam_api64.dll pelo Goldberg)
    if (profile.steamEmu.steamApiRelPath.empty()) {
        out.error = "Profile has replace_api mode enabled but steam_api_rel_path is empty.";
        return out;
    }

    const fs::path dstSteamApi = ws.gameLinkDir / utf8_to_wide(profile.steamEmu.steamApiRelPath);
    const auto val = validate_emulator_files(settings.goldbergDir, dstSteamApi);
    if (!val.ok) {
        out.error = val.message;
        return out;
    }
    if (val.exportMismatchWarn) {
        Logger::instance().warn("SteamEmu", val.message);
    }

    fs::create_directories(dstSteamApi.parent_path(), ec);
    if (fs::exists(dstSteamApi, ec)) fs::remove(dstSteamApi, ec);
    fs::copy_file(val.resolvedDll64, dstSteamApi, fs::copy_options::overwrite_existing, ec);
    if (ec) {
        out.error = "Failed copying Goldberg steam_api DLL into instance: " + ec.message();
        return out;
    }

    const fs::path apiDir = dstSteamApi.parent_path();
    if (out.effectiveAppId != 0) {
        const std::string appTxt = std::to_string(out.effectiveAppId) + "\n";
        write_text(apiDir / L"steam_appid.txt", appTxt);
        write_text(ws.gameLinkDir / L"steam_appid.txt", appTxt);
    }

    write_steam_settings_bundle(apiDir / L"steam_settings", emuSaveDir, settings, profile, playerName, steamId);

    out.ok             = true;
    out.usedColdClient = false;

    Logger::instance().info(
        "SteamEmu",
        "Deployed replace_api LAN emulator for " + playerName +
            " (SteamID=" + std::to_string(steamId) +
            ", sharedPort=" + std::to_string(profile.steamEmu.listenPortBase) +
            ", P" + std::to_string(playerIndex + 1) + ")");
    return out;
}

}  // namespace sf
