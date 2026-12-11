#include "hook/hook_state.hpp"

#include "shared/utf8_util.hpp"

#include <MinHook.h>

#include <cstdarg>
#include <cstdio>
#include <cstring>

namespace sf::hook {

HookRuntimeState& state() {
    static HookRuntimeState st;
    return st;
}

void hook_log(const char* fmt, ...) {
    auto& st = state();
    if (!st.logCsInit || st.cfg.logDir[0] == L'\0') return;

    char msg[1024]{};
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);

    SYSTEMTIME t{};
    GetLocalTime(&t);

    wchar_t filePath[MAX_PATH * 2]{};
    const wchar_t* instName = st.cfg.instanceName[0] ? st.cfg.instanceName : L"Instance";
    std::swprintf(filePath, MAX_PATH * 2, L"%ls\\hook_%ls_%lu.log",
                  st.cfg.logDir, instName, static_cast<unsigned long>(GetCurrentProcessId()));

    EnterCriticalSection(&st.logCs);
    HANDLE hFile = CreateFileW(
        filePath, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hFile != INVALID_HANDLE_VALUE) {
        char line[1200]{};
        const int len = std::snprintf(
            line, sizeof(line), "[%02u:%02u:%02u.%03u] [TID %lu] %s\r\n",
            t.wHour, t.wMinute, t.wSecond, t.wMilliseconds,
            static_cast<unsigned long>(GetCurrentThreadId()), msg);
        if (len > 0) {
            DWORD written = 0;
            WriteFile(hFile, line, static_cast<DWORD>(len), &written, nullptr);
        }
        CloseHandle(hFile);
    }
    LeaveCriticalSection(&st.logCs);
}

namespace {
BatchedCounter g_telemetry[Telemetry_Count];
}  // namespace

BatchedCounter& telemetry_counter(TelemetryCounterId id) {
    return g_telemetry[static_cast<int>(id)];
}

volatile LONG* telemetry_shared_field(TelemetryCounterId id) {
    auto* cfg = state().sharedCfg;
    if (!cfg) return nullptr;
    switch (id) {
        case Telemetry_XInputCalls:     return &cfg->xinputCallsCount;
        case Telemetry_FocusSpoof:      return &cfg->focusSpoofCount;
        case Telemetry_DisplaySpoof:    return &cfg->displaySpoofCount;
        case Telemetry_RawInputDropped: return &cfg->rawInputDroppedCount;
        default:                        return nullptr;
    }
}

void flush_telemetry_counters() {
    const ULONGLONG now = GetTickCount64();
    for (int i = 0; i < Telemetry_Count; ++i) {
        const auto id = static_cast<TelemetryCounterId>(i);
        g_telemetry[i].flush_to(telemetry_shared_field(id), now);
    }
}

void record_active_hook_flag(uint32_t flag) {
    auto& st = state();
    if (st.sharedCfg) {
        InterlockedOr(&st.sharedCfg->activeHooksMask, static_cast<LONG>(flag));
    }
}

bool is_ignored_helper_window_class(const wchar_t* cls) {
    if (!cls || cls[0] == L'\0') return false;
    // Rejeita pbuffers ocultos do driver de GPU (ex.: NVOpenGLPbuffer da NVIDIA), IME, console, tooltip e janelas auxiliares de splash
    return wcsstr(cls, L"NVOpenGLPbuffer") != nullptr ||
           wcsstr(cls, L"Pbuffer") != nullptr ||
           wcsstr(cls, L"NvOpenGL") != nullptr ||
           wcsstr(cls, L"NV_OGL") != nullptr ||
           wcsstr(cls, L"Default IME") != nullptr ||
           wcsstr(cls, L"MSCTFIME") != nullptr ||
           wcsstr(cls, L"CicMarshalWndClass") != nullptr ||
           wcsstr(cls, L"GDI+ Hook") != nullptr ||
           wcsstr(cls, L"ConsoleWindowClass") != nullptr ||
           wcsstr(cls, L"tooltips_class32") != nullptr ||
           wcsstr(cls, L"DummyWindow") != nullptr ||
           wcsstr(cls, L"SplashScreen") != nullptr ||
           wcsstr(cls, L"UnitySplash") != nullptr ||
           wcsstr(cls, L"CEF-OSC-WIDGET") != nullptr;
}

