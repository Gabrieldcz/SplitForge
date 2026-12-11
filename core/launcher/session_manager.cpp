#include <winsock2.h>
#include <ws2tcpip.h>

#include "core/launcher/session_manager.hpp"
#include "core/launcher/cmdline_util.hpp"

#include "core/diagnostics/logger.hpp"
#include "core/launcher/injector.hpp"
#include "core/launcher/preflight.hpp"
#include "core/patcher/config_patcher.hpp"
#include "core/steam_emu/steam_emu_manager.hpp"
#include "shared/utf8_util.hpp"

#include <tlhelp32.h>

#include <algorithm>
#include <cctype>
#include <cstring>
#include <map>
#include <set>
#include <thread>

namespace sf {

namespace fs = std::filesystem;

namespace {

// Monta um bloco de ambiente Unicode por processo filho (nunca altera variáveis de ambiente globais do Windows!)
std::vector<wchar_t> build_child_environment_block(const std::map<std::wstring, std::wstring>& overrides) {
    struct CiLess {
        bool operator()(const std::wstring& a, const std::wstring& b) const {
            return _wcsicmp(a.c_str(), b.c_str()) < 0;
        }
    };

    std::map<std::wstring, std::wstring, CiLess> envMap;
    if (LPWCH raw = GetEnvironmentStringsW()) {
        const wchar_t* p = raw;
        while (*p != L'\0') {
            const std::wstring entry(p);
            p += entry.size() + 1;
            const size_t eq = entry.find(L'=');
            if (eq != std::wstring::npos && eq > 0) {
                envMap[entry.substr(0, eq)] = entry.substr(eq + 1);
            }
        }
        FreeEnvironmentStringsW(raw);
    }

    for (const auto& [k, v] : overrides) {
        envMap[k] = v;
    }

    std::vector<wchar_t> block;
    for (const auto& [k, v] : envMap) {
        block.insert(block.end(), k.begin(), k.end());
        block.push_back(L'=');
        block.insert(block.end(), v.begin(), v.end());
        block.push_back(L'\0');
    }
    block.push_back(L'\0');  // Terminador duplo NUL exigido pelo CreateProcessW
    return block;
}

std::wstring sanitize_profile_id_w(const std::string& raw) {
    std::wstring out;
    out.reserve(raw.size());
    for (unsigned char c : raw) {
        if (std::isalnum(c) || c == '_' || c == '-') {
            out.push_back(static_cast<wchar_t>(c));
        } else {
            out.push_back(L'_');
        }
        if (out.size() >= 48) break;
    }
    return out.empty() ? L"default" : out;
}

uint32_t build_hook_flags(const GameProfile& profile, const PlayerSlotConfig& slot, bool useColdClient, bool usePhotonRedirect) {
    uint32_t flags = HookFlag_None;
    if (profile.hooks.enableXInputIsolation) {
        flags |= HookFlag_XInputIsolation;
        flags |= HookFlag_RawInputFilter;
        flags |= HookFlag_BlockWinRtGamepad;
        flags |= HookFlag_DirectInputFilter;
    } else if (profile.hooks.enableRawInputFilter) {
        flags |= HookFlag_RawInputFilter;
    }
    if (profile.hooks.blockKbmForGamepadSlots && is_gamepad_input_slot(slot.xinputSlot)) flags |= HookFlag_BlockKbmInput;
    if (profile.hooks.enableFakeFocus)       flags |= HookFlag_FakeFocus;
    if (profile.hooks.enableWindowClamp) {
        flags |= HookFlag_WindowClamp;
        flags |= HookFlag_VirtualDisplay;
    }
    if (profile.hooks.enableCursorClipClamp) flags |= HookFlag_CursorClipClamp;
    if (profile.hooks.enablePathRedirect)    flags |= HookFlag_PathRedirect;
    if (profile.hooks.enableAudioRoute && !slot.audioDeviceId.empty()) flags |= HookFlag_AudioRoute;
    if (profile.hooks.enableCrashHandler)    flags |= HookFlag_CrashHandler;
    if (profile.hooks.enableMutexIsolate)    flags |= HookFlag_MutexIsolate;
    if (profile.hooks.enableGameRegIsolate)  flags |= HookFlag_GameRegIsolate;
    if (profile.hooks.enableDxgiNoFullscreen)   flags |= HookFlag_DxgiNoFullscreen;
    if (profile.hooks.enableLanSocketBridge)    flags |= HookFlag_LanSocketBridge;
    if (profile.hooks.enableVirtualLoopbackIp)  flags |= HookFlag_VirtualLoopbackIp;
    if (profile.hooks.enableIdentityIsolate)    flags |= HookFlag_IdentityIsolate;
    if (useColdClient)                          flags |= HookFlag_SteamColdClient;
    if (usePhotonRedirect)                   flags |= HookFlag_PhotonRedirect;
    return flags;
}

// Processos auxiliares que nunca recebem o hook mesmo estando na pasta do jogo (crash handlers, anti-cheat, navegadores embutidos)
bool is_child_helper_exe(const std::wstring& exeNameLower) {
    static const wchar_t* kSkip[] = {
        L"crashhandler", L"crashreport", L"crashpad", L"unitycrashhandler", L"werfault", L"easyanticheat",
        L"battleye", L"beservice", L"anticheat", L"cefprocess", L"webhelper", L"subprocess", L"uploader",
        L"updater", L"reportbug", L"vc_redist", L"vcredist", L"dxsetup", L"conhost",
    };
    for (const wchar_t* k : kSkip) {
        if (exeNameLower.find(k) != std::wstring::npos) return true;
    }
    return false;
}

bool path_is_under(const fs::path& child, const fs::path& base) {
    if (base.empty()) return false;
    const std::wstring c = to_lower_wide(child.lexically_normal().wstring());
    std::wstring b = to_lower_wide(base.lexically_normal().wstring());
    while (!b.empty() && (b.back() == L'\\' || b.back() == L'/')) b.pop_back();
    return c.size() > b.size() && c.rfind(b, 0) == 0 && (c[b.size()] == L'\\' || c[b.size()] == L'/');
}

fs::path query_process_image(DWORD pid) {
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return {};
    wchar_t buf[MAX_PATH * 2]{};
    DWORD len = MAX_PATH * 2;
    fs::path out;
    if (QueryFullProcessImageNameW(h, 0, buf, &len)) out = fs::path(std::wstring(buf, len));
    CloseHandle(h);
    return out;
}

}  // namespace

ChildHookCtx::~ChildHookCtx() {
    if (cfg) UnmapViewOfFile(cfg);
    if (hSharedMem) CloseHandle(hSharedMem);
}

SessionManager::SessionManager() = default;

SessionManager::~SessionManager() {
    if (running_) {
        stop_session();
    }
}

bool SessionManager::start_session(const GameEntry& game,
                                   const GameProfile& profile,
                                   const AppSettings& settings,
                                   const std::vector<PlayerSlotConfig>& players,
                                   const std::vector<HidGamepadInfo>& allConnectedGamepads,
                                   bool coverTaskbar,
                                   const fs::path& hookDllPath,
                                   HWND hostHwnd,
                                   std::string* outErr,
                                   const ProgressCallback& progressCb) {
    auto report = [&](const std::string& msg, float frac) {
        if (progressCb) progressCb(msg, frac);
    };
    if (running_) {
        if (outErr) *outErr = "Ja existe uma sessao de tela dividida em andamento.";
        return false;
    }
    if (players.empty()) {
        if (outErr) *outErr = "Nenhum jogador configurado.";
        return false;
    }

    const PeArch targetArch = detect_pe_arch(game.executablePath);
    // x64 -> splitforge_hook64.dll; x86 -> splitforge_hook32.dll ao lado (o injetor escolhe pela arquitetura do processo)
    const bool canInjectHook  = !hook_dll_for_target(hookDllPath, targetArch).empty();
    const bool multiPlayer  = players.size() > 1;
    // Sem hook não há redirecionamento de AppData/Documents: com 2+ jogadores todos gravariam no MESMO save
    if (multiPlayer && !canInjectHook && !profile.allowWithoutHook) {
        const std::string why = (targetArch == PeArch::X86)
            ? "o jogo e de 32 bits (x86) e o arquivo splitforge_hook32.dll nao foi encontrado ao lado do SplitForge.exe"
            : (fs::exists(hookDllPath) ? "nao foi possivel identificar o executavel como 64 bits"
                                       : "o arquivo splitforge_hook64.dll nao foi encontrado ao lado do SplitForge.exe");
        const std::string msg = "Sessao cancelada: " + why + ". Sem o hook, os saves e os controles NAO ficam separados "
                                "e todos os jogadores gravariam no mesmo save. Para iniciar mesmo assim, ative "
                                "\"allow_without_hook\" no perfil do jogo.";
        Logger::instance().error("Session", "Refusing multi-player session without hook (arch=" +
                                            std::to_string(static_cast<int>(targetArch)) + ").");
        if (outErr) *outErr = msg;
        return false;
    }
    report("Preparando sessao e registro de backup...", 0.05f);

    hostHwnd_      = hostHwnd;
    keepSaves_     = settings.keepPlayerSaves;
    closeGraceMs_  = static_cast<DWORD>(std::clamp(profile.closeGraceMs, 0, 120000));
    hookDllPath_   = hookDllPath;
    canInjectChildren_ = canInjectHook;
    lastFamilyTick_    = 0;
    lastHidPollTick_   = 0;
    hidSignature_      = DeviceManager::raw_device_list_signature();
    knownHidPads_.clear();
    for (const auto& gp : allConnectedGamepads) knownHidPads_[to_lower_wide(gp.devicePath)] = gp;
    useGuardian_   = profile.hooks.windowGuardian;
    topmostActive_ = coverTaskbar;
    aspectToggled_ = false;
    kbmUnlocked_   = false;
    backdropShown_ = false;
    backdropMonitors_.clear();

    // Junta os retângulos completos, sem duplicatas, dos monitores cobertos pelos slots dos jogadores (para o fundo preto da sessão)
    {
        const auto allMons = WindowManager::enumerate_monitors();
        for (const auto& mon : allMons) {
            bool overlapsAny = false;
            for (const auto& p : players) {
                const SharedRect& r = p.fullSlotRect.valid() ? p.fullSlotRect : p.targetRect;
                const int mR = mon.fullRect.x + mon.fullRect.width;
                const int mB = mon.fullRect.y + mon.fullRect.height;
                if (r.x < mR && (r.x + r.width) > mon.fullRect.x &&
                    r.y < mB && (r.y + r.height) > mon.fullRect.y) {
                    overlapsAny = true;
                    break;
                }
            }
            if (overlapsAny) {
                backdropMonitors_.push_back(mon.fullRect);
            }
        }
    }

    const std::string sessionId = Logger::now_timestamp_compact();
    sessionLogDir_ = Logger::instance().create_session_log_dir();
    journal_.init_session(sessionId);

    Logger::instance().info(
        "Session",
        "Starting session " + sessionId + " for " + game.name +
            " (" + std::to_string(players.size()) + " players, coverTaskbar=" +
            (coverTaskbar ? "true" : "false") + ", steamEmu=" +
            (profile.steamEmu.enabled ? profile.steamEmu.mode : "off") +
            ", hidGamepads=" + std::to_string(allConnectedGamepads.size()) + "). Logs: " +
            wide_to_utf8(sessionLogDir_.wstring()));

    hJob_ = CreateJobObjectW(nullptr, nullptr);
    if (hJob_) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION jeli{};
        jeli.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        SetInformationJobObject(hJob_, JobObjectExtendedLimitInformation, &jeli, sizeof(jeli));
    }

