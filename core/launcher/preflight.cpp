#include "core/launcher/preflight.hpp"

#include "core/steam_emu/steam_emu_manager.hpp"
#include "core/workspace/workspace_builder.hpp"
#include "shared/utf8_util.hpp"

#include <netfw.h>
#include <oleauto.h>
#include <shellapi.h>
#include <tlhelp32.h>
#include <windows.h>

#include <algorithm>
#include <mutex>
#include <unordered_map>

namespace sf {

namespace fs = std::filesystem;

namespace {

const CLSID kClsidNetFwPolicy2 = {
    0xE2B3C97F, 0x6AE1, 0x41AC, {0x81, 0x7A, 0xF6, 0xF9, 0x21, 0x66, 0xD7, 0xDD}};
const IID kIidINetFwPolicy2 = {
    0x98325047, 0xC671, 0x4174, {0x8D, 0x81, 0xDE, 0xFC, 0xD3, 0xF0, 0x31, 0x86}};
const IID kIidINetFwRule = {
    0xAF230D27, 0xBABA, 0x4E42, {0xAC, 0xED, 0xF5, 0x24, 0xF2, 0x2C, 0xFC, 0xE2}};

}  // namespace

bool PreflightChecker::is_process_running_by_name(const std::wstring& exeName) {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return false;

    const std::wstring targetLower = to_lower_wide(exeName);
    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    bool found = false;
    if (Process32FirstW(snap, &pe)) {
        do {
            if (to_lower_wide(pe.szExeFile) == targetLower) {
                found = true;
                break;
            }
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return found;
}

PreflightItem PreflightChecker::check_firewall_for_exe(const fs::path& exePath) {
    struct CachedFw {
        PreflightItem item;
        uint64_t      tickMs = 0;
    };
    static std::mutex s_fwMu;
    static std::unordered_map<std::wstring, CachedFw> s_fwCache;

    const std::wstring cacheKey = to_lower_wide(exePath.filename().wstring());
    const uint64_t nowMs = GetTickCount64();
    {
        std::lock_guard<std::mutex> lock(s_fwMu);
        if (auto it = s_fwCache.find(cacheKey); it != s_fwCache.end() && (nowMs - it->second.tickMs) < 120000ULL) {
            return it->second.item;
        }
    }

    PreflightItem item{CheckSeverity::Ok, "Windows Firewall (Read-Only)", "Checked"};

    const HRESULT coHr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    const bool didInit = SUCCEEDED(coHr);

    INetFwPolicy2* policy = nullptr;
    HRESULT hr = CoCreateInstance(
        kClsidNetFwPolicy2, nullptr, CLSCTX_INPROC_SERVER,
        kIidINetFwPolicy2, reinterpret_cast<void**>(&policy));
    if (FAILED(hr) || !policy) {
        item.severity = CheckSeverity::Warning;
        item.detail   = "Could not query Windows Firewall policy (COM unavailable).";
        if (didInit) CoUninitialize();
        return item;
    }

    long currentProfiles = 0;
    policy->get_CurrentProfileTypes(&currentProfiles);

    VARIANT_BOOL fwPrivate = VARIANT_FALSE;
    VARIANT_BOOL fwPublic  = VARIANT_FALSE;
    policy->get_FirewallEnabled(NET_FW_PROFILE2_PRIVATE, &fwPrivate);
    policy->get_FirewallEnabled(NET_FW_PROFILE2_PUBLIC, &fwPublic);

    const std::wstring exeFilenameLower = to_lower_wide(exePath.filename().wstring());
    bool foundAllowRule = false;
    bool foundBlockRule = false;

    INetFwRules* rules = nullptr;
    if (SUCCEEDED(policy->get_Rules(&rules)) && rules) {
        IUnknown* unk = nullptr;
        if (SUCCEEDED(rules->get__NewEnum(&unk)) && unk) {
            IEnumVARIANT* ev = nullptr;
            if (SUCCEEDED(unk->QueryInterface(IID_IEnumVARIANT, reinterpret_cast<void**>(&ev))) && ev) {
                VARIANT var{};
                VariantInit(&var);
                ULONG fetched = 0;
                while (ev->Next(1, &var, &fetched) == S_OK && fetched == 1) {
                    if (var.vt == VT_DISPATCH && var.pdispVal) {
                        INetFwRule* rule = nullptr;
                        if (SUCCEEDED(var.pdispVal->QueryInterface(kIidINetFwRule, reinterpret_cast<void**>(&rule))) && rule) {
                            VARIANT_BOOL enabled = VARIANT_FALSE;
                            rule->get_Enabled(&enabled);
                            if (enabled == VARIANT_TRUE) {
                                BSTR appName = nullptr;
                                if (SUCCEEDED(rule->get_ApplicationName(&appName)) && appName) {
                                    const std::wstring appLower = to_lower_wide(appName);
                                    if (!exeFilenameLower.empty() && appLower.find(exeFilenameLower) != std::wstring::npos) {
                                        NET_FW_ACTION action = NET_FW_ACTION_ALLOW;
                                        NET_FW_RULE_DIRECTION dir = NET_FW_RULE_DIR_IN;
                                        rule->get_Action(&action);
                                        rule->get_Direction(&dir);
                                        if (dir == NET_FW_RULE_DIR_IN) {
                                            if (action == NET_FW_ACTION_BLOCK) foundBlockRule = true;
                                            else foundAllowRule = true;
                                        }
                                    }
                                    SysFreeString(appName);
                                }
                            }
                            rule->Release();
                        }
                    }
                    VariantClear(&var);
                }
                ev->Release();
            }
            unk->Release();
        }
        rules->Release();
    }

    policy->Release();
    if (didInit) CoUninitialize();

    if (foundBlockRule) {
        item.severity = CheckSeverity::Warning;
        item.detail   = "An inbound Windows Firewall BLOCK rule matches " +
                        wide_to_utf8(exePath.filename().wstring()) +
                        " — local LAN discovery between instances may be blocked.";
    } else if (foundAllowRule) {
        item.severity = CheckSeverity::Ok;
        item.detail   = "Inbound Windows Firewall allow rule found for " +
                        wide_to_utf8(exePath.filename().wstring()) + ".";
    } else if (fwPrivate == VARIANT_TRUE || fwPublic == VARIANT_TRUE) {
        item.severity = CheckSeverity::Warning;
        item.detail   = "Windows Firewall is active and no explicit inbound rule was found for " +
                        wide_to_utf8(exePath.filename().wstring()) +
                        ". Accept the Windows Firewall prompt if it appears on first LAN host.";
    } else {
        item.severity = CheckSeverity::Ok;
        item.detail   = "Windows Firewall is disabled on active profile (local LAN open).";
    }
    {
        std::lock_guard<std::mutex> lock(s_fwMu);
        s_fwCache[cacheKey] = CachedFw{item, GetTickCount64()};
    }
    return item;
}

DirectNetFirewallState PreflightChecker::check_direct_net_firewall(const fs::path& exePath) {
    DirectNetFirewallState st;
    const HRESULT coHr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    const bool didInit = SUCCEEDED(coHr);
    INetFwPolicy2* policy = nullptr;
    if (FAILED(CoCreateInstance(kClsidNetFwPolicy2, nullptr, CLSCTX_INPROC_SERVER, kIidINetFwPolicy2,
                                reinterpret_cast<void**>(&policy))) ||
        !policy) {
        if (didInit) CoUninitialize();
        return st;
    }
    st.queried = true;

    long current = 0;
    policy->get_CurrentProfileTypes(&current);
    if (current == 0) current = NET_FW_PROFILE2_PUBLIC;  // sem rede identificada o Windows trata como Pública
    const NET_FW_PROFILE_TYPE2 kinds[] = {NET_FW_PROFILE2_DOMAIN, NET_FW_PROFILE2_PRIVATE, NET_FW_PROFILE2_PUBLIC};
    const char* names[] = {"Domínio", "Privada", "Pública"};
    for (int i = 0; i < 3; ++i) {
        if ((current & kinds[i]) == 0) continue;
        if (!st.profileName.empty()) st.profileName += " + ";
        st.profileName += names[i];
        VARIANT_BOOL on = VARIANT_FALSE;
        policy->get_FirewallEnabled(kinds[i], &on);
        if (on == VARIANT_TRUE) {
            st.enabledOnCurrent = true;
            VARIANT_BOOL blockAll = VARIANT_FALSE;
            policy->get_BlockAllInboundTraffic(kinds[i], &blockAll);
            if (blockAll == VARIANT_TRUE) st.blockAllInbound = true;
        }
    }

    const std::wstring exeLower = to_lower_wide(exePath.filename().wstring());
    INetFwRules* rules = nullptr;
    if (SUCCEEDED(policy->get_Rules(&rules)) && rules) {
        IUnknown* unk = nullptr;
        if (SUCCEEDED(rules->get__NewEnum(&unk)) && unk) {
            IEnumVARIANT* ev = nullptr;
            if (SUCCEEDED(unk->QueryInterface(IID_IEnumVARIANT, reinterpret_cast<void**>(&ev))) && ev) {
                VARIANT var{};
                VariantInit(&var);
                ULONG fetched = 0;
                while (ev->Next(1, &var, &fetched) == S_OK && fetched == 1) {
                    INetFwRule* rule = nullptr;
                    if (var.vt == VT_DISPATCH && var.pdispVal &&
                        SUCCEEDED(var.pdispVal->QueryInterface(kIidINetFwRule, reinterpret_cast<void**>(&rule))) && rule) {
                        VARIANT_BOOL enabled = VARIANT_FALSE;
                        NET_FW_RULE_DIRECTION dir = NET_FW_RULE_DIR_OUT;
                        long protocol = 0;
                        long profiles = 0;
                        rule->get_Enabled(&enabled);
                        rule->get_Direction(&dir);
                        rule->get_Protocol(&protocol);
                        rule->get_Profiles(&profiles);
                        const bool udpOrAny = (protocol == NET_FW_IP_PROTOCOL_UDP || protocol == 256 /* NET_FW_IP_PROTOCOL_ANY (falta no MinGW) */);
                        if (enabled == VARIANT_TRUE && dir == NET_FW_RULE_DIR_IN && udpOrAny && (profiles & current) != 0) {
                            BSTR appName = nullptr;
                            if (SUCCEEDED(rule->get_ApplicationName(&appName)) && appName) {
                                const std::wstring appLower = to_lower_wide(appName);
                                if (!exeLower.empty() && appLower.size() >= exeLower.size() &&
                                    appLower.compare(appLower.size() - exeLower.size(), exeLower.size(), exeLower) == 0) {
                                    NET_FW_ACTION action = NET_FW_ACTION_ALLOW;
                                    rule->get_Action(&action);
                                    if (action == NET_FW_ACTION_BLOCK) st.udpBlocked = true;
                                    else st.udpAllowed = true;
                                }
                                SysFreeString(appName);
                            }
                        }
                        rule->Release();
                    }
                    VariantClear(&var);
                }
                ev->Release();
            }
            unk->Release();
        }
        rules->Release();
    }
    policy->Release();
    if (didInit) CoUninitialize();
    return st;
}

std::wstring PreflightChecker::direct_net_firewall_fix_params(const fs::path& exePath) {
    const std::wstring exe = exePath.wstring();
    // /s /c "...": o cmd tira só as aspas das pontas e mantém as do caminho do programa
    return L"/s /c \"netsh advfirewall firewall delete rule name=all dir=in program=\"" + exe +
           L"\" & netsh advfirewall firewall add rule name=\"SplitForge DirectNet\" dir=in action=allow program=\"" +
           exe + L"\" profile=any enable=yes\"";
}

bool PreflightChecker::request_direct_net_firewall_fix(const fs::path& exePath, std::string* err) {
    wchar_t cmdExe[MAX_PATH]{};
    GetSystemDirectoryW(cmdExe, MAX_PATH);
    std::wstring cmd = std::wstring(cmdExe) + L"\\cmd.exe";
    const std::wstring params = direct_net_firewall_fix_params(exePath);
    SHELLEXECUTEINFOW sei{};
    sei.cbSize       = sizeof(sei);
    sei.fMask        = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC;
    sei.lpVerb       = L"runas";
    sei.lpFile       = cmd.c_str();
    sei.lpParameters = params.c_str();
    sei.nShow        = SW_HIDE;
    if (!ShellExecuteExW(&sei)) {
        const DWORD e = GetLastError();
        if (err) *err = (e == ERROR_CANCELLED) ? "Permissão de administrador recusada." : "Não deu para abrir o pedido de permissão (erro " + std::to_string(e) + ").";
        return false;
    }
    DWORD code = 1;
    if (sei.hProcess) {
        WaitForSingleObject(sei.hProcess, 30000);
        GetExitCodeProcess(sei.hProcess, &code);
        CloseHandle(sei.hProcess);
    }
    if (code != 0) {
        if (err) *err = "O Windows não aceitou a regra do firewall (código " + std::to_string(code) + ").";
        return false;
    }
    return true;
}

std::filesystem::path hook_dll_for_target(const std::filesystem::path& hook64Path, PeArch arch) {
    std::error_code ec;
    if (arch == PeArch::X64 && fs::exists(hook64Path, ec)) return hook64Path;
    if (arch == PeArch::X86) {
        const fs::path h32 = hook64Path.parent_path() / L"splitforge_hook32.dll";
        if (fs::exists(h32, ec)) return h32;
    }
    return {};
}

PreflightReport PreflightChecker::run_checks(const GameEntry& game,
                                             const GameProfile& profile,
                                             const AppSettings& settings,
                                             const fs::path& hookDllPath,
                                             int playerCount,
                                             bool includeSlowFirewallCheck) {
    PreflightReport rep;
    std::error_code ec;

    // 1. Existência e arquitetura do executável alvo
    if (game.executablePath.empty() || !fs::exists(game.executablePath, ec)) {
        rep.items.push_back({CheckSeverity::Blocker, "Game Executable", "Executable not found on disk."});
    } else {
        const PeArch arch = detect_pe_arch(game.executablePath);
        if (arch == PeArch::X64) {
            rep.items.push_back({CheckSeverity::Ok, "Executable (x64)", wide_to_utf8(game.executablePath.filename().wstring())});
        } else if (arch == PeArch::X86 && !hook_dll_for_target(hookDllPath, arch).empty()) {
            rep.items.push_back({CheckSeverity::Ok, "Executable (x86)",
                                 wide_to_utf8(game.executablePath.filename().wstring()) + " com splitforge_hook32.dll"});
        } else if (arch == PeArch::X86) {
            // Sem a DLL de 32 bits não há redirecionamento de AppData/Documents nem isolamento de controle:
            // com 2+ jogadores todos gravariam no MESMO save, então a sessão é bloqueada (a menos que o perfil permita)
            if (playerCount > 1 && !profile.allowWithoutHook) {
                rep.items.push_back({CheckSeverity::Blocker, "Jogo de 32 bits (x86) sem isolamento",
                    "Este jogo e de 32 bits e falta o arquivo splitforge_hook32.dll ao lado do SplitForge.exe. Sem ele os saves em "
                    "AppData/Documents e os controles NAO ficam separados: todos os jogadores gravariam no mesmo save. "
                    "Para iniciar mesmo assim, ative \"allow_without_hook\" no perfil do jogo."});
            } else {
                rep.items.push_back({CheckSeverity::Warning, "Jogo de 32 bits (x86)",
                    "Falta a splitforge_hook32.dll, entao o hook sera ignorado: so a posicao das janelas e as pastas do jogo por jogador "
                    "funcionam. Saves em AppData/Documents NAO ficam isolados entre jogadores."});
            }
        } else {
            rep.items.push_back({CheckSeverity::Warning, "Executable Arch", "Unable to detect PE architecture."});
        }
    }

    // 1b. Jogo DirectDraw: só desenha em tela cheia exclusiva, então as cópias brigam pelo monitor. Um hook não
    // resolve sem quebrar a imagem; um conversor de DirectDraw para janela (ddraw.dll na pasta do jogo) resolve.
    if (!game.executablePath.empty()) {
        const auto imps = pe_imported_dlls(game.executablePath);
        const bool usesDDraw = std::find(imps.begin(), imps.end(), "ddraw.dll") != imps.end();
        if (usesDDraw && !fs::exists(game.executablePath.parent_path() / L"ddraw.dll", ec)) {
            rep.items.push_back({CheckSeverity::Warning, "Jogo DirectDraw (tela cheia antiga)",
                "Este jogo desenha pelo DirectDraw, que so funciona em tela cheia exclusiva: as telas dos jogadores vao "
                "disputar o monitor. Coloque um conversor de DirectDraw para janela (por exemplo o cnc-ddraw, gratuito) "
                "na pasta do jogo, ao lado do .exe, e inicie de novo."});
        }
    }

    // 2. Disponibilidade da DLL de hook
    if (!fs::exists(hookDllPath, ec)) {
        rep.items.push_back({CheckSeverity::Blocker, "Hook DLL", "Missing splitforge_hook64.dll next to SplitForge.exe."});
    } else {
        rep.items.push_back({CheckSeverity::Ok, "Hook DLL", "splitforge_hook64.dll ready."});
    }

    // 2b. Pasta de instâncias: sistema de arquivos (junção/hardlink só em NTFS/ReFS) e espaço livre para as cópias
    const bool usesWorkspace = !(profile.workspace.launchInPlace && !profile.steamEmu.enabled);
    if (!usesWorkspace) {
        if (playerCount > 1) {
            rep.items.push_back({CheckSeverity::Warning, "Modo in-place: saves na pasta do jogo",
                "Executando direto da pasta real do jogo: saves em AppData/Documents ficam isolados pelo hook, mas arquivos "
                "que o jogo grava DENTRO da propria pasta de instalacao sao compartilhados entre os jogadores."});
        }
    } else if (!game.installDir.empty() && !game.executablePath.empty() && fs::is_directory(game.installDir, ec)) {
        const fs::path p1Root = WorkspaceBuilder::resolve_instance_root(game.installDir, settings.customInstanceRoot,
                                                                        profile.id.empty() ? game.id : profile.id, 0);
        WorkspacePlan plan;
        std::string planErr;
        if (WorkspaceBuilder::estimate_workspace(game.installDir, game.executablePath, profile, p1Root, plan, &planErr)) {
            const uint64_t players  = static_cast<uint64_t>(std::max(1, playerCount));
            const uint64_t needed   = plan.bytesToCopy * players;
            const uint64_t margin   = 512ULL * 1024ULL * 1024ULL;
            const auto mb = [](uint64_t b) { return std::to_string((b + 1048575ULL) / 1048576ULL) + " MB"; };
            if (!plan.linksSupported) {
                rep.items.push_back({CheckSeverity::Blocker, "Pasta de instancias sem suporte a juncao",
                    "A pasta de instancias esta num disco " + wide_to_utf8(plan.fileSystemName) +
                        ", que nao aceita juncoes nem hardlinks: o jogo inteiro teria de ser copiado para cada jogador. "
                        "Escolha uma pasta de instancias num disco NTFS (de preferencia o mesmo disco do jogo)."});
            } else if (plan.freeBytes > 0 && needed + margin > plan.freeBytes) {
                rep.items.push_back({CheckSeverity::Blocker, "Espaco em disco insuficiente",
                    "Seriam copiados " + mb(needed) + " (" + std::to_string(players) + " jogadores) e o disco da pasta de "
                        "instancias tem " + mb(plan.freeBytes) + " livres. Libere espaco ou use o mesmo disco do jogo."});
            } else if (!plan.sameVolume) {
                rep.items.push_back({CheckSeverity::Warning, "Pasta de instancias em outro disco",
                    "Sem hardlinks entre discos: cerca de " + mb(plan.bytesToCopy) + " serao copiados por jogador. "
                        "Use uma pasta de instancias no mesmo disco do jogo para montar quase sem copiar nada."});
            } else {
                rep.items.push_back({CheckSeverity::Ok, "Pasta de instancias",
                    wide_to_utf8(plan.fileSystemName) + ", mesmo disco do jogo (" + mb(plan.bytesToCopy) +
                        " de saves/configs copiados por jogador)."});
            }
        } else {
            rep.items.push_back({CheckSeverity::Warning, "Pasta de instancias", "Nao foi possivel verificar o disco: " + planErr});
        }
    }

    // 3. Verifica se a Steam está aberta (só quando o perfil exige a Steam fechada)
    if (profile.steamEmu.enabled && profile.steamEmu.requireSteamClosed) {
        if (is_process_running_by_name(L"steam.exe")) {
            rep.items.push_back({CheckSeverity::Warning, "Steam Running",
                "steam.exe is running. Close Steam before launching to prevent LAN/Goldberg conflicts."});
        } else {
            rep.items.push_back({CheckSeverity::Ok, "Steam Closed", "steam.exe is not running (ready for LAN emulator)."});
        }
    }

    // 3b. Verificação do DRM Valve SteamStub (.bind) (explica e evita o erro da Steam: Application load error 3:0000065432)
    if (game.hasSteamStubDrm && !game.hasOnlineFix) {
        if (profile.steamEmu.enabled) {
            rep.items.push_back({CheckSeverity::Warning, "SteamStub DRM (.bind) Detectado",
                "Este executavel usa Valve SteamStub (.bind). O Emulador Steam LAN (ColdClient) causa 'Application load error 3:0000065432' (codigo 51). "
                "Desative o Emulador Steam LAN e ative 'Executar na pasta original (in-place)' na aba Avancado com a Steam real aberta."});
        } else if (!profile.workspace.launchInPlace) {
            rep.items.push_back({CheckSeverity::Warning, "SteamStub DRM (.bind) — Caminho da Pasta",
                "Ative 'Executar na pasta original (in-place)' na aba Avancado para que a Steam valide o caminho real do executavel sem erro 3:0000065432."});
        } else if (!is_process_running_by_name(L"steam.exe")) {
            rep.items.push_back({CheckSeverity::Warning, "SteamStub DRM (.bind) — Abra a Steam",
                "Modo nativo in-place ativo, mas steam.exe nao esta rodando. Abra a Steam logada na sua conta para evitar erro 3:0000065432."});
        } else {
            rep.items.push_back({CheckSeverity::Ok, "Modo Nativo SteamStub (In-Place)",
                "Executando na pasta real da Steam sem ColdClient (evita erro 3:0000065432) mantendo saves, controles, foco e janelas isolados."});
        }
    }

    // 4. Validação do emulador LAN da Steam (ColdClient gbe_fork vs. replace_api clássico)
    if (profile.steamEmu.enabled) {
        const bool useColdClient = (to_lower_ascii(profile.steamEmu.mode) != "replace_api");
        if (useColdClient) {
            const auto val = SteamEmuManager::validate_coldclient_files(settings.coldClientDir, settings.goldbergDir);
            if (val.ok && !val.exportMismatchWarn) {
                rep.items.push_back({CheckSeverity::Ok, "Runtime Steam LAN (Embutido)", val.message});
            } else if (val.ok && val.exportMismatchWarn) {
                rep.items.push_back({CheckSeverity::Warning, "Runtime Steam LAN (Embutido)", val.message});
            } else {
                rep.items.push_back({CheckSeverity::Blocker, "Runtime Steam LAN (Embutido)", val.message});
            }
        } else {
            const fs::path origApi = game.installDir / utf8_to_wide(profile.steamEmu.steamApiRelPath);
            const auto val = SteamEmuManager::validate_emulator_files(settings.goldbergDir, origApi);
            if (val.ok && !val.exportMismatchWarn) {
                rep.items.push_back({CheckSeverity::Ok, "Steam LAN (replace_api)", val.message});
            } else if (val.ok && val.exportMismatchWarn) {
                rep.items.push_back({CheckSeverity::Warning, "Steam LAN (SDK 1.58+)", val.message});
            } else {
                rep.items.push_back({CheckSeverity::Blocker, "Steam LAN (replace_api)", val.message});
            }
        }
    }

    // 5. Servidor Photon embutido + orientação sobre Cloud SDK / OnlineFix + status dos Amigos Remotos
    if (profile.steamEmu.enableLocalPhotonServer) {
        const bool isGuest = (settings.steamAccountOffset > 0 && !settings.remotePeerIps.empty());
        if (isGuest) {
            rep.items.push_back({CheckSeverity::Ok, "Servidor Photon (Modo Convidado)",
                "DNS Photon redirecionado por processo para o Host " + settings.remotePeerIps.front() +
                    ":5058 (sem Steam, sem erro 32755)."});
        } else {
            rep.items.push_back({CheckSeverity::Ok, "Servidor Photon Local Embutido",
                "NameServer/Master/Game embutido (UDP 5058/5055/5056 + TCP 4533/4530/4531) — funciona sem Steam, corrige erro 32755 e aceita amigos remotos via VPN."});
        }
    } else if (game.hasPhotonSdk) {
        rep.items.push_back({CheckSeverity::Warning, "SDK Photon Detectado",
            "Este jogo usa Photon Cloud. Ative 'Servidor Photon Local Embutido' nas Opcoes para jogar sem Steam e sem erro 32755."});
    } else if (game.hasEosSdk) {
        rep.items.push_back({CheckSeverity::Warning, "Epic Online Services (EOS) / Login Online",
            "Este jogo usa EOSSDK/RedpointEOS. Recursos online exigem ticket/login valido na conta Steam/Epic (o SplitForge nao burla autenticacao online). "
            "Para jogos Unreal com modo LAN nativo, teste '-OnlineSubsystem=Null' na aba Avancado."});
    } else if (game.hasOnlineFix || game.hasCloudNetSdk) {
        if (profile.steamEmu.enabled && !profile.steamEmu.allowExternalInternet) {
            rep.items.push_back({CheckSeverity::Warning, "Rede Externa Bloqueada",
                "Este jogo usa EOS/OnlineFix. Ative 'Permitir internet externa' no perfil para evitar travar em 'Conectando...'."});
        }
    }

    if (profile.steamEmu.enabled && (!settings.remotePeerIps.empty() || settings.steamAccountOffset > 0)) {
        rep.items.push_back({CheckSeverity::Ok, "Rede Remota (Multi-PC)",
            std::to_string(settings.remotePeerIps.size()) + " amigo(s) remoto(s) na lista • Offset de conta +" +
                std::to_string(settings.steamAccountOffset) + " (UDP " +
                std::to_string(profile.steamEmu.listenPortBase) + ")."});
    }

    // 6. Verificação opcional do Firewall, somente leitura (pulada durante a seleção rápida na UI para manter a UI instantânea)
    if (includeSlowFirewallCheck && profile.checkFirewall && !game.executablePath.empty()) {
        rep.items.push_back(check_firewall_for_exe(game.executablePath));
    }

    // 6. Conferência do número de jogadores (até 6 jogadores por monitor, até kMaxTotalPlayers em configurações com vários monitores)
    if (playerCount < 1 || playerCount > kMaxTotalPlayers) {
        rep.items.push_back({CheckSeverity::Blocker, "Player Count",
                             "Selecione entre 1 e " + std::to_string(kMaxTotalPlayers) + " jogadores (ate 6 por monitor)."});
    }

    return rep;
}

}  // namespace sf