namespace {

// 0 = jogo/terceiros, 1 = SO/driver, 2 = thunk base do Win32, 3 = thunk de encaminhamento do shell
enum ModClass : uint8_t {
    ModClass_Game       = 0,
    ModClass_OsOrDriver = 1,
    ModClass_BaseThunk  = 2,
    ModClass_ShellThunk = 3,
};

struct ModCacheSlot {
    volatile LONG state;  // 0 = vazio, 1 = gravando, 2 = pronto
    HMODULE       mod;
    uint8_t       cls;
};

constexpr size_t kModCacheSize = 256;
ModCacheSlot     g_modCache[kModCacheSize]{};
wchar_t          g_sysRootLower[MAX_PATH]{};
size_t           g_sysRootLen = 0;
volatile LONG    g_sysRootInit = 0;

void init_sysroot_once() {
    if (InterlockedCompareExchange(&g_sysRootInit, 0, 0) == 2) return;
    if (InterlockedCompareExchange(&g_sysRootInit, 1, 0) == 0) {
        wchar_t winDir[MAX_PATH]{};
        const UINT len = GetWindowsDirectoryW(winDir, MAX_PATH);
        if (len > 0 && len < MAX_PATH - 2) {
            size_t outLen = 0;
            for (UINT i = 0; i < len; ++i) {
                wchar_t c = winDir[i];
                if (c >= L'A' && c <= L'Z') c = static_cast<wchar_t>(c - L'A' + L'a');
                if (c == L'/') c = L'\\';
                g_sysRootLower[outLen++] = c;
            }
            if (outLen > 0 && g_sysRootLower[outLen - 1] != L'\\') {
                g_sysRootLower[outLen++] = L'\\';
            }
            g_sysRootLower[outLen] = L'\0';
            g_sysRootLen = outLen;
        }
        InterlockedExchange(&g_sysRootInit, 2);
    } else {
        while (InterlockedCompareExchange(&g_sysRootInit, 0, 0) != 2) {
            YieldProcessor();
        }
    }
}

uint8_t classify_module_uncached(HMODULE mod) {
    if (!mod) return ModClass_Game;
    if (mod == state().selfModule) return ModClass_BaseThunk;

    wchar_t path[MAX_PATH * 2]{};
    const DWORD len = GetModuleFileNameW(mod, path, MAX_PATH * 2);
    if (len == 0 || len >= MAX_PATH * 2) return ModClass_Game;

    for (DWORD i = 0; i < len; ++i) {
        if (path[i] >= L'A' && path[i] <= L'Z') path[i] = static_cast<wchar_t>(path[i] - L'A' + L'a');
        if (path[i] == L'/') path[i] = L'\\';
    }

    const wchar_t* base = wcsrchr(path, L'\\');
    base = base ? (base + 1) : path;

    // Thunks puros de encaminhamento Win32 / CRT: passa por eles para inspecionar o chamador REAL
    if (wcscmp(base, L"kernelbase.dll") == 0 ||
        wcscmp(base, L"kernel32.dll") == 0 ||
        wcscmp(base, L"ntdll.dll") == 0 ||
        wcscmp(base, L"advapi32.dll") == 0 ||
        wcscmp(base, L"ws2_32.dll") == 0 ||
        wcscmp(base, L"ucrtbase.dll") == 0 ||
        wcscmp(base, L"msvcrt.dll") == 0 ||
        wcsncmp(base, L"vcruntime140", 12) == 0 ||
        wcsncmp(base, L"msvcp140", 8) == 0) {
        return ModClass_BaseThunk;
    }

    if (wcscmp(base, L"shell32.dll") == 0 ||
        wcscmp(base, L"shlwapi.dll") == 0 ||
        wcscmp(base, L"shcore.dll") == 0 ||
        wcscmp(base, L"windows.storage.dll") == 0) {
        return ModClass_ShellThunk;
    }

    init_sysroot_once();
    if (g_sysRootLen > 0 && wcsncmp(path, g_sysRootLower, g_sysRootLen) == 0) {
        return ModClass_OsOrDriver;
    }
    if (wcsstr(path, L"\\driverstore\\") != nullptr) {
        return ModClass_OsOrDriver;
    }
    return ModClass_Game;
}

uint8_t classify_module_cached(HMODULE mod) {
    if (!mod) return ModClass_Game;
    const uintptr_t key = reinterpret_cast<uintptr_t>(mod);
    const size_t start = ((key >> 12) ^ (key >> 20)) & (kModCacheSize - 1);

    for (size_t probe = 0; probe < 16; ++probe) {
        ModCacheSlot& slot = g_modCache[(start + probe) & (kModCacheSize - 1)];
        const LONG st = InterlockedCompareExchange(&slot.state, 0, 0);
        if (st == 2) {
            if (slot.mod == mod) return slot.cls;
            continue;
        }
        if (st == 0) {
            if (InterlockedCompareExchange(&slot.state, 1, 0) == 0) {
                const uint8_t cls = classify_module_uncached(mod);
                slot.mod = mod;
                slot.cls = cls;
                InterlockedExchange(&slot.state, 2);
                return cls;
            }
        }
    }
    return classify_module_uncached(mod);
}

}  // namespace