    // Mescla automaticamente os pares virtuais do DirectNet do SplitForge (127.10.0.X) quando o DirectNet está rodando (sem Radmin/ZeroTier!)
    AppSettings effectiveSettings = settings;
    uint16_t directCtrlPort = 0;
    bool directGuestActive  = false;
    if (directTunnel_ && directTunnel_->is_running()) {
        const auto dtStatus = directTunnel_->get_status();
        directCtrlPort      = directTunnel_->control_rpc_port();
        directGuestActive   = (dtStatus.mode == DirectTunnelMode::Guest);
        for (const auto& vip : directTunnel_->active_virtual_peer_ips()) {
            if (std::find(effectiveSettings.remotePeerIps.begin(), effectiveSettings.remotePeerIps.end(), vip) ==
                effectiveSettings.remotePeerIps.end()) {
                effectiveSettings.remotePeerIps.push_back(vip);
            }
        }
        Logger::instance().info(
            "DirectNet",
            std::string("Session attached to DirectNet (") +
                (directGuestActive ? "Guest -> Host 127.10.0.1" : "Host PC Server") +
                ", ctrlRpcPort=" + std::to_string(directCtrlPort) + ").");
    }

    // Inicia o servidor Photon Realtime/PUN2/Voice embutido no PC Host, ou direciona o PC Convidado para o IP DirectNet/VPN do Host!
    std::string photonTargetIp;
    if (profile.steamEmu.enableLocalPhotonServer) {
        if (directGuestActive) {
            photonTargetIp = "127.10.0.1";
            Logger::instance().info("Photon", "DirectNet Guest mode: routing Photon DNS to encrypted tunnel 127.10.0.1:5058");
        } else {
            const bool isRemoteGuest = (effectiveSettings.steamAccountOffset > 0 && !settings.remotePeerIps.empty());
            if (isRemoteGuest) {
                photonTargetIp = settings.remotePeerIps.front();
                Logger::instance().info("Photon", "Guest mode: routing Photon DNS to remote Host " + photonTargetIp + ":5058");
            } else {
                report("Iniciando servidor Photon local embutido (UDP 5058/5055/5056 + TCP 4533/4530/4531)...", 0.08f);
                std::string photonErr;
                photon::PhotonServerConfig pcfg;
                if (photonServer_.start(pcfg, &photonErr)) {
                    photonTargetIp = "127.0.0.1";
                } else {
                    Logger::instance().warn("Photon", "Could not start embedded Photon server: " + photonErr +
                                                      " (falling back to external Photon Cloud)");
                }
            }
        }
    }

    instances_.clear();
    instances_.reserve(players.size());

    const uint64_t tLaunchBegin = GetTickCount64();
    const bool doSimultaneous = settings.simultaneousLaunch || (profile.launchDelayMs <= 0);
    const std::wstring profileIdW = sanitize_profile_id_w(profile.id.empty() ? game.id : profile.id);

    // Fase 0: usa SÓ o controle HID atribuído a cada jogador. O IG_xx do caminho NÃO é o índice do XInput,
    // então nunca deduzimos o controle por ele; faltando atribuição, avisa no log em vez de chutar.
    struct PreparedSlot {
        PlayerSlotConfig     slot;
        uint64_t             steamId = 0;
        std::wstring         allowedHidLower;
        uint16_t             allowedVid = 0;
        uint16_t             allowedPid = 0;
        std::wstring         allowedSerial;
        InstanceWorkspace    workspace;
        SteamEmuDeployResult emuDeploy;
        std::vector<wchar_t> childEnvBlock;
        DWORD                createFlags = CREATE_SUSPENDED | CREATE_NEW_PROCESS_GROUP;
        std::wstring         cmdLine;
        bool                 ok = false;
        std::string          err;
    };

    std::vector<PreparedSlot> prepared(players.size());
    std::set<std::wstring> claimedHidPaths;

    for (size_t i = 0; i < players.size(); ++i) {
        auto& ps = prepared[i];
        ps.slot = players[i];
        if (!ps.slot.fullSlotRect.valid()) {
            ps.slot.fullSlotRect = ps.slot.targetRect;
        }
        if (!ps.slot.safeMenuRect.valid()) {
            ps.slot.safeMenuRect = fit_rect_to_aspect(ps.slot.fullSlotRect, AspectFitMode::Fit16x9);
        }
        ps.steamId = profile.steamEmu.baseSteamId +
                     static_cast<uint64_t>(settings.steamAccountOffset + ps.slot.playerIndex);

        ps.allowedHidLower = to_lower_wide(ps.slot.hidDevicePath);
        ps.allowedVid      = ps.slot.hidVid;
        ps.allowedPid      = ps.slot.hidPid;

        if (is_gamepad_input_slot(ps.slot.xinputSlot)) {
            if (ps.allowedHidLower.empty()) {
                Logger::instance().warn("Session", ps.slot.nickname + " has no gamepad assigned: only the XInput slot " +
                                                   std::to_string(ps.slot.xinputSlot) +
                                                   " remap applies and every HID/RawInput gamepad stays hidden from this player.");
            } else if (claimedHidPaths.count(ps.allowedHidLower) > 0) {
                Logger::instance().warn("Session", "Gamepad of " + ps.slot.nickname +
                                                   " is already assigned to another player; ignoring the duplicate assignment.");
                ps.allowedHidLower.clear();
                ps.allowedVid = 0;
                ps.allowedPid = 0;
            } else {
                bool connected = false;
                for (const auto& gp : allConnectedGamepads) {
                    if (to_lower_wide(gp.devicePath) == ps.allowedHidLower) {
                        connected = true;
                        ps.allowedSerial = gp.serial;
                        if (ps.allowedVid == 0) ps.allowedVid = gp.vid;
                        if (ps.allowedPid == 0) ps.allowedPid = gp.pid;
                        break;
                    }
                }
                if (!connected) {
                    Logger::instance().warn("Session", "Assigned gamepad of " + ps.slot.nickname +
                                                       " is not connected right now; it will be picked up again if it reconnects.");
                }
                claimedHidPaths.insert(ps.allowedHidLower);
            }
        }
    }

