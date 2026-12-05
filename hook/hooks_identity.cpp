#include "hook/hook_state.hpp"
#include "hook/hook_logic.hpp"

#include "shared/utf8_util.hpp"

#include <MinHook.h>
#include <windows.h>

#include <atomic>
#include <cstring>
#include <string>

namespace sf::hook {

namespace {

using GetUserNameWFn       = BOOL(WINAPI*)(LPWSTR, LPDWORD);
using GetUserNameAFn       = BOOL(WINAPI*)(LPSTR, LPDWORD);
using GetComputerNameWFn   = BOOL(WINAPI*)(LPWSTR, LPDWORD);
using GetComputerNameAFn   = BOOL(WINAPI*)(LPSTR, LPDWORD);
using GetComputerNameExWFn = BOOL(WINAPI*)(COMPUTER_NAME_FORMAT, LPWSTR, LPDWORD);
using GetComputerNameExAFn = BOOL(WINAPI*)(COMPUTER_NAME_FORMAT, LPSTR, LPDWORD);

GetUserNameWFn       g_origGetUserNameW       = nullptr;
GetUserNameAFn       g_origGetUserNameA       = nullptr;
GetComputerNameWFn   g_origGetComputerNameW   = nullptr;
GetComputerNameAFn   g_origGetComputerNameA   = nullptr;
GetComputerNameExWFn g_origGetComputerNameExW = nullptr;
GetComputerNameExAFn g_origGetComputerNameExA = nullptr;

TlsSlot          g_idTls{};
std::atomic<int> g_idLogCount{0};

std::wstring build_player_user_w() {
    const auto& cfg = state().cfg;
    if (cfg.instanceName[0] != L'\0') {
        return std::wstring(cfg.instanceName);
    }
    return L"Player" + std::to_wstring(cfg.playerIndex + 1);
}

std::wstring build_player_computer_w() {
    return L"SplitForge-P" + std::to_wstring(state().cfg.playerIndex + 1);
}

BOOL write_wide_out(LPWSTR buf, LPDWORD pcbChars, const std::wstring& val, bool includeNullInSuccess, DWORD errTooSmall) {
    if (!pcbChars) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    const DWORD neededWithNull = static_cast<DWORD>(val.size() + 1);
    if (!buf || *pcbChars < neededWithNull) {
        *pcbChars = neededWithNull;
        SetLastError(errTooSmall);
        return FALSE;
    }
    std::wmemcpy(buf, val.c_str(), neededWithNull);
    *pcbChars = includeNullInSuccess ? neededWithNull : static_cast<DWORD>(val.size());
    return TRUE;
}

BOOL write_ansi_out(LPSTR buf, LPDWORD pcbChars, const std::string& val, bool includeNullInSuccess, DWORD errTooSmall) {
    if (!pcbChars) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    const DWORD neededWithNull = static_cast<DWORD>(val.size() + 1);
    if (!buf || *pcbChars < neededWithNull) {
        *pcbChars = neededWithNull;
        SetLastError(errTooSmall);
        return FALSE;
    }
    std::memcpy(buf, val.c_str(), neededWithNull);
    *pcbChars = includeNullInSuccess ? neededWithNull : static_cast<DWORD>(val.size());
    return TRUE;
}

void note_identity_spoof(const char* api, const std::wstring& val) {
    if (state().sharedCfg) {
        InterlockedIncrement(&state().sharedCfg->identitySpoofs);
    }
    if (g_idLogCount.fetch_add(1) < 6) {
        hook_log("Identity Isolation (%s) -> '%ls'", api, val.c_str());
    }
}

BOOL WINAPI Detour_GetUserNameW(LPWSTR lpBuffer, LPDWORD pcbBuffer) {
    TlsReentryGuard guard(g_idTls);
    if (guard.entered && is_active() && has_flag(sf::HookFlag_IdentityIsolate) && !is_caller_os_or_driver_module()) {
        const std::wstring u = build_player_user_w();
        note_identity_spoof("GetUserNameW", u);
        return write_wide_out(lpBuffer, pcbBuffer, u, /*includeNullInSuccess=*/true, ERROR_INSUFFICIENT_BUFFER);
    }
    return g_origGetUserNameW ? g_origGetUserNameW(lpBuffer, pcbBuffer) : FALSE;
}

BOOL WINAPI Detour_GetUserNameA(LPSTR lpBuffer, LPDWORD pcbBuffer) {
    TlsReentryGuard guard(g_idTls);
    if (guard.entered && is_active() && has_flag(sf::HookFlag_IdentityIsolate) && !is_caller_os_or_driver_module()) {
        const std::wstring uw = build_player_user_w();
        note_identity_spoof("GetUserNameA", uw);
        return write_ansi_out(lpBuffer, pcbBuffer, logic::wide_to_acp(uw), /*includeNullInSuccess=*/true, ERROR_INSUFFICIENT_BUFFER);
    }
    return g_origGetUserNameA ? g_origGetUserNameA(lpBuffer, pcbBuffer) : FALSE;
}

BOOL WINAPI Detour_GetComputerNameW(LPWSTR lpBuffer, LPDWORD nSize) {
    TlsReentryGuard guard(g_idTls);
    if (guard.entered && is_active() && has_flag(sf::HookFlag_IdentityIsolate) && !is_caller_os_or_driver_module()) {
        const std::wstring c = build_player_computer_w();
        note_identity_spoof("GetComputerNameW", c);
        return write_wide_out(lpBuffer, nSize, c, /*includeNullInSuccess=*/false, ERROR_BUFFER_OVERFLOW);
    }
    return g_origGetComputerNameW ? g_origGetComputerNameW(lpBuffer, nSize) : FALSE;
}

BOOL WINAPI Detour_GetComputerNameA(LPSTR lpBuffer, LPDWORD nSize) {
    TlsReentryGuard guard(g_idTls);
    if (guard.entered && is_active() && has_flag(sf::HookFlag_IdentityIsolate) && !is_caller_os_or_driver_module()) {
        const std::wstring cw = build_player_computer_w();
        note_identity_spoof("GetComputerNameA", cw);
        return write_ansi_out(lpBuffer, nSize, logic::wide_to_acp(cw), /*includeNullInSuccess=*/false, ERROR_BUFFER_OVERFLOW);
    }
    return g_origGetComputerNameA ? g_origGetComputerNameA(lpBuffer, nSize) : FALSE;
}

BOOL WINAPI Detour_GetComputerNameExW(COMPUTER_NAME_FORMAT NameType, LPWSTR lpBuffer, LPDWORD nSize) {
    TlsReentryGuard guard(g_idTls);
    if (guard.entered && is_active() && has_flag(sf::HookFlag_IdentityIsolate) && !is_caller_os_or_driver_module()) {
        if (NameType == ComputerNameDnsDomain || NameType == ComputerNamePhysicalDnsDomain) {
            return write_wide_out(lpBuffer, nSize, L"", /*includeNullInSuccess=*/false, ERROR_MORE_DATA);
        }
        const std::wstring c = build_player_computer_w();
        note_identity_spoof("GetComputerNameExW", c);
        return write_wide_out(lpBuffer, nSize, c, /*includeNullInSuccess=*/false, ERROR_MORE_DATA);
    }
    return g_origGetComputerNameExW ? g_origGetComputerNameExW(NameType, lpBuffer, nSize) : FALSE;
}

BOOL WINAPI Detour_GetComputerNameExA(COMPUTER_NAME_FORMAT NameType, LPSTR lpBuffer, LPDWORD nSize) {
    TlsReentryGuard guard(g_idTls);
    if (guard.entered && is_active() && has_flag(sf::HookFlag_IdentityIsolate) && !is_caller_os_or_driver_module()) {
        if (NameType == ComputerNameDnsDomain || NameType == ComputerNamePhysicalDnsDomain) {
            return write_ansi_out(lpBuffer, nSize, "", /*includeNullInSuccess=*/false, ERROR_MORE_DATA);
        }
        const std::wstring cw = build_player_computer_w();
        note_identity_spoof("GetComputerNameExA", cw);
        return write_ansi_out(lpBuffer, nSize, logic::wide_to_acp(cw), /*includeNullInSuccess=*/false, ERROR_MORE_DATA);
    }
    return g_origGetComputerNameExA ? g_origGetComputerNameExA(NameType, lpBuffer, nSize) : FALSE;
}

}  // namespace

bool install_identity_hooks() {
    g_idTls.init();
    int hooked = 0;

    auto try_hook_mod = [&](HMODULE mod, const char* name, void* detour, void** orig) {
        if (!mod) return;
        if (void* addr = reinterpret_cast<void*>(GetProcAddress(mod, name))) {
            if (MH_CreateHook(addr, detour, orig) == MH_OK) ++hooked;
        }
    };

    HMODULE adv = GetModuleHandleW(L"advapi32.dll");
    if (!adv) adv = LoadLibraryW(L"advapi32.dll");
    try_hook_mod(adv, "GetUserNameW", reinterpret_cast<void*>(&Detour_GetUserNameW), reinterpret_cast<void**>(&g_origGetUserNameW));
    try_hook_mod(adv, "GetUserNameA", reinterpret_cast<void*>(&Detour_GetUserNameA), reinterpret_cast<void**>(&g_origGetUserNameA));

    HMODULE kb  = GetModuleHandleW(L"kernelbase.dll");
    HMODULE k32 = GetModuleHandleW(L"kernel32.dll");
    auto try_hook_k = [&](const char* name, void* detour, void** orig) {
        if (kb) {
            if (void* addr = reinterpret_cast<void*>(GetProcAddress(kb, name))) {
                if (MH_CreateHook(addr, detour, orig) == MH_OK) { ++hooked; return; }
            }
        }
        try_hook_mod(k32, name, detour, orig);
    };

    try_hook_k("GetComputerNameW",   reinterpret_cast<void*>(&Detour_GetComputerNameW),   reinterpret_cast<void**>(&g_origGetComputerNameW));
    try_hook_k("GetComputerNameA",   reinterpret_cast<void*>(&Detour_GetComputerNameA),   reinterpret_cast<void**>(&g_origGetComputerNameA));
    try_hook_k("GetComputerNameExW", reinterpret_cast<void*>(&Detour_GetComputerNameExW), reinterpret_cast<void**>(&g_origGetComputerNameExW));
    try_hook_k("GetComputerNameExA", reinterpret_cast<void*>(&Detour_GetComputerNameExA), reinterpret_cast<void**>(&g_origGetComputerNameExA));

    if (hooked > 0) {
        record_active_hook_flag(sf::HookFlag_IdentityIsolate);
        hook_log("Installed per-player Windows Identity isolation hooks (%d APIs: user='%ls', pc='%ls').",
                 hooked, build_player_user_w().c_str(), build_player_computer_w().c_str());
        return true;
    }
    return false;
}

}  // namespace sf::hook