bool is_caller_os_or_driver_module(bool skipShellThunks) {
    const DWORD savedErr = GetLastError();
    void* frames[14]{};
    // Pula só este frame auxiliar; quaisquer frames do splitforge_hook64.dll são pulados automaticamente como ModClass_BaseThunk
    const USHORT count = RtlCaptureStackBackTrace(1, 12, frames, nullptr);
    bool result = false;

    for (USHORT i = 0; i < count; ++i) {
        if (!frames[i]) break;
        HMODULE mod = nullptr;
        if (!GetModuleHandleExW(
                GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                reinterpret_cast<LPCWSTR>(frames[i]), &mod) || !mod) {
            // Página executável sem mapeamento = código JIT (Mono / .NET / LuaJIT / Java / V8) -> tratar como código do JOGO!
            result = false;
            break;
        }
        const uint8_t cls = classify_module_cached(mod);
        if (cls == ModClass_BaseThunk) continue;
        if (cls == ModClass_ShellThunk) {
            if (skipShellThunks) continue;
            result = true;
            break;
        }
        result = (cls == ModClass_OsOrDriver);
        break;
    }

    SetLastError(savedErr);
    return result;
}

namespace {

// Cache por endereço de retorno do resultado de is_caller_os_or_driver_module (0 = vazio, 1 = gravando, 2 = pronto)
struct CallerCacheSlot {
    volatile LONG state;
    void*         addr;
    bool          isOs;
};

constexpr size_t kCallerCacheSize = 512;
CallerCacheSlot  g_callerCache[kCallerCacheSize]{};

}  // namespace