    // Fase 1: prepara EM PARALELO os workspaces NTFS, ColdClient/SteamEmu e patches de config de TODOS os jogadores!
    report("Preparando " + std::to_string(players.size()) + " instancias em paralelo (NTFS + Steam LAN)...", 0.15f);

    auto prepare_one = [&](PreparedSlot& ps) {
        std::string localErr;
        if (!WorkspaceBuilder::build_instance_workspace(
                game.installDir, game.executablePath, profile, settings.customInstanceRoot,
                ps.slot.playerIndex, ps.workspace, &localErr)) {
            Logger::instance().error("Session", "Workspace build failed (" + ps.slot.nickname + "): " + localErr);
            ps.err = "Nao foi possivel preparar a pasta de " + ps.slot.nickname + ". " + localErr;
            return;
        }

        ps.emuDeploy.ok = true;
        if (profile.steamEmu.enabled) {
            ps.emuDeploy = SteamEmuManager::deploy_for_instance(
                effectiveSettings, profile, ps.workspace, game.steamAppId,
                ps.slot.playerIndex, ps.slot.nickname, ps.steamId);
            if (!ps.emuDeploy.ok) {
                Logger::instance().error("Session", "Steam LAN deploy failed (" + ps.slot.nickname + "): " + ps.emuDeploy.error);
                ps.err = "Falha ao preparar o Steam LAN de " + ps.slot.nickname + " (detalhes no log): " + ps.emuDeploy.error;
                return;
            }
        }

        PatchScopeDirs scopeDirs{
            ps.workspace.gameLinkDir,
            ps.workspace.appDataDir,
            ps.workspace.localAppDataDir,
            ps.workspace.localAppDataLowDir,
            ps.workspace.documentsDir,
            ps.workspace.inPlace,
        };
        ConfigPatcher::seed_isolated_files(profile, scopeDirs);

        TemplateVars tv;
        tv.width       = ps.slot.targetRect.width;
        tv.height      = ps.slot.targetRect.height;
        tv.x           = ps.slot.targetRect.x;
        tv.y           = ps.slot.targetRect.y;
        tv.playerIndex = ps.slot.playerIndex;
        tv.playerName  = ps.slot.nickname;
        tv.steamId     = ps.steamId;
        tv.instanceDir = wide_to_utf8(ps.workspace.gameLinkDir.wstring());
        tv.saveDir     = wide_to_utf8(ps.workspace.profileDir.wstring());

        if (!ConfigPatcher::apply_profile_patches(profile, scopeDirs, tv, journal_, &localErr)) {
            Logger::instance().error("Session", "Config patch failed (" + ps.slot.nickname + "): " + localErr);
            ps.err = "Falha ao ajustar as configuracoes do jogo para " + ps.slot.nickname + ": " + localErr;
            return;
        }

        ps.createFlags = CREATE_SUSPENDED | CREATE_NEW_PROCESS_GROUP;
        std::map<std::wstring, std::wstring> envOverrides;
        if (profile.steamEmu.enabled && ps.emuDeploy.effectiveAppId != 0) {
            const std::wstring appIdW = std::to_wstring(ps.emuDeploy.effectiveAppId);
            envOverrides[L"SteamAppId"]         = appIdW;
            envOverrides[L"SteamGameId"]        = appIdW;
            envOverrides[L"SteamOverlayGameId"] = appIdW;
            envOverrides[L"SteamClientLaunch"]  = L"1";
            envOverrides[L"SteamEnv"]           = L"1";
        } else if (ps.workspace.inPlace && game.steamAppId != 0) {
            // Variáveis de ambiente de AppID documentadas do Steamworks para o cliente Steam real (sem sequestro de HKCU do ColdClient)
            const std::wstring appIdW = std::to_wstring(game.steamAppId);
            envOverrides[L"SteamAppId"]  = appIdW;
            envOverrides[L"SteamGameId"] = appIdW;
        }
        if (profile.hooks.enablePathRedirect) {
            // Mesmas pastas que a DLL redireciona (SHGetKnownFolderPath/SHGetFolderPath), agora também para quem lê
            // %APPDATA%/%LOCALAPPDATA%/%USERPROFILE% direto do ambiente. O _profile tem o mesmo layout do perfil do
            // Windows (AppData\Roaming, AppData\Local, AppData\LocalLow, Documents), então USERPROFILE fica coerente.
            envOverrides[L"APPDATA"]      = ps.workspace.appDataDir.wstring();
            envOverrides[L"LOCALAPPDATA"] = ps.workspace.localAppDataDir.wstring();
            envOverrides[L"USERPROFILE"]  = ps.workspace.profileDir.wstring();
        }
        if (!envOverrides.empty()) {
            ps.childEnvBlock = build_child_environment_block(envOverrides);
            ps.createFlags  |= CREATE_UNICODE_ENVIRONMENT;
        }

        ps.cmdLine = quote_arg(ps.workspace.executablePath.wstring());
        for (const auto& arg : profile.launchArgs) {
            ps.cmdLine += L" " + quote_arg(utf8_to_wide(expand_template_string(arg, tv)));
        }
        ps.ok = true;
    };

    if (prepared.size() > 1) {
        std::vector<std::thread> prepThreads;
        prepThreads.reserve(prepared.size());
        for (auto& ps : prepared) {
            prepThreads.emplace_back(prepare_one, std::ref(ps));
        }
        for (auto& t : prepThreads) {
            if (t.joinable()) t.join();
        }
    } else {
        prepare_one(prepared[0]);
    }

    for (auto& ps : prepared) {
        if (!ps.ok) {
            Logger::instance().error("Session", ps.err);
            if (outErr) *outErr = ps.err;
            // Registra os workspaces montados parcialmente para que o stop_session os limpe direito
            for (auto& anyPs : prepared) {
                if (!anyPs.workspace.rootDir.empty()) {
                    ActiveInstance tmp;
                    tmp.slot      = anyPs.slot;
                    tmp.workspace = std::move(anyPs.workspace);
                    instances_.push_back(std::move(tmp));
                }
            }
            stop_session_internal(0);
            return false;
        }
    }

    // Fase 2: cria todos os processos SUSPENSOS + memória compartilhada (IPC v7) + injeta os hooks
    report("Injetando hooks nas " + std::to_string(players.size()) + " instancias...", 0.65f);
    std::vector<HANDLE> suspendedThreads;
    suspendedThreads.reserve(prepared.size());

    auto close_pending_threads = [&]() {
        for (HANDLE ht : suspendedThreads) {
            if (ht) CloseHandle(ht);
        }
        suspendedThreads.clear();
    };

