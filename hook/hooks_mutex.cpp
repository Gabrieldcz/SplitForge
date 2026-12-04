#include "hook/hook_state.hpp"

#include "shared/utf8_util.hpp"

#include <MinHook.h>
#include <windows.h>

#include <atomic>
#include <string>
#include <string_view>

namespace sf::hook {

namespace {

bool starts_with_ci(std::wstring_view str, std::wstring_view prefix) {
    if (str.size() < prefix.size()) return false;
    return _wcsnicmp(str.data(), prefix.data(), prefix.size()) == 0;
}

bool should_skip_sync_name(std::wstring_view rawName) {
    if (rawName.empty()) return true;

    // Remove o prefixo Local\ ou Global\ ao conferir a lista de permissões de SO/driver
    std::wstring_view body = rawName;
    if (starts_with_ci(body, L"local\\")) {
        body.remove_prefix(6);
    } else if (starts_with_ci(body, L"global\\")) {
        body.remove_prefix(7);
    }
    if (body.empty()) return true;

    // Proteção de idempotência: já isolado pelo SplitForge
    if (body.find(L"_SF_P") != std::wstring_view::npos ||
        body.find(L"_sf_p") != std::wstring_view::npos) {
        return true;
    }

    // Lista de permissões estrita de nomes de SO, CRT, driver de GPU, áudio, DirectX, COM e IPC do SplitForge/Steam
    static constexpr std::wstring_view kSkipPrefixes[] = {
        L"splitforge_",
        L"sm0:",
        L"ctf.",
        L"msctf.",
        L"cicero",
        L"dbwin",
        L"svcctrl",
        L"dxenable",
        L"dxcore",
        L"directsound",
        L"directdraw",
        L"direct3d",
        L"ddraw",
        L"dsound",
        L"dxgi",
        L"d3d",
        L"dcomp",
        L"dwm",
        L"nv_",
        L"nvidia",
        L"nvapi",
        L"nvogl",
        L"amd_",
        L"ati_",
        L"radeon",
        L"intel",
        L"igfx",
        L"vulkan",
        L"khronos",
        L"opengl",
        L"audio",
        L"wasapi",
        L"mmcss",
        L"audioses",
        L"fmod",
        L"wwise",
        L"xaudio",
        L"openal",
        L"wave",
        L"midimapper",
        L"wininet",
        L"raspbfile",
        L"winhttp",
        L"winsock",
        L"mswsock",
        L"afd",
        L"tcpip",
        L"netman",
        L"nla",
        L"crypt",
        L"bcrypt",
        L"ncrypt",
        L"cng",
        L"schannel",
        L"lsass",
        L"rpc",
        L"ole",
        L"complus",
        L"scm",
        L"wmi",
        L"etw",
        L"perf",
        L"gdi",
        L"user32",
        L"imm",
        L"shell",
        L"explorer",
        L"zones",
        L"shim",
        L"apphelp",
        L"wer",
        L"crashpad",
        L"breakpad",
        L"sentry",
        L"unitycrashhandler",
        L"eos",
        L"epic",
        L"easyanticheat",
        L"battleye",
        L"clr_",
        L"cor_",
        L"mscoree",
        L"steam",
        L"valve",
        L"goldberg",
        L"gbe_",
        L"session\\",
        L"basenamedobjects\\",
        L"__",
    };

    for (const auto& pfx : kSkipPrefixes) {
        if (starts_with_ci(body, pfx)) {
            return true;
        }
    }

    // Objetos de sincronização já com escopo de PID (ex.: CrashHandler_<PID>, EngineIPC_<PID>) nunca colidem entre instâncias
    const std::wstring pidSuffix = L"_" + std::to_wstring(GetCurrentProcessId());
    if (body.size() > pidSuffix.size() &&
        body.compare(body.size() - pidSuffix.size(), pidSuffix.size(), pidSuffix) == 0) {
        return true;
    }

    return false;
}

std::wstring build_isolated_sync_name(LPCWSTR lpName) {
    if (!lpName || lpName[0] == L'\0') return {};
    // CRÍTICO: NUNCA renomear objetos de sincronização internos de kernel do SO Windows / GPU / áudio / drivers COM!
    if (is_caller_os_or_driver_module()) return {};
    const std::wstring_view view(lpName);
    if (should_skip_sync_name(view)) return {};

    std::wstring out(view);
    out += L"_SF_P";
    out += std::to_wstring(state().cfg.playerIndex + 1);
    return out;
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

CreateMutexExWFn     g_origCreateMutexExW     = nullptr;
CreateMutexWFn       g_origCreateMutexW       = nullptr;
OpenMutexWFn         g_origOpenMutexW         = nullptr;
CreateEventExWFn     g_origCreateEventExW     = nullptr;
CreateEventWFn       g_origCreateEventW       = nullptr;
OpenEventWFn         g_origOpenEventW         = nullptr;
CreateSemaphoreExWFn g_origCreateSemaphoreExW = nullptr;
CreateSemaphoreWFn   g_origCreateSemaphoreW   = nullptr;
OpenSemaphoreWFn     g_origOpenSemaphoreW     = nullptr;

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

    if (hookedCount > 0) {
        record_active_hook_flag(sf::HookFlag_MutexIsolate);
        hook_log("Installed single-instance Mutex/Event/Semaphore isolation hooks (%d APIs, suffix=_SF_P%d).",
                 hookedCount, state().cfg.playerIndex + 1);
        return true;
    }
    return false;
}

}  // namespace sf::hook