bool is_caller_os_or_driver_module_cached(void* returnAddress) {
    if (!returnAddress) return is_caller_os_or_driver_module();
    const uintptr_t key   = reinterpret_cast<uintptr_t>(returnAddress);
    const size_t    start = ((key >> 4) ^ (key >> 13)) & (kCallerCacheSize - 1);

    for (size_t probe = 0; probe < 8; ++probe) {
        CallerCacheSlot& slot = g_callerCache[(start + probe) & (kCallerCacheSize - 1)];
        const LONG st = load_acquire(&slot.state);
        if (st == 2) {
            if (slot.addr == returnAddress) return slot.isOs;
            continue;
        }
        if (st == 1) continue;
        // Slot vazio: classifica o módulo do chamador imediato
        const DWORD savedErr = GetLastError();
        HMODULE mod = nullptr;
        bool decisive = false;
        bool isOs     = false;
        if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                reinterpret_cast<LPCWSTR>(returnAddress), &mod) || !mod) {
            // Código JIT (Mono/.NET/LuaJIT) sem módulo = código do jogo
            decisive = true;
            isOs     = false;
        } else {
            const uint8_t cls = classify_module_cached(mod);
            if (cls != ModClass_BaseThunk) {
                decisive = true;
                isOs     = (cls == ModClass_OsOrDriver || cls == ModClass_ShellThunk);
            }
        }
        SetLastError(savedErr);
        if (!decisive) {
            // Chamador imediato é um thunk do Win32: a resposta depende de quem chamou o thunk, então não guarda
            return is_caller_os_or_driver_module();
        }
        if (InterlockedCompareExchange(&slot.state, 1, 0) == 0) {
            slot.addr = returnAddress;
            slot.isOs = isOs;
            InterlockedExchange(&slot.state, 2);
        }
        return isOs;
    }
    return is_caller_os_or_driver_module();
}

bool is_known_game_window_class(const wchar_t* cls) {
    if (!cls || cls[0] == L'\0') return false;
    return wcsstr(cls, L"UnityWndClass") != nullptr ||
           wcsstr(cls, L"UnrealWindow") != nullptr ||
           wcsstr(cls, L"GLFW30") != nullptr ||
           wcsstr(cls, L"SDL_app") != nullptr ||
           wcsstr(cls, L"Valve001") != nullptr ||
           wcsstr(cls, L"Godot_Engine") != nullptr ||
           wcsstr(cls, L"grcWindow") != nullptr ||
           wcsstr(cls, L"CryENGINE") != nullptr ||
           wcsstr(cls, L"CoDBlackOps") != nullptr ||
           wcsstr(cls, L"SplitForgeDummyTargetWnd") != nullptr;
}

