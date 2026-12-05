#pragma once

#include "shared/ipc_protocol.hpp"

#include <windows.h>

#include <atomic>

namespace sf::hook {

// Slot TLS nativo do Win32 sem lock (ZERO winpthreads/emutls -> nunca trava os hooks de CreateSemaphore/Mutex!)
struct TlsSlot {
    DWORD idx = TLS_OUT_OF_INDEXES;
    void init() {
        if (idx == TLS_OUT_OF_INDEXES) idx = TlsAlloc();
    }
    intptr_t get() const {
        if (idx == TLS_OUT_OF_INDEXES) return 0;
        const DWORD saved = GetLastError();
        const intptr_t v = reinterpret_cast<intptr_t>(TlsGetValue(idx));
        SetLastError(saved);
        return v;
    }
    void set(intptr_t v) const {
        if (idx == TLS_OUT_OF_INDEXES) return;
        const DWORD saved = GetLastError();
        TlsSetValue(idx, reinterpret_cast<LPVOID>(v));
        SetLastError(saved);
    }
};

struct TlsReentryGuard {
    const TlsSlot& slot;
    bool entered = false;
    explicit TlsReentryGuard(const TlsSlot& s) : slot(s) {
        if (slot.get() == 0) {
            slot.set(1);
            entered = true;
        }
    }
    ~TlsReentryGuard() {
        if (entered) slot.set(0);
    }
};

struct HookRuntimeState {
    HMODULE            selfModule   = nullptr;
    HANDLE             hSharedMem   = nullptr;
    HookConfig*        sharedCfg    = nullptr;
    HookConfig         cfg{};  // Cópia local imutável da configuração de inicialização
    std::atomic<bool>  hooksActive{false};
    std::atomic<HWND>  mainHwnd{nullptr};
    std::atomic<int>   mainHwndScore{-1};
    CRITICAL_SECTION   logCs{};
    bool               logCsInit    = false;
};

HookRuntimeState& state();

// Leitura com semântica acquire de um LONG compartilhado com o host (sem o lock cmpxchg do InterlockedCompareExchange)
inline LONG load_acquire(const volatile LONG* p) {
#if defined(_MSC_VER) && !defined(__clang__)
    const LONG v = *p;
    _ReadWriteBarrier();
    return v;
#else
    return __atomic_load_n(p, __ATOMIC_ACQUIRE);
#endif
}

inline bool is_active() {
    auto& st = state();
    if (!st.hooksActive.load(std::memory_order_acquire)) return false;
    if (st.sharedCfg && InterlockedCompareExchange(&st.sharedCfg->shutdownRequested, 0, 0) != 0) {
        st.hooksActive.store(false, std::memory_order_release);
        return false;
    }
    return true;
}

inline bool has_flag(uint32_t flag) {
    return (state().cfg.flags & flag) != 0;
}

bool is_own_window_real_foreground();  // Implementado em hooks_focus.cpp usando GetForegroundWindow sem hook

inline bool is_kbm_unlocked_live() {
    auto& st = state();
    return st.sharedCfg && InterlockedCompareExchange(&st.sharedCfg->kbmUnlocked, 0, 0) != 0;
}

inline bool should_block_kbm_now(bool allowClickToFocus = false) {
    if (!has_flag(sf::HookFlag_BlockKbmInput) || !sf::is_gamepad_input_slot(state().cfg.assignedXInputSlot)) {
        return false;
    }
    if (!is_kbm_unlocked_live()) {
        return true;
    }
    if (allowClickToFocus) {
        return false;
    }
    return !is_own_window_real_foreground();
}

// Classificador de módulo chamador sem lock (ZERO mutex, ZERO thread_local, ZERO alocação de heap quando acerta o cache).
// Passa pelos thunks de encaminhamento do Win32 e retorna true SÓ quando o chamador real é uma DLL do Windows ou de driver
// de GPU/áudio em %SystemRoot%\ ou DriverStore\, para que o SplitForge NUNCA corrompa partes internas do SO, deixando
// EXEs de jogo, DLLs de engine e código JIT/Mono/.NET (mod == nullptr) 100% isolados.
bool is_caller_os_or_driver_module(bool skipShellThunks = false);

void hook_log(const char* fmt, ...);
void record_active_hook_flag(uint32_t flag);
void capture_main_hwnd_if_valid(HWND hwnd);
void notify_main_hwnd_captured(HWND hwnd);  // Implementado em hooks_focus.cpp para instalar o subclass de WndProc

bool install_crash_handler();
bool install_xinput_and_input_hooks();
bool install_focus_and_window_hooks();
bool install_path_redirect_hooks();
bool install_audio_route_hooks();
bool install_steam_coldclient_hooks();
bool install_photon_dns_hooks();
bool install_mutex_isolation_hooks();
bool install_dxgi_hooks();
bool install_lan_socket_hooks();
bool install_identity_hooks();
void on_module_loaded_dxgi(HMODULE mod);
bool is_dxgi_exports_hooked();
void notify_raw_input_device_change();  // Implementado em hooks_xinput.cpp (WM_INPUT_DEVICE_CHANGE -> nova época do cache)

}  // namespace sf::hook