    for (size_t i = 0; i < prepared.size(); ++i) {
        auto& ps = prepared[i];
        ActiveInstance inst;
        inst.slot      = ps.slot;
        inst.workspace = std::move(ps.workspace);

        STARTUPINFOW si{};
        si.cb = sizeof(si);
        PROCESS_INFORMATION pi{};
        const std::wstring workDir = inst.workspace.executablePath.parent_path().wstring();

        std::vector<wchar_t> cmdBuf(ps.cmdLine.begin(), ps.cmdLine.end());
        cmdBuf.push_back(L'\0');

        const BOOL launched = CreateProcessW(
            inst.workspace.executablePath.c_str(),
            cmdBuf.data(),
            nullptr, nullptr, FALSE,
            ps.createFlags,
            ps.childEnvBlock.empty() ? nullptr : ps.childEnvBlock.data(),
            workDir.c_str(),
            &si, &pi);

        if (!launched) {
            const DWORD cpErr = GetLastError();
            Logger::instance().error("Session", "CreateProcessW failed for P" + std::to_string(ps.slot.playerIndex + 1) +
                                                ": " + format_win32_error(cpErr));
            if (outErr) *outErr = "Nao foi possivel abrir o jogo para " + ps.slot.nickname + " (" + format_win32_error(cpErr) +
                                  "). Confira se o executavel existe e se o antivirus nao o bloqueou.";
            close_pending_threads();
            instances_.push_back(std::move(inst));
            stop_session_internal(0);
            return false;
        }

        if (hJob_) {
            AssignProcessToJobObject(hJob_, pi.hProcess);
        }

        inst.pid      = pi.dwProcessId;
        inst.hProcess = pi.hProcess;
        inst.alive    = true;
        inst.familyPids.insert(inst.pid);
        inst.allowedHidLower = is_gamepad_input_slot(ps.slot.xinputSlot) ? ps.allowedHidLower : std::wstring();
        inst.allowedVid      = ps.allowedVid;
        inst.allowedPid      = ps.allowedPid;
        inst.allowedSerial   = ps.allowedSerial;

        // HookConfig em memória compartilhada (IPC v7) ANTES de injetar a DLL
        const std::wstring shmName = make_shared_mem_name(inst.pid);
        inst.hSharedMem = CreateFileMappingW(
            INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(HookConfig), shmName.c_str());
        if (inst.hSharedMem) {
            inst.sharedCfg = reinterpret_cast<HookConfig*>(
                MapViewOfFile(inst.hSharedMem, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(HookConfig)));
            if (inst.sharedCfg) {
                std::memset(static_cast<void*>(inst.sharedCfg), 0, sizeof(HookConfig));
                inst.sharedCfg->magic              = kIpcMagic;
                inst.sharedCfg->version            = kIpcVersion;
                inst.sharedCfg->structSize         = sizeof(HookConfig);
                inst.sharedCfg->flags              = build_hook_flags(profile, ps.slot, ps.emuDeploy.usedColdClient, !photonTargetIp.empty());
                inst.sharedCfg->hostPid            = GetCurrentProcessId();
                inst.sharedCfg->targetPid          = inst.pid;
                inst.sharedCfg->playerIndex        = ps.slot.playerIndex;
                inst.sharedCfg->playerCount        = static_cast<int32_t>(players.size());
                inst.sharedCfg->assignedXInputSlot = ps.slot.xinputSlot;
                inst.sharedCfg->stripBorders       = profile.hooks.stripBorders ? 1u : 0u;
                inst.sharedCfg->coverTaskbar       = coverTaskbar ? 1u : 0u;
                inst.sharedCfg->topmostEnabled     = coverTaskbar ? 1 : 0;
                inst.sharedCfg->allowedVid         = ps.allowedVid;
                inst.sharedCfg->allowedPid         = ps.allowedPid;
                inst.sharedCfg->steamAppId         = ps.emuDeploy.effectiveAppId;
                write_live_target_rect(inst.sharedCfg, active_rect_for(inst.slot));

                if (is_gamepad_input_slot(ps.slot.xinputSlot) && !ps.allowedHidLower.empty()) {
                    safe_wcscpy(inst.sharedCfg->allowedHidPath, kMaxHidPathBuf, ps.allowedHidLower);
                }

                uint32_t blkIdx = 0;
                for (const auto& gp : allConnectedGamepads) {
                    if (blkIdx >= kMaxBlockedHids) break;
                    const std::wstring gpLower = to_lower_wide(gp.devicePath);
                    if (is_gamepad_input_slot(ps.slot.xinputSlot) && !ps.allowedHidLower.empty() && gpLower == ps.allowedHidLower) {
                        continue;
                    }
                    safe_wcscpy(inst.sharedCfg->blockedHidPaths[blkIdx++], kMaxHidPathBuf, gpLower);
                }
                inst.sharedCfg->blockedHidCount = blkIdx;

                safe_wcscpy(inst.sharedCfg->redirectAppData,         kMaxPathBuf, inst.workspace.appDataDir.wstring());
                safe_wcscpy(inst.sharedCfg->redirectLocalAppData,    kMaxPathBuf, inst.workspace.localAppDataDir.wstring());
                safe_wcscpy(inst.sharedCfg->redirectLocalAppDataLow, kMaxPathBuf, inst.workspace.localAppDataLowDir.wstring());
                safe_wcscpy(inst.sharedCfg->redirectDocuments,       kMaxPathBuf, inst.workspace.documentsDir.wstring());

                if (ps.emuDeploy.usedColdClient) {
                    safe_wcscpy(inst.sharedCfg->steamClientDll64, kMaxPathBuf, ps.emuDeploy.deployedClient64.wstring());
                    safe_wcscpy(inst.sharedCfg->steamClientDll32, kMaxPathBuf, ps.emuDeploy.deployedClient32.wstring());
                    safe_wcscpy(inst.sharedCfg->steamPathDir,     kMaxPathBuf, inst.workspace.gameLinkDir.wstring());
                    safe_wcscpy(inst.sharedCfg->steamExePath,     kMaxPathBuf, inst.workspace.executablePath.wstring());
                }

                safe_wcscpy(inst.sharedCfg->audioDeviceId,           256,         ps.slot.audioDeviceId);
                if (!photonTargetIp.empty()) {
                    std::strncpy(inst.sharedCfg->photonTargetIp, photonTargetIp.c_str(), sizeof(inst.sharedCfg->photonTargetIp) - 1);
                    inst.sharedCfg->photonTargetIp[sizeof(inst.sharedCfg->photonTargetIp) - 1] = '\0';
                }
                uint32_t relayIdx = 0;
                for (const auto& peerIp : effectiveSettings.remotePeerIps) {
                    if (relayIdx >= kMaxLanRelayPeers) break;
                    in_addr ad{};
                    if (inet_pton(AF_INET, peerIp.c_str(), &ad) == 1 && ad.s_addr != 0) {
                        inst.sharedCfg->lanRelayPeerIpsNet[relayIdx++] = ad.s_addr;
                    }
                }
                inst.sharedCfg->lanRelayPeerCount    = relayIdx;
                inst.sharedCfg->directTunnelCtrlPort = directCtrlPort;
                inst.sharedCfg->steamListenPort      = profile.steamEmu.enabled
                                                           ? (profile.steamEmu.listenPortBase ? profile.steamEmu.listenPortBase : 47584u)
                                                           : 0u;
                const uint32_t loopOctet = static_cast<uint32_t>(std::clamp(ps.slot.playerIndex + 1, 1, 31));
                inst.sharedCfg->virtualLoopbackIpNet = htonl(0x7F000000u | loopOctet);  // 127.0.0.1 .. 127.0.0.31
                safe_wcscpy(inst.sharedCfg->logDir,                  kMaxPathBuf, sessionLogDir_.wstring());
                safe_wcscpy(inst.sharedCfg->instanceName,            64,          utf8_to_wide(ps.slot.nickname));
                safe_wcscpy(inst.sharedCfg->gameProfileId,           64,          profileIdW);
            }
        }

        if (canInjectHook && inst.sharedCfg) {
            std::string injErr;
            if (inject_hook_dll_suspended(pi.hProcess, inst.pid, hookDllPath, inst.sharedCfg, &injErr)) {
                inst.hookInjected = true;
            } else {
                Logger::instance().warn("Session", "Hook injection failed for P" + std::to_string(ps.slot.playerIndex + 1) +
                                                   ": " + injErr);
            }
        }

        // Sem hook ativo numa sessão com 2+ jogadores os saves seriam compartilhados: aborta ANTES de liberar o processo
        if (multiPlayer && !inst.hookInjected && !profile.allowWithoutHook) {
            Logger::instance().error("Session", "Aborting: hook not active for " + ps.slot.nickname + ".");
            if (outErr) *outErr = "Sessao cancelada: o hook do SplitForge nao foi ativado em " + ps.slot.nickname +
                                  " (detalhes no log). Sem ele, os saves e os controles nao ficam separados entre os "
                                  "jogadores. Para iniciar mesmo assim, ative \"allow_without_hook\" no perfil do jogo.";
            CloseHandle(pi.hThread);
            close_pending_threads();
            instances_.push_back(std::move(inst));
            stop_session_internal(0);
            return false;
        }

        Logger::instance().info(
            "Session",
            "Prepared " + ps.slot.nickname + " (PID=" + std::to_string(inst.pid) +
                ", SteamID=" + std::to_string(ps.steamId) +
                ", ColdClient=" + (ps.emuDeploy.usedColdClient ? "ON" : "OFF") +
                ", XInputSlot=" + std::to_string(ps.slot.xinputSlot) +
                ", BlockedHIDs=" + std::to_string(inst.sharedCfg ? inst.sharedCfg->blockedHidCount : 0u) +
                ", Rect=" + std::to_string(ps.slot.targetRect.width) + "x" +
                std::to_string(ps.slot.targetRect.height) + "@" +
                std::to_string(ps.slot.targetRect.x) + "," + std::to_string(ps.slot.targetRect.y) + ").");

        instances_.push_back(std::move(inst));

        if (doSimultaneous) {
            suspendedThreads.push_back(pi.hThread);
        } else {
            ResumeThread(pi.hThread);
            CloseHandle(pi.hThread);
            if (i + 1 < prepared.size() && profile.launchDelayMs > 0) {
                report("Aguardando estabilizacao antes do proximo jogador...",
                       0.65f + 0.30f * static_cast<float>(i + 1) / static_cast<float>(prepared.size()));
                Sleep(static_cast<DWORD>(std::clamp(profile.launchDelayMs, 200, 15000)));
            }
        }
    }