void capture_main_hwnd_if_valid(HWND hwnd) {
    if (!hwnd) return;
    // Caminho rápido: a janela já é a principal (nada a reavaliar; o subclass já foi instalado na captura)
    if (hwnd == state().mainHwnd.load(std::memory_order_acquire)) return;
    if (!IsWindow(hwnd)) return;

    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid != GetCurrentProcessId()) return;

    if (GetWindow(hwnd, GW_OWNER) != nullptr) return;
    const LONG_PTR style   = GetWindowLongPtrW(hwnd, GWL_STYLE);
    const LONG_PTR exStyle = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    if (style & WS_CHILD) return;
    if (exStyle & WS_EX_TOOLWINDOW) return;

    wchar_t cls[64]{};
    GetClassNameW(hwnd, cls, 64);
    if (is_ignored_helper_window_class(cls)) return;

    RECT r{};
    if (!GetWindowRect(hwnd, &r)) return;
    const int w = r.right - r.left;
    const int h = r.bottom - r.top;
    if (w < 160 || h < 120) return;

    const bool candVisible = (IsWindowVisible(hwnd) != FALSE);
    int score = (w * h) / 1000;
    if (candVisible) score += 2000;
    // GetWindowTextLengthW envia WM_GETTEXTLENGTH: só chama direto na thread dona da janela; nas outras usa timeout curto
    if (GetWindowThreadProcessId(hwnd, nullptr) == GetCurrentThreadId()) {
        if (GetWindowTextLengthW(hwnd) > 0) score += 400;
    } else {
        DWORD_PTR textLen = 0;
        if (SendMessageTimeoutW(hwnd, WM_GETTEXTLENGTH, 0, 0, SMTO_ABORTIFHUNG | SMTO_BLOCK, 50, &textLen) && textLen > 0) {
            score += 400;
        }
    }
    if (is_known_game_window_class(cls)) score += 5000;

    auto& st = state();
    HWND prev      = st.mainHwnd.load(std::memory_order_acquire);
    int  prevScore = st.mainHwndScore.load(std::memory_order_acquire);
    const bool prevDead    = (!prev || !IsWindow(prev));
    const bool prevVisible = (!prevDead && IsWindowVisible(prev) != FALSE);

    if (prev == hwnd) {
        if (score > prevScore) st.mainHwndScore.store(score, std::memory_order_release);
        notify_main_hwnd_captured(hwnd);
        return;
    }

    // Nunca deixa uma janela auxiliar invisível roubar o mainHwnd de uma janela real do jogo já visível!
    if (prevVisible && !candVisible) return;

    // Troca se o HWND anterior morreu, ficou invisível enquanto o candidato está visível, ou se o candidato claramente o supera
    if (prevDead || (!prevVisible && candVisible) || score > prevScore + 200) {
        st.mainHwnd.store(hwnd, std::memory_order_release);
        st.mainHwndScore.store(score, std::memory_order_release);
        if (st.sharedCfg) {
            InterlockedExchange64(&st.sharedCfg->mainHwnd, reinterpret_cast<LONGLONG>(hwnd));
        }
        hook_log("Captured main HWND=0x%p (%dx%d, class=%ls, visible=%d, score=%d)",
                 static_cast<void*>(hwnd), w, h, cls, candVisible ? 1 : 0, score);
        notify_main_hwnd_captured(hwnd);
    }
}

}  // namespace sf::hook

