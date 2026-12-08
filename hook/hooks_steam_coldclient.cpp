#include "hook/hook_state.hpp"
#include "hook/hook_logic.hpp"

#include "shared/utf8_util.hpp"

#include <MinHook.h>
#include <windows.h>

#include <atomic>
#include <cstring>
#include <string>
#include <string_view>

namespace sf::hook {

namespace {

// Valores HKEY sentinela retornados SÓ dentro deste processo de jogo para HKCU\Software\Valve\Steam*
// Nunca mexe no Registro real do Windows!
const HKEY kVirtualSteamRootKey   = reinterpret_cast<HKEY>(static_cast<uintptr_t>(0x5346535400000001ULL));
const HKEY kVirtualActiveProcKey  = reinterpret_cast<HKEY>(static_cast<uintptr_t>(0x5346535400000002ULL));

bool is_virtual_key(HKEY h) {
    return h == kVirtualSteamRootKey || h == kVirtualActiveProcKey;
}

std::wstring normalize_reg_path(std::wstring_view raw) {
    std::wstring s = sf::to_lower_wide(raw);
    for (wchar_t& c : s) {
        if (c == L'/') c = L'\\';
    }
    while (!s.empty() && s.front() == L'\\') s.erase(s.begin());
    while (!s.empty() && s.back() == L'\\') s.pop_back();
    return s;
}

HKEY match_virtual_steam_subkey(HKEY hParent, std::wstring_view subkey) {
    const std::wstring norm = normalize_reg_path(subkey);
    if (hParent == HKEY_CURRENT_USER) {
        if (norm == L"software\\valve\\steam\\activeprocess") return kVirtualActiveProcKey;
        if (norm == L"software\\valve\\steam")                return kVirtualSteamRootKey;
    } else if (hParent == kVirtualSteamRootKey) {
        if (norm == L"activeprocess") return kVirtualActiveProcKey;
        if (norm.empty())             return kVirtualSteamRootKey;
    }
    return nullptr;
}

LSTATUS write_reg_dword(LPDWORD lpType, LPBYTE lpData, LPDWORD lpcbData, DWORD val) {
    if (lpType) *lpType = REG_DWORD;
    if (!lpData) {
        if (lpcbData) *lpcbData = sizeof(DWORD);
        return ERROR_SUCCESS;
    }
    if (!lpcbData || *lpcbData < sizeof(DWORD)) {
        if (lpcbData) *lpcbData = sizeof(DWORD);
        return ERROR_MORE_DATA;
    }
    std::memcpy(lpData, &val, sizeof(DWORD));
    *lpcbData = sizeof(DWORD);
    return ERROR_SUCCESS;
}

LSTATUS write_reg_sz_w(LPDWORD lpType, LPBYTE lpData, LPDWORD lpcbData, const wchar_t* str) {
    const wchar_t* s = str ? str : L"";
    const DWORD bytes = static_cast<DWORD>((wcslen(s) + 1) * sizeof(wchar_t));
    if (lpType) *lpType = REG_SZ;
    if (!lpData) {
        if (lpcbData) *lpcbData = bytes;
        return ERROR_SUCCESS;
    }
    if (!lpcbData || *lpcbData < bytes) {
        if (lpcbData) *lpcbData = bytes;
        return ERROR_MORE_DATA;
    }
    std::memcpy(lpData, s, bytes);
    *lpcbData = bytes;
    return ERROR_SUCCESS;
}

LSTATUS write_reg_sz_a(LPDWORD lpType, LPBYTE lpData, LPDWORD lpcbData, const wchar_t* wstr) {
    // APIs *A devolvem texto na página de código ANSI: em UTF-8, um caminho com acento (C:\Users\João)
    // era lido errado pelo LoadLibraryA do steam_api e o emulador não subia.
    const std::string s = logic::wide_to_acp(wstr ? wstr : L"");
    const DWORD bytes = static_cast<DWORD>(s.size() + 1);
    if (lpType) *lpType = REG_SZ;
    if (!lpData) {
        if (lpcbData) *lpcbData = bytes;
        return ERROR_SUCCESS;
    }
    if (!lpcbData || *lpcbData < bytes) {
        if (lpcbData) *lpcbData = bytes;
        return ERROR_MORE_DATA;
    }
    std::memcpy(lpData, s.c_str(), bytes);
    *lpcbData = bytes;
    return ERROR_SUCCESS;
}

LSTATUS serve_virtual_steam_value(HKEY hKey, const std::wstring& valLower, bool wide,
                                  LPDWORD lpType, LPBYTE lpData, LPDWORD lpcbData) {
    const auto& cfg = state().cfg;
    if (state().sharedCfg) {
        InterlockedIncrement(&state().sharedCfg->steamRegRedirects);
    }

    auto emit_sz = [&](const wchar_t* s) -> LSTATUS {
        return wide ? write_reg_sz_w(lpType, lpData, lpcbData, s)
                    : write_reg_sz_a(lpType, lpData, lpcbData, s);
    };

    if (hKey == kVirtualActiveProcKey) {
        if (valLower == L"pid") {
            return write_reg_dword(lpType, lpData, lpcbData, GetCurrentProcessId());
        }
        if (valLower == L"activeuser") {
            const DWORD activeUser = 0x03100004u + static_cast<DWORD>(cfg.playerIndex);
            return write_reg_dword(lpType, lpData, lpcbData, activeUser);
        }
        if (valLower == L"universe") {
            return emit_sz(L"Public");
        }
        if (valLower == L"steamclientdll64") {
            return emit_sz(cfg.steamClientDll64);
        }
        if (valLower == L"steamclientdll") {
            const wchar_t* dll32 = cfg.steamClientDll32[0] ? cfg.steamClientDll32 : cfg.steamClientDll64;
            return emit_sz(dll32);
        }
    } else if (hKey == kVirtualSteamRootKey) {
        if (valLower == L"steampath") {
            return emit_sz(cfg.steamPathDir);
        }
        if (valLower == L"steamexe") {
            return emit_sz(cfg.steamExePath);
        }
        if (valLower == L"runningappid") {
            return write_reg_dword(lpType, lpData, lpcbData, cfg.steamAppId);
        }
        if (valLower == L"steampid") {
            return write_reg_dword(lpType, lpData, lpcbData, GetCurrentProcessId());
        }
    }
    return ERROR_FILE_NOT_FOUND;
}

using RegOpenKeyExWFn    = LSTATUS(WINAPI*)(HKEY, LPCWSTR, DWORD, REGSAM, PHKEY);
using RegOpenKeyExAFn    = LSTATUS(WINAPI*)(HKEY, LPCSTR, DWORD, REGSAM, PHKEY);
using RegCreateKeyExWFn  = LSTATUS(WINAPI*)(HKEY, LPCWSTR, DWORD, LPWSTR, DWORD, REGSAM, const LPSECURITY_ATTRIBUTES, PHKEY, LPDWORD);
using RegCreateKeyExAFn  = LSTATUS(WINAPI*)(HKEY, LPCSTR, DWORD, LPSTR, DWORD, REGSAM, const LPSECURITY_ATTRIBUTES, PHKEY, LPDWORD);
using RegQueryValueExWFn = LSTATUS(WINAPI*)(HKEY, LPCWSTR, LPDWORD, LPDWORD, LPBYTE, LPDWORD);
using RegQueryValueExAFn = LSTATUS(WINAPI*)(HKEY, LPCSTR, LPDWORD, LPDWORD, LPBYTE, LPDWORD);
using RegGetValueWFn     = LSTATUS(WINAPI*)(HKEY, LPCWSTR, LPCWSTR, DWORD, LPDWORD, PVOID, LPDWORD);
using RegGetValueAFn     = LSTATUS(WINAPI*)(HKEY, LPCSTR, LPCSTR, DWORD, LPDWORD, PVOID, LPDWORD);
using RegCloseKeyFn      = LSTATUS(WINAPI*)(HKEY);

RegOpenKeyExWFn    g_origRegOpenKeyExW    = nullptr;
RegOpenKeyExAFn    g_origRegOpenKeyExA    = nullptr;
RegCreateKeyExWFn  g_origRegCreateKeyExW  = nullptr;
RegCreateKeyExAFn  g_origRegCreateKeyExA  = nullptr;
RegQueryValueExWFn g_origRegQueryValueExW = nullptr;
RegQueryValueExAFn g_origRegQueryValueExA = nullptr;
RegGetValueWFn     g_origRegGetValueW     = nullptr;
RegGetValueAFn     g_origRegGetValueA     = nullptr;
RegCloseKeyFn      g_origRegCloseKey      = nullptr;

std::atomic<int> g_gameRegLogCount{0};
TlsSlot          g_regTls{};

struct RegHookGuard : TlsReentryGuard {
    RegHookGuard() : TlsReentryGuard(g_regTls) {}
};

// Redireciona HKCU\Software\<GameVendor>\<Game> -> HKCU\Software\SplitForge\VirtualReg\<gameId>\P<N>\<origSubkey>
// para que PlayerPrefs/Screenmanager do Unity e configurações de registro de Unreal/indies NUNCA colidam entre os jogadores da tela dividida
// e NUNCA sobrescrevam as chaves de registro reais do usuário no modo um jogador.
bool build_isolated_hkcu_subkey(HKEY hParent, std::wstring_view rawSubkey, std::wstring& outVirtualSubkey) {
    if (hParent != HKEY_CURRENT_USER || rawSubkey.empty()) return false;
    // Nunca sequestra consultas a HKCU vindas de DLLs do Windows ou de drivers de GPU/áudio
    if (is_caller_os_or_driver_module()) return false;
    const std::wstring norm = normalize_reg_path(rawSubkey);
    if (norm.size() <= 9 || norm.rfind(L"software\\", 0) != 0) return false;

    std::wstring_view rest(norm.data() + 9, norm.size() - 9);
    if (rest.rfind(L"wow6432node\\", 0) == 0) {
        rest.remove_prefix(12);
    }
    if (rest.empty()) return false;

    const size_t slash = rest.find(L'\\');
    const std::wstring_view vendor = (slash == std::wstring_view::npos) ? rest : rest.substr(0, slash);
    if (vendor.empty()) return false;

    // Lista de permissões estrita de SO / driver / middleware / SplitForge (nunca redireciona chaves do sistema!)
    static constexpr std::wstring_view kProtectedVendors[] = {
        L"splitforge",
        L"valve",
        L"microsoft",
        L"classes",
        L"policies",
        L"windows",
        L"registeredapplications",
        L"clients",
        L"odbc",
        L"nvidia",
        L"nvidia corporation",
        L"amd",
        L"amd_cn",
        L"ati",
        L"intel",
        L"khronos",
        L"vulkan",
        L"directx",
        L"opengl",
        L"oculus",
        L"openxr",
        L"meta",
        L"virtualdesktop",
        L"realtek",
        L"dolby",
        L"nahimic",
        L"sonicstudio",
        L"elgato",
        L"mozilla",
        L"google",
        L"adobe",
        L"discord",
        L"obsproject",
        L"parsec",
        L"moonlight",
        L"sunshine",
        L"vigem",
        L"nefarius",
        L"hidhide",
        L"ds4windows",
        L"rivatuner",
        L"rtss",
        L"reshade",
        L"specialk",
        L"overwolf",
        L"razer",
        L"logitech",
        L"corsair",
        L"steelseries",
        L"asus",
        L"msi",
        L"gigabyte",
        L"easyanticheat",
        L"battleye",
    };
    for (const auto& pv : kProtectedVendors) {
        if (vendor == pv) return false;
    }

    const wchar_t* gid = state().cfg.gameProfileId[0] ? state().cfg.gameProfileId : L"default";
    outVirtualSubkey = L"Software\\SplitForge\\VirtualReg\\";
    outVirtualSubkey += gid;
    outVirtualSubkey += L"\\P";
    outVirtualSubkey += std::to_wstring(state().cfg.playerIndex + 1);
    outVirtualSubkey += L"\\";
    outVirtualSubkey += rawSubkey;
    return true;
}

bool wants_reg_write_access(REGSAM sam) {
    // Só os bits que realmente dão escrita. KEY_WRITE e KEY_ALL_ACCESS não entram como máscara: o primeiro
    // inclui READ_CONTROL e o segundo KEY_QUERY_VALUE, que também estão no KEY_READ, e aí qualquer abertura
    // só para leitura contava como escrita (o jogador nunca herdava os padrões do HKCU do host).
    constexpr REGSAM kWriteMask =
        KEY_SET_VALUE | KEY_CREATE_SUB_KEY | KEY_CREATE_LINK | DELETE | WRITE_DAC | WRITE_OWNER |
        GENERIC_WRITE | GENERIC_ALL | MAXIMUM_ALLOWED;
    return (sam & kWriteMask) != 0;
}

void note_game_reg_redirect(const char* api, const std::wstring& origSub, const std::wstring& virtSub) {
    if (state().sharedCfg) {
        InterlockedIncrement(&state().sharedCfg->gameRegRedirects);
    }
    if (g_gameRegLogCount.fetch_add(1) < 12) {
        hook_log("Isolated HKCU (%s): '%ls' -> '%ls'", api, origSub.c_str(), virtSub.c_str());
    }
}

LSTATUS WINAPI Detour_RegOpenKeyExW(HKEY hKey, LPCWSTR lpSubKey, DWORD ulOptions, REGSAM samDesired, PHKEY phkResult) {
    RegHookGuard guard;
    if (guard.entered && is_active() && lpSubKey && phkResult) {
        if (has_flag(sf::HookFlag_SteamColdClient)) {
            if (HKEY virt = match_virtual_steam_subkey(hKey, lpSubKey)) {
                *phkResult = virt;
                if (state().sharedCfg) InterlockedIncrement(&state().sharedCfg->steamRegRedirects);
                return ERROR_SUCCESS;
            }
        }
        if (has_flag(sf::HookFlag_GameRegIsolate)) {
            std::wstring virtSub;
            if (build_isolated_hkcu_subkey(hKey, lpSubKey, virtSub)) {
                const LSTATUS rc = g_origRegOpenKeyExW
                                       ? g_origRegOpenKeyExW(hKey, virtSub.c_str(), ulOptions, samDesired, phkResult)
                                       : ERROR_FILE_NOT_FOUND;
                if (rc == ERROR_SUCCESS || wants_reg_write_access(samDesired)) {
                    note_game_reg_redirect("RegOpenKeyExW", lpSubKey, virtSub);
                    return rc;
                }
                // Alternativa somente leitura para o HKCU do host na primeira execução, para o jogador herdar os padrões iniciais de gráficos/áudio
            }
        }
    }
    return g_origRegOpenKeyExW ? g_origRegOpenKeyExW(hKey, lpSubKey, ulOptions, samDesired, phkResult) : ERROR_FILE_NOT_FOUND;
}

LSTATUS WINAPI Detour_RegOpenKeyExA(HKEY hKey, LPCSTR lpSubKey, DWORD ulOptions, REGSAM samDesired, PHKEY phkResult) {
    RegHookGuard guard;
    if (guard.entered && is_active() && lpSubKey && phkResult) {
        const std::wstring wSub = logic::acp_to_wide(lpSubKey);  // APIs *A usam a página de código ANSI, não UTF-8
        if (has_flag(sf::HookFlag_SteamColdClient)) {
            if (HKEY virt = match_virtual_steam_subkey(hKey, wSub)) {
                *phkResult = virt;
                if (state().sharedCfg) InterlockedIncrement(&state().sharedCfg->steamRegRedirects);
                return ERROR_SUCCESS;
            }
        }
        if (has_flag(sf::HookFlag_GameRegIsolate)) {
            std::wstring virtSub;
            if (build_isolated_hkcu_subkey(hKey, wSub, virtSub)) {
                const LSTATUS rc = g_origRegOpenKeyExW
                                       ? g_origRegOpenKeyExW(hKey, virtSub.c_str(), ulOptions, samDesired, phkResult)
                                       : ERROR_FILE_NOT_FOUND;
                if (rc == ERROR_SUCCESS || wants_reg_write_access(samDesired)) {
                    note_game_reg_redirect("RegOpenKeyExA", wSub, virtSub);
                    return rc;
                }
            }
        }
    }
    return g_origRegOpenKeyExA ? g_origRegOpenKeyExA(hKey, lpSubKey, ulOptions, samDesired, phkResult) : ERROR_FILE_NOT_FOUND;
}

LSTATUS WINAPI Detour_RegCreateKeyExW(HKEY hKey, LPCWSTR lpSubKey, DWORD Reserved, LPWSTR lpClass, DWORD dwOptions,
                                      REGSAM samDesired, const LPSECURITY_ATTRIBUTES lpSec, PHKEY phkResult,
                                      LPDWORD lpdwDisposition) {
    RegHookGuard guard;
    if (guard.entered && is_active() && lpSubKey && phkResult) {
        if (has_flag(sf::HookFlag_SteamColdClient)) {
            if (HKEY virt = match_virtual_steam_subkey(hKey, lpSubKey)) {
                *phkResult = virt;
                if (lpdwDisposition) *lpdwDisposition = REG_OPENED_EXISTING_KEY;
                if (state().sharedCfg) InterlockedIncrement(&state().sharedCfg->steamRegRedirects);
                return ERROR_SUCCESS;
            }
        }
        if (has_flag(sf::HookFlag_GameRegIsolate)) {
            std::wstring virtSub;
            if (build_isolated_hkcu_subkey(hKey, lpSubKey, virtSub)) {
                note_game_reg_redirect("RegCreateKeyExW", lpSubKey, virtSub);
                return g_origRegCreateKeyExW
                           ? g_origRegCreateKeyExW(hKey, virtSub.c_str(), Reserved, lpClass, dwOptions,
                                                   samDesired, lpSec, phkResult, lpdwDisposition)
                           : ERROR_ACCESS_DENIED;
            }
        }
    }
    return g_origRegCreateKeyExW
               ? g_origRegCreateKeyExW(hKey, lpSubKey, Reserved, lpClass, dwOptions, samDesired, lpSec, phkResult, lpdwDisposition)
               : ERROR_ACCESS_DENIED;
}

LSTATUS WINAPI Detour_RegCreateKeyExA(HKEY hKey, LPCSTR lpSubKey, DWORD Reserved, LPSTR lpClass, DWORD dwOptions,
                                      REGSAM samDesired, const LPSECURITY_ATTRIBUTES lpSec, PHKEY phkResult,
                                      LPDWORD lpdwDisposition) {
    RegHookGuard guard;
    if (guard.entered && is_active() && lpSubKey && phkResult) {
        const std::wstring wSub = logic::acp_to_wide(lpSubKey);  // APIs *A usam a página de código ANSI, não UTF-8
        if (has_flag(sf::HookFlag_SteamColdClient)) {
            if (HKEY virt = match_virtual_steam_subkey(hKey, wSub)) {
                *phkResult = virt;
                if (lpdwDisposition) *lpdwDisposition = REG_OPENED_EXISTING_KEY;
                if (state().sharedCfg) InterlockedIncrement(&state().sharedCfg->steamRegRedirects);
                return ERROR_SUCCESS;
            }
        }
        if (has_flag(sf::HookFlag_GameRegIsolate)) {
            std::wstring virtSub;
            if (build_isolated_hkcu_subkey(hKey, wSub, virtSub)) {
                note_game_reg_redirect("RegCreateKeyExA", wSub, virtSub);
                std::wstring wClass = lpClass ? logic::acp_to_wide(lpClass) : L"";
                return g_origRegCreateKeyExW
                           ? g_origRegCreateKeyExW(hKey, virtSub.c_str(), Reserved,
                                                   lpClass ? wClass.data() : nullptr, dwOptions,
                                                   samDesired, lpSec, phkResult, lpdwDisposition)
                           : ERROR_ACCESS_DENIED;
            }
        }
    }
    return g_origRegCreateKeyExA
               ? g_origRegCreateKeyExA(hKey, lpSubKey, Reserved, lpClass, dwOptions, samDesired, lpSec, phkResult, lpdwDisposition)
               : ERROR_ACCESS_DENIED;
}

LSTATUS WINAPI Detour_RegGetValueW(HKEY hKey, LPCWSTR lpSubKey, LPCWSTR lpValue, DWORD dwFlags,
                                   LPDWORD pdwType, PVOID pvData, LPDWORD pcbData) {
    RegHookGuard guard;
    if (guard.entered && is_active()) {
        if (has_flag(sf::HookFlag_SteamColdClient)) {
            HKEY virt = nullptr;
            if (is_virtual_key(hKey)) {
                virt = (lpSubKey && lpSubKey[0]) ? match_virtual_steam_subkey(hKey, lpSubKey) : hKey;
            } else if (lpSubKey && lpSubKey[0]) {
                virt = match_virtual_steam_subkey(hKey, lpSubKey);
            }
            if (virt) {
                const std::wstring valLower = lpValue ? sf::to_lower_wide(lpValue) : L"";
                return serve_virtual_steam_value(
                    virt, valLower, true, pdwType, static_cast<LPBYTE>(pvData), pcbData);
            }
        }
        if (lpSubKey && has_flag(sf::HookFlag_GameRegIsolate)) {
            std::wstring virtSub;
            if (build_isolated_hkcu_subkey(hKey, lpSubKey, virtSub)) {
                const LSTATUS rc = g_origRegGetValueW
                                       ? g_origRegGetValueW(hKey, virtSub.c_str(), lpValue, dwFlags, pdwType, pvData, pcbData)
                                       : ERROR_FILE_NOT_FOUND;
                if (rc == ERROR_SUCCESS || rc == ERROR_MORE_DATA) {
                    note_game_reg_redirect("RegGetValueW", lpSubKey, virtSub);
                    return rc;
                }
            }
        }
    }
    return g_origRegGetValueW
               ? g_origRegGetValueW(hKey, lpSubKey, lpValue, dwFlags, pdwType, pvData, pcbData)
               : ERROR_FILE_NOT_FOUND;
}

LSTATUS WINAPI Detour_RegGetValueA(HKEY hKey, LPCSTR lpSubKey, LPCSTR lpValue, DWORD dwFlags,
                                   LPDWORD pdwType, PVOID pvData, LPDWORD pcbData) {
    RegHookGuard guard;
    if (guard.entered && is_active()) {
        const std::wstring wSub = (lpSubKey && lpSubKey[0]) ? logic::acp_to_wide(lpSubKey) : L"";
        if (has_flag(sf::HookFlag_SteamColdClient)) {
            HKEY virt = nullptr;
            if (is_virtual_key(hKey)) {
                virt = !wSub.empty() ? match_virtual_steam_subkey(hKey, wSub) : hKey;
            } else if (!wSub.empty()) {
                virt = match_virtual_steam_subkey(hKey, wSub);
            }
            if (virt) {
                const std::wstring valLower = lpValue ? sf::to_lower_wide(logic::acp_to_wide(lpValue)) : L"";
                return serve_virtual_steam_value(
                    virt, valLower, false, pdwType, static_cast<LPBYTE>(pvData), pcbData);
            }
        }
        if (!wSub.empty() && has_flag(sf::HookFlag_GameRegIsolate)) {
            std::wstring virtSub;
            if (build_isolated_hkcu_subkey(hKey, wSub, virtSub)) {
                const std::string aVirt = logic::wide_to_acp(virtSub);
                const LSTATUS rc = g_origRegGetValueA
                                       ? g_origRegGetValueA(hKey, aVirt.c_str(), lpValue, dwFlags, pdwType, pvData, pcbData)
                                       : ERROR_FILE_NOT_FOUND;
                if (rc == ERROR_SUCCESS || rc == ERROR_MORE_DATA) {
                    note_game_reg_redirect("RegGetValueA", wSub, virtSub);
                    return rc;
                }
            }
        }
    }
    return g_origRegGetValueA
               ? g_origRegGetValueA(hKey, lpSubKey, lpValue, dwFlags, pdwType, pvData, pcbData)
               : ERROR_FILE_NOT_FOUND;
}

LSTATUS WINAPI Detour_RegQueryValueExW(HKEY hKey, LPCWSTR lpValueName, LPDWORD lpReserved,
                                       LPDWORD lpType, LPBYTE lpData, LPDWORD lpcbData) {
    if (is_active() && has_flag(sf::HookFlag_SteamColdClient) && is_virtual_key(hKey)) {
        const std::wstring valLower = lpValueName ? sf::to_lower_wide(lpValueName) : L"";
        return serve_virtual_steam_value(hKey, valLower, true, lpType, lpData, lpcbData);
    }
    return g_origRegQueryValueExW
               ? g_origRegQueryValueExW(hKey, lpValueName, lpReserved, lpType, lpData, lpcbData)
               : ERROR_FILE_NOT_FOUND;
}

LSTATUS WINAPI Detour_RegQueryValueExA(HKEY hKey, LPCSTR lpValueName, LPDWORD lpReserved,
                                       LPDWORD lpType, LPBYTE lpData, LPDWORD lpcbData) {
    if (is_active() && has_flag(sf::HookFlag_SteamColdClient) && is_virtual_key(hKey)) {
        const std::wstring valLower = lpValueName ? sf::to_lower_wide(sf::utf8_to_wide(lpValueName)) : L"";
        return serve_virtual_steam_value(hKey, valLower, false, lpType, lpData, lpcbData);
    }
    return g_origRegQueryValueExA
               ? g_origRegQueryValueExA(hKey, lpValueName, lpReserved, lpType, lpData, lpcbData)
               : ERROR_FILE_NOT_FOUND;
}

LSTATUS WINAPI Detour_RegCloseKey(HKEY hKey) {
    if (is_virtual_key(hKey)) {
        return ERROR_SUCCESS;
    }
    return g_origRegCloseKey ? g_origRegCloseKey(hKey) : ERROR_SUCCESS;
}

}  // namespace

bool install_steam_coldclient_hooks() {
    g_regTls.init();
    // No Windows 10/11, advapi32!Reg* encaminha direto para kernelbase!Reg*; prefere kernelbase com advapi32 como alternativa
    HMODULE kb  = GetModuleHandleW(L"kernelbase.dll");
    HMODULE adv = GetModuleHandleW(L"advapi32.dll");
    if (!adv) adv = LoadLibraryW(L"advapi32.dll");

    auto resolve_reg = [&](const char* name) -> void* {
        if (kb) {
            if (FARPROC p = GetProcAddress(kb, name)) return reinterpret_cast<void*>(p);
        }
        if (adv) {
            if (FARPROC p = GetProcAddress(adv, name)) return reinterpret_cast<void*>(p);
        }
        return nullptr;
    };

    bool ok = false;
    auto try_hook = [&](const char* name, void* detour, void** orig) {
        if (void* addr = resolve_reg(name)) {
            if (MH_CreateHook(addr, detour, orig) == MH_OK) ok = true;
        }
    };

    try_hook("RegOpenKeyExW",    reinterpret_cast<void*>(&Detour_RegOpenKeyExW),    reinterpret_cast<void**>(&g_origRegOpenKeyExW));
    try_hook("RegOpenKeyExA",    reinterpret_cast<void*>(&Detour_RegOpenKeyExA),    reinterpret_cast<void**>(&g_origRegOpenKeyExA));
    try_hook("RegCreateKeyExW",  reinterpret_cast<void*>(&Detour_RegCreateKeyExW),  reinterpret_cast<void**>(&g_origRegCreateKeyExW));
    try_hook("RegCreateKeyExA",  reinterpret_cast<void*>(&Detour_RegCreateKeyExA),  reinterpret_cast<void**>(&g_origRegCreateKeyExA));
    try_hook("RegQueryValueExW", reinterpret_cast<void*>(&Detour_RegQueryValueExW), reinterpret_cast<void**>(&g_origRegQueryValueExW));
    try_hook("RegQueryValueExA", reinterpret_cast<void*>(&Detour_RegQueryValueExA), reinterpret_cast<void**>(&g_origRegQueryValueExA));
    try_hook("RegGetValueW",     reinterpret_cast<void*>(&Detour_RegGetValueW),     reinterpret_cast<void**>(&g_origRegGetValueW));
    try_hook("RegGetValueA",     reinterpret_cast<void*>(&Detour_RegGetValueA),     reinterpret_cast<void**>(&g_origRegGetValueA));
    try_hook("RegCloseKey",      reinterpret_cast<void*>(&Detour_RegCloseKey),      reinterpret_cast<void**>(&g_origRegCloseKey));

    if (ok) {
        if (has_flag(sf::HookFlag_SteamColdClient) && state().cfg.steamClientDll64[0] != L'\0') {
            record_active_hook_flag(sf::HookFlag_SteamColdClient);
        }
        if (has_flag(sf::HookFlag_GameRegIsolate)) {
            record_active_hook_flag(sf::HookFlag_GameRegIsolate);
        }
        hook_log("Installed unified Virtual Registry hooks (SteamColdClient=%d, GameRegIsolate=%d, ProfileId=%ls).",
                 has_flag(sf::HookFlag_SteamColdClient) ? 1 : 0,
                 has_flag(sf::HookFlag_GameRegIsolate) ? 1 : 0,
                 state().cfg.gameProfileId);
    }
    return ok;
}

}  // namespace sf::hook