    // Fase 3: libera ao mesmo tempo TODAS as instâncias de tela dividida (um intervalo mínimo de 80ms elimina disputas de microssegundos
    // no cache de shaders do D3D / bind de porta UDP escalonada do gbe_fork, continuando visualmente simultâneo)!
    if (doSimultaneous && !suspendedThreads.empty()) {
        report("Abrindo todas as " + std::to_string(suspendedThreads.size()) + " telas simultaneamente...", 0.94f);
        const uint64_t tResume = GetTickCount64();
        for (size_t i = 0; i < suspendedThreads.size(); ++i) {
            ResumeThread(suspendedThreads[i]);
            CloseHandle(suspendedThreads[i]);
            if (i + 1 < suspendedThreads.size()) {
                Sleep(80);
            }
        }
        suspendedThreads.clear();
        Logger::instance().info(
            "Session",
            "Simultaneous launch: resumed " + std::to_string(instances_.size()) +
                " instances in " + std::to_string(GetTickCount64() - tResume) +
                " ms (total prep+launch=" + std::to_string(GetTickCount64() - tLaunchBegin) + " ms).");
    }

    report("Sessao iniciada com sucesso.", 1.0f);
    running_          = true;
    naturalEndPending_ = false;
    sessionStartTick_ = GetTickCount64();
    lastEnforceTick_  = 0;
    return true;
}

SharedRect SessionManager::active_rect_for(const PlayerSlotConfig& slot) const {
    if (!aspectToggled_) {
        return slot.targetRect;
    }
    const bool startedFull =
        slot.fullSlotRect.valid() &&
        slot.targetRect.width == slot.fullSlotRect.width &&
        slot.targetRect.height == slot.fullSlotRect.height;
    if (startedFull) {
        return slot.safeMenuRect.valid() ? slot.safeMenuRect : slot.targetRect;
    }
    return slot.fullSlotRect.valid() ? slot.fullSlotRect : slot.targetRect;
}

void SessionManager::attach_ui_thread_hooks(HWND hostHwnd, const AppSettings& settings) {
    hostHwnd_ = hostHwnd;
    if (!running_) return;
    windowMgr_.create_backdrops(backdropMonitors_, topmostActive_);
    backdropShown_ = false;
    if (useGuardian_) {
        windowMgr_.start_guardian();
    }
    if (hostHwnd_) {
        windowMgr_.register_session_hotkeys(
            hostHwnd_, settings.repositionMod, settings.repositionVk, settings.stopAllMod, settings.stopAllVk);
    }
}

void SessionManager::detach_ui_thread_hooks(HWND hostHwnd) {
    windowMgr_.stop_guardian();
    windowMgr_.clear_managed_windows();
    windowMgr_.destroy_backdrops();
    backdropShown_ = false;
    HWND h = hostHwnd ? hostHwnd : hostHwnd_;
    if (h) {
        windowMgr_.unregister_session_hotkeys(h);
    }
}

