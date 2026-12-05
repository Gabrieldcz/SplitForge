#include "hook/hook_state.hpp"
#include "hook/hook_logic.hpp"

#include "shared/utf8_util.hpp"

#include <MinHook.h>
#include <windows.h>

#include <atomic>
#include <string>
#include <string_view>

namespace sf::hook {

namespace {

std::wstring build_isolated_sync_name(LPCWSTR lpName) {
    if (!lpName || lpName[0] == L'\0') return {};
    // CRÍTICO: NUNCA renomear objetos de sincronização internos de kernel do SO Windows / GPU / áudio / drivers COM!
    if (is_caller_os_or_driver_module()) return {};
    // Lista de permissões (SO, drivers, IPC do SplitForge "Local\SplitForge_*", Steam...) em hook_logic.hpp
    return logic::make_isolated_name(std::wstring_view(lpName), state().cfg.playerIndex, GetCurrentProcessId());
}

using CreateMutexExWFn     = HANDLE(WINAPI*)(LPSECURITY_ATTRIBUTES, LPCWSTR, DWORD, DWORD);
using CreateMutexWFn       = HANDLE(WINAPI*)(LPSECURITY_ATTRIBUTES, BOOL, LPCWSTR);
using OpenMutexWFn         = HANDLE(WINAPI*)(DWORD, BOOL, LPCWSTR);
using CreateEventExWFn     = HANDLE(WINAPI*)(LPSECURITY_ATTRIBUTES, LPCWSTR, DWORD, DWORD);
using CreateEventWFn       = HANDLE(WINAPI*)(LPSECURITY_ATTRIBUTES, BOOL, BOOL, LPCWSTR);
using OpenEventWFn         = HANDLE(WINAPI*)(DWORD, BOOL, LPCWSTR);
using CreateSemaphoreExWFn = HANDLE(WINAPI*)(LPSECURITY_ATTRIBUTES, LONG, LONG, LPCWSTR, DWORD, DWORD);
using CreateSemaphoreWFn   = HANDLE(WINAPI*)(LPSECURITY_ATTRIBUTES, LONG, LONG, LPCWSTR);
using OpenSemaphoreWFn     = HANDLE(WINAPI*)(DWORD, BOOL, LPCWSTR);
using CreateFileMappingWFn = HANDLE(WINAPI*)(HANDLE, LPSECURITY_ATTRIBUTES, DWORD, DWORD, DWORD, LPCWSTR);
using CreateFileMappingAFn = HANDLE(WINAPI*)(HANDLE, LPSECURITY_ATTRIBUTES, DWORD, DWORD, DWORD, LPCSTR);
using OpenFileMappingWFn   = HANDLE(WINAPI*)(DWORD, BOOL, LPCWSTR);
using OpenFileMappingAFn   = HANDLE(WINAPI*)(DWORD, BOOL, LPCSTR);

CreateMutexExWFn     g_origCreateMutexExW     = nullptr;
CreateMutexWFn       g_origCreateMutexW       = nullptr;
OpenMutexWFn         g_origOpenMutexW         = nullptr;
CreateEventExWFn     g_origCreateEventExW     = nullptr;
CreateEventWFn       g_origCreateEventW       = nullptr;
OpenEventWFn         g_origOpenEventW         = nullptr;
CreateSemaphoreExWFn g_origCreateSemaphoreExW = nullptr;
CreateSemaphoreWFn   g_origCreateSemaphoreW   = nullptr;
OpenSemaphoreWFn     g_origOpenSemaphoreW     = nullptr;
CreateFileMappingWFn g_origCreateFileMappingW = nullptr;
CreateFileMappingAFn g_origCreateFileMappingA = nullptr;
OpenFileMappingWFn   g_origOpenFileMappingW   = nullptr;
OpenFileMappingAFn   g_origOpenFileMappingA   = nullptr;

std::atomic<int> g_mutexLogCount{0};
TlsSlot          g_syncTls{};

struct SyncHookGuard : TlsReentryGuard {
    SyncHookGuard() : TlsReentryGuard(g_syncTls) {}
};

void note_isolation(const char* api, LPCWSTR origName, const std::wstring& isoName) {
    if (state().sharedCfg) {
        InterlockedIncrement(&state().sharedCfg->mutexIsolations);
    }
    if (g_mutexLogCount.fetch_add(1) < 12) {
        hook_log("Isolated %s: '%ls' -> '%ls'", api, origName, isoName.c_str());
    }
}

HANDLE WINAPI Detour_CreateMutexExW(LPSECURITY_ATTRIBUTES lpSec, LPCWSTR lpName, DWORD dwFlags, DWORD dwAccess) {
    if (!g_origCreateMutexExW) return nullptr;
    SyncHookGuard guard;
    if (guard.entered && is_active() && has_flag(sf::HookFlag_MutexIsolate) && lpName && lpName[0] != L'\0') {
        const std::wstring iso = build_isolated_sync_name(lpName);
        if (!iso.empty()) {
            note_isolation("CreateMutexExW", lpName, iso);
            return g_origCreateMutexExW(lpSec, iso.c_str(), dwFlags, dwAccess);
        }
    }
    return g_origCreateMutexExW(lpSec, lpName, dwFlags, dwAccess);
}

HANDLE WINAPI Detour_CreateMutexW(LPSECURITY_ATTRIBUTES lpSec, BOOL bInitialOwner, LPCWSTR lpName) {
    if (!g_origCreateMutexW) return nullptr;
    SyncHookGuard guard;
    if (guard.entered && is_active() && has_flag(sf::HookFlag_MutexIsolate) && lpName && lpName[0] != L'\0') {
        const std::wstring iso = build_isolated_sync_name(lpName);
        if (!iso.empty()) {
            note_isolation("CreateMutexW", lpName, iso);
            return g_origCreateMutexW(lpSec, bInitialOwner, iso.c_str());
        }
    }
    return g_origCreateMutexW(lpSec, bInitialOwner, lpName);
}

HANDLE WINAPI Detour_OpenMutexW(DWORD dwAccess, BOOL bInherit, LPCWSTR lpName) {
    if (!g_origOpenMutexW) return nullptr;
    SyncHookGuard guard;
    if (guard.entered && is_active() && has_flag(sf::HookFlag_MutexIsolate) && lpName && lpName[0] != L'\0') {
        const std::wstring iso = build_isolated_sync_name(lpName);
        if (!iso.empty()) {
            note_isolation("OpenMutexW", lpName, iso);
            return g_origOpenMutexW(dwAccess, bInherit, iso.c_str());
        }
    }
    return g_origOpenMutexW(dwAccess, bInherit, lpName);
}

HANDLE WINAPI Detour_CreateEventExW(LPSECURITY_ATTRIBUTES lpSec, LPCWSTR lpName, DWORD dwFlags, DWORD dwAccess) {
    if (!g_origCreateEventExW) return nullptr;
    SyncHookGuard guard;
    if (guard.entered && is_active() && has_flag(sf::HookFlag_MutexIsolate) && lpName && lpName[0] != L'\0') {
        const std::wstring iso = build_isolated_sync_name(lpName);
        if (!iso.empty()) {
            note_isolation("CreateEventExW", lpName, iso);
            return g_origCreateEventExW(lpSec, iso.c_str(), dwFlags, dwAccess);
        }
    }
    return g_origCreateEventExW(lpSec, lpName, dwFlags, dwAccess);
}

HANDLE WINAPI Detour_CreateEventW(LPSECURITY_ATTRIBUTES lpSec, BOOL bManual, BOOL bInitial, LPCWSTR lpName) {
    if (!g_origCreateEventW) return nullptr;
    SyncHookGuard guard;
    if (guard.entered && is_active() && has_flag(sf::HookFlag_MutexIsolate) && lpName && lpName[0] != L'\0') {
        const std::wstring iso = build_isolated_sync_name(lpName);
        if (!iso.empty()) {
            note_isolation("CreateEventW", lpName, iso);
            return g_origCreateEventW(lpSec, bManual, bInitial, iso.c_str());
        }
    }
    return g_origCreateEventW(lpSec, bManual, bInitial, lpName);
}

HANDLE WINAPI Detour_OpenEventW(DWORD dwAccess, BOOL bInherit, LPCWSTR lpName) {
    if (!g_origOpenEventW) return nullptr;
    SyncHookGuard guard;
    if (guard.entered && is_active() && has_flag(sf::HookFlag_MutexIsolate) && lpName && lpName[0] != L'\0') {
        const std::wstring iso = build_isolated_sync_name(lpName);
        if (!iso.empty()) {
            note_isolation("OpenEventW", lpName, iso);
            return g_origOpenEventW(dwAccess, bInherit, iso.c_str());
        }
    }
    return g_origOpenEventW(dwAccess, bInherit, lpName);
}

HANDLE WINAPI Detour_CreateSemaphoreExW(LPSECURITY_ATTRIBUTES lpSec, LONG lInit, LONG lMax, LPCWSTR lpName, DWORD dwFlags, DWORD dwAccess) {
    if (!g_origCreateSemaphoreExW) return nullptr;
    SyncHookGuard guard;
    if (guard.entered && is_active() && has_flag(sf::HookFlag_MutexIsolate) && lpName && lpName[0] != L'\0') {
        const std::wstring iso = build_isolated_sync_name(lpName);
        if (!iso.empty()) {
            note_isolation("CreateSemaphoreExW", lpName, iso);
            return g_origCreateSemaphoreExW(lpSec, lInit, lMax, iso.c_str(), dwFlags, dwAccess);
        }
    }
    return g_origCreateSemaphoreExW(lpSec, lInit, lMax, lpName, dwFlags, dwAccess);
}

HANDLE WINAPI Detour_CreateSemaphoreW(LPSECURITY_ATTRIBUTES lpSec, LONG lInit, LONG lMax, LPCWSTR lpName) {
    if (!g_origCreateSemaphoreW) return nullptr;
    SyncHookGuard guard;
    if (guard.entered && is_active() && has_flag(sf::HookFlag_MutexIsolate) && lpName && lpName[0] != L'\0') {
        const std::wstring iso = build_isolated_sync_name(lpName);
        if (!iso.empty()) {
            note_isolation("CreateSemaphoreW", lpName, iso);
            return g_origCreateSemaphoreW(lpSec, lInit, lMax, iso.c_str());
        }
    }
    return g_origCreateSemaphoreW(lpSec, lInit, lMax, lpName);
}

HANDLE WINAPI Detour_OpenSemaphoreW(DWORD dwAccess, BOOL bInherit, LPCWSTR lpName) {
    if (!g_origOpenSemaphoreW) return nullptr;
    SyncHookGuard guard;
    if (guard.entered && is_active() && has_flag(sf::HookFlag_MutexIsolate) && lpName && lpName[0] != L'\0') {
        const std::wstring iso = build_isolated_sync_name(lpName);
        if (!iso.empty()) {
            note_isolation("OpenSemaphoreW", lpName, iso);
            return g_origOpenSemaphoreW(dwAccess, bInherit, iso.c_str());
        }
    }
    return g_origOpenSemaphoreW(dwAccess, bInherit, lpName);
}

// --- File mapping nomeado (instância única por memória compartilhada, ex.: "MeuJogo_SingleInstance") ---
// Usa o mesmo sufixo _SF_P<n> dos mutexes. A memória de IPC do próprio SplitForge (Local\SplitForge_Cfg_<pid>) fica de
// fora pela lista de permissões ("splitforge_") e pelo sufixo de PID, e a DLL já a abriu antes de instalar os hooks.

HANDLE WINAPI Detour_CreateFileMappingW(HANDLE hFile, LPSECURITY_ATTRIBUTES lpSec, DWORD flProtect,
                                        DWORD dwMaxHigh, DWORD dwMaxLow, LPCWSTR lpName) {
    if (!g_origCreateFileMappingW) return nullptr;
    SyncHookGuard guard;
    if (guard.entered && is_active() && has_flag(sf::HookFlag_MutexIsolate) && lpName && lpName[0] != L'\0') {
        const std::wstring iso = build_isolated_sync_name(lpName);
        if (!iso.empty()) {
            note_isolation("CreateFileMappingW", lpName, iso);
            return g_origCreateFileMappingW(hFile, lpSec, flProtect, dwMaxHigh, dwMaxLow, iso.c_str());
        }
    }
    return g_origCreateFileMappingW(hFile, lpSec, flProtect, dwMaxHigh, dwMaxLow, lpName);
}

HANDLE WINAPI Detour_OpenFileMappingW(DWORD dwAccess, BOOL bInherit, LPCWSTR lpName) {
    if (!g_origOpenFileMappingW) return nullptr;
    SyncHookGuard guard;
    if (guard.entered && is_active() && has_flag(sf::HookFlag_MutexIsolate) && lpName && lpName[0] != L'\0') {
        const std::wstring iso = build_isolated_sync_name(lpName);
        if (!iso.empty()) {
            note_isolation("OpenFileMappingW", lpName, iso);
            return g_origOpenFileMappingW(dwAccess, bInherit, iso.c_str());
        }
    }
    return g_origOpenFileMappingW(dwAccess, bInherit, lpName);
}

// As variantes *A convertem o nome pela página de código ANSI (CP_ACP) e, se isolado, chamam direto a *W original
HANDLE WINAPI Detour_CreateFileMappingA(HANDLE hFile, LPSECURITY_ATTRIBUTES lpSec, DWORD flProtect,
                                        DWORD dwMaxHigh, DWORD dwMaxLow, LPCSTR lpName) {
    if (!g_origCreateFileMappingA) return nullptr;
    SyncHookGuard guard;
    if (guard.entered && g_origCreateFileMappingW && is_active() && has_flag(sf::HookFlag_MutexIsolate) &&
        lpName && lpName[0] != '\0') {
        const std::wstring wName = logic::acp_to_wide(lpName);
        const std::wstring iso   = wName.empty() ? std::wstring{} : build_isolated_sync_name(wName.c_str());
        if (!iso.empty()) {
            note_isolation("CreateFileMappingA", wName.c_str(), iso);
            return g_origCreateFileMappingW(hFile, lpSec, flProtect, dwMaxHigh, dwMaxLow, iso.c_str());
        }
    }
    return g_origCreateFileMappingA(hFile, lpSec, flProtect, dwMaxHigh, dwMaxLow, lpName);
}

HANDLE WINAPI Detour_OpenFileMappingA(DWORD dwAccess, BOOL bInherit, LPCSTR lpName) {
    if (!g_origOpenFileMappingA) return nullptr;
    SyncHookGuard guard;
    if (guard.entered && g_origOpenFileMappingW && is_active() && has_flag(sf::HookFlag_MutexIsolate) &&
        lpName && lpName[0] != '\0') {
        const std::wstring wName = logic::acp_to_wide(lpName);
        const std::wstring iso   = wName.empty() ? std::wstring{} : build_isolated_sync_name(wName.c_str());
        if (!iso.empty()) {
            note_isolation("OpenFileMappingA", wName.c_str(), iso);
            return g_origOpenFileMappingW(dwAccess, bInherit, iso.c_str());
        }
    }
    return g_origOpenFileMappingA(dwAccess, bInherit, lpName);
}

}  // namespace

bool install_mutex_isolation_hooks() {
    g_syncTls.init();
    HMODULE kb  = GetModuleHandleW(L"kernelbase.dll");
    HMODULE k32 = GetModuleHandleW(L"kernel32.dll");

    auto resolve = [&](const char* name) -> void* {
        if (kb) {
            if (FARPROC p = GetProcAddress(kb, name)) return reinterpret_cast<void*>(p);
        }
        if (k32) {
            if (FARPROC p = GetProcAddress(k32, name)) return reinterpret_cast<void*>(p);
        }
        return nullptr;
    };

    int hookedCount = 0;
    auto try_hook = [&](const char* name, void* detour, void** orig) {
        if (void* addr = resolve(name)) {
            if (MH_CreateHook(addr, detour, orig) == MH_OK) {
                ++hookedCount;
            }
        }
    };

    // No Windows 10/11 as variantes *A encaminham para *ExW do kernelbase, então o hook em *ExW + *W cobre ANSI e Unicode sem problema
    try_hook("CreateMutexExW",     reinterpret_cast<void*>(&Detour_CreateMutexExW),     reinterpret_cast<void**>(&g_origCreateMutexExW));
    try_hook("CreateMutexW",       reinterpret_cast<void*>(&Detour_CreateMutexW),       reinterpret_cast<void**>(&g_origCreateMutexW));
    try_hook("OpenMutexW",         reinterpret_cast<void*>(&Detour_OpenMutexW),         reinterpret_cast<void**>(&g_origOpenMutexW));
    try_hook("CreateEventExW",     reinterpret_cast<void*>(&Detour_CreateEventExW),     reinterpret_cast<void**>(&g_origCreateEventExW));
    try_hook("CreateEventW",       reinterpret_cast<void*>(&Detour_CreateEventW),       reinterpret_cast<void**>(&g_origCreateEventW));
    try_hook("OpenEventW",         reinterpret_cast<void*>(&Detour_OpenEventW),         reinterpret_cast<void**>(&g_origOpenEventW));
    try_hook("CreateSemaphoreExW", reinterpret_cast<void*>(&Detour_CreateSemaphoreExW), reinterpret_cast<void**>(&g_origCreateSemaphoreExW));
    try_hook("CreateSemaphoreW",   reinterpret_cast<void*>(&Detour_CreateSemaphoreW),   reinterpret_cast<void**>(&g_origCreateSemaphoreW));
    try_hook("OpenSemaphoreW",     reinterpret_cast<void*>(&Detour_OpenSemaphoreW),     reinterpret_cast<void**>(&g_origOpenSemaphoreW));
    try_hook("CreateFileMappingW", reinterpret_cast<void*>(&Detour_CreateFileMappingW), reinterpret_cast<void**>(&g_origCreateFileMappingW));
    try_hook("OpenFileMappingW",   reinterpret_cast<void*>(&Detour_OpenFileMappingW),   reinterpret_cast<void**>(&g_origOpenFileMappingW));
    // As variantes A podem existir só no kernel32 (ou ser encaminhadas para a W do kernelbase: aí o resolve devolve o
    // mesmo endereço da W já interceptada e o MH_CreateHook falha com MH_ERROR_ALREADY_CREATED, sem problema)
    try_hook("CreateFileMappingA", reinterpret_cast<void*>(&Detour_CreateFileMappingA), reinterpret_cast<void**>(&g_origCreateFileMappingA));
    try_hook("OpenFileMappingA",   reinterpret_cast<void*>(&Detour_OpenFileMappingA),   reinterpret_cast<void**>(&g_origOpenFileMappingA));

    if (hookedCount > 0) {
        record_active_hook_flag(sf::HookFlag_MutexIsolate);
        hook_log("Installed single-instance Mutex/Event/Semaphore/FileMapping isolation hooks (%d APIs, suffix=_SF_P%d).",
                 hookedCount, state().cfg.playerIndex + 1);
        return true;
    }
    return false;
}

}  // namespace sf::hook