extern "C" __declspec(dllexport) DWORD WINAPI SplitForge_InitHooks(LPVOID) {
    using namespace sf::hook;
    auto& st = state();

    if (!st.logCsInit) {
        InitializeCriticalSection(&st.logCs);
        st.logCsInit = true;
    }

    const DWORD pid = GetCurrentProcessId();
    const std::wstring shmName = sf::make_shared_mem_name(pid);

    st.hSharedMem = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, shmName.c_str());
    if (!st.hSharedMem) {
        return 1001;
    }

    st.sharedCfg = reinterpret_cast<sf::HookConfig*>(
        MapViewOfFile(st.hSharedMem, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(sf::HookConfig)));
    if (!st.sharedCfg) {
        CloseHandle(st.hSharedMem);
        st.hSharedMem = nullptr;
        return 1002;
    }

    if (st.sharedCfg->magic != sf::kIpcMagic ||
        st.sharedCfg->version != sf::kIpcVersion ||
        st.sharedCfg->structSize != sizeof(sf::HookConfig)) {
        InterlockedExchange(&st.sharedCfg->hookInitDone, -1);
        return 1003;
    }

    std::memcpy(&st.cfg, st.sharedCfg, sizeof(sf::HookConfig));

    hook_log("SplitForge_InitHooks v2 starting (PID=%lu, player=%d, flags=0x%X, xinputSlot=%d, vid=%04X pid=%04X, blockedHIDs=%u, rect=%d,%d %dx%d, coverTaskbar=%u)",
             static_cast<unsigned long>(pid),
             st.cfg.playerIndex + 1,
             st.cfg.flags,
             st.cfg.assignedXInputSlot,
             st.cfg.allowedVid, st.cfg.allowedPid,
             st.cfg.blockedHidCount,
             st.cfg.targetRect.x, st.cfg.targetRect.y,
             st.cfg.targetRect.width, st.cfg.targetRect.height,
             st.cfg.coverTaskbar);

    if (has_flag(sf::HookFlag_CrashHandler)) {
        if (install_crash_handler()) {
            record_active_hook_flag(sf::HookFlag_CrashHandler);
        }
    }

    const MH_STATUS mhInit = MH_Initialize();
    if (mhInit != MH_OK && mhInit != MH_ERROR_ALREADY_INITIALIZED) {
        hook_log("MH_Initialize failed: %d", static_cast<int>(mhInit));
        InterlockedExchange(&st.sharedCfg->hookInitDone, -1);
        return 1004;
    }

    if (has_flag(sf::HookFlag_XInputIsolation) || has_flag(sf::HookFlag_RawInputFilter) ||
        has_flag(sf::HookFlag_BlockKbmInput) || has_flag(sf::HookFlag_BlockWinRtGamepad) ||
        has_flag(sf::HookFlag_DirectInputFilter) || has_flag(sf::HookFlag_DxgiNoFullscreen)) {
        install_xinput_and_input_hooks();
    }
    if (has_flag(sf::HookFlag_FakeFocus) || has_flag(sf::HookFlag_WindowClamp) ||
        has_flag(sf::HookFlag_CursorClipClamp) || has_flag(sf::HookFlag_BlockKbmInput)) {
        install_focus_and_window_hooks();
    }
    if (has_flag(sf::HookFlag_PathRedirect)) {
        install_path_redirect_hooks();
    }
    if (has_flag(sf::HookFlag_AudioRoute) && st.cfg.audioDeviceId[0] != L'\0') {
        install_audio_route_hooks();
    }
    if ((has_flag(sf::HookFlag_SteamColdClient) && st.cfg.steamClientDll64[0] != L'\0') ||
        has_flag(sf::HookFlag_GameRegIsolate)) {
        install_steam_coldclient_hooks();
    }
    if (has_flag(sf::HookFlag_PhotonRedirect) && st.cfg.photonTargetIp[0] != '\0') {
        install_photon_dns_hooks();
    }
    if (has_flag(sf::HookFlag_MutexIsolate)) {
        install_mutex_isolation_hooks();
    }
    if (has_flag(sf::HookFlag_DxgiNoFullscreen)) {
        install_dxgi_hooks();
        install_d3d9_hooks();
    }
    if (has_flag(sf::HookFlag_LanSocketBridge) || has_flag(sf::HookFlag_VirtualLoopbackIp) ||
        has_flag(sf::HookFlag_IdentityIsolate)) {
        install_lan_socket_hooks();
    }
    if (has_flag(sf::HookFlag_IdentityIsolate)) {
        install_identity_hooks();
    }

    const MH_STATUS mhEnable = MH_EnableHook(MH_ALL_HOOKS);
    if (mhEnable != MH_OK && mhEnable != MH_ERROR_NOT_CREATED) {
        hook_log("MH_EnableHook(MH_ALL_HOOKS) failed: %d — rolling back.", static_cast<int>(mhEnable));
        MH_DisableHook(MH_ALL_HOOKS);
        InterlockedExchange(&st.sharedCfg->hookInitDone, -1);
        return 1005;
    }

    st.hooksActive.store(true, std::memory_order_release);
    InterlockedExchange(&st.sharedCfg->hookInitDone, 1);
    hook_log("SplitForge_InitHooks v2 completed OK (activeHooksMask=0x%X).",
             static_cast<unsigned int>(InterlockedCompareExchange(&st.sharedCfg->activeHooksMask, 0, 0)));
    return 0;
}

BOOL APIENTRY DllMain(HMODULE hModule, DWORD reason, LPVOID lpvReserved) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(hModule);
        sf::hook::state().selfModule = hModule;
    } else if (reason == DLL_PROCESS_DETACH) {
        // Publica a telemetria acumulada dos hooks quentes antes de o processo sair
        sf::hook::flush_telemetry_counters();
        sf::hook::state().hooksActive.store(false, std::memory_order_release);
        if (lpvReserved == nullptr) {
            MH_DisableHook(MH_ALL_HOOKS);
        }
    }
    return TRUE;
}