void SessionManager::tick() {
    if (!running_ || naturalEndPending_) return;

    bool anyAlive = false;
    bool managedChanged = false;
    std::vector<ManagedWindow> managedList;
    std::vector<HWND> gameHwnds;

    // 1) Processo lançado de cada jogador: quando ele sai, pode ser só o launcher (o jogo real continua como filho no job)
    bool forceFamilyRefresh = false;
    for (auto& inst : instances_) {
        if (inst.alive && inst.hProcess && !inst.rootExited) {
            if (WaitForSingleObject(inst.hProcess, 0) == WAIT_OBJECT_0) {
                DWORD exitCode = 0;
                GetExitCodeProcess(inst.hProcess, &exitCode);
                inst.rootExited = true;
                forceFamilyRefresh = true;
                Logger::instance().info(
                    "Session",
                    inst.slot.nickname + " (PID=" + std::to_string(inst.pid) +
                        ") exited with code " + std::to_string(exitCode) + ".");
                if (exitCode == 51u) {
                    Logger::instance().warn(
                        "Session",
                        "Exit code 51 (SteamStub Application load error 3:0000065432): este jogo usa protecao SteamStub (.bind). "
                        "Desative 'Emulador Steam LAN', ative 'Executar na pasta original (in-place)' e mantenha a Steam real aberta e logada.");
                }
            }
        }
    }

    // 2) Processos do job da sessão: segue launcher -> jogo real e injeta o hook nos filhos que forem o jogo
    const uint64_t famNow = GetTickCount64();
    if (hJob_ && (forceFamilyRefresh || famNow - lastFamilyTick_ >= 1000ULL)) {
        lastFamilyTick_ = famNow;
        refresh_instance_families();
    }

    // 3) Reconexão de controles: atualiza os caminhos HID da memória compartilhada
    if (famNow - lastHidPollTick_ >= 1500ULL) {
        lastHidPollTick_ = famNow;
        poll_hid_reconnects();
    }

    for (auto& inst : instances_) {
        if (inst.alive) {
            const bool rootAlive = !inst.rootExited;
            const bool childrenAlive = !inst.liveChildPids.empty();
            if (!rootAlive && !childrenAlive) {
                inst.alive = false;
                Logger::instance().info("Session", inst.slot.nickname + ": no game process left in the session job.");
            } else {
                anyAlive = true;
            }
        }

        if (!inst.alive) continue;

        const uint64_t tickNow = GetTickCount64();
        const bool inStartupBurst = (tickNow - sessionStartTick_ < 12000ULL);
        const bool haveLiveVisibleHwnd = (inst.hwnd && IsWindow(inst.hwnd) && IsWindowVisible(inst.hwnd));
        HWND candidate = inst.hwnd;
        // Sondagem rápida nos primeiros 12s (quando os jogos trocam janelas de splash/GLFW/Unity), em baixa frequência depois de estabilizar!
        const uint64_t probeInterval = inStartupBurst ? 500ULL : 3500ULL;
        if (!haveLiveVisibleHwnd || (tickNow - inst.lastWindowProbeTick >= probeInterval)) {
            inst.lastWindowProbeTick = tickNow;
            // Procura em TODOS os processos vivos do jogador (o launcher pode ter aberto o jogo real como filho)
            std::vector<DWORD> pids;
            if (!inst.rootExited) pids.push_back(inst.pid);
            pids.insert(pids.end(), inst.liveChildPids.begin(), inst.liveChildPids.end());
            HWND probed = WindowManager::find_main_window_for_pids(pids);
            auto try_cfg_hwnd = [&](HookConfig* cfg) {
                if (probed || !cfg) return;
                const LONGLONG rawHwnd = InterlockedCompareExchange64(&cfg->mainHwnd, 0, 0);
                HWND hRaw = reinterpret_cast<HWND>(rawHwnd);
                if (hRaw && IsWindow(hRaw) && IsWindowVisible(hRaw)) {
                    probed = hRaw;
                }
            };
            if (!inst.rootExited) try_cfg_hwnd(inst.sharedCfg);
            for (const auto& ch : inst.childHooks) try_cfg_hwnd(ch->cfg);
            if (probed) candidate = probed;
        }
        if (candidate && candidate != inst.hwnd) {
            inst.hwnd = candidate;
            inst.layoutApplied = false;
            managedChanged = true;
            Logger::instance().info(
                "Window",
                "Attached main window for " + inst.slot.nickname + " (PID=" + std::to_string(inst.pid) + ").");
        }

        if (inst.hwnd && IsWindow(inst.hwnd)) {
            const SharedRect activeRect = active_rect_for(inst.slot);
            const bool strip = inst.sharedCfg ? (inst.sharedCfg->stripBorders != 0) : true;
            if (!minimized_ && !inst.layoutApplied) {
                WindowManager::apply_window_layout(inst.hwnd, activeRect, strip, topmostActive_);
                WindowManager::send_fake_focus_wakeup(inst.hwnd);
                inst.layoutApplied = true;
                managedChanged = true;
            }
            managedList.push_back(ManagedWindow{inst.pid, inst.hwnd, activeRect, strip, topmostActive_});
            gameHwnds.push_back(inst.hwnd);
        }
    }

    if (managedChanged) {
        windowMgr_.set_managed_windows(managedList);
    }

    const bool hostFocused = (hostHwnd_ && GetForegroundWindow() == hostHwnd_);
    const bool wantBackdrop = (!minimized_ && !hostFocused && topmostActive_ && !gameHwnds.empty());
    if (managedChanged || wantBackdrop != backdropShown_) {
        windowMgr_.update_backdrops_zorder(gameHwnds, wantBackdrop, topmostActive_);
        backdropShown_ = wantBackdrop;
    }

    const uint64_t now = GetTickCount64();
    const uint64_t enforceInterval = (now - sessionStartTick_ < 12000ULL) ? 400ULL : 1200ULL;
    if (!minimized_ && useGuardian_ && now - lastEnforceTick_ >= enforceInterval) {
        lastEnforceTick_ = now;
        bool anyRepositioned = false;
        for (const auto& mw : managedList) {
            RECT r{};
            const bool isTopmost = (GetWindowLongPtrW(mw.hwnd, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0;
            const bool needTopmostFix = (!hostFocused && topmostActive_ && !isTopmost);
            if (GetWindowRect(mw.hwnd, &r)) {
                // Mesma regra (e tolerância) do guardião de janelas
                const bool drifted = WindowManager::rect_drifted(r, mw.targetRect);
                if (drifted || needTopmostFix) {
                    WindowManager::apply_window_layout(mw.hwnd, mw.targetRect, mw.stripBorders, topmostActive_ && !hostFocused);
                    anyRepositioned = true;
                }
            }
        }
        if (anyRepositioned && wantBackdrop) {
            windowMgr_.update_backdrops_zorder(gameHwnds, true, topmostActive_);
        }
    }

    if (!anyAlive && !instances_.empty()) {
        // Só sinaliza: restaurar backups e limpar leva segundos e o tick roda na thread da interface (congelava a
        // janela). A interface chama o mesmo encerramento em segundo plano do botão Encerrar.
        Logger::instance().info("Session", "All game instances exited; restoring backups and cleaning up.");
        windowMgr_.destroy_backdrops();
        backdropShown_     = false;
        naturalEndPending_ = true;
    }
}

void SessionManager::reposition_all() {
    if (!running_) return;
    if (minimized_) {
        minimized_ = false;
        windowMgr_.set_guardian_paused(false);
    }
    Logger::instance().info("Window", "Repositioning all active split-screen instances & re-asserting Fake Focus.");
    std::vector<ManagedWindow> managedList;
    std::vector<HWND> gameHwnds;
    for (auto& inst : instances_) {
        if (!inst.alive) continue;
        std::vector<DWORD> pids;
        if (!inst.rootExited) pids.push_back(inst.pid);
        pids.insert(pids.end(), inst.liveChildPids.begin(), inst.liveChildPids.end());
        HWND h = WindowManager::find_main_window_for_pids(pids);
        if (h) inst.hwnd = h;
        const SharedRect activeRect = active_rect_for(inst.slot);
        auto push_cfg = [&](HookConfig* cfg) {
            if (!cfg) return;
            InterlockedExchange(&cfg->minimized, 0);
            write_live_target_rect(cfg, activeRect);
            InterlockedExchange(&cfg->topmostEnabled, topmostActive_ ? 1 : 0);
        };
        push_cfg(inst.sharedCfg);
        for (const auto& ch : inst.childHooks) push_cfg(ch->cfg);
        if (inst.hwnd && IsWindow(inst.hwnd)) {
            if (IsIconic(inst.hwnd)) {
                ShowWindow(inst.hwnd, SW_RESTORE);
            }
            const bool strip = inst.sharedCfg ? (inst.sharedCfg->stripBorders != 0) : true;
            WindowManager::apply_window_layout(inst.hwnd, activeRect, strip, topmostActive_);
            WindowManager::send_fake_focus_wakeup(inst.hwnd);
            inst.layoutApplied = true;
            managedList.push_back(ManagedWindow{inst.pid, inst.hwnd, activeRect, strip, topmostActive_});
            gameHwnds.push_back(inst.hwnd);
        }
    }
    windowMgr_.set_managed_windows(managedList);
    const bool showBd = topmostActive_ && !gameHwnds.empty();
    windowMgr_.update_backdrops_zorder(gameHwnds, showBd, topmostActive_);
    backdropShown_ = showBd;
}

void SessionManager::toggle_minimize_all() {
    if (!running_) return;
    minimized_ = !minimized_;
    if (minimized_) {
        windowMgr_.set_guardian_paused(true);
        windowMgr_.update_backdrops_zorder({}, false, false);
        backdropShown_ = false;
        ClipCursor(nullptr);
        for (auto& inst : instances_) {
            if (!inst.alive) continue;
            if (inst.sharedCfg) {
                InterlockedExchange(&inst.sharedCfg->minimized, 1);
            }
            for (const auto& ch : inst.childHooks) {
                if (ch->cfg) InterlockedExchange(&ch->cfg->minimized, 1);
            }
            if (inst.hwnd && IsWindow(inst.hwnd)) {
                SetWindowPos(inst.hwnd, HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
                ShowWindow(inst.hwnd, SW_MINIMIZE);
            }
        }
        Logger::instance().info("Window", "Minimized all split-screen windows (Ctrl+Down). Press Ctrl+Down again to restore.");
    } else {
        Logger::instance().info("Window", "Restoring all split-screen windows (Ctrl+Down).");
        reposition_all();
    }
}

void SessionManager::toggle_topmost() {
    if (!running_) return;
    topmostActive_ = !topmostActive_;
    Logger::instance().info("Window", std::string("Toggled Topmost (Hide Taskbar): ") + (topmostActive_ ? "ON" : "OFF"));
    reposition_all();
}

void SessionManager::toggle_menu_aspect_mode() {
    if (!running_) return;
    aspectToggled_ = !aspectToggled_;
    Logger::instance().info(
        "Window",
        std::string("Toggled live Aspect Fit mode (Ctrl+M): ") +
            (aspectToggled_ ? "Alternate (Full <-> 16:9)" : "Primary"));
    reposition_all();
}

void SessionManager::toggle_kbm_unlock() {
    if (!running_) return;
    kbmUnlocked_ = !kbmUnlocked_;
    for (auto& inst : instances_) {
        if (inst.sharedCfg) {
            InterlockedExchange(&inst.sharedCfg->kbmUnlocked, kbmUnlocked_ ? 1 : 0);
        }
        for (const auto& ch : inst.childHooks) {
            if (ch->cfg) InterlockedExchange(&ch->cfg->kbmUnlocked, kbmUnlocked_ ? 1 : 0);
        }
    }
    if (kbmUnlocked_) {
        ClipCursor(nullptr);  // Solta qualquer clip de cursor ativo para o mouse andar livre entre as telas divididas
    }
    Logger::instance().info(
        "Input",
        std::string("Toggled live Keyboard/Mouse Unlock (Ctrl+Home): ") +
            (kbmUnlocked_ ? "UNLOCKED (click any screen to type codes/chat)" : "LOCKED (gamepad isolation active)"));
}

void SessionManager::cleanup_instance_handles(ActiveInstance& inst) {
    if (inst.sharedCfg) {
        UnmapViewOfFile(inst.sharedCfg);
        inst.sharedCfg = nullptr;
    }
    if (inst.hSharedMem) {
        CloseHandle(inst.hSharedMem);
        inst.hSharedMem = nullptr;
    }
    if (inst.hProcess) {
        CloseHandle(inst.hProcess);
        inst.hProcess = nullptr;
    }
    inst.childHooks.clear();  // A thread de injeção, se ainda rodar, segura a própria cópia (shared_ptr)
}

void SessionManager::stop_session() {
    stop_session_internal(closeGraceMs_);
}

void SessionManager::stop_session_internal(DWORD graceMs) {
    Logger::instance().info("Session", "Stopping session and restoring state...");
    naturalEndPending_ = false;
    minimized_ = false;
    windowMgr_.set_guardian_paused(false);
    photonServer_.stop();
    windowMgr_.stop_guardian();
    windowMgr_.clear_managed_windows();
    if (hostHwnd_) {
        windowMgr_.unregister_session_hotkeys(hostHwnd_);
    }

    std::vector<HANDLE> runningProcs;
    for (auto& inst : instances_) {
        if (inst.sharedCfg) {
            InterlockedExchange(&inst.sharedCfg->shutdownRequested, 1);
        }
        for (const auto& ch : inst.childHooks) {
            if (ch->cfg) InterlockedExchange(&ch->cfg->shutdownRequested, 1);
        }
        if (inst.alive && inst.hwnd && IsWindow(inst.hwnd)) {
            PostMessageW(inst.hwnd, WM_CLOSE, 0, 0);
        }
        if (inst.alive && inst.hProcess && !inst.rootExited) {
            runningProcs.push_back(inst.hProcess);
        }
    }

    // Dá tempo (close_grace_ms do perfil) para os jogos salvarem e fecharem sozinhos; sai antes se todos fecharem
    const uint64_t tWait = GetTickCount64();
    if (graceMs > 0) {
        if (hJob_) {
            while (GetTickCount64() - tWait < graceMs) {
                JOBOBJECT_BASIC_ACCOUNTING_INFORMATION acct{};
                if (!QueryInformationJobObject(hJob_, JobObjectBasicAccountingInformation, &acct, sizeof(acct), nullptr) ||
                    acct.ActiveProcesses == 0) {
                    break;
                }
                Sleep(100);
            }
        } else if (!runningProcs.empty()) {
            WaitForMultipleObjects(static_cast<DWORD>(std::min<size_t>(runningProcs.size(), MAXIMUM_WAIT_OBJECTS)),
                                   runningProcs.data(), TRUE, graceMs);
        }
    }
    if (hJob_) {
        JOBOBJECT_BASIC_ACCOUNTING_INFORMATION acct{};
        if (QueryInformationJobObject(hJob_, JobObjectBasicAccountingInformation, &acct, sizeof(acct), nullptr) &&
            acct.ActiveProcesses > 0) {
            Logger::instance().warn("Session", std::to_string(acct.ActiveProcesses) + " game process(es) still running after " +
                                               std::to_string(GetTickCount64() - tWait) + " ms; terminating the session job.");
        }
        TerminateJobObject(hJob_, 0);
        CloseHandle(hJob_);
        hJob_ = nullptr;
    }

    // Threads de injeção em filhos: o processo-alvo já foi encerrado, então elas terminam rápido
    {
        std::vector<std::thread> threads;
        {
            std::lock_guard<std::mutex> lock(childThreadsMu_);
            threads.swap(childInjectThreads_);
        }
        for (auto& t : threads) {
            if (t.joinable()) t.join();
        }
    }

    for (auto& inst : instances_) {
        if (inst.hProcess) {
            WaitForSingleObject(inst.hProcess, 2500);
        }
        cleanup_instance_handles(inst);
    }

    for (auto& inst : instances_) {
        std::string err;
        if (!WorkspaceBuilder::cleanup_workspace(inst.workspace, keepSaves_, &err)) {
            Logger::instance().warn("Workspace", "Cleanup warning for " + inst.slot.nickname + ": " + err);
        }
    }
    instances_.clear();

    std::string restErr;
    if (!journal_.restore_all(&restErr)) {
        Logger::instance().error("Backup", "Restore issue: " + restErr);
    } else {
        Logger::instance().info("Backup", "Session backup journal restored cleanly.");
    }

    running_ = false;
    seenJobPids_.clear();
    Logger::instance().info("Session", "Session stopped cleanly.");
}

std::vector<DWORD> SessionManager::query_job_pids() const {
    std::vector<DWORD> out;
    if (!hJob_) return out;
    // JOBOBJECT_BASIC_PROCESS_ID_LIST tem tamanho variável: reserva espaço para até 1024 processos
    std::vector<uint8_t> buf(sizeof(JOBOBJECT_BASIC_PROCESS_ID_LIST) + 1024 * sizeof(ULONG_PTR));
    auto* list = reinterpret_cast<JOBOBJECT_BASIC_PROCESS_ID_LIST*>(buf.data());
    if (!QueryInformationJobObject(hJob_, JobObjectBasicProcessIdList, list, static_cast<DWORD>(buf.size()), nullptr)) {
        return out;
    }
    for (DWORD i = 0; i < list->NumberOfProcessIdsInList; ++i) {
        out.push_back(static_cast<DWORD>(list->ProcessIdList[i]));
    }
    return out;
}

namespace {
std::atomic<uint64_t> g_processSnapshots{0};
}

uint64_t SessionManager::process_snapshot_count() { return g_processSnapshots.load(); }

void SessionManager::refresh_instance_families() {
    const std::vector<DWORD> jobPids = query_job_pids();
    const std::set<DWORD> jobSet(jobPids.begin(), jobPids.end());

    // PID -> PID do pai (o Windows guarda o PPID mesmo depois que o pai saiu)
    // A foto de todos os processos do Windows só é tirada quando o job tem PID que ainda não foi visto: antes era a
    // cada segundo, a sessão inteira, mesmo sem nada novo
    bool temNovo = false;
    for (DWORD pid : jobPids) {
        if (seenJobPids_.count(pid)) continue;
        bool daFamilia = false;
        for (const auto& inst : instances_) {
            if (inst.familyPids.count(pid)) daFamilia = true;
        }
        if (!daFamilia) temNovo = true;
    }
    for (auto it = seenJobPids_.begin(); it != seenJobPids_.end();) {
        it = jobSet.count(*it) ? std::next(it) : seenJobPids_.erase(it);
    }
    std::map<DWORD, DWORD> parentOf;
    HANDLE snap = temNovo ? CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0) : INVALID_HANDLE_VALUE;
    if (temNovo) {
        g_processSnapshots.fetch_add(1);
        seenJobPids_.insert(jobPids.begin(), jobPids.end());
    }
    if (snap != INVALID_HANDLE_VALUE) {
        PROCESSENTRY32W pe{};
        pe.dwSize = sizeof(pe);
        if (Process32FirstW(snap, &pe)) {
            do {
                if (jobSet.count(pe.th32ProcessID)) parentOf[pe.th32ProcessID] = pe.th32ParentProcessID;
            } while (Process32NextW(snap, &pe));
        }
        CloseHandle(snap);
    }

    for (auto& inst : instances_) {
        if (!inst.alive) continue;
        // Junta à família todo processo do job cujo pai já é da família (repete até estabilizar: netos etc.)
        bool grew = true;
        for (int round = 0; grew && round < 16; ++round) {
            grew = false;
            for (const auto& [pid, ppid] : parentOf) {
                if (!inst.familyPids.count(pid) && inst.familyPids.count(ppid)) {
                    inst.familyPids.insert(pid);
                    grew = true;
                }
            }
        }
        std::vector<DWORD> live;
        for (DWORD pid : inst.familyPids) {
            if (pid != inst.pid && jobSet.count(pid)) live.push_back(pid);
        }
        if (inst.rootExited && !live.empty() && inst.liveChildPids.empty()) {
            Logger::instance().info("Session", inst.slot.nickname + ": launcher exited, following " +
                                               std::to_string(live.size()) + " child process(es) in the session job.");
        }
        inst.liveChildPids = std::move(live);
        for (DWORD child : inst.liveChildPids) {
            maybe_hook_child(inst, child);
        }
    }
}

void SessionManager::maybe_hook_child(ActiveInstance& inst, DWORD childPid) {
    if (!inst.hookAttemptedPids.insert(childPid).second) return;
    // Só injeta quando o próprio processo lançado recebeu o hook (mesma configuração) e a DLL existe
    if (!canInjectChildren_ || !inst.hookInjected || !inst.sharedCfg) return;

    const fs::path image = query_process_image(childPid);
    if (image.empty()) return;
    const std::wstring nameLower = to_lower_wide(image.filename().wstring());
    // Seguro: só o "jogo real" — exe x64 dentro da pasta do jogo deste jogador, que não seja auxiliar/anti-cheat
    const bool insideGame = path_is_under(image, inst.workspace.gameLinkDir) ||
                            path_is_under(image, inst.workspace.sourceGameDir);
    if (!insideGame || is_child_helper_exe(nameLower) || detect_pe_arch(image) != PeArch::X64) {
        Logger::instance().info("Session", "Not hooking child PID " + std::to_string(childPid) + " (" +
                                           wide_to_utf8(image.filename().wstring()) + ") of " + inst.slot.nickname + ".");
        return;
    }

    auto ctx = std::make_shared<ChildHookCtx>();
    ctx->pid = childPid;
    ctx->hSharedMem = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(HookConfig),
                                         make_shared_mem_name(childPid).c_str());
    if (!ctx->hSharedMem) return;
    ctx->cfg = reinterpret_cast<HookConfig*>(MapViewOfFile(ctx->hSharedMem, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(HookConfig)));
    if (!ctx->cfg) return;
    // Mesma configuração do jogador (pastas, controle, retângulo), só com o PID e o handshake zerados
    std::memcpy(static_cast<void*>(ctx->cfg), static_cast<const void*>(inst.sharedCfg), sizeof(HookConfig));
    ctx->cfg->targetPid = childPid;
    InterlockedExchange(&ctx->cfg->hookInitDone, 0);
    InterlockedExchange(&ctx->cfg->activeHooksMask, 0);
    InterlockedExchange64(&ctx->cfg->mainHwnd, 0);
    inst.childHooks.push_back(ctx);

    const fs::path dll = hookDllPath_;
    const std::string nick = inst.slot.nickname;
    std::lock_guard<std::mutex> lock(childThreadsMu_);
    childInjectThreads_.emplace_back([ctx, dll, nick]() {
        HANDLE hProc = OpenProcess(PROCESS_CREATE_THREAD | PROCESS_QUERY_INFORMATION | PROCESS_VM_OPERATION |
                                       PROCESS_VM_WRITE | PROCESS_VM_READ,
                                   FALSE, ctx->pid);
        if (!hProc) {
            Logger::instance().warn("Session", "Could not open child PID " + std::to_string(ctx->pid) + " of " + nick +
                                               " for hooking: " + format_win32_error(GetLastError()));
            return;
        }
        std::string err;
        // O injetor em 2 etapas também funciona com o processo já rodando (o hook entra um pouco depois do início)
        if (inject_hook_dll_suspended(hProc, ctx->pid, dll, ctx->cfg, &err)) {
            ctx->injected = true;
            Logger::instance().info("Session", "Hooked child game process PID " + std::to_string(ctx->pid) + " of " + nick + ".");
        } else {
            Logger::instance().warn("Session", "Child hook failed for PID " + std::to_string(ctx->pid) + " of " + nick + ": " + err);
        }
        CloseHandle(hProc);
    });
}

void SessionManager::rewrite_hid_block_lists(const std::vector<HidGamepadInfo>& pads) {
    for (auto& inst : instances_) {
        std::vector<HookConfig*> cfgs;
        if (inst.sharedCfg) cfgs.push_back(inst.sharedCfg);
        for (const auto& ch : inst.childHooks) {
            if (ch->cfg) cfgs.push_back(ch->cfg);
        }
        for (HookConfig* cfg : cfgs) {
            const bool gamepadSlot = is_gamepad_input_slot(inst.slot.xinputSlot);
            // Seqlock: ímpar = escrita em andamento; a DLL só relê quando o valor volta a ser par.
            InterlockedIncrement(&cfg->hidConfigSeq);
            safe_wcscpy(cfg->allowedHidPath, kMaxHidPathBuf, gamepadSlot ? inst.allowedHidLower : std::wstring());
            cfg->allowedVid = inst.allowedVid;
            cfg->allowedPid = inst.allowedPid;
            uint32_t blkIdx = 0;
            for (const auto& gp : pads) {
                if (blkIdx >= kMaxBlockedHids) break;
                const std::wstring gpLower = to_lower_wide(gp.devicePath);
                if (gamepadSlot && !inst.allowedHidLower.empty() && gpLower == inst.allowedHidLower) continue;
                safe_wcscpy(cfg->blockedHidPaths[blkIdx++], kMaxHidPathBuf, gpLower);
            }
            for (uint32_t k = blkIdx; k < kMaxBlockedHids; ++k) cfg->blockedHidPaths[k][0] = L'\0';
            MemoryBarrier();
            cfg->blockedHidCount = blkIdx;
            InterlockedIncrement(&cfg->hidConfigSeq);  // par = estável
        }
    }
}

void SessionManager::poll_hid_reconnects() {
    const uint64_t sig = DeviceManager::raw_device_list_signature();
    if (sig == 0 || sig == hidSignature_) return;
    hidSignature_ = sig;

    DeviceManager dm;
    apply_hid_device_list(dm.enumerate_hid_gamepads());
}

void SessionManager::apply_hid_device_list(const std::vector<HidGamepadInfo>& pads) {
    if (pads.empty() && !knownHidPads_.empty()) {
        // Lista vazia com controles conhecidos: quase sempre é a leitura que falhou no meio da troca. Não mexe em nada
        // e força uma nova leitura na próxima consulta.
        hidSignature_ = 0;
        return;
    }
    for (const auto& gp : pads) knownHidPads_[to_lower_wide(gp.devicePath)] = gp;
    std::set<std::wstring> present;
    for (const auto& gp : pads) present.insert(to_lower_wide(gp.devicePath));

    std::set<std::wstring> claimed;
    for (const auto& inst : instances_) {
        if (!inst.allowedHidLower.empty() && present.count(inst.allowedHidLower)) claimed.insert(inst.allowedHidLower);
    }

    bool changed = false;
    for (auto& inst : instances_) {
        if (!is_gamepad_input_slot(inst.slot.xinputSlot) || inst.allowedHidLower.empty()) continue;
        if (present.count(inst.allowedHidLower)) continue;
        if (inst.allowedVid == 0 && inst.allowedPid == 0) continue;
        // Reencontra o MESMO controle: mesmo VID/PID e mesmo número de série (se o controle tiver série)
        const HidGamepadInfo* match = nullptr;
        int candidates = 0;
        for (const auto& gp : pads) {
            const std::wstring low = to_lower_wide(gp.devicePath);
            if (claimed.count(low) || gp.vid != inst.allowedVid || gp.pid != inst.allowedPid) continue;
            if (!inst.allowedSerial.empty()) {
                if (gp.serial == inst.allowedSerial) {
                    match = &gp;
                    candidates = 1;
                    break;
                }
                continue;
            }
            ++candidates;
            match = &gp;
        }
        // Sem série e com mais de um controle igual livre não dá para saber qual é: não chuta
        if (match && candidates == 1) {
            inst.allowedHidLower = to_lower_wide(match->devicePath);
            claimed.insert(inst.allowedHidLower);
            changed = true;
            Logger::instance().info("Input", "Gamepad of " + inst.slot.nickname + " reconnected with a new device path; "
                                             "session shared memory updated.");
        } else {
            Logger::instance().warn("Input", "Gamepad of " + inst.slot.nickname + " is disconnected (or ambiguous); waiting for it.");
        }
    }
    // Mesmo sem reconexão, controles novos precisam entrar na lista de bloqueio dos outros jogadores. Os que sumiram
    // continuam bloqueados (bloquear um caminho ausente não custa nada e evita liberar um controle por engano).
    (void)changed;
    // Presentes primeiro: se a lista de bloqueio encher, quem fica de fora são os caminhos antigos que sumiram
    std::vector<HidGamepadInfo> all(pads.begin(), pads.end());
    for (const auto& [low, gp] : knownHidPads_) {
        if (!present.count(low)) all.push_back(gp);
    }
    rewrite_hid_block_lists(all);
}

std::vector<InstanceTelemetry> SessionManager::get_telemetry() const {
    std::vector<InstanceTelemetry> out;
    out.reserve(instances_.size());
    for (const auto& inst : instances_) {
        InstanceTelemetry t;
        t.playerIndex  = inst.slot.playerIndex;
        t.nickname     = inst.slot.nickname;
        t.pid          = inst.pid;
        t.alive        = inst.alive;
        t.hookInjected = inst.hookInjected;
        t.windowFound  = (inst.hwnd != nullptr && IsWindow(inst.hwnd));
        // Se o launcher já saiu, a telemetria que importa é a do processo filho (o jogo real) que recebeu o hook
        HookConfig* cfg = inst.sharedCfg;
        if (inst.rootExited) {
            for (const auto& ch : inst.childHooks) {
                if (ch->injected.load() && ch->cfg) {
                    cfg = ch->cfg;
                    t.hookInjected = true;
                    break;
                }
            }
        }
        if (cfg) {
            t.activeHooks       = static_cast<uint32_t>(InterlockedCompareExchange(&cfg->activeHooksMask, 0, 0));
            t.xinputCalls       = InterlockedCompareExchange(&cfg->xinputCallsCount, 0, 0);
            t.rawInputDrops     = InterlockedCompareExchange(&cfg->rawInputDroppedCount, 0, 0);
            t.winrtBlocks       = InterlockedCompareExchange(&cfg->winrtBlockedCount, 0, 0);
            t.dinputFilters     = InterlockedCompareExchange(&cfg->dinputFilteredCount, 0, 0);
            t.focusSpoofs       = InterlockedCompareExchange(&cfg->focusSpoofCount, 0, 0);
            t.wndProcBlocks     = InterlockedCompareExchange(&cfg->wndProcFocusBlocks, 0, 0);
            t.pathRedirects     = InterlockedCompareExchange(&cfg->pathRedirectCount, 0, 0);
            t.audioRoutes       = InterlockedCompareExchange(&cfg->audioRouteCount, 0, 0);
            t.steamRegRedirects    = InterlockedCompareExchange(&cfg->steamRegRedirects, 0, 0);
            t.displaySpoofs        = InterlockedCompareExchange(&cfg->displaySpoofCount, 0, 0);
            t.photonDnsRedirects   = InterlockedCompareExchange(&cfg->photonDnsRedirects, 0, 0);
            t.mutexIsolations      = InterlockedCompareExchange(&cfg->mutexIsolations, 0, 0);
            t.gameRegRedirects     = InterlockedCompareExchange(&cfg->gameRegRedirects, 0, 0);
            t.dxgiFullscreenBlocks = InterlockedCompareExchange(&cfg->dxgiFullscreenBlocks, 0, 0);
            t.lanReuseAddrFixes    = InterlockedCompareExchange(&cfg->lanReuseAddrFixes, 0, 0);
            t.lanBroadcastRelays   = InterlockedCompareExchange(&cfg->lanBroadcastRelays, 0, 0);
            t.virtualIpBinds       = InterlockedCompareExchange(&cfg->virtualIpBinds, 0, 0);
            t.identitySpoofs       = InterlockedCompareExchange(&cfg->identitySpoofs, 0, 0);
        }
        out.push_back(std::move(t));
    }
    return out;
}

}  // namespace sf
